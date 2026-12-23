#include "foundations/Snapshot.hpp"

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <type_traits>

#include <fcntl.h>
#include <unistd.h>

#include <boost/dynamic_bitset.hpp>

#include "foundations/Database.hpp"
#include "foundations/StringPool.hpp"
#include "foundations/ForeignKeys.hpp"
#include "foundations/PrimaryKeys.hpp"
#include "foundations/version_management.hpp"
#include "runtime/Array.hpp"
#include "runtime/SqlValues.hpp"
#include "semanticAnalyser/Lambda.hpp"
#include "sql/SqlTuple.hpp"

using Sql::SqlType;
using TypeID = Sql::SqlType::TypeID;

namespace {

const char magic[8] = {'T', 'A', 'R', 'D', 'I', 'S', 'D', 'B'};
constexpr uint32_t formatVersion = 2; // 2: the name of the primary key, indexes on several columns, foreign keys at the end; 1 is read too

#if LAZY_MEMBERSHIP
constexpr uint8_t lazyMembership = 1;
#else
constexpr uint8_t lazyMembership = 0;
#endif

static_assert(sizeof(size_t) == 8 && sizeof(uintptr_t) == 8, "snapshots assume 64-bit words");

[[noreturn]] void corrupt(const std::string & what)
{
    throw std::runtime_error("not a valid snapshot: " + what);
}

/// The sizes and layouts of values are those of the data layout of a module
struct ModuleScope {
    ModuleScope()
    {
        if (!getThreadLocalCodeGen().hasModuleGen()) module = std::make_unique<ModuleGen>("SnapshotModule");
    }
    std::unique_ptr<ModuleGen> module;
};

} // namespace

//-----------------------------------------------------------------------------
// Writer and Reader

class Snapshot::Writer {
public:
    explicit Writer(const std::string & path) : _path(path), _out(path, std::ios::binary | std::ios::trunc)
    {
        if (!_out) throw std::runtime_error("could not open file \"" + path + "\" for writing");
        _buffer.reserve(capacity);
    }

    void bytes(const void * data, size_t n)
    {
        if (_buffer.size() + n > capacity) flush();
        if (n >= capacity) {
            _out.write(static_cast<const char *>(data), static_cast<std::streamsize>(n));
        } else {
            _buffer.insert(_buffer.end(), static_cast<const char *>(data), static_cast<const char *>(data) + n);
        }
    }

    template<typename T>
    void pod(T value)
    {
        static_assert(std::is_trivially_copyable<T>::value, "plain data only");
        bytes(&value, sizeof(value));
    }

    void u8(uint8_t value) { pod(value); }
    void u32(uint32_t value) { pod(value); }
    void u64(uint64_t value) { pod(value); }

    void string(std::string_view s)
    {
        u64(s.size());
        bytes(s.data(), s.size());
    }

    template<typename T>
    void vector(const std::vector<T> & v)
    {
        static_assert(std::is_trivially_copyable<T>::value, "plain data only");
        u64(v.size());
        bytes(v.data(), v.size() * sizeof(T));
    }

    void finish()
    {
        flush();
        _out.close();
        if (!_out) throw std::runtime_error("could not write file \"" + _path + "\"");
    }

private:
    static constexpr size_t capacity = size_t(1) << 20;

    void flush()
    {
        _out.write(_buffer.data(), static_cast<std::streamsize>(_buffer.size()));
        if (!_out) throw std::runtime_error("could not write file \"" + _path + "\"");
        _buffer.clear();
    }

    std::string _path;
    std::ofstream _out;
    std::vector<char> _buffer;
};

class Snapshot::Reader {
public:
    explicit Reader(const std::string & path) : _in(path, std::ios::binary)
    {
        if (!_in) throw std::runtime_error("could not open file \"" + path + "\" for reading");
        _in.seekg(0, std::ios::end);
        _remaining = static_cast<uint64_t>(_in.tellg());
        _in.seekg(0, std::ios::beg);
    }

    void bytes(void * data, size_t n)
    {
        if (n > _remaining) corrupt("the file ends early");
        _in.read(static_cast<char *>(data), static_cast<std::streamsize>(n));
        if (static_cast<size_t>(_in.gcount()) != n) corrupt("the file ends early");
        _remaining -= n;
    }

    template<typename T>
    T pod()
    {
        T value;
        bytes(&value, sizeof(value));
        return value;
    }

    uint8_t u8() { return pod<uint8_t>(); }
    uint32_t u32() { return pod<uint32_t>(); }
    uint64_t u64() { return pod<uint64_t>(); }

    /// \returns A count of elements of \p size bytes each, which the rest of the file can hold
    uint64_t count(size_t size = 1)
    {
        const uint64_t n = u64();
        if (n > _remaining / std::max<size_t>(size, 1)) corrupt("a count exceeds the file");
        return n;
    }

    std::string string()
    {
        std::string s(count(), '\0');
        bytes(s.data(), s.size());
        return s;
    }

    template<typename T>
    void vector(std::vector<T> & v)
    {
        v.resize(count(sizeof(T)));
        bytes(v.data(), v.size() * sizeof(T));
    }

    void expectEnd() const
    {
        if (_remaining != 0) corrupt("data after its end");
    }

private:
    std::ifstream _in;
    uint64_t _remaining = 0;
};

//-----------------------------------------------------------------------------
// values

