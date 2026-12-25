#include "algebra/physical/Aggregation.hpp"
#include "algebra/physical/Window.hpp"

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <unordered_map>

#include "codegen/PhiNode.hpp"
#include "foundations/Hashtable.hpp"
#include "foundations/Parallel.hpp"
#include "algebra/physical/Map.hpp"
#include "algebra/physical/Pipeline.hpp"
#include "algebra/physical/Select.hpp"
#include "algebra/physical/TableScan.hpp"
#include "runtime/Array.hpp"
#include "runtime/SqlValues.hpp"
#include "sql/SqlTuple.hpp"
#include "sql/SqlValues.hpp"

namespace Algebra {
namespace Physical {

using namespace Native::Sql::Arrays;

/// The values of array_agg in their order: arrays, or elements (fixed-size ones in their bytes, strings in their characters)
struct Aggregation::ArrayList {
    std::vector<Handle> arrays;
    std::string fixed;
    std::vector<std::string> strings;
    std::vector<bool> nulls;
};

/// The distinct values of an aggregate (as stored, a string by its characters), each with how often it occurs
struct Aggregation::ValueCounts {
    std::unordered_map<std::string, uint64_t> counts;
    bool null = false; // also NULL

    /// \returns The values in their order
    std::vector<const std::pair<const std::string, uint64_t> *> sorted(Sql::SqlType type) const
    {
        std::vector<const std::pair<const std::string, uint64_t> *> out;
        for (auto & entry : counts) out.push_back(&entry);
        std::sort(out.begin(), out.end(), [&](auto * a, auto * b) {
            if (isStringElement(type)) return a->first < b->first;
            return Native::Sql::compareValues(*Native::Sql::Value::load(a->first.data(), type), *Native::Sql::Value::load(b->first.data(), type)) < 0;
        });
        return out;
    }
};

Aggregation::State::~State() = default;

/// The characters of a string at \p value, as the generated code stores it
static std::string_view storedString(const uint8_t * value, Sql::SqlType type)
{
    using ID = Sql::SqlType::TypeID;
    if (type.typeID == ID::TextID) {
        char * text = reinterpret_cast<char *>(const_cast<uint8_t *>(value));
        return {static_cast<const char *>(Sql::textBegin(text)), static_cast<size_t>(Sql::getLengthText(text))};
    }
    if (type.typeID == ID::CharID && type.length == 1) return {reinterpret_cast<const char *>(value), 1};
    const size_t prefix = type.length < 256 ? 1 : type.length < 65536 ? 2 : 4;
    uint32_t length = 0;
    std::memcpy(&length, value, prefix);
    return {reinterpret_cast<const char *>(value + prefix), std::min<size_t>(length, type.length)};
}

/// Adds a value to the list of array_agg (\p slot: its ArrayList, nullptr before the first)
static void aggregation_list_add(void * state, uint32_t aggregate, void ** slot, const void * value, bool null)
{
    auto * s = static_cast<Aggregation::State *>(state);
    auto * list = static_cast<Aggregation::ArrayList *>(*slot);
    if (list == nullptr) {
        auto owned = std::make_unique<Aggregation::ArrayList>();
        list = owned.get();
        std::lock_guard<std::mutex> lock(s->arraysLatch); // the workers of a parallel scan
        s->lists.push_back(std::move(owned));
        *slot = list;
    }
    const Sql::SqlType type = s->elementTypes[aggregate];
    if (s->arrayInputs[aggregate]) {
        if (null) throw std::runtime_error("cannot accumulate null arrays");
        list->arrays.push_back(loadHandle(value));
        return;
    }
    list->nulls.push_back(null);
    if (isStringElement(type)) {
        list->strings.emplace_back(null ? std::string_view() : storedString(static_cast<const uint8_t *>(value), type));
    } else {
        const size_t size = elementSize(type);
        list->fixed.append(null ? std::string(size, '\0') : std::string(static_cast<const char *>(value), size));
    }
}

/// Counts a value of mode or DISTINCT (\p slot: its ValueCounts, nullptr before the first)
static void aggregation_value_add(void * state, uint32_t aggregate, void ** slot, const void * value, bool null)
{
    auto * s = static_cast<Aggregation::State *>(state);
    auto * values = static_cast<Aggregation::ValueCounts *>(*slot);
    if (values == nullptr) {
        auto owned = std::make_unique<Aggregation::ValueCounts>();
        values = owned.get();
        std::lock_guard<std::mutex> lock(s->arraysLatch); // the workers of a parallel scan
        s->values.push_back(std::move(owned));
        *slot = values;
    }
    if (null) {
        values->null = true;
        return;
    }
    const Sql::SqlType type = s->elementTypes[aggregate];
    if (isStringElement(type)) {
        ++values->counts[std::string(storedString(static_cast<const uint8_t *>(value), type))];
        return;
    }
    std::string bytes(static_cast<const char *>(value), elementSize(type));
    if (type.typeID == Sql::SqlType::TypeID::DoubleID) {
        // 0 and -0 are equal, as are all NaN
        double x;
        std::memcpy(&x, bytes.data(), sizeof(x));
        if (x == 0) x = 0;
        else if (std::isnan(x)) x = std::numeric_limits<double>::quiet_NaN();
        std::memcpy(&bytes[0], &x, sizeof(x));
    }
    ++values->counts[bytes];
}

/// Adds the counts of a worker (\p src) to those at \p slot
static void aggregation_values_merge(void * state, void ** slot, void * src)
{
    if (src == nullptr) return;
    auto * values = static_cast<Aggregation::ValueCounts *>(*slot);
    if (values == nullptr) {
        *slot = src;
        return;
    }
    auto & other = *static_cast<Aggregation::ValueCounts *>(src);
    for (auto & [value, count] : other.counts) values->counts[value] += count;
    values->null = values->null || other.null;
}

/// Writes the state of the aggregate over the counted values into \p result: the sum of the distinct ones, their list for array_agg, or the most frequent one; \returns the count that belongs to it
static uint64_t aggregation_values_result(void * state, uint32_t aggregate, uint32_t function, bool descending, void * pointer, void * result)
{
    using Function = Logical::Aggregation::Function;
    using ID = Sql::SqlType::TypeID;
    auto * s = static_cast<Aggregation::State *>(state);
    const Sql::SqlType type = s->elementTypes[aggregate];
    static const Aggregation::ValueCounts none;
    const auto & values = pointer == nullptr ? none : *static_cast<Aggregation::ValueCounts *>(pointer);
    switch (static_cast<Function>(function)) {
        case Function::Mode: {
            const std::pair<const std::string, uint64_t> * best = nullptr;
            for (auto * entry : values.sorted(type)) {
                if (best == nullptr || entry->second > best->second || (descending && entry->second == best->second)) best = entry;
            }
            if (best == nullptr) return 0;
            if (isStringElement(type)) Sql::storeTextGen(static_cast<char *>(result), reinterpret_cast<const uint8_t *>(best->first.data()), best->first.size());
            else std::memcpy(result, best->first.data(), best->first.size());
            return best->second;
        }
        case Function::Sum:
        case Function::Avg:
            if (type.typeID == ID::DoubleID) {
                double sum = 0;
                for (auto * entry : values.sorted(type)) { // in one order: the sum does not depend on the hash table
                    double x;
                    std::memcpy(&x, entry->first.data(), sizeof(x));
                    sum += x;
                }
                std::memcpy(result, &sum, sizeof(sum));
            } else {
                __int128 sum = 0;
                for (auto & entry : values.counts) {
                    int64_t x = 0;
                    if (type.typeID == ID::IntegerID) {
                        int32_t integer;
                        std::memcpy(&integer, entry.first.data(), sizeof(integer));
                        x = integer;
                    } else {
                        std::memcpy(&x, entry.first.data(), sizeof(x));
                    }
                    sum += x;
                }
                std::memcpy(result, &sum, sizeof(sum));
            }
            return values.counts.size();
        case Function::ArrayAgg: {
            // in their order, NULL last
            auto list = std::make_unique<Aggregation::ArrayList>();
            for (auto * entry : values.sorted(type)) {
                list->nulls.push_back(false);
                if (isStringElement(type)) list->strings.push_back(entry->first);
                else list->fixed += entry->first;
            }
            if (values.null) {
                list->nulls.push_back(true);
                if (isStringElement(type)) list->strings.emplace_back();
                else list->fixed.append(elementSize(type), '\0');
            }
            const uint64_t count = list->nulls.size();
            void * out = count > 0 ? list.get() : nullptr;
            std::memcpy(result, &out, sizeof(out));
            s->lists.push_back(std::move(list));
            return count;
        }
        default:
            return values.counts.size();
    }
}

/// Appends the list of a worker (\p src) to the list at \p slot
static void aggregation_list_merge(void * state, void ** slot, void * src)
{
    if (src == nullptr) return;
    auto * list = static_cast<Aggregation::ArrayList *>(*slot);
    if (list == nullptr) {
        *slot = src;
        return;
    }
    auto & other = *static_cast<Aggregation::ArrayList *>(src);
    list->arrays.insert(list->arrays.end(), other.arrays.begin(), other.arrays.end());
    list->fixed += other.fixed;
    list->strings.insert(list->strings.end(), other.strings.begin(), other.strings.end());
    list->nulls.insert(list->nulls.end(), other.nulls.begin(), other.nulls.end());
}

/// Writes the handle of the array of the list into \p result: the elements, or the arrays in one dimension more (of equal shapes)
static void aggregation_list_result(void * state, uint32_t aggregate, void * listPointer, void * result)
{
    auto * s = static_cast<Aggregation::State *>(state);
    const Sql::SqlType type = s->elementTypes[aggregate];
    Builder builder(type);
    if (listPointer == nullptr) {
        storeHandle(result, builder.finish(s->arena));
        return;
    }
    auto & list = *static_cast<Aggregation::ArrayList *>(listPointer);
    if (s->arrayInputs[aggregate]) {
        const View first(list.arrays.front(), type);
        if (first.count() == 0) throw std::runtime_error("cannot accumulate empty arrays");
        builder.widths = {static_cast<int32_t>(list.arrays.size())};
        builder.lowers = {1};
        for (uint32_t d = 0; d < first.dims(); ++d) {
            builder.widths.push_back(first.width(d));
            builder.lowers.push_back(first.lower(d));
        }
        for (const Handle & h : list.arrays) {
            const View view(h, type);
            bool same = view.dims() == first.dims();
            for (uint32_t d = 0; same && d < view.dims(); ++d) same = view.width(d) == first.width(d);
            if (!same) throw std::runtime_error("cannot accumulate arrays of different dimensionality");
            for (uint32_t i = 0; i < view.count(); ++i) builder.add(view, i);
        }
    } else {
        builder.widths = {static_cast<int32_t>(list.nulls.size())};
        builder.lowers = {1};
        const size_t size = isStringElement(type) ? 0 : elementSize(type);
        for (size_t i = 0; i < list.nulls.size(); ++i) {
            if (list.nulls[i]) builder.addNull();
            else if (isStringElement(type)) builder.addString(list.strings[i]);
            else builder.addFixed(list.fixed.data() + i * size);
        }
    }
    storeHandle(result, builder.finish(s->arena));
}

/// Adds an array to the sum of an aggregate (\p slot: its NumberArray, nullptr before the first)
static void aggregation_array_add(void * state, uint32_t aggregate, void ** slot, const void * handle)
{
    auto * s = static_cast<Aggregation::State *>(state);
    auto * sum = static_cast<NumberArray *>(*slot);
    if (sum != nullptr) {
        addNumbers(*sum, loadHandle(handle), s->elementTypes[aggregate]);
        return;
    }
    auto numbers = std::make_unique<NumberArray>(toNumbers(loadHandle(handle), s->elementTypes[aggregate]));
    std::lock_guard<std::mutex> lock(s->arraysLatch); // the workers of a parallel scan
    s->arrays.push_back(std::move(numbers));
    *slot = s->arrays.back().get();
}

/// Adds the sum of arrays \p src (of a worker) to the sum at \p slot
static void aggregation_array_merge(void * state, void ** slot, void * src)
{
    if (src == nullptr) return;
    auto * sum = static_cast<NumberArray *>(*slot);
    if (sum == nullptr) {
        *slot = src;
        return;
    }
    addNumbers(*sum, *static_cast<NumberArray *>(src));
}

/// A hash table per worker (at the start of an execution)
static void aggregation_create_tables(void * state)
{
    auto * s = static_cast<Aggregation::State *>(state);
    s->tables.clear();
    for (size_t w = 0; w < s->workers; ++w) s->tables.push_back(std::make_unique<Hashtable>());
}

static void * aggregation_table(void * state, uint64_t worker)
{
    return static_cast<Aggregation::State *>(state)->tables[worker].get();
}

static void aggregation_free_tables(void * state)
{
    static_cast<Aggregation::State *>(state)->tables.clear();
}

/// Writes the handle of the sum (or the average) of an aggregate of arrays into \p result
static void aggregation_array_result(void * state, void * sum, uint64_t count, bool average, void * result)
{
    auto * s = static_cast<Aggregation::State *>(state);
    NumberArray numbers = sum != nullptr ? *static_cast<NumberArray *>(sum) : NumberArray();
    if (average && count > 0) for (double & x : numbers.values) x /= static_cast<double>(count);
    storeHandle(result, fromNumbers(numbers, s->arena));
}

/// Frees the sums of arrays of the last execution
static void aggregation_reset(void * state)
{
    static_cast<Aggregation::State *>(state)->arrays.clear();
    static_cast<Aggregation::State *>(state)->lists.clear();
    static_cast<Aggregation::State *>(state)->values.clear();
}

/// \returns The next node of the bucket with the hash, or nullptr
static void * aggregation_next(void * node, uint64_t hash)
{
    for (auto * n = static_cast<Hashtable::Node *>(node)->next; n != nullptr; n = n->next) {
        if (n->hashCode == hash) return n;
    }
    return nullptr;
}

static void aggregation_overflow()
{
    throw std::runtime_error("numeric field overflow in an aggregate");
}

static bool isInteger(Sql::SqlType type)
{
    using ID = Sql::SqlType::TypeID;
    return type.typeID == ID::IntegerID || type.typeID == ID::LongIntegerID || type.typeID == ID::NumericID;
}

Aggregation::Aggregation(const logical_operator_t & logicalOperator, std::unique_ptr<Operator> input, QueryContext & queryContext) :
        UnaryOperator(logicalOperator, std::move(input), queryContext)
{
    auto & context = _codeGen.getLLVMContext();
    llvm::Type * i64 = llvm::Type::getInt64Ty(context);
    std::vector<llvm::Type *> members;
    for (auto & key : logical()._keys) {
        _keyTypes.push_back(key.input->sqlType);
        members.push_back(Sql::toLLVMTy(key.input->sqlType));
    }
    // per aggregate: { count, state }
    for (auto & aggregate : logical()._aggregates) {
        Sql::SqlType input = aggregate.input != nullptr ? Sql::toNotNullableTy(aggregate.input->sqlType) : Sql::getIntegerTy();
        _inputTypes.push_back(input);
        llvm::Type * state = i64;
        if (countsValues(_inputTypes.size() - 1) || aggregate.function == Function::ArrayAgg) {
            state = llvm::PointerType::getUnqual(context);
        } else if (aggregate.function == Function::Sum || aggregate.function == Function::Avg) {
            if (input.typeID == Sql::SqlType::TypeID::ArrayID) state = llvm::PointerType::getUnqual(context);
            else if (input.typeID == Sql::SqlType::TypeID::DoubleID) state = llvm::Type::getDoubleTy(context);
            else state = llvm::Type::getInt128Ty(context);
        } else if (aggregate.function == Function::Min || aggregate.function == Function::Max) {
            state = Sql::toLLVMTy(input);
        }
        members.push_back(llvm::StructType::get(context, {i64, state}));
    }
    _groupType = llvm::StructType::create(context, members, "aggregationGroup");
    _groupSize = _codeGen.getCurrentModuleGen().getDataLayout().getTypeAllocSize(_groupType);
}

Aggregation::~Aggregation()
{ }

const Logical::Aggregation & Aggregation::logical() const
{
    return static_cast<const Logical::Aggregation &>(_logicalOperator);
}

llvm::Value * Aggregation::field(cg_voidptr_t group, unsigned index)
{
    return _codeGen->CreateStructGEP(_groupType, group.getValue(), index);
}

size_t Aggregation::workerStride() const
{
    return (_groupSize + 63) / 64 * 64;
}

llvm::Value * Aggregation::workerGroups()
{
    // aligned to a cache line (the vector holds one stride more)
    const uintptr_t address = (reinterpret_cast<uintptr_t>(_state->groups.data()) + 63) / 64 * 64;
    return cg_voidptr_t::fromRawPointer(reinterpret_cast<uint8_t *>(address)).getValue();
}

void Aggregation::forEachWorker(const std::function<void(llvm::Value *)> & body)
{
    auto & funcGen = _codeGen.getCurrentFunctionGen();
    LoopGen loop(funcGen, {{"worker", cg_size_t(0ul)}});
    cg_size_t worker(loop.getLoopVar(0));
    {
        LoopBodyGen bodyGen(loop);
        body(worker.getValue());
    }
    cg_size_t next = worker + 1ul;
    loop.loopDone(_codeGen->CreateICmpULT(next.getValue(), _codeGen->getInt64(_state->workers)), {next});
}

llvm::Value * Aggregation::statePointer()
{
    return cg_voidptr_t::fromRawPointer(_state).getValue();
}

bool Aggregation::parallelInput() const
{
    return fromParallelSource(child.get());
}

void Aggregation::produce()
{
    auto owned = std::make_unique<State>();
    _state = owned.get();
    _context.executionContext.acquireResource(std::move(owned));
    _state->arena = createQueryArena();
    for (auto & type : _inputTypes) {
        _state->elementTypes.push_back(type.typeID == Sql::SqlType::TypeID::ArrayID ? Sql::getElementTy(type) : type);
        _state->arrayInputs.push_back(type.typeID == Sql::SqlType::TypeID::ArrayID);
    }
    _parallel = parallelInput();
    _state->workers = _parallel ? Parallel::threads : 1;

    llvm::FunctionType * stateTy = llvm::FunctionType::get(_codeGen->getVoidTy(), {cg_voidptr_t::getType()}, false);
    llvm::Value * zero = _codeGen->getInt8(0);
    if (logical()._keys.empty()) {
        // one group, in the entry block, cleared at each execution (also in a loop); one per worker of a parallel scan
        _singleGroup = Sql::genEntryAlloca(_groupType);
        LLVMCompat::createMemSet(_codeGen.getIRBuilder(), _singleGroup, zero, cg_size_t(_groupSize).getValue());
        if (_parallel) {
            // the groups of the workers on cache lines of their own
            _state->groups.resize((_state->workers + 1) * workerStride());
            llvm::Value * groups = workerGroups();
            LLVMCompat::createMemSet(_codeGen.getIRBuilder(), groups, zero, cg_size_t(_state->workers * workerStride()).getValue());
            child->produce();
            forEachWorker([&](llvm::Value * w) {
                merge(cg_voidptr_t(_singleGroup), cg_voidptr_t(_codeGen->CreateGEP(_codeGen->getInt8Ty(), groups, _codeGen->CreateMul(w, _codeGen->getInt64(workerStride())))));
            });
        } else {
            child->produce();
        }
        emitGroup(cg_voidptr_t(_singleGroup));
    } else {
        _hashTable = genHashtableCreateCall();
        if (_parallel) {
            _codeGen.CreateCall(&aggregation_create_tables, stateTy, {statePointer()});
            child->produce();
            // the groups of the workers into one table
            llvm::FunctionType * tableTy = llvm::FunctionType::get(cg_voidptr_t::getType(), {cg_voidptr_t::getType(), _codeGen->getInt64Ty()}, false);
            forEachWorker([&](llvm::Value * w) {
                cg_voidptr_t table(_codeGen.CreateCall(&aggregation_table, tableTy, {statePointer(), w}));
                genHashtableIter(table, [&](cg_voidptr_t node) {
                    cg_voidptr_t src = genHashtableGetUserDataPtr(node);
                    std::vector<Sql::value_op_t> keys;
                    for (size_t k = 0; k < _keyTypes.size(); ++k) keys.push_back(Sql::Value::load(field(src, static_cast<unsigned>(k)), _keyTypes[k]));
                    cg_hash_t h(_codeGen->CreateLoad(_codeGen->getInt64Ty(), (node + sizeof(void *)).getValue()));
                    cg_voidptr_t found = lookup(_hashTable, keys, h);
                    IfGen absent(found.isNullPtr());
                    {
                        cg_voidptr_t dst = genHashtableGetUserDataPtr(genHashtableInsertCall(_hashTable, h, cg_size_t(_groupSize)));
                        LLVMCompat::createMemCpy(_codeGen.getIRBuilder(), dst.getValue(), src.getValue(), _groupSize);
                    }
                    absent.Else();
                    {
                        merge(genHashtableGetUserDataPtr(found), src);
                    }
                    absent.EndIf();
                });
            });
            _codeGen.CreateCall(&aggregation_free_tables, stateTy, {statePointer()});
        } else {
            child->produce();
        }
        genHashtableIter(_hashTable, [&](cg_voidptr_t node) { emitGroup(genHashtableGetUserDataPtr(node)); });
        genHashtableFreeCall(_hashTable);
    }
    _codeGen.CreateCall(&aggregation_reset, stateTy, {statePointer()});
}

Sql::value_op_t Aggregation::keyValue(const Sql::Value & value, Sql::SqlType type) const
{
    if (type.nullable && !Sql::isNullable(value)) return Sql::NullableValue::create(value, cg_bool_t(false));
    return value.clone();
}

cg_hash_t Aggregation::hash(const std::vector<Sql::value_op_t> & keys)
{
    cg_hash_t h = keys[0]->hash();
    for (size_t k = 1; k < keys.size(); ++k) h = Sql::genHashCombine(h, keys[k]->hash());
    return h;
}

cg_bool_t Aggregation::keysEqual(cg_voidptr_t group, const std::vector<Sql::value_op_t> & keys)
{
    llvm::Value * equal = _codeGen->getInt1(true);
    for (size_t k = 0; k < keys.size(); ++k) {
        Sql::value_op_t stored = Sql::Value::load(field(group, static_cast<unsigned>(k)), _keyTypes[k]);
        if (!_keyTypes[k].nullable) {
            equal = _codeGen->CreateAnd(equal, stored->equals(*keys[k]));
            continue;
        }
        // NULL equals NULL here; the values compare only if neither is NULL
        auto & a = static_cast<const Sql::NullableValue &>(*stored);
        auto & b = static_cast<const Sql::NullableValue &>(*keys[k]);
        cg_bool_t bothNull = a.isNull() && b.isNull();
        PhiNode<llvm::Value> result(bothNull, "keyEqual");
        IfGen bothValues(!a.isNull() && !b.isNull());
        {
            result = a.getValue().equals(b.getValue());
        }
        bothValues.EndIf();
        equal = _codeGen->CreateAnd(equal, result.get());
    }
    return cg_bool_t(equal);
}

cg_voidptr_t Aggregation::lookup(cg_voidptr_t table, const std::vector<Sql::value_op_t> & keys, cg_hash_t h)
{
    // a node of the hash, whose keys are equal
    auto & funcGen = _codeGen.getCurrentFunctionGen();
    llvm::Type * ptrTy = cg_voidptr_t::getType();
    llvm::Value * found = Sql::genEntryAlloca(ptrTy);
    llvm::Value * null = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptrTy));
    _codeGen->CreateStore(null, found);
    cg_voidptr_t first = genHashtableLookupCall(table, h);
    LoopGen chain(funcGen, !first.isNullPtr(), {{"node", first}});
    cg_voidptr_t node(chain.getLoopVar(0));
    cg_voidptr_t next;
    {
        LoopBodyGen body(chain);
        IfGen match(funcGen, keysEqual(genHashtableGetUserDataPtr(node), keys), {{"next", cg_voidptr_t(null)}});
        {
            _codeGen->CreateStore(node.getValue(), found);
            match.setVar(0, null);
        }
        match.Else();
        {
            llvm::FunctionType * nextTy = llvm::FunctionType::get(ptrTy, {ptrTy, _codeGen->getInt64Ty()}, false);
            match.setVar(0, _codeGen.CreateCall(&aggregation_next, nextTy, {node.getValue(), h.getValue()}));
        }
        match.EndIf();
        next = cg_voidptr_t(match.getResult(0));
    }
    chain.loopDone(!next.isNullPtr(), {next});
    return cg_voidptr_t(_codeGen->CreateLoad(ptrTy, found));
}

