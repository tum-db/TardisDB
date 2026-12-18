// foreign keys: REFERENCES and FOREIGN KEY with ON DELETE and ON UPDATE, per branch, in merges, transactions and snapshots

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <unistd.h>

#include "foundations/ForeignKeys.hpp"
#include "foundations/Snapshot.hpp"
#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class ForeignKeyTest : public ::testing::Test {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            exec("CREATE TABLE p ( id integer NOT NULL, name text, PRIMARY KEY (id) );");
            exec("INSERT INTO p VALUES (1, 'one'), (2, 'two'), (3, 'three');");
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

        /// \returns Whether the statement fails with a violation of a foreign key
        bool violates(const std::string & sql, const std::string & branch = "master") {
            try {
                exec(sql, branch);
            } catch (const ForeignKeys::Violation &) {
                return true;
            }
            return false;
        }

        std::unique_ptr<Database> db;
    };

    TEST_F(ForeignKeyTest, Declarations) {
        exec("CREATE TABLE a ( id integer NOT NULL, pid integer REFERENCES p, other integer REFERENCES p (id) ON DELETE CASCADE ON UPDATE SET NULL, third integer REFERENCES p NOT NULL );");
        exec("CREATE TABLE b ( x integer, y text, CONSTRAINT b_to_p FOREIGN KEY (x) REFERENCES p (id) ON UPDATE CASCADE ON DELETE SET NULL );");
        exec("CREATE TABLE pair ( k1 integer NOT NULL, k2 text NOT NULL, PRIMARY KEY (k1, k2) );");
        exec("CREATE TABLE c ( v integer, w text, FOREIGN KEY (v, w) REFERENCES pair, FOREIGN KEY (v) REFERENCES p ON DELETE NO ACTION ON UPDATE RESTRICT );");
        ASSERT_EQ(db->_foreignKeys.size(), 6u);
        auto & a = *db->_foreignKeys[1];
        EXPECT_EQ(a.name, "a_other_fkey");
        EXPECT_EQ(a.onDelete, ForeignKeys::Action::Cascade);
        EXPECT_EQ(a.onUpdate, ForeignKeys::Action::SetNull);
        EXPECT_TRUE(db->getTable("a")->getCI("other")->type.nullable);
        EXPECT_FALSE(db->getTable("a")->getCI("third")->type.nullable); // NOT NULL after REFERENCES
        EXPECT_EQ(db->_foreignKeys[3]->name, "b_to_p");
        EXPECT_EQ(db->_foreignKeys[4]->columns, (std::vector<size_t>{0, 1}));
        EXPECT_EQ(db->_foreignKeys[4]->referenced, (std::vector<size_t>{0, 1}));
        EXPECT_EQ(db->_foreignKeys[5]->onUpdate, ForeignKeys::Action::Restrict);

        EXPECT_NE(error("CREATE TABLE e ( x integer REFERENCES missing );"), "");
        EXPECT_NE(error("CREATE TABLE e ( x integer REFERENCES p (name) );"), "");     // another type
        EXPECT_NE(error("CREATE TABLE e ( x bigint REFERENCES p );"), "");
        EXPECT_NE(error("CREATE TABLE e ( x integer REFERENCES p (nothing) );"), "");
        EXPECT_NE(error("CREATE TABLE e ( x integer, FOREIGN KEY (x) REFERENCES pair );"), ""); // one column for two
        EXPECT_NE(error("CREATE TABLE e ( x integer NOT NULL REFERENCES p ON DELETE SET NULL );"), "");
        EXPECT_NE(error("CREATE TABLE e ( x integer REFERENCES p ON DELETE SET DEFAULT );"), "");
        EXPECT_NE(error("CREATE TABLE e ( x integer REFERENCES p MATCH FULL );"), "");
        EXPECT_NE(error("CREATE TABLE e ( x integer, CONSTRAINT b_to_p FOREIGN KEY (x) REFERENCES p );"), ""); // the name exists
        exec("CREATE TABLE nokey ( id integer );");
        EXPECT_NE(error("CREATE TABLE e ( x integer REFERENCES nokey );"), "");
        exec("CREATE TABLE e ( x integer REFERENCES nokey (id) );");
        EXPECT_FALSE(db->hasTable("missing"));
    }

    TEST_F(ForeignKeyTest, ReferencesExist) {
        exec("CREATE TABLE c ( id integer NOT NULL, pid integer REFERENCES p );");
        exec("INSERT INTO c VALUES (10, 1), (11, NULL);");
        EXPECT_EQ(error("INSERT INTO c VALUES (12, 9);"),
                  "insert or update on table \"c\" violates foreign key constraint \"c_pid_fkey\": key (pid)=(9) is not present in table \"p\"");
        EXPECT_TRUE(violates("UPDATE c SET pid = 7 WHERE id = 10;"));
        exec("UPDATE c SET pid = 3 WHERE id = 10;");
        EXPECT_TRUE(violates("INSERT INTO c SELECT id + 100, id + 1 FROM p;")); // 4 is missing: none of the rows is inserted
        EXPECT_EQ(query("SELECT count(*) FROM c;"), (rows_t{"(2)"}));
        EXPECT_TRUE(violates("INSERT INTO c VALUES (20, 1), (21, 4);"));
        EXPECT_EQ(query("SELECT count(*) FROM c;"), (rows_t{"(2)"}));
        exec("INSERT INTO c SELECT id + 100, id FROM p;");
        EXPECT_EQ(query("SELECT count(*) FROM c;"), (rows_t{"(5)"}));
        // a key of two columns: a NULL in one of them is not checked
        exec("CREATE TABLE pair ( k1 integer NOT NULL, k2 text NOT NULL, PRIMARY KEY (k1, k2) );");
        exec("INSERT INTO pair VALUES (1, 'a');");
        exec("CREATE TABLE d ( v integer, w text, FOREIGN KEY (v, w) REFERENCES pair );");
        exec("INSERT INTO d VALUES (1, 'a'), (1, NULL), (NULL, 'zzz');");
        EXPECT_TRUE(violates("INSERT INTO d VALUES (1, 'b');"));
        EXPECT_TRUE(violates("INSERT INTO d VALUES (2, 'a');"));
    }

    TEST_F(ForeignKeyTest, DeleteActions) {
        exec("CREATE TABLE cascaded ( id integer NOT NULL, pid integer REFERENCES p ON DELETE CASCADE, PRIMARY KEY (id) );");
        exec("CREATE TABLE grand ( id integer NOT NULL, cid integer REFERENCES cascaded ON DELETE CASCADE );");
        exec("CREATE TABLE nulled ( id integer NOT NULL, pid integer REFERENCES p ON DELETE SET NULL );");
        exec("CREATE TABLE kept ( id integer NOT NULL, pid integer REFERENCES p ON DELETE RESTRICT );");
        exec("INSERT INTO cascaded VALUES (10, 1), (11, 1), (12, 2);");
        exec("INSERT INTO grand VALUES (100, 10), (101, 11), (102, 12);");
        exec("INSERT INTO nulled VALUES (20, 1), (21, 2);");
        exec("INSERT INTO kept VALUES (30, 3);");

        EXPECT_EQ(error("DELETE FROM p WHERE id = 3;"), "update or delete on table \"p\" violates foreign key constraint \"kept_pid_fkey\" on table \"kept\": "
                                                       "key (id)=(3) is still referenced from table \"kept\"");
        exec("DELETE FROM p WHERE id = 1;");
        EXPECT_EQ(query("SELECT id FROM cascaded;"), (rows_t{"(12)"}));
        EXPECT_EQ(query("SELECT id FROM grand;"), (rows_t{"(102)"}));
        EXPECT_EQ(query("SELECT id, pid FROM nulled;"), (rows_t{"(20, NULL)", "(21, 2)"}));
        // NO ACTION as RESTRICT
        exec("CREATE TABLE plain ( pid integer REFERENCES p );");
        exec("INSERT INTO plain VALUES (2);");
        EXPECT_TRUE(violates("DELETE FROM p WHERE id = 2;"));
        exec("DELETE FROM plain;");
        exec("DELETE FROM p WHERE id = 2;");
        EXPECT_EQ(query("SELECT count(*) FROM grand;"), (rows_t{"(0)"}));
        EXPECT_EQ(query("SELECT id, pid FROM nulled;"), (rows_t{"(20, NULL)", "(21, NULL)"}));
        // the primary key is not enforced: another row with the key keeps the references
        exec("INSERT INTO p VALUES (3, 'again');");
        exec("DELETE FROM p WHERE name = 'three';");
        EXPECT_EQ(query("SELECT count(*) FROM kept;"), (rows_t{"(1)"}));
    }

    TEST_F(ForeignKeyTest, UpdateActions) {
        exec("CREATE TABLE follows ( id integer NOT NULL, pid integer REFERENCES p ON UPDATE CASCADE );");
        exec("CREATE TABLE loses ( id integer NOT NULL, pid integer REFERENCES p ON UPDATE SET NULL );");
        exec("INSERT INTO follows VALUES (10, 1), (11, 2);");
        exec("INSERT INTO loses VALUES (20, 1);");
        exec("UPDATE p SET id = 5 WHERE id = 1;");
        EXPECT_EQ(query("SELECT id, pid FROM follows;"), (rows_t{"(10, 5)", "(11, 2)"}));
        EXPECT_EQ(query("SELECT id, pid FROM loses;"), (rows_t{"(20, NULL)"}));
        exec("UPDATE p SET name = 'just the name' WHERE id = 2;"); // the key stays
        EXPECT_EQ(query("SELECT id, pid FROM follows;"), (rows_t{"(10, 5)", "(11, 2)"}));
        exec("CREATE TABLE stays ( pid integer REFERENCES p ON UPDATE RESTRICT );");
        exec("INSERT INTO stays VALUES (2);");
        EXPECT_TRUE(violates("UPDATE p SET id = 6 WHERE id = 2;"));
        EXPECT_EQ(query("SELECT id FROM p;"), (rows_t{"(2)", "(3)", "(5)"}));
    }

    TEST_F(ForeignKeyTest, SelfReferences) {
        // a chain of 10000 rows, deleted by one cascade from its first row
        exec("CREATE TABLE chain ( id integer NOT NULL, prev integer REFERENCES chain ON DELETE CASCADE, PRIMARY KEY (id) );");
        exec("INSERT INTO chain SELECT i, NULL FROM generate_series(1, 10000) AS g(i);");
        exec("UPDATE chain SET prev = id - 1 WHERE id > 1;");
        EXPECT_TRUE(violates("INSERT INTO chain VALUES (20000, 19999);"));
        exec("INSERT INTO chain VALUES (20000, 20000);"); // itself
        exec("DELETE FROM chain WHERE id = 1;");
        EXPECT_EQ(query("SELECT count(*) FROM chain;"), (rows_t{"(1)"}));
        exec("DELETE FROM chain;");
        // the rows of one statement may reference each other
        exec("INSERT INTO chain VALUES (30001, 30002), (30002, NULL);");
        exec("INSERT INTO chain SELECT id + 10, CAST(NULL AS integer) FROM chain WHERE id = 30002;");
        EXPECT_EQ(query("SELECT count(*) FROM chain;"), (rows_t{"(3)"}));
        exec("DELETE FROM chain;");
        // a row that references itself does not restrict its own delete
        exec("CREATE TABLE tree ( id integer NOT NULL, parent integer REFERENCES tree, PRIMARY KEY (id) );");
        exec("INSERT INTO tree VALUES (1, 1), (2, 1);");
        EXPECT_TRUE(violates("DELETE FROM tree WHERE id = 1;"));
        exec("DELETE FROM tree WHERE id = 2;");
        exec("DELETE FROM tree WHERE id = 1;");
        EXPECT_EQ(query("SELECT count(*) FROM tree;"), (rows_t{"(0)"}));
    }

    TEST_F(ForeignKeyTest, Copy) {
        exec("CREATE TABLE c ( id integer NOT NULL, pid integer REFERENCES p );");
        char path[] = "/tmp/tardisdb-foreign-key-copy-XXXXXX";
        const int fd = mkstemp(path);
        ASSERT_GE(fd, 0);
        auto write = [&](const std::string & text) {
            ASSERT_EQ(ftruncate(fd, 0), 0);
            ASSERT_EQ(pwrite(fd, text.data(), text.size(), 0), static_cast<ssize_t>(text.size()));
        };
        write("1,1\n2,\n3,3\n");
        exec(std::string("COPY c FROM '") + path + "' WITH (FORMAT csv);");
        write("4,1\n5,8\n");
        EXPECT_TRUE(violates(std::string("COPY c FROM '") + path + "' WITH (FORMAT csv);"));
        close(fd);
        std::remove(path);
        EXPECT_EQ(query("SELECT count(*) FROM c;"), (rows_t{"(3)"}));
    }

    TEST_F(ForeignKeyTest, Branches) {
        exec("CREATE TABLE c ( id integer NOT NULL, pid integer REFERENCES p ON DELETE CASCADE );");
        exec("INSERT INTO c VALUES (10, 1), (11, 2);");
        exec("CREATE BRANCH b FROM master;");
        // a delete in the branch cascades in the branch only
        exec("DELETE FROM p WHERE id = 1;", "b");
        EXPECT_EQ(query("SELECT id FROM c;", "b"), (rows_t{"(11)"}));
        EXPECT_EQ(query("SELECT id FROM c;"), (rows_t{"(10)", "(11)"}));
        // a reference exists in the branch of the write
        EXPECT_TRUE(violates("INSERT INTO c VALUES (12, 1);", "b"));
        exec("INSERT INTO c VALUES (12, 1);");
        exec("INSERT INTO p VALUES (7, 'seven');", "b");
        exec("INSERT INTO c VALUES (13, 7);", "b");
        EXPECT_TRUE(violates("INSERT INTO c VALUES (14, 7);"));
        EXPECT_TRUE(violates("UPDATE c SET pid = 7 WHERE id = 11;"));
        exec("UPDATE c SET pid = 7 WHERE id = 11;", "b");
        EXPECT_EQ(query("SELECT id, pid FROM c;", "b"), (rows_t{"(11, 7)", "(13, 7)"}));
        EXPECT_EQ(query("SELECT id, pid FROM c;"), (rows_t{"(10, 1)", "(11, 2)", "(12, 1)"}));
    }

    TEST_F(ForeignKeyTest, Merges) {
        exec("CREATE TABLE cc ( id integer NOT NULL, pid integer REFERENCES p ON DELETE CASCADE );");
        exec("CREATE TABLE cn ( id integer NOT NULL, pid integer REFERENCES p ON DELETE SET NULL );");
        exec("CREATE TABLE cr ( id integer NOT NULL, pid integer REFERENCES p );");

        // the branch inserts a reference to a key that the target deletes: a conflict, nothing is merged
        exec("CREATE BRANCH b FROM master;");
        exec("INSERT INTO cr VALUES (1, 3);", "b");
        exec("INSERT INTO p VALUES (4, 'four');", "b");
        exec("DELETE FROM p WHERE id = 3;");
        const std::string message = error("MERGE BRANCH b INTO master;");
        EXPECT_NE(message.find("foreign key cr_pid_fkey: key (pid)=(3) is not present in table p after the merge"), std::string::npos) << message;
        EXPECT_EQ(query("SELECT id FROM p;"), (rows_t{"(1)", "(2)"}));
        exec("DROP BRANCH b;");

        // the branch deletes a key that the target references since: the actions of the target's rows
        exec("CREATE BRANCH d FROM master;");
        exec("DELETE FROM p WHERE id = 1;", "d");
        exec("INSERT INTO cc VALUES (10, 1), (11, 2);");
        exec("INSERT INTO cn VALUES (20, 1);");
        exec("MERGE BRANCH d INTO master;");
        EXPECT_EQ(query("SELECT id FROM p;"), (rows_t{"(2)"}));
        EXPECT_EQ(query("SELECT id FROM cc;"), (rows_t{"(11)"}));
        EXPECT_EQ(query("SELECT id, pid FROM cn;"), (rows_t{"(20, NULL)"}));

        // ... unless they restrict it
        exec("CREATE BRANCH e FROM master;");
        exec("DELETE FROM p WHERE id = 2;", "e");
        exec("INSERT INTO cr VALUES (30, 2);");
        EXPECT_NE(error("MERGE BRANCH e INTO master;").find("the merge deletes key (pid)=(2) of table p"), std::string::npos);
        EXPECT_EQ(query("SELECT id FROM p;"), (rows_t{"(2)"}));
        EXPECT_EQ(query("SELECT id FROM cc;"), (rows_t{"(11)"}));
        // the branch went on with its own cascade
        EXPECT_EQ(query("SELECT id FROM cc;", "e"), (rows_t{}));
    }

    TEST_F(ForeignKeyTest, Transactions) {
        exec("CREATE TABLE c ( id integer NOT NULL, pid integer REFERENCES p );");
        auto transaction = QueryCompiler::beginTransaction(*db, "master");
        exec("INSERT INTO c VALUES (1, 2);", "master", &transaction);
        EXPECT_THROW(exec("INSERT INTO c VALUES (2, 9);", "master", &transaction), ForeignKeys::Violation);
        exec("DELETE FROM p WHERE id = 2;"); // committed meanwhile
        std::string message;
        try {
            QueryCompiler::commitTransaction(*db, transaction);
        } catch (const std::exception & e) {
            message = e.what();
        }
        EXPECT_NE(message.find("foreign key c_pid_fkey"), std::string::npos) << message;
        EXPECT_EQ(query("SELECT count(*) FROM c;"), (rows_t{"(0)"}));
    }

    TEST_F(ForeignKeyTest, Snapshots) {
        exec("CREATE TABLE c ( id integer NOT NULL, pid integer REFERENCES p ON DELETE CASCADE );");
        exec("INSERT INTO c VALUES (10, 1), (11, 2);");
        char path[] = "/tmp/tardisdb-foreign-key-test-XXXXXX";
        const int fd = mkstemp(path);
        ASSERT_GE(fd, 0);
        close(fd);
        Snapshot::store(*db, path);
        db = Snapshot::load(path);
        std::remove(path);
        ASSERT_EQ(db->_foreignKeys.size(), 1u);
        EXPECT_EQ(db->_foreignKeys[0]->name, "c_pid_fkey");
        EXPECT_TRUE(violates("INSERT INTO c VALUES (12, 9);"));
        exec("DELETE FROM p WHERE id = 1;");
        EXPECT_EQ(query("SELECT id FROM c;"), (rows_t{"(11)"}));
    }

    TEST_F(ForeignKeyTest, ColumnsStay) {
        exec("CREATE TABLE c ( id integer NOT NULL, pid integer REFERENCES p, note text );");
        EXPECT_NE(error("ALTER TABLE c DROP COLUMN pid;"), "");
        EXPECT_NE(error("ALTER TABLE p DROP COLUMN id;"), "");
        EXPECT_NE(error("ALTER TABLE c ALTER COLUMN pid TYPE text;"), "");
        exec("ALTER TABLE c DROP COLUMN note;");
        exec("ALTER TABLE p DROP COLUMN name;");
        exec("INSERT INTO c VALUES (1, 1);");
        EXPECT_TRUE(violates("INSERT INTO c VALUES (2, 4);"));
    }

} // end anonymous namespace
