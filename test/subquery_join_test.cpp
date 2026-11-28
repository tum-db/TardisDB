// JOIN ... ON (inner, cross, LEFT and RIGHT outer), table.*, coalesce, array_agg, scalar subqueries, subqueries in FROM with LIMIT, WITH in a recursive step

#include "codegen/LLVMCompat.hpp"

#include <mutex>

#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class SubqueryJoinTest : public ::testing::Test {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            exec("CREATE TABLE t ( id integer, g integer, v integer, x double precision, s text );");
            exec("INSERT INTO t VALUES (1, 1, 10, 1.5, 'a'), (2, 1, 20, 2.5, 'b'), (3, 1, 20, NULL, 'c'), (4, 2, 5, 4.0, 'd'), "
                 "(5, 2, NULL, 5.0, NULL), (6, NULL, 7, 6.0, 'f'), (7, 1, -3, 0.5, 'g'), (8, 2, 5, 4.5, 'h');");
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

        std::unique_ptr<Database> db;
    };

    // the expected rows are those of PostgreSQL, unless noted

    TEST_F(SubqueryJoinTest, Joins) {
        EXPECT_EQ(query("SELECT t.id, u.id, u.s FROM t LEFT JOIN t AS u ON t.v = u.v AND u.id > 4 ORDER BY t.id, u.id;"),
                  (rows_t{"(1, NULL, NULL)", "(2, NULL, NULL)", "(3, NULL, NULL)", "(4, 8, h)", "(5, NULL, NULL)", "(6, 6, f)", "(7, 7, g)", "(8, 8, h)"}));
        EXPECT_EQ(query("SELECT t.id, u.id FROM t AS u RIGHT OUTER JOIN t ON t.g = u.v ORDER BY t.id, u.id;"),
                  (rows_t{"(1, NULL)", "(2, NULL)", "(3, NULL)", "(4, NULL)", "(5, NULL)", "(6, NULL)", "(7, NULL)", "(8, NULL)"}));
        EXPECT_EQ(query("SELECT a.id, b.s FROM t AS a INNER JOIN t AS b ON a.id = b.id + 1 WHERE b.v > 5 ORDER BY a.id;"),
                  (rows_t{"(2, a)", "(3, b)", "(4, c)", "(7, f)"}));
        EXPECT_EQ(query("SELECT count(*) FROM t CROSS JOIN t AS u;"), (rows_t{"(64)"}));
        EXPECT_EQ(query("SELECT u.*, t.id FROM t, t AS u WHERE t.id = u.id AND t.id = 2;"), (rows_t{"(2, 1, 20, 2.5, b, 2)"}));
        // a right outer join of subqueries with coalesce, as nn2sql builds its one-hot table
        EXPECT_EQ(query("SELECT n.i, n.j, coalesce(i.v, 0) FROM (SELECT id, g AS species, 1 AS v FROM t) i RIGHT OUTER JOIN "
                        "(SELECT a.a AS i, b.b AS j FROM (SELECT generate_series AS a FROM generate_series(1, 3)) a, "
                        "(SELECT generate_series AS b FROM generate_series(1, 2)) b) n ON n.i = i.id AND n.j = i.species ORDER BY i, j;"),
                  (rows_t{"(1, 1, 1)", "(1, 2, 0)", "(2, 1, 1)", "(2, 2, 0)", "(3, 1, 1)", "(3, 2, 0)"}));
        for (const std::string wrong : {"SELECT * FROM t a FULL JOIN t b ON a.id = b.id;", "SELECT * FROM t LEFT JOIN t u ON t.id < u.id;",
                                        "SELECT * FROM t, t u LEFT JOIN t w ON u.id = w.id;", "SELECT * FROM t JOIN t u USING (id);"}) {
            EXPECT_THROW(exec(wrong), std::exception) << wrong;
        }
    }

    TEST_F(SubqueryJoinTest, Functions) {
        EXPECT_EQ(query("SELECT id, coalesce(v, -1), coalesce(s, 'none'), coalesce(x, v, 0) FROM t ORDER BY id;"),
                  (rows_t{"(1, 10, a, 1.5)", "(2, 20, b, 2.5)", "(3, 20, c, 20)", "(4, 5, d, 4)", "(5, -1, none, 5)", "(6, 7, f, 6)",
                          "(7, -3, g, 0.5)", "(8, 5, h, 4.5)"}));
        // in the order of the scan (PostgreSQL's order differs, which SQL leaves open)
        EXPECT_EQ(query("SELECT g, array_agg(id), array_agg(s) FROM t GROUP BY g ORDER BY g;"),
                  (rows_t{"(1, {1,2,3,7}, {a,b,c,g})", "(2, {4,5,8}, {d,NULL,h})", "(NULL, {6}, {f})"}));
        EXPECT_EQ(query("SELECT array_agg(a) FROM (SELECT ARRAY[id, v] AS a FROM t WHERE v IS NOT NULL) s;"),
                  (rows_t{"({{1,10},{2,20},{3,20},{4,5},{6,7},{7,-3},{8,5}})"}));
        EXPECT_EQ(query("SELECT array_agg(v) FROM t WHERE id > 100;"), (rows_t{"(NULL)"}));
        EXPECT_THROW(exec("SELECT array_agg(a) FROM (SELECT CAST(NULL AS integer[]) AS a FROM t) s;"), std::exception);
    }

    TEST_F(SubqueryJoinTest, Subqueries) {
        EXPECT_EQ(query("SELECT id, (SELECT max(v) FROM t), (SELECT count(*) FROM t WHERE g = 1) FROM t WHERE id < (SELECT min(id) + 2 FROM t) ORDER BY id;"),
                  (rows_t{"(1, 20, 4)", "(2, 20, 4)"}));
        EXPECT_EQ(query("SELECT * FROM (SELECT id FROM t ORDER BY id DESC LIMIT 3) s ORDER BY id;"), (rows_t{"(6)", "(7)", "(8)"}));
        EXPECT_EQ(query("SELECT count(*) FROM ((SELECT id FROM t LIMIT 2)) s;"), (rows_t{"(2)"}));
        EXPECT_EQ(query("(SELECT max(id) FROM t);"), (rows_t{"(8)"}));
        EXPECT_EQ(query("SELECT (SELECT s FROM t WHERE id > 100) IS NULL, (SELECT 'it''s');"), (rows_t{"(1, it's)"}));
        EXPECT_THROW(exec("SELECT (SELECT v FROM t);"), std::exception);              // more than one row
        EXPECT_THROW(exec("SELECT (SELECT u.v FROM t u WHERE u.id = t.id) FROM t;"), std::exception); // correlated
        // a step of a recursive query that is a WITH statement (PostgreSQL does not take it)
        EXPECT_EQ(query("WITH RECURSIVE r (n) AS ((SELECT 1 UNION SELECT 2) UNION ALL (WITH q AS (SELECT * FROM r) SELECT n + 2 FROM q WHERE n < 4)) "
                        "SELECT * FROM r ORDER BY n;"), (rows_t{"(1)", "(2)", "(3)", "(4)", "(5)"}));
        // row_number() without ORDER BY in the order of the scan
        EXPECT_EQ(query("SELECT id, row_number() OVER () FROM t;"),
                  (rows_t{"(1, 1)", "(2, 2)", "(3, 3)", "(4, 4)", "(5, 5)", "(6, 6)", "(7, 7)", "(8, 8)"}));
    }

} // namespace
