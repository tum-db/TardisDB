//
// Created by Blum Thomas on 2020-06-18.
//

#ifndef PROTODB_QUERYCOMPILER_HPP
#define PROTODB_QUERYCOMPILER_HPP

#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "foundations/Database.hpp"
#include "foundations/InformationUnit.hpp"
#include "sql/SqlType.hpp"

namespace Native { namespace Sql { class SqlTuple; } }


namespace QueryCompiler {

    struct BenchmarkResult {
        double parsingTime;
        double analysingTime;
        double translationTime;
        double llvmCompilationTime;
        double executionTime;
        iu_set_t columns;

        BenchmarkResult () : parsingTime(0), analysingTime(0), translationTime(0), llvmCompilationTime(0), executionTime(0) {}

        BenchmarkResult& operator+=(const BenchmarkResult& rhs) {
          parsingTime += rhs.parsingTime;
          analysingTime += rhs.analysingTime;
          translationTime += rhs.translationTime;
          llvmCompilationTime += rhs.llvmCompilationTime;
          executionTime += rhs.executionTime;
          columns = rhs.columns;
          return *this;
        }
    };

    /// Statements may run concurrently from several threads; each holds latches (see queryCompiler.cpp)
    enum class Latching {
        Serial, // one statement at a time
        Table,  // on the catalog and on the tables a statement accesses
        Branch, // in addition on the branches it accesses: updates and deletes in a branch other than
                // main exclude only the readers and writers of that branch (the default)
    };
    extern Latching latching;

    /// Where the time of a statement went, in milliseconds. Compilation is parsing, analysis, translation
    /// (the generation of the code) and the compilation of the generated code (LLVM's passes and machine
    /// code); execution is the rest, mostly the generated code, and also what a statement computes
    /// outside of it (the rows of WITH and set operations) and
    /// the time it waits for latches. A statement of several queries adds up the times of all of them.
    struct Timing {
        double parsing = 0;
        double analysis = 0;
        double translation = 0;
        double llvm = 0;
        double execution = 0;
        double total = 0;
        double compilation() const { return parsing + analysis + translation + llvm; }
    };

    /// SET enable_hashjoin | enable_mergejoin = on | off, as in PostgreSQL, for the statements of the current
    /// thread: with the hash join off and the merge join on, joins sort and merge (Algebra::JoinMethod)
    /// \returns false for another setting; \throws std::invalid_argument for a value other than on or off
    bool setSetting(const std::string & name, const std::string & value);

    /// \returns The value of a setting of setSetting() ("on" or "off"), "" for another
    std::string getSetting(const std::string & name);

    /// Executes a statement and prints its rows (EXPLAIN [ANALYZE]: the plan as JSON)
    /// \returns Its times
    Timing compileAndExecute(const std::string & query, Database &db, void *callbackFunction = nullptr);

    BenchmarkResult compileAndBenchmark(const std::string & query, Database &db, void *callbackFunction = nullptr);

    /// What a statement executed by execute() returned
    struct StatementResult {
        std::vector<std::string> columnNames; // of the result tuples, in their order
        std::vector<Sql::SqlType> columnTypes;
        bool returnsRows = false;             // a query, even one without rows
        uint64_t rows = 0;                    // returned, or written by INSERT, UPDATE and DELETE
        std::string tag;                      // the statement, as PostgreSQL names it ("SELECT", "INSERT", ...)
        std::string notice;                   // a message for the client, e.g. of MERGE
        Timing timing;                        // of the statement
    };

    /// Snapshot: a commit fails if another wrote a tuple the transaction wrote; Serializable: also if another wrote a table it read
    enum class Isolation { Snapshot, Serializable };

