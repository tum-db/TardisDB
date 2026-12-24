#include "foundations/Database.hpp"

#include <cmath>
#include <limits>
#include <type_traits>
#include <climits>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

#include "codegen/LLVMCompat.hpp"

#include "foundations/exceptions.hpp"
#include "foundations/ForeignKeys.hpp"
#include "foundations/Wal.hpp"
#include "runtime/SqlTuple.hpp"
#include "runtime/SqlValues.hpp"
#include "third_party/ART/Tree.h"
#include "foundations/version_management.hpp"

//-----------------------------------------------------------------------------
// BitmapTable

BitmapTable::BitmapTable(size_t columnCountHint)
{
    unsigned bytesPerTuple = static_cast<unsigned>(std::ceil(columnCountHint / 8.0));
    _availableCount = bytesPerTuple*8;
    _data = std::make_unique<Vector>(bytesPerTuple);
}

unsigned BitmapTable::addColumn()
{
    unsigned column = _columnCount;
    _columnCount += 1;
    if (_columnCount > _availableCount) {
        resize(); // allocated one additional byte
    }

    for (size_t tid = 0, limit = _data->size(); tid < limit; ++tid) {
        set(tid, column, false);
    }

    return column;
}

unsigned BitmapTable::cloneColumn(unsigned original)
{
    unsigned column = _columnCount;
    _columnCount += 1;
    if (_columnCount > _availableCount) {
        resize(); // allocated one additional byte
    }

    for (size_t tid = 0, limit = _data->size(); tid < limit; ++tid) {
        set(tid, column, isSet(tid, original));
    }

    return column;
}


void BitmapTable::addRow()
{
    void * row = _data->reserve_back();
    unsigned byteCount = _availableCount/8;
    memset(row, 0, byteCount);
}

void BitmapTable::set(tid_t tid, unsigned column, bool value)
{
    assert(column < _columnCount);

    uint8_t * tuple = static_cast<uint8_t *>(_data->at(tid));

    static_assert(CHAR_BIT == 8, "not supported");
    size_t byte = column >> 3; // column / 8
    unsigned sectionIndex = column & 7; // column % 8

    // a row holds the bits of all branches; deletes in other branches may change the same byte meanwhile
    uint8_t * sectionPtr = tuple + byte;
    if (value) {
        __atomic_fetch_or(sectionPtr, static_cast<uint8_t>(1u << sectionIndex), __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_and(sectionPtr, static_cast<uint8_t>(~(1u << sectionIndex)), __ATOMIC_RELAXED);
    }
}

bool BitmapTable::isSet(tid_t tid, unsigned column) const
{
    assert(column < _columnCount);

    uint8_t * tuple = static_cast<uint8_t *>(_data->at(tid));

    static_assert(CHAR_BIT == 8, "not supported");
    size_t byte = column >> 3; // column / 8
    unsigned sectionIndex = column & 7; // column % 8

    // calculate section
    uint8_t * sectionPtr = tuple + byte;
    uint8_t section = *sectionPtr;
    return static_cast<bool>((section >> sectionIndex) & 1);
}

void BitmapTable::resize()
{
    // double the bytes per row and copy the rows; compiled code embeds the data pointer
    // and the row size, but every statement is compiled anew
    const size_t oldBytes = _data->getElementSize();
    const size_t newBytes = 2 * oldBytes;
    const size_t rows = _data->size();
    auto data = std::make_unique<Vector>(newBytes);
    data->reserve(_data->capacity());
    for (size_t tid = 0; tid < rows; ++tid) {
        auto * row = static_cast<uint8_t *>(data->reserve_back());
        std::memcpy(row, _data->at(tid), oldBytes);
        std::memset(row + oldBytes, 0, newBytes - oldBytes);
    }
    _data = std::move(data);
    _availableCount = newBytes * 8;
}

#if !LAZY_MEMBERSHIP // the lazy membership tests its states instead
static cg_bool_t isSet_gen(BitmapTable & table, cg_tid_t tid, cg_unsigned_t column)
{
    auto & codeGen = getThreadLocalCodeGen();

    cg_ptr8_t tablePtr = cg_ptr8_t::fromRawPointer(table.data());

    // section index within the row
    cg_size_t sectionIndex( codeGen->CreateZExt(codeGen->CreateLShr(column, 3), cg_size_t::getType()) );

    cg_size_t bytesPerRow = table.getRowSize();
    cg_size_t offset = tid * bytesPerRow;

    llvm::Value * indicatorIndex = codeGen->CreateTrunc(codeGen->CreateAnd(column, cg_unsigned_t(7)), cg_u8_t::getType());
    cg_size_t byteIndex = sectionIndex + offset;

    // calculate section
    cg_ptr8_t sectionPtr( tablePtr + byteIndex.llvmValue );
    // deletes in other branches may change the byte meanwhile (BitmapTable::set)
    cg_u8_t section( LLVMCompat::makeMonotonic(codeGen->CreateLoad(cg_u8_t::getType(), sectionPtr), 1) );
    cg_u8_t shifted( codeGen->CreateLShr(section, indicatorIndex) );
    cg_bool_t result( codeGen->CreateTrunc(shifted, cg_bool_t::getType()) );
    return result;
}
#endif

//-----------------------------------------------------------------------------
// BranchMembership

BranchMembership::BranchMembership() : _bitmap(8) { }

void BranchMembership::addBranch(branch_id_t branch, branch_id_t parent)
{
#if LAZY_MEMBERSHIP
    _branches += 1;
#else
    assert(_bitmap.getColumnCount() == branch);
    if (parent == invalid_branch_id) {
        _bitmap.addColumn();
    } else {
        _bitmap.cloneColumn(parent);
    }
#endif
}

void BranchMembership::removeBranch(branch_id_t branch)
{
#if LAZY_MEMBERSHIP
    _branches -= 1;
#else
    for (tid_t tid = 0, rows = size(); tid < rows; ++tid) {
        _bitmap.set(tid, branch, false);
    }
#endif
}

void BranchMembership::removeEntries(const std::unordered_set<ident_t> & droppedIdents)
{
    if (droppedIdents.empty()) return;
    for (auto it = _entries.begin(); it != _entries.end(); ) {
        auto & entries = it->second;
        entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry & entry) {
            return droppedIdents.count(entry.ident) > 0;
        }), entries.end());
        if (entries.empty()) {
            _states[it->first] &= ~diverged;
            it = _entries.erase(it);
        } else {
            ++it;
        }
    }
}