cg_voidptr_t Aggregation::group(cg_voidptr_t table, const std::vector<Sql::value_op_t> & keys, cg_hash_t h)
{
    auto & funcGen = _codeGen.getCurrentFunctionGen();
    llvm::Value * null = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(cg_voidptr_t::getType()));
    cg_voidptr_t found = lookup(table, keys, h);
    IfGen absent(funcGen, found.isNullPtr(), {{"group", cg_voidptr_t(null)}});
    {
        // a new group: its keys, and the aggregates of no values
        cg_voidptr_t created = genHashtableGetUserDataPtr(genHashtableInsertCall(table, h, cg_size_t(_groupSize)));
        LLVMCompat::createMemSet(_codeGen.getIRBuilder(), created.getValue(), _codeGen->getInt8(0), cg_size_t(_groupSize).getValue());
        for (size_t k = 0; k < keys.size(); ++k) keys[k]->store(field(created, static_cast<unsigned>(k)));
        absent.setVar(0, created.getValue());
    }
    absent.Else();
    {
        absent.setVar(0, genHashtableGetUserDataPtr(found).getValue());
    }
    absent.EndIf();
    return cg_voidptr_t(absent.getResult(0));
}

void Aggregation::consume(const iu_value_mapping_t & values, const Operator & src)
{
    // in the workers of a parallel scan, the groups of the worker
    const bool worker = _parallel && _context.parallelPipeline;
    llvm::Value * index = worker ? _codeGen.getCurrentFunctionGen().getArg(2) : nullptr;
    if (logical()._keys.empty()) {
        if (!worker) {
            update(cg_voidptr_t(_singleGroup), values);
            return;
        }
        llvm::Value * offset = _codeGen->CreateMul(index, _codeGen->getInt64(workerStride()));
        update(cg_voidptr_t(_codeGen->CreateGEP(_codeGen->getInt8Ty(), workerGroups(), offset)), values);
        return;
    }
    std::vector<Sql::value_op_t> keys;
    for (size_t k = 0; k < logical()._keys.size(); ++k) keys.push_back(keyValue(*values.at(logical()._keys[k].input), _keyTypes[k]));
    cg_voidptr_t table = _hashTable;
    if (worker) {
        llvm::FunctionType * tableTy = llvm::FunctionType::get(cg_voidptr_t::getType(), {cg_voidptr_t::getType(), _codeGen->getInt64Ty()}, false);
        table = cg_voidptr_t(_codeGen.CreateCall(&aggregation_table, tableTy, {statePointer(), index}));
    }
    update(group(table, keys, hash(keys)), values);
}

