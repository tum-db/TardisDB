#include "algebra/physical/IndexJoin.hpp"

#include "codegen/LLVMCompat.hpp"

#include "algebra/physical/Select.hpp"
#include "algebra/physical/TableScan.hpp"
#include "codegen/CodeGen.hpp"
#include "runtime/SqlValues.hpp"
#include "sql/SqlValues.hpp"

namespace Algebra {
namespace Physical {

/// \returns The number of tuples of the key in the buffers of the state
static size_t index_join_lookup(void * state)
{
    auto * s = static_cast<IndexJoin::State *>(state);
    std::string key;
    for (size_t i = 0; i < s->types.size(); ++i) key += BranchIndex::key(*Native::Sql::Value::load(s->buffers[i].data(), s->types[i]));
    s->index->lookup(key, s->tids);
    return s->tids.size();
}

/// \returns The tuples of the last lookup
static void * index_join_tids(void * state)
{
    auto * s = static_cast<IndexJoin::State *>(state);
    return s->tids.data();
}

IndexJoin::IndexJoin(const logical_operator_t & logicalOperator,
                     std::unique_ptr<Operator> probe, std::unique_ptr<Operator> indexed,
                     const BranchIndex & index, join_pair_vec_t pairs, std::vector<size_t> keyPairs, QueryContext & queryContext) :
        BinaryOperator(logicalOperator, std::move(probe), std::move(indexed), queryContext),
        _index(index),
        _pairs(std::move(pairs)),
        _keyPairs(std::move(keyPairs)),
        _scan(indexedScan(*_rightChild))
{
    assert(_scan != nullptr && _keyPairs.size() == _index.columns.size());
}

IndexJoin::~IndexJoin()
{ }

TableScan * IndexJoin::indexedScan(Operator & indexed)
{
    Operator * op = &indexed;
    while (dynamic_cast<Select *>(op) != nullptr) op = op->getChildren().front();
    return dynamic_cast<TableScan *>(op);
}

void IndexJoin::produce()
{
    // an empty indexed table joins nothing
    if (!_scan->prepare()) return;

    auto owned = std::make_unique<State>();
    _state = owned.get();
    _context.executionContext.acquireResource(std::move(owned));
    _state->index = &_index;
    for (size_t pair : _keyPairs) {
        _state->types.push_back(Sql::toNotNullableTy(_pairs[pair].second->getType()));
        llvm::Type * type = Sql::toLLVMTy(_state->types.back());
        _state->buffers.emplace_back(_codeGen.getCurrentModuleGen().getModule().getDataLayout().getTypeAllocSize(type));
    }

    _leftChild->produce();
}

void IndexJoin::consumeLeft(const iu_value_mapping_t & values)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();

    _probeValues = &values;
    _probeKeys.clear();
    for (auto & pair : _pairs) _probeKeys.push_back(pair.first->evaluate(values));

    // a key with NULL finds nothing
    std::vector<const Sql::Value *> keys;
    cg_bool_t present(true);
    for (size_t pair : _keyPairs) {
        const Sql::Value * key = _probeKeys[pair].get();
        if (Sql::isNullable(*key)) {
            present = present && !static_cast<const Sql::NullableValue &>(*key).isNull();
            key = &Sql::getAssociatedValue(*key);
        }
        keys.push_back(key);
    }
    IfGen check(present);
    {
        llvm::Value * state = cg_ptr8_t::fromRawPointer(_state).getValue();
        for (size_t i = 0; i < keys.size(); ++i) keys[i]->store(cg_ptr8_t::fromRawPointer(_state->buffers[i].data()).getValue());
        llvm::Value * count = codeGen.CreateCall(&index_join_lookup, llvm::TypeBuilder<size_t (void *), false>::get(context), {state});
        llvm::Value * tids = codeGen->CreatePointerCast(
                codeGen.CreateCall(&index_join_tids, llvm::TypeBuilder<void * (void *), false>::get(context), {state}),
                llvm::PointerType::getUnqual(llvm::Type::getInt64Ty(context)));
        _scan->produceCandidates(count, tids);
    }
    check.EndIf();

    _probeValues = nullptr;
}

void IndexJoin::consumeRight(const iu_value_mapping_t & values)
{
    assert(_probeValues != nullptr);

    // every pair, also that of the index, whose entries are candidates
    cg_bool_t match(true);
    for (size_t i = 0; i < _pairs.size(); ++i) {
        auto indexedValue = _pairs[i].second->evaluate(values);
        match = match && _probeKeys[i]->equals(*indexedValue);
    }

    IfGen check(match);
    {
        iu_value_mapping_t joined = *_probeValues;
        for (auto & [iu, value] : values) joined[iu] = value;
        emit(joined);
    }
    check.EndIf();
}

} // end namespace Physical
} // end namespace Algebra