void BranchMembership::retagEntries(tid_t tid, ident_t from, ident_t to)
{
#if LAZY_MEMBERSHIP
    auto it = _entries.find(tid);
    if (it == _entries.end()) return;
    auto & entries = it->second;
    auto source = std::find_if(entries.begin(), entries.end(), [&](const Entry & entry) { return entry.ident == from; });
    if (source == entries.end()) return;
    auto target = std::find_if(entries.begin(), entries.end(), [&](const Entry & entry) { return entry.ident == to; });
    if (target != entries.end()) {
        // the entry of the child is the newer one
        target->value = source->value;
        entries.erase(source);
    } else {
        source->ident = to;
    }
#endif
}

void BranchMembership::addRow(branch_id_t branch)
{
#if LAZY_MEMBERSHIP
    _states.push_back(branch == master_branch_id ? (inRoot | inBranches) : inBranches);
#else
    _bitmap.addRow();
    _bitmap.set(size() - 1, branch, true);
#endif
}

void BranchMembership::reserve(size_t rows)
{
#if LAZY_MEMBERSHIP
    _states.reserve(rows);
#else
    _bitmap.reserve(rows);
#endif
}

size_t BranchMembership::size() const
{
#if LAZY_MEMBERSHIP
    return _states.size();
#else
    return _bitmap.getColumnCount() == 0 ? 0 : _bitmap.size();
#endif
}

bool BranchMembership::containsForLabel(tid_t tid, uint64_t label) const
{
    const uint8_t state = _states[tid];
    if ((state & diverged) != 0) {
        // the entry of the deepest identifier whose label contains the reader's
        const Entry * newest = nullptr;
        uint64_t newestL = 0;
        for (const Entry & entry : _entries.at(tid)) {
            const uint64_t l = _db->_identL[entry.ident];
            if (l <= label && label <= _db->_identR[entry.ident] && (newest == nullptr || l > newestL)) {
                newest = &entry;
                newestL = l;
            }
        }
        if (newest != nullptr) {
            return newest->value;
        }
    }
    return state & inBranches;
}

bool BranchMembership::contains(tid_t tid, branch_id_t branch) const
{
#if LAZY_MEMBERSHIP
    if (branch == master_branch_id) {
        return _states[tid] & inRoot;
    }
    return containsForLabel(tid, _db->_identL[_db->getIdent(branch)]);
#else
    return _bitmap.isSet(tid, branch);
#endif
}

void BranchMembership::set(tid_t tid, branch_id_t branch, bool value)
{
#if LAZY_MEMBERSHIP
    if (contains(tid, branch) == value) {
        return;
    }
    if (branch == master_branch_id) {
        _states[tid] = value ? (_states[tid] | inRoot) : (_states[tid] & ~inRoot);
        if (_branches == 1) {
            // there is no other branch (any more); those forked later start from the new value,
            // and older entries, all of the root, would hide it
            _states[tid] = value ? (_states[tid] | inBranches) : (_states[tid] & ~inBranches);
            _states[tid] &= ~diverged;
            _entries.erase(tid);
            return;
        }
    }
    // the entry of the identifier the branch writes with; branches forked earlier do not see it
    const ident_t ident = _db->getIdent(branch);
    auto & entries = _entries[tid];
    auto it = std::find_if(entries.begin(), entries.end(), [&](const Entry & entry) { return entry.ident == ident; });
    if (it != entries.end()) {
        it->value = value;
    } else {
        entries.push_back({ident, value});
    }
    _states[tid] |= diverged;
#else
    _bitmap.set(tid, branch, value);
#endif
}

void BranchMembership::forget(tid_t tid, branch_id_t branch)
{
#if LAZY_MEMBERSHIP
    (void) branch;
    // no entry decides any more
    __atomic_store_n(&_states[tid], uint8_t(0), __ATOMIC_RELAXED);
#else
    _bitmap.set(tid, branch, false);
#endif
}

size_t BranchMembership::bytes() const
{
#if LAZY_MEMBERSHIP
    // buckets, and per tuple with entries a node with the key, the vector and a link
    size_t bytes = _states.capacity() + _entries.bucket_count() * sizeof(void *) +
                   _entries.size() * (sizeof(tid_t) + sizeof(std::vector<Entry>) + sizeof(void *));
    for (auto & [tid, entries] : _entries) {
        bytes += entries.capacity() * sizeof(Entry);
    }
    return bytes;
#else
    return size() * _bitmap.getRowSize();
#endif
}

size_t BranchMembership::entries() const
{
    size_t count = 0;
    for (auto & [tid, entries] : _entries) {
        count += entries.size();
    }
    return count;
}

#if LAZY_MEMBERSHIP
static size_t branch_membership_contains(void * membership, size_t tid, uint32_t branch)
{
    return static_cast<BranchMembership *>(membership)->contains(tid, branch);
}

static size_t branch_membership_contains_label(void * membership, size_t tid, uint64_t label)
{
    return static_cast<BranchMembership *>(membership)->containsForLabel(tid, label);
}
#endif