void Aggregation::merge(cg_voidptr_t dst, cg_voidptr_t src)
{
    auto & context = _codeGen.getLLVMContext();
    llvm::Type * i64 = llvm::Type::getInt64Ty(context);
    const size_t keyCount = logical()._keys.size();
    for (size_t a = 0; a < logical()._aggregates.size(); ++a) {
        const auto & aggregate = logical()._aggregates[a];
        const unsigned index = static_cast<unsigned>(keyCount + a);
        llvm::StructType * entryTy = llvm::cast<llvm::StructType>(_groupType->getElementType(index));
        llvm::Value * dstCount = _codeGen->CreateStructGEP(entryTy, field(dst, index), 0);
        llvm::Value * srcCount = _codeGen->CreateStructGEP(entryTy, field(src, index), 0);
        llvm::Value * dstState = _codeGen->CreateStructGEP(entryTy, field(dst, index), 1);
        llvm::Value * srcState = _codeGen->CreateStructGEP(entryTy, field(src, index), 1);
        llvm::Value * before = _codeGen->CreateLoad(i64, dstCount);
        llvm::Value * added = _codeGen->CreateLoad(i64, srcCount);
        const Sql::SqlType type = _inputTypes[a];
        if (countsValues(a) || aggregate.function == Function::ArrayAgg) {
            llvm::FunctionType * mergeTy = llvm::FunctionType::get(_codeGen->getVoidTy(), {cg_voidptr_t::getType(), cg_voidptr_t::getType(), cg_voidptr_t::getType()}, false);
            _codeGen.CreateCall(countsValues(a) ? &aggregation_values_merge : &aggregation_list_merge, mergeTy, {statePointer(), dstState, _codeGen->CreateLoad(cg_voidptr_t::getType(), srcState)});
        } else if (aggregate.function == Function::Sum || aggregate.function == Function::Avg) {
            if (type.typeID == Sql::SqlType::TypeID::ArrayID) {
                llvm::FunctionType * mergeTy = llvm::FunctionType::get(_codeGen->getVoidTy(),
                        {cg_voidptr_t::getType(), cg_voidptr_t::getType(), cg_voidptr_t::getType()}, false);
                _codeGen.CreateCall(&aggregation_array_merge, mergeTy, {statePointer(), dstState, _codeGen->CreateLoad(cg_voidptr_t::getType(), srcState)});
            } else {
                llvm::Type * stateTy = entryTy->getElementType(1);
                llvm::Value * x = _codeGen->CreateLoad(stateTy, dstState), * y = _codeGen->CreateLoad(stateTy, srcState);
                _codeGen->CreateStore(stateTy->isDoubleTy() ? _codeGen->CreateFAdd(x, y) : _codeGen->CreateAdd(x, y), dstState);
            }
        } else if (aggregate.function == Function::Min || aggregate.function == Function::Max) {
            // the value of the worker, if it has one and the group has none or a greater (less) one
            IfGen some(_codeGen->CreateICmpNE(added, _codeGen->getInt64(0)));
            {
                Sql::value_op_t candidate = Sql::Value::load(srcState, type);
                IfGen none(_codeGen->CreateICmpEQ(before, _codeGen->getInt64(0)));
                {
                    candidate->store(dstState);
                }
                none.Else();
                {
                    Sql::value_op_t best = Sql::Value::load(dstState, type);
                    IfGen better(candidate->compare(*best, aggregate.function == Function::Min ? Sql::ComparisonMode::less : Sql::ComparisonMode::gtr));
                    {
                        candidate->store(dstState);
                    }
                    better.EndIf();
                }
                none.EndIf();
            }
            some.EndIf();
        }
        _codeGen->CreateStore(_codeGen->CreateAdd(before, added), dstCount);
    }
}

