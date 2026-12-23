#include "foundations/Journal.hpp"

#include <algorithm>
#include <cstring>
#include <iostream>

#include "foundations/Snapshot.hpp"
#include "foundations/Wal.hpp"
#include "foundations/version_management.hpp"
#include "runtime/SqlTuple.hpp"
#include "runtime/SqlValues.hpp"

using Native::Sql::SqlTuple;

thread_local bool atomic_statements = true;

thread_local Journal * Journal::_current = nullptr;

Journal::Journal(Database & db, bool redo) : _db(db), _redo(redo), _previous(_current)
{
    _current = this;
}

Journal::~Journal()
{
    if (!_ended) rollback();
    _current = _previous;
}

Journal * Journal::exchange(Journal * journal)
{
    return std::exchange(_current, journal);
}

void Journal::push(Undo::Kind kind, Table & table, uint32_t branch, tid_t tid, uint64_t value, VersionedTupleStorage * version, Source source, bool flag)
{
    Undo entry;
    entry.table = &table;
    entry.tid = tid;
    entry.value = value;
    entry.version = version;
    entry.branch = branch;
    entry.kind = kind;
    entry.source = source;
    entry.flag = flag;
    _undo.push_back(entry);
}

void Journal::redo(uint8_t op, Table & table, branch_id_t branch, tid_t tid, const SqlTuple * tuple)
{
    if (!_redo) return;
    auto found = std::find(_tables.begin(), _tables.end(), &table);
    const uint32_t index = static_cast<uint32_t>(found - _tables.begin());
    if (found == _tables.end()) _tables.push_back(&table);
    Wal::putU8(_ops, op);
    Wal::putU32(_ops, index);
    Wal::putU32(_ops, branch);
    Wal::putU64(_ops, tid);
    if (tuple != nullptr) {
#if BUFFER_MANAGEMENT
        Buffer::Epoch::Guard epoch;
#endif
        const size_t columns = table.getColumnCount();
        if (tuple->values.size() != columns) throw std::logic_error("a write of a tuple without all columns");
        for (size_t column = 0; column < columns; ++column) {
            Snapshot::encodeValue(_ops, *tuple->values[column], table.getCI(column)->type, table.getColumn(column).getElementSize());
        }
    }
    ++_opCount;
}

void Journal::inserted(Table & table, branch_id_t branch, tid_t tid, const SqlTuple & tuple)
{
    redo(Wal::Insert, table, branch, tid, &tuple);
    // the rows of one insert are one entry
    if (!_undo.empty()) {
        Undo & last = _undo.back();
        if (last.kind == Undo::Insert && last.table == &table && last.branch == branch && last.tid + last.value == tid) {
            ++last.value;
            return;
        }
        // the entry of the write list in between
        if (_undo.size() >= 2 && last.kind == Undo::Writes) {
            Undo & before = _undo[_undo.size() - 2];
            if (before.kind == Undo::Insert && before.table == &table && before.branch == branch && before.tid + before.value == tid) {
                ++before.value;
                return;
            }
        }
    }
    push(Undo::Insert, table, branch, tid, 1);
}

void Journal::deleted(Table & table, branch_id_t branch, tid_t tid, bool member)
{
    redo(Wal::Delete, table, branch, tid, nullptr);
    // the next tuple of a run of deletes, also after the entry of the write list
    for (size_t back = 1; back <= 2 && back <= _undo.size(); ++back) {
        Undo & run = _undo[_undo.size() - back];
        if (run.kind == Undo::Delete && run.table == &table && run.branch == branch && run.flag == member && run.tid + run.count == tid) {
            ++run.count;
            return;
        }
        if (run.kind != Undo::Writes && run.kind != Undo::Deletes) break;
    }
    push(Undo::Delete, table, branch, tid, 0, nullptr, Source::None, member);
    _undo.back().count = 1;
}