namespace {

void storeType(Snapshot::Writer & out, SqlType type);

/// Text and arrays point into the string pool, and lambdas are addresses; the snapshot holds their bytes (the text of a lambda) instead
bool holdsPointer(SqlType type)
{
    return type.typeID == TypeID::TextID || type.typeID == TypeID::ArrayID || type.typeID == TypeID::LambdaID;
}

/// The bytes of a value that holds a pointer
size_t pointerSize(SqlType type) { return type.typeID == TypeID::LambdaID ? 8 : 16; }

/// A char or varchar holds its length, then up to its capacity of characters (char(1) the character itself)
bool hasLength(SqlType type)
{
    return (type.typeID == TypeID::VarcharID || type.typeID == TypeID::CharID) && !(type.typeID == TypeID::CharID && type.length == 1);
}

/// Clears the characters of a char or varchar after its length
void clearUnused(uint8_t * slot, SqlType type)
{
    const size_t lengthBytes = type.length < 256 ? 1 : type.length < 65536 ? 2 : 4;
    uint32_t length = 0;
    std::memcpy(&length, slot, lengthBytes);
    if (length < type.length) std::memset(slot + lengthBytes + length, 0, type.length - length);
}

/// How a slot of text or an array is stored
enum Kind : uint8_t { InPlace = 0, Outside = 1, Null = 2 };

/// The offsets of the columns in a tuple of all of them, the layout of the tuple data of versions
class Layout {
public:
    explicit Layout(std::vector<SqlType> types) : _types(std::move(types))
    {
        if (_types.empty()) return;
        auto & dataLayout = getThreadLocalCodeGen().getDefaultDataLayout();
        auto * structTy = llvm::cast<llvm::StructType>(Sql::SqlTuple::getType(_types));
        auto * structLayout = dataLayout.getStructLayout(structTy);
        for (unsigned c = 0; c < _types.size(); ++c) {
            _offsets.push_back(structLayout->getElementOffset(c));
            if (holdsPointer(_types[c])) _pointers.push_back(c);
            // a nullable value is the value and its null indicator, then padding
            llvm::Type * type = Sql::toLLVMTy(_types[c]);
            _used.push_back(_types[c].nullable ? dataLayout.getStructLayout(llvm::cast<llvm::StructType>(type))->getElementOffset(1) + 1
                                               : static_cast<size_t>(dataLayout.getTypeStoreSize(type)));
        }
    }

    /// \returns The padding of a tuple of \p size bytes, as (offset, length): bytes no value is stored in, which hold what the memory held before
    std::vector<std::pair<size_t, size_t>> gaps(size_t size) const
    {
        std::vector<std::pair<size_t, size_t>> gaps;
        for (size_t c = 0; c < _types.size() && _offsets[c] < size; ++c) {
            const size_t end = std::min(size, _offsets[c] + _used[c]);
            const size_t next = std::min(size, c + 1 < _types.size() ? _offsets[c + 1] : size);
            if (next > end) gaps.emplace_back(end, next - end);
        }
        return gaps;
    }

    /// \returns The bytes of a tuple of the first \p columns columns (versions written before columns were added)
    size_t size(size_t columns)
    {
        if (columns > _types.size()) corrupt("a version has more columns than its table");
        auto found = _sizes.find(columns);
        if (found != _sizes.end()) return found->second;
        const std::vector<SqlType> prefix(_types.begin(), _types.begin() + columns);
        const size_t size = columns == 0 ? 0 : getThreadLocalCodeGen().getDefaultDataLayout().getTypeAllocSize(Sql::SqlTuple::getType(prefix));
        return _sizes[columns] = size;
    }

