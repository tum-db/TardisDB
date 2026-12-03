//
// Created by josef on 30.12.16.
//

#include "HashJoin.hpp"

#include <algorithm>
#include <memory>

#include "codegen/LLVMCompat.hpp"

#include "codegen/CodeGen.hpp"
#include "foundations/StaticHashtable.hpp"
#include "foundations/MemoryPool.hpp"
#include "foundations/Parallel.hpp"
#include "algebra/physical/Pipeline.hpp"
#include "sql/SqlType.hpp"
#include "sql/SqlValues.hpp"
#include "sql/SqlTuple.hpp"
#include "utils/llvm.hpp"

using namespace Sql;

//-----------------------------------------------------------------------------
// join list

/// \returns The join list header type
static llvm::Type * getListHeaderTy()
{
    /*
     * struct ListHeader { void * next; void * last; size_t len; };
     */
    auto & codeGen = getThreadLocalCodeGen();
    auto & typeCache = codeGen.getTypeCache();

    std::string name = "ListHeader";
    llvm::Type * type = typeCache.get(name); // we use the same type for every join

    // create the type signature
    if (type == nullptr) {
        auto & context = codeGen->getContext();

        std::vector<llvm::Type *> members(3);

        // struct members:
        members[0] = LLVMCompat::getInt8PtrTy(context);
        members[1] = LLVMCompat::getInt8PtrTy(context);
        members[2] = cg_size_t::getType();

        llvm::StructType * nodeTy = llvm::StructType::create(context, name);
        nodeTy->setBody(members);

        type = nodeTy;
        typeCache.add(name, type);
    }

    return type;
}

/// \brief Allocates a new list header
/// \returns The pointer to the newly allocated header
llvm::Value * genCreateListHeader(cg_voidptr_t memoryPool)
{
    auto & codeGen = getThreadLocalCodeGen();

    llvm::Type * headerTy = getListHeaderTy();

    auto & dataLayout = codeGen.getCurrentModuleGen().getDataLayout();
    size_t size = dataLayout.getTypeAllocSize( headerTy );
    cg_size_t cgSize(size);
    cg_voidptr_t mem = genMemoryPoolMallocCall(memoryPool, cgSize);

    // set headerPtr->last = headerPtr
    // => we don't need to check whether the list is empty on every insert

    llvm::Type * headerPtrTy = llvm::PointerType::getUnqual(headerTy);
    llvm::Value * headerPtr = codeGen->CreatePointerCast(mem, headerPtrTy);

//    Functions::genPrintfCall("allocated headerPtr: %p\n", mem);

    llvm::Value * headerLastFieldPtr = codeGen->CreateStructGEP(headerTy, headerPtr, 1);
    codeGen->CreateStore(headerPtr, headerLastFieldPtr);

    return headerPtr;
}

/// \returns The Node type based on the contained data type
llvm::Type * getListNodeTy(llvm::Type * dataTy)
{
    /*
     * struct { void * next; uint64 hash; tuple; };
     */
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen->getContext();

    std::vector<llvm::Type *> members(3);

    // struct members:
    members[0] = LLVMCompat::getInt8PtrTy(context);
    members[1] = cg_hash_t::getType();
    members[2] = dataTy;

    llvm::StructType * nodeTy = llvm::StructType::create(context, "ListNode");
    nodeTy->setBody(members);

    return nodeTy;
}

/// \brief Appends a new entry to the list
void genAppendEntryToList(cg_voidptr_t memoryPool, llvm::Value * headerPtr, llvm::Type * nodeTy, cg_hash_t hash, SqlTuple & tuple)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & dataLayout = codeGen.getCurrentModuleGen().getDataLayout();

//    llvm::Type * nodeTy = getListNodeTy(tuple.getLLVMType());

    // allocated node:
    size_t size = dataLayout.getTypeAllocSize( nodeTy );
    cg_size_t cgSize(size);
    cg_voidptr_t node = genMemoryPoolMallocCall(memoryPool, cgSize);

    // update header:
    llvm::Type * headerTy = getListHeaderTy();
//    Functions::genPrintfCall("allocated node: %p\n", node);

    llvm::Value * headerLastFieldPtr = codeGen->CreateStructGEP(headerTy, headerPtr, 1);
    llvm::Value * headerLastPtr = codeGen->CreateLoad(headerTy->getStructElementType(1), headerLastFieldPtr);

