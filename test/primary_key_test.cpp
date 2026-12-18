// primary keys: an index in every branch that keeps the keys unique per branch, in inserts, updates, merges, transactions and snapshots, and that plans use

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <unistd.h>

#include "foundations/ForeignKeys.hpp"
#include "foundations/PrimaryKeys.hpp"
#include "foundations/Snapshot.hpp"
#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class PrimaryKeyTest : public ::testing::Test {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            exec("CREATE TABLE t ( id integer, name text, PRIMARY KEY (id) );");
            exec("INSERT INTO t VALUES (1, 'one'), (2, 'two'), (3, 'three');");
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

        std::string error(const std::string & sql, const std::string & branch = "master") {
            try {
                exec(sql, branch);
            } catch (const std::exception & e) {
                return e.what();
            }
            return "";
        }

        /// \returns Whether the statement fails with a duplicate key
        bool duplicates(const std::string & sql, const std::string & branch = "master") {
            try {
                exec(sql, branch);
            } catch (const PrimaryKeys::Violation &) {
                return true;
            }
            return false;
        }

        /// \returns The plan of EXPLAIN
        std::string plan(const std::string & sql) {
            rows_t plans = query("EXPLAIN " + sql);
            return plans.empty() ? std::string() : plans.front();
        }

        static bool has(const std::string & text, const std::string & part) { return text.find(part) != std::string::npos; }

        branch_id_t branch(const std::string & name) { return db->_branchMapping.at(name); }

        std::unique_ptr<Database> db;
    };

    TEST_F(PrimaryKeyTest, Declarations) {
        Table & t = *db->getTable("t");
        EXPECT_EQ(t.primaryKeyName(), "t_pkey");
        ASSERT_NE(t.getIndex(t.primaryKeyColumns(), master_branch_id), nullptr);
        EXPECT_EQ(t.getIndex(t.primaryKeyColumns(), master_branch_id)->name, "t_pkey");
        // the columns of the key are NOT NULL, also when PRIMARY KEY ( ... ) names them
        EXPECT_FALSE(t.getCI("id")->type.nullable);
        EXPECT_NE(error("INSERT INTO t VALUES (NULL, 'none');"), "");

        exec("CREATE TABLE pair ( a integer, b text, c integer, CONSTRAINT pair_key PRIMARY KEY (a, b) );");
        Table & pair = *db->getTable("pair");
        EXPECT_EQ(pair.primaryKeyName(), "pair_key");
        EXPECT_EQ(pair.primaryKeyColumns(), (std::vector<size_t>{0, 1}));
        EXPECT_NE(pair.getIndex(std::vector<size_t>{0, 1}, master_branch_id), nullptr);
        exec("CREATE TABLE inline ( id integer PRIMARY KEY, v integer );");
        EXPECT_EQ(db->getTable("inline")->primaryKeyName(), "inline_pkey");

        EXPECT_NE(error("CREATE TABLE twice ( a integer, PRIMARY KEY (a, a) );"), "");
        EXPECT_NE(error("CREATE TABLE arrays ( a integer[], PRIMARY KEY (a) );"), "");
        EXPECT_EQ(error("CREATE TABLE named ( a integer, CONSTRAINT t_pkey PRIMARY KEY (a) );"), "constraint \"t_pkey\" already exists");
    }

    TEST_F(PrimaryKeyTest, Inserts) {
        EXPECT_EQ(error("INSERT INTO t VALUES (2, 'again');"), "duplicate key value violates unique constraint \"t_pkey\": key (id)=(2) already exists");
        // the rows of a statement are checked together: none is inserted
        EXPECT_TRUE(duplicates("INSERT INTO t VALUES (4, 'four'), (5, 'five'), (4, 'four again');"));
        EXPECT_TRUE(duplicates("INSERT INTO t VALUES (6, 'six'), (1, 'one again');"));
        exec("CREATE TABLE source ( id integer, name text );");
        exec("INSERT INTO source VALUES (7, 'seven'), (3, 'three again');");
        EXPECT_TRUE(duplicates("INSERT INTO t SELECT id, name FROM source;"));
        EXPECT_EQ(query("SELECT id FROM t;"), (rows_t{"(1)", "(2)", "(3)"}));
        // a deleted key is free again
        exec("DELETE FROM t WHERE id = 2;");
        exec("INSERT INTO t VALUES (2, 'two again');");
        EXPECT_EQ(query("SELECT name FROM t WHERE id = 2;"), (rows_t{"(two again)"}));

        exec("CREATE TABLE pair ( a integer, b text, PRIMARY KEY (a, b) );");
        exec("INSERT INTO pair VALUES (1, 'x'), (1, 'y'), (2, 'x');");
        EXPECT_EQ(error("INSERT INTO pair VALUES (1, 'y');"), "duplicate key value violates unique constraint \"pair_pkey\": key (a, b)=(1, y) already exists");
    }

    TEST_F(PrimaryKeyTest, Copy) {
        char path[] = "/tmp/tardisdb-primary-key-copy-XXXXXX";
        const int fd = mkstemp(path);
        ASSERT_GE(fd, 0);
        auto write = [&](const std::string & text) {
            ASSERT_EQ(ftruncate(fd, 0), 0);
            ASSERT_EQ(pwrite(fd, text.data(), text.size(), 0), static_cast<ssize_t>(text.size()));
        };
        write("4,four\n5,five\n");
        exec(std::string("COPY t FROM '") + path + "' WITH (FORMAT csv);");
        write("6,six\n6,six again\n");
        EXPECT_TRUE(duplicates(std::string("COPY t FROM '") + path + "' WITH (FORMAT csv);"));
        write("7,seven\n1,one again\n");
        EXPECT_TRUE(duplicates(std::string("COPY t FROM '") + path + "' WITH (FORMAT csv);"));
        close(fd);
        std::remove(path);
        EXPECT_EQ(query("SELECT count(*) FROM t;"), (rows_t{"(5)"}));
    }

    TEST_F(PrimaryKeyTest, Updates) {
        EXPECT_TRUE(duplicates("UPDATE t SET id = 3 WHERE id = 1;"));
        exec("UPDATE t SET name = 'uno' WHERE id = 1;"); // the key stays
        exec("UPDATE t SET id = 10 WHERE id = 1;");
        exec("INSERT INTO t VALUES (1, 'one again');");
        EXPECT_EQ(query("SELECT id, name FROM t;"), (rows_t{"(1, one again)", "(10, uno)", "(2, two)", "(3, three)"}));
        EXPECT_TRUE(duplicates("UPDATE t SET id = 10 WHERE id = 2;", "master"));
    }

    TEST_F(PrimaryKeyTest, Branches) {
        exec("CREATE BRANCH b FROM master;");
        // the fork inherits the index, and each branch keeps its own keys unique
        Table & t = *db->getTable("t");
        ASSERT_NE(t.getIndex(t.primaryKeyColumns(), branch("b")), nullptr);
        EXPECT_TRUE(duplicates("INSERT INTO t VALUES (1, 'one in b');", "b"));
        exec("INSERT INTO t VALUES (4, 'four in b');", "b");
        exec("INSERT INTO t VALUES (4, 'four in master');");
        exec("DELETE FROM t WHERE id = 2;", "b");
        exec("INSERT INTO t VALUES (2, 'two in b');", "b");
        EXPECT_TRUE(duplicates("INSERT INTO t VALUES (2, 'two again');"));
        EXPECT_EQ(error("INSERT INTO t VALUES (3, 'x');", "b"), "duplicate key value violates unique constraint \"t_pkey\": key (id)=(3) already exists in branch b");
        EXPECT_EQ(query("SELECT id, name FROM t;", "b"), (rows_t{"(1, one)", "(2, two in b)", "(3, three)", "(4, four in b)"}));
        EXPECT_EQ(query("SELECT id, name FROM t;"), (rows_t{"(1, one)", "(2, two)", "(3, three)", "(4, four in master)"}));
        // a table created after the branch has its index there too
        exec("CREATE TABLE later ( id integer PRIMARY KEY );");
        exec("INSERT INTO later VALUES (1);", "b");
        EXPECT_TRUE(duplicates("INSERT INTO later VALUES (1);", "b"));
        exec("INSERT INTO later VALUES (1);");
    }

    TEST_F(PrimaryKeyTest, Merges) {
        // both branches insert key 4: a conflict, nothing is merged
        exec("CREATE BRANCH b FROM master;");
        exec("INSERT INTO t VALUES (4, 'four in b'), (5, 'five in b');", "b");
        exec("INSERT INTO t VALUES (4, 'four in master');");
        const std::string message = error("MERGE BRANCH b INTO master;");
        EXPECT_TRUE(has(message, "primary key t_pkey: key (id)=(4) is held by tuple")) << message;
        EXPECT_EQ(query("SELECT id FROM t;"), (rows_t{"(1)", "(2)", "(3)", "(4)"}));
        // the branch makes way: it deletes its row and takes another key
        exec("UPDATE t SET id = 6 WHERE id = 4;", "b");
        exec("MERGE BRANCH b INTO master;");
        EXPECT_EQ(query("SELECT id, name FROM t;"), (rows_t{"(1, one)", "(2, two)", "(3, three)", "(4, four in master)", "(5, five in b)", "(6, four in b)"}));

        // a key the branch frees and gives another row
        exec("CREATE BRANCH c FROM master;");
        exec("DELETE FROM t WHERE id = 1;", "c");
        exec("UPDATE t SET id = 1 WHERE id = 2;", "c");
        exec("MERGE BRANCH c INTO master;");
        EXPECT_EQ(query("SELECT id, name FROM t;"), (rows_t{"(1, two)", "(3, three)", "(4, four in master)", "(5, five in b)", "(6, four in b)"}));

        // an update in the branch to a key that the target took since
        exec("CREATE BRANCH d FROM master;");
        exec("UPDATE t SET id = 7 WHERE id = 3;", "d");
        exec("INSERT INTO t VALUES (7, 'seven');");
        EXPECT_TRUE(has(error("MERGE BRANCH d INTO master;"), "key (id)=(7) is held by tuple"));
    }

    TEST_F(PrimaryKeyTest, Transactions) {
        auto first = QueryCompiler::beginTransaction(*db, "master");
        auto second = QueryCompiler::beginTransaction(*db, "master");
        exec("INSERT INTO t VALUES (4, 'first');", "master", &first);
        exec("INSERT INTO t VALUES (4, 'second');", "master", &second);
        QueryCompiler::commitTransaction(*db, first);
        std::string message;
        try {
            QueryCompiler::commitTransaction(*db, second);
        } catch (const std::exception & e) {
            message = e.what();
        }
        EXPECT_TRUE(has(message, "primary key t_pkey")) << message;
        EXPECT_EQ(query("SELECT name FROM t WHERE id = 4;"), (rows_t{"(first)"}));
    }

    TEST_F(PrimaryKeyTest, Plans) {
        // an equality on the key reads the candidates of the index
        std::string p = plan("SELECT name FROM t WHERE id = 2;");
        EXPECT_TRUE(has(p, "Index Scan") && has(p, "t_pkey")) << p;
        EXPECT_EQ(query("SELECT name FROM t WHERE id = 2;"), (rows_t{"(two)"}));

        exec("CREATE TABLE line ( o integer, n integer, v integer, PRIMARY KEY (o, n) );");
        std::string values;
        for (int o = 0; o < 100; ++o) {
            for (int n = 0; n < 20; ++n) values += std::string(values.empty() ? "" : ", ") + "(" + std::to_string(o) + ", " + std::to_string(n) + ", " + std::to_string(o * 100 + n) + ")";
        }
        exec("INSERT INTO line VALUES " + values + ";");
        // only all columns of the key probe the index
        p = plan("SELECT v FROM line WHERE o = 42 AND n = 7;");
        EXPECT_TRUE(has(p, "Index Scan") && has(p, "line_pkey")) << p;
        EXPECT_EQ(query("SELECT v FROM line WHERE o = 42 AND n = 7;"), (rows_t{"(4207)"}));
        EXPECT_FALSE(has(plan("SELECT v FROM line WHERE o = 42;"), "Index Scan"));
        EXPECT_EQ(query("SELECT count(*) FROM line WHERE o = 42;"), (rows_t{"(20)"}));

        // a join on all columns of the key looks them up
        exec("CREATE TABLE wanted ( o integer, n integer );");
        exec("INSERT INTO wanted VALUES (1, 2), (99, 19), (5, 30);");
        const std::string join = "SELECT wanted.o, line.v FROM wanted, line WHERE wanted.o = line.o AND wanted.n = line.n;";
        p = plan(join);
        EXPECT_TRUE(has(p, "Index Join") && has(p, "line_pkey")) << p;
        EXPECT_EQ(query(join), (rows_t{"(1, 102)", "(99, 9919)"}));

        // an index of several columns that CREATE INDEX makes
        exec("CREATE INDEX line_nv ON line (n, v);");
        p = plan("SELECT o FROM line WHERE n = 3 AND v = 503;");
        EXPECT_TRUE(has(p, "line_nv")) << p;
        EXPECT_EQ(query("SELECT o FROM line WHERE n = 3 AND v = 503;"), (rows_t{"(5)"}));
    }

    TEST_F(PrimaryKeyTest, ForeignKeysUseTheIndex) {
        exec("CREATE TABLE c ( id integer, tid integer REFERENCES t );");
        exec("INSERT INTO c VALUES (10, 1), (11, 2);");
        EXPECT_THROW(exec("INSERT INTO c VALUES (12, 9);"), ForeignKeys::Violation);
        // the references were looked up in the index of the primary key, without a map of all versions of t
        EXPECT_TRUE(db->getTable("t")->_keyMaps.empty());
    }

    TEST_F(PrimaryKeyTest, Snapshots) {
        exec("CREATE TABLE pair ( a integer, b text, CONSTRAINT pair_key PRIMARY KEY (a, b) );");
        exec("INSERT INTO pair VALUES (1, 'x'), (1, 'y');");
        exec("CREATE BRANCH b FROM master;");
        exec("INSERT INTO t VALUES (4, 'four in b');", "b");
        char path[] = "/tmp/tardisdb-primary-key-test-XXXXXX";
        const int fd = mkstemp(path);
        ASSERT_GE(fd, 0);
        close(fd);
        Snapshot::store(*db, path);
        db = Snapshot::load(path);
        std::remove(path);
        EXPECT_EQ(db->getTable("pair")->primaryKeyName(), "pair_key");
        EXPECT_TRUE(duplicates("INSERT INTO pair VALUES (1, 'y');"));
        EXPECT_TRUE(duplicates("INSERT INTO t VALUES (4, 'again');", "b"));
        exec("INSERT INTO t VALUES (4, 'four in master');");
        EXPECT_TRUE(has(plan("SELECT name FROM t WHERE id = 4;"), "t_pkey"));
    }

    TEST_F(PrimaryKeyTest, ColumnsStay) {
        EXPECT_EQ(error("ALTER TABLE t DROP COLUMN id;"), "column 'id' is part of the primary key \"t_pkey\" and cannot be dropped");
        EXPECT_NE(error("ALTER TABLE t ALTER COLUMN id TYPE text;"), "");
        exec("ALTER TABLE t DROP COLUMN name;");
        EXPECT_TRUE(duplicates("INSERT INTO t VALUES (1);"));
    }

} // end anonymous namespace