bool Aggregation::countsValues(size_t aggregate) const
{
    const auto & a = logical()._aggregates[aggregate];
    return a.function == Function::Mode || a.distinct;
}

template<typename F>
void Aggregation::addToRuntime(F * function, size_t aggregate, const Sql::Value & input, llvm::Value * slot)
{
    const Sql::Value & value = Sql::isNullable(input) ? static_cast<const Sql::NullableValue &>(input).getValue() : input;
    llvm::Value * null = _codeGen->getInt1(false);
    if (Sql::isNullable(input)) { cg_bool_t isNull = static_cast<const Sql::NullableValue &>(input).isNull(); null = isNull; }
    llvm::Value * stored;
    if (_inputTypes[aggregate].typeID == Sql::SqlType::TypeID::ArrayID) {
        stored = static_cast<const Sql::Array &>(value).spill();
    } else {
        stored = Sql::genEntryAlloca(Sql::toLLVMTy(_inputTypes[aggregate]));
        value.store(stored);
    }
    llvm::FunctionType * addTy = llvm::FunctionType::get(_codeGen->getVoidTy(),
            {cg_voidptr_t::getType(), _codeGen->getInt32Ty(), cg_voidptr_t::getType(), cg_voidptr_t::getType(), _codeGen->getInt1Ty()}, false);
    _codeGen.CreateCall(function, addTy, {statePointer(), _codeGen->getInt32(static_cast<uint32_t>(aggregate)), slot,
            _codeGen->CreatePointerCast(stored, cg_voidptr_t::getType()), null});
}

