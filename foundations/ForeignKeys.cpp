#include "foundations/ForeignKeys.hpp"

#include <algorithm>
#include <deque>
#include <unordered_set>

#include "foundations/PrimaryKeys.hpp"
#include "foundations/version_management.hpp"
#include "runtime/SqlTuple.hpp"
#include "runtime/SqlValues.hpp"

using Native::Sql::SqlTuple;
using tuple_p = std::unique_ptr<SqlTuple>;

namespace ForeignKeys {

Action parseAction(const std::string & name)
{
    if (name == "no action") return Action::NoAction;
    if (name == "restrict") return Action::Restrict;
    if (name == "cascade") return Action::Cascade;
    if (name == "set null") return Action::SetNull;
    throw std::invalid_argument("no action of a foreign key: " + name);
}

std::string actionName(Action action)
{
    switch (action) {
        case Action::NoAction: return "NO ACTION";
        case Action::Restrict: return "RESTRICT";
        case Action::Cascade: return "CASCADE";
        case Action::SetNull: return "SET NULL";
    }
    return "";
}

void add(Database & db, std::unique_ptr<ForeignKey> key)
{
    key->child->_references.push_back(key.get());
    key->parent->_referencedBy.push_back(key.get());
    db._foreignKeys.push_back(std::move(key));
}

std::optional<std::string> keyOfColumn(const Table & table, size_t column)
{
    auto has = [column](const std::vector<size_t> & columns) { return std::find(columns.begin(), columns.end(), column) != columns.end(); };
    for (const ForeignKey * key : table._references) if (has(key->columns)) return key->name;
    for (const ForeignKey * key : table._referencedBy) if (has(key->referenced)) return key->name;
    return std::nullopt;
}

namespace {

/// \returns The key of the columns of the tuple, or nothing if one of them is NULL (such a reference is not checked)
std::optional<std::string> keyOf(const SqlTuple & tuple, const std::vector<size_t> & columns)
{
    std::string key;
    for (size_t column : columns) {
        std::string part = BranchIndex::key(*tuple.values.at(column));
        if (part.empty()) return std::nullopt;
        key += part;
    }
    return key;
}

std::string inBranch(const Table & table, branch_id_t branch)
{
    if (branch == master_branch_id) return "";
    return " in branch " + table.getDatabase()._branches.at(branch)->name;
}

std::unique_ptr<SqlTuple> copy(const SqlTuple & tuple)
{
    std::vector<Native::Sql::value_op_t> values;
    for (auto & value : tuple.values) values.push_back(value->clone());
    return std::make_unique<SqlTuple>(std::move(values));
}

/// \returns The value for a column of \p type
Native::Sql::value_op_t asColumn(const Native::Sql::Value & value, Sql::SqlType type)
{
    if (Native::Sql::isNullable(value) && static_cast<const Native::Sql::NullableValue &>(value).isNull()) return Native::Sql::NullableValue::getNull(type);
    return Native::Sql::toColumnValue(Native::Sql::getAssociatedValue(value).clone(), type);
}

void addKey(KeyMap & map, const std::string & key, tid_t tid)
{
    auto & tids = map.tids[key];
    if (tids.empty() || tids.back() != tid) tids.push_back(tid);
}

/// \returns The key map of the columns of the table, filled with every version at its first use
KeyMap & keyMap(Table & table, const std::vector<size_t> & columns)
{
    for (auto & map : table._keyMaps) {
        if (map->columns == columns) return *map;
    }
    auto map = std::make_unique<KeyMap>();
    map->columns = columns;
    for (tid_t tid = 0, size = table._version_mgmt_column.size(); tid < size; ++tid) {
        const VersionEntry * entry = table._version_mgmt_column[tid].get();
        if (entry == nullptr) continue; // a row of a temporary table
        for (const void * element = chain_head(entry); element != nullptr; element = chain_next(entry, element)) {
            if (auto key = keyOf(*load_version(tid, table, element), columns)) addKey(*map, *key, tid);
        }
    }
    table._keyMaps.push_back(std::move(map));
    return *table._keyMaps.back();
}

/// \returns The tuples other than \p except that the branch sees with the key in the columns, with their versions; only the first if \p first
std::vector<std::pair<tid_t, tuple_p>> matching(Table & table, const std::vector<size_t> & columns, branch_id_t branch, const std::string & key,
                                                tid_t except = invalid_tid, bool first = false)
{
    std::vector<tid_t> candidates;
    if (const BranchIndex * index = table.getIndex(columns, branch)) {
        // the branch's index on the columns, such as that of the primary key, which holds the versions the branch sees
        index->lookup(key, candidates);
    } else {
        KeyMap & map = keyMap(table, columns);
        {
            std::lock_guard<std::mutex> lock(map.latch);
            auto found = map.tids.find(key);
            if (found != map.tids.end()) candidates = found->second;
        }
        std::sort(candidates.begin(), candidates.end());
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    }
    BranchReader reader(table.getDatabase(), branch);
    std::vector<std::pair<tid_t, tuple_p>> found;
    for (tid_t tid : candidates) {
        if (tid == except) continue;
        tuple_p version = load_visible(tid, table, reader);
        if (!version) continue;
        auto current = keyOf(*version, columns);
        if (!current || *current != key) continue;
        found.emplace_back(tid, std::move(version));
        if (first) break;
    }
    return found;
}

/// \returns Whether a tuple of the parent other than \p except has the key in the branch
bool present(const ForeignKey & key, branch_id_t branch, const std::string & value, tid_t except)
{
    return !matching(*key.parent, key.referenced, branch, value, except, true).empty();
}

/// The key the tuple (tid, or invalid_tid if it is inserted) references exists in the branch; throws Violation
void checkReference(const ForeignKey & key, branch_id_t branch, const SqlTuple & tuple, tid_t tid)
{
    auto reference = keyOf(tuple, key.columns);
    if (!reference) return;
    if (key.parent == key.child) {
        // a row may reference itself
        auto own = keyOf(tuple, key.referenced);
        if (own && *own == *reference) return;
    }
    if (present(key, branch, *reference, key.parent == key.child ? tid : invalid_tid)) return;
    throw Violation("insert or update on table \"" + key.childName + "\" violates foreign key constraint \"" + key.name + "\": key " +
                    describe_key(*key.child, key.columns, tuple) + " is not present in table \"" + key.parentName + "\"" + inBranch(*key.child, branch));
}

/// The rows of the child do not reference \p value of the tuple \p tid of the parent, which the write removes, unless another row of the parent keeps it; throws Violation
void checkRestricted(const ForeignKey & key, branch_id_t branch, tid_t tid, const SqlTuple & old, const std::string & value)
{
    if (present(key, branch, value, tid)) return;
    // a row that references itself goes with it
    if (matching(*key.child, key.columns, branch, value, key.child == key.parent ? tid : invalid_tid, true).empty()) return;
    throw Violation("update or delete on table \"" + key.parentName + "\" violates foreign key constraint \"" + key.name + "\" on table \"" + key.childName +
                    "\": key " + describe_key(*key.parent, key.referenced, old) + " is still referenced from table \"" + key.childName + "\"" +
                    inBranch(*key.parent, branch));
}

/// A write that an action of a foreign key makes: a delete, or new values of some columns of a row that still references the removed key
struct Work {
    Table * table;
    tid_t tid;
    branch_id_t branch;
    std::vector<size_t> columns; // the referencing columns
    std::string key;             // which they hold
    bool remove;
    std::vector<Native::Sql::value_op_t> values; // otherwise, of the columns
};

thread_local std::deque<Work> pending;
thread_local bool running = false;

/// Runs the writes, and those they cause, one after the other in the outermost call (no recursion, however long a chain of references is)
void run(std::vector<Work> work, QueryContext & ctx)
{
    for (auto & w : work) pending.push_back(std::move(w));
    if (running) return;
    running = true;
    struct Reset {
        ~Reset()
        {
            running = false;
            pending.clear();
        }
    } reset;
    while (!pending.empty()) {
        Work w = std::move(pending.front());
        pending.pop_front();
        BranchReader reader(w.table->getDatabase(), w.branch);
        tuple_p current = load_visible(w.tid, *w.table, reader);
        if (!current) continue; // deleted meanwhile
        auto reference = keyOf(*current, w.columns);
        if (!reference || *reference != w.key) continue; // changed meanwhile
        if (w.remove) {
            delete_tuple_with_branchId(w.tid, w.branch, *w.table, ctx);
            continue;
        }
        tuple_p tuple = copy(*current);
        for (size_t i = 0; i < w.columns.size(); ++i) tuple->values[w.columns[i]] = w.values[i]->clone();
        update_tuple_with_branchId(w.tid, w.branch, *tuple, *w.table, ctx);
    }
}

/// The writes of the action for the rows of the child that reference \p value of the parent; \p tuple: the new version of the parent row (ON UPDATE), or nullptr
void act(const ForeignKey & key, Action action, branch_id_t branch, const std::string & value, const SqlTuple * tuple, std::vector<Work> & work)
{
    if (action != Action::Cascade && action != Action::SetNull) return;
    for (auto & [child, version] : matching(*key.child, key.columns, branch, value)) {
        Work w{key.child, child, branch, key.columns, value, action == Action::Cascade && tuple == nullptr, {}};
        if (!w.remove) {
            for (size_t i = 0; i < key.columns.size(); ++i) {
                const Sql::SqlType type = key.child->getCI(key.columns[i])->type;
                if (action == Action::SetNull) {
                    w.values.push_back(Native::Sql::NullableValue::getNull(type));
                } else {
                    const Native::Sql::Value & updated = *tuple->values.at(key.referenced[i]);
                    if (!type.nullable && Native::Sql::isNullable(updated) && static_cast<const Native::Sql::NullableValue &>(updated).isNull()) {
                        throw Violation("foreign key constraint \"" + key.name + "\" cannot set column " + key.child->getCI(key.columns[i])->columnName + " of table \"" +
                                        key.childName + "\" to NULL");
                    }
                    w.values.push_back(asColumn(updated, type));
                }
            }
        }
        work.push_back(std::move(w));
    }
}

} // namespace

void addVersion(Table & table, tid_t tid, const SqlTuple & tuple)
{
    for (auto & map : table._keyMaps) {
        auto key = keyOf(tuple, map->columns);
        if (!key) continue;
        std::lock_guard<std::mutex> lock(map->latch);
        addKey(*map, *key, tid);
    }
}

namespace {

thread_local const Table * batchTable = nullptr; // whose rows InsertBatch checked

} // namespace

void checkInsert(Table & table, branch_id_t branch, const SqlTuple & tuple)
{
    if (batchTable == &table) return;
    for (const ForeignKey * key : table._references) checkReference(*key, branch, tuple, invalid_tid);
}

bool inBatch(const Table & table)
{
    return batchTable == &table;
}

InsertBatch::InsertBatch(Table & table, branch_id_t branch, const std::vector<const SqlTuple *> & rows) : _previous(batchTable)
{
    if (!table.primaryKeyColumns().empty()) PrimaryKeys::checkBatch(table, branch, rows);
    for (const ForeignKey * key : table._references) {
        std::unordered_set<std::string> own; // the keys of the rows, which they may reference
        if (key->parent == &table) {
            for (const SqlTuple * row : rows) {
                if (auto value = keyOf(*row, key->referenced)) own.insert(*value);
            }
        }
        std::unordered_set<std::string> found; // in the parent
        for (const SqlTuple * row : rows) {
            auto reference = keyOf(*row, key->columns);
            if (!reference || own.count(*reference) > 0 || found.count(*reference) > 0) continue;
            checkReference(*key, branch, *row, invalid_tid);
            found.insert(*reference);
        }
    }
    batchTable = &table;
}

InsertBatch::~InsertBatch()
{
    batchTable = _previous;
}

std::unique_ptr<SqlTuple> checkUpdate(Table & table, branch_id_t branch, tid_t tid, const SqlTuple & tuple)
{
    BranchReader reader(table.getDatabase(), branch);
    tuple_p old = load_visible(tid, table, reader);
    if (!old) return nullptr; // the update reports it
    for (const ForeignKey * key : table._references) {
        if (keyOf(tuple, key->columns) != keyOf(*old, key->columns)) checkReference(*key, branch, tuple, tid);
    }
    for (const ForeignKey * key : table._referencedBy) {
        auto before = keyOf(*old, key->referenced);
        if (!before || before == keyOf(tuple, key->referenced)) continue;
        if (key->onUpdate == Action::NoAction || key->onUpdate == Action::Restrict) checkRestricted(*key, branch, tid, *old, *before);
    }
    if (table._referencedBy.empty()) return nullptr;
    return old;
}

void afterUpdate(Table & table, branch_id_t branch, tid_t tid, const SqlTuple & old, const SqlTuple & tuple, QueryContext & ctx)
{
    std::vector<Work> work;
    for (const ForeignKey * key : table._referencedBy) {
        auto before = keyOf(old, key->referenced);
        if (!before || before == keyOf(tuple, key->referenced) || present(*key, branch, *before, invalid_tid)) continue;
        act(*key, key->onUpdate, branch, *before, &tuple, work);
    }
    if (!work.empty()) run(std::move(work), ctx);
}

std::unique_ptr<SqlTuple> checkDelete(Table & table, branch_id_t branch, tid_t tid)
{
    BranchReader reader(table.getDatabase(), branch);
    tuple_p old = load_visible(tid, table, reader);
    if (!old) return nullptr;
    for (const ForeignKey * key : table._referencedBy) {
        auto before = keyOf(*old, key->referenced);
        if (before && (key->onDelete == Action::NoAction || key->onDelete == Action::Restrict)) checkRestricted(*key, branch, tid, *old, *before);
    }
    return old;
}

void afterDelete(Table & table, branch_id_t branch, tid_t tid, const SqlTuple & old, QueryContext & ctx)
{
    std::vector<Work> work;
    for (const ForeignKey * key : table._referencedBy) {
        auto before = keyOf(old, key->referenced);
        if (!before || present(*key, branch, *before, invalid_tid)) continue;
        act(*key, key->onDelete, branch, *before, nullptr, work);
    }
    if (!work.empty()) run(std::move(work), ctx);
}

MergeCheck checkMerge(Database & db, branch_id_t dst, const std::unordered_map<Table *, std::unordered_map<tid_t, const SqlTuple *>> & changes)
{
    MergeCheck out;
    bool touched = false;
    for (auto & key : db._foreignKeys) touched = touched || changes.count(key->child) > 0 || changes.count(key->parent) > 0;
    if (!touched) return out;

    // the tables of foreign keys, as the target sees them before the merge and after it
    struct State {
        std::unordered_map<tid_t, std::shared_ptr<SqlTuple>> before, after;
    };
    std::unordered_map<Table *, State> tables;
    BranchReader reader(db, dst);
    auto load = [&](Table * table) {
        if (tables.count(table) > 0) return;
        State & state = tables[table];
        auto changed = changes.find(table);
        for (tid_t tid = 0, size = table->_version_mgmt_column.size(); tid < size; ++tid) {
            std::shared_ptr<SqlTuple> version = load_visible(tid, *table, reader);
            if (version) state.before[tid] = version;
            if (changed != changes.end()) {
                auto change = changed->second.find(tid);
                if (change != changed->second.end()) {
                    if (change->second != nullptr) state.after[tid] = copy(*change->second);
                    continue;
                }
            }
            if (version) state.after[tid] = version;
        }
    };
    for (auto & key : db._foreignKeys) {
        load(key->child);
        load(key->parent);
    }
    auto written = [&](Table * table, tid_t tid) {
        auto changed = changes.find(table);
        return changed != changes.end() && changed->second.count(tid) > 0;
    };

    std::unordered_map<Table *, std::unordered_set<tid_t>> cascaded;
    for (bool again = true; again && out.conflicts.empty(); ) {
        again = false;
        for (auto & owned : db._foreignKeys) {
            const ForeignKey & key = *owned;
            State & child = tables.at(key.child);
            State & parent = tables.at(key.parent);
            std::unordered_set<std::string> keys; // of the parent after the merge
            for (auto & [tid, tuple] : parent.after) {
                if (auto value = keyOf(*tuple, key.referenced)) keys.insert(*value);
            }
            std::unordered_map<std::string, std::vector<tid_t>> before; // the rows of the parent by their keys before the merge
            for (auto & [tid, tuple] : parent.before) {
                if (auto value = keyOf(*tuple, key.referenced)) before[*value].push_back(tid);
            }
            std::vector<tid_t> rows;
            for (auto & [tid, tuple] : child.after) rows.push_back(tid);
            std::sort(rows.begin(), rows.end());
            for (tid_t tid : rows) {
                auto row = child.after.find(tid);
                if (row == child.after.end()) continue; // deleted by an action of this key (a table that references itself)
                const SqlTuple & tuple = *row->second;
                auto reference = keyOf(tuple, key.columns);
                if (!reference || keys.count(*reference) > 0) continue;
                const std::string where = "table " + key.childName + ", tuple " + std::to_string(tid) + ": foreign key " + key.name + ": ";
                if (written(key.child, tid)) {
                    out.conflicts.push_back(where + "key " + describe_key(*key.child, key.columns, tuple) + " is not present in table " + key.parentName + " after the merge");
                    continue;
                }
                // the target's rows of the parent with the key: deleted, or with another key now
                bool deleted = false;
                std::shared_ptr<SqlTuple> updated;
                auto had = before.find(*reference);
                if (had != before.end()) {
                    for (tid_t p : had->second) {
                        auto now = parent.after.find(p);
                        if (now == parent.after.end()) deleted = true;
                        else updated = now->second;
                    }
                }
                if (!deleted && !updated) {
                    out.conflicts.push_back(where + "key " + describe_key(*key.child, key.columns, tuple) + " is not present in table " + key.parentName);
                    continue;
                }
                const Action action = deleted ? key.onDelete : key.onUpdate;
                if (action == Action::NoAction || action == Action::Restrict) {
                    out.conflicts.push_back(where + "the merge " + (deleted ? "deletes" : "changes") + " key " + describe_key(*key.child, key.columns, tuple) +
                                            " of table " + key.parentName + ", which the tuple references");
                    continue;
                }
                if (action == Action::Cascade && deleted) {
                    child.after.erase(row);
                } else {
                    auto changed = copy(tuple);
                    for (size_t i = 0; i < key.columns.size(); ++i) {
                        const Sql::SqlType type = key.child->getCI(key.columns[i])->type;
                        changed->values[key.columns[i]] = action == Action::SetNull ? Native::Sql::NullableValue::getNull(type)
                                                                                   : asColumn(*updated->values.at(key.referenced[i]), type);
                    }
                    row->second = std::move(changed);
                }
                cascaded[key.child].insert(tid);
                again = true;
            }
        }
    }
    if (!out.conflicts.empty()) return out;
    for (auto & [table, tids] : cascaded) {
        std::vector<tid_t> sorted(tids.begin(), tids.end());
        std::sort(sorted.begin(), sorted.end());
        for (tid_t tid : sorted) {
            const void * predecessor = reader.visible(table->_version_mgmt_column[tid].get());
            auto after = tables.at(table).after.find(tid);
            out.cascades.push_back({table, tid, after == tables.at(table).after.end() ? nullptr : copy(*after->second), predecessor});
        }
    }
    return out;
}

} // end namespace ForeignKeys