    /// A transaction of a session over several statements (BEGIN ... COMMIT). It runs in a private branch,
    /// its snapshot, forked from the session's branch at BEGIN: its statements see the branch as it was
    /// then, with their own writes, and other statements do not see these writes. COMMIT merges the
    /// snapshot into the branch with MergePolicy::FirstCommitterWins and drops it; ROLLBACK drops it.
    /// This is snapshot isolation: of two transactions that write the same tuple, the second to commit
    /// fails, while two that each read what the other writes may both commit (write skew).
    /// With Isolation::Serializable, a commit that writes also fails if a table the transaction read was
    /// written in the branch since BEGIN: the transactions are then serializable in the order of their commits.
    struct Transaction {
        std::string branch;   // of the session, which the transaction commits into
        std::string snapshot; // the private branch, under a name that no statement can name
        Isolation isolation = Isolation::Snapshot;
        mutable std::set<std::string> reads; // the tables its statements read (Isolation::Serializable)
    };

    /// A statement that a transaction does not allow, or a commit that conflicts, with its SQLSTATE
    struct TransactionError : std::runtime_error {
        TransactionError(const std::string & sqlState, const std::string & message) : std::runtime_error(message), sqlState(sqlState) { }
        std::string sqlState;
    };

    /// BEGIN in \p branch. Like the statements that change the catalog, BEGIN, COMMIT and ROLLBACK hold
    /// the catalog latch exclusive: they create, merge and drop the snapshot.
    Transaction beginTransaction(Database & db, const std::string & branch, Isolation isolation = Isolation::Snapshot);

    /// COMMIT. \throws TransactionError (40001) if a transaction that committed since the BEGIN of this
    /// one, or a statement outside of transactions, wrote a tuple this one wrote or, if serializable, a table it read; nothing is committed then
    void commitTransaction(Database & db, const Transaction & transaction);

    /// ROLLBACK
    void rollbackTransaction(Database & db, const Transaction & transaction);

    /// CHECKPOINT: a snapshot of the database in its data directory, which starts an empty write-ahead log (Wal.hpp); throws without a data directory or while a transaction is open
    void checkpoint(Database & db);

    /// EXPLAIN [ ANALYZE ] [ VERBOSE ] [ ( option , ... ) ] statement, with the options ANALYZE and VERBOSE [ boolean ] and FORMAT
    /// JSON (VERBOSE: the outputs of every operator, named, which executePlan() reads back): one row with one column "QUERY PLAN" (text), the plan in JSON as PostgreSQL's FORMAT JSON
    /// shapes it: the tree of physical operators ("Node Type", the relation and branches, conditions and
    /// output columns), "Planning Time" (parsing and analysis), "Translation Time" and, with ANALYZE, which
    /// executes the statement (and its writes), "Actual Rows" per operator, "Compilation Time" and
    /// "Execution Time". A statement of several queries (WITH, set operations)
    /// shows each query it ran, and needs ANALYZE. execute() and compileAndExecute() take it.
    ///
    /// Executes one statement on behalf of a session: relations without VERSION are read and written
    /// in \p branch, and every result tuple goes to \p sink (refilled for the next row; called by
    /// the workers of a parallel scan under the result latch). \p described receives the columns
    /// of the result before the first tuple. In a \p transaction, the statement reads and writes its
    /// snapshot in place of \p branch; it may read other branches (as they are when it runs), but it
    /// writes only the snapshot, and only SELECT, INSERT, UPDATE and DELETE run (TransactionError 25001).
    StatementResult execute(const std::string & query, Database & db, const std::string & branch,
                            const std::function<void(Native::Sql::SqlTuple *)> & sink,
                            const std::function<void(const StatementResult &)> & described = nullptr,
                            const Transaction * transaction = nullptr);

    /// Executes the plan of a query that EXPLAIN (VERBOSE, FORMAT JSON) wrote, as it is (\ip of the sql shell): its rows go to \p sink; with \p explain, \p sink receives one row instead, the plan as it ran, as EXPLAIN ANALYZE VERBOSE shows it
    StatementResult executePlan(const std::string & json, Database & db, const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                const std::function<void(const StatementResult &)> & described = nullptr, bool explain = false);

}

#endif //PROTODB_QUERYCOMPILER_HPP
