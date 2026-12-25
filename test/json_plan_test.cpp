// Plans read back from JSON: the plan of EXPLAIN (VERBOSE, FORMAT JSON) of a query, executed by executePlan(), has the rows of the query and its operators

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <mutex>
#include <regex>

#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class JsonPlanTest : public ::testing::Test {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            exec("CREATE TABLE t ( a integer NOT NULL, b integer, s text, x double precision, n numeric(10,2), d date, arr integer[] );");
            exec("INSERT INTO t VALUES (1, 2, 'x', 0.5, 1.25, '2026-12-04', ARRAY[1,2,3]), (3, 4, 'it''s', -1.5, 2.00, '2000-01-01', ARRAY[4]), "
                 "(5, NULL, 'a longer text than fifteen bytes', 2.0, NULL, NULL, NULL), (7, 4, NULL, 0, 3.50, '1999-12-31', ARRAY[[1,2],[3,4]]);");
            exec("CREATE TABLE u ( a integer NOT NULL, c integer, v varchar(10) );");
            exec("INSERT INTO u VALUES (1, 5, 'one'), (3, 7, 'three'), (3, 1, 'drei'), (9, 9, NULL);");
            exec("CREATE TABLE big ( k integer NOT NULL, w integer );");
            std::string values;
            for (int k = 0; k < 200; ++k) values += (k ? ", (" : "(") + std::to_string(k) + ", " + std::to_string(k % 7) + ")";
            exec("INSERT INTO big VALUES " + values + ";");
            exec("CREATE INDEX ON big (k);");
            exec("CREATE TABLE one ( k integer NOT NULL );");
            exec("INSERT INTO one VALUES (3), (150);");
            exec("CREATE BRANCH b FROM main;");
            exec("UPDATE t VERSION b SET s = 'changed in b' WHERE a = 1;");
            exec("DELETE FROM u VERSION b WHERE a = 9;");
        }

        void TearDown() override {
            QueryCompiler::setSetting("enable_hashjoin", "on");
            QueryCompiler::setSetting("enable_mergejoin", "on");
        }

        void exec(const std::string & sql) {
            QueryCompiler::execute(sql, *db, "master", [](Native::Sql::SqlTuple *) { });
        }

        rows_t query(const std::string & sql, bool ordered = false) {
            rows_t rows;
            std::mutex mutex;
            QueryCompiler::execute(sql, *db, "master", [&](Native::Sql::SqlTuple * tuple) {
                std::lock_guard<std::mutex> lock(mutex);
                rows.push_back(Native::Sql::toString(*tuple));
            });
            if (!ordered) std::sort(rows.begin(), rows.end());
            return rows;
        }

        std::string plan(const std::string & sql, const char * explain = "EXPLAIN (VERBOSE, FORMAT JSON) ") {
            std::string json;
            QueryCompiler::execute(explain + sql, *db, "master", [&](Native::Sql::SqlTuple * tuple) { json = Native::Sql::toString(*tuple->values[0]); });
            return json;
        }

        rows_t run(const std::string & json, bool ordered = false) {
            rows_t rows;
            std::mutex mutex;
            QueryCompiler::executePlan(json, *db, [&](Native::Sql::SqlTuple * tuple) {
                std::lock_guard<std::mutex> lock(mutex);
                rows.push_back(Native::Sql::toString(*tuple));
            });
            if (!ordered) std::sort(rows.begin(), rows.end());
            return rows;
        }

        /// \returns The node types of the plan, in their order
        static std::vector<std::string> nodes(const std::string & json) {
            static const std::regex type("\"Node Type\": \"([^\"]+)\"");
            std::vector<std::string> out;
            for (auto it = std::sregex_iterator(json.begin(), json.end(), type); it != std::sregex_iterator(); ++it) out.push_back((*it)[1]);
            return out;
        }

        /// The query and its plan read back give the same rows, and the plan runs with the same operators
        void same(const std::string & sql, bool ordered = false) {
            SCOPED_TRACE(sql);
            const std::string json = plan(sql);
            const rows_t expected = query(sql, ordered);
            EXPECT_FALSE(expected.empty());
            EXPECT_EQ(run(json, ordered), expected) << json;
            std::string ran;
            QueryCompiler::executePlan(json, *db, [&](Native::Sql::SqlTuple * tuple) { ran = Native::Sql::toString(*tuple->values[0]); }, nullptr, true);
            EXPECT_EQ(nodes(ran), nodes(json)) << ran;
        }

        std::string error(const std::string & json) {
            try {
                run(json);
            } catch (const std::exception & e) {
                return e.what();
            }
            return "no error";
        }

        std::unique_ptr<Database> db;
    };

    TEST_F(JsonPlanTest, ScansFiltersAndMaps) {
        same("SELECT * FROM t;");
        same("SELECT a, s FROM t WHERE (b > 1 AND s <> 'x') OR b IS NULL;");
        same("SELECT a, b * 2 + 1, x / 3, n * 1.5, CAST(a AS text) || s, coalesce(b, -1), NOT (a = 3) FROM t;");
        same("SELECT a, s FROM t WHERE s = 'it''s' OR s IN ('x', 'y') OR a BETWEEN 6 AND 8;");
        same("SELECT a, d FROM t WHERE d < '2026-01-01';");
        same("SELECT * FROM t VERSION b WHERE a < 4;");
        same("SELECT k, w FROM big WHERE k = 42;"); // an index scan
        EXPECT_EQ(nodes(plan("SELECT k, w FROM big WHERE k = 42;")).back(), "Index Scan");
    }

    TEST_F(JsonPlanTest, StringsAndArrays) {
        same("SELECT a, upper(s), substr(s, 2, 3), replace(s, 'x', 'y'), length(s), split_part(s, ' ', 2), concat(s, '-', a), concat_ws('/', s, b), "
             "ltrim(s, 'a'), left(s, 2), starts_with(s, 'it'), s || '!' FROM t;");
        same("SELECT a, arr[1], arr[1:2], arr[2:], array_append(arr, 9), cardinality(arr), 2 = ANY (arr), arr @> ARRAY[1], array_to_string(arr, ','), "
             "array_length(arr, 1), ARRAY[a, b] FROM t WHERE a < 7;");
        same("SELECT a, ARRAY[x, 1.0] * 2, ARRAY[x, x] ** ARRAY[[1.0], [2.0]], sig(x), abs(x), 2 ^ a FROM t;");
    }

    TEST_F(JsonPlanTest, Joins) {
        same("SELECT t.a, u.c, u.v FROM t, u WHERE t.a = u.a;");
        same("SELECT x.a, y.b FROM t x, t y WHERE x.a + 1 = y.b;"); // the same table twice
        same("SELECT t.a, u.c FROM t, u WHERE t.a = u.a AND t.b + 3 = u.c;");
        same("SELECT t.a, u.c FROM t LEFT JOIN u ON t.a = u.a;");
        same("SELECT t.a, u.c FROM t VERSION b, u VERSION b WHERE t.a = u.a;");
        same("SELECT one.k, big.w FROM one, big WHERE one.k = big.k;"); // an index join
        EXPECT_NE(plan("SELECT one.k, big.w FROM one, big WHERE one.k = big.k;").find("Index Join"), std::string::npos);
        QueryCompiler::setSetting("enable_hashjoin", "off");
        same("SELECT t.a, u.c FROM t, u WHERE t.a = u.a;"); // a merge join
        EXPECT_NE(plan("SELECT t.a, u.c FROM t, u WHERE t.a = u.a;").find("Merge Join"), std::string::npos);
    }

    TEST_F(JsonPlanTest, AggregatesAndWindows) {
        same("SELECT b, count(*), count(s), sum(a), avg(x), min(s), max(n), array_agg(a) FROM t GROUP BY b;");
        same("SELECT t.a, sum(c * 2) FROM t, u WHERE t.a = u.a GROUP BY t.a HAVING sum(c) > 1;");
        same("SELECT b + 1, count(*) * 2 FROM t GROUP BY b;");
        same("SELECT count(*), sum(b), max(s) FROM t;");
        same("SELECT a, row_number() OVER (ORDER BY a), rank() OVER (PARTITION BY b ORDER BY a DESC), lag(b, 1, 0) OVER (ORDER BY a), "
             "sum(b) OVER (ORDER BY a ROWS BETWEEN 1 PRECEDING AND CURRENT ROW), ntile(2) OVER (ORDER BY a), percent_rank() OVER (ORDER BY b NULLS FIRST), "
             "count(*) OVER (), avg(x) OVER (ORDER BY a RANGE BETWEEN 2 PRECEDING AND 2 FOLLOWING) FROM t;");
    }

    TEST_F(JsonPlanTest, CasesAndDistinct) {
        same("SELECT a, CASE WHEN b > 2 THEN 'x' WHEN x < 0 THEN s END, greatest(a, b, 4), least(x, n), a >> 1, a << 2, a & 5, a | 8, a # 3, a % 4 FROM t;");
        same("SELECT a, floor(x), ceil(x), round(x), trunc(x), sign(x), round(n, 1), CAST(b > 2 AS integer) FROM t;");
        same("SELECT count(DISTINCT b), sum(DISTINCT b), mode() WITHIN GROUP (ORDER BY b), mode() WITHIN GROUP (ORDER BY a DESC), count(*) FILTER (WHERE b = 4) FROM t;");
        same("SELECT a % 3, count(DISTINCT s) FROM t GROUP BY a % 3;");
        same("SELECT DISTINCT b FROM t;");
    }

    TEST_F(JsonPlanTest, OrderAndLimit) {
        same("SELECT a, b FROM t ORDER BY b DESC NULLS LAST, a;", true);
        same("SELECT a, b FROM t ORDER BY b NULLS FIRST LIMIT 2 OFFSET 1;", true);
        same("SELECT a FROM t ORDER BY x * -1;", true); // by an expression not selected
        same("SELECT u.v, t.s FROM t, u WHERE t.a = u.a ORDER BY u.c LIMIT 2;", true);
        const std::string json = plan("SELECT a FROM t ORDER BY a DESC LIMIT 2;");
        EXPECT_EQ(nodes(json).front(), "Limit");
        EXPECT_EQ(nodes(json)[1], "Sort");
    }

    TEST_F(JsonPlanTest, Errors) {
        EXPECT_EQ(error(plan("SELECT a + 1 FROM t;", "EXPLAIN (FORMAT JSON) ")),
                  "JSON plan: the Table Scan has no \"Output\": write the plan with EXPLAIN (VERBOSE, FORMAT JSON)");
        EXPECT_EQ(error(plan("WITH w AS (SELECT a FROM t) SELECT * FROM w;", "EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) ")),
                  "JSON plan: the plan does not end with a Result, but with a Queries");
        EXPECT_EQ(error("[{\"Plan\": {\"Node Type\": \"Result\", }}]"), "JSON plan: expected a string at offset 34");
        const std::string json = plan("SELECT a, b FROM t WHERE a > 1;");
        EXPECT_EQ(error(std::regex_replace(json, std::regex("\"Relation Name\": \"t\""), "\"Relation Name\": \"nothing\"")), "JSON plan: table \"nothing\" does not exist");
        EXPECT_EQ(error(std::regex_replace(json, std::regex("\\(a > "), "(c > ")), "column 'c' does not exist");
    }

} // namespace
