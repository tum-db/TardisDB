#include "foundations/PrimaryKeys.hpp"

#include <algorithm>
#include <iostream>
#include <optional>
#include <unordered_set>

#include "foundations/version_management.hpp"
#include "runtime/SqlTuple.hpp"

using Native::Sql::SqlTuple;

namespace PrimaryKeys {

void create(Table & table)
{
    for (auto & [id, branch] : table.getDatabase()._branches) {
        table._indexes.push_back(std::make_shared<BranchIndex>(table.primaryKeyName(), table.primaryKeyColumns(), id));
    }
}

void complete(Table & table)
{
    if (table.primaryKeyColumns().empty()) return;
    for (auto & [id, branch] : table.getDatabase()._branches) {
        if (table.getIndex(table.primaryKeyColumns(), id) != nullptr) continue;
        auto index = std::make_shared<BranchIndex>(table.primaryKeyName(), table.primaryKeyColumns(), id);
        try {
            build_index(table, *index);
        } catch (const std::exception & e) {
            std::cerr << "the primary key " << table.primaryKeyName() << " is not checked in branch " << branch->name << ": " << e.what() << std::endl;
            continue;
        }
        table._indexes.push_back(std::move(index));
    }
}

namespace {

std::string inBranch(const Table & table, branch_id_t branch)
{
    if (branch == master_branch_id) return "";
    return " in branch " + table.getDatabase()._branches.at(branch)->name;
}

/// \returns A tuple other than \p tid and those of \p skip that the branch sees with the key, or invalid_tid
tid_t holder(Table & table, branch_id_t branch, const std::string & key, tid_t tid,
             const std::unordered_map<tid_t, const SqlTuple *> * skip = nullptr)
{
    const BranchIndex * index = table.getIndex(table.primaryKeyColumns(), branch);
    if (index == nullptr) return invalid_tid; // a branch whose index could not be built (complete())
    std::vector<tid_t> candidates;
    index->lookup(key, candidates);
    std::optional<BranchReader> reader; // only for other candidates, mostly none
    for (tid_t candidate : candidates) {
        if (candidate == tid || (skip != nullptr && skip->count(candidate) > 0)) continue;
        if (!reader) reader.emplace(table.getDatabase(), branch);
        auto version = load_visible(candidate, table, *reader);
        if (version && BranchIndex::key(*version, table.primaryKeyColumns()) == key) return candidate;
    }
    return invalid_tid;
}

[[noreturn]] void duplicate(const Table & table, branch_id_t branch, const SqlTuple & tuple)
{
    throw Violation("duplicate key value violates unique constraint \"" + table.primaryKeyName() + "\": key " +
                    describe_key(table, table.primaryKeyColumns(), tuple) + " already exists" + inBranch(table, branch));
}

} // namespace

void check(Table & table, branch_id_t branch, const SqlTuple & tuple, tid_t tid)
{
    const std::string key = BranchIndex::key(tuple, table.primaryKeyColumns());
    if (key.empty()) return; // NULL, which NOT NULL rejects
    if (holder(table, branch, key, tid) != invalid_tid) duplicate(table, branch, tuple);
}

void checkBatch(Table & table, branch_id_t branch, const std::vector<const SqlTuple *> & rows)
{
    std::unordered_set<std::string> keys;
    keys.reserve(rows.size());
    for (const SqlTuple * row : rows) {
        const std::string key = BranchIndex::key(*row, table.primaryKeyColumns());
        if (key.empty()) continue;
        if (!keys.insert(key).second || holder(table, branch, key, invalid_tid) != invalid_tid) duplicate(table, branch, *row);
    }
}

std::vector<std::string> checkMerge(branch_id_t dst, const std::unordered_map<Table *, std::unordered_map<tid_t, const SqlTuple *>> & changes)
{
    std::vector<std::string> conflicts;
    for (auto & [table, rows] : changes) {
        if (table->primaryKeyColumns().empty()) continue;
        std::string tableName;
        for (auto & [name, owned] : table->getDatabase().getTables()) {
            if (owned.get() == table) tableName = name;
        }
        std::vector<tid_t> written;
        for (auto & [tid, tuple] : rows) {
            if (tuple != nullptr) written.push_back(tid);
        }
        std::sort(written.begin(), written.end());
        std::unordered_map<std::string, tid_t> keys; // of the written rows
        for (tid_t tid : written) {
            const SqlTuple & tuple = *rows.at(tid);
            const std::string key = BranchIndex::key(tuple, table->primaryKeyColumns());
            if (key.empty()) continue;
            const std::string where = "table " + tableName + ", tuple " + std::to_string(tid) + ": primary key " + table->primaryKeyName() + ": key " +
                                      describe_key(*table, table->primaryKeyColumns(), tuple);
            auto [first, fresh] = keys.emplace(key, tid);
            if (!fresh) {
                conflicts.push_back(where + " is also held by tuple " + std::to_string(first->second) + " after the merge");
                continue;
            }
            // the rows of the target that the merge does not write keep their keys
            const tid_t other = holder(*table, dst, key, tid, &rows);
            if (other != invalid_tid) conflicts.push_back(where + " is held by tuple " + std::to_string(other) + " in the target");
        }
    }
    return conflicts;
}

} // end namespace PrimaryKeys
