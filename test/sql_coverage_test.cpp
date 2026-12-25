// CASE, bit operations and %, rounding, greatest and least, mode, DISTINCT, FILTER, GROUP BY of expressions, names in double quotes and LATERAL (VALUES ...), as PostgreSQL computes them

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <mutex>

#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class SqlCoverageTest : public ::testing::Test {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            exec("CREATE TABLE t (id INT, x FLOAT, klasse TEXT);");
            exec("INSERT INTO t VALUES (1, 0.5, 'A'), (2, 0.79, 'B'), (3, 0.99, 'B');");
            exec("CREATE TABLE n (id INT, x DOUBLE PRECISION, k TEXT, n NUMERIC(10,2), b BIGINT);");
            exec("INSERT INTO n VALUES (1, 0.5, 'A', 1.25, 10), (2, 0.79, 'B', -2.50, 20), (3, 0.99, 'B', 2.50, NULL), (4, NULL, NULL, NULL, 20), "
                 "(5, -1.5, 'C', 0.00, -7), (6, 2.5, 'A', 1.25, 9000000000);");
        }

        QueryCompiler::StatementResult exec(const std::string & sql) {
            return QueryCompiler::execute(sql, *db, "master", [](Native::Sql::SqlTuple *) { });
        }

        rows_t query(const std::string & sql) {
            rows_t rows;
            std::mutex mutex;
            QueryCompiler::execute(sql, *db, "master", [&](Native::Sql::SqlTuple * tuple) {
                std::lock_guard<std::mutex> lock(mutex);
                rows.push_back(Native::Sql::toString(*tuple));
            });
            return rows;
        }

        std::string error(const std::string & sql) {
            try {
                exec(sql);
            } catch (const std::exception & e) {
                return e.what();
            }
            return "no error";
        }

        std::string plan(const std::string & sql) {
            std::string text;
            QueryCompiler::execute("EXPLAIN " + sql, *db, "master", [&](Native::Sql::SqlTuple * tuple) { text = Native::Sql::toString(*tuple); });
            return text;
        }

        std::unique_ptr<Database> db;
    };

    TEST_F(SqlCoverageTest, Case) {
        EXPECT_EQ(query("SELECT id, CASE WHEN x < 0.6 THEN 0 ELSE 1 END FROM t ORDER BY id;"), (rows_t{"(1, 0)", "(2, 1)", "(3, 1)"}));
        EXPECT_EQ(query("SELECT id, CASE WHEN x < 0.6 THEN 0 END FROM t ORDER BY id;"), (rows_t{"(1, 0)", "(2, NULL)", "(3, NULL)"}));
        EXPECT_EQ(query("SELECT id, CASE klasse WHEN 'A' THEN 0 ELSE 1 END FROM t ORDER BY id;"), (rows_t{"(1, 0)", "(2, 1)", "(3, 1)"}));
        EXPECT_EQ(query("SELECT SUM(CASE WHEN klasse = 'B' THEN 1 ELSE 0 END) FROM t;"), (rows_t{"(2)"}));
        // the first condition that is true, not NULL; the values in their common type
        EXPECT_EQ(query("SELECT id, CASE WHEN x < 0 THEN 'neg' WHEN x < 0.8 THEN 'low' ELSE k END, CASE WHEN x > 0 THEN 1 ELSE n END FROM n ORDER BY id;"),
                  (rows_t{"(1, low, 1.00)", "(2, low, 1.00)", "(3, B, 1.00)", "(4, NULL, NULL)", "(5, neg, 0.00)", "(6, A, 1.00)"}));
        // only the value of the condition that holds is computed
        EXPECT_EQ(query("SELECT CASE WHEN id = 1 THEN 0 ELSE 6 / (id - 1) END FROM t ORDER BY id;"), (rows_t{"(0)", "(6)", "(3)"}));
        EXPECT_EQ(query("SELECT id FROM n WHERE CASE WHEN x IS NULL THEN true ELSE x > 0.8 END ORDER BY id;"), (rows_t{"(3)", "(4)", "(6)"}));
        EXPECT_EQ(exec("SELECT CASE WHEN id = 1 THEN 1 END FROM t;").columnNames, (std::vector<std::string>{"case"}));
        EXPECT_EQ(error("SELECT CASE WHEN id THEN 1 END FROM t;"), "argument of CASE/WHEN must be type boolean, not integer");
        EXPECT_NE(error("SELECT CASE id WHEN 1 THEN 1 FROM t;"), "no error");
        exec("UPDATE t SET klasse = CASE WHEN x > 0.9 THEN 'C' ELSE klasse END WHERE id % 2 = 1;");
        EXPECT_EQ(query("SELECT id, klasse FROM t ORDER BY id;"), (rows_t{"(1, A)", "(2, B)", "(3, C)"}));
    }

    TEST_F(SqlCoverageTest, IntegerOperations) {
        EXPECT_EQ(query("SELECT id, id >> 1, id << 1 FROM t ORDER BY id;"), (rows_t{"(1, 0, 2)", "(2, 1, 4)", "(3, 1, 6)"}));
        EXPECT_EQ(query("SELECT id & 1, id % 2 FROM t WHERE id = 3;"), (rows_t{"(1, 1)"}));
        EXPECT_EQ(query("SELECT b >> 1, b << 2, b & 3, b | 1, b # 5, ~id, b % 7, n % 2 FROM n WHERE id > 4 OR id = 3 ORDER BY id;"),
                  (rows_t{"(NULL, NULL, NULL, NULL, NULL, -4, NULL, 0.50)", "(-4, -28, 1, -7, -4, -6, 0, 0.00)",
                          "(4500000000, 36000000000, 0, 9000000001, 9000000005, -7, 5, 1.25)"}));
        // precedence as in PostgreSQL: % as *, then + and -, then the others from left to right
        EXPECT_EQ(query("SELECT -7 % 3, 7 % -3, -8 >> 1, 5 & 3 | 8, 1 + 1 << 2, 2 * 3 % 4, 10 >> 1 + 1, 1 | 2 < 4;"), (rows_t{"(-1, 1, -4, 9, 8, 2, 2, 1)"}));
        EXPECT_EQ(error("SELECT 1 % 0;"), "division by zero");
        EXPECT_EQ(error("SELECT x % 2 FROM t;"), "operator % takes integers, not double precision");
    }

    TEST_F(SqlCoverageTest, NumbersAndCasts) {
        EXPECT_EQ(query("SELECT id, FLOOR(x + 0.5) FROM t ORDER BY id;"), (rows_t{"(1, 1)", "(2, 1)", "(3, 1)"}));
        EXPECT_EQ(query("SELECT CEIL(x), ROUND(x), POWER(2, id) FROM t WHERE id = 2;"), (rows_t{"(1, 1, 4)"}));
        // of double precision to the even number, of numeric away from zero
        EXPECT_EQ(query("SELECT ROUND(CAST(2.5 AS DOUBLE PRECISION)), ROUND(2.5), ROUND(-2.5), ROUND(2.675, 2), FLOOR(-0.5), MOD(17, 5), SIGN(-3);"),
                  (rows_t{"(2, 3, -3, 2.68, -1, 2, -1)"}));
        EXPECT_EQ(query("SELECT id, GREATEST(id - 2, 1), LEAST(id, 2) FROM t ORDER BY id;"), (rows_t{"(1, 1, 1)", "(2, 1, 2)", "(3, 1, 2)"}));
        EXPECT_EQ(query("SELECT GREATEST(x, 0.6), LEAST(k, 'B') FROM n WHERE id > 3 ORDER BY id;"), (rows_t{"(0.6, B)", "(0.6, B)", "(2.5, A)"})); // skips NULL
        EXPECT_EQ(query("SELECT CAST(x < 0.6 AS INT) FROM n ORDER BY id;"), (rows_t{"(1)", "(0)", "(0)", "(NULL)", "(1)", "(0)"}));
        EXPECT_EQ(query("SELECT CAST(true AS INT), CAST(0 AS BOOLEAN), CAST(id AS BOOLEAN) FROM t WHERE id = 2;"), (rows_t{"(1, 0, 1)"}));
        EXPECT_EQ(error("SELECT CAST(true AS BIGINT);"), "cannot cast type boolean to bigint");
    }

    TEST_F(SqlCoverageTest, ModeDistinctFilter) {
        EXPECT_EQ(query("SELECT MODE() WITHIN GROUP (ORDER BY klasse) FROM t;"), (rows_t{"(B)"}));
        EXPECT_EQ(query("SELECT klasse, MODE() WITHIN GROUP (ORDER BY id) FROM t GROUP BY klasse ORDER BY klasse;"), (rows_t{"(A, 1)", "(B, 2)"}));
        // of several most frequent values, the first in the order
        EXPECT_EQ(query("SELECT MODE() WITHIN GROUP (ORDER BY k), MODE() WITHIN GROUP (ORDER BY k DESC), MODE() WITHIN GROUP (ORDER BY b), "
                        "MODE() WITHIN GROUP (ORDER BY n) FROM n;"), (rows_t{"(A, B, 20, 1.25)"}));
        EXPECT_EQ(query("SELECT MODE() WITHIN GROUP (ORDER BY k), COUNT(DISTINCT k), SUM(DISTINCT id) FROM n WHERE id > 100;"), (rows_t{"(NULL, 0, NULL)"}));
        EXPECT_EQ(query("SELECT COUNT(DISTINCT klasse) FROM t;"), (rows_t{"(2)"}));
        EXPECT_EQ(query("SELECT k, COUNT(*), COUNT(DISTINCT n), SUM(DISTINCT n), COUNT(DISTINCT b) FROM n GROUP BY k ORDER BY k;"),
                  (rows_t{"(A, 2, 1, 1.25, 2)", "(B, 2, 2, 0.00, 1)", "(C, 1, 1, 0.00, 1)", "(NULL, 1, 0, NULL, 1)"}));
        EXPECT_EQ(query("SELECT COUNT(*) FILTER (WHERE klasse = 'B') FROM t;"), (rows_t{"(2)"}));
        EXPECT_EQ(query("SELECT COUNT(*) FILTER (WHERE x > 0), SUM(id) FILTER (WHERE k = 'B'), COUNT(DISTINCT id % 2) FILTER (WHERE id < 6), "
                        "SUM(id) FILTER (WHERE id > 100) FROM n;"), (rows_t{"(4, 5, 2, NULL)"}));
        EXPECT_EQ(query("SELECT id, COUNT(*) FILTER (WHERE klasse = 'B') OVER (ORDER BY id) FROM t ORDER BY id;"), (rows_t{"(1, 0)", "(2, 1)", "(3, 2)"}));
        EXPECT_EQ(error("SELECT FLOOR(DISTINCT x) FROM t;"), "DISTINCT specified, but floor is not an aggregate function");
    }

    TEST_F(SqlCoverageTest, SelectDistinct) {
        EXPECT_EQ(query("SELECT DISTINCT klasse FROM t ORDER BY klasse;"), (rows_t{"(A)", "(B)"}));
        EXPECT_EQ(query("SELECT DISTINCT k, n FROM n ORDER BY k, n;"), (rows_t{"(A, 1.25)", "(B, -2.50)", "(B, 2.50)", "(C, 0.00)", "(NULL, NULL)"}));
        EXPECT_EQ(query("SELECT DISTINCT id % 2 FROM n ORDER BY id % 2;"), (rows_t{"(0)", "(1)"}));
        EXPECT_EQ(query("SELECT DISTINCT n.k AS c FROM n WHERE k IS NOT NULL ORDER BY c DESC LIMIT 1;"), (rows_t{"(C)"}));
        EXPECT_EQ(query("SELECT DISTINCT COUNT(*) FROM n GROUP BY k ORDER BY 1;"), (rows_t{"(1)", "(2)"}));
        EXPECT_EQ(query("SELECT COUNT(*) FROM (SELECT DISTINCT k FROM n) d;"), (rows_t{"(4)"}));
        EXPECT_EQ(query("SELECT DISTINCT * FROM t ORDER BY 1 DESC;").size(), 3u);
        EXPECT_EQ(error("SELECT DISTINCT klasse FROM t ORDER BY id;"), "for SELECT DISTINCT, ORDER BY expressions must appear in select list");
        exec("CREATE BRANCH b FROM master;");
        exec("INSERT INTO t VERSION b VALUES (4, 7, 'Q');");
        EXPECT_EQ(query("SELECT DISTINCT klasse FROM t VERSION b ORDER BY klasse;"), (rows_t{"(A)", "(B)", "(Q)"}));
        EXPECT_EQ(error("SELECT DISTINCT klasse FROM t VERSION ALL;"), "SELECT DISTINCT is not supported in queries over several branches");
    }

    TEST_F(SqlCoverageTest, ManyValues) {
        // more tuples than one worker scans
        exec("CREATE TABLE big (a INT, b INT, c TEXT);");
        exec("INSERT INTO big WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 200000) "
             "SELECT n, n % 1000, CASE WHEN n % 4 < 2 THEN 'x' WHEN n % 4 = 2 THEN 'y' ELSE 'a string longer than fifteen bytes' END FROM r;");
        EXPECT_EQ(query("SELECT COUNT(DISTINCT a), COUNT(DISTINCT b), SUM(DISTINCT b), COUNT(DISTINCT c), MODE() WITHIN GROUP (ORDER BY c DESC) FROM big;"),
                  (rows_t{"(200000, 1000, 499500, 3, x)"}));
        EXPECT_EQ(query("SELECT c, COUNT(DISTINCT b), MODE() WITHIN GROUP (ORDER BY b >> 9) FROM big GROUP BY c ORDER BY c;"),
                  (rows_t{"(a string longer than fifteen bytes, 250, 0)", "(x, 500, 0)", "(y, 250, 0)"}));
        EXPECT_EQ(query("SELECT COUNT(*) FROM (SELECT DISTINCT b, c FROM big) d;"), (rows_t{"(1000)"}));
    }

    TEST_F(SqlCoverageTest, GroupByExpressions) {
        const rows_t expected{"(2, 1)", "(3, 1)", "(4, 1)"};
        EXPECT_EQ(query("SELECT id + 1, COUNT(*) FROM t GROUP BY id + 1 ORDER BY 1;"), expected);
        EXPECT_EQ(query("SELECT id + 1 AS h, COUNT(*) FROM t GROUP BY h ORDER BY h;"), expected);
        EXPECT_EQ(query("SELECT id + 1 AS h, COUNT(*) FROM t GROUP BY 1 ORDER BY 1;"), expected);
        EXPECT_EQ(query("SELECT n.id % 2 + 1, SUM(id) FROM n GROUP BY id % 2 ORDER BY 1;"), (rows_t{"(1, 12)", "(2, 9)"}));
        EXPECT_EQ(query("SELECT CASE WHEN x < 0.8 THEN 'low' ELSE 'high' END AS c, COUNT(*) FROM n GROUP BY c HAVING COUNT(*) > 2 ORDER BY c;"),
                  (rows_t{"(high, 3)", "(low, 3)"}));
        EXPECT_EQ(error("SELECT id, COUNT(*) FROM t GROUP BY id % 2;"), "column \"id\" must appear in the GROUP BY clause or be used in an aggregate function");
        // a column of the table comes before an alias
        EXPECT_EQ(error("SELECT klasse AS id, COUNT(*) FROM t GROUP BY id;"), "column \"klasse\" must appear in the GROUP BY clause or be used in an aggregate function");
        EXPECT_EQ(error("SELECT COUNT(*) AS c FROM t GROUP BY c;"), "aggregate functions are not allowed in GROUP BY");
        EXPECT_EQ(error("SELECT id FROM t GROUP BY 3;"), "GROUP BY position 3 is not in select list");
    }

    TEST_F(SqlCoverageTest, QuotedNames) {
        EXPECT_EQ(query("SELECT \"id\" FROM t ORDER BY id;"), (rows_t{"(1)", "(2)", "(3)"}));
        EXPECT_EQ(query("SELECT \"t\".\"id\", t.\"klasse\" FROM \"t\" WHERE \"klasse\" = 'A' ORDER BY \"id\";"), (rows_t{"(1, A)"}));
        EXPECT_EQ(exec("SELECT id AS \"My Id\" FROM t ORDER BY \"My Id\";").columnNames, (std::vector<std::string>{"My Id"}));
        EXPECT_EQ(query("SELECT s.\"a\", \"B c\" FROM (SELECT id, klasse FROM t) AS s(\"a\", \"B c\") ORDER BY s.\"a\" LIMIT 1;"), (rows_t{"(1, A)"}));
        EXPECT_EQ(query("SELECT \"g\" FROM generate_series(1, 2) AS s(\"g\") ORDER BY \"g\";"), (rows_t{"(1)", "(2)"}));
        EXPECT_EQ(error("SELECT \"nope\" FROM t;"), "column 'nope' is not specified");
        EXPECT_EQ(error("SELECT \"\" FROM t;"), "zero-length delimited identifier");
        exec("CREATE TABLE q (\"id\" INT, \"group\" TEXT);");
        exec("INSERT INTO q (\"id\", \"group\") VALUES (1, 'a');");
        exec("UPDATE q SET \"group\" = 'b' WHERE \"id\" = 1;");
        EXPECT_EQ(query("SELECT \"group\" FROM q;"), (rows_t{"(b)"}));
    }

    TEST_F(SqlCoverageTest, LateralValues) {
        EXPECT_EQ(query("SELECT t.id, v.a, v.w FROM t CROSS JOIN LATERAL (VALUES (1, t.x), (2, t.x * 2)) AS v(a, w) ORDER BY t.id, v.a;"),
                  (rows_t{"(1, 1, 0.5)", "(1, 2, 1)", "(2, 1, 0.79)", "(2, 2, 1.58)", "(3, 1, 0.99)", "(3, 2, 1.98)"}));
        EXPECT_EQ(query("SELECT id, w FROM n, LATERAL (VALUES (x), (n), (id)) v(w) WHERE w > 1 AND id < 4 ORDER BY id, w;"),
                  (rows_t{"(1, 1.25)", "(2, 2)", "(3, 2.5)", "(3, 3)"}));
        EXPECT_EQ(query("SELECT id, column1, column2 FROM t, LATERAL (VALUES (klasse, id), ('z', NULL)) v WHERE id < 2 ORDER BY 2;"),
                  (rows_t{"(1, A, 1)", "(1, z, NULL)"}));
        EXPECT_EQ(query("SELECT v.a, SUM(v.w) FROM n CROSS JOIN LATERAL (VALUES ('n', n.n), ('b', n.b)) AS v(a, w) GROUP BY v.a ORDER BY v.a;"),
                  (rows_t{"(b, 9000000043.00)", "(n, 2.50)"}));
        // over an earlier one, and with a join after it
        EXPECT_EQ(query("SELECT t.id, w.s FROM t CROSS JOIN LATERAL (VALUES (t.id), (t.id * 10)) v(s) CROSS JOIN LATERAL (VALUES (v.s + 1)) w(s) "
                        "WHERE t.id < 3 ORDER BY 1, 2;"), (rows_t{"(1, 2)", "(1, 11)", "(2, 3)", "(2, 21)"}));
        EXPECT_EQ(query("SELECT t.id, u.id FROM t CROSS JOIN LATERAL (VALUES (t.id + 1)) v(a) JOIN t u ON u.id = v.a ORDER BY 1;"), (rows_t{"(1, 2)", "(2, 3)"}));
        EXPECT_EQ(error("SELECT 1 FROM t, LATERAL (VALUES (1, 2), (3)) v(a, b);"), "VALUES lists must all be the same length");
        EXPECT_EQ(error("SELECT 1 FROM t, LATERAL (VALUES (1)) v(a, b);"), "table \"v\" has 1 columns available but 2 columns specified");
    }

    TEST_F(SqlCoverageTest, RecursiveSteps) {
        EXPECT_EQ(query("WITH RECURSIVE r(n, p) AS (SELECT 1, CAST(1 AS BIGINT) UNION ALL SELECT n + 1, 2 * p + CASE WHEN n % 2 = 0 THEN 1 ELSE 0 END FROM r "
                        "WHERE n < 6) SELECT n, p, p >> 1 FROM r WHERE n > 4 ORDER BY n;"), (rows_t{"(5, 21, 10)", "(6, 42, 21)"}));
        EXPECT_EQ(query("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT r.n * 2 + v.a FROM r CROSS JOIN LATERAL (VALUES (0), (1)) v(a) WHERE r.n < 8) "
                        "SELECT COUNT(*), SUM(n), COUNT(DISTINCT n >> 1) FROM r;"), (rows_t{"(15, 120, 8)"}));
        EXPECT_EQ(query("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL (WITH s AS (SELECT DISTINCT n + 1 AS m FROM r WHERE n < 4) SELECT m FROM s)) "
                        "SELECT n FROM r ORDER BY n;"), (rows_t{"(1)", "(2)", "(3)", "(4)"}));
    }

    TEST_F(SqlCoverageTest, Plans) {
        const std::string p = plan("SELECT id % 2, COUNT(DISTINCT klasse), MODE() WITHIN GROUP (ORDER BY klasse DESC) FROM t WHERE CASE WHEN x > 0 THEN true END GROUP BY id % 2;");
        for (const char * part : {"count(DISTINCT klasse)", "mode(klasse DESC)", "(id % 2)", "CASE WHEN (x > 0) THEN true ELSE NULL END"}) {
            EXPECT_NE(p.find(part), std::string::npos) << part << " in " << p;
        }
        EXPECT_NE(plan("SELECT FLOOR(x) FROM t;").find("floor(x)"), std::string::npos);
        EXPECT_NE(plan("SELECT DISTINCT klasse FROM t;").find("HashAggregate"), std::string::npos);
    }

} // end anonymous namespace
