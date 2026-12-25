// statements that fail leave no writes (Journal), and the write-ahead log of a data directory brings a database back after it ends (Wal): its records, checkpoints, transactions, torn ends and lock

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unistd.h>

#include "foundations/Journal.hpp"
#include "foundations/Wal.hpp"
#include "foundations/version_management.hpp"
#include "runtime/SqlTuple.hpp"
#include "runtime/SqlValues.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class WalTest : public ::testing::Test {
    protected:
        void SetUp() override {
            char path[] = "/tmp/tardisdb-wal-test-XXXXXX";
            ASSERT_NE(mkdtemp(path), nullptr);
            directory = path;
        }

        void TearDown() override {
            db.reset();
            std::filesystem::remove_all(directory);
        }

        /// Opens the data directory, as a start after the database ended
        void reopen() {
            db.reset();
            db = Wal::open(directory);
        }

        void exec(const std::string & sql, const std::string & branch = "master", const QueryCompiler::Transaction * transaction = nullptr) {
            QueryCompiler::execute(sql, *db, branch, [](Native::Sql::SqlTuple *) { }, nullptr, transaction);
        }

        rows_t query(const std::string & sql, const std::string & branch = "master") {
            rows_t rows;
            std::mutex mutex;
            QueryCompiler::execute(sql, *db, branch, [&](Native::Sql::SqlTuple * tuple) {
                std::lock_guard<std::mutex> lock(mutex);
                rows.push_back(Native::Sql::toString(*tuple));
            });
            std::sort(rows.begin(), rows.end());
            return rows;
        }

        std::string error(const std::string & sql, const std::string & branch = "master", const QueryCompiler::Transaction * transaction = nullptr) {
            try {
                exec(sql, branch, transaction);
            } catch (const std::exception & e) {
                return e.what();
            }
            return "";
        }

        /// \returns The results of the queries, one after the other
        std::vector<rows_t> results(const std::vector<std::string> & queries) {
            std::vector<rows_t> all;
            for (auto & sql : queries) all.push_back(query(sql));
            return all;
        }

        std::vector<std::string> files() {
            std::vector<std::string> names;
            for (auto & entry : std::filesystem::directory_iterator(directory)) names.push_back(entry.path().filename().string());
            std::sort(names.begin(), names.end());
            return names;
        }

        std::string directory;
        std::unique_ptr<Database> db;
    };

    TEST_F(WalTest, AtomicStatements) {
        db = std::make_unique<Database>();
        exec("CREATE TABLE t ( id integer PRIMARY KEY, v integer );");
        exec("INSERT INTO t VALUES (1, 0), (2, 0), (50, 0);");
        const rows_t before{"(1, 0)", "(2, 0)", "(50, 0)"};
        // the first row takes 25, the second fails on the key of the third
        EXPECT_NE(error("UPDATE t SET id = id * 25;"), "");
        EXPECT_EQ(query("SELECT * FROM t;"), before);
        EXPECT_NE(error("UPDATE t SET v = 10 / (id - 50);"), "");
        EXPECT_EQ(query("SELECT * FROM t;"), before);
        EXPECT_NE(error("DELETE FROM t WHERE 10 / (id - 50) < 100;"), "");
        EXPECT_EQ(query("SELECT * FROM t;"), before);

        // in a branch, which keeps what earlier statements wrote; the lists of written tuples are as before
        exec("CREATE BRANCH b FROM master;");
        exec("UPDATE t VERSION b SET v = 7 WHERE id = 1;");
        Table & t = *db->getTable("t");
        const ident_t ident = db->getIdent(db->_branchMapping.at("b"));
        const size_t written = t._writes[ident].size();
        EXPECT_NE(error("UPDATE t VERSION b SET id = id * 25, v = 9;"), "");
        EXPECT_NE(error("DELETE FROM t VERSION b WHERE 10 / (id - 50) < 100;"), "");
        EXPECT_EQ(t._writes[ident].size(), written);
        EXPECT_EQ(query("SELECT * FROM t VERSION b;"), (rows_t{"(1, 7)", "(2, 0)", "(50, 0)"}));
        EXPECT_EQ(query("SELECT * FROM t;"), before);
        EXPECT_EQ(query("SELECT * FROM DIFF(t VERSION master, t VERSION b);").size(), 2u);
    }

    TEST_F(WalTest, AtomicCascades) {
        db = std::make_unique<Database>();
        exec("CREATE TABLE p ( id integer PRIMARY KEY, name text );");
        exec("INSERT INTO p VALUES (1, 'one'), (2, 'two'), (3, 'three');");
        exec("CREATE TABLE c ( id integer NOT NULL, pid integer REFERENCES p ON DELETE CASCADE ON UPDATE CASCADE );");
        exec("CREATE TABLE kept ( pid integer REFERENCES p ON DELETE RESTRICT ON UPDATE RESTRICT );");
        exec("INSERT INTO c VALUES (10, 1), (20, 2), (30, 3);");
        exec("INSERT INTO kept VALUES (3);");
        exec("CREATE BRANCH b FROM master;");
        for (const std::string branch : {"master", "b"}) {
            // the cascades of the rows before the restricted one are undone with them
            EXPECT_NE(error("DELETE FROM p;", branch), "");
            EXPECT_NE(error("UPDATE p SET id = id + 10;", branch), "");
            EXPECT_EQ(query("SELECT id FROM p;", branch), (rows_t{"(1)", "(2)", "(3)"}));
            EXPECT_EQ(query("SELECT id, pid FROM c;", branch), (rows_t{"(10, 1)", "(20, 2)", "(30, 3)"}));
        }
        exec("DELETE FROM kept;");
        exec("UPDATE p SET id = id + 10;");
        EXPECT_EQ(query("SELECT pid FROM c;"), (rows_t{"(11)", "(12)", "(13)"}));
    }

    TEST_F(WalTest, Recovery) {
        db = Wal::open(directory);
        exec("CREATE TABLE t ( id integer PRIMARY KEY, n numeric(8, 2), s text, a integer[], d date, f lambda(float8 -> float8) );");
        exec("INSERT INTO t VALUES (1, 1.5, 'short', '{1,2}', '2025-01-02', lambda(x)(x * 2)), "
             "(2, 2.25, 'a text that is too long for the place of a value', ARRAY[3, NULL], '2025-03-04', lambda(x)(x + 1)), "
             "(3, NULL, NULL, NULL, NULL, NULL);");
        exec("CREATE TABLE c ( id integer NOT NULL, ref integer REFERENCES t ON DELETE CASCADE );");
        exec("INSERT INTO c VALUES (10, 1), (20, 2), (30, 3);");
        exec("CREATE BRANCH b FROM master;");
        exec("UPDATE t VERSION b SET s = 'in b', n = n + 1 WHERE id <= 2;");
        exec("INSERT INTO t VERSION b VALUES (4, 4, 'four', '{}', '2025-05-06', lambda(x)(x - 4));");
        exec("UPDATE t SET s = s || '!' WHERE id = 1;");
        exec("DELETE FROM t WHERE id = 3;");
        exec("CREATE BRANCH c FROM b;");
        exec("DELETE FROM t VERSION c WHERE id = 4;");
        exec("ALTER TABLE t VERSION b ADD COLUMN w integer DEFAULT 5;");
        exec("UPDATE t VERSION b SET w = 6 WHERE id = 1;");
        exec("CREATE INDEX ON t (s);");
        EXPECT_NE(error("INSERT INTO t VALUES (1, 0, 'duplicate', NULL, NULL, NULL);"), "");
        exec("MERGE BRANCH c INTO b;");
        exec("ALTER TABLE t VERSION c ALTER COLUMN n TYPE text;");
        QueryCompiler::setSetting("alter_column_type", "lazy");
        exec("ALTER TABLE c ALTER COLUMN id TYPE bigint;");
        QueryCompiler::setSetting("alter_column_type", "eager");
        exec("UPDATE c SET id = id + 1;");
        char csv[] = "/tmp/tardisdb-wal-copy-XXXXXX";
        const int fd = mkstemp(csv);
        ASSERT_GE(fd, 0);
        const std::string text = "40,1\n50,2\n";
        ASSERT_EQ(write(fd, text.data(), text.size()), static_cast<ssize_t>(text.size()));
        close(fd);
        exec(std::string("COPY c FROM '") + csv + "' WITH (FORMAT csv);");
        std::remove(csv); // the log holds the rows
        exec("DROP BRANCH c;");

        const std::vector<std::string> queries = {
            "SELECT id, n, s, a, d, f(10) FROM t;", "SELECT id, n, s, a, d, w, f(10) FROM t VERSION b;", "SELECT id, ref FROM c;",
            "SELECT id, s FROM t WHERE s = 'short!';"};
        const auto expected = results(queries);
        EXPECT_EQ(expected[0], (rows_t{"(1, 1.50, short!, {1,2}, 2025-01-02, 20)",
                                       "(2, 2.25, a text that is too long for the place of a value, {3,NULL}, 2025-03-04, 11)"}));
        reopen();
        EXPECT_EQ(results(queries), expected);
        EXPECT_EQ(error("INSERT INTO t VALUES (2, 0, 'duplicate', NULL, NULL, NULL);"), "duplicate key value violates unique constraint \"t_pkey\": key (id)=(2) already exists");

        // a checkpoint, then more of the log; both survive
        exec("CHECKPOINT;");
        EXPECT_EQ(files(), (std::vector<std::string>{"lock", "snapshot.1", "wal.1"}));
        exec("UPDATE t SET n = 9 WHERE id = 2;");
        exec("INSERT INTO c VALUES (60, 2);");
        const auto later = results(queries);
        reopen();
        EXPECT_EQ(results(queries), later);
        exec("CHECKPOINT;");
        reopen();
        EXPECT_EQ(results(queries), later);
        EXPECT_EQ(files(), (std::vector<std::string>{"lock", "snapshot.2", "wal.2"}));
    }

    TEST_F(WalTest, Transactions) {
        db = Wal::open(directory);
        exec("CREATE TABLE k ( id integer PRIMARY KEY, v integer );");
        exec("INSERT INTO k VALUES (1, 1), (2, 2);");
        auto committed = QueryCompiler::beginTransaction(*db, "master");
        exec("UPDATE k SET v = 10 WHERE id = 1;", "master", &committed);
        exec("INSERT INTO k VALUES (3, 3);", "master", &committed);
        QueryCompiler::commitTransaction(*db, committed);
        auto rolledBack = QueryCompiler::beginTransaction(*db, "master");
        exec("INSERT INTO k VALUES (4, 4);", "master", &rolledBack);
        QueryCompiler::rollbackTransaction(*db, rolledBack);
        // a commit that conflicts with a write since its begin commits nothing, also when replayed
        auto conflicting = QueryCompiler::beginTransaction(*db, "master");
        exec("UPDATE k SET v = 20 WHERE id = 2;", "master", &conflicting);
        exec("UPDATE k SET v = 21 WHERE id = 2;");
        EXPECT_THROW(QueryCompiler::commitTransaction(*db, conflicting), QueryCompiler::TransactionError);
        // so does a serializable one that read what another wrote, though they wrote different tuples
        auto stale = QueryCompiler::beginTransaction(*db, "master", QueryCompiler::Isolation::Serializable);
        exec("UPDATE k SET v = 30 WHERE id = 3;", "master", &stale);
        exec("UPDATE k SET v = 10 WHERE id = 1;");
        EXPECT_THROW(QueryCompiler::commitTransaction(*db, stale), QueryCompiler::TransactionError);
        // open when the database ends: its writes are lost
        auto open = QueryCompiler::beginTransaction(*db, "master");
        exec("UPDATE k SET v = 99;", "master", &open);
        exec("INSERT INTO k VALUES (5, 5);", "master", &open);
        EXPECT_NE(error("CHECKPOINT;"), "");
        exec("INSERT INTO k VALUES (6, 6);");
        const rows_t expected{"(1, 10)", "(2, 21)", "(3, 3)", "(6, 6)"};
        EXPECT_EQ(query("SELECT * FROM k;"), expected);
        reopen();
        EXPECT_EQ(query("SELECT * FROM k;"), expected);
        for (auto & [id, branch] : db->_branches) EXPECT_FALSE(branch->transaction) << branch->name;
        // the rollback of the open transaction is in the log for the next start
        auto again = QueryCompiler::beginTransaction(*db, "master");
        exec("INSERT INTO k VALUES (7, 7);", "master", &again);
        QueryCompiler::commitTransaction(*db, again);
        reopen();
        EXPECT_EQ(query("SELECT id FROM k;"), (rows_t{"(1)", "(2)", "(3)", "(6)", "(7)"}));
        exec("CHECKPOINT;");
    }

    TEST_F(WalTest, DeadRows) {
        db = Wal::open(directory);
        exec("CREATE TABLE q ( x integer NOT NULL, y text NOT NULL );");
        exec("CREATE BRANCH b FROM master;");
        Table & q = *db->getTable("q");
        for (const std::string branch : {"master", "b"}) {
            // the inserts of a statement that fails: their tids stay taken by rows no branch contains
            Journal journal(*db, true);
            QueryContext context(*db);
            context.executionContext.branchId = db->_branchMapping.at(branch);
            for (int i = 0; i < 3; ++i) {
                std::vector<Native::Sql::value_op_t> values;
                values.push_back(Native::Sql::Value::castString(std::to_string(i), Sql::getIntegerTy(false)));
                values.push_back(Native::Sql::Value::castString("dead", Sql::getTextTy(false)));
                Native::Sql::SqlTuple tuple(std::move(values));
                insert_tuple(tuple, q, context);
            }
            Wal::append(*db, journal.rollback());
        }
        EXPECT_EQ(q._version_mgmt_column.size(), 6u);
        exec("INSERT INTO q VALUES (100, 'after');");
        exec("UPDATE q SET y = 'changed' WHERE x = 100;");
        exec("INSERT INTO q VERSION b VALUES (200, 'b');");
        exec("CREATE BRANCH later FROM b;");
        const rows_t master{"(100, changed)"}, b{"(200, b)"};
        EXPECT_EQ(query("SELECT * FROM q;"), master);
        EXPECT_EQ(query("SELECT * FROM q VERSION b;"), b);
        EXPECT_EQ(query("SELECT * FROM q VERSION later;"), b);
        reopen();
        EXPECT_EQ(db->getTable("q")->_version_mgmt_column.size(), 8u);
        EXPECT_EQ(query("SELECT * FROM q;"), master);
        EXPECT_EQ(query("SELECT * FROM q VERSION b;"), b);
        EXPECT_EQ(query("SELECT * FROM q VERSION later;"), b);
        exec("UPDATE q VERSION b SET y = 'b again' WHERE x = 200;");
        reopen();
        EXPECT_EQ(query("SELECT * FROM q VERSION b;"), (rows_t{"(200, b again)"}));
    }

    TEST_F(WalTest, FollowUps) {
        db = Wal::open(directory);
        exec("CREATE TABLE p ( id integer PRIMARY KEY, price text );");
        exec("INSERT INTO p VALUES (1, '10'), (2, 'abc');");
        exec("CREATE BRANCH b FROM master;");
        // the conversion fails in its follow-ups, when it runs and when it is replayed
        EXPECT_NE(error("ALTER TABLE p VERSION b ALTER COLUMN price TYPE integer;"), "");
        exec("UPDATE p VERSION b SET price = '20' WHERE id = 2;");
        exec("ALTER TABLE p VERSION b ALTER COLUMN price TYPE integer;");
        exec("UPDATE p VERSION b SET price = price + 1;");
        const rows_t b{"(1, 11)", "(2, 21)"};
        EXPECT_EQ(query("SELECT * FROM p VERSION b;"), b);
        reopen();
        EXPECT_EQ(query("SELECT * FROM p VERSION b;"), b);
        EXPECT_EQ(query("SELECT * FROM p;"), (rows_t{"(1, 10)", "(2, abc)"}));
    }

    TEST_F(WalTest, TornEnd) {
        db = Wal::open(directory);
        exec("CREATE TABLE t ( id integer NOT NULL );");
        exec("INSERT INTO t VALUES (1);");
        exec("INSERT INTO t VALUES (2);");
        db.reset();
        const std::string log = directory + "/wal.0";
        const auto size = std::filesystem::file_size(log);
        // the last record lost its end in a crash
        std::filesystem::resize_file(log, size - 3);
        reopen();
        EXPECT_EQ(query("SELECT id FROM t;"), (rows_t{"(1)"}));
        exec("INSERT INTO t VALUES (3);");
        reopen();
        EXPECT_EQ(query("SELECT id FROM t;"), (rows_t{"(1)", "(3)"}));
        // a record whose bytes changed ends the log as well
        db.reset();
        {
            std::fstream file(log, std::ios::in | std::ios::out | std::ios::binary);
            file.seekp(-2, std::ios::end);
            file.put('\x7f');
        }
        reopen();
        EXPECT_EQ(query("SELECT id FROM t;"), (rows_t{"(1)"}));
    }

    TEST_F(WalTest, Directory) {
        db = std::make_unique<Database>();
        EXPECT_NE(error("CHECKPOINT;"), "");
        db = Wal::open(directory);
        EXPECT_THROW(Wal::open(directory), std::runtime_error); // in use
        exec("CREATE TABLE t ( id integer NOT NULL );");
        exec("INSERT INTO t VALUES (1);");
        // \load: the loaded database replaces the one of the directory, as its checkpoint
        auto loaded = std::make_unique<Database>();
        QueryCompiler::execute("CREATE TABLE other ( x integer );", *loaded, "master", [](Native::Sql::SqlTuple *) { });
        Wal::replace(*db, *loaded);
        db = std::move(loaded);
        exec("INSERT INTO other VALUES (5);");
        reopen();
        EXPECT_EQ(db->getTable("t"), nullptr);
        EXPECT_EQ(query("SELECT x FROM other;"), (rows_t{"(5)"}));
        // a log of a generation without its snapshot is refused
        db.reset();
        std::ofstream(directory + "/wal.7") << "x";
        EXPECT_THROW(Wal::open(directory), std::runtime_error);
    }

} // namespace