    const std::vector<SqlType> & types() const { return _types; }
    const std::vector<size_t> & offsets() const { return _offsets; }
    const std::vector<size_t> & pointers() const { return _pointers; }

private:
    std::vector<SqlType> _types;
    std::vector<size_t> _offsets;
    std::vector<size_t> _pointers;
    std::vector<size_t> _used;
    std::unordered_map<size_t, size_t> _sizes;
};

/// A slot of text or an array: how it is stored, and the bytes outside the slot (in the string pool, which keeps them)
struct Payload {
    Kind kind;
    std::string_view bytes;
};

Payload classify(const uint8_t * slot, SqlType type)
{
    auto value = Native::Sql::Value::load(slot, type);
    const Native::Sql::Value * inner = value.get();
    if (type.nullable) {
        if (static_cast<const Native::Sql::NullableValue &>(*value).isNull()) return {Null, {}};
        inner = &Native::Sql::getAssociatedValue(*value);
    }
    if (type.typeID == TypeID::TextID) {
        auto & text = static_cast<const Native::Sql::Text &>(*inner);
        if (text.isInplace()) return {InPlace, {}};
        return {Outside, text.getView()};
    }
    if (type.typeID == TypeID::LambdaID) {
        auto * lambda = reinterpret_cast<const Lambdas::Lambda *>(static_cast<const Native::Sql::Numeric &>(*inner).value);
        if (lambda == nullptr) return {InPlace, {}}; // the default of a column without NULL
        return {Outside, Lambdas::text(lambda)};
    }
    const auto handle = static_cast<const Native::Sql::Array &>(*inner).value;
    if (handle.data == nullptr) return {InPlace, {}};
    return {Outside, std::string_view(reinterpret_cast<const char *>(handle.data), handle.size())};
}

/// Writes the bytes with the handles of the slots (offset, type) of text and arrays, the unused characters of those of strings and the gaps of each element of \p period bytes cleared, since they differ from run to run, then the payloads of text and arrays
void storeWithPayloads(Snapshot::Writer & out, const uint8_t * data, size_t size, const std::vector<std::pair<size_t, SqlType>> & slots,
                       const std::vector<std::pair<size_t, size_t>> & gaps, size_t period)
{
    if (slots.empty() && gaps.empty()) {
        out.bytes(data, size);
        return;
    }
    std::vector<uint8_t> copy(data, data + size);
    for (size_t element = 0; element < size; element += period) {
        for (auto & [offset, length] : gaps) std::memset(copy.data() + element + offset, 0, length);
    }
    std::vector<Payload> payloads;
    payloads.reserve(slots.size());
    for (auto & [offset, type] : slots) {
        if (hasLength(type)) {
            clearUnused(copy.data() + offset, type);
            continue;
        }
        payloads.push_back(classify(data + offset, type));
        if (payloads.back().kind != InPlace) {
            std::memset(copy.data() + offset, 0, pointerSize(type));
        } else if (type.typeID == TypeID::TextID) {
            const uint8_t length = std::min<uint8_t>(copy[offset], 15); // then the characters
            std::memset(copy.data() + offset + 1 + length, 0, 15 - length);
        }
    }
    out.bytes(copy.data(), size);
    for (auto & payload : payloads) {
        out.u8(payload.kind);
        if (payload.kind == Outside) out.string(payload.bytes);
    }
}

/// Points the slot of text, an array or a lambda at the bytes stored of it as \p kind
void placePayload(uint8_t * slot, SqlType type, uint8_t kind, const std::string & bytes)
{
    if (kind == InPlace) return;
    if (kind == Null) {
        std::memset(slot, 0, pointerSize(type)); // the handle; the null indicator follows it
        return;
    }
    if (kind != Outside) corrupt("an unknown kind of value");
    if (type.typeID == TypeID::LambdaID) {
        const Lambdas::Lambda * lambda = Lambdas::parse(bytes, type.length);
        std::memcpy(slot, &lambda, sizeof(lambda));
        return;
    }
    const size_t n = bytes.size();
    std::unique_ptr<uint8_t[]> data(new uint8_t[std::max<size_t>(n, 1)]);
    std::memcpy(data.get(), bytes.data(), n);
    const uint8_t * begin = StringPool::instance().put(sql_string_t(n, std::move(data))).second.get();
    if (type.typeID == TypeID::TextID) {
        // as Text(begin, end): the leftmost bit tags a string outside the slot
        const uintptr_t words[2] = {reinterpret_cast<uintptr_t>(begin) ^ (uintptr_t(1) << 63), reinterpret_cast<uintptr_t>(begin + n)};
        std::memcpy(slot, words, sizeof(words));
    } else {
        Native::Sql::Arrays::storeHandle(slot, Native::Sql::Arrays::Handle{begin, n});
    }
}

void loadValue(Snapshot::Reader & in, uint8_t * slot, SqlType type)
{
    const uint8_t kind = in.u8();
    placePayload(slot, type, kind, kind == Outside ? in.string() : std::string());
}

/// The bytes of a tuple, then those of its text and arrays
void storeTuple(Snapshot::Writer & out, const uint8_t * data, size_t size, const Layout & layout)
{
    std::vector<std::pair<size_t, SqlType>> slots;
    for (size_t c = 0; c < layout.types().size(); ++c) {
        const SqlType type = layout.types()[c];
        if ((holdsPointer(type) || hasLength(type)) && layout.offsets()[c] + getValueSize(type) <= size) slots.emplace_back(layout.offsets()[c], type);
    }
    out.u64(size);
    storeWithPayloads(out, data, size, slots, layout.gaps(size), std::max<size_t>(size, 1));
}

void loadPointers(Snapshot::Reader & in, uint8_t * data, size_t size, const Layout & layout)
{
    for (size_t c : layout.pointers()) {
        if (layout.offsets()[c] + getValueSize(layout.types()[c]) <= size) loadValue(in, data + layout.offsets()[c], layout.types()[c]);
    }
}

std::vector<uint8_t> loadTuple(Snapshot::Reader & in, const Layout & layout)
{
    std::vector<uint8_t> data(in.count());
    in.bytes(data.data(), data.size());
    loadPointers(in, data.data(), data.size(), layout);
    return data;
}

void storeType(Snapshot::Writer & out, SqlType type)
{
    out.u8(static_cast<uint8_t>(type.typeID));
    out.u32(type.length); // also the layout of a numeric
    out.u8(type.nullable);
    out.u8(type.padding[0]);
    out.u8(type.padding[1]);
    if (type.typeID == TypeID::LambdaID) out.string(Lambdas::signature(type).text); // its id is of this process
}

SqlType loadType(Snapshot::Reader & in)
{
    SqlType type;
    const uint8_t id = in.u8();
    if (id > static_cast<uint8_t>(TypeID::LambdaID)) corrupt("an unknown type");
    type.typeID = static_cast<TypeID>(id);
    type.length = in.u32();
    type.nullable = in.u8() != 0;
    type.padding[0] = in.u8();
    type.padding[1] = in.u8();
    if (type.typeID == TypeID::LambdaID) type.length = Lambdas::parseType(in.string()).length;
    return type;
}

template<typename Map>
auto sortedKeys(const Map & map)
{
    std::vector<typename Map::key_type> keys;
    for (auto & entry : map) keys.push_back(entry.first);
    std::sort(keys.begin(), keys.end());
    return keys;
}

} // namespace