//    Functions::genPrintfCall("current last ptr: %p\n", headerLastPtr);

    llvm::Value * headerLengthPtr = codeGen->CreateStructGEP(headerTy, headerPtr, 2);
    cg_size_t length( codeGen->CreateLoad( cg_size_t::getType(), headerLengthPtr ) );
    length = length + 1;
    codeGen->CreateStore(length, headerLengthPtr);

//    Functions::genPrintfCall("new length: %lu\n", length);

    // update last node:
    codeGen->CreateStore(node, headerLastPtr);
    codeGen->CreateStore(node, headerLastFieldPtr);

    // initialise node:
    llvm::Type * nodePtrTy = llvm::PointerType::getUnqual(nodeTy);
    llvm::Value * nodePtr = codeGen->CreatePointerCast(node, nodePtrTy);

    llvm::Value * nodeHashFieldPtr = codeGen->CreateStructGEP(nodeTy, nodePtr, 1);
    codeGen->CreateStore(hash, nodeHashFieldPtr);

    llvm::Value * nodeTupleFieldPtr = codeGen->CreateStructGEP(nodeTy, nodePtr, 2);
//    Functions::genPrintfCall("nodeTupleFieldPtr: %p\n", nodeTupleFieldPtr);
    tuple.store(nodeTupleFieldPtr);
}

/// \returns A pair which consists of the first node and the list's length
std::pair<cg_voidptr_t, cg_size_t> genListGetHeaderData(llvm::Value * headerPtr)
{
    auto & codeGen = getThreadLocalCodeGen();

    llvm::Type * headerTy = getListHeaderTy();

    llvm::Value * headerNextFieldPtr = codeGen->CreateStructGEP(headerTy, headerPtr, 0);
    llvm::Value * headerNextPtr = codeGen->CreateLoad(headerTy->getStructElementType(0), headerNextFieldPtr); // llvm Type: i8*

    llvm::Value * headerLengthFieldPtr = codeGen->CreateStructGEP(headerTy, headerPtr, 2);
    llvm::Value * headerLength = codeGen->CreateLoad(cg_size_t::getType(), headerLengthFieldPtr);

    return std::make_pair(cg_voidptr_t(headerNextPtr), cg_size_t(headerLength));
};

//-----------------------------------------------------------------------------
// operator implementation

