// The functions of strings (split_part, upper, lower, length, substr, strpos, replace, trims, left, right, repeat, reverse, starts_with, concat, concat_ws) and text || text

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <mutex>

#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class StringTest : public ::testing::Test {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            exec("CREATE TABLE s ( id integer NOT NULL, t text, v varchar(30) );");
            exec("INSERT INTO s VALUES (1, '19.99 EUR', 'Grüße, Welt'), (2, '  pad  ', NULL), (3, 'a,b,,c', 'xyz');");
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
            std::sort(rows.begin(), rows.end());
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

        std::unique_ptr<Database> db;
    };

    // the expected rows are those of PostgreSQL, unless noted

    TEST_F(StringTest, SplitPart) {
        EXPECT_EQ(query("SELECT id, split_part(t, ' ', 1), split_part(t, ',', -1), split_part(t, ',', 3), split_part(t, ',', 7) FROM s;"),
                  (rows_t{"(1, 19.99, 19.99 EUR, , )", "(2, ,   pad  , , )", "(3, a,b,,c, c, , )"}));
        EXPECT_EQ(query("SELECT split_part(t, ' ', 1)::numeric(10,2) * 2 FROM s WHERE id = 1;"), (rows_t{"(39.9800)"}));
        EXPECT_EQ(query("SELECT split_part(v, '', 1), split_part(v, '', 2) FROM s WHERE id = 3;"), (rows_t{"(xyz, )"}));
        EXPECT_EQ(error("SELECT split_part(t, ',', 0) FROM s;"), "field position must not be zero");
    }

    TEST_F(StringTest, CaseAndLength) {
        // upper and lower change ASCII letters only (PostgreSQL also others, by the locale)
        EXPECT_EQ(query("SELECT id, upper(t), lower(v), length(v), char_length(t), character_length(t) FROM s;"),
                  (rows_t{"(1, 19.99 EUR, grüße, welt, 11, 9, 9)", "(2,   PAD  , NULL, NULL, 7, 7)", "(3, A,B,,C, xyz, 3, 6, 6)"}));
    }

    TEST_F(StringTest, Positions) {
        // in characters of UTF-8
        EXPECT_EQ(query("SELECT id, substr(v, 2, 3), substring(t, 3), substr(t, -1, 3), strpos(v, 'Welt'), strpos(t, 'zz') FROM s;"),
                  (rows_t{"(1, rüß, .99 EUR, 1, 8, 0)", "(2, NULL, pad  ,  , NULL, 0)", "(3, yz, b,,c, a, 0, 0)"}));
        EXPECT_EQ(query("SELECT left(v, 3), right(v, -2), left(v, -9), right(v, 4) FROM s WHERE id = 1;"), (rows_t{"(Grü, üße, Welt, Gr, Welt)"}));
        EXPECT_EQ(error("SELECT substr(t, 1, -1) FROM s;"), "negative substring length not allowed");
    }

    TEST_F(StringTest, Edits) {
        EXPECT_EQ(query("SELECT id, replace(t, ',', ';'), '[' || trim(t) || ']', ltrim(t), rtrim(t, ' d'), btrim(t, 'a,') FROM s;"),
                  (rows_t{"(1, 19.99 EUR, [19.99 EUR], 19.99 EUR, 19.99 EUR, 19.99 EUR)", "(2,   pad  , [pad], pad  ,   pa,   pad  )",
                          "(3, a;b;;c, [a,b,,c], a,b,,c, a,b,,c, b,,c)"}));
        EXPECT_EQ(query("SELECT repeat(v, 2), repeat(v, -1), reverse(v), starts_with(t, 'a,') FROM s WHERE id = 3;"), (rows_t{"(xyzxyz, , zyx, 1)"}));
        EXPECT_EQ(query("SELECT reverse(v) FROM s WHERE id = 1;"), (rows_t{"(tleW ,eßürG)"}));
    }

    TEST_F(StringTest, Concatenation) {
        // concat skips NULL, || is NULL with it; both take the text of other values
        EXPECT_EQ(query("SELECT id, concat(id, ':', t, NULL, v), concat_ws('-', id, t, v), t || id, v || '!' FROM s;"),
                  (rows_t{"(1, 1:19.99 EURGrüße, Welt, 1-19.99 EUR-Grüße, Welt, 19.99 EUR1, Grüße, Welt!)", "(2, 2:  pad  , 2-  pad  ,   pad  2, NULL)",
                          "(3, 3:a,b,,cxyz, 3-a,b,,c-xyz, a,b,,c3, xyz!)"}));
        EXPECT_EQ(query("SELECT 'x' || 'y', '{4}' || '{5}', concat_ws(NULL, 'a', 'b') IS NULL;"), (rows_t{"(xy, {4}{5}, 1)"}));
        // beside an array, a quoted constant is an array if spelled as one, else an element
        EXPECT_EQ(query("SELECT ARRAY['a'] || 'd', ARRAY['a'] || '{d}', ARRAY[1, 2] || 3, 1 || ARRAY[2];"), (rows_t{"({a,d}, {a,d}, {1,2,3}, {1,2})"}));
        EXPECT_ANY_THROW(exec("SELECT concat() FROM s;"));
        EXPECT_ANY_THROW(exec("SELECT upper(id) FROM s;"));
    }

} // namespace
