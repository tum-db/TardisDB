// ALTER TABLE ... ALTER COLUMN c TYPE type [ USING e ] in a branch: eager (the branch's versions are rewritten) and lazy (they convert on read)

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <mutex>

#include "foundations/Parallel.hpp"
#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class AlterTypeTest : public ::testing::TestWithParam<const char *> {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            QueryCompiler::setSetting("alter_column_type", GetParam());
            // prices in cents, which the tests convert to numeric(10,2)
            exec("CREATE TABLE p ( id integer NOT NULL, price integer NOT NULL, qty integer NOT NULL, note text );");
            exec("INSERT INTO p VALUES (1, 1999, 2, 'a'), (2, 550, 3, 'b'), (3, 25, 4, NULL);");
        }

        void TearDown() override { QueryCompiler::setSetting("alter_column_type", "eager"); }

        bool lazy() const { return std::string(GetParam()) == "lazy"; }

        QueryCompiler::StatementResult exec(const std::string & sql, const std::string & branch = "master") {
            return QueryCompiler::execute(sql, *db, branch, [](Native::Sql::SqlTuple *) { });
        }

        /// \returns The rows of the query, sorted, which must be the same with parallel scans
        rows_t query(const std::string & sql) {
            auto run = [&]() {
                rows_t rows;
                std::mutex mutex;
                QueryCompiler::execute(sql, *db, "master", [&](Native::Sql::SqlTuple * tuple) {
                    std::lock_guard<std::mutex> lock(mutex);
                    rows.push_back(Native::Sql::toString(*tuple));
                });
                std::sort(rows.begin(), rows.end());
                return rows;
            };
            rows_t rows = run();
            const size_t threads = Parallel::threads, morselSize = Parallel::morselSize;
            Parallel::threads = 4;
            Parallel::morselSize = 1;
            rows_t parallel = run();
            Parallel::threads = threads;
            Parallel::morselSize = morselSize;
            EXPECT_EQ(rows, parallel) << sql;
            return rows;
        }

        std::unique_ptr<Database> db;
    };

    TEST_P(AlterTypeTest, InMain) {
        exec("ALTER TABLE p ALTER COLUMN price TYPE numeric(10,2) USING price * 0.01;");
        EXPECT_EQ(query("SELECT * FROM p;"), (rows_t{"(1, 19.99, 2, a)", "(2, 5.50, 3, b)", "(3, 0.25, 4, NULL)"}));
        EXPECT_EQ(query("SELECT sum(price * qty) FROM p;"), (rows_t{"(57.4800)"}));
        EXPECT_EQ(query("SELECT id FROM p WHERE price > 5;"), (rows_t{"(1)", "(2)"}));
        // USING over other columns; SET DATA TYPE
        exec("ALTER TABLE p ALTER qty SET DATA TYPE numeric(10,2) USING qty * 2 + 0.5;");
        EXPECT_EQ(query("SELECT id, qty FROM p;"), (rows_t{"(1, 4.50)", "(2, 6.50)", "(3, 8.50)"}));
        // writes after the change
        exec("UPDATE p SET price = 7.125 WHERE id = 2;");
        exec("INSERT INTO p VALUES (4, 1.5, 1, 'd');");
        EXPECT_EQ(query("SELECT id, price, qty FROM p;"), (rows_t{"(1, 19.99, 4.50)", "(2, 7.13, 6.50)", "(3, 0.25, 8.50)", "(4, 1.50, 1.00)"}));
    }

    TEST_P(AlterTypeTest, InABranch) {
        exec("CREATE BRANCH b FROM master;");
        exec("ALTER TABLE p VERSION b ALTER COLUMN price TYPE numeric(10,2) USING price * 0.01;");
        EXPECT_EQ(query("SELECT * FROM p VERSION b;"), (rows_t{"(1, 19.99, 2, a)", "(2, 5.50, 3, b)", "(3, 0.25, 4, NULL)"}));
        EXPECT_EQ(query("SELECT * FROM p;"), (rows_t{"(1, 1999, 2, a)", "(2, 550, 3, b)", "(3, 25, 4, NULL)"})) << "main keeps cents";
        EXPECT_EQ(query("SELECT sum(price) FROM p VERSION b;"), (rows_t{"(25.74)"}));
        // main writes the old column after the change: b does not see it
        exec("UPDATE p SET price = 9900 WHERE id = 1;");
        EXPECT_EQ(query("SELECT price FROM p VERSION b WHERE id = 1;"), (rows_t{"(19.99)"}));
        // a fork of b inherits the converted column; b's writes
        exec("CREATE BRANCH c FROM b;");
        exec("UPDATE p VERSION b SET qty = 10 WHERE id = 2;");
        exec("INSERT INTO p VERSION b VALUES (4, 2.5, 1, 'd');");
        EXPECT_EQ(query("SELECT id, price, qty FROM p VERSION b;"), (rows_t{"(1, 19.99, 2)", "(2, 5.50, 10)", "(3, 0.25, 4)", "(4, 2.50, 1)"}));
        EXPECT_EQ(query("SELECT id, price, qty FROM p VERSION c;"), (rows_t{"(1, 19.99, 2)", "(2, 5.50, 3)", "(3, 0.25, 4)"}));
        EXPECT_EQ(query("SELECT * FROM p;"), (rows_t{"(1, 9900, 2, a)", "(2, 550, 3, b)", "(3, 25, 4, NULL)"}));
        // the operators over several branches convert as well
        EXPECT_EQ(query("SELECT branch, sum(price) FROM p VERSION (b, c) GROUP BY branch;"), (rows_t{"(b, 28.24)", "(c, 25.74)"}));
        EXPECT_EQ(query("SELECT * FROM DIFF(p VERSION b, p VERSION c);"),
                  (rows_t{"(b, 2, 5.50, 10, b)", "(b, 4, 2.50, 1, d)", "(c, 2, 5.50, 3, b)"}));
    }

    TEST_P(AlterTypeTest, FromText) {
        // prices stored as text, as in a migration; text that is no number fails the change, which then changes nothing
        exec("CREATE TABLE products ( id integer NOT NULL, price text NOT NULL );");
        exec("INSERT INTO products VALUES (1, '19.99'), (2, ' 5.5 '), (3, 'n/a');");
        EXPECT_ANY_THROW(exec("ALTER TABLE products ALTER COLUMN price TYPE numeric(10,2) USING price::numeric;"));
        EXPECT_EQ(query("SELECT * FROM products;"), (rows_t{"(1, 19.99)", "(2,  5.5 )", "(3, n/a)"}));
        exec("DELETE FROM products WHERE id = 3;");
        exec("ALTER TABLE products ALTER COLUMN price TYPE numeric(10,2) USING price::numeric;");
        EXPECT_EQ(query("SELECT * FROM products;"), (rows_t{"(1, 19.99)", "(2, 5.50)"}));
    }

    TEST_P(AlterTypeTest, Migration) {
        // a migration with the unit in the text, as written for PostgreSQL
        exec("CREATE TABLE products ( id integer NOT NULL, price text NOT NULL, legacy_flag boolean );");
        exec("INSERT INTO products VALUES (1, '19.99 EUR', true), (2, '5.5 EUR', false);");
        exec("CREATE BRANCH migrate FROM master;");
        exec("ALTER TABLE products VERSION migrate ALTER COLUMN price TYPE numeric(10,2) USING split_part(price, ' ', 1)::numeric;");
        exec("ALTER TABLE products VERSION migrate DROP COLUMN legacy_flag;");
        EXPECT_EQ(query("SELECT * FROM products VERSION migrate;"), (rows_t{"(1, 19.99)", "(2, 5.50)"}));
        EXPECT_EQ(query("SELECT id, price FROM products;"), (rows_t{"(1, 19.99 EUR)", "(2, 5.5 EUR)"}));
    }

    TEST_P(AlterTypeTest, ConversionIsFixedAtTheChange) {
        // the value converted from the inputs the branch had; a later write of an input keeps it
        exec("CREATE BRANCH b FROM master;");
        exec("ALTER TABLE p VERSION b ALTER COLUMN note TYPE text USING qty * 10;");
        exec("UPDATE p VERSION b SET qty = 0 WHERE id = 1;");
        EXPECT_EQ(query("SELECT id, note, qty FROM p VERSION b;"), (rows_t{"(1, 20, 0)", "(2, 30, 3)", "(3, 40, 4)"}));
    }

    TEST_P(AlterTypeTest, FailedConversionChangesNothing) {
        exec("CREATE BRANCH b FROM master;");
        exec("INSERT INTO p VERSION b VALUES (4, 0, 1, 'd');");
        EXPECT_ANY_THROW(exec("ALTER TABLE p VERSION b ALTER COLUMN price TYPE integer USING 100 / price;")); // division by zero
        EXPECT_EQ(query("SELECT price FROM p VERSION b;"), (rows_t{"(0)", "(1999)", "(25)", "(550)"}));
        // a NOT NULL column takes no null
        EXPECT_ANY_THROW(exec("ALTER TABLE p VERSION b ALTER COLUMN qty TYPE integer USING CAST(NULL AS integer);"));
        EXPECT_EQ(query("SELECT qty FROM p VERSION b WHERE id = 4;"), (rows_t{"(1)"}));
        for (const std::string wrong : {"ALTER TABLE p ALTER COLUMN nope TYPE integer;", "ALTER TABLE p ALTER COLUMN qty TYPE nope;",
                                        "ALTER TABLE p ALTER COLUMN qty TYPE integer USING nope + 1;"}) {
            EXPECT_ANY_THROW(exec(wrong)) << wrong;
        }
        EXPECT_EQ(query("SELECT id, qty FROM p WHERE id = 1;"), (rows_t{"(1, 2)"}));
    }

    TEST_P(AlterTypeTest, Merge) {
        exec("CREATE BRANCH b FROM master;");
        exec("ALTER TABLE p VERSION b ALTER COLUMN price TYPE numeric(10,2) USING price * 0.01;");
        exec("INSERT INTO p VALUES (4, 1125, 5, 'd');"); // main, after the fork
        exec("UPDATE p VERSION b SET qty = 7 WHERE id = 3;");
        exec("MERGE BRANCH b INTO master;");
        // main has the converted column in the place of the old one; its own tuples convert
        EXPECT_EQ(query("SELECT * FROM p;"), (rows_t{"(1, 19.99, 2, a)", "(2, 5.50, 3, b)", "(3, 0.25, 7, NULL)", "(4, 11.25, 5, d)"}));
        EXPECT_EQ(query("SELECT sum(price) FROM p;"), (rows_t{"(36.99)"}));
    }

    TEST_P(AlterTypeTest, MergeOfAChangedInput) {
        // main changes the price after the fork: the eager change converted the old one, which conflicts
        exec("CREATE BRANCH b FROM master;");
        exec("ALTER TABLE p VERSION b ALTER COLUMN price TYPE numeric(10,2) USING price * 0.01;");
        exec("UPDATE p SET price = 800 WHERE id = 2;");
        if (lazy()) {
            exec("MERGE BRANCH b INTO master;");
            EXPECT_EQ(query("SELECT id, price FROM p;"), (rows_t{"(1, 19.99)", "(2, 8.00)", "(3, 0.25)"}));
        } else {
            try {
                exec("MERGE BRANCH b INTO master;");
                ADD_FAILURE() << "the merge must conflict";
            } catch (const std::exception & e) {
                EXPECT_NE(std::string(e.what()).find("column price was converted in one branch and its input changed in the other"), std::string::npos) << e.what();
            }
            EXPECT_EQ(query("SELECT id, price FROM p;"), (rows_t{"(1, 1999)", "(2, 800)", "(3, 25)"}));
            exec("MERGE BRANCH b INTO master ON CONFLICT KEEP TARGET;");
            EXPECT_EQ(query("SELECT id, price FROM p;"), (rows_t{"(1, 19.99)", "(2, 8.00)", "(3, 0.25)"}));
        }
    }

    TEST_P(AlterTypeTest, Index) {
        exec("CREATE BRANCH b FROM master;");
        exec("CREATE INDEX ON p (price) VERSION b;");
        exec("ALTER TABLE p VERSION b ALTER COLUMN price TYPE numeric(10,2) USING price * 0.01;");
        if (lazy()) {
            EXPECT_ANY_THROW(exec("CREATE INDEX ON p (price) VERSION b;")); // the versions convert on read
            exec("UPDATE p VERSION b SET price = price;");
        }
        exec("CREATE INDEX ON p (price) VERSION b;");
        EXPECT_EQ(query("SELECT id FROM p VERSION b WHERE price = 5.5;"), (rows_t{"(2)"}));
        exec("CREATE TABLE k ( v numeric(10,2) NOT NULL );");
        exec("INSERT INTO k VALUES (0.25), (19.99);");
        EXPECT_EQ(query("SELECT p.id FROM k, p VERSION b WHERE k.v = p.price;"), (rows_t{"(1)", "(3)"})); // k only in main
    }

    INSTANTIATE_TEST_CASE_P(Modes, AlterTypeTest, ::testing::Values("eager", "lazy"));

} // namespace
