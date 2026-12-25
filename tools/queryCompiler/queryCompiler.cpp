//
// Created by josef on 06.01.17.
//

#include "queryCompiler/queryCompiler.hpp"
#include "queryCompiler/TableFunctions.hpp"
#include "queryCompiler/Derivation.hpp"
#include "queryCompiler/JsonPlan.hpp"
#include "semanticAnalyser/CopyFormat.hpp"
#include "foundations/TableTarget.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <cstdio>
#include <mutex>
#include <cctype>
#include <exception>
#include <iostream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

#include <llvm/Support/raw_ostream.h>
#include "codegen/LLVMCompat.hpp"
#include <llvm/IR/Verifier.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/Analysis/Passes.h>
#include <llvm/Analysis/LoopPass.h>
#include <llvm/Transforms/Scalar.h>
#include <llvm/Transforms/Scalar/GVN.h>
#include <llvm/Transforms/IPO.h>
#include <llvm/Transforms/IPO/FunctionAttrs.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Target/TargetMachine.h>
#include "sqlParser/SQLParser.hpp"

#include "algebra/logical/operators.hpp"
#include "algebra/translation.hpp"
#include "algebra/physical/operators.hpp"
#include "codegen/CodeGen.hpp"
#include "foundations/exceptions.hpp"
#include "foundations/version_management.hpp"
#include "queryExecutor/queryExecutor.hpp"

#include "semanticAnalyser/SemanticAnalyser.hpp"
#include "semanticAnalyser/Lambda.hpp"
#include "foundations/ForeignKeys.hpp"
#include "foundations/Journal.hpp"
#include "foundations/Wal.hpp"
#include "runtime/SqlTuple.hpp"
#include "runtime/SqlValues.hpp"
#include "sql/SqlCasts.hpp"
#include "sqlParser/Expression.hpp"
#include "sqlParser/ParserResult.hpp"

namespace QueryCompiler {

    Latching latching = Latching::Branch;

    namespace settings {
        extern thread_local bool eagerConversion;
    }

    namespace {

    std::mutex serialLatch;

    /// Confines a statement of a transaction to its snapshot: the session's branch is read and written
    /// in the snapshot. VERSION ALL, DESCENDANTS and LEAVES select committed branches only, as they are
    /// when the statement runs. Statements that change the catalog would survive a rollback, and writes
    /// of other branches would not be merged at commit: neither runs.
    /// A serializable transaction notes the tables it reads and reads no other branch, whose later writes its commit would not check.
    void confine(semanticalAnalysis::SQLParserResult & statement, const Transaction & transaction, Database & db) {
        using OpType = semanticalAnalysis::SQLParserResult::OpType;
        auto redirect = [&](std::string & version) {
            auto it = db._branchMapping.find(version); // main is also called master
            auto session = db._branchMapping.find(transaction.branch);
            if (it != db._branchMapping.end() && session != db._branchMapping.end() && it->second == session->second) {
                version = transaction.snapshot;
            }
        };
        auto write = [&](semanticalAnalysis::Relation & relation, const std::string & tag) {
            redirect(relation.version);
            if (relation.version != transaction.snapshot) {
                throw TransactionError("25001", tag + " of branch " + relation.version + " cannot run inside a transaction of branch " + transaction.branch);
            }
        };
        const bool serializable = (transaction.isolation == Isolation::Serializable);
        auto note = [&](const semanticalAnalysis::Relation & relation) {
            if (!serializable) return;
            if (!relation.versionScope.empty() || relation.version != transaction.snapshot) {
                throw TransactionError("0A000", "a serializable transaction of branch " + transaction.branch + " cannot read other branches of table " + relation.name);
            }
            transaction.reads.insert(relation.name);
        };
        std::function<void(semanticalAnalysis::SelectStatement &)> select = [&](semanticalAnalysis::SelectStatement & stmt) {
            for (auto & relation : stmt.relations) {
                if (relation.subquery) {
                    select(*relation.subquery);
                    continue;
                }
                // the temporary tables of the statement (WITH, SELECT without FROM) are read in master
                if (sqlExpressions::isInternalTable(relation.name) || TemporaryTables::find(db, relation.name) != nullptr) continue;
                if (relation.versionScope.empty() || relation.versionScope == "set" || relation.versionScope == "diff") {
                    redirect(relation.version);
                    for (auto & version : relation.versionSet) redirect(version);
                }
                note(relation);
            }
        };
        switch (statement.opType) {
            case OpType::Select:
                select(*statement.selectStmt);
                break;
            case OpType::Insert: write(statement.insertStmt->relation, "INSERT"); break;
            case OpType::Update:
                write(statement.updateStmt->relation, "UPDATE");
                note(statement.updateStmt->relation);
                break;
            case OpType::Delete:
                write(statement.deleteStmt->relation, "DELETE");
                note(statement.deleteStmt->relation);
                break;
            default:
                throw TransactionError("25001", "only SELECT, INSERT, UPDATE and DELETE run inside a transaction");
        }
    }

    /// The latches of a statement, held from its analysis to the end of its execution. Statements that
    /// change tables or branches hold the catalog latch exclusive; all others hold it shared and latch
    /// the tables they access in the order of their addresses, shared for reading and exclusive for
    /// writing. With Latching::Branch, updates and deletes in a branch other than main hold the table
    /// shared and their branch exclusive, and reads hold their branches shared (after the analysis has
    /// found them, in the order of their ids): a branch's writes change nothing another branch reads.
    /// Updates of main, and with eager membership its deletes, hold the table shared and main exclusive
    /// too; updates complete their in-place writes at the end (InPlaceWrites), and the other statements
    /// that hold a table shared enter its ReaderEpochs once they hold all their latches, so that those
    /// writes can wait for them. Inserts, one at a time per table (Table::_insertLatch), hold the table
    /// shared and their branch exclusive if the tuple fits into the storage without moving it
    /// (Table::capacity()); otherwise they hold the table exclusive and the storage grows. The latches prefer writers (SharedLatch), so that statements which
    /// keep overlapping do not starve one that changes the catalog.
    class StatementLatches {
    public:
        /// \p query: the relations the query of an INSERT reads (its table is then latched exclusive, for any number of rows)
        StatementLatches(Database & db, semanticalAnalysis::SQLParserResult & statement, const Transaction * transaction = nullptr,
                         const std::vector<std::string> * query = nullptr) : _db(db), _uncaught(std::uncaught_exceptions()) {
            using OpType = semanticalAnalysis::SQLParserResult::OpType;
            if (db._wal != nullptr && statement.opType != OpType::Select && db._wal->failed()) {
                throw std::runtime_error("the write-ahead log has failed: the database takes no more writes");
            }
            acquire(db, statement, transaction, query);
            // the writes of rows are journaled, the other changes logged as statements (Journal.hpp, Wal.hpp)
            switch (statement.opType) {
                case OpType::Insert: case OpType::Update: case OpType::Delete: case OpType::Copy:
                    if (Journal::current() == nullptr && (atomic_statements || db._wal != nullptr)) _journal.emplace(db, db._wal != nullptr && Wal::recordsRows());
                    break;
                case OpType::Select: case OpType::Unknown:
                    break;
                default:
                    _logsStatement = true;
            }
        }

        /// Latches the branches a read accesses, once the analysis has found them
        void latchReadBranches(Database & db, const std::set<branch_id_t> & branches) {
            if (_readsBranches) {
                for (branch_id_t branch : branches) {
                    auto it = db._branches.find(branch);
                    if (it != db._branches.end()) _sharedBranches.emplace_back(it->second->latch);
                }
            }
            // from now on, the statement waits for no other one
            for (Table * table : _readTables) {
                _epochs.emplace_back(table, table->_readers.enter());
            }
        }

        ~StatementLatches() {
            // under the latches, so that the log has the order in which the statements saw each other's writes
            try {
                endJournal();
            } catch (const std::exception & e) {
                std::cerr << "the end of a statement failed: " << e.what() << std::endl;
            }
            for (auto & [table, slot] : _epochs) {
                table->_readers.leave(slot);
            }
            if (_inPlaceTable != nullptr) {
                finish_in_place_writes(*_inPlaceTable, _inPlaceWrites);
            }
        }

    private:
        /// Commits the journal, or undoes its writes if the statement failed, and appends the record of the statement to the log
        void endJournal() {
            const bool failed = std::uncaught_exceptions() > _uncaught;
            std::string record;
            if (_journal) {
                record = failed ? _journal->rollback() : _journal->commit();
                _journal.reset();
            } else if (_logsStatement && !failed && _db._wal != nullptr) {
                if (const Wal::StatementScope * scope = Wal::StatementScope::current()) {
                    Wal::putU8(record, Wal::Statement);
                    Wal::putString(record, scope->branch);
                    Wal::putU8(record, settings::eagerConversion);
                    Wal::putString(record, scope->text);
                }
            }
            if (!record.empty()) Wal::append(_db, record);
        }

        void acquire(Database & db, semanticalAnalysis::SQLParserResult & statement, const Transaction * transaction,
                     const std::vector<std::string> * query) {
            using OpType = semanticalAnalysis::SQLParserResult::OpType;
            // a transaction's statement is confined to its snapshot under the latches, since BEGIN changes the catalog
            if (latching == Latching::Serial) {
                _serial = std::unique_lock<std::mutex>(serialLatch);
                if (transaction != nullptr) confine(statement, *transaction, db);
                return;
            }
            std::vector<std::string> read, written;
            const semanticalAnalysis::Relation * branchWrite = nullptr; // updated or deleted in
            const semanticalAnalysis::Relation * insertInto = nullptr;
            switch (statement.opType) {
                case OpType::Select:
                    for (auto & relation : statement.selectStmt->relations) read.push_back(relation.name);
                    _readsBranches = (latching == Latching::Branch);
                    break;
                case OpType::Insert:
                    insertInto = &statement.insertStmt->relation;
                    if (query != nullptr) {
                        read = *query;
                        _readsBranches = (latching == Latching::Branch);
                    }
                    break;
                case OpType::Update: branchWrite = &statement.updateStmt->relation; _writesInPlace = true; break;
#if LAZY_MEMBERSHIP
                // a delete adds an entry to the membership of the table, which all branches read
                case OpType::Delete: written.push_back(statement.deleteStmt->relation.name); break;
#else
                // a delete in main changes only the bitmap column of main
                case OpType::Delete: branchWrite = &statement.deleteStmt->relation; break;
#endif
                default:
                    _exclusiveCatalog = std::unique_lock<SharedLatch>(db._catalogLatch);
                    if (transaction != nullptr) confine(statement, *transaction, db);
                    return;
            }
            _sharedCatalog = std::shared_lock<SharedLatch>(db._catalogLatch);
            if (transaction != nullptr) confine(statement, *transaction, db);
            {
                // a write of a table with foreign keys reads and writes the tables they connect: alone, as the statements that change the catalog
                const std::string * name = insertInto != nullptr ? &insertInto->name : branchWrite != nullptr ? &branchWrite->name
                                         : written.empty() ? nullptr : &written.front();
                Table * table = name != nullptr ? db.getTable(*name) : nullptr;
                if (table != nullptr && ForeignKeys::involved(*table)) {
                    _sharedCatalog.unlock();
                    _exclusiveCatalog = std::unique_lock<SharedLatch>(db._catalogLatch);
                    return;
                }
            }

            Branch * writtenBranch = nullptr;
            if (insertInto != nullptr) {
                Table * table = db.getTable(insertInto->name);
                auto it = db._branchMapping.find(insertInto->version);
                if (latching == Latching::Branch && query == nullptr && table != nullptr && it != db._branchMapping.end()) {
                    // one insert at a time; it decides whether the tuple fits without moving the storage
                    _insertLatch = std::unique_lock<std::mutex>(table->_insertLatch);
                    if (table->size() < table->capacity()) {
                        read.push_back(insertInto->name);
                        writtenBranch = db._branches.at(it->second).get();
                    } else {
                        written.push_back(insertInto->name);
                    }
                } else {
                    written.push_back(insertInto->name);
                }
            }
            if (branchWrite != nullptr) {
                auto it = db._branchMapping.find(branchWrite->version);
                if (latching == Latching::Branch && it != db._branchMapping.end()) {
                    read.push_back(branchWrite->name);
                    writtenBranch = db._branches.at(it->second).get();
                    if (it->second == master_branch_id && _writesInPlace) {
                        _inPlaceTable = db.getTable(branchWrite->name);
                    }
                } else {
                    written.push_back(branchWrite->name);
                }
            }

            std::vector<std::pair<Table *, bool>> tables; // table, exclusive
            for (auto * names : {&read, &written}) {
                for (auto & name : *names) {
                    Table * table = db.getTable(name);
                    if (table != nullptr) tables.emplace_back(table, names == &written);
                }
            }
            // a table read and written is latched once, exclusive
            std::sort(tables.begin(), tables.end(), [](auto & a, auto & b) {
                return a.first < b.first || (a.first == b.first && a.second > b.second);
            });
            tables.erase(std::unique(tables.begin(), tables.end(), [](auto & a, auto & b) { return a.first == b.first; }), tables.end());
            for (auto & [table, exclusive] : tables) {
                if (exclusive) {
                    _exclusiveTables.emplace_back(table->_latch);
                } else {
                    _sharedTables.emplace_back(table->_latch);
                    if (latching == Latching::Branch && table != _inPlaceTable) _readTables.push_back(table);
                }
            }
            if (writtenBranch != nullptr) {
                _exclusiveBranch = std::unique_lock<SharedLatch>(writtenBranch->latch);
            }
            if (_inPlaceTable != nullptr) {
                std::lock_guard<std::mutex> lock(_inPlaceTable->_scanLatch);
                _inPlaceTable->_inPlaceWrites = &_inPlaceWrites;
            }
        }

    private:
        Database & _db;
        const int _uncaught;                // exceptions in flight when the statement began
        std::optional<Journal> _journal;    // of a statement that writes rows
        bool _logsStatement = false;        // a statement that changes the catalog or branches
        bool _readsBranches = false;
        bool _writesInPlace = false;
        std::vector<Table *> _readTables; // held shared, may be read in place
        std::vector<std::pair<Table *, unsigned>> _epochs; // the tables whose ReaderEpochs the statement has entered
        Table * _inPlaceTable = nullptr; // written in place by main beside readers of other branches
        InPlaceWrites _inPlaceWrites;
        // released in the reverse order: the branches, the tables, the insert latch, the catalog
        std::unique_lock<std::mutex> _serial;
        std::unique_lock<SharedLatch> _exclusiveCatalog;
        std::shared_lock<SharedLatch> _sharedCatalog;
        std::unique_lock<std::mutex> _insertLatch;
        std::vector<std::shared_lock<SharedLatch>> _sharedTables;
        std::vector<std::unique_lock<SharedLatch>> _exclusiveTables;
        std::unique_lock<SharedLatch> _exclusiveBranch;
        std::vector<std::shared_lock<SharedLatch>> _sharedBranches;
    };

    /// BEGIN, COMMIT and ROLLBACK create, merge and drop a branch: they hold the latches of a statement
    /// that changes the catalog
    class TransactionLatch {
    public:
        explicit TransactionLatch(Database & db) {
            if (latching == Latching::Serial) {
                _serial = std::unique_lock<std::mutex>(serialLatch);
            } else {
                _catalog = std::unique_lock<SharedLatch>(db._catalogLatch);
            }
        }

    private:
        std::unique_lock<std::mutex> _serial;
        std::unique_lock<SharedLatch> _catalog;
    };

    } // end anonymous namespace

    Transaction beginTransaction(Database & db, const std::string & branch, Isolation isolation) {
        static std::atomic<uint64_t> transactions(0);
        TransactionLatch latch(db);
        auto parent = db._branchMapping.find(branch);
        if (parent == db._branchMapping.end()) throw TransactionError("3D000", "branch \"" + branch + "\" does not exist");
        // identifiers do not begin with an underscore
        Transaction transaction{branch, "_tx" + std::to_string(++transactions), isolation, {}};
        branch_id_t snapshot = db.createBranch(transaction.snapshot, parent->second);
        db._branches.at(snapshot)->transaction = true;
        Wal::append(db, Wal::record(Wal::Begin, {transaction.snapshot, branch}));
        return transaction;
    }

    void commitTransaction(Database & db, const Transaction & transaction) {
        MergeResult result;
        std::string stale; // a table a serializable transaction read and another wrote
        {
            TransactionLatch latch(db);
            const branch_id_t snapshot = db._branchMapping.at(transaction.snapshot);
            const branch_id_t parent = db._branches.at(snapshot)->parent_id;
            // one that wrote nothing is serializable at its BEGIN
            if (transaction.isolation == Isolation::Serializable && !transaction.reads.empty() && wrote_since_split(db, snapshot, parent)) {
                for (auto & name : transaction.reads) {
                    Table * table = db.getTable(name);
                    if (table == nullptr || !changed_since_split(*table, parent, snapshot)) continue;
                    drop_branches(db, {snapshot});
                    // the replay knows no reads: for it, the transaction rolled back
                    Wal::append(db, Wal::record(Wal::Rollback, {transaction.snapshot}));
                    stale = name;
                    break;
                }
            }
            if (stale.empty()) {
                result = merge_branch(db, snapshot, parent, MergePolicy::FirstCommitterWins);
                drop_branches(db, {snapshot});
                // the replay merges as the commit did, also with its conflicts
                Wal::append(db, Wal::record(Wal::Commit, {transaction.snapshot}));
            }
        }
        Wal::awaitDurable();
        if (!stale.empty()) {
            throw TransactionError("40001", "could not serialize access due to read/write dependencies among transactions; the transaction was rolled back (table " +
                                            stale + ", which it read, was written since its BEGIN)");
        }
        if (!result.conflicts.empty()) {
            const size_t shown = std::min<size_t>(result.conflicts.size(), 10);
            std::string message = "could not serialize access due to concurrent update; the transaction was rolled back (" +
                                  std::to_string(result.conflicts.size()) + " conflict" + (result.conflicts.size() > 1 ? "s" : "") + "):";
            for (size_t i = 0; i < shown; ++i) message += "\n  " + result.conflicts[i];
            if (shown < result.conflicts.size()) message += "\n  ...";
            throw TransactionError("40001", message);
        }
    }

    void rollbackTransaction(Database & db, const Transaction & transaction) {
        {
            TransactionLatch latch(db);
            drop_branches(db, {db._branchMapping.at(transaction.snapshot)});
            Wal::append(db, Wal::record(Wal::Rollback, {transaction.snapshot}));
        }
        Wal::awaitDurable();
    }

    void checkpoint(Database & db) {
        if (db._wal == nullptr) throw std::runtime_error("CHECKPOINT needs a database in a data directory (sql -D, pgserver -D)");
        TransactionLatch latch(db);
        db._wal->checkpoint(db);
    }

    /// A checkpoint once the log has grown beyond Wal::checkpointBytes and no transaction is open
    static void checkpointIfLarge(Database & db) {
        if (db._wal == nullptr || db._wal->size() < Wal::checkpointBytes) return;
        TransactionLatch latch(db);
        if (db._wal->size() < Wal::checkpointBytes) return;
        for (auto & [id, branch] : db._branches) {
            if (branch->transaction) return;
        }
        try {
            db._wal->checkpoint(db);
        } catch (const std::exception & e) {
            std::cerr << "the checkpoint failed: " << e.what() << std::endl;
        }
    }

    namespace checkpointStatement {
        /// \returns Whether the statement is CHECKPOINT
        static bool parse(const std::string & query) {
            std::string word;
            for (char c : query) {
                if (std::isspace(static_cast<unsigned char>(c)) || c == ';') continue;
                word.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                if (word.size() > 10) return false;
            }
            return word == "checkpoint";
        }
    }

    /// The times of the statement that runs on this thread (see Timing)
    namespace timing {

    using Clock = std::chrono::steady_clock;

    thread_local Timing current;
    thread_local int depth = 0;

    inline double since(Clock::time_point start) {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    }

    /// Adds the time of its scope to a phase
    struct Phase {
        double & slot;
        Clock::time_point start = Clock::now();
        explicit Phase(double & slot) : slot(slot) { }
        ~Phase() { slot += since(start); }
    };

    /// A call of execute() or compileAndExecute(); the outermost one starts the times of the statement
    struct Statement {
        Clock::time_point start = Clock::now();
        bool outer;
        Statement() : outer(depth++ == 0) {
            if (outer) {
                current = Timing();
                QueryExecutor::runTimes() = QueryExecutor::RunTimes();
            }
        }
        ~Statement() { --depth; }
        Timing finish() const {
            Timing t = current;
            t.llvm = QueryExecutor::runTimes().compilation;
            t.total = since(start);
            t.execution = std::max(0.0, t.total - t.compilation());
            return t;
        }
    };

    } // end namespace timing

    /// EXPLAIN [ANALYZE]: the plans of the queries a statement compiles, as JSON
    namespace explain {

    namespace LE = Algebra::Logical::Expressions;

    /// An operator of a plan: its fields (rendered JSON values), its row counter and its inputs
    struct Node {
        std::vector<std::pair<std::string, std::string>> fields;
        const uint64_t * rows = nullptr;
        std::vector<Node> children;
    };

    struct Plan {
        std::string query;
        Node root;
        std::vector<std::unique_ptr<uint64_t>> counters; // addresses that the generated code embeds
        std::vector<std::string> outputs; // VERBOSE: the names of the columns of its result
    };

    struct State {
        bool analyze = false;
        bool verbose = false; // the outputs of every operator, named so that a plan can be read back (QueryCompiler::executePlan)
        std::vector<Plan> plans;
    };

    thread_local State * active = nullptr;

    /// The tables of the scans of the plan being described, by the scanUID of their columns; with
    /// more than one table, columns are qualified by their table
    thread_local std::unordered_map<uint32_t, std::string> scanTables;
    thread_local bool qualify = false;

    /// VERBOSE: the names of the values of the plan being described (columns by the alias of their scan, computed values x1, x2, ...), the names columns take, and the alias of each scan
    thread_local std::unordered_map<iu_p_t, std::string> names;
    thread_local std::set<std::string> taken;
    thread_local size_t computed = 0;
    thread_local std::unordered_map<const void *, std::string> aliases;
    /// VERBOSE: the names of the result columns of the query being compiled, for its Result
    thread_local std::vector<std::string> resultColumns;

    bool verbose() { return active != nullptr && active->verbose; }

