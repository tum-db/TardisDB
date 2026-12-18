// Primary keys: an index on the key in every branch, which keeps the keys of the rows a branch sees unique when a row is written and when a merge writes rows

#pragma once

#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "foundations/Database.hpp"

namespace Native { namespace Sql { class SqlTuple; } }

namespace PrimaryKeys {

/// A write that duplicates a key (SQLSTATE 23505)
struct Violation : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Creates the index of the primary key in every branch of the table, which was just created; forks inherit it
void create(Table & table);

/// Creates the indexes of the primary key that branches lack (a snapshot of an earlier format)
void complete(Table & table);

/// Before the tuple \p tid (invalid_tid if it is inserted) takes the values of \p tuple in the branch: no other row the branch sees has its key; throws Violation
void check(Table & table, branch_id_t branch, const Native::Sql::SqlTuple & tuple, tid_t tid = invalid_tid);

/// The rows one statement inserts into the branch at once: their keys are new and differ; throws Violation
void checkBatch(Table & table, branch_id_t branch, const std::vector<const Native::Sql::SqlTuple *> & rows);

/// The keys after a merge into \p dst that writes \p changes (per table the new tuples, nullptr for deletes): \returns The rows that would duplicate a key, as conflicts
std::vector<std::string> checkMerge(branch_id_t dst, const std::unordered_map<Table *, std::unordered_map<tid_t, const Native::Sql::SqlTuple *>> & changes);

} // end namespace PrimaryKeys
