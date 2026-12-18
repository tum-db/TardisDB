// Foreign keys between tables: checked per branch when a row is written, with the actions of ON DELETE and ON UPDATE, and when a merge would break them

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "foundations/Database.hpp"

namespace Native { namespace Sql { class SqlTuple; } }
struct QueryContext;

namespace ForeignKeys {

/// What a write of the parent does to the rows that reference a key it removes
enum class Action : uint8_t { NoAction, Restrict, Cascade, SetNull };

/// \returns The action of its name in lower case: "no action", "restrict", "cascade" or "set null"
Action parseAction(const std::string & name);

/// \returns The name of the action as SQL spells it
std::string actionName(Action action);

/// FOREIGN KEY (columns) REFERENCES parent (referenced): the columns of a row hold NULL or the key of a row of the parent that its branch sees
struct ForeignKey {
    std::string name;
    std::string childName, parentName;
    Table * child = nullptr;
    Table * parent = nullptr;
    std::vector<size_t> columns;    // of the child, columns of CREATE TABLE
    std::vector<size_t> referenced; // of the parent, as many of the same types
    Action onDelete = Action::NoAction;
    Action onUpdate = Action::NoAction;
};

/// A write that violates a foreign key (SQLSTATE 23503)
struct Violation : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// The tuples of every version of a table by the key of some of its columns; stale entries are filtered by the readers
struct KeyMap {
    std::vector<size_t> columns;
    std::mutex latch;
    std::unordered_map<std::string, std::vector<tid_t>> tids;
};

/// Adds the foreign key, whose tables and columns the analysis checked, to the database and its tables
void add(Database & db, std::unique_ptr<ForeignKey> key);

/// \returns Whether a write of the table needs the checks of foreign keys (it references or is referenced)
inline bool involved(const Table & table) { return !table._references.empty() || !table._referencedBy.empty(); }

/// \returns Whether the column takes part in a foreign key, in the table that references or in the one referenced, with the name of the key
std::optional<std::string> keyOfColumn(const Table & table, size_t column);

/// Adds the tuple to the key maps of the table (index_tuple, for every version that is written)
void addVersion(Table & table, tid_t tid, const Native::Sql::SqlTuple & tuple);

/// Before an insert into the branch: the keys the tuple references exist; throws Violation
void checkInsert(Table & table, branch_id_t branch, const Native::Sql::SqlTuple & tuple);

/// \returns Whether the rows an insert into the table writes are checked (by InsertBatch, else one at a time): it references or has a primary key
inline bool checksInserts(const Table & table) { return !table._references.empty() || !table.primaryKeyColumns().empty(); }

/// \returns Whether an InsertBatch of the table is active, whose rows were checked
bool inBatch(const Table & table);

/// The rows one statement inserts into the branch at once: their keys are new (PrimaryKeys::checkBatch), their references exist or are among the rows (a table that references itself); meanwhile their inserts skip the checks of single rows
class InsertBatch {
public:
    InsertBatch(Table & table, branch_id_t branch, const std::vector<const Native::Sql::SqlTuple *> & rows);
    ~InsertBatch();
    InsertBatch(const InsertBatch &) = delete;
    InsertBatch & operator=(const InsertBatch &) = delete;

private:
    const Table * _previous;
};

/// Before an update of the tuple in the branch: changed references exist, removed keys are not restricted; throws Violation. \returns The version the branch sees, for afterUpdate(), if the table is referenced
std::unique_ptr<Native::Sql::SqlTuple> checkUpdate(Table & table, branch_id_t branch, tid_t tid, const Native::Sql::SqlTuple & tuple);

/// After the update: the actions of ON UPDATE for the keys it removed
void afterUpdate(Table & table, branch_id_t branch, tid_t tid, const Native::Sql::SqlTuple & old, const Native::Sql::SqlTuple & tuple, QueryContext & ctx);

/// Before a delete of the tuple in the branch: its key is not restricted; throws Violation. \returns The version the branch sees, for afterDelete(), if the table is referenced
std::unique_ptr<Native::Sql::SqlTuple> checkDelete(Table & table, branch_id_t branch, tid_t tid);

/// After the delete: the actions of ON DELETE for its key
void afterDelete(Table & table, branch_id_t branch, tid_t tid, const Native::Sql::SqlTuple & old, QueryContext & ctx);

/// A write a merge adds for foreign keys: a delete (no tuple) or an update of a tuple the merge does not write
struct Cascade {
    Table * table;
    tid_t tid;
    std::unique_ptr<Native::Sql::SqlTuple> tuple;
    const void * predecessor; // the version of the target
};

struct MergeCheck {
    std::vector<std::string> conflicts;
    std::vector<Cascade> cascades;
};

/// The foreign keys after a merge into \p dst that writes \p changes (per table the new tuples, nullptr for deletes): broken references of written rows and restricted keys are conflicts, the others take their actions
MergeCheck checkMerge(Database & db, branch_id_t dst, const std::unordered_map<Table *, std::unordered_map<tid_t, const Native::Sql::SqlTuple *>> & changes);

} // end namespace ForeignKeys