void Journal::wroteInPlace(Table & table, branch_id_t branch, tid_t tid, Source source, const VersionedTupleStorage * from, size_t saved,
                           const SqlTuple & tuple)
{
    redo(Wal::Update, table, branch, tid, &tuple);
    if (source == Source::Columns) {
        // the next tuple of a run, whose saved values follow those of the run
        for (size_t back = 1; back <= 2 && back <= _undo.size(); ++back) {
            Undo & run = _undo[_undo.size() - back];
            if (run.kind == Undo::InPlace && run.source == Source::Columns && run.table == &table && run.tid + run.count == tid &&
                run.value + run.count * _savedRow == saved && _savedTable == &table) {
                ++run.count;
                return;
            }
            if (run.kind != Undo::Writes) break;
        }
        push(Undo::InPlace, table, branch, tid, saved, nullptr, source);
        _undo.back().count = 1;
        return;
    }
    push(Undo::InPlace, table, branch, tid, reinterpret_cast<uintptr_t>(from), nullptr, source);
}

void Journal::wroteDeferred(Table & table, tid_t tid, const SqlTuple & tuple)
{
    redo(Wal::Update, table, master_branch_id, tid, &tuple);
    // the in-place writes of the statement know their tuples: one entry undoes them all
    if (std::find(_deferred.begin(), _deferred.end(), &table) != _deferred.end()) return;
    _deferred.push_back(&table);
    push(Undo::Deferred, table, master_branch_id, 0);
}

void Journal::wroteVersion(Table & table, branch_id_t branch, tid_t tid, VersionedTupleStorage * version, Source source,
                           const VersionedTupleStorage * from, size_t saved, const SqlTuple & tuple)
{
    redo(Wal::Update, table, branch, tid, &tuple);
    push(Undo::Version, table, branch, tid, source == Source::Version ? reinterpret_cast<uintptr_t>(from) : saved, version, source);
}

size_t Journal::save(const Table & table, tid_t tid)
{
    if (_savedTable != &table || _savedSizes.size() != table.getColumnCount()) {
        _savedTable = &table;
        _savedSizes.clear();
        _savedRow = 0;
        for (size_t column = 0, columns = table.getColumnCount(); column < columns; ++column) {
            _savedSizes.push_back(table.getColumn(column).getElementSize());
            _savedRow += _savedSizes.back();
        }
    }
    const size_t position = _saved.size();
    _saved.resize(position + _savedRow);
    uint8_t * out = _saved.data() + position;
#if BUFFER_MANAGEMENT
    Buffer::Epoch::Guard epoch;
#endif
    for (size_t column = 0; column < _savedSizes.size(); ++column) {
        std::memcpy(out, table.getColumn(column).at(tid), _savedSizes[column]);
        out += _savedSizes[column];
    }
    return position;
}

size_t Journal::saveBytes(const void * data, size_t size)
{
    // the size first, then the bytes
    const size_t position = _saved.size();
    const uint64_t n = size;
    _saved.insert(_saved.end(), reinterpret_cast<const uint8_t *>(&n), reinterpret_cast<const uint8_t *>(&n) + sizeof(n));
    _saved.insert(_saved.end(), static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + size);
    return position;
}

void Journal::listing(Table & table, ident_t ident)
{
    const std::pair<const Table *, ident_t> list(&table, ident);
    if (list == _lastListed) return;
    _lastListed = list;
    if (std::find(_listed.begin(), _listed.end(), list) != _listed.end()) return;
    _listed.push_back(list);
    push(Undo::Writes, table, ident, 0, table._writes[ident].size());
}

void Journal::unlisted(Table & table, ident_t ident, tid_t tid, bool present)
{
    // the next tuple of a run, also after the entry of the delete
    for (size_t back = 1; back <= 2 && back <= _undo.size(); ++back) {
        Undo & run = _undo[_undo.size() - back];
        if (run.kind == Undo::Deletes && run.table == &table && run.branch == ident && run.flag == present && run.tid + run.count == tid) {
            ++run.count;
            return;
        }
        if (run.kind != Undo::Delete) break;
    }
    push(Undo::Deletes, table, ident, tid, 0, nullptr, Source::None, present);
    _undo.back().count = 1;
}

std::string Journal::commit()
{
    _ended = true;
    return encode();
}

std::string Journal::encode()
{
    if (!_redo || _opCount == 0) return std::string();
    std::string record;
    Wal::putU8(record, Wal::Writes);
    Wal::putU32(record, static_cast<uint32_t>(_tables.size()));
    for (Table * table : _tables) {
        std::string name;
        for (auto & [tableName, owned] : _db.getTables()) {
            if (owned.get() == table) name = tableName;
        }
        if (name.empty()) throw std::logic_error("a write of a table outside the catalog");
        Wal::putString(record, name);
    }
    Wal::putU64(record, _opCount);
    record += _ops;
    std::string().swap(_ops);
    return record;
}