llvm::Value * genInPlaceElemPtr(ci_p_t ci, llvm::Value * tid)
{
    llvm::Type * elemTy = Sql::toLLVMTy(ci->type);
#if BUFFER_MANAGEMENT
    return Buffer::genElemPtr(*ci->column, elemTy, tid);
#else
    // the array does not move while the query runs (Table::capacity())
    return getThreadLocalCodeGen()->CreateGEP(elemTy, createPointerValue(ci->column->front(), elemTy), tid);
#endif
}

void genScanLoopBegin()
{
#if BUFFER_MANAGEMENT
    Buffer::genScanBegin();
#endif
}

void genScanLoopEnd()
{
#if BUFFER_MANAGEMENT
    Buffer::genScanEnd();
#endif
}

void genScanLoopRefresh([[maybe_unused]] llvm::Value * position)
{
#if BUFFER_MANAGEMENT
    Buffer::genScanRefresh(position);
#endif
}

cg_bool_t genMembershipTest(BranchMembership & membership, cg_tid_t tid, llvm::Value * branch, branch_id_t constantBranch)
{
#if LAZY_MEMBERSHIP
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();
    llvm::Type * i8Ty = llvm::Type::getInt8Ty(context);
    llvm::Type * i64Ty = llvm::Type::getInt64Ty(context);

    // the states do not move while the query runs
    cg_ptr8_t states = cg_ptr8_t::fromRawPointer(membership.states());
    llvm::Value * state = codeGen->CreateLoad(i8Ty, codeGen->CreateGEP(i8Ty, states, tid.getValue()));
    if (constantBranch == master_branch_id) {
        return cg_bool_t(codeGen->CreateICmpNE(codeGen->CreateAnd(state, BranchMembership::inRoot), llvm::ConstantInt::get(i8Ty, 0)));
    }
    // a branch other than the root (branch may be the root if not known at compile time)
    llvm::Value * isRoot = codeGen->CreateICmpEQ(branch, llvm::ConstantInt::get(branch->getType(), master_branch_id));
    llvm::Value * bit = codeGen->CreateSelect(isRoot, llvm::ConstantInt::get(i8Ty, BranchMembership::inRoot), llvm::ConstantInt::get(i8Ty, BranchMembership::inBranches));
    llvm::Value * member = codeGen->CreateZExt(codeGen->CreateICmpNE(codeGen->CreateAnd(state, bit), llvm::ConstantInt::get(i8Ty, 0)), i64Ty);
    llvm::Value * isDiverged = codeGen->CreateICmpNE(codeGen->CreateAnd(state, BranchMembership::diverged), llvm::ConstantInt::get(i8Ty, 0));
    IfGen slowPath(codeGen.getCurrentFunctionGen(), codeGen->CreateAnd(isDiverged, codeGen->CreateNot(isRoot)), {{"member", cg_size_t(member)}});
    if (constantBranch != invalid_branch_id) {
        // the label of the reader does not change while the query runs
        const Database & db = *membership.getDatabase();
        llvm::FunctionType * funcTy = llvm::TypeBuilder<size_t (void *, size_t, uint64_t), false>::get(context);
        llvm::Function * func = LLVMCompat::getOrInsertFunction(codeGen.getCurrentModuleGen().getModule(), "branch_membership_contains_label", funcTy);
        codeGen.getCurrentModuleGen().addFunctionMapping(func, (void *) &branch_membership_contains_label);
        slowPath.setVar(0, codeGen->CreateCall(func, {cg_ptr8_t::fromRawPointer(&membership).getValue(), tid.getValue(),
                                                      cg_size_t(db._identL[db.getIdent(constantBranch)]).getValue()}));
    } else {
        llvm::FunctionType * funcTy = llvm::TypeBuilder<size_t (void *, size_t, uint32_t), false>::get(context);
        llvm::Function * func = LLVMCompat::getOrInsertFunction(codeGen.getCurrentModuleGen().getModule(), "branch_membership_contains", funcTy);
        codeGen.getCurrentModuleGen().addFunctionMapping(func, (void *) &branch_membership_contains);
        slowPath.setVar(0, codeGen->CreateCall(func, {cg_ptr8_t::fromRawPointer(&membership).getValue(), tid.getValue(), branch}));
    }
    slowPath.EndIf();
    return cg_bool_t(codeGen->CreateICmpNE(slowPath.getResult(0), llvm::ConstantInt::get(i64Ty, 0)));
#else
    return isSet_gen(membership.bitmap(), tid, cg_unsigned_t(branch));
#endif
}

//-----------------------------------------------------------------------------
// BranchIndex

BranchIndex::BranchIndex(std::string name, std::vector<size_t> columns, branch_id_t branch) :
        name(std::move(name)), columns(std::move(columns)), branch(branch), _tree(std::make_unique<ART_unsynchronized::Tree>(&BranchIndex::loadKey))
{ }

BranchIndex::BranchIndex(std::shared_ptr<const BranchIndex> parent, branch_id_t branch) :
        name(parent->name), columns(parent->columns), branch(branch), _tree(std::make_unique<ART_unsynchronized::Tree>(&BranchIndex::loadKey)),
        _sources(parent->_sources), _inherited(true)
{
    // the sources hold every version the fork sees; one without entries would add only later ones, which it does not see
    if (parent->size() > 0) _sources.push_back(std::move(parent));
}

BranchIndex::~BranchIndex() = default;

size_t BranchIndex::size() const
{
    std::shared_lock<std::shared_mutex> lock(_latch);
    return _size;
}

void BranchIndex::loadKey(uint64_t posting, Key & key)
{
    const std::string & bytes = reinterpret_cast<const Posting *>(posting)->key;
    key.set(bytes.data(), bytes.size());
}

