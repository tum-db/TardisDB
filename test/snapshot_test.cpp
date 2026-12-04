// \store and \load: a database stored in a snapshot and loaded again has the same rows in every branch, and statements continue on it as on the original

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <random>
#include <unistd.h>

#include "foundations/Snapshot.hpp"
#include "foundations/version_management.hpp"
#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    void exec(Database & db, const std::string & sql, const std::string & branch = "master") {
        QueryCompiler::execute(sql, db, branch, [](Native::Sql::SqlTuple *) { });
    }

    rows_t query(Database & db, const std::string & sql) {
        rows_t rows;
        std::mutex mutex;
        QueryCompiler::execute(sql, db, "master", [&](Native::Sql::SqlTuple * tuple) {
            std::lock_guard<std::mutex> lock(mutex);
            rows.push_back(Native::Sql::toString(*tuple));
        });
        std::sort(rows.begin(), rows.end());
        return rows;
    }

    std::vector<std::string> branches(const Database & db) {
        std::vector<std::string> names;
        for (auto & [name, id] : db._branchMapping) names.push_back(name);
        std::sort(names.begin(), names.end());
        return names;
    }

    /// The rows of every table in every branch, and the differences of every branch from its parent
    std::vector<std::string> contents(Database & db) {
        std::vector<std::string> out;
        std::vector<std::string> tables;
        for (auto & [name, table] : db.getTables()) tables.push_back(name);
        std::sort(tables.begin(), tables.end());
        for (auto & branch : branches(db)) {
            out.push_back("branch " + branch);
            for (auto & table : tables) {
                for (auto & row : query(db, "SELECT * FROM " + table + " VERSION " + branch + ";")) out.push_back(table + " " + row);
            }
            const branch_id_t parent = db._branches.at(db._branchMapping.at(branch))->parent_id;
            if (parent == invalid_branch_id) continue;
            for (auto & table : tables) {
                for (auto & row : query(db, "SELECT * FROM DIFF(" + table + " VERSION " + branch + ", " + table + " VERSION " + db._branches.at(parent)->name + ");")) {
                    out.push_back("diff " + table + " " + row);
                }
            }
        }
        return out;
    }

    std::string bytes(const std::string & path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    class SnapshotTest : public ::testing::Test {
    protected:
        void TearDown() override {
            std::remove(path.c_str());
            std::remove(again.c_str());
        }

        /// Stores the database and loads it again; the copy stores to the same bytes
        std::unique_ptr<Database> roundTrip(Database & db) {
            Snapshot::store(db, path);
            auto loaded = Snapshot::load(path);
            Snapshot::store(*loaded, again);
            EXPECT_EQ(bytes(path), bytes(again));
            return loaded;
        }

        /// Executes the statement on both databases
        void both(Database & a, Database & b, const std::string & sql) {
            exec(a, sql);
            exec(b, sql);
        }

        // of the process, since test binaries of several builds may run at once
        const std::string path = ::testing::internal::TempDir() + "tardisdb_snapshot_test_" + std::to_string(getpid()) + ".db";
        const std::string again = ::testing::internal::TempDir() + "tardisdb_snapshot_test_" + std::to_string(getpid()) + "_again.db";
    };

    /// Tables of every type, branches with updates, deletes, merges, a drop, added and converted columns, and indexes
    std::unique_ptr<Database> branchedDatabase() {
        auto owned = std::make_unique<Database>();
        Database & db = *owned;
        exec(db, "CREATE TABLE t ( id integer NOT NULL, s text, c char(4), v varchar(20), a integer[], x double precision, n numeric(10,2), d date, ts timestamp, f bool );");
        exec(db, "INSERT INTO t VALUES (1, 'a text value longer than fifteen bytes', 'ab', 'v1', ARRAY[1,2,3], 0.1, 1.50, '2026-12-04', '2026-12-04 10:11:12', true), "
                 "(2, 'short', NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL), (3, NULL, 'cd', 'v3', ARRAY[[1,2],[3,4]], -2.5, 3.00, '1999-01-01', '1999-01-01 00:00:00', false);");
        exec(db, "CREATE INDEX ON t (id);");
        exec(db, "CREATE BRANCH b FROM main;");
        exec(db, "UPDATE t VERSION b SET s = 'changed in b and longer than fifteen' WHERE id = 1;");
        exec(db, "INSERT INTO t VERSION b VALUES (4, 'only in b and long enough to be outside', 'b', 'v4', ARRAY[4], 4.0, 4.00, '2004-04-04', '2004-04-04 04:04:04', true);");
        exec(db, "DELETE FROM t VERSION b WHERE id = 2;");
        exec(db, "CREATE BRANCH c FROM b;");
        exec(db, "UPDATE t VERSION c SET n = 9.99 WHERE id = 3;");
        exec(db, "UPDATE t SET x = 100 WHERE id = 3;");
        exec(db, "DELETE FROM t WHERE id = 1;");
        exec(db, "CREATE BRANCH d FROM main;");
        exec(db, "UPDATE t VERSION d SET v = 'd' WHERE id = 3;");
        exec(db, "MERGE BRANCH d INTO main;");
        exec(db, "UPDATE t VERSION d SET v = 'dd' WHERE id = 3;");
        exec(db, "MERGE BRANCH d INTO main;"); // the second merge of d has a base
        exec(db, "CREATE BRANCH gone FROM c;");
        exec(db, "UPDATE t VERSION gone SET s = 'a version that the drop frees again' WHERE id = 4;");
        exec(db, "DROP BRANCH gone;");
        exec(db, "ALTER TABLE t VERSION c ADD COLUMN extra text DEFAULT 'a default text that is long enough';");
        exec(db, "ALTER TABLE t VERSION b ALTER COLUMN n TYPE double precision USING n * 2;", "master");
        QueryCompiler::setSetting("alter_column_type", "lazy");
        exec(db, "ALTER TABLE t VERSION c ALTER COLUMN x TYPE numeric(12,3) USING x + 1;");
        QueryCompiler::setSetting("alter_column_type", "eager");
        exec(db, "ALTER TABLE t VERSION d DROP COLUMN c;");
        exec(db, "CREATE INDEX ON t (s) VERSION b;");
        exec(db, "CREATE TABLE later ( k integer NOT NULL, w text );"); // after the branches
        exec(db, "INSERT INTO later VERSION c VALUES (1, 'in c'), (2, 'also in c, and long enough to be outside');");
        exec(db, "CREATE TABLE empty ( k integer );");
        return owned;
    }

    TEST_F(SnapshotTest, BranchesVersionsAndIndexes) {
        auto db = branchedDatabase();

        const auto expected = contents(*db);
        const size_t versions = live_versions();
        auto loaded = roundTrip(*db);
        EXPECT_EQ(live_versions(), 2 * versions);
        db.reset();
        EXPECT_EQ(live_versions(), versions);
        db = Snapshot::load(path);
        EXPECT_EQ(contents(*loaded), expected);

        // the indexes answer as before
        EXPECT_EQ(query(*loaded, "SELECT id FROM t VERSION c WHERE id = 4;"), (rows_t{"(4)"}));
        EXPECT_EQ(query(*loaded, "SELECT id FROM t VERSION b WHERE s = 'changed in b and longer than fifteen';"), (rows_t{"(1)"}));
        bool indexed = false;
        for (auto & row : query(*loaded, "EXPLAIN SELECT id FROM t VERSION b WHERE s = 'short';")) indexed |= row.find("Index Scan") != std::string::npos;
        EXPECT_TRUE(indexed);

        // statements continue on the copy as on the original
        for (const char * sql : {"UPDATE t VERSION c SET s = 'after the load, and long again' WHERE id = 3;", "INSERT INTO t VALUES (5, 'five', 'e', 'v5', ARRAY[5], 5, 5, '2005-05-05', '2005-05-05 05:05:05', false);",
                                 "MERGE BRANCH c INTO b ON CONFLICT KEEP SOURCE;", "MERGE BRANCH d INTO main ON CONFLICT KEEP TARGET;", "CREATE BRANCH e FROM c;",
                                 "UPDATE t VERSION e SET v = 'e' WHERE id = 4;", "DROP BRANCH c CASCADE;", "CREATE INDEX ON t (v) VERSION main;", "DELETE FROM t WHERE id = 3;",
                                 "INSERT INTO later VALUES (3, 'three');"}) {
            both(*db, *loaded, sql);
        }
        EXPECT_EQ(contents(*loaded), contents(*db));
        EXPECT_EQ(query(*loaded, "SELECT k, w FROM later VERSION b;"), query(*db, "SELECT k, w FROM later VERSION b;"));
    }

    TEST_F(SnapshotTest, SameDatabaseSameBytes) {
        // padding and unused characters are cleared, the addresses of strings are not stored
        Snapshot::store(*branchedDatabase(), path);
        Snapshot::store(*branchedDatabase(), again);
        EXPECT_EQ(bytes(path), bytes(again));
    }

    TEST_F(SnapshotTest, RandomOperations) {
        // the same random statements on the original and on its copy, stored and loaded again now and then
        for (unsigned seed = 1; seed <= 6; ++seed) {
            SCOPED_TRACE("seed " + std::to_string(seed));
            std::mt19937 random(seed);
            auto pick = [&](size_t n) { return std::uniform_int_distribution<size_t>(0, n - 1)(random); };
            auto a = std::make_unique<Database>();
            exec(*a, "CREATE TABLE r ( id integer NOT NULL, s text, x double precision );");
            exec(*a, "CREATE INDEX ON r (id);");
            auto b = roundTrip(*a);
            std::vector<std::string> live = {"master"};
            size_t created = 0;
            for (int step = 0; step < 120; ++step) {
                const std::string branch = live[pick(live.size())];
                const int id = static_cast<int>(pick(40));
                const std::string text = pick(2) ? "'s" + std::to_string(pick(100)) + "'" : "'a longer text of step " + std::to_string(step) + " beyond fifteen bytes'";
                std::string sql;
                switch (pick(8)) {
                    case 0: case 1:
                        sql = "INSERT INTO r VERSION " + branch + " VALUES (" + std::to_string(id) + ", " + text + ", " + std::to_string(step) + ".5);";
                        break;
                    case 2:
                        sql = "UPDATE r VERSION " + branch + " SET s = " + text + ", x = x + 1 WHERE id < " + std::to_string(id) + ";";
                        break;
                    case 3:
                        sql = "DELETE FROM r VERSION " + branch + " WHERE id = " + std::to_string(id) + ";";
                        break;
                    case 4: {
                        const std::string name = "b" + std::to_string(++created);
                        sql = "CREATE BRANCH " + name + " FROM " + branch + ";";
                        live.push_back(name);
                        break;
                    }
                    case 5:
                        if (branch == "master") continue;
                        sql = "MERGE BRANCH " + branch + " INTO " + a->_branches.at(a->_branches.at(a->_branchMapping.at(branch))->parent_id)->name + " ON CONFLICT KEEP SOURCE;";
                        break;
                    case 6: {
                        // a branch without children
                        const branch_id_t id = a->_branchMapping.at(branch);
                        bool leaf = branch != "master";
                        for (auto & [other, o] : a->_branches) leaf &= o->parent_id != id;
                        if (!leaf) continue;
                        sql = "DROP BRANCH " + branch + ";";
                        live.erase(std::find(live.begin(), live.end(), branch));
                        break;
                    }
                    default:
                        b = roundTrip(*b);
                        ASSERT_EQ(contents(*b), contents(*a));
                        continue;
                }
                both(*a, *b, sql);
            }
            EXPECT_EQ(contents(*b), contents(*a));
            for (auto & branch : live) {
                for (int id = 0; id < 40; id += 7) {
                    const std::string sql = "SELECT * FROM r VERSION " + branch + " WHERE id = " + std::to_string(id) + ";";
                    EXPECT_EQ(query(*b, sql), query(*a, sql));
                }
            }
        }
    }

    TEST_F(SnapshotTest, RejectsOtherFiles) {
        auto message = [](const std::string & file) {
            try {
                Snapshot::load(file);
            } catch (const std::exception & e) {
                return std::string(e.what());
            }
            return std::string("no error");
        };
        EXPECT_EQ(message(path), "could not open file \"" + path + "\" for reading");
        { std::ofstream(path) << "CREATE TABLE t ( k integer );\n"; }
        EXPECT_FALSE(Snapshot::isSnapshot(path));
        EXPECT_EQ(message(path), "not a valid snapshot: it does not start with TARDISDB");

        Database db;
        exec(db, "CREATE TABLE t ( id integer NOT NULL, s text );");
        exec(db, "INSERT INTO t VALUES (1, 'a text that is long enough to be stored outside');");
        exec(db, "CREATE BRANCH b FROM main;");
        exec(db, "UPDATE t VERSION b SET s = 'another text that is long enough' WHERE id = 1;");
        Snapshot::store(db, path);
        EXPECT_TRUE(Snapshot::isSnapshot(path));
        const std::string full = bytes(path);
        const size_t versions = live_versions();
        for (size_t cut : {size_t(10), full.size() / 2, full.size() - 1}) {
            { std::ofstream(path, std::ios::binary) << full.substr(0, cut); }
            EXPECT_EQ(message(path), "not a valid snapshot: the file ends early") << cut;
            EXPECT_EQ(live_versions(), versions) << cut; // nothing of the partial database remains
        }
        { std::ofstream(path, std::ios::binary) << full << "x"; }
        EXPECT_EQ(message(path), "not a valid snapshot: data after its end");
        EXPECT_THROW(Snapshot::store(db, ::testing::internal::TempDir() + "no such directory/x.db"), std::runtime_error);
    }

} // namespace