void Journal::undo(const Undo & entry)
{
    Table & table = *entry.table;
    // the values a write replaced, as a tuple of all columns
    auto previous = [&]() -> std::unique_ptr<SqlTuple> {
        if (entry.source == Source::Version) return load_version(entry.tid, table, reinterpret_cast<const VersionedTupleStorage *>(entry.value));
        if (entry.source != Source::Columns) throw std::logic_error("no previous values");
        std::vector<Native::Sql::value_op_t> values;
        const uint8_t * bytes = _saved.data() + entry.value;
        for (size_t column = 0, columns = table.getColumnCount(); column < columns; ++column) {
            values.push_back(Native::Sql::Value::load(bytes, table.getCI(column)->type));
            bytes += table.getColumn(column).getElementSize();
        }
        return std::make_unique<SqlTuple>(std::move(values));
    };
    switch (entry.kind) {
        case Undo::Insert:
            kill_rows(table, entry.branch, entry.tid, entry.value);
            break;
        case Undo::Delete:
            if (!entry.flag) break;
            for (tid_t tid = entry.tid; tid < entry.tid + entry.count; ++tid) table.getMembership().set(tid, entry.branch, true);
            break;
        case Undo::InPlace: {
#if BUFFER_MANAGEMENT
            Buffer::Epoch::Guard epoch;
#endif
            if (entry.source == Source::Columns) {
                const uint8_t * bytes = _saved.data() + entry.value;
                for (tid_t tid = entry.tid; tid < entry.tid + entry.count; ++tid) {
                    for (size_t column = 0, columns = table.getColumnCount(); column < columns; ++column) {
                        ColumnStorage & storage = table.getColumnForWrite(column);
                        std::memcpy(storage.mutableAt(tid), bytes, storage.getElementSize());
                        bytes += storage.getElementSize();
                    }
                }
            } else {
                restore_in_place(table, entry.tid, *previous());
            }
            break;
        }
        case Undo::Deferred: {
            // the values in place stay until the end of the statement, which writes them again
            InPlaceWrites * pending = table._inPlaceWrites;
            if (pending == nullptr) throw std::logic_error("the in-place writes ended before their undo");
            for (size_t i = 0; i < pending->writes.size(); ++i) {
                get_current_master(pending->writes[i].tid, table)->store(pending->tuples.data() + i * pending->tupleSize);
            }
            break;
        }
        case Undo::Version:
            if (entry.source == Source::Bytes) {
                uint64_t size = 0;
                std::memcpy(&size, _saved.data() + entry.value, sizeof(size));
                std::memcpy(entry.version->data, _saved.data() + entry.value + sizeof(size), size);
            } else {
                // the branch sees the version, which now holds the values it saw before
                previous()->store(entry.version->data);
            }
            break;
        case Undo::Writes:
            table._writes[entry.branch].resize(entry.value);
            break;
        case Undo::Deletes:
            for (tid_t tid = entry.tid; tid < entry.tid + entry.count; ++tid) {
                if (entry.flag) table._deleted[entry.branch].insert(tid);
                else table._deleted[entry.branch].erase(tid);
            }
            break;
    }
}

std::string Journal::rollback() noexcept
{
    _ended = true;
    std::string record;
    try {
        for (auto entry = _undo.rbegin(); entry != _undo.rend(); ++entry) undo(*entry);
        // the tids of undone inserts stay taken: the log replays them as rows of no branch, in the order of the inserts
        _tables.clear();
        _ops.clear();
        _opCount = 0;
        for (const Undo & entry : _undo) {
            if (entry.kind != Undo::Insert) continue;
            redo(Wal::DeadRows, *entry.table, entry.branch, entry.tid, nullptr);
            if (_redo) Wal::putU64(_ops, entry.value);
        }
        record = encode();
    } catch (const std::exception & e) {
        std::cerr << "the undo of a failed statement failed: " << e.what() << std::endl;
    }
    std::vector<Undo>().swap(_undo);
    std::vector<uint8_t>().swap(_saved);
    _listed.clear();
    _deferred.clear();
    _savedTable = nullptr;
    return record;
}