    std::string quote(const std::string & s) {
        std::string out = "\"";
        for (char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20) {
                        char buffer[8];
                        std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                        out += buffer;
                    } else {
                        out += c;
                    }
            }
        }
        return out + "\"";
    }

    std::string list(const std::vector<std::string> & items) {
        std::string out = "[";
        for (size_t i = 0; i < items.size(); ++i) out += (i ? ", " : "") + quote(items[i]);
        return out + "]";
    }

    std::string number(double value) {
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.3f", value);
        return buffer;
    }

    std::string tableName(Database & db, const Table & table) {
        for (auto & [name, t] : db.getTables()) if (t.get() == &table) return name;
        return "(temporary)"; // a common table expression, the groups of an aggregation, ...
    }

    std::string branchName(Database & db, branch_id_t id) {
        for (auto & [name, b] : db._branchMapping) if (b == id) return name;
        return std::to_string(id);
    }

    std::string iuName(iu_p_t iu) {
        if (verbose() && iu != nullptr) {
            auto found = names.find(iu);
            if (found != names.end()) return found->second;
            std::string name;
            if (iu->iuType == InformationUnit::Type::ColumnRef && iu->columnInformation != nullptr) {
                auto table = scanTables.find(iu->scanUID);
                name = (qualify && table != scanTables.end() ? table->second + "." : "") + iu->columnInformation->columnName;
            } else {
                do name = "x" + std::to_string(++computed); while (taken.count(name) > 0);
            }
            return names[iu] = name;
        }
        if (iu != nullptr && iu->iuType == InformationUnit::Type::ColumnRef && iu->columnInformation != nullptr) {
            auto table = scanTables.find(iu->scanUID);
            if (qualify && table != scanTables.end()) return table->second + "." + iu->columnInformation->columnName;
            return iu->columnInformation->columnName;
        }
        return "?column?";
    }

    std::string arrayFunctionName(Native::Sql::Arrays::Function function) {
        static const char * names[] = {"array", "subscript", "slice", "array_append", "array_prepend", "array_cat",
            "array_length", "array_lower", "array_upper", "array_ndims", "array_dims", "cardinality", "array_position",
            "array_positions", "array_remove", "array_replace", "array_fill", "array_to_string", "string_to_array",
            "trim_array", "@>", "<@", "&&", "any", "all", "=", "elementwise", "**", "kroneckerproduct", "transpose",
            "map", "softmax", "softmaxcce", "softmaxccep", "highestposition", "unbroadcast"};
        const auto i = static_cast<size_t>(function);
        return i < sizeof(names) / sizeof(names[0]) ? names[i] : "array_function";
    }

    /// \returns The name of a Native::Sql::Arrays::MapOp
    const char * mapName(int op) {
        static const char * names[] = {"abs", "sig", "relu", "relup", "tanh", "exp", "ln", "log", "sqrt", "sin", "cos",
                                       "floor", "ceil", "round", "trunc", "sign"};
        return names[op];
    }

    /// \returns The expression in SQL
    std::string expression(const LE::Expression & e) {
        auto binary = [](const LE::BinaryOperator & b, const char * op) {
            return "(" + expression(b.getLeftChild()) + " " + op + " " + expression(b.getRightChild()) + ")";
        };
        if (auto * c = dynamic_cast<const LE::Comparison *>(&e)) {
            static const char * ops[] = {"<", "<=", "=", ">=", ">"};
            return binary(*c, ops[static_cast<int>(c->_mode)]);
        }
        if (auto * b = dynamic_cast<const LE::And *>(&e)) return binary(*b, "AND");
        if (auto * b = dynamic_cast<const LE::Or *>(&e)) return binary(*b, "OR");
        if (auto * b = dynamic_cast<const LE::Addition *>(&e)) return binary(*b, "+");
        if (auto * b = dynamic_cast<const LE::Subtraction *>(&e)) return binary(*b, "-");
        if (auto * b = dynamic_cast<const LE::Multiplication *>(&e)) return binary(*b, "*");
        if (auto * b = dynamic_cast<const LE::Division *>(&e)) return binary(*b, "/");
        if (auto * n = dynamic_cast<const LE::Not *>(&e)) return "(NOT " + expression(n->getChild()) + ")";
        if (auto * n = dynamic_cast<const LE::IsNull *>(&e)) return "(" + expression(n->getChild()) + (n->_negated ? " IS NOT NULL)" : " IS NULL)");
        if (auto * c = dynamic_cast<const LE::Cast *>(&e)) return expression(c->getChild()) + "::" + Sql::getName(Sql::toNotNullableTy(c->_destType));
        if (auto * i = dynamic_cast<const LE::Identifier *>(&e)) return iuName(i->_iu);
        if (auto * c = dynamic_cast<const LE::Constant *>(&e)) {
            if (c->_value == Native::Sql::nullLiteral) return "NULL";
            const auto id = c->_type.typeID;
            const bool quoted = id == Sql::SqlType::TypeID::TextID || id == Sql::SqlType::TypeID::VarcharID || id == Sql::SqlType::TypeID::CharID ||
                                id == Sql::SqlType::TypeID::DateID || id == Sql::SqlType::TypeID::TimestampID || id == Sql::SqlType::TypeID::ArrayID;
            return quoted ? "'" + c->_value + "'" : c->_value;
        }
        if (dynamic_cast<const LE::NullConstant *>(&e)) return "NULL";
        if (dynamic_cast<const LE::Random *>(&e)) return "random()";
        if (auto * c = dynamic_cast<const LE::Case *>(&e)) {
            std::string out = "CASE";
            for (size_t i = 0; i < c->_conditions.size(); ++i) out += " WHEN " + expression(*c->_conditions[i]) + " THEN " + expression(*c->_values[i]);
            return out + " ELSE " + expression(*c->_values.back()) + " END";
        }
        if (auto * x = dynamic_cast<const LE::Extreme *>(&e)) {
            std::string out = x->_greatest ? "greatest(" : "least(";
            for (size_t i = 0; i < x->_arguments.size(); ++i) out += (i ? ", " : "") + expression(*x->_arguments[i]);
            return out + ")";
        }
        if (auto * o = dynamic_cast<const LE::IntegerOperation *>(&e)) return binary(*o, o->symbol());
        if (auto * c = dynamic_cast<const LE::Coalesce *>(&e)) {
            std::string out = "coalesce(";
            for (size_t i = 0; i < c->_arguments.size(); ++i) out += (i ? ", " : "") + expression(*c->_arguments[i]);
            return out + ")";
        }
        if (auto * c = dynamic_cast<const LE::LambdaCall *>(&e)) {
            std::string out = expression(*c->_lambda) + "(";
            for (size_t i = 0; i < c->_arguments.size(); ++i) out += (i ? ", " : "") + (c->_arguments[i] ? expression(*c->_arguments[i]) : std::string("_"));
            return out + ")";
        }
        if (auto * l = dynamic_cast<const LE::Let *>(&e)) return expression(*l->_body);
        if (auto * f = dynamic_cast<const LE::ArrayFunction *>(&e)) {
            if (f->_function == Native::Sql::Arrays::Function::Map) {
                return std::string(mapName(std::stoi(dynamic_cast<const LE::Constant &>(*f->_arguments.at(1))._value))) + "(" + expression(*f->_arguments[0]) + ")";
            }
            std::string out = arrayFunctionName(f->_function) + "(";
            for (size_t i = 0; i < f->_arguments.size(); ++i) out += (i ? ", " : "") + expression(*f->_arguments[i]);
            return out + ")";
        }
        return "?";
    }

    /// \returns The name of the type as a cast takes it
    std::string sqlType(Sql::SqlType type) {
        using ID = Sql::SqlType::TypeID;
        switch (type.typeID) {
            case ID::BoolID: return "boolean";
            case ID::IntegerID: return "integer";
            case ID::LongIntegerID: return "bigint";
            case ID::NumericID: return "numeric(" + std::to_string(type.numericLayout.length) + "," + std::to_string(type.numericLayout.precision) + ")";
            case ID::DateID: return "date";
            case ID::TimestampID: return "timestamp";
            case ID::TextID: return "text";
            case ID::VarcharID: return "varchar(" + std::to_string(type.length) + ")";
            case ID::CharID: return "char(" + std::to_string(type.length) + ")";
            case ID::DoubleID: return "double precision";
            case ID::ArrayID: return sqlType(Sql::getElementTy(type)) + "[]";
            case ID::LambdaID: return Sql::Casts::typeName(type);
            default: return "text";
        }
    }

    /// \returns The string as a literal of SQL
    std::string literal(const std::string & value) {
        std::string out = "'";
        for (char c : value) out += (c == '\'') ? std::string("''") : std::string(1, c);
        return out + "'";
    }

    /// \returns The expression in SQL that the analyser reads back as it (VERBOSE): constants with their types, functions of arrays and strings by their names
    std::string sqlExpression(const LE::Expression & e) {
        using F = Native::Sql::Arrays::Function;
        auto binary = [](const LE::BinaryOperator & b, const char * op) {
            return "(" + sqlExpression(b.getLeftChild()) + " " + op + " " + sqlExpression(b.getRightChild()) + ")";
        };
        if (auto * c = dynamic_cast<const LE::Comparison *>(&e)) {
            static const char * ops[] = {"<", "<=", "=", ">=", ">"};
            return binary(*c, ops[static_cast<int>(c->_mode)]);
        }
        if (auto * b = dynamic_cast<const LE::And *>(&e)) return binary(*b, "AND");
        if (auto * b = dynamic_cast<const LE::Or *>(&e)) return binary(*b, "OR");
        if (auto * b = dynamic_cast<const LE::Addition *>(&e)) return binary(*b, "+");
        if (auto * b = dynamic_cast<const LE::Subtraction *>(&e)) return binary(*b, "-");
        if (auto * b = dynamic_cast<const LE::Multiplication *>(&e)) return binary(*b, "*");
        if (auto * b = dynamic_cast<const LE::Division *>(&e)) return binary(*b, "/");
        if (auto * n = dynamic_cast<const LE::Not *>(&e)) return "(NOT " + sqlExpression(n->getChild()) + ")";
        if (auto * n = dynamic_cast<const LE::IsNull *>(&e)) return "(" + sqlExpression(n->getChild()) + (n->_negated ? " IS NOT NULL)" : " IS NULL)");
        if (auto * c = dynamic_cast<const LE::Cast *>(&e)) return "CAST(" + sqlExpression(c->getChild()) + " AS " + sqlType(c->_destType) + ")";
        if (auto * i = dynamic_cast<const LE::Identifier *>(&e)) return iuName(i->_iu);
        if (auto * c = dynamic_cast<const LE::Constant *>(&e)) {
            return "CAST(" + (c->_value == Native::Sql::nullLiteral ? std::string("NULL") : literal(c->_value)) + " AS " + sqlType(c->_type) + ")";
        }
        if (dynamic_cast<const LE::NullConstant *>(&e)) return "NULL";
        if (dynamic_cast<const LE::Random *>(&e)) return "random()";
        auto call = [](const std::string & name, const std::vector<LE::exp_op_t> & arguments, size_t count) {
            std::string out = name + "(";
            for (size_t i = 0; i < count; ++i) out += (i ? ", " : "") + sqlExpression(*arguments[i]);
            return out + ")";
        };
        if (auto * c = dynamic_cast<const LE::Case *>(&e)) {
            std::string out = "CASE";
            for (size_t i = 0; i < c->_conditions.size(); ++i) out += " WHEN " + sqlExpression(*c->_conditions[i]) + " THEN " + sqlExpression(*c->_values[i]);
            return out + " ELSE " + sqlExpression(*c->_values.back()) + " END";
        }
        if (auto * x = dynamic_cast<const LE::Extreme *>(&e)) {
            std::string out = x->_greatest ? "greatest(" : "least(";
            for (size_t i = 0; i < x->_arguments.size(); ++i) out += (i ? ", " : "") + sqlExpression(*x->_arguments[i]);
            return out + ")";
        }
        if (auto * o = dynamic_cast<const LE::IntegerOperation *>(&e)) return binary(*o, o->symbol());
        if (auto * c = dynamic_cast<const LE::Coalesce *>(&e)) return call("coalesce", c->_arguments, c->_arguments.size());
        if (auto * c = dynamic_cast<const LE::LambdaCall *>(&e)) {
            std::string out = sqlExpression(*c->_lambda) + "(";
            for (size_t i = 0; i < c->_arguments.size(); ++i) out += (i ? ", " : "") + (c->_arguments[i] ? sqlExpression(*c->_arguments[i]) : std::string("_"));
            return out + ")";
        }
        auto * f = dynamic_cast<const LE::ArrayFunction *>(&e);
        if (f == nullptr) throw std::runtime_error("EXPLAIN VERBOSE cannot print an expression");
        const auto & a = f->_arguments;
        auto code = [&](size_t i) { return std::stoi(dynamic_cast<const LE::Constant &>(*a.at(i))._value); };
        auto all = [&](const std::string & name) { return call(name, a, a.size()); };
        auto infix = [&](const char * op) { return "(" + sqlExpression(*a[0]) + " " + op + " " + sqlExpression(*a[1]) + ")"; };
        // an array to subscript: a name, or an expression in parentheses
        auto subscripted = [&]() { return dynamic_cast<const LE::Identifier *>(a[0].get()) ? sqlExpression(*a[0]) : "(" + sqlExpression(*a[0]) + ")"; };
        auto bound = [&](size_t i, int32_t omitted) {
            auto * c = dynamic_cast<const LE::Constant *>(a[i].get());
            return (c != nullptr && c->_value == std::to_string(omitted)) ? std::string() : sqlExpression(*a[i]);
        };
        switch (f->_function) {
            case F::Construct: {
                std::string out = "ARRAY[";
                for (size_t i = 0; i < a.size(); ++i) out += (i ? ", " : "") + sqlExpression(*a[i]);
                return out + "]";
            }
            case F::Subscript: {
                std::string out = subscripted();
                for (size_t i = 1; i < a.size(); ++i) out += "[" + sqlExpression(*a[i]) + "]";
                return out;
            }
            case F::Slice: {
                std::string out = subscripted();
                for (size_t i = 1; i + 1 < a.size(); i += 2) out += "[" + bound(i, INT32_MIN) + ":" + bound(i + 1, INT32_MAX) + "]";
                return out;
            }
            case F::Append: return all("array_append");
            case F::Prepend: return all("array_prepend");
            case F::Cat: return all("array_cat");
            case F::Length: return all("array_length");
            case F::Lower: return all("array_lower");
            case F::Upper: return all("array_upper");
            case F::Ndims: return all("array_ndims");
            case F::Dims: return all("array_dims");
            case F::Cardinality: return all("cardinality");
            case F::Position: return all("array_position");
            case F::Positions: return all("array_positions");
            case F::Remove: return all("array_remove");
            case F::Replace: return all("array_replace");
            case F::Fill: return all("array_fill");
            case F::ToString: return all("array_to_string");
            case F::FromString: return all("string_to_array");
            case F::Trim: return all("trim_array");
            case F::Contains: return infix("@>");
            case F::ContainedBy: return infix("<@");
            case F::Overlaps: return infix("&&");
            case F::AnyCompare: case F::AllCompare: {
                static const char * ops[] = {"<", "<=", "=", ">=", ">", "<>"};
                return "(" + sqlExpression(*a[0]) + " " + ops[code(2)] + (f->_function == F::AnyCompare ? " ANY (" : " ALL (") + sqlExpression(*a[1]) + "))";
            }
            case F::Equals: return infix("=");
            case F::Elementwise: {
                static const char * ops[] = {"+", "-", "*", "/", "^"};
                return infix(ops[code(2)]);
            }
            case F::MatrixProduct: return infix("**");
            case F::Kronecker: return all("kroneckerproduct");
            case F::Transpose: return all("transpose");
            case F::Map: return call(mapName(code(1)), a, 1);
            case F::Softmax: return all("softmax");
            case F::SoftmaxCce: return all("softmaxcce");
            case F::SoftmaxCceP: return all("softmaxccep");
            case F::HighestPosition: return all("highestposition");
            case F::Unbroadcast: return all("unbroadcast");
            case F::SplitPart: return all("split_part");
            case F::TextUpper: return all("upper");
            case F::TextLower: return all("lower");
            case F::CharLength: return all("length");
            case F::Substring: return all("substr");
            case F::Strpos: return all("strpos");
            case F::TextReplace: return all("replace");
            case F::BTrim: return all("btrim");
            case F::LTrim: return all("ltrim");
            case F::RTrim: return all("rtrim");
            case F::Left: return all("left");
            case F::Right: return all("right");
            case F::Repeat: return all("repeat");
            case F::Reverse: return all("reverse");
            case F::StartsWith: return all("starts_with");
            case F::Concat: return all("concat");
            case F::ConcatWs: return all("concat_ws");
            case F::ConcatOp: return infix("||");
        }
        throw std::runtime_error("EXPLAIN VERBOSE cannot print a function of arrays");
    }

    /// \returns The bytes in hexadecimal digits
    std::string hex(const std::string & bytes) {
        static const char digits[] = "0123456789abcdef";
        std::string out;
        for (unsigned char c : bytes) {
            out += digits[c >> 4];
            out += digits[c & 15];
        }
        return out;
    }

    /// \returns The names of the attributes, in their order
    std::vector<std::string> sortedNames(const iu_set_t & ius) {
        std::vector<std::string> out;
        for (iu_p_t iu : ius) out.push_back(iuName(iu));
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    /// \returns What the operator passes on to its parent
    iu_set_t passedOn(const Algebra::Logical::Operator & op) {
        Algebra::Logical::Operator * parent = op.getParent();
        if (parent == nullptr) return op.getProduced();
        return Algebra::Logical::computeExpected(parent, const_cast<Algebra::Logical::Operator *>(&op));
    }

    /// VERBOSE: the values that take the names of others, before the operators are described (parents first): the null-extended attributes of an outer join and the keys of an aggregation
    void nameDerived(const Algebra::Logical::Operator & op) {
        namespace L = Algebra::Logical;
        if (auto * unary = dynamic_cast<const L::UnaryOperator *>(&op)) nameDerived(unary->getChild());
        if (auto * binary = dynamic_cast<const L::BinaryOperator *>(&op)) {
            nameDerived(binary->getLeftChild());
            nameDerived(binary->getRightChild());
        }
        if (auto * join = dynamic_cast<const L::Join *>(&op)) {
            for (auto & [input, output] : join->_nullExtended) names[output] = iuName(input);
        }
        if (auto * aggregation = dynamic_cast<const L::Aggregation *>(&op)) {
            for (auto & key : aggregation->_keys) names[key.output] = iuName(key.input);
        }
    }

    /// The node of an operator and its inputs; with ANALYZE, a row counter per operator
    Node describe(Algebra::Physical::Operator & op, Database & db, Plan & plan) {
        namespace P = Algebra::Physical;
        namespace L = Algebra::Logical;
        Node node;
        auto field = [&](const std::string & key, const std::string & json) { node.fields.emplace_back(key, json); };
        auto type = [&](const std::string & name) { field("Node Type", quote(name)); };
        const L::Operator & logical = op.getLogicalOperator();
        const bool v = verbose();
        auto text = [v](const LE::Expression & e) { return v ? sqlExpression(e) : expression(e); };
        // VERBOSE: what the operator passes on, the computed values first
        auto output = [&](std::vector<std::string> computed, const iu_set_t & passed) {
            if (!v) return;
            for (auto & name : sortedNames(passed)) {
                if (std::none_of(computed.begin(), computed.end(), [&](const std::string & c) { return c == name || (c.size() > name.size() + 4 &&
                                 c.compare(c.size() - name.size() - 4, std::string::npos, " AS " + name) == 0); })) computed.push_back(name);
            }
            field("Output", list(computed));
        };
        auto joinFields = [&](const L::Join & join) {
            if (!v) return;
            field("Join Type", quote(join._nullExtended.empty() ? "Inner" : "Left"));
        };

        if (dynamic_cast<P::TableScan *>(&op)) {
            auto & scan = const_cast<L::TableScan &>(dynamic_cast<const L::TableScan &>(logical));
            type(scan.getIndex() != nullptr ? "Index Scan" : "Table Scan");
            field("Relation Name", quote(tableName(db, scan.getTable())));
            field("Branch", quote(branchName(db, scan.getBranchId())));
            if (v && qualify) field("Alias", quote(aliases[&op]));
            if (scan.getIndex() != nullptr) field("Index Name", quote(scan.getIndex()->name));
            if (v && scan.getIndex() != nullptr) field("Index Key", quote(hex(scan.getIndexKey())));
            output({}, passedOn(logical));
        } else if (dynamic_cast<P::Select *>(&op)) {
            type("Filter");
            field("Filter", quote(text(*dynamic_cast<const L::Select &>(logical)._exp)));
            output({}, passedOn(logical));
        } else if (dynamic_cast<P::Map *>(&op)) {
            type("Map");
            std::vector<std::string> outputs;
            for (auto & mapping : dynamic_cast<const L::Map &>(logical)._mappings) {
                outputs.push_back(v ? sqlExpression(*mapping.exp) + " AS " + iuName(mapping.src) : expression(*mapping.exp));
            }
            if (v) output(outputs, passedOn(logical));
            else field("Output", list(outputs));
        } else if (auto * indexJoin = dynamic_cast<P::IndexJoin *>(&op)) {
            type("Index Join");
            field("Index Name", quote(indexJoin->getIndex().name));
            auto & join = dynamic_cast<const L::Join &>(logical);
            std::string condition;
            for (auto & e : join._joinExprVec) condition += (condition.empty() ? "" : " AND ") + text(*e);
            if (!condition.empty()) field("Join Cond", quote(condition));
            joinFields(join);
            output({}, passedOn(logical));
        } else if (dynamic_cast<P::HashJoin *>(&op) || dynamic_cast<P::MergeJoin *>(&op)) {
            const bool merge = dynamic_cast<P::MergeJoin *>(&op) != nullptr;
            type(merge ? "Merge Join" : "Hash Join");
            auto & join = dynamic_cast<const L::Join &>(logical);
            std::string condition;
            for (auto & e : join._joinExprVec) condition += (condition.empty() ? "" : " AND ") + text(*e);
            if (!condition.empty()) field(merge ? "Merge Cond" : "Join Cond", quote(condition));
            joinFields(join);
            // the values the hash table keeps of each tuple of the build side, its first input
            if (v && !merge) field("Join Buffer", list(sortedNames(passedOn(op.getChildren().front()->getLogicalOperator()))));
            output({}, passedOn(logical));
        } else if (dynamic_cast<P::Fixpoint *>(&op)) {
            type("Recursive Union");
        } else if (dynamic_cast<P::WorkingTableScan *>(&op)) {
            type("WorkTable Scan");
        } else if (dynamic_cast<P::Window *>(&op)) {
            auto & window = dynamic_cast<const L::Window &>(logical);
            type("WindowAgg");
            std::vector<std::string> partition, order, functions, outputs;
            for (iu_p_t iu : window._partition) partition.push_back(iuName(iu));
            for (auto & key : window._order) {
                order.push_back(iuName(key.input) + (v ? (key.descending ? " DESC" : " ASC") + std::string(key.nullsFirst ? " NULLS FIRST" : " NULLS LAST")
                                                       : (key.descending ? " DESC" : "")));
            }
            static const char * functionNames[] = {"row_number", "rank", "dense_rank", "percent_rank", "cume_dist", "ntile", "lag", "lead", "first_value",
                                                   "last_value", "nth_value", "count", "count", "sum", "avg", "min", "max"};
            static const char * modes[] = {"ROWS", "RANGE", "GROUPS"};
            auto bound = [](const L::Window::Bound & b) {
                switch (b.kind) {
                    case L::Window::BoundKind::UnboundedPreceding: return std::string("UNBOUNDED PRECEDING");
                    case L::Window::BoundKind::Preceding: return iuName(b.offset) + " PRECEDING";
                    case L::Window::BoundKind::CurrentRow: return std::string("CURRENT ROW");
                    case L::Window::BoundKind::Following: return iuName(b.offset) + " FOLLOWING";
                    default: return std::string("UNBOUNDED FOLLOWING");
                }
            };
            for (auto & call : window._calls) {
                std::string arguments = call.function == L::Window::Function::CountAll ? "*" : "";
                for (size_t a = 0; a < call.arguments.size(); ++a) arguments += (a ? ", " : "") + iuName(call.arguments[a]);
                std::string function = std::string(functionNames[static_cast<int>(call.function)]) + "(" + arguments + ")";
                if (v) {
                    function += std::string(" ") + modes[static_cast<int>(call.mode)] + " BETWEEN " + bound(call.start) + " AND " + bound(call.end) + " AS " + iuName(call.output);
                    outputs.push_back(iuName(call.output));
                }
                functions.push_back(function);
            }
            if (!partition.empty()) field("Partition Key", list(partition));
            if (!order.empty()) field("Order Key", list(order));
            field("Functions", list(functions));
            output(outputs, passedOn(logical));
        } else if (dynamic_cast<P::Aggregation *>(&op)) {
            auto & aggregation = dynamic_cast<const L::Aggregation &>(logical);
            type(aggregation._keys.empty() ? "Aggregate" : "HashAggregate");
            std::vector<std::string> keys, aggregates;
            for (auto & key : aggregation._keys) keys.push_back(iuName(key.input));
            static const char * functions[] = {"count", "count", "sum", "avg", "min", "max", "array_agg", "mode"};
            for (auto & a : aggregation._aggregates) {
                aggregates.push_back(std::string(functions[static_cast<int>(a.function)]) + "(" + (a.distinct ? "DISTINCT " : "") + (a.input ? iuName(a.input) : "*") +
                                     (a.descending ? " DESC" : "") + ")");
            }
            if (v) {
                for (size_t a = 0; a < aggregates.size(); ++a) aggregates[a] += " AS " + iuName(aggregation._aggregates[a].output);
            }
            if (!keys.empty()) field("Group Key", list(keys));
            field("Aggregates", list(aggregates));
            if (v) {
                std::vector<std::string> outputs;
                for (auto & key : aggregation._keys) outputs.push_back(iuName(key.output));
                for (auto & a : aggregation._aggregates) outputs.push_back(iuName(a.output));
                field("Output", list(outputs));
            }
        } else if (dynamic_cast<P::GroupBy *>(&op)) {
            type("Aggregate");
            std::vector<std::string> aggregates;
            for (auto & a : dynamic_cast<const L::GroupBy &>(logical)._aggregations) {
                namespace A = L::Aggregations;
                aggregates.push_back(dynamic_cast<A::Sum *>(a.get()) ? "sum" : dynamic_cast<A::Avg *>(a.get()) ? "avg" :
                                     dynamic_cast<A::CountAll *>(a.get()) ? "count(*)" : dynamic_cast<A::Min *>(a.get()) ? "min" : "group key");
            }
            field("Aggregates", list(aggregates));
        } else if (dynamic_cast<P::BranchAggregation *>(&op)) {
            auto & aggregation = dynamic_cast<const L::BranchAggregation &>(logical);
            type("Branch Aggregation");
            field("Relation Name", quote(tableName(db, aggregation.getTable())));
            std::vector<std::string> branches;
            for (auto b : aggregation.getBranches()) branches.push_back(branchName(db, b));
            field("Branches", list(branches));
            field("Strategy", quote(L::BranchAggregation::_strategy == L::BranchAggregation::Strategy::Shared ? "branch-shared scan" : "scan per branch"));
            std::vector<std::string> aggregates;
            static const char * functions[] = {"count", "sum", "min", "max", "avg"};
            for (auto & a : aggregation.getAggregates()) {
                aggregates.push_back(std::string(functions[static_cast<int>(a.function)]) + "(" + (a.input ? iuName(a.input) : "*") + ")");
            }
            field("Aggregates", list(aggregates));
            std::string condition;
            for (auto & e : aggregation._predicates) condition += (condition.empty() ? "" : " AND ") + expression(*e);
            if (!condition.empty()) field("Filter", quote(condition));
        } else if (dynamic_cast<P::BranchDiff *>(&op)) {
            auto & diff = dynamic_cast<const L::BranchDiff &>(logical);
            type("Branch Diff");
            field("Relation Name", quote(tableName(db, diff.getTable())));
            field("Branches", list({branchName(db, diff.getFirst()), branchName(db, diff.getSecond())}));
            std::string condition;
            for (auto & e : diff._predicates) condition += (condition.empty() ? "" : " AND ") + expression(*e);
            if (!condition.empty()) field("Filter", quote(condition));
        } else if (dynamic_cast<P::Insert *>(&op)) {
            auto & insert = const_cast<L::Insert &>(dynamic_cast<const L::Insert &>(logical));
            type("Insert");
            field("Relation Name", quote(tableName(db, insert.getTable())));
            field("Branch", quote(branchName(db, insert.getBranchId())));
            field("Tuples", std::to_string(insert.getTuples().size()));
        } else if (dynamic_cast<P::InsertQuery *>(&op)) {
            auto & insert = dynamic_cast<const L::InsertQuery &>(logical);
            type("Insert");
            field("Relation Name", quote(tableName(db, insert._table)));
            field("Branch", quote(branchName(db, insert._branchId)));
        } else if (auto * physicalUpdate = dynamic_cast<P::Update *>(&op)) {
            auto & update = const_cast<L::Update &>(dynamic_cast<const L::Update &>(logical));
            type("Update");
            field("Relation Name", quote(tableName(db, update.getTable())));
            field("Branch", quote(branchName(db, update.getBranchId())));
            std::vector<std::string> set; // the constants went to the physical operator
            for (auto & pair : physicalUpdate->getUpdateIUs()) if (!pair.second.empty()) set.push_back(iuName(pair.first) + " = " + pair.second);
            for (auto & pair : update.updateExpressions) set.push_back(iuName(pair.first) + " = " + expression(*pair.second));
            field("Set", list(set));
        } else if (dynamic_cast<P::Delete *>(&op)) {
            auto & del = const_cast<L::Delete &>(dynamic_cast<const L::Delete &>(logical));
            type("Delete");
            field("Relation Name", quote(tableName(db, del.getTable())));
            field("Branch", quote(branchName(db, del.getBranchId())));
        } else if (dynamic_cast<P::Print *>(&op) || dynamic_cast<P::TupleStream *>(&op)) {
            type("Result");
            std::vector<std::string> outputs;
            if (auto * result = dynamic_cast<const L::Result *>(&logical)) for (iu_p_t iu : result->selection) outputs.push_back(iuName(iu));
            field("Output", list(outputs));
            if (v && resultColumns.size() == outputs.size()) field("Columns", list(resultColumns));
            if (v) plan.outputs = outputs;
        } else {
            type("Operator");
        }

        for (auto * child : op.getChildren()) node.children.push_back(describe(*child, db, plan));
        // the writes pass nothing on (their rows are those of their input)
        const bool write = dynamic_cast<P::Insert *>(&op) || dynamic_cast<P::InsertQuery *>(&op) || dynamic_cast<P::Update *>(&op) ||
                           dynamic_cast<P::Delete *>(&op);
        if (active->analyze && !write) {
            if (op.getChildren().empty() || !(dynamic_cast<P::Print *>(&op) || dynamic_cast<P::TupleStream *>(&op))) {
                plan.counters.push_back(std::make_unique<uint64_t>(0));
                op.setRowCounter(plan.counters.back().get());
                node.rows = plan.counters.back().get();
            } else {
                node.rows = node.children.front().rows; // the result passes on what its input produces
            }
        }
        return node;
    }

    /// Before the code of a query is generated: its plan, and its row counters with ANALYZE
    /// The table of each scan, its alias (VERBOSE: a table scanned again is t_2, t_3, ...) and the names of its columns
    void collectScans(Algebra::Physical::Operator & op, Database & db, std::vector<Algebra::Physical::Operator *> & scans) {
        if (dynamic_cast<Algebra::Physical::TableScan *>(&op)) {
            auto & scan = const_cast<Algebra::Logical::TableScan &>(dynamic_cast<const Algebra::Logical::TableScan &>(op.getLogicalOperator()));
            const std::string name = tableName(db, scan.getTable());
            std::string alias = name;
            for (size_t n = 2; std::any_of(aliases.begin(), aliases.end(), [&](auto & a) { return a.second == alias; }); ++n) alias = name + "_" + std::to_string(n);
            aliases[&op] = alias;
            for (iu_p_t iu : scan.getProduced()) if (iu->iuType == InformationUnit::Type::ColumnRef) scanTables[iu->scanUID] = verbose() ? alias : name;
            for (size_t c = 0; c < scan.getTable().getColumnCount(); ++c) taken.insert(scan.getTable().getCI(c)->columnName);
            scans.push_back(&op);
        }
        for (auto * child : op.getChildren()) collectScans(*child, db, scans);
    }

    void record(const std::string & query, Algebra::Physical::Operator & root, Database & db) {
        scanTables.clear();
        names.clear();
        taken.clear();
        aliases.clear();
        computed = 0;
        std::vector<Algebra::Physical::Operator *> scans;
        collectScans(root, db, scans);
        qualify = scans.size() > 1;
        if (verbose()) nameDerived(root.getLogicalOperator());
        Plan plan;
        plan.query = query;
        plan.root = describe(root, db, plan);
        resultColumns.clear();
        active->plans.push_back(std::move(plan));
    }

    /// VERBOSE: puts an operator that the statement applies to the rows of its query (ORDER BY, LIMIT) above the plan of the query, if it ran one; \p rows passed it
    void wrap(size_t recorded, std::vector<std::pair<std::string, std::string>> fields, uint64_t rows) {
        if (!verbose() || active->plans.size() != recorded + 1) return;
        Plan & plan = active->plans.back();
        Node node;
        node.fields = std::move(fields);
        if (active->analyze) {
            plan.counters.push_back(std::make_unique<uint64_t>(rows));
            node.rows = plan.counters.back().get();
        }
        node.children.push_back(std::move(plan.root));
        plan.root = std::move(node);
    }

    /// VERBOSE: the sort of the rows of the query recorded last by the keys (column, descending, NULLs first); the first \p visible columns remain
    void wrapSort(size_t recorded, const std::vector<std::tuple<size_t, bool, bool>> & keys, size_t visible, uint64_t rows) {
        if (!verbose() || active->plans.size() != recorded + 1) return;
        std::vector<std::string> & outputs = active->plans.back().outputs;
        std::vector<std::string> sortKeys;
        for (auto & [column, descending, nullsFirst] : keys) {
            if (column >= outputs.size()) return;
            sortKeys.push_back(outputs[column] + (descending ? " DESC" : " ASC") + (nullsFirst ? " NULLS FIRST" : " NULLS LAST"));
        }
        outputs.resize(std::min(visible, outputs.size()));
        wrap(recorded, {{"Node Type", quote("Sort")}, {"Sort Key", list(sortKeys)}, {"Output", list(outputs)}}, rows);
    }

    /// VERBOSE: the rows from \p offset on, at most \p count (none: all), of the query recorded last
    void wrapLimit(size_t recorded, std::optional<uint64_t> count, uint64_t offset, uint64_t rows) {
        if (!verbose() || active->plans.size() != recorded + 1) return;
        const std::vector<std::string> & outputs = active->plans.back().outputs;
        wrap(recorded, {{"Node Type", quote("Limit")}, {"Count", count ? std::to_string(*count) : "null"}, {"Offset", std::to_string(offset)},
                        {"Output", list(outputs)}}, rows);
    }

    /// \returns The number of plans recorded so far, for wrap()
    size_t recorded() { return active != nullptr ? active->plans.size() : 0; }

    void render(const Node & node, const std::string & indent, std::vector<std::pair<std::string, std::string>> extra,
                uint64_t rows, bool analyze, std::string & out, const std::vector<const Node *> * repeats = nullptr) {
        out += "{\n";
        std::vector<std::pair<std::string, std::string>> fields = std::move(extra);
        fields.insert(fields.end(), node.fields.begin(), node.fields.end());
        if (analyze && node.rows != nullptr) fields.emplace_back("Actual Rows", std::to_string(rows));
        for (size_t i = 0; i < fields.size(); ++i) {
            out += indent + "  " + quote(fields[i].first) + ": " + fields[i].second;
            out += (i + 1 < fields.size() || !node.children.empty()) ? ",\n" : "\n";
        }
        if (!node.children.empty()) {
            out += indent + "  \"Plans\": [\n";
            for (size_t c = 0; c < node.children.size(); ++c) {
                uint64_t childRows = 0;
                std::vector<const Node *> childRepeats;
                if (repeats != nullptr) for (auto * r : *repeats) childRepeats.push_back(&r->children[c]);
                for (auto * r : childRepeats) if (r->rows) childRows += *r->rows;
                if (repeats == nullptr && node.children[c].rows) childRows = *node.children[c].rows;
                out += indent + "    ";
                render(node.children[c], indent + "    ", {}, childRows, analyze, out, repeats ? &childRepeats : nullptr);
                out += (c + 1 < node.children.size()) ? ",\n" : "\n";
            }
            out += indent + "  ]\n";
        }
        out += indent + "}";
    }

    /// \returns The node without its row counts, to recognise the same plan run again
    std::string shape(const Node & node) {
        std::string out;
        for (auto & f : node.fields) out += f.first + "=" + f.second + ";";
        out += "[";
        for (auto & c : node.children) out += shape(c) + ",";
        return out + "]";
    }

    /// \returns The JSON of EXPLAIN: one plan, or of several queries the plan of each (the same query
    /// run again, as the steps of a recursive common table expression, once with its executions)
    std::string document(const State & state, double planning, double translation, double compilation, double execution) {
        std::string plan;
        const std::string indent = "    ";
        if (state.plans.size() == 1) {
            const Node & root = state.plans.front().root;
            render(root, indent, {}, root.rows ? *root.rows : 0, state.analyze, plan);
        } else {
            // runs of the same query with the same plan
            std::vector<std::vector<const Plan *>> groups;
            std::vector<std::string> shapes;
            for (auto & p : state.plans) {
                std::string s = p.query + "|" + shape(p.root);
                if (!groups.empty() && shapes.back() == s) groups.back().push_back(&p);
                else { groups.push_back({&p}); shapes.push_back(s); }
            }
            plan = "{\n" + indent + "  \"Node Type\": \"Queries\",\n" + indent + "  \"Plans\": [\n";
            for (size_t g = 0; g < groups.size(); ++g) {
                std::vector<const Node *> repeats;
                uint64_t rows = 0;
                for (auto * p : groups[g]) { repeats.push_back(&p->root); if (p->root.rows) rows += *p->root.rows; }
                std::vector<std::pair<std::string, std::string>> extra = {{"Query", quote(groups[g].front()->query)}};
                if (groups[g].size() > 1) extra.emplace_back("Executions", std::to_string(groups[g].size()));
                plan += indent + "    ";
                render(groups[g].front()->root, indent + "    ", extra, rows, state.analyze, plan, &repeats);
                plan += (g + 1 < groups.size()) ? ",\n" : "\n";
            }
            plan += indent + "  ]\n" + indent + "}";
        }
        std::string out = "[\n  {\n    \"Plan\": " + plan + ",\n";
        out += "    \"Planning Time\": " + number(planning) + ",\n";
        out += "    \"Translation Time\": " + number(translation);
        if (state.analyze) {
            out += ",\n    \"Compilation Time\": " + number(compilation) + ",\n";
            out += "    \"Execution Time\": " + number(execution);
        }
        return out + "\n  }\n]";
    }

    /// EXPLAIN [ ANALYZE ] [ VERBOSE ] [ ( option [ , ... ] ) ] statement
    /// \returns Whether the statement is EXPLAIN; then \p analyze and the explained \p statement
    bool parse(const std::string & query, bool & analyze, bool & verbose, std::string & statement) {
        size_t i = 0;
        auto skip = [&]() { while (i < query.size() && std::isspace(static_cast<unsigned char>(query[i]))) ++i; };
        auto word = [&]() {
            skip();
            size_t start = i;
            while (i < query.size() && (std::isalnum(static_cast<unsigned char>(query[i])) || query[i] == '_')) ++i;
            std::string w = query.substr(start, i - start);
            std::transform(w.begin(), w.end(), w.begin(), ::tolower);
            return w;
        };
        if (word() != "explain") return false;
        analyze = false;
        verbose = false;
        for (;;) {
            const size_t before = i;
            skip();
            if (i < query.size() && query[i] == '(') {
                ++i;
                for (;;) {
                    const std::string option = word();
                    skip();
                    std::string value;
                    if (i < query.size() && query[i] != ',' && query[i] != ')') value = word();
                    skip();
                    if (option == "analyze") {
                        if (value.empty() || value == "true" || value == "on" || value == "1") analyze = true;
                        else if (value == "false" || value == "off" || value == "0") analyze = false;
                        else throw tardisParser::syntactical_error("invalid value for ANALYZE: " + value);
                    } else if (option == "verbose") {
                        if (value.empty() || value == "true" || value == "on" || value == "1") verbose = true;
                        else if (value == "false" || value == "off" || value == "0") verbose = false;
                        else throw tardisParser::syntactical_error("invalid value for VERBOSE: " + value);
                    } else if (option == "format") {
                        if (value != "json") throw tardisParser::syntactical_error("EXPLAIN supports FORMAT JSON only");
                    } else if (option != "costs" && option != "timing" && option != "summary") {
                        throw tardisParser::syntactical_error("unrecognized EXPLAIN option \"" + option + "\"");
                    }
                    if (i < query.size() && query[i] == ',') { ++i; continue; }
                    if (i < query.size() && query[i] == ')') { ++i; break; }
                    throw tardisParser::syntactical_error("expected ',' or ')' in the options of EXPLAIN");
                }
                continue;
            }
            const size_t wordStart = i;
            const std::string w = word();
            if (w == "analyze") { analyze = true; continue; }
            if (w == "verbose") { verbose = true; continue; }
            i = (w.empty()) ? before : wordStart;
            break;
        }
        statement = query.substr(i);
        if (statement.find_first_not_of(" \t\r\n;") == std::string::npos) throw tardisParser::syntactical_error("EXPLAIN needs a statement");
        return true;
    }

    /// A statement that EXPLAIN without ANALYZE cannot show, as it runs several queries
    void requireAnalyze(const char * what) {
        if (active != nullptr && !active->analyze) {
            throw semanticalAnalysis::semantic_sql_error(std::string("EXPLAIN of ") + what + " runs its queries: use EXPLAIN ANALYZE");
        }
    }

    } // end namespace explain

    static llvm::Function *compileQuery(const std::string &query, std::unique_ptr<Operator> &queryTree, QueryContext &queryContext) {
        timing::Phase phase(timing::current.translation);
        auto &codeGen = getThreadLocalCodeGen();
        auto &llvmContext = codeGen.getLLVMContext();
        auto &moduleGen = codeGen.getCurrentModuleGen();

        // query function signature
        llvm::FunctionType *funcTy = llvm::TypeBuilder<void(int, void *), false>::get(llvmContext);

        // the arrays the query computes live in an arena until the query ends
        struct ArenaResource : public ExecutionResource {
            Native::Sql::Arrays::QueryArenas arenas;
        };
        auto arenas = std::make_unique<ArenaResource>();
        Native::Sql::Arrays::ArenaScope arenaScope(arenas->arenas);
        queryContext.executionContext.acquireResource(std::move(arenas));

        llvm::Function *queryFunc;
        {
            FunctionGen funcGen(moduleGen, "query", funcTy);

            auto physicalTree = Algebra::translateToPhysicalTree(*queryTree,queryContext);
            if (explain::active != nullptr) explain::record(query, *physicalTree, queryContext.analyzingContext.db);
            physicalTree->produce();

            queryFunc = funcGen.getFunction();
        }

        return queryFunc;
    }

    void printFunction(Native::Sql::SqlTuple *tuple) {
        std::cout << Native::Sql::toString(*tuple) << "\n";
    }

    static void compileAndExecuteStatement(const std::string &query, Database &db, void *callbackFunction);

    static StatementResult executeExplain(const std::string & statement, bool analyze, bool verbose, Database & db, const std::string & branch,
                                          const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                          const std::function<void(const StatementResult &)> & described,
                                          const Transaction * transaction);

    namespace settings {
        thread_local bool hashJoin = true, mergeJoin = true; // enable_indexjoin: Algebra::indexJoin()
        thread_local bool eagerConversion = true;            // alter_column_type: eager (rewrites the branch) or lazy

        static void apply() {
            Algebra::joinMethod() = (!hashJoin && mergeJoin) ? Algebra::JoinMethod::Merge : Algebra::JoinMethod::Hash;
        }
    }

    bool setSetting(const std::string & name, const std::string & value) {
        std::string n, v;
        std::transform(name.begin(), name.end(), std::back_inserter(n), ::tolower);
        std::transform(value.begin(), value.end(), std::back_inserter(v), ::tolower);
        if (v.size() >= 2 && v.front() == '\'' && v.back() == '\'') v = v.substr(1, v.size() - 2);
        if (n == "alter_column_type") {
            if (v != "eager" && v != "lazy" && v != "default") throw std::invalid_argument("parameter \"" + n + "\" is eager or lazy");
            settings::eagerConversion = (v != "lazy");
            return true;
        }
        if (n != "enable_hashjoin" && n != "enable_mergejoin" && n != "enable_indexjoin" && n != "atomic_statements") return false;
        bool on;
        if (v == "on" || v == "true" || v == "1" || v == "default") on = true;
        else if (v == "off" || v == "false" || v == "0") on = false;
        else throw std::invalid_argument("parameter \"" + n + "\" requires a Boolean value");
        if (n == "enable_indexjoin") {
            Algebra::indexJoin() = on;
            return true;
        }
        if (n == "atomic_statements") {
            atomic_statements = on;
            return true;
        }
        (n == "enable_hashjoin" ? settings::hashJoin : settings::mergeJoin) = on;
        settings::apply();
        return true;
    }

    std::string getSetting(const std::string & name) {
        std::string n;
        std::transform(name.begin(), name.end(), std::back_inserter(n), ::tolower);
        if (n == "enable_hashjoin") return settings::hashJoin ? "on" : "off";
        if (n == "enable_mergejoin") return settings::mergeJoin ? "on" : "off";
        if (n == "enable_indexjoin") return Algebra::indexJoin() ? "on" : "off";
        if (n == "alter_column_type") return settings::eagerConversion ? "eager" : "lazy";
        if (n == "atomic_statements") return atomic_statements ? "on" : "off";
        return "";
    }

    Timing compileAndExecute(const std::string &query, Database &db, void *callbackFunction) {
        timing::Statement clock;
        {
            // SET enable_hashjoin | enable_mergejoin | enable_indexjoin = on | off, alter_column_type = eager | lazy (pgserver handles SET itself)
            static const std::regex set(R"(^\s*set\s+(?:session\s+)?(enable_hashjoin|enable_mergejoin|enable_indexjoin|alter_column_type|atomic_statements)\s*(?:=|\s+to\s+)\s*('?\w+'?)\s*;?\s*$)", std::regex::icase);
            std::smatch match;
            if (std::regex_match(query, match, set)) {
                setSetting(match[1].str(), match[2].str());
                return clock.finish();
            }
        }
        bool analyze = false, verbose = false;
        std::string explained;
        if (explain::parse(query, analyze, verbose, explained)) {
            // the plan as it is, not as a tuple
            auto print = [callbackFunction](Native::Sql::SqlTuple * tuple) {
                if (callbackFunction != nullptr) reinterpret_cast<void (*)(Native::Sql::SqlTuple *)>(callbackFunction)(tuple);
                else std::cout << Native::Sql::toString(*tuple->values[0]) << "\n";
            };
            executeExplain(explained, analyze, verbose, db, "master", print, nullptr, nullptr);
            return clock.finish();
        }
        // ALTER TABLE, whose follow-ups execute() runs
        static const std::regex alter(R"(^\s*alter\s)", std::regex::icase);
        if (std::regex_search(query, alter)) {
            execute(query, db, "master", [](Native::Sql::SqlTuple *) { }, nullptr, nullptr);
            return clock.finish();
        }
        Wal::StatementScope scope(query, "master");
        Lambdas::CompileAtInsert compileAtInsert(Lambdas::CompileAtInsert::stores(query));
        compileAndExecuteStatement(query, db, callbackFunction);
        compileAtInsert.finish();
        if (Wal::StatementScope::current() == &scope) Wal::awaitDurable();
        return clock.finish();
    }

    namespace tablefunctions { static bool mentioned(const std::string & lower); }
    static StatementResult executeAny(const std::string & query, Database & db, const std::string & branch,
                                      const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                      const std::function<void(const StatementResult &)> & described,
                                      const Transaction * transaction);
    namespace nested {
        static bool present(const std::string & sql);
        static bool isStatement(const std::string & sql);
        static std::vector<std::string> relationsOf(const std::string & sql);
        static std::string precompute(const std::string & sql, Database & db, const std::string & branch, const Transaction * transaction,
                                      TemporaryTables & temporaries, const std::string & recursive, bool & readsRecursive);
    }
    namespace derived { static bool present(const std::string & sql); }
    namespace lambdamap { static bool present(const std::string & sql); }

    static void compileAndExecuteStatement(const std::string &query, Database &db, void *callbackFunction) {
        {
            // WITH, UNION, VALUES, table functions and SELECT without FROM run as the statements of a session
            std::string lower;
            std::transform(query.begin(), query.end(), std::back_inserter(lower), ::tolower);
            size_t first = lower.find_first_not_of(" \t\r\n");
            if (first != std::string::npos && (lower.compare(first, 4, "with") == 0 || lower.compare(first, 6, "values") == 0 ||
                (lower.compare(first, 6, "select") == 0 && tablefunctions::mentioned(lower)) ||
                (lower.compare(first, 6, "select") == 0 && (lower.find("limit") != std::string::npos || lower.find("offset") != std::string::npos)) ||
                (lower.compare(first, 6, "insert") == 0 && (lower.find("select") != std::string::npos || lower.find("with") != std::string::npos)) ||
                (lower.compare(first, 6, "select") == 0 && lambdamap::present(query)) ||
                (lower.compare(first, 6, "select") == 0 && derived::present(query)) ||
                (lower.compare(first, 6, "select") == 0 && nested::present(query)) ||
                lower.compare(first, 1, "(") == 0 || (lower.compare(first, 6, "select") == 0 &&
                (lower.find("union") != std::string::npos || lower.find("intersect") != std::string::npos || lower.find("order") != std::string::npos ||
                 lower.find("except") != std::string::npos || lower.find(" from ") == std::string::npos)))) {
                auto print = (callbackFunction != nullptr) ? reinterpret_cast<void (*)(Native::Sql::SqlTuple *)>(callbackFunction) : &printFunction;
                execute(query, db, "master", [print](Native::Sql::SqlTuple * tuple) { print(tuple); });
                return;
            }
        }
        QueryContext queryContext(db);

        ModuleGen moduleGen("QueryModule");

        {
            timing::Phase phase(timing::current.parsing);
            tardisParser::SQLParser::parseStatement(queryContext.parsingContext, query);
            QueryContext::convertToParserResult(queryContext.analyzingContext.parserResult,queryContext.parsingContext);
        }
        StatementLatches latches(db, queryContext.analyzingContext.parserResult);

        std::unique_ptr<semanticalAnalysis::SemanticAnalyser> analyser = semanticalAnalysis::SemanticAnalyser::getSemanticAnalyser(queryContext.analyzingContext);
        {
            timing::Phase phase(timing::current.analysis);
            analyser->verify();
            analyser->constructTree();
        }
        auto &queryTree = queryContext.analyzingContext.joinedTree;
        if (queryTree == nullptr) return;
        latches.latchReadBranches(db, queryContext.analyzingContext.branchIds);
        if (callbackFunction == nullptr) callbackFunction = (void*)&printFunction;
        // COPY ... TO writes the tuples into its file (an exception must not leave the generated code)
        auto & copyWriter = queryContext.analyzingContext.copyWriter;
        std::exception_ptr failure;
        if (copyWriter) {
            queryContext.tupleSink = [&copyWriter, &failure](Native::Sql::SqlTuple * tuple) {
                if (failure) return;
                try {
                    copyWriter->write(*tuple);
                } catch (...) {
                    failure = std::current_exception();
                }
            };
        }

        auto queryFunc = compileQuery(query, queryTree,queryContext);
        if (queryFunc == nullptr) return;

        QueryContext::constructBranchLineages(queryContext.analyzingContext.branchIds,queryContext);

        std::vector<llvm::GenericValue> args(2);
        args[0].IntVal = llvm::APInt(64, 5);
        args[1].PointerVal = (void *) &queryContext;

        QueryExecutor::executeFunction(queryFunc, args, callbackFunction);
        if (failure) std::rethrow_exception(failure);
        if (copyWriter) copyWriter->finish();
    }

    static const char * statementTag(semanticalAnalysis::SQLParserResult::OpType type) {
        using Op = semanticalAnalysis::SQLParserResult::OpType;
        switch (type) {
            case Op::Select: return "SELECT";
            case Op::Insert: return "INSERT";
            case Op::Update: return "UPDATE";
            case Op::Delete: return "DELETE";
            case Op::CreateTable: return "CREATE TABLE";
            case Op::CreateBranch: return "CREATE BRANCH";
            case Op::Copy: return "COPY";
            case Op::CreateIndex: return "CREATE INDEX";
            case Op::DropBranch: return "DROP BRANCH";
            case Op::MergeBranch: return "MERGE";
            case Op::AlterTable: return "ALTER TABLE";
            default: return "";
        }
    }

    /// Describes the columns of a query's result, named as in the select list (aggregates by their function)
    static void describeResult(Algebra::Logical::Result & root, const semanticalAnalysis::SQLParserResult & parserResult, StatementResult & result) {
        result.returnsRows = true;
        const semanticalAnalysis::SelectStatement * select =
                (parserResult.opType == semanticalAnalysis::SQLParserResult::OpType::Select) ? parserResult.selectStmt : nullptr;
        bool aligned = select != nullptr && std::none_of(select->projections.begin(), select->projections.end(),
                [](const semanticalAnalysis::Column & c) { return c.name == "*" && c.aggregate.empty(); });
        size_t position = 0;
        for (iu_p_t iu : root.selection) {
            if (iu->iuType == InformationUnit::Type::ColumnRef && getColumnInformation(iu)->columnName == "tid") {
                continue; // TupleStream leaves it out
            }
            std::string name = "?column?";
            if (aligned && position < select->projections.size()) {
                auto & projection = select->projections[position];
                name = !projection.alias.empty() ? projection.alias : projection.aggregate.empty() ? projection.name : projection.aggregate;
            } else if (iu->iuType == InformationUnit::Type::ColumnRef) {
                name = getColumnInformation(iu)->columnName;
            }
            result.columnNames.push_back(name);
            result.columnTypes.push_back(iu->sqlType);
            ++position;
        }
    }

    /// Adds the tables of sqlExpressions (that of a SELECT without FROM, and the row numbers of LATERAL ( VALUES ... )) that the query reads, with their rows
    static void internalTables(const semanticalAnalysis::SelectStatement & select, std::map<std::string, size_t> & tables) {
        for (auto & relation : select.relations) {
            if (relation.subquery) internalTables(*relation.subquery, tables);
            else if (sqlExpressions::isInternalTable(relation.name)) tables[relation.name] = std::max<size_t>(relation.lateralRows.size(), 1);
        }
    }

    /// Provides the tables of sqlExpressions that the statement reads, temporary ones, once per statement
    static void provideInternalTables(Database & db, TemporaryTables & temporaries, const semanticalAnalysis::SQLParserResult & statement) {
        if (statement.opType != semanticalAnalysis::SQLParserResult::OpType::Select) return;
        std::map<std::string, size_t> tables;
        internalTables(*statement.selectStmt, tables);
        for (auto & [name, rows] : tables) {
            if (TemporaryTables::find(db, name) != nullptr) continue;
            const bool oneRow = name == sqlExpressions::oneRowTable;
            Table & table = temporaries.create({{oneRow ? name : sqlExpressions::rowNumber, Sql::getIntegerTy(false)}});
            QueryContext context(db);
            context.executionContext.branchId = master_branch_id;
            for (size_t row = 1; row <= rows; ++row) {
                std::vector<Native::Sql::value_op_t> values;
                values.push_back(Native::Sql::Integer::castString(oneRow ? "0" : std::to_string(row)));
                Native::Sql::SqlTuple tuple(std::move(values));
                insert_tuple(tuple, table, context);
            }
            temporaries.bind(name, &table);
        }
    }

    namespace with {

    /// SELECTs combined by UNION, INTERSECT and EXCEPT [ ALL ]: a SELECT, or an operation on two queries
    struct SetQuery {
        std::string term;                 // the text of a SELECT, if there is no operation
        std::string op;                   // "union", "intersect" or "except"
        bool all = false;                 // ALL: duplicates count, as in a multiset
        std::unique_ptr<SetQuery> left, right;
        std::set<std::string> relations;  // the relations the SELECT names
        bool isTerm() const { return op.empty(); }
    };
    using set_query_p = std::unique_ptr<SetQuery>;

    struct CommonTableExpression {
        std::string name;
        std::vector<std::string> columns; // empty: the names of the first query's columns
        set_query_p body;
    };

    /// [ WITH [ RECURSIVE ] name [ ( columns ) ] AS ( query ) [ , ... ] ] query
    struct WithStatement {
        bool recursive = false;
        std::vector<CommonTableExpression> ctes;
        set_query_p query;
    };

    struct Lexeme {
        enum Kind { Word, Quoted, String, Open, Close, Comma, Semicolon, Other } kind;
        size_t begin, end; // in the statement
        std::string word;  // a Word in lower case, the text of a Quoted identifier or a String
    };

    static tardisParser::syntactical_error syntaxError(const std::string & message) {
        return tardisParser::syntactical_error(message);
    }

    /// The words, quoted identifiers, strings and parentheses of a statement, without comments
    static std::vector<Lexeme> lex(const std::string & sql) {
        std::vector<Lexeme> lexemes;
        const size_t n = sql.size();
        size_t i = 0;
        while (i < n) {
            const char c = sql[i];
            if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
            if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
                while (i < n && sql[i] != '\n') ++i;
                continue;
            }
            if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
                size_t e = sql.find("*/", i + 2);
                i = (e == std::string::npos) ? n : e + 2;
                continue;
            }
            Lexeme lexeme{Lexeme::Other, i, i + 1, ""};
            if (c == '\'' || c == '"') {
                size_t j = i + 1;
                while (true) {
                    if (j >= n) throw syntaxError(c == '\'' ? "unterminated string" : "unterminated quoted identifier");
                    if (sql[j] == c) {
                        if (j + 1 < n && sql[j + 1] == c) { lexeme.word += c; j += 2; continue; }
                        break;
                    }
                    lexeme.word += sql[j++];
                }
                lexeme.kind = (c == '\'') ? Lexeme::String : Lexeme::Quoted;
                lexeme.end = j + 1;
            } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                size_t j = i;
                while (j < n && (std::isalnum(static_cast<unsigned char>(sql[j])) || sql[j] == '_' || sql[j] == '$')) ++j;
                lexeme.kind = Lexeme::Word;
                lexeme.end = j;
                std::transform(sql.begin() + i, sql.begin() + j, std::back_inserter(lexeme.word), ::tolower);
            } else if (c == '(') {
                lexeme.kind = Lexeme::Open;
            } else if (c == ')') {
                lexeme.kind = Lexeme::Close;
            } else if (c == ',') {
                lexeme.kind = Lexeme::Comma;
            } else if (c == ';') {
                lexeme.kind = Lexeme::Semicolon;
            }
            i = lexeme.end;
            // the words of WITHIN GROUP are no clause of a query
            if (lexeme.kind == Lexeme::Word && lexeme.word == "group" && !lexemes.empty() && lexemes.back().kind == Lexeme::Word && lexemes.back().word == "within") lexeme.word = "within group";
            lexemes.push_back(std::move(lexeme));
        }
        return lexemes;
    }

    static bool isWord(const std::vector<Lexeme> & lexemes, size_t i, const char * word) {
        return i < lexemes.size() && lexemes[i].kind == Lexeme::Word && lexemes[i].word == word;
    }

    /// \returns The closing parenthesis of the one at \p open
    static size_t matching(const std::vector<Lexeme> & lexemes, size_t open, size_t to) {
        size_t depth = 0;
        for (size_t i = open; i < to; ++i) {
            if (lexemes[i].kind == Lexeme::Open) ++depth;
            else if (lexemes[i].kind == Lexeme::Close && --depth == 0) return i;
        }
        throw syntaxError("unbalanced parentheses");
    }

    /// \returns The texts of the items of [from, to) separated by commas outside parentheses
    static std::vector<std::string> splitItems(const std::string & sql, const std::vector<Lexeme> & lexemes, size_t from, size_t to) {
        std::vector<std::string> items;
        size_t depth = 0, start = from;
        for (size_t i = from; i <= to; ++i) {
            if (i == to || (depth == 0 && lexemes[i].kind == Lexeme::Comma)) {
                if (start >= i) throw syntaxError("an item of a list is missing");
                items.push_back(sql.substr(lexemes[start].begin, lexemes[i - 1].end - lexemes[start].begin));
                start = i + 1;
            } else if (lexemes[i].kind == Lexeme::Open) {
                ++depth;
            } else if (lexemes[i].kind == Lexeme::Close) {
                --depth;
            }
        }
        return items;
    }

    static bool isSetOperator(const Lexeme & lexeme) {
        return lexeme.kind == Lexeme::Word && (lexeme.word == "union" || lexeme.word == "intersect" || lexeme.word == "except");
    }

    static set_query_p makeTerm(std::string text) {
        auto query = std::make_unique<SetQuery>();
        query->term = std::move(text);
        return query;
    }

    static set_query_p combine(const std::string & op, bool all, set_query_p left, set_query_p right) {
        auto query = std::make_unique<SetQuery>();
        query->op = op;
        query->all = all;
        query->left = std::move(left);
        query->right = std::move(right);
        return query;
    }

    /// The query of [from, to): INTERSECT binds closer than UNION and EXCEPT, which combine from left to
    /// right, as in PostgreSQL; a query in parentheses is an operand; VALUES ( ... ) [ , ... ] is a SELECT
    /// per row (with the columns column1, column2, ...) combined by UNION ALL
    static set_query_p parseSetQuery(const std::string & sql, const std::vector<Lexeme> & lexemes, size_t from, size_t to) {
        struct Operator { std::string op; bool all; };
        std::vector<std::pair<size_t, size_t>> operands;
        std::vector<Operator> operators;
        size_t depth = 0, start = from;
        for (size_t i = from; i < to; ++i) {
            const Lexeme & lexeme = lexemes[i];
            if (lexeme.kind == Lexeme::Open) {
                ++depth;
            } else if (lexeme.kind == Lexeme::Close) {
                if (depth == 0) throw syntaxError("unbalanced parentheses");
                --depth;
            } else if (depth == 0 && isSetOperator(lexeme)) {
                operands.emplace_back(start, i);
                start = i + 1;
                const bool all = isWord(lexemes, start, "all");
                if (all || isWord(lexemes, start, "distinct")) ++start;
                operators.push_back({lexeme.word, all});
                i = start - 1;
            }
        }
        if (depth != 0) throw syntaxError("unbalanced parentheses");
        operands.emplace_back(start, to);

        auto operand = [&](size_t a, size_t b) -> set_query_p {
            if (a >= b) throw syntaxError("a query of a set operation is missing");
            if (lexemes[a].kind == Lexeme::Open && matching(lexemes, a, b) == b - 1) return parseSetQuery(sql, lexemes, a + 1, b - 1);
            if (!isWord(lexemes, a, "values")) return makeTerm(sql.substr(lexemes[a].begin, lexemes[b - 1].end - lexemes[a].begin));
            set_query_p rows;
            for (size_t i = a + 1; i < b; ) {
                if (lexemes[i].kind != Lexeme::Open) throw syntaxError("Expected '(' of a row of VALUES");
                size_t close = matching(lexemes, i, b);
                auto values = splitItems(sql, lexemes, i + 1, close);
                std::string term = "SELECT ";
                for (size_t v = 0; v < values.size(); ++v) {
                    term += (v > 0 ? ", " : "") + values[v] + " AS column" + std::to_string(v + 1);
                }
                rows = rows ? combine("union", true, std::move(rows), makeTerm(term)) : makeTerm(term);
                i = close + 1;
                if (i < b) {
                    if (lexemes[i].kind != Lexeme::Comma) throw syntaxError("Expected ',' between the rows of VALUES");
                    ++i;
                }
            }
            if (!rows) throw syntaxError("VALUES without rows");
            return rows;
        };
        // INTERSECT first, then UNION and EXCEPT from left to right
        std::vector<set_query_p> queries;
        std::vector<Operator> rest;
        queries.push_back(operand(operands[0].first, operands[0].second));
        for (size_t k = 0; k < operators.size(); ++k) {
            auto next = operand(operands[k + 1].first, operands[k + 1].second);
            if (operators[k].op == "intersect") {
                queries.back() = combine("intersect", operators[k].all, std::move(queries.back()), std::move(next));
            } else {
                rest.push_back(operators[k]);
                queries.push_back(std::move(next));
            }
        }
        set_query_p query = std::move(queries[0]);
        for (size_t k = 0; k < rest.size(); ++k) query = combine(rest[k].op, rest[k].all, std::move(query), std::move(queries[k + 1]));
        return query;
    }

    /// \returns The name of a common table expression or of one of its columns
    static std::string nameAt(const std::string & sql, const std::vector<Lexeme> & lexemes, size_t i, const char * what) {
        if (i >= lexemes.size() || (lexemes[i].kind != Lexeme::Word && lexemes[i].kind != Lexeme::Quoted)) {
            throw syntaxError(std::string("Expected the name of ") + what);
        }
        if (lexemes[i].kind == Lexeme::Quoted) return lexemes[i].word;
        return sql.substr(lexemes[i].begin, lexemes[i].end - lexemes[i].begin); // as written, like the names of tables
    }

    /// \returns The names between the parentheses at \p open and \p close, those in double quotes without them
    static std::vector<std::string> namesIn(const std::string & sql, const std::vector<Lexeme> & lexemes, size_t open, size_t close) {
        std::vector<std::string> names;
        for (size_t i = open + 1; i < close; i += 2) {
            names.push_back(nameAt(sql, lexemes, i, "a column"));
            if (i + 1 < close && lexemes[i + 1].kind != Lexeme::Comma) throw syntaxError("Expected ',' between the columns");
        }
        return names;
    }

    /// \returns Whether execute() runs the statement here: WITH, queries combined by UNION, INTERSECT or
    /// EXCEPT, or VALUES
    static bool parseSetStatement(const std::string & sql, WithStatement & statement) {
        // most statements need no lexing: those that start with neither SELECT, WITH, VALUES nor '('
        size_t first = sql.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return false;
        std::string head;
        for (size_t i = first; i < sql.size() && head.size() < 6 && std::isalpha(static_cast<unsigned char>(sql[i])); ++i) {
            head += static_cast<char>(std::tolower(static_cast<unsigned char>(sql[i])));
        }
        const bool select = head == "select" || sql[first] == '(';
        if (!select && head.rfind("with", 0) != 0 && head != "values") return false;
        if (select) {
            std::string lower;
            std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
            if (lower.find("union") == std::string::npos && lower.find("intersect") == std::string::npos &&
                lower.find("except") == std::string::npos) return false;
        }

        auto lexemes = lex(sql);
        while (!lexemes.empty() && lexemes.back().kind == Lexeme::Semicolon) lexemes.pop_back();
        const size_t n = lexemes.size();
        if (n == 0) return false;
        if (!isWord(lexemes, 0, "with")) {
            bool setQuery = isWord(lexemes, 0, "values");
            size_t depth = 0;
            for (auto & lexeme : lexemes) {
                if (lexeme.kind == Lexeme::Open) ++depth;
                else if (lexeme.kind == Lexeme::Close && depth > 0) --depth;
                else if (depth == 0 && isSetOperator(lexeme)) setQuery = true;
            }
            if (!setQuery) return false;
            statement.query = parseSetQuery(sql, lexemes, 0, n);
            return true;
        }

        size_t i = 1;
        if (isWord(lexemes, i, "recursive")) {
            statement.recursive = true;
            ++i;
        }
        while (true) {
            CommonTableExpression cte;
            cte.name = nameAt(sql, lexemes, i++, "a common table expression");
            if (i < n && lexemes[i].kind == Lexeme::Open) {
                size_t close = matching(lexemes, i, n);
                cte.columns = namesIn(sql, lexemes, i, close);
                if (cte.columns.empty()) throw syntaxError("Expected the columns of '" + cte.name + "'");
                i = close + 1;
            }
            if (!isWord(lexemes, i, "as")) throw syntaxError("Expected AS after the common table expression '" + cte.name + "'");
            ++i;
            if (isWord(lexemes, i, "not") && isWord(lexemes, i + 1, "materialized")) i += 2;
            else if (isWord(lexemes, i, "materialized")) ++i;
            if (i >= n || lexemes[i].kind != Lexeme::Open) throw syntaxError("Expected '(' with the query of '" + cte.name + "'");
            size_t close = matching(lexemes, i, n);
            cte.body = parseSetQuery(sql, lexemes, i + 1, close);
            i = close + 1;
            statement.ctes.push_back(std::move(cte));
            if (i < n && lexemes[i].kind == Lexeme::Comma) {
                ++i;
                continue;
            }
            break;
        }
        if (i >= n) throw syntaxError("Expected a query after WITH");
        statement.query = parseSetQuery(sql, lexemes, i, n);
        return true;
    }

    /// A row of a set query, in the types of its columns, and the text that tells duplicates apart
    struct Row {
        std::string key;
        std::vector<Native::Sql::value_op_t> values;
    };

    /// \returns The rows of \p left op \p right: without ALL, each row once; with ALL, UNION adds the
    /// counts of a row, INTERSECT takes the lesser and EXCEPT subtracts them, as in PostgreSQL
    static std::vector<Row> combineRows(const std::string & op, bool all, std::vector<Row> left, std::vector<Row> right) {
        std::vector<Row> rows;
        std::unordered_set<std::string> emitted;
        auto emit = [&](Row & row) {
            if (all || emitted.insert(row.key).second) rows.push_back(std::move(row));
        };
        if (op == "union") {
            for (auto & row : left) emit(row);
            for (auto & row : right) emit(row);
            return rows;
        }
        std::unordered_map<std::string, size_t> counts; // of the right rows that no left row took yet
        for (auto & row : right) ++counts[row.key];
        for (auto & row : left) {
            auto it = counts.find(row.key);
            const bool inRight = it != counts.end() && it->second > 0;
            if (inRight && all) --it->second;
            if (inRight == (op == "intersect")) emit(row);
        }
        return rows;
    }

    /// The type of a column of a common table expression or of a set operation: nullable, and text for all strings,
    /// since the queries may compute longer strings than the first one
    static Sql::SqlType columnType(Sql::SqlType type) {
        using ID = Sql::SqlType::TypeID;
        if (type.typeID == ID::CharID || type.typeID == ID::VarcharID) return Sql::getTextTy(true);
        if (type.typeID == ID::NumericID) return Sql::getNumericFullLengthTy(type.numericLayout.precision, true);
        return Sql::toNullableTy(type);
    }

    /// \returns The type of a column whose queries give \p a and \p b (see columnType()): numbers take the
    /// greater of integer < bigint < numeric (of the greater scale) < double precision, as in PostgreSQL
    static Sql::SqlType unifyTypes(Sql::SqlType a, Sql::SqlType b, size_t column) {
        using ID = Sql::SqlType::TypeID;
        a = columnType(a);
        b = columnType(b);
        if (a.typeID == ID::UnknownID) return b; // NULL
        if (b.typeID == ID::UnknownID) return a;
        if (Sql::equals(a, b, Sql::SqlTypeEqualsMode::Full)) return a;
        auto rank = [](ID id) {
            return id == ID::IntegerID ? 1 : id == ID::LongIntegerID ? 2 : id == ID::NumericID ? 3 : id == ID::DoubleID ? 4 : 0;
        };
        const int ra = rank(a.typeID), rb = rank(b.typeID);
        if (ra > 0 && rb > 0) {
            if (std::max(ra, rb) == 4) return Sql::getDoubleTy(true);
            if (std::max(ra, rb) == 3) {
                uint8_t scale = std::max(ra == 3 ? a.numericLayout.precision : 0, rb == 3 ? b.numericLayout.precision : 0);
                return Sql::getNumericFullLengthTy(scale, true);
            }
            return Sql::getLongIntegerTy(true);
        }
        throw semanticalAnalysis::semantic_sql_error("the types " + Sql::getName(a) + " and " + Sql::getName(b) +
                                                     " of column " + std::to_string(column + 1) + " cannot be matched");
    }

    /// \returns The values of a result tuple in \p types (they own their strings, while the tuple's values
    /// may point into memory of its query), and in \p key the text that tells duplicates apart
    static std::vector<Native::Sql::value_op_t> convertRow(const Native::Sql::SqlTuple & tuple, const std::vector<Sql::SqlType> & types,
                                                           std::string & key, bool keyed = true) {
        if (tuple.values.size() != types.size()) {
            throw semanticalAnalysis::semantic_sql_error("each query of a set operation has the same number of columns");
        }
        std::vector<Native::Sql::value_op_t> values;
        key.clear();
        for (size_t i = 0; i < types.size(); ++i) {
            const Native::Sql::Value & value = *tuple.values[i];
            if (Native::Sql::isNullable(value) && static_cast<const Native::Sql::NullableValue &>(value).isNull()) {
                values.push_back(Native::Sql::castColumnValue(Native::Sql::nullLiteral, types[i]));
                key += 'N';
                continue;
            }
            // a number, date, timestamp or bool of the column's representation as it is; strings and arrays may point into the query
            const Native::Sql::Value & plain = Native::Sql::getAssociatedValue(value);
            using ID = Sql::SqlType::TypeID;
            const ID id = plain.type.typeID;
            if (id == types[i].typeID && (id == ID::IntegerID || id == ID::LongIntegerID || id == ID::DoubleID || id == ID::DateID ||
                id == ID::TimestampID || id == ID::BoolID || (id == ID::LambdaID && plain.type.length == types[i].length) || (id == ID::NumericID && plain.type.numericLayout.precision == types[i].numericLayout.precision))) {
                values.push_back(Native::Sql::toColumnValue(plain.clone(), types[i]));
                if (!keyed) continue;
                const std::string converted = Native::Sql::toString(plain);
                key += 'V';
                key += std::to_string(converted.size());
                key += ':';
                key += converted;
                continue;
            }
            const std::string text = Native::Sql::toString(plain);
            try {
                values.push_back(Native::Sql::castColumnValue(text, types[i]));
            } catch (...) {
                throw semanticalAnalysis::semantic_sql_error("'" + text + "' of column " + std::to_string(i + 1) +
                        " is no value of the column's type " + Sql::getName(types[i]));
            }
            // duplicates as values of the column: 1 and 1.0 of a numeric column are one
            const std::string converted = Native::Sql::toString(Native::Sql::getAssociatedValue(*values.back()));
            key += 'V';
            key += std::to_string(converted.size());
            key += ':';
            key += converted;
        }
        return values;
    }

    /// The sink of a TableTarget: a plan that streams to it collects its rows in the generated code (see runSelect()); others hand their tuples to it
    struct TargetSink {
        TableTarget * target;

        void operator()(Native::Sql::SqlTuple * tuple) const {
            std::string key;
            Native::Sql::SqlTuple row(convertRow(*tuple, target->types, key, false));
            target->collect(row);
        }
    };

    /// Collects the terms of a set operation of UNIONs into \p out, unless it mixes UNION ALL above UNION or holds INTERSECT or EXCEPT; \p distinct tells whether a UNION without ALL is allowed
    static bool unionTerms(SetQuery & query, std::vector<SetQuery *> & out, bool distinct) {
        if (query.isTerm()) {
            out.push_back(&query);
            return true;
        }
        if (query.op != "union" || (!query.all && !distinct)) return false;
        return unionTerms(*query.left, out, distinct) && unionTerms(*query.right, out, distinct);
    }

    } // end namespace with

    /// Runs a parsed query (relations of temporary tables already in master) under the latches of its statement
    static StatementResult runSelect(QueryContext & queryContext, const std::string & text, Database & db, const std::string & branch,
                                     const Transaction * transaction, TemporaryTables & temporaries,
                                     const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                     const std::function<void(const StatementResult &)> & described, bool describeOnly) {
        queryContext.tupleSink = sink; // the translation streams the tuples to a sink instead of printing them
        auto & parserResult = queryContext.analyzingContext.parserResult;
        std::optional<ModuleGen> moduleGen;
        moduleGen.emplace("QueryModule");
        provideInternalTables(db, temporaries, parserResult);
        auto analyser = semanticalAnalysis::SemanticAnalyser::getSemanticAnalyser(queryContext.analyzingContext);
        {
            timing::Phase phase(timing::current.analysis);
            analyser->verify();
            analyser->constructTree();
        }
        auto & queryTree = queryContext.analyzingContext.joinedTree;
        auto * root = (queryTree != nullptr) ? dynamic_cast<Algebra::Logical::Result *>(queryTree->getRoot()) : nullptr;
        if (root == nullptr) throw semanticalAnalysis::semantic_sql_error("WITH, UNION and VALUES combine queries");
        StatementResult result;
        result.tag = "SELECT";
        describeResult(*root, parserResult, result);
        if (described) described(result);
        if (describeOnly) return result;

        // the generated code collects the rows of a common table expression for its tables (TableTarget::flush())
        const auto * targetSink = sink.target<with::TargetSink>();
        if (targetSink != nullptr && result.columnTypes.size() == targetSink->target->types.size()) queryContext.tableTarget = targetSink->target;
        auto queryFunc = compileQuery(text, queryTree, queryContext);
        QueryContext::constructBranchLineages(queryContext.analyzingContext.branchIds, queryContext);
        std::vector<llvm::GenericValue> args(2);
        args[0].IntVal = llvm::APInt(64, 5);
        args[1].PointerVal = (void *) &queryContext;
        uint64_t rows = 0;
        // workers of parallel scans call the sink under the result latch: an exception must not leave it (the
        // generated code would not release the latch); the first one ends the statement after the scan
        std::exception_ptr failure;
        queryContext.tupleSink = [&rows, &sink, &failure](Native::Sql::SqlTuple * tuple) {
            if (failure) return;
            try {
                ++rows;
                sink(tuple);
            } catch (...) {
                failure = std::current_exception();
            }
        };
        QueryExecutor::executeFunction(queryFunc, args, (void *) &printFunction);
        if (failure) std::rethrow_exception(failure);
        result.rows = rows;
        return result;
    }

    /// Subqueries in FROM (derived tables): each runs before the query that reads it, into a temporary table
    namespace derived {

    using with::Lexeme;

    struct Subquery {
        std::string text;                 // the SELECT
        std::string table;                // the temporary table
        std::vector<std::string> columns; // the names of the columns, if given
    };

    static const std::string prefix = "tardisdb_derived_";

    /// \returns The statement with each derivation(TABLE (query), lambda (x) (expression)) replaced by its subquery (see Derivation.hpp)
    static std::string derivations(const std::string & sql) {
        if (sql.find('(') == std::string::npos) return sql;
        std::string lower;
        std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
        if (lower.find("derivation") == std::string::npos) return sql;
        const std::vector<Lexeme> lexemes = with::lex(sql);
        const size_t n = lexemes.size();
        auto text = [&](size_t from, size_t to) { return sql.substr(lexemes[from].begin, lexemes[to].end - lexemes[from].begin); };
        std::string out;
        size_t at = 0;
        for (size_t i = 0; i + 3 < n; ++i) {
            if (!with::isWord(lexemes, i, "derivation") || lexemes[i + 1].kind != Lexeme::Open || !with::isWord(lexemes, i + 2, "table")) continue;
            const size_t close = with::matching(lexemes, i + 1, n);
            // TABLE ( query ) , lambda ( x ) ( expression )
            size_t k = i + 3;
            if (k >= close || lexemes[k].kind != Lexeme::Open) throw with::syntaxError("Expected TABLE ( query ) in derivation");
            const size_t tableEnd = with::matching(lexemes, k, n);
            const std::string table = text(k + 1, tableEnd - 1);
            k = tableEnd + 1;
            if (k + 5 >= close || lexemes[k].kind != Lexeme::Comma || !with::isWord(lexemes, k + 1, "lambda") || lexemes[k + 2].kind != Lexeme::Open ||
                (lexemes[k + 3].kind != Lexeme::Word && lexemes[k + 3].kind != Lexeme::Quoted) || lexemes[k + 4].kind != Lexeme::Close ||
                lexemes[k + 5].kind != Lexeme::Open) {
                throw with::syntaxError("Expected lambda ( name ) ( expression ) after the table of derivation");
            }
            const std::string parameter = text(k + 3, k + 3);
            const size_t bodyEnd = with::matching(lexemes, k + 5, n);
            if (bodyEnd + 1 != close) throw with::syntaxError("Expected ')' after the lambda of derivation");
            out += sql.substr(at, lexemes[i].begin - at) + "(" + Derivation::query(table, parameter, text(k + 6, bodyEnd - 1)) + ")";
            at = lexemes[close].end;
            i = close;
        }
        return at == 0 ? sql : out + sql.substr(at);
    }

    /// \returns The query with [INNER] JOIN ... ON ... and CROSS JOIN of its FROM clause as a list of FROM, the conditions in WHERE
    static std::string innerJoins(const std::string & sql) {
        std::string lower;
        std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
        if (lower.find("join") == std::string::npos) return sql;
        const std::vector<Lexeme> lexemes = with::lex(sql);
        const size_t n = lexemes.size();
        // the depth of each lexeme
        std::vector<size_t> depths(n);
        for (size_t i = 0, d = 0; i < n; ++i) {
            if (lexemes[i].kind == Lexeme::Close && d > 0) --d;
            depths[i] = d;
            if (lexemes[i].kind == Lexeme::Open) ++d;
        }
        auto top = [&](size_t i, std::initializer_list<const char *> words) {
            if (depths[i] != 0) return false;
            for (const char * w : words) if (with::isWord(lexemes, i, w)) return true;
            return false;
        };
        size_t from = SIZE_MAX;
        for (size_t i = 0; i < n && from == SIZE_MAX; ++i) if (top(i, {"from"})) from = i;
        if (from == SIZE_MAX) return sql;
        auto clauseEnd = [&](size_t i, bool where) {
            for (; i < n; ++i) {
                if (lexemes[i].kind == Lexeme::Semicolon && depths[i] == 0) return i;
                if (top(i, {"group", "having", "order", "limit", "offset", "union", "intersect", "except", "window"})) return i;
                if (!where && top(i, {"where"})) return i;
            }
            return n;
        };
        const size_t end = clauseEnd(from + 1, false);
        struct Edit { size_t begin, end; std::string text; };
        std::vector<Edit> edits;
        std::vector<std::string> conditions;
        auto joinWord = [&](size_t i) { return top(i, {"join", "inner", "cross", "left", "right", "full", "natural"}); };
        for (size_t i = from + 1; i < end; ++i) {
            if (!top(i, {"join"})) continue;
            if (i > 0 && top(i - 1, {"left", "right", "full", "outer", "natural"})) continue; // outer joins: the parser
            const size_t first = (i > 0 && top(i - 1, {"inner", "cross"})) ? i - 1 : i;
            edits.push_back({lexemes[first].begin, lexemes[i].end, ","});
            // ON condition, up to the next item or join
            size_t j = i + 1;
            while (j < end && !(depths[j] == 0 && (lexemes[j].kind == Lexeme::Comma || joinWord(j) || top(j, {"on", "using"})))) ++j;
            if (j < end && top(j, {"using"})) throw with::syntaxError("JOIN ... USING is not supported");
            if (j < end && top(j, {"on"})) {
                size_t k = j + 1;
                while (k < end && !(depths[k] == 0 && (lexemes[k].kind == Lexeme::Comma || joinWord(k)))) ++k;
                if (k == j + 1) throw with::syntaxError("Expected a condition after ON");
                conditions.push_back(sql.substr(lexemes[j + 1].begin, lexemes[k - 1].end - lexemes[j + 1].begin));
                edits.push_back({lexemes[j].begin, lexemes[k - 1].end, ""});
                i = k - 1;
            }
        }
        if (edits.empty()) return sql;
        if (!conditions.empty()) {
            std::string all;
            for (auto & c : conditions) all += (all.empty() ? "(" : " AND (") + c + ")";
            if (end < n && top(end, {"where"})) {
                const size_t whereEnd = clauseEnd(end + 1, true);
                edits.push_back({lexemes[end].end, lexemes[end].end, " " + all + " AND ("});
                const size_t at = whereEnd < n ? lexemes[whereEnd].begin : sql.size();
                edits.push_back({at, at, ") "});
            } else {
                const size_t at = end < n ? lexemes[end].begin : sql.size();
                edits.push_back({at, at, " WHERE " + all + " "});
            }
        }
        std::stable_sort(edits.begin(), edits.end(), [](const Edit & a, const Edit & b) { return a.begin < b.begin; });
        std::string out;
        size_t at = 0;
        for (auto & e : edits) {
            out += sql.substr(at, e.begin - at) + e.text;
            at = e.end;
        }
        return out + sql.substr(at);
    }

    /// \returns The query without its clause WINDOW name AS ( ... ), [...]: OVER name and OVER ( name ... ) take the window's definition
    static std::string namedWindows(const std::string & sql) {
        std::string lower;
        std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
        if (lower.find("window") == std::string::npos || lower.find("over") == std::string::npos) return sql;
        const std::vector<Lexeme> lexemes = with::lex(sql);
        const size_t n = lexemes.size();
        auto text = [&](size_t from, size_t to) { return sql.substr(lexemes[from].begin, lexemes[to].end - lexemes[from].begin); };
        auto isName = [&](size_t i) { return i < n && (lexemes[i].kind == Lexeme::Word || lexemes[i].kind == Lexeme::Quoted); };
        // the clause, outside parentheses
        std::map<std::string, std::string> definitions;
        size_t clause = SIZE_MAX, clauseEnd = 0;
        for (size_t i = 0, depth = 0; i < n && clause == SIZE_MAX; ++i) {
            if (lexemes[i].kind == Lexeme::Open) { ++depth; continue; }
            if (lexemes[i].kind == Lexeme::Close) { if (depth > 0) --depth; continue; }
            if (depth > 0 || !with::isWord(lexemes, i, "window") || !isName(i + 1) || !with::isWord(lexemes, i + 2, "as") ||
                i + 3 >= n || lexemes[i + 3].kind != Lexeme::Open) continue;
            clause = i;
            for (size_t k = i + 1;;) {
                if (!isName(k) || !with::isWord(lexemes, k + 1, "as") || k + 2 >= n || lexemes[k + 2].kind != Lexeme::Open) {
                    throw with::syntaxError("Expected name AS ( window ) in WINDOW");
                }
                const size_t close = with::matching(lexemes, k + 2, n);
                std::string definition = close > k + 3 ? text(k + 3, close - 1) : std::string();
                // a window may begin with an earlier one
                if (close > k + 3 && isName(k + 3) && definitions.count(lexemes[k + 3].word)) {
                    definition = definitions[lexemes[k + 3].word] + " " + (close > k + 4 ? text(k + 4, close - 1) : std::string());
                }
                if (definitions.count(lexemes[k].word)) throw semanticalAnalysis::semantic_sql_error("window \"" + lexemes[k].word + "\" is already defined");
                definitions[lexemes[k].word] = definition;
                clauseEnd = close;
                if (close + 1 < n && lexemes[close + 1].kind == Lexeme::Comma) { k = close + 2; continue; }
                break;
            }
        }
        if (clause == SIZE_MAX) return sql;
        // OVER name and OVER ( name ... ) before the clause, not in subqueries
        std::string out;
        size_t at = 0;
        auto replace = [&](size_t i, const std::string & with) {
            out += sql.substr(at, lexemes[i].begin - at) + with;
            at = lexemes[i].end;
        };
        for (size_t i = 0; i < clause; ++i) {
            if (lexemes[i].kind == Lexeme::Open && with::isWord(lexemes, i + 1, "select")) { i = with::matching(lexemes, i, n); continue; }
            if (!with::isWord(lexemes, i, "over")) continue;
            if (isName(i + 1) && definitions.count(lexemes[i + 1].word)) {
                replace(i + 1, "(" + definitions[lexemes[i + 1].word] + ")");
                ++i;
            } else if (i + 2 < n && lexemes[i + 1].kind == Lexeme::Open && isName(i + 2) && definitions.count(lexemes[i + 2].word)) {
                replace(i + 2, definitions[lexemes[i + 2].word]);
                i += 2;
            }
        }
        out += sql.substr(at, lexemes[clause].begin - at);
        return out + " " + sql.substr(lexemes[clauseEnd].end);
    }

    /// \returns The query with each subquery of its FROM (outside other parentheses) replaced by a temporary table, listed in \p subqueries
    static std::string rewrite(const std::string & statement, std::vector<Subquery> & subqueries) {
        static std::atomic<uint64_t> counter{0};
        const std::string sql = derivations(namedWindows(innerJoins(statement)));
        if (sql.find('(') == std::string::npos) return sql;
        const std::vector<Lexeme> lexemes = with::lex(sql);
        const size_t n = lexemes.size();
        auto clauseEnd = [&](size_t i) {
            return lexemes[i].kind == Lexeme::Semicolon || with::isWord(lexemes, i, "where") || with::isWord(lexemes, i, "group") ||
                   with::isWord(lexemes, i, "having") || with::isWord(lexemes, i, "order") || with::isWord(lexemes, i, "limit") ||
                   with::isWord(lexemes, i, "offset") || with::isSetOperator(lexemes[i]) || with::isWord(lexemes, i, "window");
        };
        std::string out;
        size_t at = 0, depth = 0;
        bool from = false; // in the FROM clause of the query
        for (size_t i = 0; i < n; ++i) {
            if (lexemes[i].kind == Lexeme::Close) { if (depth > 0) --depth; continue; }
            if (lexemes[i].kind != Lexeme::Open) {
                if (depth == 0 && with::isWord(lexemes, i, "from")) from = true;
                else if (depth == 0 && clauseEnd(i)) from = false;
                continue;
            }
            const bool item = depth == 0 && from && i > 0 && (with::isWord(lexemes, i - 1, "from") || with::isWord(lexemes, i - 1, "join") ||
                                                              lexemes[i - 1].kind == Lexeme::Comma || with::isWord(lexemes, i - 1, "lateral"));
            const bool lateralValues = item && with::isWord(lexemes, i - 1, "lateral") && with::isWord(lexemes, i + 1, "values"); // of the parser
            if (!item || lateralValues || !(with::isWord(lexemes, i + 1, "select") || with::isWord(lexemes, i + 1, "with") || with::isWord(lexemes, i + 1, "values"))) {
                ++depth;
                continue;
            }
            const size_t close = with::matching(lexemes, i, n);
            if (!with::isWord(lexemes, i + 1, "select")) throw semanticalAnalysis::semantic_sql_error("a subquery in FROM is a SELECT (WITH, VALUES and set operations not yet)");
            Subquery subquery;
            subquery.text = sql.substr(lexemes[i + 1].begin, lexemes[close - 1].end - lexemes[i + 1].begin);
            subquery.table = prefix + std::to_string(++counter);
            // [AS] alias [( column, ... )]
            size_t k = close + 1;
            std::string alias;
            const bool as = with::isWord(lexemes, k, "as");
            if (as) ++k;
            if (k < n && (lexemes[k].kind == Lexeme::Quoted || (lexemes[k].kind == Lexeme::Word && !clauseEnd(k) &&
                    !with::isWord(lexemes, k, "join") && !with::isWord(lexemes, k, "inner") && !with::isWord(lexemes, k, "left") &&
                    !with::isWord(lexemes, k, "right") && !with::isWord(lexemes, k, "full") && !with::isWord(lexemes, k, "cross") &&
                    !with::isWord(lexemes, k, "natural") && !with::isWord(lexemes, k, "on") && !with::isWord(lexemes, k, "using")))) {
                alias = sql.substr(lexemes[k].begin, lexemes[k].end - lexemes[k].begin);
                ++k;
                if (k < n && lexemes[k].kind == Lexeme::Open) {
                    const size_t end = with::matching(lexemes, k, n);
                    subquery.columns = with::namesIn(sql, lexemes, k, end);
                    k = end + 1;
                }
            } else if (as) {
                throw with::syntaxError("Expected an alias of the subquery after AS");
            }
            out += sql.substr(at, lexemes[i].begin - at) + subquery.table + (alias.empty() ? "" : " " + alias);
            at = lexemes[k - 1].end;
            subqueries.push_back(std::move(subquery));
            i = k - 1;
        }
        if (subqueries.empty()) return sql;
        return out + sql.substr(at);
    }

    /// \returns Whether the query has a subquery in FROM
    static bool present(const std::string & sql) {
        std::vector<Subquery> subqueries;
        try {
            if (rewrite(sql, subqueries) != sql) return true; // also a WINDOW clause
        } catch (const std::exception &) {
            return true; // its error comes with the query
        }
        return !subqueries.empty();
    }

    } // end namespace derived

    /// Makes each subquery of FROM (of the rewritten statement) the subquery of its relation, parsed, also its own subqueries
    static void attachSubqueries(semanticalAnalysis::SelectStatement & select, const std::vector<derived::Subquery> & subqueries,
                                 const std::string & defaultBranch) {
        for (auto & relation : select.relations) {
            for (auto & subquery : subqueries) {
                if (subquery.table != relation.name) continue;
                std::vector<derived::Subquery> inner;
                const std::string rewritten = derived::rewrite(subquery.text, inner);
                tardisParser::ParsingContext parsing;
                parsing.defaultBranch = defaultBranch;
                tardisParser::SQLParser::parseStatement(parsing, rewritten + ";");
                semanticalAnalysis::SQLParserResult result;
                QueryContext::convertToParserResult(result, parsing);
                if (result.opType != semanticalAnalysis::SQLParserResult::OpType::Select) {
                    throw semanticalAnalysis::semantic_sql_error("a subquery in FROM is a SELECT");
                }
                relation.subquery.reset(result.selectStmt);
                result.selectStmt = nullptr;
                attachSubqueries(*relation.subquery, inner, defaultBranch);
                relation.subqueryColumns = subquery.columns;
            }
        }
    }

    /// Parses a query into the context; its subqueries in FROM become parts of its statement
    static void parseQuery(const std::string & text, QueryContext & context) {
        std::vector<derived::Subquery> subqueries;
        const std::string rewritten = derived::rewrite(text, subqueries);
        const std::string defaultBranch = context.parsingContext.defaultBranch;
        {
            timing::Phase phase(timing::current.parsing);
            tardisParser::SQLParser::parseStatement(context.parsingContext, rewritten + ";");
        }
        QueryContext::convertToParserResult(context.analyzingContext.parserResult, context.parsingContext);
        auto & result = context.analyzingContext.parserResult;
        if (result.opType == semanticalAnalysis::SQLParserResult::OpType::Select && !subqueries.empty()) {
            timing::Phase phase(timing::current.parsing);
            attachSubqueries(*result.selectStmt, subqueries, defaultBranch);
        }
    }

    /// The relations of temporary tables (also in subqueries) are read in master. \returns The references to \p name, or
    /// SIZE_MAX if a temporary table is read in a version
    static size_t prepareRelations(semanticalAnalysis::SelectStatement & select, Database & db, const std::string & defaultBranch,
                                   const std::string & name) {
        size_t references = 0;
        for (auto & relation : select.relations) {
            if (relation.subquery) {
                const size_t inner = prepareRelations(*relation.subquery, db, defaultBranch, name);
                if (inner == SIZE_MAX) return SIZE_MAX;
                references += inner;
                continue;
            }
            if (!name.empty() && relation.name == name) ++references;
            if (sqlExpressions::isInternalTable(relation.name) || TemporaryTables::find(db, relation.name) == nullptr) continue;
            if (!relation.versionScope.empty() || relation.version != defaultBranch) return SIZE_MAX;
            relation.version = "master";
        }
        return references;
    }

    /// Runs a query of a WITH statement or of a UNION under the latches of the statement: relations named
    /// as temporary tables (the common table expressions) are read in the master branch
    static StatementResult runQuery(const std::string & text, Database & db, const std::string & branch, const Transaction * transaction,
                                    TemporaryTables & temporaries,
                                    const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                    const std::function<void(const StatementResult &)> & described,
                                    const std::string & recursiveName = std::string(), bool describeOnly = false) {
        if (nested::isStatement(text)) {
            // a statement of its own (WITH, set operations, ORDER BY, LIMIT), which sees the temporary tables
            if (describeOnly) return executeAny(text + ";", db, branch, [](Native::Sql::SqlTuple *) { }, nullptr, transaction);
            return executeAny(text + ";", db, branch, sink ? sink : [](Native::Sql::SqlTuple *) { }, described, transaction);
        }
        bool readsRecursive = false;
        const std::string prepared = nested::precompute(text, db, branch, transaction, temporaries, std::string(), readsRecursive);
        QueryContext queryContext(db);
        const std::string defaultBranch = (transaction != nullptr) ? transaction->snapshot : branch;
        queryContext.parsingContext.defaultBranch = defaultBranch;
        parseQuery(prepared, queryContext);
        auto & parserResult = queryContext.analyzingContext.parserResult;
        if (parserResult.opType != semanticalAnalysis::SQLParserResult::OpType::Select) {
            throw semanticalAnalysis::semantic_sql_error("WITH, UNION and VALUES combine queries");
        }
        const size_t recursiveReferences = prepareRelations(*parserResult.selectStmt, db, defaultBranch, recursiveName);
        if (recursiveReferences == SIZE_MAX) throw semanticalAnalysis::semantic_sql_error("a common table expression has no versions");
        if (recursiveReferences > 1) {
            throw semanticalAnalysis::semantic_sql_error("recursive reference to query \"" + recursiveName + "\" must not appear more than once");
        }
        if (transaction != nullptr) confine(parserResult, *transaction, db);
        return runSelect(queryContext, prepared, db, branch, transaction, temporaries, sink, described, describeOnly);
    }

    /// The plan of a query of a WITH statement (relations as runQuery prepares them), or nullptr if it needs the general
    /// aggregation, reads versions of a temporary table or the relation \p once more than once
    static std::unique_ptr<QueryContext> planQuery(const std::string & text, Database & db, const std::string & branch, const Transaction * transaction,
                                                   TemporaryTables & temporaries, const std::string & once = std::string()) {
        if (nested::isStatement(text)) return nullptr;
        bool readsRecursive = false;
        const std::string prepared = nested::precompute(text, db, branch, transaction, temporaries, once, readsRecursive);
        if (readsRecursive) return nullptr;
        auto context = std::make_unique<QueryContext>(db);
        const std::string defaultBranch = (transaction != nullptr) ? transaction->snapshot : branch;
        context->parsingContext.defaultBranch = defaultBranch;
        parseQuery(prepared, *context);
        auto & parserResult = context->analyzingContext.parserResult;
        if (parserResult.opType != semanticalAnalysis::SQLParserResult::OpType::Select) return nullptr;
        const size_t references = prepareRelations(*parserResult.selectStmt, db, defaultBranch, once);
        if (references == SIZE_MAX || references > 1) return nullptr;
        if (transaction != nullptr) confine(parserResult, *transaction, db);
        provideInternalTables(db, temporaries, parserResult);
        auto analyser = semanticalAnalysis::SemanticAnalyser::getSemanticAnalyser(context->analyzingContext);
        {
            timing::Phase phase(timing::current.analysis);
            analyser->verify();
            analyser->constructTree();
        }
        auto & tree = context->analyzingContext.joinedTree;
        if (tree == nullptr || dynamic_cast<Algebra::Logical::Result *>(tree.get()) == nullptr) return nullptr;
        return context;
    }

    /// \returns Whether a value of type \p type is stored as a value of the column type \p column (see with::columnType)
    static bool storesAs(Sql::SqlType type, Sql::SqlType column) {
        using ID = Sql::SqlType::TypeID;
        if (type.typeID != column.typeID) return false;
        if (type.typeID == ID::NumericID) return type.numericLayout.precision == column.numericLayout.precision;
        if (type.typeID == ID::ArrayID) return storesAs(Sql::getElementTy(type), Sql::getElementTy(column));
        return type.typeID != ID::CharID && type.typeID != ID::VarcharID;
    }

    /// Computes a recursive common table expression (non-recursive query UNION ALL recursive query) in one plan: a Fixpoint
    /// whose loop runs the step until it adds no rows; its rows go to \p target if given, else to \p row. \returns false if the plan cannot compute it
    static bool runFixpoint(const std::string & name, const std::string & initialText, const std::string & stepText,
                            const std::vector<std::pair<std::string, Sql::SqlType>> & columns, Database & db, const std::string & branch,
                            const Transaction * transaction, TemporaryTables & temporaries, const std::function<void(Native::Sql::SqlTuple *)> & row,
                            TableTarget * target) {
        namespace L = Algebra::Logical;
        Table * working;
        {
            ModuleGen moduleGen("TemporaryTable"); // the sizes of the columns take the data layout
            working = &temporaries.create(columns);
        }
        std::optional<ModuleGen> moduleGen;
        moduleGen.emplace("QueryModule");
        std::unique_ptr<QueryContext> initial = planQuery(initialText, db, branch, transaction, temporaries);
        if (initial == nullptr) return false;
        Table * bound = TemporaryTables::find(db, name);
        temporaries.bind(name, working);
        std::unique_ptr<QueryContext> step = planQuery(stepText, db, branch, transaction, temporaries, name);
        temporaries.bind(name, bound);
        if (step == nullptr) return false;
        auto & initialRoot = static_cast<L::Result &>(*initial->analyzingContext.joinedTree);
        auto & stepRoot = static_cast<L::Result &>(*step->analyzingContext.joinedTree);
        if (initialRoot.selection.size() != columns.size() || stepRoot.selection.size() != columns.size()) return false;
        for (size_t c = 0; c < columns.size(); ++c) {
            if (!storesAs(initialRoot.selection[c]->sqlType, columns[c].second) || !storesAs(stepRoot.selection[c]->sqlType, columns[c].second)) return false;
        }

        QueryContext context(db);
        auto owned = std::make_unique<Algebra::Physical::FixpointState>();
        auto & state = *owned;
        context.executionContext.acquireResource(std::move(owned));
        std::vector<iu_p_t> outputs;
        for (auto & [column, type] : columns) {
            state.names.push_back(column);
            state.types.push_back(Sql::toNullableTy(type));
            outputs.push_back(context.analyzingContext.iuFactory.createIU(state.types.back()));
        }
        state.rowSize = getThreadLocalCodeGen().getCurrentModuleGen().getDataLayout().getTypeAllocSize(state.rowType());
        context.workingTables[working] = &state;
        for (auto * term : {initial.get(), step.get()}) {
            auto & ids = term->analyzingContext.branchIds;
            context.analyzingContext.branchIds.insert(ids.begin(), ids.end());
        }
        auto fixpoint = std::make_unique<L::Fixpoint>(initialRoot.takeChild(), stepRoot.takeChild(), initialRoot.selection, stepRoot.selection,
                                                      outputs, *working);
        std::unique_ptr<L::Operator> tree = std::make_unique<L::Result>(std::move(fixpoint), outputs);
        tree->refreshSets();

        context.tableTarget = target;
        // the sink, before the code that calls it is generated
        std::exception_ptr failure;
        context.tupleSink = [&](Native::Sql::SqlTuple * tuple) {
            if (failure) return;
            try {
                row(tuple);
            } catch (...) {
                failure = std::current_exception();
            }
        };
        auto queryFunc = compileQuery("WITH RECURSIVE " + name, tree, context);
        QueryContext::constructBranchLineages(context.analyzingContext.branchIds, context);
        std::vector<llvm::GenericValue> args(2);
        args[0].IntVal = llvm::APInt(64, 5);
        args[1].PointerVal = (void *) &context;
        QueryExecutor::executeFunction(queryFunc, args, (void *) &printFunction, true);
        if (failure) std::rethrow_exception(failure);
        if (target != nullptr) target->flush();
        return true;
    }

    /// WITH [ RECURSIVE ], UNION, INTERSECT and EXCEPT [ ALL ], and VALUES. Each common table expression
    /// is computed into a temporary table before the queries that follow read it. A recursive one (as in
    /// PostgreSQL: non-recursive query UNION [ ALL ] a SELECT that reads it) first computes the
    /// non-recursive query; then the SELECT reads the rows the last step added (the working table), until
    /// a step adds none. UNION without ALL adds no row twice.
    static StatementResult executeSetStatement(with::WithStatement & statement, Database & db, const std::string & branch,
                                               const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                               const std::function<void(const StatementResult &)> & described,
                                               const Transaction * transaction) {
        using semanticalAnalysis::semantic_sql_error;
        using with::SetQuery;
        using with::Row;
        explain::requireAnalyze("WITH, VALUES and set operations");
        const std::string defaultBranch = (transaction != nullptr) ? transaction->snapshot : branch;
        std::function<void(SetQuery &, std::vector<SetQuery *> &)> terms = [&](SetQuery & query, std::vector<SetQuery *> & out) {
            if (query.isTerm()) {
                out.push_back(&query);
            } else {
                terms(*query.left, out);
                terms(*query.right, out);
            }
        };
        auto termsOf = [&](SetQuery & query) {
            std::vector<SetQuery *> out;
            terms(query, out);
            return out;
        };
        auto reads = [&](SetQuery & query, const std::string & name) {
            for (SetQuery * term : termsOf(query)) if (term->relations.count(name) > 0) return true;
            return false;
        };

        // the relations of all queries, latched for the whole statement
        semanticalAnalysis::SQLParserResult relations;
        relations.opType = semanticalAnalysis::SQLParserResult::OpType::Select;
        relations.selectStmt = new semanticalAnalysis::SelectStatement();
        // the relations of a query, also of its subqueries in FROM
        std::function<void(const std::string &, SetQuery &)> collectQuery = [&](const std::string & text, SetQuery & term) {
            if (nested::isStatement(text) || nested::present(text)) {
                // a statement of its own, or a query with subqueries computed before it: the tables after FROM and JOIN
                for (auto & name : nested::relationsOf(text)) {
                    term.relations.insert(name);
                    if (!db.hasTable(name)) continue;
                    semanticalAnalysis::Relation relation;
                    relation.name = name;
                    relation.version = defaultBranch;
                    relations.selectStmt->relations.push_back(relation);
                }
                return;
            }
            std::vector<derived::Subquery> subqueries;
            const std::string rewritten = derived::rewrite(text, subqueries);
            QueryContext context(db);
            context.parsingContext.defaultBranch = defaultBranch;
            {
                timing::Phase phase(timing::current.parsing);
                tardisParser::SQLParser::parseStatement(context.parsingContext, rewritten + ";");
            }
            QueryContext::convertToParserResult(context.analyzingContext.parserResult, context.parsingContext);
            auto & parsed = context.analyzingContext.parserResult;
            if (parsed.opType != semanticalAnalysis::SQLParserResult::OpType::Select) {
                throw semantic_sql_error("WITH, UNION, INTERSECT, EXCEPT and VALUES combine queries");
            }
            for (auto & relation : parsed.selectStmt->relations) {
                if (relation.name.compare(0, derived::prefix.size(), derived::prefix) == 0) continue;
                term.relations.insert(relation.name);
                if (!sqlExpressions::isInternalTable(relation.name)) relations.selectStmt->relations.push_back(relation);
            }
            for (auto & subquery : subqueries) collectQuery(subquery.text, term);
        };
        auto collect = [&](SetQuery & query) {
            for (SetQuery * term : termsOf(query)) collectQuery(term->term, *term);
        };
        for (auto & cte : statement.ctes) collect(*cte.body);
        collect(*statement.query);
        StatementLatches latches(db, relations, transaction);
        std::set<branch_id_t> branches;
        for (auto & relation : relations.selectStmt->relations) {
            auto add = [&](const std::string & version) {
                auto it = db._branchMapping.find(version);
                if (it != db._branchMapping.end()) branches.insert(it->second);
            };
            if (relation.versionScope == "all" || relation.versionScope == "descendants" || relation.versionScope == "leaves") {
                for (auto & [id, b] : db._branches) branches.insert(id);
            }
            add(relation.version);
            for (auto & version : relation.versionSet) add(version);
        }
        latches.latchReadBranches(db, branches);

        TemporaryTables temporaries(db);
        QueryContext insertContext(db);
        insertContext.executionContext.branchId = master_branch_id;
        // the names (of the first SELECT) and the types (of all) of the columns, before any query runs
        auto describe = [&](SetQuery & query, std::vector<std::string> & names) {
            std::vector<Sql::SqlType> types;
            bool first = true;
            for (SetQuery * term : termsOf(query)) {
                auto d = runQuery(term->term, db, branch, transaction, temporaries, nullptr, nullptr, std::string(), true);
                if (first) {
                    names = d.columnNames;
                    for (auto & type : d.columnTypes) types.push_back(with::columnType(type));
                    first = false;
                } else if (d.columnTypes.size() != types.size()) {
                    throw semantic_sql_error("each query of a set operation has the same number of columns");
                } else {
                    for (size_t c = 0; c < types.size(); ++c) types[c] = with::unifyTypes(types[c], d.columnTypes[c], c);
                }
            }
            return types;
        };
        // the rows of a query in the types, with the keys that tell duplicates apart if \p keyed or a set operation needs them
        std::function<std::vector<Row>(SetQuery &, const std::vector<Sql::SqlType> &, bool)> evaluate =
                [&](SetQuery & query, const std::vector<Sql::SqlType> & types, bool keyed) {
            if (!query.isTerm()) {
                const bool compares = keyed || query.op != "union" || !query.all;
                auto left = evaluate(*query.left, types, compares);
                auto right = evaluate(*query.right, types, compares);
                return with::combineRows(query.op, query.all, std::move(left), std::move(right));
            }
            std::vector<Row> rows;
            runQuery(query.term, db, branch, transaction, temporaries, [&](Native::Sql::SqlTuple * tuple) {
                Row row;
                row.values = with::convertRow(*tuple, types, row.key, keyed);
                rows.push_back(std::move(row));
            }, nullptr);
            return rows;
        };

        std::set<std::string> defined;
        for (auto & cte : statement.ctes) {
            if (!defined.insert(cte.name).second) throw semantic_sql_error("WITH query name \"" + cte.name + "\" specified more than once");
            SetQuery & body = *cte.body;
            SetQuery * nonRecursive = &body;
            SetQuery * recursive = nullptr;
            if (statement.recursive && reads(body, cte.name)) {
                if (body.op != "union" || !body.right->isTerm() || !reads(*body.right, cte.name) || reads(*body.left, cte.name)) {
                    throw semantic_sql_error("recursive query \"" + cte.name + "\" does not have the form non-recursive-term UNION [ALL] recursive-term");
                }
                nonRecursive = body.left.get();
                recursive = body.right.get();
            }

            // the columns, of the non-recursive query
            std::vector<std::string> names;
            const std::vector<Sql::SqlType> types = describe(*nonRecursive, names);
            if (!cte.columns.empty()) {
                if (cte.columns.size() != types.size()) {
                    throw semantic_sql_error("WITH query \"" + cte.name + "\" has " + std::to_string(types.size()) +
                                             " columns available but " + std::to_string(cte.columns.size()) + " columns specified");
                }
                names = cte.columns;
            }
            std::vector<std::pair<std::string, Sql::SqlType>> columns;
            std::set<std::string> unique;
            for (size_t c = 0; c < types.size(); ++c) {
                if (!unique.insert(names[c]).second) {
                    throw semantic_sql_error("column name \"" + names[c] + "\" of WITH query \"" + cte.name +
                                             "\" appears more than once; name the columns: " + cte.name + " ( ... )");
                }
                columns.emplace_back(names[c], types[c]);
            }
            // the recursive query gives the same types, as in PostgreSQL
            auto describeRecursive = [&](const StatementResult & d) {
                if (d.columnTypes.size() != types.size()) throw semantic_sql_error("each query of a set operation has the same number of columns");
                for (size_t c = 0; c < types.size(); ++c) {
                    if (!Sql::equals(with::unifyTypes(types[c], d.columnTypes[c], c), types[c], Sql::SqlTypeEqualsMode::Full)) {
                        throw semantic_sql_error("recursive query \"" + cte.name + "\" column " + std::to_string(c + 1) + " has type " +
                                                 Sql::getName(types[c]) + " in non-recursive term but type " +
                                                 Sql::getName(with::columnType(d.columnTypes[c])) + " overall");
                    }
                }
            };

            Table * result = nullptr; // all rows
            Table * next = nullptr;   // the rows of the current step, which the next one reads
            {
                ModuleGen moduleGen("TemporaryTable"); // the sizes of the columns take the data layout
                result = &temporaries.create(columns);
                if (recursive != nullptr) next = &temporaries.create(columns);
            }
            // UNION without ALL: no row twice, neither in a step nor among the steps
            const bool removeDuplicates = recursive != nullptr && !body.all;
            std::unordered_set<std::string> seen;
            // rows of columns of fixed size go from the generated code into the tables; seen then holds their bytes
            const bool direct = TableTarget::supports(types);
            uint64_t added = 0;
            auto insert = [&](Row & row) {
                if (removeDuplicates && !seen.insert(row.key).second) return;
                Native::Sql::SqlTuple tuple(std::move(row.values));
                insert_tuple(tuple, *result, insertContext);
                if (next != nullptr) insert_tuple(tuple, *next, insertContext);
                ++added;
            };
            // UNION ALL in one plan, whose loop runs the steps; else the steps are queries of their own
            bool compiled = false;
            if (recursive != nullptr && body.all && nonRecursive->isTerm()) {
                std::optional<TableTarget> target;
                if (direct) target.emplace(std::vector<Table *>{result}, types, master_branch_id, nullptr);
                compiled = runFixpoint(cte.name, nonRecursive->term, recursive->term, columns, db, branch, transaction, temporaries,
                                       [&](Native::Sql::SqlTuple * tuple) {
                    Row row;
                    row.values = with::convertRow(*tuple, types, row.key, false);
                    Native::Sql::SqlTuple stored(std::move(row.values));
                    insert_tuple(stored, *result, insertContext);
                }, target ? &*target : nullptr);
            }
            std::vector<SetQuery *> unionParts;
            const bool distinct = !nonRecursive->isTerm() && !nonRecursive->all;
            if (compiled) {
                temporaries.release(next);
                next = nullptr;
                recursive = nullptr;
            } else if (direct && with::unionTerms(*nonRecursive, unionParts, distinct)) {
                std::vector<Table *> tables{result};
                if (next != nullptr) tables.push_back(next);
                TableTarget target(tables, types, master_branch_id, removeDuplicates || distinct ? &seen : nullptr);
                for (SetQuery * part : unionParts) {
                    runQuery(part->term, db, branch, transaction, temporaries, with::TargetSink{&target}, nullptr);
                    target.flush();
                }
            } else {
                for (auto & row : evaluate(*nonRecursive, types, removeDuplicates)) insert(row);
            }
            if (recursive != nullptr) {
                do {
                    Table * working = next;
                    {
                        ModuleGen moduleGen("TemporaryTable");
                        next = &temporaries.create(columns);
                    }
                    temporaries.bind(cte.name, working);
                    added = 0;
                    if (direct) {
                        TableTarget target({result, next}, types, master_branch_id, removeDuplicates ? &seen : nullptr);
                        runQuery(recursive->term, db, branch, transaction, temporaries, with::TargetSink{&target}, describeRecursive, cte.name);
                        added = target.flush();
                    } else {
                        runQuery(recursive->term, db, branch, transaction, temporaries, [&](Native::Sql::SqlTuple * tuple) {
                            Row row;
                            row.values = with::convertRow(*tuple, types, row.key, removeDuplicates);
                            insert(row);
                        }, describeRecursive, cte.name);
                    }
                    temporaries.bind(cte.name, nullptr);
                    temporaries.release(working);
                } while (added > 0);
                temporaries.release(next);
                next = nullptr;
            }
            temporaries.bind(cte.name, result);
        }

        SetQuery & query = *statement.query;
        if (query.isTerm()) {
            return runQuery(query.term, db, branch, transaction, temporaries, sink, described);
        }
        // the rows of a set operation, in the types of all its queries
        StatementResult result;
        result.tag = "SELECT";
        result.returnsRows = true;
        result.columnTypes = describe(query, result.columnNames);
        if (described) described(result);
        for (auto & row : evaluate(query, result.columnTypes, false)) {
            Native::Sql::SqlTuple tuple(std::move(row.values));
            ++result.rows;
            sink(&tuple);
        }
        return result;
    }

    /// \returns The query without the semicolons and spaces at its end
    static std::string withoutEnd(std::string query) {
        while (!query.empty() && (query.back() == ';' || std::isspace(static_cast<unsigned char>(query.back())))) query.pop_back();
        return query;
    }

    namespace followUps {
        /// the follow-ups of the statement of the current thread (see AnalyzingContext::followUps)
        struct Pending {
            Database * db = nullptr;
            std::vector<std::string> statements;
            std::string materialization;
            std::function<void()> undo, done;
        };
        thread_local std::optional<Pending> pending;
    }

    static StatementResult executeStatement(const std::string & query, Database & db, const std::string & branch,
                                            const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                            const std::function<void(const StatementResult &)> & described,
                                            const Transaction * transaction) {
        QueryContext queryContext(db);
        queryContext.tupleSink = sink;
        ModuleGen moduleGen("QueryModule");

        queryContext.parsingContext.defaultBranch = (transaction != nullptr) ? transaction->snapshot : branch;
        {
            timing::Phase phase(timing::current.parsing);
            tardisParser::SQLParser::parseStatement(queryContext.parsingContext, query);
            QueryContext::convertToParserResult(queryContext.analyzingContext.parserResult, queryContext.parsingContext);
        }
        if (explain::active != nullptr) {
            // the other statements run in their analysis, which EXPLAIN must not do
            using OpType = semanticalAnalysis::SQLParserResult::OpType;
            const auto op = queryContext.analyzingContext.parserResult.opType;
            if (op != OpType::Select && op != OpType::Insert && op != OpType::Update && op != OpType::Delete) {
                throw semanticalAnalysis::semantic_sql_error("EXPLAIN takes SELECT, INSERT, UPDATE, DELETE, WITH, VALUES and set operations");
            }
        }
        StatementLatches latches(db, queryContext.analyzingContext.parserResult, transaction);
        std::optional<TemporaryTables> temporaries; // under the latches: no branch is created meanwhile
        if (std::map<std::string, size_t> internal; queryContext.analyzingContext.parserResult.opType == semanticalAnalysis::SQLParserResult::OpType::Select &&
            (internalTables(*queryContext.analyzingContext.parserResult.selectStmt, internal), !internal.empty())) {
            temporaries.emplace(db);
            provideInternalTables(db, *temporaries, queryContext.analyzingContext.parserResult);
        }

        auto & parserResult = queryContext.analyzingContext.parserResult;
        StatementResult result;
        result.tag = statementTag(parserResult.opType);
        std::unique_ptr<semanticalAnalysis::SemanticAnalyser> analyser = semanticalAnalysis::SemanticAnalyser::getSemanticAnalyser(queryContext.analyzingContext);
        {
            timing::Phase phase(timing::current.analysis);
            analyser->verify();
            analyser->constructTree();
        }
        auto & queryTree = queryContext.analyzingContext.joinedTree;
        if (queryTree == nullptr) {
            result.rows = queryContext.analyzingContext.changedTuples;
            result.notice = queryContext.analyzingContext.notice;
            auto & context = queryContext.analyzingContext;
            if (!context.followUps.empty()) {
                followUps::pending = followUps::Pending{&db, std::move(context.followUps), std::move(context.materialization),
                                                        std::move(context.undo), std::move(context.done)};
            }
            return result;
        }
        latches.latchReadBranches(db, queryContext.analyzingContext.branchIds);

        // the columns of the result, named as in the select list (aggregates by their function)
        if (auto * root = dynamic_cast<Algebra::Logical::Result *>(queryTree->getRoot())) {
            describeResult(*root, parserResult, result);
        }
        // COPY ... TO writes the tuples into its file: the client receives only their number
        auto & copyWriter = queryContext.analyzingContext.copyWriter;
        if (copyWriter) {
            result.returnsRows = false;
            result.columnNames.clear();
            result.columnTypes.clear();
        }

        if (described) described(result);

        if (explain::verbose()) explain::resultColumns = result.columnNames;
        auto queryFunc = compileQuery(query, queryTree, queryContext);
        if (queryFunc == nullptr) return result;
        if (explain::active != nullptr && !explain::active->analyze) return result; // EXPLAIN: the plan only
        QueryContext::constructBranchLineages(queryContext.analyzingContext.branchIds, queryContext);

        std::vector<llvm::GenericValue> args(2);
        args[0].IntVal = llvm::APInt(64, 5);
        args[1].PointerVal = (void *) &queryContext;
        uint64_t rows = 0;
        std::exception_ptr failure;
        const bool counting = result.returnsRows || copyWriter;
        std::function<void(Native::Sql::SqlTuple *)> target = sink;
        if (copyWriter) target = [&copyWriter](Native::Sql::SqlTuple * tuple) { copyWriter->write(*tuple); };
        if (counting) {
            // count the tuples on their way to the sink; an exception of the sink must not leave the result
            // latch of a parallel scan, so the first one ends the statement after the scan
            queryContext.tupleSink = [&rows, &target, &failure](Native::Sql::SqlTuple * tuple) {
                if (failure) return;
                try {
                    ++rows;
                    target(tuple);
                } catch (...) {
                    failure = std::current_exception();
                }
            };
        }
        QueryExecutor::executeFunction(queryFunc, args, (void *) &printFunction);
        if (failure) std::rethrow_exception(failure);
        if (copyWriter) copyWriter->finish();
        result.rows = counting ? rows : queryContext.executionContext.affectedRows;
        return result;
    }

    /// ORDER BY of a query (SELECT, WITH, VALUES, set operations): the statement runs without it, and its
    /// rows are sorted before they reach the sink. A key is a position in the select list, the name of a
    /// column of the result, or (of a single SELECT) any expression, which the statement computes as a
    /// hidden column at the end of its select list; ASC or DESC, NULLS FIRST or LAST (NULLs are greater than
    /// all values by default, as in PostgreSQL). Strings sort by their bytes (collation C).
    namespace order {

    using with::Lexeme;

    struct Key {
        size_t position = 0;  // 1 ... the columns of the result; 0 for a name or a hidden column
        std::string name;     // a column of the result by its name
        size_t hidden = SIZE_MAX; // the hidden column (counted from the first)
        bool descending = false;
        bool nullsFirst = false;
        size_t column = 0;    // resolved: of the rows
    };

    struct OrderBy {
        std::string query;    // without ORDER BY, with the hidden columns
        std::vector<Key> keys;
        size_t hidden = 0;    // the hidden columns at the end of each row
    };

    /// \returns Whether the lexemes are one name (a word, in lower case, or a quoted identifier)
    static bool isName(const std::vector<Lexeme> & lexemes) {
        return lexemes.size() == 1 && (lexemes[0].kind == Lexeme::Word || lexemes[0].kind == Lexeme::Quoted);
    }

    /// \returns Whether \p sql is a query with ORDER BY; then \p order
    static bool parse(const std::string & sql, OrderBy & order) {
        size_t first = sql.find_first_not_of(" \t\r\n(");
        if (first == std::string::npos) return false;
        std::string head;
        for (size_t i = first; i < sql.size() && std::isalpha(static_cast<unsigned char>(sql[i])); ++i) {
            head += static_cast<char>(std::tolower(static_cast<unsigned char>(sql[i])));
        }
        if (head != "select" && head != "with" && head != "values") return false;
        {
            std::string lower;
            std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
            if (lower.find("order") == std::string::npos) return false;
        }
        auto lexemes = with::lex(sql);
        while (!lexemes.empty() && lexemes.back().kind == Lexeme::Semicolon) lexemes.pop_back();
        const size_t n = lexemes.size();

        // the ORDER BY outside parentheses, and what the query is
        size_t orderAt = SIZE_MAX, lastSelect = SIZE_MAX, depth = 0;
        bool setQuery = false;
        for (size_t i = 0; i < n; ++i) {
            const Lexeme & l = lexemes[i];
            if (l.kind == Lexeme::Open) { ++depth; continue; }
            if (l.kind == Lexeme::Close) { if (depth > 0) --depth; continue; }
            if (depth > 0 || l.kind != Lexeme::Word) continue;
            if (with::isWord(lexemes, i, "order") && with::isWord(lexemes, i + 1, "by")) {
                if (orderAt != SIZE_MAX) throw with::syntaxError("a query has one ORDER BY");
                orderAt = i;
            } else if (orderAt == SIZE_MAX) {
                if (l.word == "select") lastSelect = i;
                else if (with::isSetOperator(l)) setQuery = true;
            }
        }
        if (orderAt == SIZE_MAX) return false;
        if (orderAt + 2 >= n) throw with::syntaxError("Expected the keys of ORDER BY");
        // a query in parentheses before ORDER BY ( (SELECT ...) ORDER BY 1 ) is one of a set query
        if (lexemes[0].kind == Lexeme::Open) setQuery = true;
        const bool single = !setQuery && lastSelect != SIZE_MAX; // VALUES without SELECT is a set query

        // the aliases of the select list of a single SELECT: a name that is one of them is the result's column
        std::set<std::string> aliases;
        bool star = false;        // SELECT *, which takes no further columns: names are of the result
        size_t listEnd = orderAt; // the end of the select list
        if (single) {
            depth = 0;
            for (size_t i = lastSelect + 1; i < orderAt; ++i) {
                if (lexemes[i].kind == Lexeme::Open) ++depth;
                else if (lexemes[i].kind == Lexeme::Close) --depth;
                else if (depth == 0 && (with::isWord(lexemes, i, "from") || with::isWord(lexemes, i, "where") ||
                                        with::isWord(lexemes, i, "group") || with::isWord(lexemes, i, "having"))) {
                    listEnd = i;
                    break;
                }
            }
            for (size_t i = lastSelect + 1; i < listEnd; ++i) {
                if (lexemes[i].kind == Lexeme::Other && sql[lexemes[i].begin] == '*' &&
                    (i == lastSelect + 1 || lexemes[i - 1].kind == Lexeme::Comma || (i == lastSelect + 2 && with::isWord(lexemes, i - 1, "distinct")))) star = true;
            }
            depth = 0;
            for (size_t i = lastSelect + 1; i < listEnd; ++i) {
                if (lexemes[i].kind == Lexeme::Open) ++depth;
                else if (lexemes[i].kind == Lexeme::Close) --depth;
                const bool itemEnd = depth == 0 && (i + 1 == listEnd || lexemes[i + 1].kind == Lexeme::Comma);
                if (!itemEnd || i == lastSelect + 1 || with::isWord(lexemes, i, "end")) continue; // CASE ... END has no alias
                const Lexeme & last = lexemes[i], & before = lexemes[i - 1];
                if (last.kind != Lexeme::Word && last.kind != Lexeme::Quoted) continue;
                // expr AS name, or expr name after a word, a parenthesis or a quoted name (not a.b)
                if (with::isWord(lexemes, i - 1, "as") || (before.kind == Lexeme::Word && before.word != "select" &&
                    before.word != "distinct") || before.kind == Lexeme::Close || before.kind == Lexeme::Quoted ||
                    before.kind == Lexeme::String) {
                    aliases.insert(last.word);
                }
            }
        }

        // SELECT DISTINCT: the keys are items of the select list, by their texts without qualifiers and aliases
        const bool distinct = single && with::isWord(lexemes, lastSelect + 1, "distinct");
        auto normalised = [](const std::string & text, bool item) {
            auto words = with::lex(text);
            const size_t m = words.size();
            if (item && m > 2 && with::isWord(words, m - 2, "as")) words.resize(m - 2);
            std::string out;
            for (size_t i = 0; i < words.size(); ++i) {
                const bool name = words[i].kind == Lexeme::Word || words[i].kind == Lexeme::Quoted;
                if (name && i + 1 < words.size() && words[i + 1].kind == Lexeme::Other && text[words[i + 1].begin] == '.') { ++i; continue; }
                out += name ? words[i].word : text.substr(words[i].begin, words[i].end - words[i].begin);
                out += ' ';
            }
            return out;
        };
        std::vector<std::string> distinctItems;
        if (distinct && !star && lastSelect + 2 < listEnd) {
            for (auto & item : with::splitItems(sql, lexemes, lastSelect + 2, listEnd)) distinctItems.push_back(normalised(item, true));
        }

        std::string hiddenColumns;
        for (const std::string & item : with::splitItems(sql, lexemes, orderAt + 2, n)) {
            auto keyLexemes = with::lex(item);
            Key key;
            size_t end = keyLexemes.size();
            // [ ASC | DESC ] [ NULLS { FIRST | LAST } ]
            bool nullsGiven = false;
            if (end >= 2 && with::isWord(keyLexemes, end - 2, "nulls") &&
                (with::isWord(keyLexemes, end - 1, "first") || with::isWord(keyLexemes, end - 1, "last"))) {
                key.nullsFirst = keyLexemes[end - 1].word == "first";
                nullsGiven = true;
                end -= 2;
            }
            if (end >= 1 && (with::isWord(keyLexemes, end - 1, "asc") || with::isWord(keyLexemes, end - 1, "desc"))) {
                key.descending = keyLexemes[end - 1].word == "desc";
                --end;
            }
            if (!nullsGiven) key.nullsFirst = key.descending;
            if (end == 0) throw with::syntaxError("Expected an expression in ORDER BY");
            keyLexemes.resize(end);
            const std::string expression = item.substr(0, keyLexemes.back().end);
            if (std::all_of(expression.begin(), expression.end(), ::isdigit)) {
                key.position = std::stoul(expression);
                if (key.position == 0) throw semanticalAnalysis::semantic_sql_error("ORDER BY position 0 is not in select list");
            } else if (isName(keyLexemes) && (!single || star || aliases.count(keyLexemes[0].word) > 0)) {
                key.name = keyLexemes[0].word; // a column of the result
            } else if (single && star) {
                throw semanticalAnalysis::semantic_sql_error("ORDER BY of SELECT * takes the positions or names of the result's columns, not '" + expression + "'");
            } else if (distinct) {
                const auto found = std::find(distinctItems.begin(), distinctItems.end(), normalised(expression, false));
                if (found == distinctItems.end()) throw semanticalAnalysis::semantic_sql_error("for SELECT DISTINCT, ORDER BY expressions must appear in select list");
                key.position = found - distinctItems.begin() + 1;
            } else if (single) {
                key.hidden = order.hidden++;
                hiddenColumns += ", " + expression;
            } else {
                throw semanticalAnalysis::semantic_sql_error("ORDER BY of UNION, INTERSECT, EXCEPT or VALUES takes the positions or names of the result's columns, not '" + expression + "'");
            }
            order.keys.push_back(std::move(key));
        }

        // the hidden columns after the last item of the select list
        const size_t queryEnd = lexemes[orderAt - 1].end;
        if (listEnd < orderAt) {
            order.query = sql.substr(0, lexemes[listEnd - 1].end) + hiddenColumns + " " +
                          sql.substr(lexemes[listEnd].begin, queryEnd - lexemes[listEnd].begin);
        } else {
            order.query = sql.substr(0, queryEnd) + hiddenColumns;
        }
        order.query += ";";
        return true;
    }

    /// A copy of a value of a tuple of the sink, which stays valid after the query; a varchar or char points
    /// to its characters, which \p strings keeps
    static Native::Sql::value_op_t copy(const Native::Sql::Value & value, std::deque<std::string> & strings) {
        if (Native::Sql::isNullable(value) && static_cast<const Native::Sql::NullableValue &>(value).isNull()) {
            return Native::Sql::NullableValue::getNull(value.type);
        }
        const Native::Sql::Value & plain = Native::Sql::getAssociatedValue(value);
        strings.push_back(Native::Sql::toString(plain));
        return Native::Sql::toColumnValue(Native::Sql::Value::castString(strings.back(), plain.type), value.type);
    }

    } // end namespace order

    static StatementResult executeAny(const std::string & query, Database & db, const std::string & branch,
                                      const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                      const std::function<void(const StatementResult &)> & described,
                                      const Transaction * transaction);

    /// Subqueries that a query computes before it is planned: uncorrelated scalar subqueries as constants, and subqueries in
    /// FROM that a plan cannot hold (WITH, VALUES, set operations, ORDER BY, LIMIT, OFFSET) as temporary tables
    namespace nested {

    using with::Lexeme;

    /// \returns Whether the query is more than a SELECT of one plan: WITH, VALUES, parentheses, or outside them a set operation, ORDER BY, LIMIT or OFFSET
    static bool isStatement(const std::string & sql) {
        auto lexemes = with::lex(sql);
        while (!lexemes.empty() && lexemes.back().kind == Lexeme::Semicolon) lexemes.pop_back();
        if (lexemes.empty()) return false;
        if (with::isWord(lexemes, 0, "with") || with::isWord(lexemes, 0, "values") || lexemes[0].kind == Lexeme::Open) return true;
        size_t depth = 0;
        for (size_t i = 0; i < lexemes.size(); ++i) {
            if (lexemes[i].kind == Lexeme::Open) { ++depth; continue; }
            if (lexemes[i].kind == Lexeme::Close) { if (depth > 0) --depth; continue; }
            if (depth > 0) continue;
            if (with::isSetOperator(lexemes[i]) || (with::isWord(lexemes, i, "order") && with::isWord(lexemes, i + 1, "by")) ||
                with::isWord(lexemes, i, "limit") || with::isWord(lexemes, i, "offset")) return true;
        }
        return false;
    }

    struct Subquery {
        size_t open, close;           // the parentheses, around those of the query in ((SELECT ...))
        bool from;                    // an item of FROM, else a value
        size_t innerOpen, innerClose; // the parentheses of the query
    };

    /// \returns The outermost subqueries in parentheses, in FROM or as values (not those of IN, EXISTS, ANY, ALL or TABLE)
    static std::vector<Subquery> find(const std::vector<Lexeme> & lexemes) {
        std::vector<bool> from{false};   // per depth: in a FROM clause
        std::vector<bool> wrapper{false}; // per depth: parentheses around an item of FROM, as ((SELECT ...))
        std::vector<Subquery> out;
        const size_t n = lexemes.size();
        auto clauseWord = [&](size_t i) {
            for (const char * w : {"where", "group", "having", "order", "limit", "offset", "union", "intersect", "except", "window", "on", "select"}) {
                if (with::isWord(lexemes, i, w)) return true;
            }
            return false;
        };
        for (size_t i = 0; i < n; ++i) {
            const Lexeme & l = lexemes[i];
            if (l.kind == Lexeme::Open) {
                const bool query = with::isWord(lexemes, i + 1, "select") || with::isWord(lexemes, i + 1, "with") || with::isWord(lexemes, i + 1, "values");
                bool excluded = false, item = false;
                if (i > 0) {
                    for (const char * w : {"in", "exists", "any", "all", "some", "as", "table", "union", "intersect", "except"}) excluded |= with::isWord(lexemes, i - 1, w);
                    excluded |= with::isWord(lexemes, i - 1, "lateral") && with::isWord(lexemes, i + 1, "values"); // of the parser, over the relations before it
                    item = with::isWord(lexemes, i - 1, "from") || with::isWord(lexemes, i - 1, "join") || with::isWord(lexemes, i - 1, "lateral") ||
                           (lexemes[i - 1].kind == Lexeme::Comma && from.back()) || (lexemes[i - 1].kind == Lexeme::Open && wrapper.back());
                }
                if (query && !excluded) {
                    const size_t close = with::matching(lexemes, i, n);
                    const bool wrapped = item && i > 0 && lexemes[i - 1].kind == Lexeme::Open && wrapper.back();
                    if (wrapped && with::matching(lexemes, i - 1, n) == close + 1) {
                        // the parentheses around it go with it
                        out.push_back({i - 1, close + 1, true, i, close});
                        i = close + 1;
                        from.pop_back();
                        wrapper.pop_back();
                        continue;
                    }
                    out.push_back({i, close, item, i, close});
                    i = close;
                    continue;
                }
                from.push_back(false);
                wrapper.push_back(item);
                continue;
            }
            if (l.kind == Lexeme::Close) {
                if (from.size() > 1) from.pop_back();
                if (wrapper.size() > 1) wrapper.pop_back();
                continue;
            }
            if (with::isWord(lexemes, i, "from")) from.back() = true;
            else if (clauseWord(i)) from.back() = false;
        }
        return out;
    }

    /// \returns Whether the query has subqueries to compute before it
    static bool present(const std::string & sql) {
        std::string lower;
        std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
        const size_t first = lower.find("select");
        if (first == std::string::npos || (lower.find("select", first + 6) == std::string::npos && lower.find("values") == std::string::npos)) return false;
        const auto lexemes = with::lex(sql);
        for (auto & s : find(lexemes)) {
            if (!s.from || s.open != s.innerOpen) return true;
            const std::string inner = sql.substr(lexemes[s.open + 1].begin, lexemes[s.close - 1].end - lexemes[s.open + 1].begin);
            if (isStatement(inner) || present(inner)) return true;
        }
        return false;
    }

    /// \returns The names after FROM, JOIN and the commas of FROM, at any depth (the tables a statement may read)
    static std::vector<std::string> relationsOf(const std::string & sql) {
        const auto lexemes = with::lex(sql);
        std::vector<std::string> names;
        std::vector<bool> from{false};
        for (size_t i = 0; i < lexemes.size(); ++i) {
            const Lexeme & l = lexemes[i];
            if (l.kind == Lexeme::Open) { from.push_back(false); continue; }
            if (l.kind == Lexeme::Close) { if (from.size() > 1) from.pop_back(); continue; }
            const bool after = i > 0 && (with::isWord(lexemes, i - 1, "from") || with::isWord(lexemes, i - 1, "join") ||
                                         (lexemes[i - 1].kind == Lexeme::Comma && from.back()));
            if (after && (l.kind == Lexeme::Word || l.kind == Lexeme::Quoted) && !(i + 1 < lexemes.size() && lexemes[i + 1].kind == Lexeme::Open)) {
                names.push_back(l.word);
            }
            if (with::isWord(lexemes, i, "from")) from.back() = true;
            else if (with::isWord(lexemes, i, "where") || with::isWord(lexemes, i, "group") || with::isWord(lexemes, i, "having") ||
                     with::isWord(lexemes, i, "order") || with::isWord(lexemes, i, "limit") || with::isWord(lexemes, i, "on") || with::isWord(lexemes, i, "select")) {
                from.back() = false;
            }
        }
        return names;
    }

    /// \returns The type as SQL writes it
    static std::string typeName(Sql::SqlType type) {
        using ID = Sql::SqlType::TypeID;
        switch (type.typeID) {
            case ID::BoolID: return "boolean";
            case ID::IntegerID: return "integer";
            case ID::LongIntegerID: return "bigint";
            case ID::NumericID: return "numeric(" + std::to_string(type.numericLayout.length) + "," + std::to_string(type.numericLayout.precision) + ")";
            case ID::DoubleID: return "double precision";
            case ID::VarcharID: return "varchar(" + std::to_string(type.length) + ")";
            case ID::CharID: return "char(" + std::to_string(type.length) + ")";
            case ID::DateID: return "date";
            case ID::TimestampID: return "timestamp";
            case ID::ArrayID: return typeName(Sql::getElementTy(type)) + "[]";
            case ID::LambdaID: return Sql::Casts::typeName(type);
            default: return "text";
        }
    }

    /// The rows of a statement, as values that own their strings
    struct Rows {
        StatementResult result;
        std::vector<std::vector<Native::Sql::value_op_t>> rows;
        std::deque<std::string> strings;
    };

    static Rows run(const std::string & sql, Database & db, const std::string & branch, const Transaction * transaction) {
        Rows out;
        out.result = executeAny(sql + ";", db, branch, [&](Native::Sql::SqlTuple * tuple) {
            std::vector<Native::Sql::value_op_t> row;
            for (auto & value : tuple->values) row.push_back(order::copy(*value, out.strings));
            out.rows.push_back(std::move(row));
        }, nullptr, transaction);
        if (!out.result.returnsRows) throw semanticalAnalysis::semantic_sql_error("a subquery is a query");
        return out;
    }

    /// \returns The value of a scalar subquery as a constant of its type (NULL without rows)
    static std::string constant(const std::string & sql, Database & db, const std::string & branch, const Transaction * transaction) {
        Rows rows = run(sql, db, branch, transaction);
        if (rows.result.columnTypes.size() != 1) throw semanticalAnalysis::semantic_sql_error("subquery must return only one column");
        if (rows.rows.size() > 1) throw semanticalAnalysis::semantic_sql_error("more than one row returned by a subquery used as an expression");
        const std::string type = typeName(Sql::toNotNullableTy(rows.result.columnTypes[0]));
        if (rows.rows.empty()) return "CAST(NULL AS " + type + ")";
        const Native::Sql::Value & value = *rows.rows[0][0];
        if (Native::Sql::isNullable(value) && static_cast<const Native::Sql::NullableValue &>(value).isNull()) return "CAST(NULL AS " + type + ")";
        std::string quoted = "'";
        for (char c : Native::Sql::toString(Native::Sql::getAssociatedValue(value))) quoted += c == '\'' ? std::string("''") : std::string(1, c);
        return "CAST(" + quoted + "' AS " + type + ")";
    }

    /// \returns The name of a temporary table of the rows of a subquery in FROM
    static std::string materialize(const std::string & sql, Database & db, const std::string & branch, const Transaction * transaction,
                                   TemporaryTables & temporaries) {
        static std::atomic<uint64_t> counter{0};
        Rows rows = run(sql, db, branch, transaction);
        std::vector<Sql::SqlType> types;
        std::vector<std::pair<std::string, Sql::SqlType>> columns;
        for (size_t c = 0; c < rows.result.columnTypes.size(); ++c) {
            types.push_back(with::columnType(rows.result.columnTypes[c]));
            columns.emplace_back(rows.result.columnNames[c], types.back());
        }
        Table * table;
        {
            ModuleGen moduleGen("TemporaryTable"); // the sizes of the columns take the data layout
            table = &temporaries.create(columns);
        }
        const std::string name = "tardisdb_subquery_" + std::to_string(++counter);
        temporaries.bind(name, table);
        QueryContext insertContext(db);
        insertContext.executionContext.branchId = master_branch_id;
        for (auto & row : rows.rows) {
            Native::Sql::SqlTuple tuple(std::move(row));
            std::string key;
            Native::Sql::SqlTuple stored(with::convertRow(tuple, types, key, false));
            insert_tuple(stored, *table, insertContext);
        }
        return name;
    }

    static std::string precompute(const std::string & sql, Database & db, const std::string & branch, const Transaction * transaction,
                                  TemporaryTables & temporaries, const std::string & recursive, bool & readsRecursive) {
        if (!present(sql)) return sql;
        const auto lexemes = with::lex(sql);
        std::string out;
        size_t at = 0;
        for (auto & s : find(lexemes)) {
            const std::string inner = sql.substr(lexemes[s.innerOpen + 1].begin, lexemes[s.innerClose - 1].end - lexemes[s.innerOpen + 1].begin);
            std::string replacement;
            const auto words = with::lex(inner);
            const bool reads = !recursive.empty() && std::any_of(words.begin(), words.end(), [&](const Lexeme & w) { return w.word == recursive; });
            if (s.from && !isStatement(inner)) {
                // a part of the plan, whose own subqueries come first
                replacement = "(" + precompute(inner, db, branch, transaction, temporaries, recursive, readsRecursive) + ")";
            } else if (reads) {
                // of the working table of a recursive query: in each step
                readsRecursive = true;
                replacement = "(" + inner + ")";
            } else {
                replacement = s.from ? materialize(inner, db, branch, transaction, temporaries) : constant(inner, db, branch, transaction);
            }
            out += sql.substr(at, lexemes[s.open].begin - at) + replacement;
            at = lexemes[s.close].end;
        }
        return out + sql.substr(at);
    }

    } // end namespace nested

    /// map(lambda(a:[x:float8], b:[f:(float8 -> float8)])(b.f(a.x)), (query), (query)) in FROM: each row of the first query with each row of functions of the second, and the value of the lambda as result
    namespace lambdamap {

    using with::Lexeme;

    /// \returns Whether the lexeme at \p i begins map(lambda
    static bool begins(const std::vector<Lexeme> & lexemes, size_t i) {
        return with::isWord(lexemes, i, "map") && i + 2 < lexemes.size() && lexemes[i + 1].kind == Lexeme::Open && with::isWord(lexemes, i + 2, "lambda");
    }

    static bool present(const std::string & sql) {
        std::string lower;
        std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
        if (lower.find("map") == std::string::npos || lower.find("lambda") == std::string::npos) return false;
        const auto lexemes = with::lex(sql);
        for (size_t i = 0; i < lexemes.size(); ++i) if (begins(lexemes, i)) return true;
        return false;
    }

    /// \returns The statement with each map( ... ) replaced by its subquery, which joins both queries; the functions come first, as the build side of the cross product
    static std::string rewrite(const std::string & sql) {
        const std::vector<Lexeme> lexemes = with::lex(sql);
        const size_t n = lexemes.size();
        size_t i = 0;
        while (i < n && !begins(lexemes, i)) ++i;
        if (i == n) return sql;
        const auto usage = []() { return with::syntaxError("Expected map(lambda(a:[...], b:[...])(expression), (query), (query))"); };
        auto text = [&](size_t from, size_t to) { return sql.substr(lexemes[from].begin, lexemes[to].end - lexemes[from].begin); };
        auto is = [&](size_t k, char c) { return lexemes[k].kind == Lexeme::Other && sql[lexemes[k].begin] == c; };
        const size_t close = with::matching(lexemes, i + 1, n);
        if (i + 3 >= close || lexemes[i + 3].kind != Lexeme::Open) throw usage();
        const size_t parametersEnd = with::matching(lexemes, i + 3, n);
        // the names of the rows, a and b, with or without their columns
        std::vector<std::string> names;
        for (size_t k = i + 4; k < parametersEnd; ++k) {
            if (lexemes[k].kind != Lexeme::Word && lexemes[k].kind != Lexeme::Quoted) throw usage();
            names.push_back(text(k, k));
            if (k + 1 < parametersEnd && is(k + 1, ':')) {
                k += 2;
                if (!is(k, '[')) throw usage();
                size_t depth = 1;
                while (depth > 0) {
                    if (++k >= parametersEnd) throw usage();
                    if (is(k, '[')) ++depth;
                    else if (is(k, ']')) --depth;
                }
            }
            if (k + 1 < parametersEnd && lexemes[++k].kind != Lexeme::Comma) throw usage();
        }
        // the expression and the queries, separated by commas outside parentheses
        std::vector<std::pair<size_t, size_t>> parts; // [from, to)
        size_t from = parametersEnd + 1;
        for (size_t k = from, depth = 0; k <= close; ++k) {
            if (k < close && lexemes[k].kind == Lexeme::Open) ++depth;
            else if (k < close && lexemes[k].kind == Lexeme::Close) --depth;
            else if (k == close || (depth == 0 && lexemes[k].kind == Lexeme::Comma)) {
                if (k == from) throw usage();
                parts.emplace_back(from, k);
                from = k + 1;
            }
        }
        if (names.size() != 2 || parts.size() != 3) throw usage();
        auto query = [&](const std::pair<size_t, size_t> & part) {
            if (part.second == part.first + 1 && lexemes[part.first].kind != Lexeme::Open) return "(SELECT * FROM " + text(part.first, part.first) + ")"; // a table
            if (lexemes[part.first].kind != Lexeme::Open || with::matching(lexemes, part.first, n) != part.second - 1) throw usage();
            return text(part.first, part.second - 1);
        };
        return rewrite(sql.substr(0, lexemes[i].begin) + "(SELECT " + names[0] + ".*, " + names[1] + ".*, " + text(parts[0].first, parts[0].second - 1) + " AS result FROM " +
                       query(parts[2]) + " " + names[1] + ", " + query(parts[1]) + " " + names[0] + ")" + sql.substr(lexemes[close].end));
    }

    } // end namespace lambdamap

    /// Calls of table functions (TableFunctions.hpp) in FROM and in the select list of a query without FROM
    namespace tablefunctions {

    using with::Lexeme;
    using semanticalAnalysis::semantic_sql_error;

    struct Edit {
        size_t begin, end; // replaced in the statement
        std::string text;
    };

    struct Call {
        const TableFunctions::TableFunction * function;
        std::vector<std::string> arguments;
        std::string alias;                // of the table, if any
        std::vector<std::string> columns; // the names of the columns, if given
        std::string table;                // the temporary table
        bool selectList = false;          // called in the select list
    };

    static bool isWordIn(const Lexeme & lexeme, std::initializer_list<const char *> words) {
        if (lexeme.kind != Lexeme::Word) return false;
        for (const char * word : words) if (lexeme.word == word) return true;
        return false;
    }

    /// The words that begin a clause (a FROM item and a select list end before them)
    static bool endsList(const Lexeme & lexeme) {
        return isWordIn(lexeme, {"where", "group", "having", "order", "limit", "offset", "union", "intersect", "except", "window", "fetch", "for"});
    }

    /// \returns Whether the statement (in lower case) may call a table function
    static bool mentioned(const std::string & lower) {
        for (const std::string & name : TableFunctions::names()) if (lower.find(name) != std::string::npos) return true;
        return false;
    }

    /// \returns The statement with each call of a table function replaced by a temporary table, listed in \p calls
    static std::string rewrite(const std::string & sql, std::vector<Call> & calls) {
        static std::atomic<uint64_t> counter{0};
        const std::vector<Lexeme> lexemes = with::lex(sql);
        const size_t n = lexemes.size();
        std::vector<Edit> edits;
        for (size_t i = 0; i + 1 < n; ++i) {
            if (lexemes[i].kind != Lexeme::Word || lexemes[i + 1].kind != Lexeme::Open) continue;
            const TableFunctions::TableFunction * function = TableFunctions::find(lexemes[i].word);
            if (function == nullptr) continue;
            const std::string name = function->name();
            const size_t close = with::matching(lexemes, i + 1, n);
            Call call;
            call.function = function;
            call.arguments = (close > i + 2) ? with::splitItems(sql, lexemes, i + 2, close) : std::vector<std::string>();
            call.table = "tardisdb_function_" + std::to_string(++counter);

            // the clause of the call: the nearest clause word before it in its parentheses
            std::string clause;
            for (size_t k = i, depth = 0; k-- > 0;) {
                if (lexemes[k].kind == Lexeme::Close) { ++depth; continue; }
                if (lexemes[k].kind == Lexeme::Open) { if (depth-- == 0) break; continue; }
                if (depth == 0 && (isWordIn(lexemes[k], {"select", "from", "join"}) || endsList(lexemes[k]) || isWordIn(lexemes[k], {"on", "set", "values"}))) {
                    clause = lexemes[k].word;
                    break;
                }
            }
            if (clause == "from" || clause == "join") {
                // [AS] alias [( column, ... )]
                size_t k = close + 1;
                const bool as = isWord(lexemes, k, "as");
                if (as) ++k;
                if (k < n && (lexemes[k].kind == Lexeme::Quoted || (lexemes[k].kind == Lexeme::Word && !endsList(lexemes[k]) &&
                        !isWordIn(lexemes[k], {"join", "inner", "left", "right", "full", "cross", "natural", "on", "using", "version", "lateral"})))) {
                    call.alias = sql.substr(lexemes[k].begin, lexemes[k].end - lexemes[k].begin);
                    ++k;
                } else if (as) {
                    throw with::syntaxError("Expected an alias of " + name + " after AS");
                }
                if (!call.alias.empty() && k < n && lexemes[k].kind == Lexeme::Open) {
                    const size_t end = with::matching(lexemes, k, n);
                    call.columns = with::namesIn(sql, lexemes, k, end);
                    k = end + 1;
                }
                const size_t end = (k > close + 1) ? lexemes[k - 1].end : lexemes[close].end;
                edits.push_back({lexemes[i].begin, end, call.table + " " + (call.alias.empty() ? name : call.alias)});
            } else if (clause == "select") {
                // the select list of a query without FROM: the call becomes the column, the table its FROM
                size_t k = close + 1, depth = 0;
                for (; k < n; ++k) {
                    if (lexemes[k].kind == Lexeme::Open) { ++depth; continue; }
                    if (lexemes[k].kind == Lexeme::Close) { if (depth-- == 0) break; continue; }
                    if (depth > 0) continue;
                    if (lexemes[k].kind == Lexeme::Semicolon || endsList(lexemes[k])) break;
                    if (isWord(lexemes, k, "from")) {
                        throw semantic_sql_error(name + " in the select list of a query with FROM: call it in FROM instead");
                    }
                    if (lexemes[k].kind == Lexeme::Word && k + 1 < n && lexemes[k + 1].kind == Lexeme::Open && TableFunctions::find(lexemes[k].word)) {
                        throw semantic_sql_error("one table function per select list");
                    }
                }
                call.alias = name;
                call.selectList = true;
                edits.push_back({lexemes[i].begin, lexemes[close].end, name});
                const size_t at = (k < n) ? lexemes[k].begin : sql.size();
                edits.push_back({at, at, " FROM " + call.table + " " + name + " "});
            } else {
                throw semantic_sql_error(name + " returns a table: call it in FROM or in a select list");
            }
            calls.push_back(std::move(call));
            i = close; // calls in the arguments are evaluated with them
        }
        if (edits.empty()) return sql;
        std::sort(edits.begin(), edits.end(), [](const Edit & a, const Edit & b) { return a.begin < b.begin || (a.begin == b.begin && a.end < b.end); });
        std::string out;
        size_t at = 0;
        for (const Edit & edit : edits) {
            if (edit.begin < at) throw semantic_sql_error("a table function cannot be rewritten here");
            out += sql.substr(at, edit.begin - at) + edit.text;
            at = edit.end;
        }
        return out + sql.substr(at);
    }

    /// Evaluates the arguments of a call (constant expressions; NULL literals stay unevaluated)
    static std::vector<TableFunctions::Argument> evaluate(const Call & call, Database & db, const std::string & branch, const Transaction * transaction) {
        std::vector<TableFunctions::Argument> arguments(call.arguments.size());
        std::vector<size_t> evaluated;
        std::string query = "SELECT ";
        for (size_t a = 0; a < call.arguments.size(); ++a) {
            arguments[a].text = call.arguments[a];
            std::string lower;
            std::transform(call.arguments[a].begin(), call.arguments[a].end(), std::back_inserter(lower), ::tolower);
            if (lower == "null") {
                arguments[a].null = true;
                continue;
            }
            query += std::string(evaluated.empty() ? "" : ", ") + call.arguments[a];
            evaluated.push_back(a);
        }
        if (evaluated.empty()) return arguments;
        explain::State * explaining = explain::active; // the arguments are no part of the plan
        explain::active = nullptr;
        struct Restore { explain::State * state; ~Restore() { explain::active = state; } } restore{explaining};
        try {
            executeAny(query + ";", db, branch, [&](Native::Sql::SqlTuple * tuple) {
                for (size_t v = 0; v < tuple->values.size() && v < evaluated.size(); ++v) {
                    auto & value = tuple->values[v];
                    TableFunctions::Argument & argument = arguments[evaluated[v]];
                    if (Native::Sql::isNullable(*value) && static_cast<const Native::Sql::NullableValue &>(*value).isNull()) argument.null = true;
                    else argument.value = Native::Sql::toString(Native::Sql::getAssociatedValue(*value));
                }
            }, [&](const StatementResult & result) {
                for (size_t v = 0; v < result.columnTypes.size() && v < evaluated.size(); ++v) arguments[evaluated[v]].type = result.columnTypes[v];
            }, transaction);
        } catch (const std::exception & e) {
            throw semantic_sql_error("the arguments of " + call.function->name() + " are constants: " + e.what());
        }
        return arguments;
    }

    /// Computes the rows of a call into a new temporary table, named by the call
    static void materialize(const Call & call, Database & db, const std::string & branch, const Transaction * transaction,
                            TemporaryTables & temporaries) {
        std::vector<TableFunctions::Argument> arguments = evaluate(call, db, branch, transaction);
        std::vector<TableFunctions::Column> columns = call.function->columns(arguments);
        if (call.selectList && columns.size() != 1) throw semantic_sql_error(call.function->name() + " returns several columns: call it in FROM");
        // the names: the alias names the column of a function of one column, a list of the alias the first columns
        if (columns.size() == 1 && !call.alias.empty()) columns.front().name = call.alias;
        if (call.columns.size() > columns.size()) {
            throw semantic_sql_error(call.function->name() + " returns " + std::to_string(columns.size()) + " columns, not " + std::to_string(call.columns.size()));
        }
        for (size_t c = 0; c < call.columns.size(); ++c) columns[c].name = call.columns[c];

        // the table, under the latch that keeps the branches of the catalog as they are
        std::unique_lock<std::mutex> serial;
        std::shared_lock<SharedLatch> catalog;
        if (latching == Latching::Serial) serial = std::unique_lock<std::mutex>(serialLatch);
        else catalog = std::shared_lock<SharedLatch>(db._catalogLatch);
        ModuleGen moduleGen("TemporaryTable"); // the sizes of the columns take the data layout
        std::vector<std::pair<std::string, Sql::SqlType>> schema;
        for (const auto & column : columns) schema.emplace_back(column.name, column.type);
        Table & table = temporaries.create(schema);
        temporaries.bind(call.table, &table);
        QueryContext context(db);
        context.executionContext.branchId = master_branch_id;
        call.function->rows(arguments, columns, [&](std::vector<Native::Sql::value_op_t> values) {
            Native::Sql::SqlTuple tuple(std::move(values));
            insert_tuple(tuple, table, context);
        });
    }

    } // end namespace tablefunctions

    /// LIMIT and OFFSET at the end of a query: the query runs without them, and the sink takes its rows from the offset on, up to the limit
    namespace limit {

    using with::Lexeme;

    struct Limit {
        std::string query;              // without LIMIT and OFFSET
        std::string count = "all";      // the expressions
        std::string offset = "0";
    };

    /// \returns Whether \p sql is a query that ends with LIMIT or OFFSET (outside parentheses); then \p limit
    static bool parse(const std::string & sql, Limit & limit) {
        size_t first = sql.find_first_not_of(" \t\r\n(");
        if (first == std::string::npos) return false;
        std::string lower;
        std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
        if (lower.compare(first, 6, "select") != 0 && lower.compare(first, 4, "with") != 0 && lower.compare(first, 6, "values") != 0) return false;
        if (lower.find("limit") == std::string::npos && lower.find("offset") == std::string::npos) return false;
        auto lexemes = with::lex(sql);
        while (!lexemes.empty() && lexemes.back().kind == Lexeme::Semicolon) lexemes.pop_back();
        const size_t n = lexemes.size();
        // the clauses after the first LIMIT or OFFSET outside parentheses
        size_t start = SIZE_MAX, depth = 0;
        for (size_t i = 0; i < n && start == SIZE_MAX; ++i) {
            if (lexemes[i].kind == Lexeme::Open) ++depth;
            else if (lexemes[i].kind == Lexeme::Close) { if (depth > 0) --depth; }
            else if (depth == 0 && i > 0 && (with::isWord(lexemes, i, "limit") || with::isWord(lexemes, i, "offset"))) start = i;
        }
        if (start == SIZE_MAX) return false;
        bool counted = false, offset = false;
        for (size_t i = start; i < n;) {
            const bool isLimit = with::isWord(lexemes, i, "limit");
            if (!isLimit && !with::isWord(lexemes, i, "offset")) throw with::syntaxError("Expected LIMIT or OFFSET, found '" + sql.substr(lexemes[i].begin, lexemes[i].end - lexemes[i].begin) + "'");
            if ((isLimit && counted) || (!isLimit && offset)) throw with::syntaxError(std::string("multiple ") + (isLimit ? "LIMIT" : "OFFSET") + " clauses not allowed");
            size_t end = ++i;
            for (depth = 0; end < n; ++end) {
                if (lexemes[end].kind == Lexeme::Open) ++depth;
                else if (lexemes[end].kind == Lexeme::Close) { if (depth > 0) --depth; }
                else if (depth == 0 && (with::isWord(lexemes, end, "limit") || with::isWord(lexemes, end, "offset") ||
                                        (!isLimit && (with::isWord(lexemes, end, "row") || with::isWord(lexemes, end, "rows"))))) break;
            }
            if (end == i) throw with::syntaxError(std::string("Expected an expression after ") + (isLimit ? "LIMIT" : "OFFSET"));
            (isLimit ? limit.count : limit.offset) = sql.substr(lexemes[i].begin, lexemes[end - 1].end - lexemes[i].begin);
            (isLimit ? counted : offset) = true;
            i = end;
            if (!isLimit && i < n && (with::isWord(lexemes, i, "row") || with::isWord(lexemes, i, "rows"))) ++i;
        }
        limit.query = sql.substr(0, lexemes[start - 1].end) + ";";
        return true;
    }

    } // end namespace limit

    /// INSERT INTO t [ VERSION b ] [ ( columns ) ] query (also in parentheses): the rows of the query go into an INSERT ... VALUES
    namespace insertselect {

    using with::Lexeme;

    /// \returns Whether \p sql inserts the rows of a query; then the INSERT up to VALUES in \p head and the query in \p query
    static bool parse(const std::string & sql, std::string & head, std::string & query) {
        size_t first = sql.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return false;
        std::string lower;
        std::transform(sql.begin(), sql.end(), std::back_inserter(lower), ::tolower);
        if (lower.compare(first, 6, "insert") != 0 || (lower.find("select") == std::string::npos && lower.find("with") == std::string::npos)) return false;
        auto lexemes = with::lex(sql);
        while (!lexemes.empty() && lexemes.back().kind == Lexeme::Semicolon) lexemes.pop_back();
        const size_t n = lexemes.size();
        if (!with::isWord(lexemes, 0, "insert") || !with::isWord(lexemes, 1, "into") || n < 4) return false;
        size_t i = 3; // after the table
        if (with::isWord(lexemes, i, "version")) i += 2;
        auto isQuery = [&](size_t at) { return with::isWord(lexemes, at, "select") || with::isWord(lexemes, at, "with"); };
        if (i < n && lexemes[i].kind == Lexeme::Open && !isQuery(i + 1)) i = with::matching(lexemes, i, n) + 1; // the columns
        if (i >= n) return false;
        size_t begin = i, end = n;
        if (lexemes[i].kind == Lexeme::Open && isQuery(i + 1) && with::matching(lexemes, i, n) == n - 1) { begin = i + 1; end = n - 1; }
        if (!isQuery(begin)) return false;
        head = sql.substr(0, lexemes[i].begin);
        query = sql.substr(lexemes[begin].begin, lexemes[end - 1].end - lexemes[begin].begin) + ";";
        return true;
    }

    } // end namespace insertselect

    /// Runs a query with LIMIT and OFFSET; their expressions are constants
    static StatementResult executeLimited(const limit::Limit & limit, Database & db, const std::string & branch,
                                          const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                          const std::function<void(const StatementResult &)> & described,
                                          const Transaction * transaction) {
        using semanticalAnalysis::semantic_sql_error;
        // \returns The number, or nothing for ALL and NULL
        auto number = [&](const std::string & expression, const std::string & what) -> std::optional<uint64_t> {
            std::string lower;
            std::transform(expression.begin(), expression.end(), std::back_inserter(lower), ::tolower);
            if (lower == "all" || lower == "null") return std::nullopt;
            std::string text = expression;
            if (!std::all_of(text.begin(), text.end(), ::isdigit)) {
                bool null = false;
                try {
                    executeAny("SELECT " + expression + ";", db, branch, [&](Native::Sql::SqlTuple * tuple) {
                        const Native::Sql::Value & value = *tuple->values.at(0);
                        if (Native::Sql::isNullable(value) && static_cast<const Native::Sql::NullableValue &>(value).isNull()) null = true;
                        else text = Native::Sql::toString(Native::Sql::getAssociatedValue(value));
                    }, nullptr, transaction);
                } catch (const std::exception & e) {
                    throw semantic_sql_error("the argument of " + what + " is a constant: " + e.what());
                }
                if (null) return std::nullopt;
            }
            long long n;
            try {
                size_t used = 0;
                n = std::stoll(text, &used);
                if (used != text.size()) throw std::invalid_argument(text);
            } catch (const std::exception &) {
                throw semantic_sql_error("argument of " + what + " must be an integer, not '" + text + "'");
            }
            if (n < 0) throw semantic_sql_error(what + " must not be negative");
            return static_cast<uint64_t>(n);
        };
        const std::optional<uint64_t> count = number(limit.count, "LIMIT");
        const uint64_t offset = number(limit.offset, "OFFSET").value_or(0);
        std::mutex mutex; // the workers of a query call the sink in parallel
        uint64_t seen = 0, emitted = 0;
        const size_t recorded = explain::recorded();
        StatementResult result = executeAny(limit.query, db, branch, [&](Native::Sql::SqlTuple * tuple) {
            std::lock_guard<std::mutex> lock(mutex);
            if (seen++ < offset || (count && emitted >= *count)) return;
            ++emitted;
            sink(tuple);
        }, described, transaction);
        explain::wrapLimit(recorded, count, offset, emitted);
        result.rows = emitted;
        return result;
    }

    static StatementResult executeOrdered(const order::OrderBy & order, Database & db, const std::string & branch,
                                          const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                          const std::function<void(const StatementResult &)> & described,
                                          const Transaction * transaction);

    static StatementResult executeInsertQuery(const std::string & head, const std::string & query, Database & db, const std::string & branch,
                                              const std::function<void(const StatementResult &)> & described, const Transaction * transaction);

    static StatementResult executeAny(const std::string & query, Database & db, const std::string & branch,
                                      const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                      const std::function<void(const StatementResult &)> & described,
                                      const Transaction * transaction) {
        {
            // ( query ): the query
            auto lexemes = with::lex(query);
            while (!lexemes.empty() && lexemes.back().kind == with::Lexeme::Semicolon) lexemes.pop_back();
            if (lexemes.size() > 2 && lexemes[0].kind == with::Lexeme::Open && with::matching(lexemes, 0, lexemes.size()) == lexemes.size() - 1) {
                return executeAny(query.substr(lexemes[1].begin, lexemes[lexemes.size() - 2].end - lexemes[1].begin) + ";", db, branch, sink, described, transaction);
            }
        }
        {
            // map(lambda ...): a join
            if (lambdamap::present(query)) return executeAny(lambdamap::rewrite(query), db, branch, sink, described, transaction);
        }
        {
            // table functions: their rows first, in temporary tables that the rewritten statement reads
            std::vector<tablefunctions::Call> calls;
            std::string rewritten;
            {
                timing::Phase phase(timing::current.parsing);
                rewritten = tablefunctions::rewrite(query, calls);
            }
            if (!calls.empty()) {
                TemporaryTables temporaries(db);
                for (const tablefunctions::Call & call : calls) tablefunctions::materialize(call, db, branch, transaction, temporaries);
                return executeAny(rewritten, db, branch, sink, described, transaction);
            }
        }
        {
            // INSERT ... query: the rows of the query first
            std::string head, rows;
            bool inserting;
            {
                timing::Phase phase(timing::current.parsing);
                inserting = insertselect::parse(query, head, rows);
            }
            if (inserting) return executeInsertQuery(head, rows, db, branch, described, transaction);
        }
        {
            limit::Limit limit;
            bool limited;
            {
                timing::Phase phase(timing::current.parsing);
                limited = limit::parse(query, limit);
            }
            if (limited) return executeLimited(limit, db, branch, sink, described, transaction);
        }
        order::OrderBy order;
        bool ordered;
        with::WithStatement setStatement;
        bool isSet = false;
        {
            timing::Phase phase(timing::current.parsing);
            ordered = order::parse(query, order);
            if (!ordered) isSet = with::parseSetStatement(query, setStatement);
        }
        if (ordered) return executeOrdered(order, db, branch, sink, described, transaction);
        if (!isSet && (derived::present(query) || nested::present(query))) {
            // subqueries in FROM: the query runs as the query of a WITH statement, which latches all relations
            setStatement = with::WithStatement();
            setStatement.query = with::makeTerm(withoutEnd(query));
            isSet = true;
        }
        if (isSet) {
            return executeSetStatement(setStatement, db, branch, sink, described, transaction);
        }
        return executeStatement(query, db, branch, sink, described, transaction);
    }

    namespace insertselect {

    /// The table and the columns of an INSERT: all of the branch's, or those named
    struct Target {
        Table * table;
        branch_id_t branch;
        std::vector<ci_p_t> columns;
    };

    static Target target(Database & db, semanticalAnalysis::InsertStatement & insert) {
        using semanticalAnalysis::semantic_sql_error;
        if (!db.hasTable(insert.relation.name)) throw semantic_sql_error("table '" + insert.relation.name + "' does not exist");
        auto version = db._branchMapping.find(insert.relation.version);
        if (version == db._branchMapping.end()) throw semantic_sql_error("version '" + insert.relation.version + "' does not exist");
        Target t{db.getTable(insert.relation.name), version->second, {}};
        std::vector<std::string> names = t.table->getColumnNames(t.branch), given;
        for (auto & column : insert.columns) {
            if (std::find(names.begin(), names.end(), column.name) == names.end()) throw semantic_sql_error("column '" + column.name + "' does not exist");
            given.push_back(column.name);
        }
        for (auto & name : given.empty() ? names : given) t.columns.push_back(t.table->findColumn(name, t.branch));
        return t;
    }

    static void requireColumns(const Target & t, size_t values) {
        if (values > t.columns.size()) throw semanticalAnalysis::semantic_sql_error("INSERT has more expressions than target columns");
        if (values < t.columns.size()) throw semanticalAnalysis::semantic_sql_error("INSERT has more target columns than expressions");
    }

    /// \returns The value of a row of a query as a value of the column (the characters of strings in \p strings)
    static Native::Sql::value_op_t columnValue(const Native::Sql::Value & value, ci_p_t ci, std::deque<std::string> & strings) {
        using ID = Sql::SqlType::TypeID;
        if (value.type.typeID == ID::UnknownID || (Native::Sql::isNullable(value) && static_cast<const Native::Sql::NullableValue &>(value).isNull())) {
            if (!ci->type.nullable) throw semanticalAnalysis::not_null_violation("null value in column '" + ci->columnName + "', which is NOT NULL");
            return Native::Sql::NullableValue::getNull(ci->type);
        }
        const Native::Sql::Value & plain = Native::Sql::getAssociatedValue(value);
        const ID id = ci->type.typeID;
        if (Sql::equals(plain.type, ci->type, Sql::SqlTypeEqualsMode::WithoutNullable) && id != ID::CharID && id != ID::VarcharID) {
            return Native::Sql::toColumnValue(plain.clone(), ci->type);
        }
        strings.push_back(Native::Sql::toString(plain));
        return Native::Sql::castColumnValue(strings.back(), ci->type);
    }

    } // end namespace insertselect

    /// INSERT ... query: a SELECT that does not read the table runs in the plan of the insert; the rows of the other queries are inserted after them
    static StatementResult executeInsertQuery(const std::string & head, const std::string & query, Database & db, const std::string & branch,
                                              const std::function<void(const StatementResult &)> & described, const Transaction * transaction) {
        namespace L = Algebra::Logical;
        using OpType = semanticalAnalysis::SQLParserResult::OpType;
        ModuleGen moduleGen("QueryModule");
        const std::string defaultBranch = (transaction != nullptr) ? transaction->snapshot : branch;
        // the table and its columns, parsed as of INSERT ... VALUES
        QueryContext insertContext(db);
        insertContext.parsingContext.defaultBranch = defaultBranch;
        auto & insertStatement = insertContext.analyzingContext.parserResult;
        StatementResult result;
        result.tag = "INSERT";

        std::unique_ptr<QueryContext> context;
        std::vector<std::string> reads; // the relations of the query, also of its subqueries
        {
            timing::Phase phase(timing::current.parsing);
            tardisParser::SQLParser::parseStatement(insertContext.parsingContext, head + " VALUES (NULL);");
            QueryContext::convertToParserResult(insertStatement, insertContext.parsingContext);
            order::OrderBy order;
            limit::Limit limit;
            with::WithStatement set;
            if (!order::parse(query, order) && !limit::parse(query, limit) && !with::parseSetStatement(query, set) && !nested::present(query)) {
                context = std::make_unique<QueryContext>(db);
                context->parsingContext.defaultBranch = defaultBranch;
                parseQuery(query, *context);
            }
        }
        if (context != nullptr && context->analyzingContext.parserResult.opType == OpType::Select) {
            std::function<void(const semanticalAnalysis::SelectStatement &)> collect = [&](const semanticalAnalysis::SelectStatement & select) {
                for (auto & relation : select.relations) {
                    if (relation.subquery) collect(*relation.subquery);
                    else reads.push_back(relation.name);
                }
            };
            collect(*context->analyzingContext.parserResult.selectStmt);
        }
        const std::string & table = insertStatement.insertStmt->relation.name;
        if (context == nullptr || context->analyzingContext.parserResult.opType != OpType::Select ||
            std::find(reads.begin(), reads.end(), table) != reads.end()) {
            // the rows of the query first, then inserted
            std::vector<std::vector<Native::Sql::value_op_t>> rows;
            std::deque<std::string> strings;
            std::mutex mutex;
            executeAny(query, db, branch, [&](Native::Sql::SqlTuple * tuple) {
                std::vector<Native::Sql::value_op_t> row;
                for (auto & value : tuple->values) row.push_back(value->clone());
                std::lock_guard<std::mutex> lock(mutex);
                rows.push_back(std::move(row));
            }, nullptr, transaction);
            StatementLatches latches(db, insertStatement, transaction, &reads);
            const insertselect::Target target = insertselect::target(db, *insertStatement.insertStmt);
            if (!rows.empty()) insertselect::requireColumns(target, rows.front().size());
            if (described) described(result);
            std::vector<std::unique_ptr<Native::Sql::SqlTuple>> tuples;
            for (auto & row : rows) {
                std::vector<std::pair<ci_p_t, Native::Sql::value_op_t>> values;
                for (size_t c = 0; c < row.size(); ++c) values.emplace_back(target.columns[c], insertselect::columnValue(*row[c], target.columns[c], strings));
                tuples.push_back(complete_tuple(*target.table, std::move(values)));
            }
            for (auto & tuple : tuples) insert_tuple_with_branchId(*tuple, *target.table, insertContext, target.branch);
            result.rows = tuples.size();
            return result;
        }

        // one plan: the query, whose rows the insert writes
        auto & parsed = context->analyzingContext.parserResult;
        StatementLatches latches(db, insertStatement, transaction, &reads);
        TemporaryTables temporaries(db);
        if (prepareRelations(*parsed.selectStmt, db, defaultBranch, std::string()) == SIZE_MAX) {
            throw semanticalAnalysis::semantic_sql_error("a common table expression has no versions");
        }
        if (transaction != nullptr) confine(parsed, *transaction, db);
        provideInternalTables(db, temporaries, parsed);
        const insertselect::Target target = insertselect::target(db, *insertStatement.insertStmt);
        for (ci_p_t ci : target.columns) context->analyzingContext.projectionTypes.push_back(ci->type);
        auto analyser = semanticalAnalysis::SemanticAnalyser::getSemanticAnalyser(context->analyzingContext);
        {
            timing::Phase phase(timing::current.analysis);
            analyser->verify();
            analyser->constructTree();
        }
        auto & tree = context->analyzingContext.joinedTree;
        auto * root = dynamic_cast<L::Result *>(tree.get());
        if (root == nullptr) throw semanticalAnalysis::semantic_sql_error("INSERT takes the rows of a query");
        insertselect::requireColumns(target, root->selection.size());
        latches.latchReadBranches(db, context->analyzingContext.branchIds);
        const std::vector<iu_p_t> values = root->selection;
        std::unique_ptr<L::Operator> input = root->takeChild();
        tree = std::make_unique<L::InsertQuery>(std::move(input), *target.table, target.branch, values, target.columns);
        tree->refreshSets();
        if (described) described(result);

        auto queryFunc = compileQuery(head + query, tree, *context);
        if (explain::active != nullptr && !explain::active->analyze) return result; // EXPLAIN: the plan only
        QueryContext::constructBranchLineages(context->analyzingContext.branchIds, *context);
        std::vector<llvm::GenericValue> args(2);
        args[0].IntVal = llvm::APInt(64, 5);
        args[1].PointerVal = (void *) context.get();
        QueryExecutor::executeFunction(queryFunc, args, (void *) &printFunction);
        result.rows = context->executionContext.affectedRows;
        return result;
    }

    static StatementResult executeOrdered(const order::OrderBy & order, Database & db, const std::string & branch,
                                          const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                          const std::function<void(const StatementResult &)> & described,
                                          const Transaction * transaction) {
        // the rows of the statement, copied (the sink may run in several threads at once)
        std::vector<std::vector<Native::Sql::value_op_t>> rows;
        std::deque<std::string> strings; // the characters of the copied varchar and char values
        std::mutex mutex;
        const size_t recorded = explain::recorded();
        StatementResult result = executeAny(order.query, db, branch, [&](Native::Sql::SqlTuple * tuple) {
            std::lock_guard<std::mutex> lock(mutex);
            std::vector<Native::Sql::value_op_t> row;
            row.reserve(tuple->values.size());
            for (auto & value : tuple->values) row.push_back(order::copy(*value, strings));
            rows.push_back(std::move(row));
        }, nullptr, transaction);
        if (!result.returnsRows) throw semanticalAnalysis::semantic_sql_error("ORDER BY needs a query");

        // the keys as columns of the rows
        const size_t visible = result.columnNames.size() - order.hidden;
        std::vector<order::Key> keys = order.keys;
        for (auto & key : keys) {
            if (key.hidden != SIZE_MAX) {
                key.column = visible + key.hidden;
            } else if (key.position > 0) {
                if (key.position > visible) {
                    throw semanticalAnalysis::semantic_sql_error("ORDER BY position " + std::to_string(key.position) + " is not in select list");
                }
                key.column = key.position - 1;
            } else {
                size_t found = SIZE_MAX;
                for (size_t c = 0; c < visible; ++c) {
                    if (result.columnNames[c] != key.name) continue;
                    if (found != SIZE_MAX) throw semanticalAnalysis::semantic_sql_error("ORDER BY \"" + key.name + "\" is ambiguous");
                    found = c;
                }
                if (found == SIZE_MAX) throw semanticalAnalysis::semantic_sql_error("column \"" + key.name + "\" does not exist");
                key.column = found;
            }
            if (!Native::Sql::hasOrder(result.columnTypes[key.column])) {
                throw semanticalAnalysis::semantic_sql_error("ORDER BY of a column of type " + Sql::getName(result.columnTypes[key.column]) + " is not supported");
            }
        }
        auto isNull = [](const Native::Sql::Value & v) {
            return Native::Sql::isNullable(v) && static_cast<const Native::Sql::NullableValue &>(v).isNull();
        };
        std::stable_sort(rows.begin(), rows.end(), [&](const auto & x, const auto & y) {
            for (auto & key : keys) {
                const Native::Sql::Value & a = *x[key.column], & b = *y[key.column];
                const bool aNull = isNull(a), bNull = isNull(b);
                if (aNull || bNull) {
                    if (aNull == bNull) continue;
                    return aNull == key.nullsFirst;
                }
                const int c = Native::Sql::compareValues(Native::Sql::getAssociatedValue(a), Native::Sql::getAssociatedValue(b));
                if (c != 0) return key.descending ? c > 0 : c < 0;
            }
            return false;
        });

        std::vector<std::tuple<size_t, bool, bool>> sortKeys;
        for (auto & key : keys) sortKeys.emplace_back(key.column, key.descending, key.nullsFirst);
        explain::wrapSort(recorded, sortKeys, visible, rows.size());
        result.columnNames.resize(visible);
        result.columnTypes.resize(visible);
        if (described) described(result);
        for (auto & row : rows) {
            row.resize(visible);
            Native::Sql::SqlTuple tuple(std::move(row));
            sink(&tuple);
        }
        return result;
    }

    /// EXPLAIN [ANALYZE] of \p statement: one row, the plan in JSON
    static StatementResult executeExplain(const std::string & statement, bool analyze, bool verbose, Database & db, const std::string & branch,
                                          const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                          const std::function<void(const StatementResult &)> & described,
                                          const Transaction * transaction) {
        if (explain::active != nullptr) throw tardisParser::syntactical_error("EXPLAIN cannot explain EXPLAIN");
        explain::State state;
        state.analyze = analyze;
        state.verbose = verbose;
        explain::active = &state;
        struct Reset { ~Reset() { explain::active = nullptr; } } reset;

        const Timing before = timing::current;
        const double llvmBefore = QueryExecutor::runTimes().compilation;
        const auto start = timing::Clock::now();
        executeAny(statement, db, branch, [](Native::Sql::SqlTuple *) { }, nullptr, transaction); // the rows are not shown
        const double elapsed = timing::since(start);
        const Timing & after = timing::current;
        const double planning = (after.parsing - before.parsing) + (after.analysis - before.analysis);
        const double translation = after.translation - before.translation;
        const double llvm = QueryExecutor::runTimes().compilation - llvmBefore;
        const std::string json = explain::document(state, planning, translation, llvm, std::max(0.0, elapsed - planning - translation - llvm));

        StatementResult result;
        result.tag = "EXPLAIN";
        result.columnNames = {"QUERY PLAN"};
        result.columnTypes = {Sql::getTextTy(false)};
        result.returnsRows = true;
        result.rows = 1;
        if (described) described(result);
        std::vector<Native::Sql::value_op_t> values;
        values.push_back(Native::Sql::castColumnValue(json, Sql::getTextTy(false)));
        Native::Sql::SqlTuple tuple(std::move(values));
        sink(&tuple);
        return result;
    }

    StatementResult executePlan(const std::string & json, Database & db, const std::function<void(Native::Sql::SqlTuple *)> & sink,
                                const std::function<void(const StatementResult &)> & described, bool explainPlan) {
        timing::Statement clock;
        if (explain::active != nullptr) throw tardisParser::syntactical_error("EXPLAIN cannot explain a JSON plan");
        explain::State state;
        state.analyze = state.verbose = true;
        if (explainPlan) explain::active = &state;
        struct Reset { ~Reset() { explain::active = nullptr; } } reset;
        const Timing before = timing::current;
        const double llvmBefore = QueryExecutor::runTimes().compilation;
        const auto start = timing::Clock::now();

        jsonplan::Value document;
        {
            timing::Phase phase(timing::current.parsing);
            document = jsonplan::parse(json);
        }
        QueryContext queryContext(db);
        ModuleGen moduleGen("QueryModule");
        // latched as a query of the relations the plan scans
        auto & parserResult = queryContext.analyzingContext.parserResult;
        parserResult.opType = semanticalAnalysis::SQLParserResult::Select;
        parserResult.selectStmt = new semanticalAnalysis::SelectStatement();
        for (auto & name : jsonplan::relations(document)) {
            semanticalAnalysis::Relation relation;
            relation.name = name;
            parserResult.selectStmt->relations.push_back(relation);
        }
        StatementLatches latches(db, parserResult);
        jsonplan::Plan plan;
        {
            timing::Phase phase(timing::current.analysis);
            plan = jsonplan::build(document, queryContext.analyzingContext);
        }
        latches.latchReadBranches(db, queryContext.analyzingContext.branchIds);
        for (auto & [column, descending, nullsFirst] : plan.sortKeys) {
            if (!Native::Sql::hasOrder(plan.columnTypes[column])) {
                throw semanticalAnalysis::semantic_sql_error("ORDER BY of a column of type " + Sql::getName(plan.columnTypes[column]) + " is not supported");
            }
        }

        StatementResult result;
        result.tag = "SELECT";
        result.returnsRows = true;
        result.columnNames = plan.columnNames;
        result.columnTypes = plan.columnTypes;
        result.columnNames.resize(plan.visible);
        result.columnTypes.resize(plan.visible);
        if (described && !explainPlan) described(result);

        // the rows from the offset on, up to the count, after the sort; of a sorted plan copied first (the sink may run in several threads at once)
        std::vector<std::vector<Native::Sql::value_op_t>> rows;
        std::deque<std::string> strings;
        std::mutex mutex;
        uint64_t seen = 0, emitted = 0;
        std::exception_ptr failure;
        auto deliver = [&](Native::Sql::SqlTuple * tuple) {
            if (seen++ < plan.offset || (plan.count && emitted >= *plan.count)) return;
            ++emitted;
            if (!explainPlan) sink(tuple);
        };
        queryContext.tupleSink = [&](Native::Sql::SqlTuple * tuple) {
            if (failure) return;
            try {
                std::lock_guard<std::mutex> lock(mutex);
                if (!plan.sorted) {
                    deliver(tuple);
                    return;
                }
                std::vector<Native::Sql::value_op_t> row;
                for (auto & value : tuple->values) row.push_back(order::copy(*value, strings));
                rows.push_back(std::move(row));
            } catch (...) {
                failure = std::current_exception();
            }
        };

        if (explainPlan) explain::resultColumns = plan.columnNames;
        const size_t recorded = explain::recorded();
        auto queryFunc = compileQuery("(JSON plan)", plan.tree, queryContext);
        if (queryFunc == nullptr) return result;
        QueryContext::constructBranchLineages(queryContext.analyzingContext.branchIds, queryContext);
        std::vector<llvm::GenericValue> args(2);
        args[0].IntVal = llvm::APInt(64, 5);
        args[1].PointerVal = (void *) &queryContext;
        QueryExecutor::executeFunction(queryFunc, args, (void *) &printFunction);
        if (failure) std::rethrow_exception(failure);

        if (plan.sorted) {
            auto isNull = [](const Native::Sql::Value & v) {
                return Native::Sql::isNullable(v) && static_cast<const Native::Sql::NullableValue &>(v).isNull();
            };
            std::stable_sort(rows.begin(), rows.end(), [&](const auto & x, const auto & y) {
                for (auto & [column, descending, nullsFirst] : plan.sortKeys) {
                    const Native::Sql::Value & a = *x[column], & b = *y[column];
                    const bool aNull = isNull(a), bNull = isNull(b);
                    if (aNull || bNull) {
                        if (aNull == bNull) continue;
                        return aNull == nullsFirst;
                    }
                    const int c = Native::Sql::compareValues(Native::Sql::getAssociatedValue(a), Native::Sql::getAssociatedValue(b));
                    if (c != 0) return descending ? c > 0 : c < 0;
                }
                return false;
            });
            explain::wrapSort(recorded, plan.sortKeys, plan.visible, rows.size());
            for (auto & row : rows) {
                row.resize(plan.visible);
                Native::Sql::SqlTuple tuple(std::move(row));
                deliver(&tuple);
            }
        }
        if (plan.limited) explain::wrapLimit(recorded, plan.count, plan.offset, emitted);
        result.rows = emitted;

        if (explainPlan) {
            // one row, the plan as it ran
            const double elapsed = timing::since(start);
            const Timing & after = timing::current;
            const double planning = (after.parsing - before.parsing) + (after.analysis - before.analysis);
            const double translation = after.translation - before.translation;
            const double llvm = QueryExecutor::runTimes().compilation - llvmBefore;
            const std::string json = explain::document(state, planning, translation, llvm, std::max(0.0, elapsed - planning - translation - llvm));
            result = StatementResult();
            result.tag = "EXPLAIN";
            result.columnNames = {"QUERY PLAN"};
            result.columnTypes = {Sql::getTextTy(false)};
            result.returnsRows = true;
            result.rows = 1;
            if (described) described(result);
            std::vector<Native::Sql::value_op_t> values;
            values.push_back(Native::Sql::castColumnValue(json, Sql::getTextTy(false)));
            Native::Sql::SqlTuple tuple(std::move(values));
            sink(&tuple);
        }
        result.timing = clock.finish();
        return result;
    }

    StatementResult execute(const std::string & query, Database & db, const std::string & branch,
                            const std::function<void(Native::Sql::SqlTuple *)> & sink,
                            const std::function<void(const StatementResult &)> & described,
                            const Transaction * transaction) {
        timing::Statement clock;
        if (checkpointStatement::parse(query)) {
            checkpoint(db);
            StatementResult result;
            result.tag = "CHECKPOINT";
            if (clock.outer) result.timing = clock.finish();
            return result;
        }
        // the log records the statement as the latches end it; it is durable before the result is
        Wal::StatementScope scope(query, branch);
        const bool outermost = Wal::StatementScope::current() == &scope;
        if (outermost) Wal::forgetPending(); // of statements of a transaction, which its commit awaits
        StatementResult result;
        try {
            Lambdas::CompileAtInsert compileAtInsert(Lambdas::CompileAtInsert::stores(query));
            bool analyze = false, verbose = false;
            std::string explained;
            result = explain::parse(query, analyze, verbose, explained)
                    ? executeExplain(explained, analyze, verbose, db, branch, sink, described, transaction)
                    : executeAny(query, db, branch, sink, described, transaction);
            if (auto pending = std::exchange(followUps::pending, std::nullopt)) {
                // under the latch of the catalog, as the statement changed it
                auto underCatalog = [&](const std::function<void()> & f) {
                    if (!f) return;
                    std::unique_lock<std::mutex> serial;
                    std::unique_lock<SharedLatch> catalog;
                    if (latching == Latching::Serial) serial = std::unique_lock<std::mutex>(serialLatch);
                    else catalog = std::unique_lock<SharedLatch>(pending->db->_catalogLatch);
                    f();
                };
                try {
                    // the record of the statement replays them
                    Wal::StatementScope::Quiet quiet;
                    for (auto & statement : pending->statements) execute(statement, *pending->db, branch, [](Native::Sql::SqlTuple *) { }, nullptr, nullptr);
                    if (settings::eagerConversion && !pending->materialization.empty()) {
                        execute(pending->materialization, *pending->db, branch, [](Native::Sql::SqlTuple *) { }, nullptr, nullptr);
                    }
                } catch (...) {
                    Database & changed = *pending->db;
                    underCatalog([&]() {
                        if (pending->undo) pending->undo();
                        Wal::append(changed, Wal::record(Wal::FollowUpFailed));
                    });
                    throw;
                }
                underCatalog(pending->done);
            }
            compileAtInsert.finish();
        } catch (...) {
            if (outermost) {
                try {
                    Wal::awaitDurable();
                } catch (const std::exception & e) {
                    std::cerr << e.what() << std::endl;
                }
            }
            throw;
        }
        if (outermost && transaction == nullptr) {
            Wal::awaitDurable();
            checkpointIfLarge(db);
        }
        if (clock.outer) result.timing = clock.finish();
        return result;
    }

    BenchmarkResult compileAndBenchmark(const std::string &query, Database &db, void *callbackFunction) {
        QueryContext queryContext(db);

        ModuleGen moduleGen("QueryModule");

        const auto parsingStart = std::chrono::high_resolution_clock::now();
        tardisParser::SQLParser::parseStatement(queryContext.parsingContext, query);
        QueryContext::convertToParserResult(queryContext.analyzingContext.parserResult,queryContext.parsingContext);
        const auto parsingDuration = std::chrono::high_resolution_clock::now() - parsingStart;
        StatementLatches latches(db, queryContext.analyzingContext.parserResult);

        const auto analysingStart = std::chrono::high_resolution_clock::now();
        std::unique_ptr<semanticalAnalysis::SemanticAnalyser> analyser = semanticalAnalysis::SemanticAnalyser::getSemanticAnalyser(queryContext.analyzingContext);
        analyser->verify();
        analyser->constructTree();
        auto &queryTree = queryContext.analyzingContext.joinedTree;
        const auto analysingDuration = std::chrono::high_resolution_clock::now() - analysingStart;
        if (queryTree == nullptr) return BenchmarkResult();
        latches.latchReadBranches(db, queryContext.analyzingContext.branchIds);
        
        // return columns
        BenchmarkResult result;
        result.columns = queryTree->getRoot()->getRequired();

        const auto translationStart = std::chrono::high_resolution_clock::now();
        auto queryFunc = compileQuery(query, queryTree, queryContext);
        const auto translationDuration = std::chrono::high_resolution_clock::now() - translationStart;
        if (queryFunc == nullptr) unreachable();

        QueryContext::constructBranchLineages(queryContext.analyzingContext.branchIds,queryContext);

        std::vector<llvm::GenericValue> args(2);
        args[0].IntVal = llvm::APInt(64, 5);
        args[1].PointerVal = (void *) &queryContext;

        QueryExecutor::BenchmarkResult llvmresult = QueryExecutor::executeBenchmarkFunction(queryFunc, args, 1, callbackFunction);

        result.parsingTime = std::chrono::duration_cast<std::chrono::microseconds>(parsingDuration).count();
        result.analysingTime = std::chrono::duration_cast<std::chrono::microseconds>(analysingDuration).count();
        result.translationTime = std::chrono::duration_cast<std::chrono::microseconds>(translationDuration).count();
        result.llvmCompilationTime = llvmresult.compilationTime;
        result.executionTime = llvmresult.executionTime;

        return result;
    }

} // end namespace QueryCompiler