namespace {

/// the bytes of an integer, most significant first; a signed one with the sign bit flipped, so that
/// the bytes compare as the numbers
template<typename T>
void appendInteger(std::string & out, T value)
{
    using U = typename std::make_unsigned<T>::type;
    U bits = static_cast<U>(value);
    if (std::is_signed<T>::value) bits ^= static_cast<U>(1) << (8 * sizeof(T) - 1);
    for (size_t i = sizeof(T); i-- > 0;) out.push_back(static_cast<char>((bits >> (8 * i)) & 0xff));
}

/// the bytes of a string, prefix-free: 0 becomes 0 255, and 0 0 ends the string
void appendString(std::string & out, const uint8_t * bytes, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        out.push_back(static_cast<char>(bytes[i]));
        if (bytes[i] == 0) out.push_back(static_cast<char>(0xff));
    }
    out.push_back(0);
    out.push_back(0);
}

} // namespace

std::string BranchIndex::key(const Native::Sql::Value & value)
{
    using TypeID = Sql::SqlType::TypeID;
    if (Native::Sql::isNullable(value)) {
        if (static_cast<const Native::Sql::NullableValue &>(value).isNull()) return std::string();
        return key(Native::Sql::getAssociatedValue(value));
    }
    std::string out;
    switch (value.type.typeID) {
        case TypeID::BoolID:
            out.push_back(static_cast<const Native::Sql::Bool &>(value).value ? 1 : 0);
            break;
        case TypeID::IntegerID:
            appendInteger(out, static_cast<const Native::Sql::Integer &>(value).value);
            break;
        case TypeID::LongIntegerID: // held by a Numeric
        case TypeID::NumericID:
            appendInteger(out, static_cast<const Native::Sql::Numeric &>(value).value);
            break;
        case TypeID::DateID:
            appendInteger(out, static_cast<const Native::Sql::Date &>(value).value);
            break;
        case TypeID::TimestampID:
            appendInteger(out, static_cast<const Native::Sql::Timestamp &>(value).value);
            break;
        case TypeID::DoubleID: {
            // the bits, ordered as the numbers: -0 is 0, and all NaNs are one
            double d = static_cast<const Native::Sql::Double &>(value).value;
            if (d == 0.0) d = 0.0;
            if (std::isnan(d)) d = std::numeric_limits<double>::quiet_NaN();
            uint64_t bits;
            std::memcpy(&bits, &d, sizeof(bits));
            bits = (bits >> 63) ? ~bits : bits | (static_cast<uint64_t>(1) << 63);
            appendInteger(out, bits);
            break;
        }
        case TypeID::CharID:
        case TypeID::VarcharID: {
            auto & string = static_cast<const Native::Sql::Varchar &>(value);
            appendString(out, string.begin(), string.length());
            break;
        }
        case TypeID::TextID: {
            auto & text = static_cast<const Native::Sql::Text &>(value);
            appendString(out, text.begin(), text.length());
            break;
        }
        default: {
            // arrays: their text
            const std::string text = Native::Sql::toString(value);
            appendString(out, reinterpret_cast<const uint8_t *>(text.data()), text.size());
        }
    }
    return out;
}

std::string BranchIndex::key(const Native::Sql::SqlTuple & tuple, const std::vector<size_t> & columns)
{
    if (columns.size() == 1) return key(*tuple.values.at(columns.front()));
    std::string out;
    for (size_t column : columns) {
        std::string part = key(*tuple.values.at(column));
        if (part.empty()) return std::string(); // NULL
        out += part;
    }
    return out;
}

void BranchIndex::add(const std::string & key, tid_t tid)
{
    if (key.empty()) return; // NULL
    std::unique_lock<std::shared_mutex> lock(_latch);
    Key k;
    k.set(key.data(), key.size());
    Posting * posting = reinterpret_cast<Posting *>(_tree->lookup(k));
    if (posting == nullptr) {
        _postings.push_back(Posting{key, {}});
        posting = &_postings.back();
        _tree->insert(k, reinterpret_cast<uint64_t>(posting));
    }
    // ascending, without duplicates (a tuple updated in the branch is added again)
    auto & tids = posting->tids;
    if (tids.empty() || tids.back() < tid) {
        tids.push_back(tid);
    } else {
        auto it = std::lower_bound(tids.begin(), tids.end(), tid);
        if (it != tids.end() && *it == tid) return;
        tids.insert(it, tid);
    }
    _size += 1;
}

const std::vector<tid_t> * BranchIndex::find(const std::string & key) const
{
    Key k;
    k.set(key.data(), key.size());
    const Posting * posting = reinterpret_cast<const Posting *>(_tree->lookup(k));
    return (posting != nullptr) ? &posting->tids : nullptr;
}

void BranchIndex::lookup(const std::string & key, std::vector<tid_t> & tids) const
{
    tids.clear();
    if (key.empty()) return;
    {
        std::shared_lock<std::shared_mutex> lock(_latch);
        if (const auto * own = find(key)) tids = *own;
    }
    for (const auto & source : _sources) {
        std::shared_lock<std::shared_mutex> lock(source->_latch);
        const auto * more = source->find(key);
        if (more == nullptr || more->empty()) continue;
        const size_t middle = tids.size();
        tids.insert(tids.end(), more->begin(), more->end());
        std::inplace_merge(tids.begin(), tids.begin() + middle, tids.end());
    }
    // a tuple in several trees: under the same key in a source and in the own tree, after updates of other columns
    if (!_sources.empty()) tids.erase(std::unique(tids.begin(), tids.end()), tids.end());
}

//-----------------------------------------------------------------------------
// ReaderEpochs

unsigned ReaderEpochs::enter()
{
    for (;;) {
        const uint64_t phase = _phase.load();
        const unsigned slot = phase & 1;
        _active[slot].fetch_add(1);
        // synchronize() may have advanced the phase before the increment and found the slot empty
        if (_phase.load() == phase) return slot;
        _active[slot].fetch_sub(1);
    }
}

