// Transactions over several statements (QueryCompiler::Transaction): a private branch forked at BEGIN,
// merged at COMMIT with first-committer-wins and dropped at ROLLBACK. Snapshot reads, own writes, no
// lost updates under concurrent increments, serializable transactions against serial execution, and which statements a transaction confines or refuses

#include "codegen/LLVMCompat.hpp"
#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include "foundations/Parallel.hpp"
#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using QueryCompiler::Isolation;
    using QueryCompiler::Transaction;
    using QueryCompiler::TransactionError;

    class TransactionTest : public ::testing::Test {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            exec("create table t ( k integer not null , x integer not null );");
            for (int k = 1; k <= 3; ++k) {
                exec("insert into t ( k , x ) values ( " + std::to_string(k) + " , " + std::to_string(10 * k) + " );");
            }
        }

        void exec(const std::string & sql, const Transaction * transaction = nullptr, const std::string & branch = "main") {
            QueryCompiler::execute(sql, *db, branch, [](Native::Sql::SqlTuple *) { }, nullptr, transaction);
        }

        /// \returns The rows of the query, sorted
        std::vector<std::string> query(const std::string & sql, const Transaction * transaction = nullptr, const std::string & branch = "main") {
            std::vector<std::string> rows;
            std::mutex mutex;
            QueryCompiler::execute(sql, *db, branch, [&](Native::Sql::SqlTuple * tuple) {
                std::lock_guard<std::mutex> lock(mutex);
                rows.push_back(Native::Sql::toString(*tuple));
            }, nullptr, transaction);
            std::sort(rows.begin(), rows.end());
            return rows;
        }

        /// \returns x of the tuple k, as text
        std::string x(int k, const Transaction * transaction = nullptr, const std::string & branch = "main") {
            auto rows = query("select x from t where k = " + std::to_string(k) + ";", transaction, branch);
            return rows.size() == 1 ? rows.front() : "(" + std::to_string(rows.size()) + " rows)";
        }

        /// Expects \p f to throw a TransactionError with \p sqlState
        static void expectError(const std::string & sqlState, const std::function<void()> & f) {
            std::string thrown = "none";
            try {
                f();
            } catch (const TransactionError & e) {
                thrown = e.sqlState;
            }
            EXPECT_EQ(thrown, sqlState);
        }

        /// Interleaves random transactions that write what they computed from their reads, then runs the committed ones
        /// one after another in the order of their commits. \returns Whether these read and left the same
        bool serialEquivalent(Isolation isolation, unsigned seed, int & commits, int & aborts) {
            constexpr int tables = 4, rows = 3, sessions = 3, steps = 60;
            struct Step { int from, to, key; bool insert; };
            struct Program {
                std::vector<Step> steps;
                std::vector<std::string> seen; // what its reads returned
            };
            auto fresh = [&]() {
                auto database = std::make_unique<Database>();
                db.swap(database);
                for (int i = 0; i < tables; ++i) {
                    exec("create table r" + std::to_string(i) + " ( k integer not null , x integer not null );");
                    for (int k = 0; k < rows; ++k) exec("insert into r" + std::to_string(i) + " ( k , x ) values ( " + std::to_string(k) + " , 1 );");
                }
            };
            auto run = [&](const Step & step, const Transaction * transaction) {
                std::string sum = query("select sum(x) from r" + std::to_string(step.from) + ";", transaction).at(0);
                const std::string value = std::to_string(std::stoll(sum.substr(1)) % 1000 + 1);
                const std::string to = "r" + std::to_string(step.to), key = std::to_string(step.key);
                if (step.insert) exec("insert into " + to + " ( k , x ) values ( " + key + " , " + value + " );", transaction);
                else exec("update " + to + " set x = " + value + " where k = " + key + ";", transaction);
                return sum;
            };
            auto state = [&]() {
                std::vector<std::string> all;
                for (int i = 0; i < tables; ++i) {
                    for (auto & row : query("select k , x from r" + std::to_string(i) + ";")) all.push_back(std::to_string(i) + row);
                }
                return all;
            };
            std::mt19937 random(seed);
            auto pick = [&](int n) { return static_cast<int>(random() % n); };
            fresh();
            std::vector<Program> committed;
            std::vector<std::optional<std::pair<Transaction, Program>>> open(sessions);
            for (int i = 0; i < steps; ++i) {
                auto & session = open[pick(sessions)];
                if (!session) {
                    session.emplace(QueryCompiler::beginTransaction(*db, "main", isolation), Program());
                } else if (session->second.steps.size() < 2 && pick(4) > 0) {
                    Step step{pick(tables), pick(tables), pick(rows), pick(4) == 0};
                    session->second.seen.push_back(run(step, &session->first));
                    session->second.steps.push_back(step);
                } else {
                    try {
                        QueryCompiler::commitTransaction(*db, session->first);
                        committed.push_back(session->second);
                        ++commits;
                    } catch (const TransactionError &) {
                        ++aborts;
                    }
                    session.reset();
                }
            }
            for (auto & session : open) {
                if (session) QueryCompiler::rollbackTransaction(*db, session->first);
            }
            const auto interleaved = state();
            fresh();
            bool equal = true;
            for (auto & program : committed) {
                for (size_t s = 0; s < program.steps.size(); ++s) equal &= (run(program.steps[s], nullptr) == program.seen[s]);
            }
            return equal && state() == interleaved;
        }

        std::unique_ptr<Database> db;
    };

    TEST_F(TransactionTest, ReadsItsSnapshotAndItsOwnWrites) {
        Transaction t = QueryCompiler::beginTransaction(*db, "main");
        exec("update t set x = 11 where k = 1;", &t);
        exec("insert into t ( k , x ) values ( 4 , 40 );", &t);
        EXPECT_EQ(x(1, &t), "(11)");
        EXPECT_EQ(x(4, &t), "(40)");
        // others do not see the writes before the commit
        EXPECT_EQ(x(1), "(10)");
        EXPECT_EQ(x(4), "(0 rows)");

        // nor does the transaction see a write that commits after its BEGIN
        exec("update t set x = 21 where k = 2;");
        EXPECT_EQ(x(2, &t), "(20)");
        EXPECT_EQ(x(2), "(21)");
        // VERSION main names the snapshot in the transaction
        EXPECT_EQ(query("select x from t version main where k = 1;", &t), (std::vector<std::string>{"(11)"}));

        QueryCompiler::commitTransaction(*db, t);
        EXPECT_EQ(query("select k , x from t;"), (std::vector<std::string>{"(1, 11)", "(2, 21)", "(3, 30)", "(4, 40)"}));
        EXPECT_EQ(db->_branches.size(), 1u); // the snapshot was dropped
    }

    TEST_F(TransactionTest, RollbackDiscardsTheWrites) {
        Transaction t = QueryCompiler::beginTransaction(*db, "main");
        exec("update t set x = 0;", &t);
        exec("delete from t where k = 2;", &t);
        exec("insert into t ( k , x ) values ( 4 , 40 );", &t);
        QueryCompiler::rollbackTransaction(*db, t);
        EXPECT_EQ(query("select k , x from t;"), (std::vector<std::string>{"(1, 10)", "(2, 20)", "(3, 30)"}));
        EXPECT_EQ(db->_branches.size(), 1u);
    }

    // two transactions that write the same tuple, even to the same value: the second commit fails, and
    // none of its writes is committed
    TEST_F(TransactionTest, FirstCommitterWins) {
        Transaction first = QueryCompiler::beginTransaction(*db, "main");
        Transaction second = QueryCompiler::beginTransaction(*db, "main");
        exec("update t set x = x + 1 where k = 1;", &first);
        exec("update t set x = x + 1 where k = 1;", &second);
        exec("update t set x = 33 where k = 3;", &second);
        QueryCompiler::commitTransaction(*db, first);
        expectError("40001", [&] { QueryCompiler::commitTransaction(*db, second); });
        EXPECT_EQ(query("select k , x from t;"), (std::vector<std::string>{"(1, 11)", "(2, 20)", "(3, 30)"}));
        EXPECT_EQ(db->_branches.size(), 1u);

        // a statement outside of transactions commits at once, and first
        Transaction third = QueryCompiler::beginTransaction(*db, "main");
        exec("delete from t where k = 2;", &third);
        exec("update t set x = 22 where k = 2;");
        expectError("40001", [&] { QueryCompiler::commitTransaction(*db, third); });
        EXPECT_EQ(x(2), "(22)");
    }

    TEST_F(TransactionTest, DisjointWritesBothCommit) {
        exec("create branch b from main;");
        Transaction first = QueryCompiler::beginTransaction(*db, "b");
        Transaction second = QueryCompiler::beginTransaction(*db, "b");
        exec("update t set x = 12 where k = 1;", &first);
        exec("update t set x = 23 where k = 2;", &second);
        exec("insert into t ( k , x ) values ( 5 , 50 );", &second);
        QueryCompiler::commitTransaction(*db, second);
        QueryCompiler::commitTransaction(*db, first);
        EXPECT_EQ(query("select k , x from t;", nullptr, "b"), (std::vector<std::string>{"(1, 12)", "(2, 23)", "(3, 30)", "(5, 50)"}));
        EXPECT_EQ(query("select k , x from t;"), (std::vector<std::string>{"(1, 10)", "(2, 20)", "(3, 30)"}));
    }

    TEST_F(TransactionTest, ConfinesItsStatements) {
        exec("create branch b from main;");
        Transaction t = QueryCompiler::beginTransaction(*db, "main");
        // a rollback could not undo a change of the catalog, and a commit merges the snapshot only
        expectError("25001", [&] { exec("create branch c from main;", &t); });
        expectError("25001", [&] { exec("alter table t add column y integer default 0;", &t); });
        expectError("25001", [&] { exec("update t version b set x = 0;", &t); });
        EXPECT_EQ(x(1, &t, "b"), "(10)"); // other branches may be read
        EXPECT_EQ(query("select x from t version b where k = 1;", &t), (std::vector<std::string>{"(10)"}));

        // the snapshot is invisible to the other statements: no name reaches it, VERSION ALL and LEAVES
        // leave it out, and its branch cannot be dropped while it exists
        exec("update t set x = 0 where k = 1;", &t);
        EXPECT_ANY_THROW(exec("select x from t version " + t.snapshot + ";"));
        EXPECT_EQ(query("select branch , sum(x) from t version all group by branch;"),
                  (std::vector<std::string>{"(b, 60)", "(master, 60)"}));
        EXPECT_EQ(query("select branch , sum(x) from t version all leaves of main group by branch;"),
                  (std::vector<std::string>{"(b, 60)"}));
        Transaction inB = QueryCompiler::beginTransaction(*db, "b");
        EXPECT_ANY_THROW(exec("drop branch b;"));
        QueryCompiler::rollbackTransaction(*db, inB);
        exec("drop branch b;");
        QueryCompiler::commitTransaction(*db, t);
        EXPECT_EQ(x(1), "(0)");
    }

    // a dropped snapshot folds the identifier main continued under into the one it forked from, and both
    // new identifiers are reused: their number stays bounded by the forks that are alive
    TEST_F(TransactionTest, IdentifiersStayBounded) {
        const size_t before = db->getIdentCount();
        for (int i = 0; i < 200; ++i) {
            Transaction t = QueryCompiler::beginTransaction(*db, "main");
            exec("update t set x = x + 1 where k = 1;", &t);
            if (i % 2 == 0) QueryCompiler::commitTransaction(*db, t);
            else QueryCompiler::rollbackTransaction(*db, t);
        }
        EXPECT_EQ(x(1), "(110)");
        EXPECT_LE(db->getIdentCount(), before + 3); // two of a fork, and the one of dropped inserts
        EXPECT_EQ(db->getIdent(master_branch_id), 0u);
    }

    // the tuples a rolled-back transaction or a dropped branch inserted stay invisible once their
    // identifiers are given to new branches
    TEST_F(TransactionTest, ReusedIdentifiersHideDroppedInserts) {
        Transaction t = QueryCompiler::beginTransaction(*db, "main");
        exec("insert into t ( k , x ) values ( 7 , 70 );", &t);
        QueryCompiler::rollbackTransaction(*db, t);
        exec("create branch b from main;");
        exec("insert into t version b ( k , x ) values ( 8 , 80 );");
        exec("drop branch b;");
        Transaction u = QueryCompiler::beginTransaction(*db, "main");
        exec("create branch c from main;");
        exec("update t version c set x = 31 where k = 3;");
        const std::vector<std::string> rows = {"(1, 10)", "(2, 20)", "(3, 30)"};
        EXPECT_EQ(query("select k , x from t;", &u), rows);
        EXPECT_EQ(query("select k , x from t;"), rows);
        EXPECT_EQ(query("select k , x from t;", nullptr, "c"), (std::vector<std::string>{"(1, 10)", "(2, 20)", "(3, 31)"}));
        QueryCompiler::commitTransaction(*db, u);
        exec("merge branch c into main;");
        exec("drop branch c;");
        EXPECT_EQ(query("select k , x from t;"), (std::vector<std::string>{"(1, 10)", "(2, 20)", "(3, 31)"}));
    }

    // increments that read the counter in one statement and write it in the next, from several threads
    // at once: every committed increment counts, and the conflicting ones retry
    TEST_F(TransactionTest, NoLostUpdates) {
        constexpr int workers = 6, increments = 20;
        const size_t threads = Parallel::threads;
        Parallel::threads = 2;
        std::atomic<int> conflicts(0);
        std::vector<std::string> failures;
        std::mutex failuresLatch;
        std::vector<std::thread> pool;
        for (int w = 0; w < workers; ++w) {
            pool.emplace_back([&]() {
                try {
                    for (int i = 0; i < increments; ) {
                        Transaction t = QueryCompiler::beginTransaction(*db, "main");
                        std::string value = x(1, &t);
                        int64_t v = std::stoll(value.substr(1, value.size() - 2));
                        exec("update t set x = " + std::to_string(v + 1) + " where k = 1;", &t);
                        try {
                            QueryCompiler::commitTransaction(*db, t);
                            ++i;
                        } catch (const TransactionError & e) {
                            if (e.sqlState != "40001") throw;
                            ++conflicts;
                        }
                    }
                } catch (const std::exception & e) {
                    std::lock_guard<std::mutex> lock(failuresLatch);
                    failures.push_back(e.what());
                }
            });
        }
        for (auto & thread : pool) thread.join();
        Parallel::threads = threads;
        EXPECT_TRUE(failures.empty()) << (failures.empty() ? "" : failures.front());
        EXPECT_EQ(x(1), "(" + std::to_string(10 + workers * increments) + ")");
        EXPECT_EQ(db->_branches.size(), 1u);
        std::cout << "[          ] " << conflicts << " conflicting commits retried\n";
    }

    TEST_F(TransactionTest, SnapshotIsolationAllowsWriteSkew) {
        Transaction first = QueryCompiler::beginTransaction(*db, "main");
        Transaction second = QueryCompiler::beginTransaction(*db, "main");
        EXPECT_EQ(query("select sum(x) from t;", &first), query("select sum(x) from t;", &second));
        exec("update t set x = 0 where k = 1;", &first);
        exec("update t set x = 0 where k = 2;", &second);
        QueryCompiler::commitTransaction(*db, first);
        QueryCompiler::commitTransaction(*db, second);
        EXPECT_EQ(query("select k , x from t;"), (std::vector<std::string>{"(1, 0)", "(2, 0)", "(3, 30)"}));
    }

    // the write skew above: the second commit fails, as the first wrote the table it read
    TEST_F(TransactionTest, SerializableRefusesWriteSkew) {
        for (const std::string branch : {"main", "b"}) {
            if (branch == "b") exec("create branch b from main;");
            const auto before = query("select k , x from t where k > 1;", nullptr, branch);
            Transaction first = QueryCompiler::beginTransaction(*db, branch, Isolation::Serializable);
            Transaction second = QueryCompiler::beginTransaction(*db, branch, Isolation::Serializable);
            exec("update t set x = x + 100 where k = 1;", &first, branch);
            exec("update t set x = x + 100 where k = 2;", &second, branch);
            QueryCompiler::commitTransaction(*db, first);
            expectError("40001", [&] { QueryCompiler::commitTransaction(*db, second); });
            EXPECT_EQ(query("select k , x from t where k > 1;", nullptr, branch), before);
            EXPECT_EQ(x(1, nullptr, branch), branch == "b" ? "(210)" : "(110)");
        }
        EXPECT_EQ(db->_branches.size(), 2u);
    }

    // every kind of write of another statement counts, however the transaction read the table
    TEST_F(TransactionTest, SerializableChecksEveryReadAndWrite) {
        exec("create table u ( k integer not null , x integer not null );");
        exec("create table log ( n bigint );");
        const std::vector<std::string> reads = {
            "select x from t where k = 1;",
            "select t.x from t , u where t.k = u.k;",
            "select k from u where k = (select max(k) from t);",
            "select s.k from (select k from t) s;",
            "with c as (select k from t) select k from c;",
            "with recursive c(n) as (select 1 union all select n + 1 from c , t where n = k and n < 3) select n from c;",
            "select k from u union all select k from t;",
            "select k from t order by k limit 1;",
            "insert into log select count(*) from t;",
            "update t set x = 5 where k = 77;",
            "delete from t where k = 77;",
        };
        int key = 100;
        for (auto & read : reads) {
            for (const std::string write : {"insert", "update", "delete"}) {
                SCOPED_TRACE(read + " against " + write);
                ++key;
                exec("insert into t ( k , x ) values ( " + std::to_string(key) + " , 1 );");
                Transaction t = QueryCompiler::beginTransaction(*db, "main", Isolation::Serializable);
                query(read, &t);
                EXPECT_EQ(t.reads.count("t"), 1u);
                exec("insert into u ( k , x ) values ( 1 , 1 );", &t);
                if (write == "insert") exec("insert into t ( k , x ) values ( 99 , 1 );");
                if (write == "update") exec("update t set x = 2 where k = " + std::to_string(key) + ";");
                if (write == "delete") exec("delete from t where k = " + std::to_string(key) + ";");
                expectError("40001", [&] { QueryCompiler::commitTransaction(*db, t); });
            }
        }
        EXPECT_EQ(query("select k from u;").size(), 0u);
        EXPECT_EQ(query("select n from log;").size(), 0u);

        // a column added since is a change of what SELECT * reads
        Transaction t = QueryCompiler::beginTransaction(*db, "main", Isolation::Serializable);
        query("select * from t;", &t);
        exec("insert into u ( k , x ) values ( 1 , 1 );", &t);
        exec("alter table t add column y integer default 0;");
        expectError("40001", [&] { QueryCompiler::commitTransaction(*db, t); });
    }

    TEST_F(TransactionTest, SerializableCommitsWithoutConflict) {
        exec("create table u ( k integer not null , x integer not null );");
        // reads of tables nobody else wrote, and writes without reads
        Transaction first = QueryCompiler::beginTransaction(*db, "main", Isolation::Serializable);
        Transaction second = QueryCompiler::beginTransaction(*db, "main", Isolation::Serializable);
        exec("update t set x = 11 where k = 1;", &first);
        exec("insert into u ( k , x ) values ( 1 , 1 );", &first);
        exec("insert into u ( k , x ) values ( 2 , 2 );", &second);
        QueryCompiler::commitTransaction(*db, first);
        QueryCompiler::commitTransaction(*db, second);
        EXPECT_EQ(query("select k from u;"), (std::vector<std::string>{"(1)", "(2)"}));
        // one that only reads is serializable at its BEGIN
        Transaction reader = QueryCompiler::beginTransaction(*db, "main", Isolation::Serializable);
        exec("update t set x = 12 where k = 1;");
        EXPECT_EQ(x(1, &reader), "(11)");
        QueryCompiler::commitTransaction(*db, reader);
        // writes of another branch, and those before the BEGIN, do not matter
        exec("create branch b from main;");
        Transaction last = QueryCompiler::beginTransaction(*db, "main", Isolation::Serializable);
        exec("update t version b set x = 0;");
        exec("update t set x = x + 1 where k = 1;", &last);
        QueryCompiler::commitTransaction(*db, last);
        EXPECT_EQ(x(1), "(13)");
    }

    TEST_F(TransactionTest, SerializableReadsItsBranchOnly) {
        exec("create branch b from main;");
        Transaction t = QueryCompiler::beginTransaction(*db, "main", Isolation::Serializable);
        EXPECT_EQ(query("select x from t version main where k = 1;", &t), (std::vector<std::string>{"(10)"}));
        expectError("0A000", [&] { query("select x from t version b;", &t); });
        expectError("0A000", [&] { query("select branch , sum(x) from t version all group by branch;", &t); });
        QueryCompiler::rollbackTransaction(*db, t);
    }

    TEST_F(TransactionTest, SerializableEqualsTheOrderOfCommits) {
        int commits = 0, aborts = 0, skewed = 0, ignoredCommits = 0, ignoredAborts = 0;
        for (unsigned seed = 1; seed <= 12; ++seed) {
            EXPECT_TRUE(serialEquivalent(Isolation::Serializable, seed, commits, aborts)) << "seed " << seed;
            skewed += !serialEquivalent(Isolation::Snapshot, seed, ignoredCommits, ignoredAborts);
        }
        EXPECT_GT(commits, 0);
        EXPECT_GT(aborts, 0);
        EXPECT_GT(skewed, 0); // the comparison finds the anomalies of snapshot isolation
        std::cout << "[          ] serializable: " << commits << " commits, " << aborts << " aborts; snapshot isolation: "
                  << ignoredCommits << " commits, " << ignoredAborts << " aborts, " << skewed << " of 12 runs not serial\n";
    }

    // two rows of which at least one stays 1: from several threads at once, each clears one only while both are set
    TEST_F(TransactionTest, SerializableKeepsAnInvariant) {
        exec("create table d ( k integer not null , x integer not null );");
        exec("insert into d ( k , x ) values ( 0 , 1 );");
        exec("insert into d ( k , x ) values ( 1 , 1 );");
        std::atomic<int> violations(0), errors(0);
        std::vector<std::thread> pool;
        for (int w = 0; w < 4; ++w) {
            pool.emplace_back([&, w]() {
                for (int i = 0; i < 25; ++i) {
                    Transaction t = QueryCompiler::beginTransaction(*db, "main", Isolation::Serializable);
                    try {
                        const std::string sum = query("select sum(x) from d;", &t).at(0), key = std::to_string(w % 2);
                        if (sum == "(0)") ++violations;
                        exec("update d set x = " + std::string(sum == "(2)" ? "0" : "1") + " where k = " + key + ";", &t);
                        QueryCompiler::commitTransaction(*db, t);
                    } catch (const TransactionError & e) {
                        if (e.sqlState != "40001") ++errors;
                    } catch (const std::exception &) {
                        ++errors;
                    }
                }
            });
        }
        for (auto & thread : pool) thread.join();
        EXPECT_EQ(violations, 0);
        EXPECT_EQ(errors, 0);
        EXPECT_NE(query("select sum(x) from d;").at(0), "(0)");
        EXPECT_EQ(db->_branches.size(), 1u);
    }

}