void Aggregation::update(cg_voidptr_t group, const iu_value_mapping_t & values)
{
    auto & context = _codeGen.getLLVMContext();
    llvm::Type * i64 = llvm::Type::getInt64Ty(context);
    const size_t keyCount = logical()._keys.size();
    for (size_t a = 0; a < logical()._aggregates.size(); ++a) {
        const auto & aggregate = logical()._aggregates[a];
        llvm::Value * entry = field(group, static_cast<unsigned>(keyCount + a));
        llvm::StructType * entryTy = llvm::cast<llvm::StructType>(_groupType->getElementType(static_cast<unsigned>(keyCount + a)));
        llvm::Value * countPtr = _codeGen->CreateStructGEP(entryTy, entry, 0);
        llvm::Value * statePtr = _codeGen->CreateStructGEP(entryTy, entry, 1);
        auto increment = [&]() {
            llvm::Value * count = _codeGen->CreateLoad(i64, countPtr);
            _codeGen->CreateStore(_codeGen->CreateAdd(count, _codeGen->getInt64(1)), countPtr);
        };
        if (aggregate.function == Function::CountAll) {
            increment();
            continue;
        }
        if (countsValues(a)) {
            addToRuntime(&aggregation_value_add, a, *values.at(aggregate.input), statePtr);
            increment();
            continue;
        }
        if (aggregate.function == Function::ArrayAgg) {
            // NULLs too, as NULL elements
            addToRuntime(&aggregation_list_add, a, *values.at(aggregate.input), statePtr);
            increment();
            continue;
        }
        // NULLs are skipped
        const Sql::Value & input = *values.at(aggregate.input);
        std::unique_ptr<IfGen> present;
        const Sql::Value * value = &input;
        if (Sql::isNullable(input)) {
            auto & nullable = static_cast<const Sql::NullableValue &>(input);
            present = std::make_unique<IfGen>(!nullable.isNull());
            value = &nullable.getValue();
        }
        const Sql::SqlType type = _inputTypes[a];
        switch (aggregate.function) {
            case Function::Count:
                break;
            case Function::Sum:
            case Function::Avg:
                if (type.typeID == Sql::SqlType::TypeID::ArrayID) {
                    llvm::FunctionType * addTy = llvm::FunctionType::get(_codeGen->getVoidTy(),
                            {cg_voidptr_t::getType(), _codeGen->getInt32Ty(), cg_voidptr_t::getType(), cg_voidptr_t::getType()}, false);
                    _codeGen.CreateCall(&aggregation_array_add, addTy, {cg_voidptr_t::fromRawPointer(_state).getValue(),
                            _codeGen->getInt32(static_cast<uint32_t>(a)), statePtr, static_cast<const Sql::Array &>(*value).spill()});
                } else if (type.typeID == Sql::SqlType::TypeID::DoubleID) {
                    llvm::Value * sum = _codeGen->CreateLoad(_codeGen->getDoubleTy(), statePtr);
                    _codeGen->CreateStore(_codeGen->CreateFAdd(sum, value->getLLVMValue()), statePtr);
                } else {
                    llvm::Type * i128 = llvm::Type::getInt128Ty(context);
                    llvm::Value * sum = _codeGen->CreateLoad(i128, statePtr);
                    _codeGen->CreateStore(_codeGen->CreateAdd(sum, _codeGen->CreateSExt(value->getLLVMValue(), i128)), statePtr);
                }
                break;
            case Function::Min:
            case Function::Max: {
                // the first value, or one that is less (greater)
                llvm::Value * count = _codeGen->CreateLoad(i64, countPtr);
                IfGen first(_codeGen->CreateICmpEQ(count, _codeGen->getInt64(0)));
                {
                    value->store(statePtr);
                }
                first.Else();
                {
                    Sql::value_op_t best = Sql::Value::load(statePtr, type);
                    IfGen better(value->compare(*best, aggregate.function == Function::Min ? Sql::ComparisonMode::less : Sql::ComparisonMode::gtr));
                    {
                        value->store(statePtr);
                    }
                    better.EndIf();
                }
                first.EndIf();
                break;
            }
            case Function::CountAll:
            default:
                break;
        }
        increment();
        if (present) present->EndIf();
    }
}