void ReaderEpochs::leave(unsigned slot)
{
    _active[slot].fetch_sub(1);
}

void ReaderEpochs::synchronize()
{
    // statements that enter from now on use the other slot, which the previous call has emptied
    const unsigned slot = _phase.fetch_add(1) & 1;
    for (unsigned spins = 0; _active[slot].load() != 0; ++spins) {
        if (spins < 64) {
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
}

//-----------------------------------------------------------------------------
// Table

Table::Table(Database & db) : _db(db) {
    _membership.setDatabase(&db);

    //Create TID column information
    _tidColumn = std::make_unique<ColumnInformation>();
    _tidColumn->columnName = tidColumnName;
    _tidColumn->type = Sql::getLongIntegerTy(false);

    createBranch(master_branch_id, invalid_branch_id);
}

Table::~Table()
{
    for (auto & versionEntry : _version_mgmt_column) {
        if (versionEntry != nullptr) destroy_chain(versionEntry.get()); // rows of temporary tables may have none
    }
    for (auto & versionEntry : _dangling_version_mgmt_column) {
        destroy_chain(versionEntry.get());
    }
}

void Table::addColumn(const std::string & columnName, Sql::SqlType type)
{
//    _columnNames.push_back(columnName);
    if (_columnsByName.count(columnName) > 0) {
        throw InvalidOperationException("name already in use");
    }

    // a nullable column holds the null indicator beside each value, as versions do (the struct of
    // toLLVMTy() of the nullable type)
    size_t valueSize = getValueSize(type);

    // set-up column
    auto column = std::make_unique<ColumnStorage>(valueSize);
    column->reserve(_capacity);
    auto ci = std::make_unique<ColumnInformation>();
    ci->column = column.get();
    ci->columnName = columnName;
    ci->type = type;
    ci->index = _columns.size();
    // what an INSERT without the column stores: NULL, or the zeroed value of a column without nulls
    ci->defaultValue.assign(valueSize, 0);
    if (type.nullable) {
        Native::Sql::NullableValue::getNull(type)->store(ci->defaultValue.data());
    }

//    _columns.emplace(columnName, std::make_pair(std::move(ci), std::move(column)));
    _columnsByName.emplace(columnName, _columns.size());
    _baseSchema.push_back(_columns.size());
    for (auto & [branch, schema] : _schemas) {
        schema.push_back(_columns.size());
    }
    _columns.emplace_back(std::move(ci), std::move(column));
}

size_t Table::addBranchColumn(branch_id_t branch, const std::string & columnName, Sql::SqlType type,
                              const std::vector<uint8_t> & defaultValue)
{
    if (findColumn(columnName, branch) != nullptr) {
        throw InvalidOperationException("name already in use");
    }
    const size_t valueSize = getValueSize(type);
    if (defaultValue.size() != valueSize) {
        throw InvalidOperationException("the default of a column added to a branch has the size of its values");
    }

    auto column = std::make_unique<ColumnStorage>(valueSize);
    column->reserve(_capacity);
    for (size_t row = 0; row < _appended; ++row) {
        column->push_back(defaultValue.data());
    }
    auto ci = std::make_unique<ColumnInformation>();
    ci->column = column.get();
    ci->columnName = columnName;
    ci->type = type;
    ci->index = _columns.size();
    ci->branchLocal = true;
    ci->addedUnder = _db.getIdent(branch);
    ci->defaultValue = defaultValue;

    std::vector<size_t> schema = getSchema(branch);
    schema.push_back(_columns.size());
    _schemas[branch] = std::move(schema);
    _columns.emplace_back(std::move(ci), std::move(column));
    return _columns.size() - 1;
}

void Table::dropBranchColumn(branch_id_t branch, size_t column)
{
    std::vector<size_t> schema = getSchema(branch);
    schema.erase(std::remove(schema.begin(), schema.end(), column), schema.end());
    _schemas[branch] = std::move(schema);
}

void Table::replaceInSchema(branch_id_t branch, size_t replaced, size_t column)
{
    std::vector<size_t> schema = getSchema(branch);
    schema.erase(std::remove(schema.begin(), schema.end(), column), schema.end());
    auto it = std::find(schema.begin(), schema.end(), replaced);
    if (it != schema.end()) *it = column; else schema.push_back(column);
    _schemas[branch] = std::move(schema);
}

void Table::setConversion(size_t column, size_t replaced, size_t valid, std::string conversion, std::vector<std::pair<std::string, size_t>> columns)
{
    ColumnInformation & ci = *_columns[column].first;
    ci.columnName = _columns[replaced].first->columnName;
    ci.replaces = replaced;
    ci.valid = valid;
    ci.conversion = std::move(conversion);
    ci.conversionColumns = std::move(columns);
}

void Table::addToSchema(branch_id_t branch, size_t column)
{
    std::vector<size_t> schema = getSchema(branch);
    if (std::find(schema.begin(), schema.end(), column) == schema.end()) {
        schema.push_back(column);
    }
    _schemas[branch] = std::move(schema);
}

const std::vector<size_t> & Table::getSchema(branch_id_t branch) const
{
    auto it = _schemas.find(branch);
    return (it != _schemas.end()) ? it->second : _baseSchema;
}

std::vector<std::string> Table::getColumnNames(branch_id_t branch) const
{
    std::vector<std::string> names;
    for (size_t column : getSchema(branch)) {
        names.push_back(_columns[column].first->columnName);
    }
    return names;
}

ci_p_t Table::findColumn(const std::string & columnName, branch_id_t branch) const
{
    for (size_t column : getSchema(branch)) {
        if (_columns[column].first->columnName == columnName) {
            return _columns[column].first.get();
        }
    }
    return nullptr;
}

ci_p_t Table::findColumn(const std::string & columnName, const std::vector<branch_id_t> & branches) const
{
    ci_p_t found = nullptr;
    for (branch_id_t branch : branches) {
        ci_p_t ci = findColumn(columnName, branch);
        if (ci == nullptr || (found != nullptr && ci != found)) {
            return nullptr;
        }
        found = ci;
    }
    return found;
}

void Table::removeBranch(branch_id_t branch)
{
    _schemas.erase(branch);
}

void Table::retagColumns(ident_t from, ident_t to)
{
    for (auto & [ci, vec] : _columns) {
        if (ci->branchLocal && ci->addedUnder == from) ci->addedUnder = to;
    }
}

void Table::addRow(branch_id_t branchId)
{
    appendRow(branchId);
    publishRows();
}

void Table::appendRow(branch_id_t branchId)
{
    ensureCapacity(_appended + 1);
    for (auto & [ci, vec] : _columns) {
        vec->reserve_back();
    }
    _membership.addRow(branchId);
    _appended += 1;
}

void Table::publishRows()
{
    _published.store(_appended, std::memory_order_release);
}

void Table::reserveRows(size_t rows)
{
    if (rows <= _capacity) {
        return;
    }
    for (auto & [ci, vec] : _columns) {
        vec->reserve(rows);
    }
    _membership.reserve(rows);
    _version_mgmt_column.reserve(rows);
    _head_ident.reserve(rows);
#if COMPILED_LINEAGE
    _head_stamp.reserve(rows);
#endif
    for (auto & [branch, versions] : _versionMaps) {
        versions.reserve(rows);
    }
    _capacity = rows;
}

void Table::ensureCapacity(size_t rows)
{
    if (rows > _capacity) {
        reserveRows(std::max({rows, 2 * _capacity, size_t(1024)}));
    }
}

bool Table::headsKnown()
{
    // a statement may insert meanwhile
    std::lock_guard<std::mutex> lock(_scanLatch);
    return _head_ident.size() == _version_mgmt_column.size();
}

void Table::removeRowForBranch(tid_t tid, branch_id_t branchId) {
    _membership.set(tid, branchId, false);
}

void Table::createBranch(branch_id_t branch, branch_id_t parent)
{
    _membership.addBranch(branch, parent);
    // the child probes the indexes of the parent, which hold every version it sees so far
    const size_t count = _indexes.size();
    for (size_t i = 0; i < count; ++i) {
        if (_indexes[i]->branch == parent) _indexes.push_back(std::make_shared<BranchIndex>(_indexes[i], branch));
    }
    auto schema = _schemas.find(parent);
    if (schema != _schemas.end()) {
        // copied, since later schema changes of the parent do not reach the child
        std::vector<size_t> copy = schema->second;
        _schemas[branch] = std::move(copy);
    }
}

ci_p_t Table::getCI(const std::string & columnName) const
{
//    return _columns.at(columnName).first.get();
    auto idx = _columnsByName.at(columnName);
    auto & [ci, vec] = _columns[idx];
    return ci.get();
}

ci_p_t Table::getCI(size_t idx) const
{
    return _columns.at(idx).first.get();
}

const ColumnStorage & Table::getColumn(size_t idx) const {
    return *_columns.at(idx).second;
}

ColumnStorage & Table::getColumnForWrite(size_t idx) {
    return *_columns.at(idx).second;
}

const ColumnStorage & Table::getColumn(const std::string & columnName) const
{
//    return *_columns.at(columnName).second;
    auto idx = _columnsByName.at(columnName);
    auto & [ci, vec] = _columns[idx];
    return *vec;
}

size_t Table::getColumnCount() const
{
    return _columns.size();
}

bool columnsByNameSort (std::pair<std::string,size_t> &i,std::pair<std::string,size_t> &j) { return (i.second<j.second); }

//const std::vector<std::string> & Table::getColumnNames() const
std::vector<std::string> Table::getColumnNames() const
{
//    return _columnNames;
    using namespace std;
    vector<std::pair<std::string,size_t>> pairs;
    transform(begin(_columnsByName), end(_columnsByName), back_inserter(pairs),
        [](const auto & pair) {
            return pair;
    });
    sort(pairs.begin(),pairs.end(),columnsByNameSort);
    vector<std::string> names;
    transform(begin(pairs), end(pairs), back_inserter(names),
              [](const auto & pair) {
                  return pair.first;
              });
    return names;
}


std::vector<Sql::SqlType> Table::getTupleType() const {
    std::vector<Sql::SqlType> tupleType;
    for (const auto & [ci, vec] : _columns) {
        tupleType.push_back(ci->type);
    }
    return tupleType;
}

void Table::setPrimaryKey(std::vector<std::string> columns, std::string name)
{
    _primaryKeyColumns.clear();
    for (auto & column : columns) _primaryKeyColumns.push_back(_columnsByName.at(column));
    _primaryKey = std::move(columns);
    _primaryKeyName = std::move(name);
}

BranchIndex * Table::getIndex(const std::vector<size_t> & columns, branch_id_t branch) const
{
    for (auto & index : _indexes) {
        if (index->columns == columns && index->branch == branch) {
            return index.get();
        }
    }
    return nullptr;
}

//-----------------------------------------------------------------------------
// Database

Database::~Database() = default;

Database::Database() :
    _next_branch_id(master_branch_id)
{
    auto branch = createBranch("master", invalid_branch_id);
    assert(branch == master_branch_id);
    // the root branch is also known under the name of today's version control systems
    _branchMapping["main"] = master_branch_id;
}

Table & Database::createTable(const std::string & name) {
    auto [it, ok] = _tables.emplace(name, createTemporaryTable());
    assert(ok);
    return *it->second;
}

std::unique_ptr<Table> Database::createTemporaryTable() {
    auto table = std::make_unique<Table>(*this);
    // one entry per branch identifier, including those of dropped branches; parents come first
    for (branch_id_t i = 1; i < _next_branch_id; i++) {
        auto branch = _branches.find(i);
        table->createBranch(i, branch != _branches.end() ? branch->second->parent_id : invalid_branch_id);
        if (branch == _branches.end()) {
            table->getMembership().removeBranch(i);
        }
    }
    table->_writes.resize(_identParent.size());
    table->_deleted.resize(_identParent.size());
    return table;
}

//-----------------------------------------------------------------------------
// TemporaryTables

static thread_local TemporaryTables * currentTemporaryTables = nullptr;
static thread_local const Database * currentTemporaryDatabase = nullptr;

TemporaryTables::TemporaryTables(Database & db) : _db(db), _previous(currentTemporaryTables) {
    // the tables of an enclosing object stay visible: its names are copied
    if (_previous != nullptr && currentTemporaryDatabase == &db) _names = _previous->_names;
    currentTemporaryTables = this;
    currentTemporaryDatabase = &db;
}

TemporaryTables::~TemporaryTables() {
    currentTemporaryTables = _previous;
    currentTemporaryDatabase = (_previous != nullptr) ? &_previous->_db : nullptr;
}

Table & TemporaryTables::create(const std::vector<std::pair<std::string, Sql::SqlType>> & columns) {
    _tables.push_back(_db.createTemporaryTable());
    Table & table = *_tables.back();
    table.temporary = true;
    for (auto & [name, type] : columns) table.addColumn(name, type);
    return table;
}

void TemporaryTables::bind(const std::string & name, Table * table) {
    if (table == nullptr) _names.erase(name);
    else _names[name] = table;
}

void TemporaryTables::release(Table * table) {
    for (auto it = _tables.begin(); it != _tables.end(); ++it) {
        if (it->get() == table) {
            _tables.erase(it);
            return;
        }
    }
}

Table * TemporaryTables::find(const Database & db, const std::string & name) {
    if (currentTemporaryTables == nullptr || currentTemporaryDatabase != &db) return nullptr;
    auto it = currentTemporaryTables->_names.find(name);
    return it != currentTemporaryTables->_names.end() ? it->second : nullptr;
}

Table* Database::getTable(const std::string & tableName)
{
    if (Table * temporary = TemporaryTables::find(*this, tableName)) return temporary;
    // TODO search case insensitive
    auto it = _tables.find(tableName);
    if (it != _tables.end()) {
        return it->second.get();
    } else {
        return nullptr;
    }
}

branch_id_t Database::getLargestBranchId() const {
    return _next_branch_id - 1;
}

branch_id_t Database::createBranch(const std::string & name, branch_id_t parent) {
    branch_id_t branch_id = _next_branch_id++;
    for (auto &[tablename,table] : _tables) {
        table->createBranch(branch_id, parent);
    }
    auto branch = std::make_unique<Branch>();
    branch->id = branch_id;
    branch->name = name;
    branch->parent_id = parent;
    if (parent == invalid_branch_id) {
        branch->ident = newIdent(invalid_ident);
    } else {
        // the parent continues under a new identifier, so that its later writes are not inherited
        ident_t old = _branches[parent]->ident;
        _branches[parent]->ident = newIdent(old);
        _identBranch[_branches[parent]->ident] = parent;
        branch->ident = newIdent(old);
    }
    _identBranch[branch->ident] = branch_id;
    _branches.insert({branch_id, std::move(branch)});
    _branchMapping[name] = branch_id;
    return branch_id;
}

std::vector<branch_id_t> Database::getSubtree(branch_id_t branch) const {
    // children have larger identifiers than their parents
    std::vector<branch_id_t> subtree = {branch};
    std::set<branch_id_t> members = {branch};
    std::vector<branch_id_t> ids;
    for (auto & [id, b] : _branches) ids.push_back(id);
    std::sort(ids.begin(), ids.end());
    for (branch_id_t id : ids) {
        if (members.count(_branches.at(id)->parent_id) > 0) {
            members.insert(id);
            subtree.push_back(id);
        }
    }
    return subtree;
}

void Database::removeBranches(const std::vector<branch_id_t> & branches, const std::vector<ident_t> & idents) {
    const std::unordered_set<ident_t> droppedIdents(idents.begin(), idents.end());
    for (auto & [name, table] : _tables) {
        for (branch_id_t branch : branches) {
            table->getMembership().removeBranch(branch);
        }
        table->getMembership().removeEntries(droppedIdents);
        for (branch_id_t branch : branches) {
            table->_versionMaps.erase(branch);
            table->_scans.erase(branch);
            table->removeBranch(branch);
        }
        auto & indexes = table->_indexes;
        indexes.erase(std::remove_if(indexes.begin(), indexes.end(), [&](auto & index) {
            return std::find(branches.begin(), branches.end(), index->branch) != branches.end();
        }), indexes.end());
    }
    for (branch_id_t branch : branches) {
        for (auto it = _branchMapping.begin(); it != _branchMapping.end(); ) {
            it = (it->second == branch) ? _branchMapping.erase(it) : std::next(it);
        }
        _branches.erase(branch);
    }
    for (ident_t ident : idents) {
        freeIdent(ident);
    }
}

std::vector<uint32_t> Database::lineageLimits(branch_id_t reader) const {
    std::vector<uint32_t> limits(_next_branch_id, 0);
    limits[reader] = std::numeric_limits<uint32_t>::max();
    for (branch_id_t current = reader; ; ) {
        const branch_id_t parent = _branches.at(current)->parent_id;
        if (parent == invalid_branch_id) break;
        limits[parent] = current;
        current = parent;
    }
    return limits;
}

void Database::constructBranchLineage(branch_id_t branch, ExecutionContext & dstCtx) {
    assert(branch != invalid_branch_id);

    if (dstCtx.branch_lineages.find(branch) == dstCtx.branch_lineages.end()) {
        dstCtx.branch_lineages[branch] = std::unordered_map<branch_id_t, branch_id_t>();
    }
    dstCtx.branch_lineage.clear();
    dstCtx.branch_lineage_bitset.clear();
    dstCtx.branch_lineage_bitset.resize(_next_branch_id);

    branch_id_t current = branch;
    for (;;) {
        dstCtx.branch_lineage_bitset.set(current);
        auto & branch_obj = _branches[current];
        if (branch_obj->parent_id == invalid_branch_id) {
            break;
        }
        dstCtx.branch_lineages[branch].insert({branch_obj->parent_id, current});
        dstCtx.branch_lineage.insert({branch_obj->parent_id, current});
        current = branch_obj->parent_id;
    }
    dstCtx.lineage_branch = branch;

    dstCtx.branch_labels[branch] = _identL[_branches[branch]->ident];
    dstCtx.reader_label = dstCtx.branch_labels[branch];
    dstCtx.ident_l = _identL.data();
    dstCtx.ident_r = _identR.data();
}

ident_t Database::newIdent(ident_t parent) {
    ident_t id;
    if (!_freeIdents.empty()) {
        // a freed identifier: no version names it, and its lists of writes are empty
        id = _freeIdents.back();
        _freeIdents.pop_back();
        _identParent[id] = parent;
        _identBranch[id] = invalid_branch_id;
    } else {
        id = static_cast<ident_t>(_identParent.size());
        _identParent.push_back(parent);
        _identChildren.emplace_back();
        _identBranch.push_back(invalid_branch_id); // set by createBranch()
        _identL.push_back(0);
        _identR.push_back(0);
        _identNextFree.push_back(0);
        // writers of different branches record their writes and deletes at the same time, each in the list
        // and the set of its own identifier: they exist before any write (record_write() does not grow them)
        for (auto & [name, table] : _tables) {
            if (table->_writes.size() <= id) table->_writes.resize(id + 1);
            if (table->_deleted.size() <= id) table->_deleted.resize(id + 1);
        }
    }
    if (parent != invalid_ident) {
        _identChildren[parent].push_back(id);
    }

    if (parent == invalid_ident) {
        _identL[id] = 0;
        _identR[id] = (uint64_t(1) << 62) - 1;
        _identNextFree[id] = 1;
        return id;
    }
    // a new child takes half of the labels its parent has left
    const uint64_t left = _identR[parent] >= _identNextFree[parent] ? _identR[parent] - _identNextFree[parent] + 1 : 0;
    if (left < 4) {
        relabel();
        return id;
    }
    _identL[id] = _identNextFree[parent];
    _identR[id] = _identL[id] + left / 2 - 1;
    _identNextFree[id] = _identL[id] + 1;
    _identNextFree[parent] = _identR[id] + 1;
    return id;
}

std::vector<ident_t> Database::identPreorder() const {
    std::vector<ident_t> order;
    std::vector<ident_t> stack = {0}; // the identifier of the root branch
    while (!stack.empty()) {
        ident_t id = stack.back();
        stack.pop_back();
        order.push_back(id);
        stack.insert(stack.end(), _identChildren[id].begin(), _identChildren[id].end());
    }
    return order;
}

ident_t Database::deadIdent() {
    if (_deadIdent == invalid_ident) {
        // without a parent, outside of the tree, which relabelling walks: its range stays empty
        _deadIdent = newIdent(invalid_ident);
        _identL[_deadIdent] = 1;
        _identR[_deadIdent] = 0;
    }
    return _deadIdent;
}

void Database::freeIdent(ident_t ident) {
    const ident_t parent = _identParent[ident];
    if (parent != invalid_ident) {
        auto & siblings = _identChildren[parent];
        siblings.erase(std::remove(siblings.begin(), siblings.end(), ident), siblings.end());
    }
    _identChildren[ident].clear();
    _identParent[ident] = invalid_ident;
    _identBranch[ident] = invalid_branch_id;
    // no reader may see what names the identifier until it is given out again
    _identL[ident] = 1;
    _identR[ident] = 0;
    _freeIdents.push_back(ident);
}

void Database::foldIdent(ident_t child) {
    const ident_t parent = _identParent[child];
    for (ident_t grandchild : _identChildren[child]) {
        _identParent[grandchild] = parent;
        _identChildren[parent].push_back(grandchild); // their labels lie within those of the parent
    }
    _identChildren[child].clear();
    auto branch = _branches.find(_identBranch[child]);
    if (branch != _branches.end() && branch->second->ident == child) {
        branch->second->ident = parent;
    }
    freeIdent(child);
}

void Database::relabel() {
    // every identifier of the tree receives a range proportional to its subtree, leaving gap - 1
    // free labels in each; a reverse preorder visits children before their parents
    const auto order = identPreorder();
    std::vector<uint64_t> size(_identParent.size(), 1);
    for (size_t i = order.size(); i-- > 0; ) {
        if (_identParent[order[i]] != invalid_ident) {
            size[_identParent[order[i]]] += size[order[i]];
        }
    }
    const auto & children = _identChildren;
    const uint64_t gap = std::min<uint64_t>(uint64_t(1) << 20, ((uint64_t(1) << 62) - 1) / size[0]);
    std::vector<std::pair<ident_t, uint64_t>> stack = {{0, 0}};
    while (!stack.empty()) {
        auto [id, start] = stack.back();
        stack.pop_back();
        _identL[id] = start;
        _identR[id] = start + size[id] * gap - 1;
        uint64_t next = start + 1;
        for (ident_t child : children[id]) {
            stack.push_back({child, next});
            next += size[child] * gap;
        }
        _identNextFree[id] = next;
    }
    ++_relabelCount;
}