void Snapshot::encodeValue(std::string & out, const Native::Sql::Value & value, SqlType type, size_t size)
{
    std::vector<uint64_t> slot((size + 7) / 8 + 1, 0);
    auto * bytes = reinterpret_cast<uint8_t *>(slot.data());
    value.store(bytes);
    out.append(reinterpret_cast<const char *>(bytes), size);
    if (!holdsPointer(type)) return;
    const Payload payload = classify(bytes, type);
    out.push_back(static_cast<char>(payload.kind));
    if (payload.kind != Outside) return;
    const uint64_t n = payload.bytes.size();
    out.append(reinterpret_cast<const char *>(&n), sizeof(n));
    out.append(payload.bytes.data(), payload.bytes.size());
}

Native::Sql::value_op_t Snapshot::decodeValue(std::string_view & in, SqlType type, size_t size)
{
    auto take = [&](size_t n) {
        if (in.size() < n) corrupt("a value ends early");
        std::string_view taken = in.substr(0, n);
        in.remove_prefix(n);
        return taken;
    };
    std::vector<uint64_t> slot((size + 7) / 8 + 1, 0);
    auto * bytes = reinterpret_cast<uint8_t *>(slot.data());
    std::memcpy(bytes, take(size).data(), size);
    if (holdsPointer(type)) {
        const uint8_t kind = static_cast<uint8_t>(take(1)[0]);
        std::string payload;
        if (kind == Outside) {
            uint64_t n = 0;
            std::memcpy(&n, take(sizeof(n)).data(), sizeof(n));
            payload = std::string(take(n));
        }
        placePayload(bytes, type, kind, payload);
    }
    return Native::Sql::Value::load(bytes, type);
}

//-----------------------------------------------------------------------------
// tables

void Snapshot::storeTable(Writer & out, const Table & table)
{
    out.u64(table._primaryKey.size());
    for (auto & column : table._primaryKey) out.string(column);
    out.string(table._primaryKeyName);

    out.u64(table._columns.size());
    for (auto & [ci, vec] : table._columns) {
        out.string(ci->columnName);
        storeType(out, ci->type);
        out.u8(ci->branchLocal);
        out.u32(ci->addedUnder);
        storeTuple(out, ci->defaultValue.data(), ci->defaultValue.size(), Layout({ci->type}));
        out.u64(ci->replaces);
        out.u64(ci->valid);
        out.string(ci->conversion);
        out.u64(ci->conversionColumns.size());
        for (auto & [name, column] : ci->conversionColumns) {
            out.string(name);
            out.u64(column);
        }
    }
    out.u64(table._columnsByName.size());
    for (auto & name : sortedKeys(table._columnsByName)) {
        out.string(name);
        out.u64(table._columnsByName.at(name));
    }
    out.vector(table._baseSchema);
    out.u64(table._schemas.size());
    for (branch_id_t branch : sortedKeys(table._schemas)) {
        out.u32(branch);
        out.vector(table._schemas.at(branch));
    }

    // the columns in place
    const size_t rows = table._appended;
    if (table.size() != rows || table._version_mgmt_column.size() != rows || table._inPlaceWrites != nullptr) {
        throw std::logic_error("a statement writes the table");
    }
    if (!table._dangling_version_mgmt_column.empty()) throw std::logic_error("dangling tuples are not stored");
    out.u64(rows);
    for (auto & [ci, vec] : table._columns) {
        const size_t size = vec->getElementSize();
        std::vector<std::pair<size_t, SqlType>> slots;
        if (holdsPointer(ci->type) || hasLength(ci->type)) {
            for (size_t row = 0; row < rows; ++row) slots.emplace_back(row * size, ci->type);
        }
#if BUFFER_MANAGEMENT
        // the pages of the column, one after the other
        std::vector<uint8_t> values(rows * size);
        vec->copyOut(0, rows, values.data());
        if (rows > 0) storeWithPayloads(out, values.data(), rows * size, slots, Layout({ci->type}).gaps(size), size);
#else
        if (rows > 0) storeWithPayloads(out, static_cast<const uint8_t *>(vec->front()), rows * size, slots, Layout({ci->type}).gaps(size), size);
#endif
    }

    // the membership, of either kind
    const BranchMembership & membership = table._membership;
    const BitmapTable & bitmap = membership._bitmap;
    out.u32(bitmap._availableCount);
    out.u32(bitmap._columnCount);
    out.u64(bitmap._data->getElementSize());
    out.u64(bitmap._data->size());
    if (bitmap._data->size() > 0) out.bytes(bitmap._data->front(), bitmap._data->size() * bitmap._data->getElementSize());
    out.vector(membership._states);
    out.u64(membership._entries.size());
    for (tid_t tid : sortedKeys(membership._entries)) {
        out.u64(tid);
        auto & entries = membership._entries.at(tid);
        out.u64(entries.size());
        for (auto & entry : entries) {
            out.u32(entry.ident);
            out.u8(entry.value);
        }
    }
    out.u64(membership._branches);

    // the version chains: per tuple its elements from the head, each with the position of the version its branch saw before
    Layout layout(table.getTupleType());
    std::vector<const void *> elements;
    for (auto & owned : table._version_mgmt_column) {
        const VersionEntry * entry = owned.get();
        if (entry == nullptr) {
            out.u8(0); // a row of a temporary table without versions
            continue;
        }
        out.u8(1);
        elements.clear();
        for (const void * element = chain_head(entry); element != nullptr; element = chain_next(entry, element)) elements.push_back(element);
        if (std::find(elements.begin(), elements.end(), entry) == elements.end()) throw std::logic_error("a version entry is not in its chain");
        auto position = [&](const void * element) -> uint64_t {
            auto found = std::find(elements.begin(), elements.end(), element);
            return found != elements.end() ? static_cast<uint64_t>(found - elements.begin()) : UINT64_MAX;
        };
        out.u32(static_cast<uint32_t>(elements.size()));
        for (const void * element : elements) {
            if (element == entry) {
                out.u8('E');
                out.u32(entry->branch_id);
                out.u32(entry->creation_ts);
                out.u32(entry->ident);
                std::vector<boost::dynamic_bitset<>::block_type> blocks;
                boost::to_block_range(entry->branch_visibility, std::back_inserter(blocks));
                out.u64(entry->branch_visibility.size());
                out.vector(blocks);
                out.u64(position(entry->next_in_branch));
            } else {
                auto * storage = static_cast<const VersionedTupleStorage *>(element);
                out.u8('S');
                out.u32(storage->branch_id);
                out.u32(storage->creation_ts);
                out.u32(storage->ident);
                out.u32(storage->columns);
                storeTuple(out, storage->data, layout.size(storage->columns), layout);
                out.u64(position(storage->next_in_branch));
            }
        }
    }

    out.u64(table._writes.size());
    for (auto & tids : table._writes) out.vector(tids);
    out.u64(table._deleted.size());
    for (auto & deleted : table._deleted) {
        std::vector<tid_t> tids(deleted.begin(), deleted.end());
        std::sort(tids.begin(), tids.end());
        out.vector(tids);
    }

    // the indexes and those they inherit, sources first; an inherited one may have been replaced in its branch since
    std::vector<const BranchIndex *> order;
    std::unordered_map<const BranchIndex *, uint64_t> ids;
    std::function<void(const BranchIndex *)> visit = [&](const BranchIndex * index) {
        if (ids.count(index) > 0) return;
        for (auto & source : index->_sources) visit(source.get());
        ids[index] = order.size();
        order.push_back(index);
    };
    for (auto & index : table._indexes) visit(index.get());
    out.u64(order.size());
    for (const BranchIndex * index : order) {
        std::shared_lock<std::shared_mutex> lock(index->_latch);
        out.string(index->name);
        out.u64(index->columns.size());
        for (size_t column : index->columns) out.u64(column);
        out.u32(index->branch);
        out.u8(index->_inherited);
        out.u64(index->_sources.size());
        for (auto & source : index->_sources) out.u64(ids.at(source.get()));
        out.u64(index->_postings.size());
        for (auto & posting : index->_postings) {
            out.string(posting.key);
            out.vector(posting.tids);
        }
    }
    out.u64(table._indexes.size());
    for (auto & index : table._indexes) out.u64(ids.at(index.get()));
}