void Aggregation::emitGroup(cg_voidptr_t group)
{
    auto & context = _codeGen.getLLVMContext();
    llvm::Type * i64 = llvm::Type::getInt64Ty(context);
    iu_value_mapping_t values;
    std::vector<Sql::value_op_t> owned;
    const size_t keyCount = logical()._keys.size();
    for (size_t k = 0; k < keyCount; ++k) {
        owned.push_back(Sql::Value::load(field(group, static_cast<unsigned>(k)), _keyTypes[k]));
        values[logical()._keys[k].output] = owned.back().get();
    }
    for (size_t a = 0; a < logical()._aggregates.size(); ++a) {
        const auto & aggregate = logical()._aggregates[a];
        const Sql::SqlType input = _inputTypes[a];
        const Sql::SqlType result = aggregate.output->sqlType;
        const Sql::SqlType plain = Sql::toNotNullableTy(result);
        llvm::Value * entry = field(group, static_cast<unsigned>(keyCount + a));
        llvm::StructType * entryTy = llvm::cast<llvm::StructType>(_groupType->getElementType(static_cast<unsigned>(keyCount + a)));
        llvm::Value * count = _codeGen->CreateLoad(i64, _codeGen->CreateStructGEP(entryTy, entry, 0));
        llvm::Value * statePtr = _codeGen->CreateStructGEP(entryTy, entry, 1);
        const bool average = aggregate.function == Function::Avg;
        Sql::value_op_t value;
        if (countsValues(a)) {
            // the state of the aggregate over the counted values, in place of them
            llvm::Type * stateTy = aggregate.function == Function::Mode ? Sql::toLLVMTy(plain) : aggregate.function == Function::ArrayAgg ? cg_voidptr_t::getType() :
                                   input.typeID == Sql::SqlType::TypeID::DoubleID ? _codeGen->getDoubleTy() : llvm::cast<llvm::Type>(llvm::Type::getInt128Ty(context));
            llvm::Value * slot = Sql::genEntryAlloca(stateTy);
            llvm::FunctionType * valuesTy = llvm::FunctionType::get(i64, {cg_voidptr_t::getType(), _codeGen->getInt32Ty(), _codeGen->getInt32Ty(), _codeGen->getInt1Ty(),
                    cg_voidptr_t::getType(), cg_voidptr_t::getType()}, false);
            count = _codeGen.CreateCall(&aggregation_values_result, valuesTy, {statePointer(), _codeGen->getInt32(static_cast<uint32_t>(a)),
                    _codeGen->getInt32(static_cast<uint32_t>(aggregate.function)), _codeGen->getInt1(aggregate.descending),
                    _codeGen->CreateLoad(cg_voidptr_t::getType(), statePtr), slot});
            statePtr = slot;
        }
        if (aggregate.function == Function::CountAll || aggregate.function == Function::Count) {
            value = Sql::Value::fromRawValues({count}, plain);
        } else if (aggregate.function == Function::Mode) {
            value = Sql::Value::load(statePtr, plain);
        } else if (aggregate.function == Function::ArrayAgg) {
            llvm::Value * slot = Sql::genEntryAlloca(Sql::toLLVMTy(plain));
            llvm::FunctionType * resultTy = llvm::FunctionType::get(_codeGen->getVoidTy(),
                    {cg_voidptr_t::getType(), _codeGen->getInt32Ty(), cg_voidptr_t::getType(), cg_voidptr_t::getType()}, false);
            _codeGen.CreateCall(&aggregation_list_result, resultTy, {statePointer(), _codeGen->getInt32(static_cast<uint32_t>(a)),
                    _codeGen->CreateLoad(cg_voidptr_t::getType(), statePtr), slot});
            value = Sql::Value::load(slot, plain);
        } else if (aggregate.function == Function::Min || aggregate.function == Function::Max) {
            // bigints become numerics of the same representation
            value = Sql::Value::load(statePtr, isInteger(plain) && isInteger(input) ? plain : input);
        } else if (input.typeID == Sql::SqlType::TypeID::ArrayID) {
            llvm::Value * slot = Sql::genEntryAlloca(Sql::toLLVMTy(plain));
            llvm::Value * sum = _codeGen->CreateLoad(cg_voidptr_t::getType(), statePtr);
            llvm::FunctionType * resultTy = llvm::FunctionType::get(_codeGen->getVoidTy(),
                    {cg_voidptr_t::getType(), cg_voidptr_t::getType(), i64, _codeGen->getInt1Ty(), cg_voidptr_t::getType()}, false);
            _codeGen.CreateCall(&aggregation_array_result, resultTy, {cg_voidptr_t::fromRawPointer(_state).getValue(), sum, count,
                    _codeGen->getInt1(average), slot});
            value = Sql::Value::load(slot, plain);
        } else if (input.typeID == Sql::SqlType::TypeID::DoubleID) {
            llvm::Value * sum = _codeGen->CreateLoad(_codeGen->getDoubleTy(), statePtr);
            if (average) {
                // a group without values is NULL: no division by zero
                llvm::Value * divisor = _codeGen->CreateUIToFP(_codeGen->CreateSelect(_codeGen->CreateICmpEQ(count, _codeGen->getInt64(0)),
                                                                                      _codeGen->getInt64(1), count), _codeGen->getDoubleTy());
                sum = _codeGen->CreateFDiv(sum, divisor);
            }
            value = Sql::Value::fromRawValues({sum}, plain);
        } else {
            llvm::Type * i128 = llvm::Type::getInt128Ty(context);
            llvm::Value * sum = _codeGen->CreateLoad(i128, statePtr);
            if (average) {
                llvm::Value * divisor = _codeGen->CreateSelect(_codeGen->CreateICmpEQ(count, _codeGen->getInt64(0)), _codeGen->getInt64(1), count);
                sum = _codeGen->CreateSDiv(sum, _codeGen->CreateZExt(divisor, i128));
            }
            // the result in 64 bits (an integer average in 32)
            llvm::Type * resultTy = Sql::toLLVMTy(plain);
            const unsigned bits = resultTy->getIntegerBitWidth();
            llvm::Value * low = _codeGen->CreateTrunc(sum, resultTy);
            IfGen overflow(_codeGen->CreateICmpNE(_codeGen->CreateSExt(low, i128), sum));
            {
                llvm::FunctionType * overflowTy = llvm::FunctionType::get(_codeGen->getVoidTy(), {}, false);
                _codeGen.CreateCall(&aggregation_overflow, overflowTy);
            }
            overflow.EndIf();
            (void) bits;
            value = Sql::Value::fromRawValues({low}, plain);
        }
        if (result.nullable) value = Sql::NullableValue::create(std::move(value), cg_bool_t(_codeGen->CreateICmpEQ(count, _codeGen->getInt64(0))));
        owned.push_back(std::move(value));
        values[aggregate.output] = owned.back().get();
    }
    emit(values);
}

} // end namespace Physical
} // end namespace Algebra