namespace Algebra {
namespace Physical {

enum Side : size_t { Left = 0, Right = 1 };

using join_pair_vec_t = HashJoin::join_pair_vec_t;

void HashJoin::State::release()
{
    delete table;
    table = nullptr;
    for (List & list : lists) {
        delete list.pool;
        list = List();
    }
}

HashJoin::State::~State()
{
    release();
}

/// Empties the lists (at each execution of the join)
static void hash_join_begin(void * state)
{
    auto * s = static_cast<HashJoin::State *>(state);
    s->release();
    for (auto & list : s->lists) {
        list.last = &list.first;
        list.pool = new MemoryPool();
    }
}

/// \returns A node of \p size zeroed bytes at the end of the list of the worker
static void * hash_join_append(void * state, uint64_t worker, uint64_t size)
{
    auto & list = static_cast<HashJoin::State *>(state)->lists[worker];
    void * node = list.pool->malloc(size);
    *list.last = node;
    list.last = static_cast<void **>(node); // a node begins with its next pointer
    ++list.length;
    return node;
}

/// Chains the lists of the workers and builds the table over them
static void hash_join_build(void * state)
{
    auto * s = static_cast<HashJoin::State *>(state);
    void * first = nullptr;
    void ** last = &first;
    size_t length = 0;
    for (auto & list : s->lists) {
        if (list.first == nullptr) continue;
        *last = list.first;
        last = list.last;
        length += list.length;
    }
    s->table = new StaticHashtable(static_cast<StaticHashtable::Node *>(first), length);
}

static void hash_join_end(void * state)
{
    static_cast<HashJoin::State *>(state)->release();
}

/// \brief Calculates the joint hash of all join attributes
template<Side side>
static cg_hash_t genJoinHash(const join_pair_vec_t & joinPairs, const iu_value_mapping_t & values)
{
#ifdef __APPLE__
    cg_hash_t seed(0ull);
#else
    cg_hash_t seed(0ul);
#endif

    // iterate over each join pair and calculate the combined hash
    bool first = true;
    for (auto & joinPair : joinPairs) {
        // pair structure: (left expr, right expr)
        auto& expr = std::get<side>(joinPair);
        auto sqlValue = expr->evaluate(values);
        if (first) {
            seed = sqlValue->hash();
            first = false;
        } else {
            seed = genHashCombine(seed, sqlValue->hash());
        }
    }

    return seed;
}

HashJoin::HashJoin(const logical_operator_t & logicalOperator,
                   std::unique_ptr<Operator> left, std::unique_ptr<Operator> right,
                   join_pair_vec_t pairs, QueryContext &queryContext, bool swapped) :
        BinaryOperator(std::move(logicalOperator), std::move(left), std::move(right), queryContext),
        joinPairs(std::move(pairs)),
        _swapped(swapped)
{
}

HashJoin::~HashJoin()
{ }

void HashJoin::produce()
{
    auto owned = std::make_unique<State>();
    _state = owned.get();
    _context.executionContext.acquireResource(std::move(owned));
    _parallelBuild = fromParallelSource(_leftChild.get());
    _state->lists.resize(_parallelBuild ? std::max<size_t>(1, Parallel::threads) : 1);

    llvm::FunctionType * stateTy = llvm::FunctionType::get(_codeGen->getVoidTy(), {cg_voidptr_t::getType()}, false);
    llvm::Value * statePtr = cg_voidptr_t::fromRawPointer(_state).getValue();
    _codeGen.CreateCall(&hash_join_begin, stateTy, {statePtr});

    _leftChild->produce();

    // no tuple of the left side was generated (a scan of an empty table): nothing joins, an outer join passes the other side on
    if (listNodeTy == nullptr) {
        if (_outer) {
            _emptyBuild = true;
            _rightChild->produce();
        }
        _codeGen.CreateCall(&hash_join_end, stateTy, {statePtr});
        return;
    }

    // the table over the lists, which the probes (maybe of workers) read
    _codeGen.CreateCall(&hash_join_build, stateTy, {statePtr});
    _rightChild->produce();
    _codeGen.CreateCall(&hash_join_end, stateTy, {statePtr});
}

void HashJoin::probeCandidate(cg_voidptr_t rawNodePtr)
{
    assert(listNodeTy != nullptr);
    assert(rightIncoming != nullptr);

//    Functions::genPrintfCall("===\nprobeCandidate() iter node: %p\n===\n", rawNodePtr);

    auto & codeGen = getThreadLocalCodeGen();

    // load the tuple
    llvm::Type * nodePtrTy = llvm::PointerType::getUnqual(listNodeTy);
    llvm::Value * nodePtr = codeGen->CreatePointerCast(rawNodePtr, nodePtrTy);
    llvm::Value * tuplePtr = codeGen->CreateStructGEP(listNodeTy, nodePtr, 2);
    auto tuple = SqlTuple::load(tuplePtr, storedTypes);
 
    // do all join attributes match? every comparison is evaluated, without short-circuiting
    iu_value_mapping_t values;
    iu_p_t iu;
    size_t idx;
    for (auto & pair : tupleMapping) {
        std::tie(iu, idx) = pair;
        values[iu] = tuple->values[idx].get();
    }

    cg_bool_t match(true);
    for (auto & joinPair : joinPairs) {
        auto leftExprValue = joinPair.first->evaluate(values); // build side
        auto rightExprValue = joinPair.second->evaluate(*rightIncoming); // probe side
/*
        Functions::genPrintfCall("===\nprobeCandidate() compare:");
        Utils::genPrintValue(*leftExprValue);
        Functions::genPrintfCall(" == ");
        Utils::genPrintValue(*rightExprValue);
        Functions::genPrintfCall(" -> %d\n", leftExprValue->equals(*rightExprValue));
*/
        match = match && leftExprValue->equals(*rightExprValue);
    }

    IfGen check(match);
    {
        // merge both sides
        auto & join = dynamic_cast<const Logical::BinaryOperator &>(_logicalOperator);
        auto & probeSet = _swapped ? join.getLeftRequired() : join.getRightRequired();
        for (iu_p_t iu : probeSet) {
            values[iu] = rightIncoming->at(iu);
        }
        std::vector<Sql::value_op_t> extended;
        if (_outer) {
            codeGen->CreateStore(codeGen->getInt1(true), _matched);
            for (auto & [input, output] : static_cast<const Logical::Join &>(_logicalOperator)._nullExtended) {
                auto it = values.find(input);
                if (it == values.end()) continue;
                extended.push_back(Sql::isNullable(*it->second) ? it->second->clone() : Sql::NullableValue::create(*it->second, cg_bool_t(false)));
                values[output] = extended.back().get();
            }
        }

        emit(values);
    }
    check.EndIf();

}

void HashJoin::consumeLeft(const iu_value_mapping_t & values)
{
    std::vector<value_op_t> leftTupleValues;

    // gather tuple information
    size_t i = 0;
    auto & join = dynamic_cast<const Logical::BinaryOperator &>(_logicalOperator);
    auto & buildSet = _swapped ? join.getRightRequired() : join.getLeftRequired();
    for (iu_p_t iu : buildSet) {
        value_op_t sqlValue = values.at(iu)->clone();
        storedTypes.push_back(sqlValue->type);
        leftTupleValues.push_back( std::move(sqlValue) );
        tupleMapping[iu] = i++;
    }

    SqlTuple tuple( std::move(leftTupleValues) );
//    genPrintSqlTuple(tuple);

    // remember the type for further use
    listNodeTy = getListNodeTy( tuple.getType() );

    // add the left tuple to the list (of the worker)
    cg_hash_t h = genJoinHash<Left>(joinPairs, values);
    if (_context.parallelPipeline && !_parallelBuild) throw std::logic_error("a worker builds a hash table of one list");
    llvm::Value * worker = _context.parallelPipeline ? static_cast<llvm::Value *>(_codeGen.getCurrentFunctionGen().getArg(2)) : _codeGen->getInt64(0);
    const size_t size = _codeGen.getCurrentModuleGen().getDataLayout().getTypeAllocSize(listNodeTy);
    llvm::FunctionType * appendTy = llvm::FunctionType::get(cg_voidptr_t::getType(), {cg_voidptr_t::getType(), _codeGen->getInt64Ty(), _codeGen->getInt64Ty()}, false);
    llvm::Value * node = _codeGen.CreateCall(&hash_join_append, appendTy, {cg_voidptr_t::fromRawPointer(_state).getValue(), worker, _codeGen->getInt64(size)});
    llvm::Value * nodePtr = _codeGen->CreatePointerCast(node, llvm::PointerType::getUnqual(listNodeTy));
    _codeGen->CreateStore(h.getValue(), _codeGen->CreateStructGEP(listNodeTy, nodePtr, 1));
    tuple.store(_codeGen->CreateStructGEP(listNodeTy, nodePtr, 2));
}

void HashJoin::emitUnmatched()
{
    auto & join = static_cast<const Logical::Join &>(_logicalOperator);
    iu_value_mapping_t values;
    for (iu_p_t iu : join.getLeftRequired()) values[iu] = rightIncoming->at(iu);
    std::vector<Sql::value_op_t> nulls;
    for (auto & [input, output] : join._nullExtended) {
        nulls.push_back(Sql::NullableValue::getNull(output->sqlType));
        values[output] = nulls.back().get();
    }
    emit(values);
}

void HashJoin::consumeRight(const iu_value_mapping_t & values)
{
    rightIncoming = &values;
    if (_emptyBuild) {
        emitUnmatched();
        rightIncoming = nullptr;
        return;
    }
    if (_outer) {
        _matched = Sql::genEntryAlloca(_codeGen->getInt1Ty());
        _codeGen->CreateStore(_codeGen->getInt1(false), _matched);
    }

    cg_hash_t h = genJoinHash<Right>(joinPairs, values);
    // the table, read from the state, since a worker's function cannot see the values of the query function
    llvm::Type * voidPtrTy = cg_voidptr_t::getType();
    llvm::Value * tableField = _codeGen->CreateIntToPtr(cg_size_t(reinterpret_cast<uintptr_t>(&_state->table)).getValue(), llvm::PointerType::getUnqual(voidPtrTy));
    cg_voidptr_t joinTable(_codeGen->CreateLoad(voidPtrTy, tableField));

    // create the bucket iteration code:
    // genStaticHashtableIter() will pass the current element to probeCandidate(),
    // then probeCandidate() generates the code to handle elements with matching hash values
    genStaticHashtableIter(joinTable, h, [=](cg_voidptr_t nodePtr) {
        this->probeCandidate(nodePtr);
    });

    if (_outer) {
        IfGen unmatched(_codeGen->CreateNot(_codeGen->CreateLoad(_codeGen->getInt1Ty(), _matched)));
        {
            emitUnmatched();
        }
        unmatched.EndIf();
    }

    rightIncoming = nullptr;
}

} // end namespace Physical
} // end namespace Algebra