void Snapshot::loadTable(Reader & in, Table & table, uint32_t version)
{
    table._primaryKey.resize(in.count());
    for (auto & column : table._primaryKey) column = in.string();
    if (version >= 2) table._primaryKeyName = in.string();

    const uint64_t columns = in.count();
    for (uint64_t c = 0; c < columns; ++c) {
        auto ci = std::make_unique<ColumnInformation>();
        ci->columnName = in.string();
        ci->type = loadType(in);
        ci->index = c;
        ci->branchLocal = in.u8() != 0;
        ci->addedUnder = in.u32();
        ci->defaultValue = loadTuple(in, Layout({ci->type}));
        if (ci->defaultValue.size() != getValueSize(ci->type)) corrupt("a default of the wrong size");
        ci->replaces = in.u64();
        ci->valid = in.u64();
        ci->conversion = in.string();
        ci->conversionColumns.resize(in.count());
        for (auto & [name, column] : ci->conversionColumns) {
            name = in.string();
            column = in.u64();
        }
        auto vec = std::make_unique<ColumnStorage>(getValueSize(ci->type));
        ci->column = vec.get();
        table._columns.emplace_back(std::move(ci), std::move(vec));
    }
    for (uint64_t n = in.count(); n > 0; --n) {
        std::string name = in.string();
        const uint64_t column = in.u64();
        if (column >= columns) corrupt("a column out of range");
        table._columnsByName[name] = column;
    }
    in.vector(table._baseSchema);
    for (uint64_t n = in.count(); n > 0; --n) {
        const branch_id_t branch = in.u32();
        in.vector(table._schemas[branch]);
    }

    const uint64_t rows = in.u64();
    table.reserveRows(std::max<size_t>(rows, 1024));
    for (auto & [ci, vec] : table._columns) {
#if BUFFER_MANAGEMENT
        // read into one array, then into the pages
        std::vector<uint8_t> values(rows * vec->getElementSize());
        if (rows > 0) in.bytes(values.data(), values.size());
        if (holdsPointer(ci->type)) {
            for (uint64_t row = 0; row < rows; ++row) loadValue(in, values.data() + row * vec->getElementSize(), ci->type);
        }
        for (uint64_t row = 0; row < rows; ++row) vec->reserve_back();
        vec->copyIn(0, rows, values.data());
#else
        for (uint64_t row = 0; row < rows; ++row) vec->reserve_back();
        if (rows > 0) in.bytes(vec->front(), rows * vec->getElementSize());
        if (!holdsPointer(ci->type)) continue;
        for (uint64_t row = 0; row < rows; ++row) loadValue(in, static_cast<uint8_t *>(vec->at(row)), ci->type);
#endif
    }
    table._appended = rows;
    table._published.store(rows, std::memory_order_release);

    BranchMembership & membership = table._membership;
    BitmapTable & bitmap = membership._bitmap;
    bitmap._availableCount = in.u32();
    bitmap._columnCount = in.u32();
    const uint64_t rowBytes = in.u64();
    const uint64_t bitmapRows = in.count(rowBytes);
    if (rowBytes == 0 || bitmap._availableCount != rowBytes * 8 || bitmap._columnCount > bitmap._availableCount) corrupt("an invalid membership bitmap");
    bitmap._data = std::make_unique<Vector>(rowBytes);
    bitmap._data->reserve(std::max<size_t>(table._capacity, bitmapRows));
    for (uint64_t row = 0; row < bitmapRows; ++row) bitmap._data->reserve_back();
    if (bitmapRows > 0) in.bytes(bitmap._data->front(), bitmapRows * rowBytes);
    in.vector(membership._states);
    membership._states.reserve(table._capacity);
    for (uint64_t n = in.count(); n > 0; --n) {
        const tid_t tid = in.u64();
        auto & entries = membership._entries[tid];
        entries.resize(in.count(5));
        for (auto & entry : entries) {
            entry.ident = in.u32();
            entry.value = in.u8() != 0;
        }
    }
    membership._branches = in.u64();
    if (membership.size() != rows) corrupt("the membership does not cover the rows");

    Layout layout(table.getTupleType());
    std::vector<void *> elements;
    std::vector<uint64_t> previous;
    for (uint64_t row = 0; row < rows; ++row) {
        if (in.u8() == 0) {
            table._version_mgmt_column.emplace_back();
            table._head_ident.push_back(invalid_ident);
#if COMPILED_LINEAGE
            table._head_stamp.push_back(invalid_stamp);
#endif
            continue;
        }
        auto entry = std::make_unique<VersionEntry>();
        const uint32_t count = in.u32();
        elements.assign(count, nullptr);
        previous.assign(count, UINT64_MAX);
        int64_t at = -1;
        try {
            for (uint32_t i = 0; i < count; ++i) {
                const uint8_t kind = in.u8();
                if (kind == 'E') {
                    if (at >= 0) corrupt("two version entries in a chain");
                    at = i;
                    entry->branch_id = in.u32();
                    entry->creation_ts = in.u32();
                    entry->ident = in.u32();
                    const uint64_t bits = in.u64();
                    std::vector<boost::dynamic_bitset<>::block_type> blocks;
                    in.vector(blocks);
                    entry->branch_visibility.resize(bits);
                    if (blocks.size() != entry->branch_visibility.num_blocks()) corrupt("a visibility of the wrong size");
                    boost::from_block_range(blocks.begin(), blocks.end(), entry->branch_visibility);
                    elements[i] = entry.get();
                } else if (kind == 'S') {
                    const branch_id_t branch = in.u32();
                    const branch_id_t creation = in.u32();
                    const ident_t ident = in.u32();
                    const uint32_t stored = in.u32();
                    const size_t size = layout.size(stored);
                    if (in.u64() != size) corrupt("a version of the wrong size");
                    VersionedTupleStorage * storage = allocate_version(size, stored);
                    elements[i] = storage;
                    storage->branch_id = branch;
                    storage->creation_ts = creation;
                    storage->ident = ident;
                    in.bytes(storage->data, size);
                    loadPointers(in, storage->data, size, layout);
                } else {
                    corrupt("an unknown element of a chain");
                }
                previous[i] = in.u64();
                if (previous[i] != UINT64_MAX && previous[i] >= count) corrupt("a version out of its chain");
            }
            if (at < 0) corrupt("a chain without its version entry");
        } catch (...) {
            // the versions read so far go with the table
            void ** link = &entry->next;
            for (void * element : elements) {
                if (element == nullptr || element == entry.get()) continue;
                *link = element;
                link = const_cast<void **>(&static_cast<VersionedTupleStorage *>(element)->next);
            }
            *link = nullptr;
            entry->first = entry.get();
            table._version_mgmt_column.push_back(std::move(entry));
            throw;
        }
        for (uint32_t i = 0; i < count; ++i) {
            void * next = (i + 1 < count) ? elements[i + 1] : nullptr;
            const void * before = previous[i] != UINT64_MAX ? elements[previous[i]] : nullptr;
            if (static_cast<int64_t>(i) == at) {
                entry->next = next;
                entry->next_in_branch = static_cast<VersionedTupleStorage *>(const_cast<void *>(before));
                entry->prev = i > 0 ? elements[i - 1] : nullptr;
            } else {
                auto * storage = static_cast<VersionedTupleStorage *>(elements[i]);
                storage->next = next;
                storage->next_in_branch = before;
            }
        }
        entry->first = elements.front();
        const bool inPlaceHeads = entry->first == entry.get();
        table._head_ident.push_back(inPlaceHeads ? entry->ident : invalid_ident);
#if COMPILED_LINEAGE
        table._head_stamp.push_back(inPlaceHeads ? lineage_stamp(entry->branch_id, entry->creation_ts) : invalid_stamp);
#endif
        table._version_mgmt_column.push_back(std::move(entry));
    }

    table._writes.resize(in.count());
    for (auto & tids : table._writes) in.vector(tids);
    table._deleted.resize(in.count());
    std::vector<tid_t> tids;
    for (auto & deleted : table._deleted) {
        in.vector(tids);
        deleted.insert(tids.begin(), tids.end());
    }

    std::vector<std::shared_ptr<BranchIndex>> indexes(in.count());
    for (size_t i = 0; i < indexes.size(); ++i) {
        std::string name = in.string();
        std::vector<size_t> indexed(version >= 2 ? in.count() : 1);
        for (size_t & column : indexed) {
            column = in.u64();
            if (column >= columns) corrupt("an index on a column out of range");
        }
        const branch_id_t branch = in.u32();
        auto index = std::make_shared<BranchIndex>(std::move(name), std::move(indexed), branch);
        index->_inherited = in.u8() != 0;
        for (uint64_t n = in.count(); n > 0; --n) {
            const uint64_t source = in.u64();
            if (source >= i) corrupt("an index inherits one that follows it");
            index->_sources.push_back(indexes[source]);
        }
        for (uint64_t n = in.count(); n > 0; --n) {
            const std::string key = in.string();
            in.vector(tids);
            for (tid_t tid : tids) index->add(key, tid);
        }
        indexes[i] = std::move(index);
    }
    for (uint64_t n = in.count(); n > 0; --n) {
        const uint64_t id = in.u64();
        if (id >= indexes.size()) corrupt("an index out of range");
        table._indexes.push_back(indexes[id]);
    }
}

//-----------------------------------------------------------------------------
// the database

void Snapshot::store(Database & db, const std::string & path)
{
    std::unique_lock<SharedLatch> catalog(db._catalogLatch);
    write(db, path, false);
}

void Snapshot::write(Database & db, const std::string & path, bool sync)
{
    ModuleScope scope;
    for (auto & [id, branch] : db._branches) {
        if (branch->transaction) throw std::runtime_error("a transaction is open");
    }
    const std::string temporary = path + ".tmp";
    try {
        Writer out(temporary);
        out.bytes(magic, sizeof(magic));
        out.u32(formatVersion);
        out.u8(lazyMembership);

        out.u32(db._next_branch_id);
        out.u64(db._branches.size());
        for (branch_id_t id : sortedKeys(db._branches)) {
            const Branch & branch = *db._branches.at(id);
            out.u32(branch.id);
            out.u32(branch.parent_id);
            out.string(branch.name);
            out.u32(branch.ident);
        }
        out.u64(db._branchMapping.size());
        for (auto & name : sortedKeys(db._branchMapping)) {
            out.string(name);
            out.u32(db._branchMapping.at(name));
        }

        out.vector(db._identParent);
        out.u64(db._identChildren.size());
        for (auto & children : db._identChildren) out.vector(children);
        out.vector(db._identBranch);
        out.vector(db._identL);
        out.vector(db._identR);
        out.vector(db._identNextFree);
        out.vector(db._freeIdents);
        out.u32(db._deadIdent);
        out.u64(db._relabelCount);

        std::unordered_map<const Table *, std::string> names;
        out.u64(db._tables.size());
        for (auto & name : sortedKeys(db._tables)) {
            const Table & table = *db._tables.at(name);
            names[&table] = name;
            out.string(name);
            storeTable(out, table);
        }

        // the bases of merges, of the tables that still exist
        out.u64(db._mergeBases.size());
        for (auto & [pair, tables] : db._mergeBases) {
            out.u32(pair.first);
            out.u32(pair.second);
            std::vector<std::pair<std::string, const Table *>> kept;
            for (auto & [table, bases] : tables) {
                auto name = names.find(table);
                if (name != names.end()) kept.emplace_back(name->second, table);
            }
            std::sort(kept.begin(), kept.end());
            out.u64(kept.size());
            for (auto & [name, table] : kept) {
                out.string(name);
                Layout layout(table->getTupleType());
                auto & bases = tables.at(table);
                out.u64(bases.size());
                for (tid_t tid : sortedKeys(bases)) {
                    out.u64(tid);
                    auto & bytes = bases.at(tid);
                    storeTuple(out, bytes.data(), bytes.size(), layout);
                }
            }
        }

        // the foreign keys
        out.u64(db._foreignKeys.size());
        for (auto & key : db._foreignKeys) {
            out.string(key->name);
            out.string(key->childName);
            out.string(key->parentName);
            for (auto * columns : {&key->columns, &key->referenced}) {
                out.u64(columns->size());
                for (size_t column : *columns) out.u64(column);
            }
            out.u8(static_cast<uint8_t>(key->onDelete));
            out.u8(static_cast<uint8_t>(key->onUpdate));
        }
        out.finish();
        if (sync) syncFile(temporary);
    } catch (...) {
        std::remove(temporary.c_str());
        throw;
    }
    if (std::rename(temporary.c_str(), path.c_str()) != 0) {
        std::remove(temporary.c_str());
        throw std::runtime_error("could not rename \"" + temporary + "\" to \"" + path + "\"");
    }
    if (sync) syncDirectory(path);
}

void Snapshot::syncFile(const std::string & path)
{
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0 || ::fsync(fd) != 0) {
        const std::string error = std::strerror(errno);
        if (fd >= 0) ::close(fd);
        throw std::runtime_error("could not sync \"" + path + "\": " + error);
    }
    ::close(fd);
}

void Snapshot::syncDirectory(const std::string & path)
{
    const size_t slash = path.find_last_of('/');
    syncFile(slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash));
}

bool Snapshot::isSnapshot(const std::string & path)
{
    std::ifstream in(path, std::ios::binary);
    char head[sizeof(magic)];
    return in.read(head, sizeof(head)) && std::memcmp(head, magic, sizeof(magic)) == 0;
}

std::unique_ptr<Database> Snapshot::load(const std::string & path)
{
    Reader in(path);
    ModuleScope scope;
    char head[sizeof(magic)];
    in.bytes(head, sizeof(head));
    if (std::memcmp(head, magic, sizeof(magic)) != 0) corrupt("it does not start with TARDISDB");
    const uint32_t version = in.u32();
    if (version != 1 && version != formatVersion) throw std::runtime_error("the snapshot has another format version");
    if (in.u8() != lazyMembership) {
        throw std::runtime_error(std::string("the snapshot was stored by a build ") + (lazyMembership ? "without" : "with") + " LAZY_MEMBERSHIP");
    }

    auto db = std::make_unique<Database>();
    db->_branches.clear();
    db->_branchMapping.clear();
    db->_next_branch_id = in.u32();
    for (uint64_t n = in.count(); n > 0; --n) {
        auto branch = std::make_unique<Branch>();
        branch->id = in.u32();
        branch->parent_id = in.u32();
        branch->name = in.string();
        branch->ident = in.u32();
        if (branch->id >= db->_next_branch_id) corrupt("a branch out of range");
        db->_branches[branch->id] = std::move(branch);
    }
    if (db->_branches.count(master_branch_id) == 0) corrupt("no root branch");
    for (uint64_t n = in.count(); n > 0; --n) {
        std::string name = in.string();
        const branch_id_t branch = in.u32();
        if (db->_branches.count(branch) == 0) corrupt("a name of no branch");
        db->_branchMapping[name] = branch;
    }

    in.vector(db->_identParent);
    db->_identChildren.resize(in.count());
    for (auto & children : db->_identChildren) in.vector(children);
    in.vector(db->_identBranch);
    in.vector(db->_identL);
    in.vector(db->_identR);
    in.vector(db->_identNextFree);
    in.vector(db->_freeIdents);
    db->_deadIdent = in.u32();
    db->_relabelCount = in.u64();
    const size_t idents = db->_identParent.size();
    if (db->_identChildren.size() != idents || db->_identBranch.size() != idents || db->_identL.size() != idents ||
        db->_identR.size() != idents || db->_identNextFree.size() != idents) {
        corrupt("identifier arrays of different sizes");
    }
    for (auto & [id, branch] : db->_branches) {
        if (branch->ident >= idents) corrupt("a branch with an identifier out of range");
    }

    for (uint64_t n = in.count(); n > 0; --n) {
        std::string name = in.string();
        auto table = std::make_unique<Table>(*db);
        loadTable(in, *table, version);
        if (table->_writes.size() != idents || table->_deleted.size() != idents) corrupt("write lists of the wrong size");
        if (!table->_primaryKey.empty()) {
            for (auto & column : table->_primaryKey) {
                if (table->_columnsByName.count(column) == 0) corrupt("a primary key of no column");
            }
            std::string key = table->_primaryKeyName.empty() ? name + "_pkey" : table->_primaryKeyName;
            table->setPrimaryKey(table->_primaryKey, std::move(key));
            PrimaryKeys::complete(*table); // the indexes, which snapshots of format 1 lack
        }
        db->_tables[name] = std::move(table);
    }

    for (uint64_t pairs = in.count(); pairs > 0; --pairs) {
        const branch_id_t source = in.u32();
        const branch_id_t target = in.u32();
        auto & tables = db->_mergeBases[{source, target}];
        for (uint64_t n = in.count(); n > 0; --n) {
            const std::string name = in.string();
            auto found = db->_tables.find(name);
            if (found == db->_tables.end()) corrupt("a merge base of no table");
            Table * table = found->second.get();
            Layout layout(table->getTupleType());
            auto & bases = tables[table];
            for (uint64_t count = in.count(); count > 0; --count) {
                const tid_t tid = in.u64();
                bases[tid] = loadTuple(in, layout);
            }
        }
    }

    for (uint64_t n = version >= 2 ? in.count() : 0; n > 0; --n) {
        auto key = std::make_unique<ForeignKeys::ForeignKey>();
        key->name = in.string();
        key->childName = in.string();
        key->parentName = in.string();
        auto child = db->_tables.find(key->childName), parent = db->_tables.find(key->parentName);
        if (child == db->_tables.end() || parent == db->_tables.end()) corrupt("a foreign key of no table");
        key->child = child->second.get();
        key->parent = parent->second.get();
        for (auto [columns, table] : {std::make_pair(&key->columns, key->child), std::make_pair(&key->referenced, key->parent)}) {
            columns->resize(in.count());
            for (size_t & column : *columns) {
                column = in.u64();
                if (column >= table->getColumnCount()) corrupt("a foreign key of no column");
            }
        }
        if (key->columns.empty() || key->columns.size() != key->referenced.size()) corrupt("a foreign key of the wrong number of columns");
        const uint8_t onDelete = in.u8(), onUpdate = in.u8();
        if (onDelete > static_cast<uint8_t>(ForeignKeys::Action::SetNull) || onUpdate > static_cast<uint8_t>(ForeignKeys::Action::SetNull)) corrupt("an unknown action of a foreign key");
        key->onDelete = static_cast<ForeignKeys::Action>(onDelete);
        key->onUpdate = static_cast<ForeignKeys::Action>(onUpdate);
        ForeignKeys::add(*db, std::move(key));
    }
    in.expectEnd();
    return db;
}
