// lambda functions as values: stored in columns of a signature, called, passed to other lambdas, partially applied, in the map operator

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <unistd.h>

#include "foundations/Parallel.hpp"
#include "foundations/Snapshot.hpp"
#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include "semanticAnalyser/Lambda.hpp"
#include "sqlParser/SQLParser.hpp"
#include <gtest/gtest.h>

namespace {

    using rows_t = std::vector<std::string>;

    class LambdaTest : public ::testing::Test {
    protected:
        void SetUp() override {
            db = std::make_unique<Database>();
            exec("CREATE TABLE fo ( id integer, f lambda(float8, float8 -> float8), d text );");
            exec("INSERT INTO fo VALUES (1, lambda(x, y)(x + y), 'add'), (2, lambda(x, y)(x - y), 'subtract'), (3, lambda(x, y)(x * y), 'multiply');");
            exec("CREATE TABLE ho ( id integer, g lambda(float8, float8, float8, (float8, float8 -> float8) -> float8), d text );");
            exec("INSERT INTO ho VALUES (1, lambda(a, b, c, op)(c + op(a, b)), 'c plus op'), (2, lambda(a, b, c, op)(c * op(a, b)), 'c times op'), "
                 "(3, lambda(a, b, c, op)(op(a, b) - c), 'op minus c');");
            exec("CREATE TABLE n ( x float8, y float8, z float8 );");
            exec("INSERT INTO n VALUES (1, 2, 10), (3, 4, 0.5), (-1, 5, 2);");
        }

        QueryCompiler::StatementResult exec(const std::string & sql, const std::string & branch = "master") {
            return QueryCompiler::execute(sql, *db, branch, [](Native::Sql::SqlTuple *) { });
        }

        /// The rows, sorted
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

        std::string error(const std::string & sql) {
            try {
                query(sql);
            } catch (const std::exception & e) {
                return e.what();
            }
            return "";
        }

        std::unique_ptr<Database> db;
    };

    TEST_F(LambdaTest, Storage) {
        EXPECT_EQ(query("SELECT f FROM fo;"), (rows_t{"(lambda(x, y)(x * y))", "(lambda(x, y)(x + y))", "(lambda(x, y)(x - y))"}));
        // the same lambda is one value, however it is written
        exec("INSERT INTO fo VALUES (4, lambda(x,y)( (x+y) ), 'again'), (5, NULL, 'none'), (6, 'lambda(a, b)(a / b)', 'of a string');");
        EXPECT_EQ(query("SELECT f, count(*) FROM fo GROUP BY f;"), (rows_t{"(NULL, 1)", "(lambda(a, b)(a / b), 1)", "(lambda(x, y)(x * y), 1)",
                                                                             "(lambda(x, y)(x + y), 2)", "(lambda(x, y)(x - y), 1)"}));
        EXPECT_EQ(query("SELECT a.id, b.id FROM fo a, fo b WHERE a.f = b.f AND a.id < b.id;"), (rows_t{"(1, 4)"}));
        // of a select list, of another column, of SET
        exec("INSERT INTO fo SELECT 7, lambda(u, v)(v), 'second';");
        exec("INSERT INTO fo SELECT 8, f, 'copied' FROM fo WHERE id = 7;");
        exec("UPDATE fo SET f = lambda(x, y)(y - x) WHERE id = 7;");
        EXPECT_EQ(query("SELECT f, f(1, 2) FROM fo WHERE id >= 7;"), (rows_t{"(lambda(u, v)(v), 2)", "(lambda(x, y)(y - x), 1)"}));
        EXPECT_EQ(query("SELECT 'f: ' || f FROM fo WHERE id = 1;"), (rows_t{"(f: lambda(x, y)(x + y))"}));
        exec("ALTER TABLE n ADD COLUMN square lambda(float8 -> float8) DEFAULT lambda(v)(v * v);");
        EXPECT_EQ(query("SELECT square(x) FROM n;"), (rows_t{"(1)", "(1)", "(9)"}));
    }

    TEST_F(LambdaTest, Signatures) {
        // the spelling of types does not matter
        EXPECT_EQ(Lambdas::parseType("lambda(float, double precision->real)").length, Lambdas::parseType("lambda( float8 ,float8 -> float8 )").length);
        EXPECT_EQ(Lambdas::signature(Lambdas::parseType("lambda(int, (text, numeric(10, 2) -> bool), lambda(float[] -> float) -> date)")).text,
                  "lambda(int4, (text, numeric(10,2) -> bool), (float8[] -> float8) -> date)");
        for (std::string type : {"lambda", "lambda()", "lambda(float8)", "lambda(float8 -> )", "lambda(float8 -> nothing)", "lambda(float8, -> float8)", "lambda((float8) -> float8)", "lambda(float8 -> float8"}) {
            EXPECT_THROW(Lambdas::parseType(type), std::exception) << type;
        }
        // a lambda is checked when it is written
        EXPECT_NE(error("INSERT INTO fo VALUES (4, lambda(x)(x), '');").find("has 2 parameters, not 1"), std::string::npos);
        EXPECT_NE(error("INSERT INTO fo VALUES (4, lambda(x, y)(x + z), '');").find("'z' is no parameter"), std::string::npos);
        EXPECT_NE(error("INSERT INTO fo VALUES (4, lambda(x, y)(x || y), '');").find("is of type text"), std::string::npos);
        EXPECT_NE(error("INSERT INTO fo VALUES (4, lambda(x, x)(x), '');").find("more than once"), std::string::npos);
        EXPECT_NE(error("INSERT INTO fo VALUES (4, lambda(x, y)(sum(x)), '');"), "");
        EXPECT_NE(error("INSERT INTO fo VALUES (4, lambda(x, y)(fo.f(x, y)), '');"), "");
        EXPECT_NE(error("INSERT INTO fo VALUES (4, 5, '');"), "");
        EXPECT_NE(error("INSERT INTO ho VALUES (4, lambda(a, b, c, op)(op(a)), '');").find("called with 1 arguments"), std::string::npos);
        // ... and its calls when the query is analysed
        EXPECT_NE(error("SELECT f(1) FROM fo;").find("called with 1 arguments"), std::string::npos);
        EXPECT_NE(error("SELECT f('a', 2) FROM fo;"), "");
        EXPECT_NE(error("SELECT d(1, 2) FROM fo;").find("function d does not exist"), std::string::npos);
        EXPECT_NE(error("SELECT h.g(1, 2, 3, h.g) FROM ho h;").find("takes lambda(float8, float8 -> float8)"), std::string::npos);
        EXPECT_NE(error("SELECT _ FROM fo;").find("only allowed as an argument"), std::string::npos);
        EXPECT_NE(error("SELECT lambda(x)(x) FROM fo;"), "");
        EXPECT_NE(error("SELECT (lambda(x)(x))(1) FROM fo;"), "");
        EXPECT_NE(error("INSERT INTO ho SELECT 4, f, '' FROM fo;"), "");
        EXPECT_EQ(query("SELECT count(*) FROM fo;"), (rows_t{"(3)"}));
    }

    TEST_F(LambdaTest, Text) {
        // the text is read back as the same expression
        for (std::string body : {"x + y * x", "(x + y) * x", "x - (y - x)", "x - y - x", "-x ^ 2", "-(x ^ 2)", "x / (y * x)", "- -x", "x * -2", "@ x + y", "abs(x)::int4::float8",
                                 "coalesce(x, y, 1)", "CAST(lambda(a, b)(a * b) AS lambda(float8, float8 -> float8))(x + 1, y)"}) {
            const auto node = tardisParser::SQLParser::parseExpression(body);
            const std::string text = sqlExpressions::toSql(node);
            EXPECT_EQ(sqlExpressions::toSql(tardisParser::SQLParser::parseExpression(text)), text) << body;
            exec("DELETE FROM fo WHERE id = 9;");
            exec("INSERT INTO fo VALUES (9, lambda(x, y)(" + body + "), '');");
            EXPECT_EQ(query("SELECT f(x, y) FROM fo, n WHERE id = 9;"),
                      query("SELECT " + (body.find("lambda") == std::string::npos ? body : "(x + 1) * y") + " FROM n;")) << body << ": " << text;
        }
        for (std::string body : {"x < y AND NOT x = 1 OR y >= 2", "x BETWEEN 1 AND 2", "x IN (1, 3) AND y IS NOT NULL", "NOT (x < y OR x > 2)", "(x < y) = (y < x)"}) {
            exec("CREATE TABLE IF NOT EXISTS p ( p lambda(float8, float8 -> bool) );");
            exec("DELETE FROM p WHERE p IS NOT NULL;");
            exec("INSERT INTO p VALUES (lambda(x, y)(" + body + "));");
            EXPECT_EQ(query("SELECT x, y FROM p, n WHERE p.p(x, y);"), query("SELECT x, y FROM n WHERE " + body + ";")) << body;
        }
    }

    TEST_F(LambdaTest, Calls) {
        EXPECT_EQ(query("SELECT d, f(x, y) FROM n, fo;"), (rows_t{"(add, 3)", "(add, 4)", "(add, 7)", "(multiply, -5)", "(multiply, 12)", "(multiply, 2)",
                                                                   "(subtract, -1)", "(subtract, -1)", "(subtract, -6)"}));
        // in conditions, join conditions, aggregates, groups and as keys
        EXPECT_EQ(query("SELECT x FROM n, fo WHERE id = 1 AND f(x, y) > 3;"), (rows_t{"(-1)", "(3)"}));
        EXPECT_EQ(query("SELECT a.x, b.x FROM fo, n a JOIN n b ON fo.f(a.x, b.x) > 3 WHERE fo.id = 1;"), (rows_t{"(1, 3)", "(3, 1)", "(3, 3)"}));
        EXPECT_EQ(query("SELECT d, sum(f(x, y)) FROM n, fo GROUP BY d HAVING sum(f(x, y)) > 0;"), (rows_t{"(add, 14)", "(multiply, 9)"}));
        EXPECT_EQ(query("SELECT d, fo.f(sum(x), max(y)) FROM n, fo GROUP BY d, f;"), (rows_t{"(add, 8)", "(multiply, 15)", "(subtract, -2)"}));
        EXPECT_NE(error("SELECT d, fo.f(sum(x), max(y)) FROM n, fo GROUP BY d;").find("GROUP BY"), std::string::npos);
        EXPECT_EQ(query("SELECT f(x, y) FROM n, fo WHERE id = 1 ORDER BY f(x, y) DESC LIMIT 1;"), (rows_t{"(7)"}));
        EXPECT_EQ(query("SELECT f(f(x, 1), f(2, y)) FROM n, fo WHERE id = 3 AND x = 3;"), (rows_t{"(24)"}));
        EXPECT_EQ(query("WITH w AS (SELECT f FROM fo WHERE id = 2) SELECT w.f(5, 3) FROM w;"), (rows_t{"(2)"}));
        EXPECT_EQ(query("SELECT s.f(5, 3) FROM (SELECT f FROM fo WHERE id = 1 UNION ALL SELECT f FROM fo WHERE id = 3) s;"), (rows_t{"(15)", "(8)"}));
        EXPECT_EQ(query("WITH RECURSIVE it (i, v) AS (SELECT 1, 1.0::float8 UNION ALL SELECT i + 1, fo.f(v, v) FROM it, fo WHERE fo.id = 1 AND i < 5) SELECT max(v) FROM it;"), (rows_t{"(16)"}));
        // the lambda of each row
        EXPECT_EQ(query("SELECT x, f(x, y) FROM n, fo WHERE id = CAST(x AS integer);"), (rows_t{"(1, 3)", "(3, 12)"}));
        // NULL: as an argument, as the lambda, and as an argument of lambda type
        exec("INSERT INTO n VALUES (NULL, 1, 2);");
        exec("INSERT INTO fo VALUES (4, NULL, 'null'), (5, lambda(x, y)(coalesce(x, y)), 'coalesce');");
        EXPECT_EQ(query("SELECT d, f(x, y) FROM n, fo WHERE y = 1;"), (rows_t{"(add, NULL)", "(coalesce, 1)", "(multiply, NULL)", "(null, NULL)", "(subtract, NULL)"}));
        EXPECT_EQ(query("SELECT ho.g(1, 2, 3, fo.f) FROM fo, ho WHERE fo.id = 4 AND ho.id = 1;"), (rows_t{"(NULL)"}));
        EXPECT_EQ(query("SELECT f(NULL, 2) FROM fo WHERE id = 5;"), (rows_t{"(2)"}));
        // a column not given by an INSERT into a table without NULL
        exec("CREATE TABLE required ( id integer, f lambda(float8 -> float8) NOT NULL );");
        exec("INSERT INTO required (id) VALUES (1);");
        EXPECT_EQ(query("SELECT f(1) FROM required;"), (rows_t{"(NULL)"}));
    }

    TEST_F(LambdaTest, Types) {
        exec("CREATE TABLE t ( a lambda(text, int4 -> text), b lambda(float8[], float8[] -> float8[]), c lambda(int4 -> int4), d lambda(date, bool -> bool), "
             "e lambda(numeric(10, 2), bigint -> numeric(12, 3)), f lambda(int4 -> float8) );");
        exec("INSERT INTO t VALUES (lambda(s, i)(s || ' ' || repeat('longer than a short text', i)), lambda(x, y)(x + y), lambda(i)(i / 2), "
             "lambda(d, b)(b AND d < '2020-01-01'), lambda(n, l)(n * 2), lambda(i)(i / 2));");
        EXPECT_EQ(query("SELECT a('a', 2), a('b', 0), b('{1,2}', '{3,4}'), c(7), d('2019-05-05', true), e(1.25, 3), f(7) FROM t;"),
                  (rows_t{"(a longer than a short textlonger than a short text, b , {4,6}, 3, 1, 2.500, 3)"}));
        EXPECT_EQ(query("SELECT a(_, 3), b(_, '{1,2}'), d(_, true), e(_, 5), c(_) FROM t;"),
                  (rows_t{"(lambda(s)(s || ' ' || repeat('longer than a short text', 3)), lambda(x)(x + '{1,2}'::float8[]), lambda(d)(true AND d < '2020-01-01'), lambda(n)(n * 2), lambda(i)(i / 2))"}));
        EXPECT_EQ(query("SELECT a(fo.d, fo.id - 1) FROM t, fo WHERE fo.id < 3;"), (rows_t{"(add )", "(subtract longer than a short text)"}));
        // many arrays: in the memory of the query
        EXPECT_EQ(query("SELECT sum(CAST(array_length(b(ARRAY[i, 2.0], '{3,4}'), 1) AS integer)) FROM t, (SELECT x AS i FROM n) m;"), (rows_t{"(6)"}));
    }

    TEST_F(LambdaTest, HigherOrder) {
        // every combination of functions of three orders, against their expressions in SQL
        exec("CREATE TABLE hoho ( id integer, h lambda(float8, float8, float8, (float8, float8 -> float8), (float8, float8, float8, (float8, float8 -> float8) -> float8) -> float8) );");
        exec("INSERT INTO hoho VALUES (1, lambda(a, b, c, op, hop)(hop(a, b, c, op) + 1.0)), (2, lambda(a, b, c, op, hop)(2.0 * hop(a, b, c, op))), "
             "(3, lambda(a, b, c, op, hop)(hop(a, b, c, op) - op(a, b)));");
        const std::vector<std::string> first = {"(x + y)", "(x - y)", "(x * y)"};
        for (size_t f = 0; f < first.size(); ++f) {
            const std::string & op = first[f];
            const std::vector<std::string> second = {"(z + " + op + ")", "(z * " + op + ")", "(" + op + " - z)"};
            for (size_t g = 0; g < second.size(); ++g) {
                const std::string & hop = second[g];
                const std::vector<std::string> third = {hop + " + 1.0", "2.0 * " + hop, hop + " - " + op};
                for (size_t h = 0; h < third.size(); ++h) {
                    EXPECT_EQ(query("SELECT hoho.h(x, y, z, fo.f, ho.g) FROM n, fo, ho, hoho WHERE fo.id = " + std::to_string(f + 1) + " AND ho.id = " + std::to_string(g + 1) +
                                    " AND hoho.id = " + std::to_string(h + 1) + ";"),
                              query("SELECT " + third[h] + " FROM n;")) << f << g << h;
                }
            }
        }
        EXPECT_EQ(query("SELECT count(*) FROM n, fo, ho, hoho WHERE hoho.h(x, y, z, fo.f, ho.g) > -1000;"), (rows_t{"(81)"}));
        // a lambda written as the argument
        EXPECT_EQ(query("SELECT ho.g(1, 2, 3, lambda(p, q)(p * 10 + q)) FROM ho;"), (rows_t{"(15)", "(36)", "(9)"}));
        EXPECT_EQ(query("SELECT CAST(lambda(v, w)(w(v) * 2) AS lambda(float8, (float8 -> float8) -> float8))(x, lambda(u)(u + 1)) FROM n;"), (rows_t{"(0)", "(4)", "(8)"}));
        // the arguments take the types of the parameters: 7 / 2 of float8
        exec("CREATE TABLE c ( h lambda(int4, (float8 -> float8) -> float8) );");
        exec("INSERT INTO c VALUES (lambda(i, g)(g(i) + g(i + 1)));");
        EXPECT_EQ(query("SELECT h(7, lambda(v)(v / 2 + v)) FROM c;"), (rows_t{"(22.5)"}));
        // an argument of several uses is computed once: both are the same random number
        exec("CREATE TABLE r ( h lambda((float8 -> float8) -> float8) );");
        exec("INSERT INTO r VALUES (lambda(g)(g(random())));");
        EXPECT_EQ(query("SELECT h(lambda(v)(v - v)) FROM r, n;"), (rows_t{"(0)", "(0)", "(0)"}));
    }

    TEST_F(LambdaTest, PartialApplication) {
        EXPECT_EQ(query("SELECT g(_, 5, 2, _) FROM ho;"), (rows_t{"(lambda(a, op)(2::float8 * op(a, 5::float8)))", "(lambda(a, op)(2::float8 + op(a, 5::float8)))", "(lambda(a, op)(op(a, 5::float8) - 2::float8))"}));
        EXPECT_EQ(query("SELECT ho.g(_, _, 5, fo.f) FROM ho, fo WHERE ho.id = 1 AND fo.id = 1;"), (rows_t{"(lambda(a, b)(5::float8 + (a + b)))"}));
        EXPECT_EQ(query("SELECT f(_, _) FROM fo WHERE id = 1;"), (rows_t{"(lambda(x, y)(x + y))"}));
        // constants are folded
        EXPECT_EQ(query("SELECT ho.g(1, 2, _, fo.f) FROM ho, fo WHERE ho.id = 2 AND fo.id = 1;"), (rows_t{"(lambda(c)(c * 3::float8))"}));
        // of each row, NULL included
        exec("INSERT INTO n VALUES (NULL, 0, 0);");
        EXPECT_EQ(query("SELECT f(x, _) FROM fo, n WHERE id = 1;"), (rows_t{"(lambda(y)(-1::float8 + y))", "(lambda(y)(1::float8 + y))", "(lambda(y)(3::float8 + y))", "(lambda(y)(NULL::float8 + y))"}));
        exec("DELETE FROM n WHERE x IS NULL;");
        // the lambdas it yields are stored, in columns of their signature only, and applied
        exec("CREATE TABLE one ( fn lambda(float8 -> float8), d text );");
        exec("INSERT INTO one SELECT ho.g(_, 2, 3, fo.f), ho.d || fo.d FROM ho, fo;");
        EXPECT_NE(error("INSERT INTO one SELECT ho.g(_, _, 3, fo.f), '' FROM ho, fo;"), "");
        EXPECT_EQ(query("SELECT count(*), sum(abs(one.fn(x) - ho.g(x, 2, 3, fo.f))) FROM one, ho, fo, n WHERE one.d = ho.d || fo.d;"), (rows_t{"(27, 0)"}));
    }

    TEST_F(LambdaTest, Residuals) {
        // a residual applied later equals the direct call
        exec("CREATE TABLE unary ( fn lambda(float8 -> float8), d text );");
        exec("INSERT INTO unary VALUES (lambda(x)(x * x), 'square'), (lambda(x)(x + 1.0), 'increment');");
        exec("CREATE TABLE wrapper ( fn lambda((float8 -> float8), float8 -> float8) );");
        exec("INSERT INTO wrapper VALUES (lambda(g, x)(g(x) + x));");
        // f(a, op, helper) = op(helper, a): the helper is only passed on
        exec("CREATE TABLE threaded ( fn lambda(float8, ((float8 -> float8), float8 -> float8), (float8 -> float8) -> float8) );");
        exec("INSERT INTO threaded VALUES (lambda(a, op, helper)(op(helper, a)));");
        const rows_t direct = query("SELECT u.d, t.fn(3.0, w.fn, u.fn) FROM threaded t, wrapper w, unary u;");
        EXPECT_EQ(direct, (rows_t{"(increment, 7)", "(square, 12)"}));

        exec("CREATE TABLE scalar ( fn lambda(float8 -> float8), d text );");
        exec("INSERT INTO scalar SELECT t.fn(_, w.fn, u.fn), u.d FROM threaded t, wrapper w, unary u;");
        EXPECT_EQ(query("SELECT fn FROM scalar;"), (rows_t{"(lambda(a)(a * a + a))", "(lambda(a)(a + 1.0 + a))"}));
        EXPECT_EQ(query("SELECT d, fn(3.0) FROM scalar;"), direct);

        exec("CREATE TABLE helper ( fn lambda((float8 -> float8) -> float8) );");
        exec("INSERT INTO helper SELECT t.fn(3.0, w.fn, _) FROM threaded t, wrapper w;");
        EXPECT_EQ(query("SELECT u.d, h.fn(u.fn) FROM helper h, unary u;"), direct);

        // the lambda passed on stays in the body until op is known
        exec("CREATE TABLE op ( fn lambda(((float8 -> float8), float8 -> float8) -> float8), d text );");
        exec("INSERT INTO op SELECT t.fn(3.0, _, u.fn), u.d FROM threaded t, unary u;");
        EXPECT_EQ(query("SELECT fn FROM op;"), (rows_t{"(lambda(op)(op(lambda(x)(x * x), 3::float8)))", "(lambda(op)(op(lambda(x)(x + 1.0), 3::float8)))"}));
        EXPECT_EQ(query("SELECT op.d, op.fn(w.fn) FROM op, wrapper w;"), direct);

        // in two stages
        exec("CREATE TABLE stage1 ( fn lambda(float8, (float8 -> float8) -> float8) );");
        exec("INSERT INTO stage1 SELECT t.fn(_, w.fn, _) FROM threaded t, wrapper w;");
        exec("CREATE TABLE stage2 ( fn lambda((float8 -> float8) -> float8) );");
        exec("INSERT INTO stage2 SELECT fn(3.0, _) FROM stage1;");
        EXPECT_EQ(query("SELECT u.d, s.fn(u.fn) FROM stage2 s, unary u;"), direct);
    }

    TEST_F(LambdaTest, Closures) {
        // a lambda that takes values of another and passes them on: h(x, g(_, x))
        exec("CREATE TABLE outer_ ( h lambda(float8, (float8, float8 -> float8), ((float8 -> float8), float8 -> float8) -> float8) );");
        exec("INSERT INTO outer_ VALUES (lambda(x, g, twice)(twice(g(_, x), x + 1)));");
        exec("CREATE TABLE twice ( fn lambda((float8 -> float8), float8 -> float8) );");
        exec("INSERT INTO twice VALUES (lambda(f, x)(f(f(x)) + x * x));");
        // g = x - y: (x + 1 - x) - x + (x + 1)^2
        EXPECT_EQ(query("SELECT o.h(n.x, lambda(x, y)(x - y), t.fn) FROM outer_ o, twice t, n;"), query("SELECT 1 - x + (x + 1) * (x + 1) FROM n;"));
        // stored without its functions, then with them
        exec("CREATE TABLE stored ( h lambda(float8, ((float8 -> float8), float8 -> float8) -> float8) );");
        exec("INSERT INTO stored SELECT o.h(_, lambda(x, y)(x - y), _) FROM outer_ o;");
        EXPECT_EQ(query("SELECT s.h(n.x, t.fn) FROM stored s, twice t, n;"), query("SELECT 1 - x + (x + 1) * (x + 1) FROM n;"));
        // a lambda as the result
        exec("CREATE TABLE curried ( h lambda(float8, (float8, float8 -> float8) -> (float8 -> float8)) );");
        exec("INSERT INTO curried VALUES (lambda(x, g)(g(x, _)));");
        EXPECT_EQ(query("SELECT h(n.x, fo.f) FROM curried, fo, n WHERE fo.id = 1;"), (rows_t{"(lambda(y)(-1::float8 + y))", "(lambda(y)(1::float8 + y))", "(lambda(y)(3::float8 + y))"}));
        // names of one lambda do not capture those of another
        exec("CREATE TABLE swap ( h lambda(float8, float8, (float8, float8 -> float8) -> float8) );");
        exec("INSERT INTO swap VALUES (lambda(x, y, f)(f(y + 1, x + 1) * 1000 + f(x, y)));");
        EXPECT_EQ(query("SELECT h(1, 2, lambda(x, y)(x * x * 10 + y * y)) FROM swap;"), (rows_t{"(94014)"}));
        EXPECT_EQ(query("SELECT h(_, 2, lambda(y, x)(y * y * 10 + x * x)) FROM swap;").size(), 1u);
        exec("CREATE TABLE last ( h lambda(float8 -> float8) );");
        exec("INSERT INTO last SELECT h(_, 2, lambda(y, x)(y * y * 10 + x * x)) FROM swap;");
        EXPECT_EQ(query("SELECT h(1) FROM last;"), (rows_t{"(94014)"}));
    }

    TEST_F(LambdaTest, Map) {
        EXPECT_EQ(query("SELECT * FROM map(lambda(a:[x:float, y:float], b:[f:(float, float -> float)])(b.f(a.x, a.y) * 2), (SELECT x, y FROM n), (SELECT f FROM fo WHERE id = 1));"),
                  (rows_t{"(-1, 5, lambda(x, y)(x + y), 8)", "(1, 2, lambda(x, y)(x + y), 6)", "(3, 4, lambda(x, y)(x + y), 14)"}));
        EXPECT_EQ(query("SELECT d, sum(result) FROM map(lambda(a, b)(b.f(a.x, a.y)), n, fo) m GROUP BY d;"), (rows_t{"(add, 14)", "(multiply, 9)", "(subtract, -8)"}));
        EXPECT_EQ(query("SELECT avg(m.result) FROM map(lambda(a, b)((b.g(a.x, a.y, a.z, b.f) + b.g(a.y, a.x, a.z, b.f)) / 2), (SELECT * FROM n), (SELECT fo.f, ho.g FROM fo, ho)) m;"),
                  query("SELECT avg((ho.g(x, y, z, fo.f) + ho.g(y, x, z, fo.f)) / 2) FROM n, fo, ho;"));
        EXPECT_EQ(query("SELECT count(*) FROM map(lambda(a, b)(a.r + b.f(1, 2)), (SELECT result AS r FROM map(lambda(a, b)(b.f(a.x, a.y)), n, fo)), fo);"), (rows_t{"(27)"}));
        EXPECT_EQ(query("SELECT * FROM map(lambda(a, b)(b.f(a.x, a.y)), (SELECT x, y FROM n), (SELECT f FROM fo)) WHERE result > 5 ORDER BY result LIMIT 1;"),
                  (rows_t{"(3, 4, lambda(x, y)(x + y), 7)"}));
        for (std::string call : {"map(lambda(a)(1), n, fo)", "map(lambda(a, b)(b.f(1, 2)), n)", "map(lambda(a, b), n, fo)", "map(lambda(a:x, b)(1), n, fo)", "map(lambda(a, b)(b.f(1)), n, fo)"}) {
            EXPECT_NE(error("SELECT * FROM " + call + ";"), "") << call;
        }
    }

    TEST_F(LambdaTest, Branches) {
        exec("CREATE BRANCH b FROM master;");
        exec("UPDATE fo VERSION b SET f = lambda(x, y)(x * 100 + y) WHERE id = 1;");
        EXPECT_EQ(query("SELECT f(1, 2) FROM fo WHERE id = 1;"), (rows_t{"(3)"}));
        EXPECT_EQ(query("SELECT f(1, 2) FROM fo VERSION b WHERE id = 1;"), (rows_t{"(102)"}));
        EXPECT_EQ(query("SELECT f FROM DIFF(fo VERSION master, fo VERSION b) WHERE id = 1;").size(), 2u);
        exec("MERGE BRANCH b INTO master;");
        EXPECT_EQ(query("SELECT f(1, 2) FROM fo WHERE id = 1;"), (rows_t{"(102)"}));
    }

    TEST_F(LambdaTest, Files) {
        char path[] = "/tmp/tardisdb-lambda-test-XXXXXX";
        const int fd = mkstemp(path);
        ASSERT_GE(fd, 0);
        close(fd);
        exec("CREATE BRANCH b FROM master;");
        exec("UPDATE fo VERSION b SET f = lambda(x, y)(x * 100 + y) WHERE id = 1;");
        exec("INSERT INTO fo VALUES (4, NULL, 'null');");
        Snapshot::store(*db, path);
        db = Snapshot::load(path);
        EXPECT_EQ(query("SELECT id, f, f(1, 2) FROM fo;"), (rows_t{"(1, lambda(x, y)(x + y), 3)", "(2, lambda(x, y)(x - y), -1)", "(3, lambda(x, y)(x * y), 2)", "(4, NULL, NULL)"}));
        EXPECT_EQ(query("SELECT f(1, 2) FROM fo VERSION b WHERE id = 1;"), (rows_t{"(102)"}));
        EXPECT_EQ(query("SELECT ho.g(1, 2, 3, fo.f) FROM fo, ho WHERE fo.id = 1 AND ho.id = 1;"), (rows_t{"(6)"}));
        exec("COPY fo TO '" + std::string(path) + "' CSV;");
        exec("CREATE TABLE copied ( id integer, f lambda(float8, float8 -> float8), d text );");
        exec("COPY copied FROM '" + std::string(path) + "' CSV;");
        EXPECT_EQ(query("SELECT id, f FROM copied;"), query("SELECT id, f FROM fo;"));
        std::remove(path);
    }

    TEST_F(LambdaTest, StoredCode) {
        // the analysis generates the LLVM code of a lambda, also of a higher-order one; the INSERT compiles it
        const uint32_t first = Lambdas::parseType("lambda(float8, float8 -> float8)").length;
        const uint32_t second = Lambdas::parseType("lambda(float8, float8, (float8, float8 -> float8) -> float8)").length;
        exec("CREATE TABLE f ( k integer, f lambda(float8, float8 -> float8) );");
        exec("CREATE TABLE g ( k integer, g lambda(float8, float8, (float8, float8 -> float8) -> float8) );");
        std::string fs, gs;
        for (int k = 1; k <= 12; ++k) {
            fs += (k > 1 ? ", (" : "(") + std::to_string(k) + ", lambda(stored, y)(stored * " + std::to_string(k) + " - y))";
            gs += (k > 1 ? ", (" : "(") + std::to_string(k) + ", lambda(stored, y, f)(f(stored, y) + f(y, stored) * " + std::to_string(k) + "))";
        }
        exec("INSERT INTO f VALUES " + fs + ";");
        exec("INSERT INTO g VALUES " + gs + ";");
        std::vector<const Lambdas::Lambda *> lambdas;
        for (int k = 1; k <= 12; ++k) {
            lambdas.push_back(Lambdas::parse("lambda(stored, y)(stored * " + std::to_string(k) + " - y)", first));
            lambdas.push_back(Lambdas::parse("lambda(stored, y, f)(f(stored, y) + f(y, stored) * " + std::to_string(k) + ")", second));
        }
        std::vector<std::string> code;
        for (auto * lambda : lambdas) {
            EXPECT_FALSE(lambda->llvm.empty()) << lambda->text;
            EXPECT_NE(lambda->code[0].load(), nullptr) << lambda->text;
            EXPECT_NE(lambda->code[1].load(), nullptr) << lambda->text;
            code.push_back(lambda->llvm);
        }
        // more combinations than are inlined: the others take the functions as arguments; with and without NULL
        exec("CREATE TABLE present ( x float8 NOT NULL, y float8 NOT NULL );");
        exec("INSERT INTO present SELECT x, y FROM n;");
        for (std::string table : {"n", "present"}) {
            EXPECT_EQ(query("SELECT f.k, g.k, x, g.g(x, y, f.f) FROM " + table + ", f, g;"),
                      query("SELECT f.k, g.k, x, (x * f.k - y) + (y * f.k - x) * g.k FROM " + table + ", f, g;"));
        }
        exec("INSERT INTO n VALUES (NULL, 1, 1);");
        EXPECT_EQ(query("SELECT count(*), count(g.g(x, y, f.f)) FROM n, f, g;"), (rows_t{"(576, 432)"}));
        size_t compiled = 0, inlined = 0;
        for (size_t i = 0; i < lambdas.size(); ++i) {
            EXPECT_EQ(lambdas[i]->llvm, code[i]); // the same code
            compiled += lambdas[i]->code[0].load() != nullptr || lambdas[i]->code[1].load() != nullptr;
            inlined += lambdas[i]->applied[1].size(); // by the two queries of nullable columns
        }
        EXPECT_GT(compiled, 0u);
        EXPECT_GT(inlined, 0u);
        EXPECT_LT(inlined, 144u);
        // a lambda known at run time only, the result of another
        exec("CREATE TABLE choose ( h lambda(float8, (float8, float8 -> float8) -> (float8 -> float8)), a lambda((float8 -> float8), float8 -> float8) );");
        exec("INSERT INTO choose VALUES (lambda(x, g)(g(x, _)), lambda(f, x)(f(x) * 2));");
        EXPECT_EQ(query("SELECT a(h(x, fo.f), y) FROM choose, n, fo WHERE fo.id = 1 AND x = 3;"), (rows_t{"(14)"}));
    }

    TEST_F(LambdaTest, CompiledAtInsert) {
        // the lambdas that INSERT, UPDATE and COPY store are compiled at the end of the statement; others at their first call
        const uint32_t unary = Lambdas::parseType("lambda(float8 -> float8)").length;
        auto compiled = [&](const std::string & text) {
            const Lambdas::Lambda * lambda = Lambdas::parse(text, unary);
            EXPECT_EQ(lambda->code[0].load() != nullptr, lambda->code[1].load() != nullptr) << text;
            return lambda->code[1].load() != nullptr;
        };
        EXPECT_FALSE(compiled("lambda(x)(x * 17::float8)"));
        EXPECT_EQ(query("SELECT f(x, _) FROM fo, n WHERE id = 1 AND x = 3;"), (rows_t{"(lambda(y)(3::float8 + y))"}));
        EXPECT_FALSE(compiled("lambda(y)(3::float8 + y)"));

        exec("CREATE TABLE one ( k integer, fn lambda(float8 -> float8) );");
        exec("INSERT INTO one VALUES (1, lambda(x)(x * 17::float8));");
        EXPECT_TRUE(compiled("lambda(x)(x * 17::float8)"));
        exec("INSERT INTO one SELECT 2, f(x, _) FROM fo, n WHERE id = 1 AND x = 1;");
        EXPECT_TRUE(compiled("lambda(y)(1::float8 + y)"));
        EXPECT_FALSE(compiled("lambda(y)(3::float8 + y)"));
        exec("UPDATE one SET fn = lambda(x)(x - 23::float8) WHERE k = 1;");
        EXPECT_TRUE(compiled("lambda(x)(x - 23::float8)"));
        EXPECT_NE(error("INSERT INTO one VALUES (3, lambda(x)(x / 29::float8), 'too many');"), "");
        EXPECT_FALSE(compiled("lambda(x)(x / 29::float8)"));
        EXPECT_EQ(query("SELECT k, one.fn(2) FROM one;"), (rows_t{"(1, -21)", "(2, 3)"}));
    }

    TEST_F(LambdaTest, CrossProducts) {
        // workers join blocks of tuples, also a join above another, with text and NULL: as one thread does
        const size_t threads = Parallel::threads, morselSize = Parallel::morselSize;
        exec("CREATE TABLE a ( i integer, s text );");
        exec("INSERT INTO a SELECT i, 'text longer than fifteen bytes ' || CAST(i AS text) FROM generate_series(1, 3001) AS g(i);");
        exec("INSERT INTO a VALUES (NULL, NULL);");
        exec("CREATE TABLE b ( j integer, t varchar(20) );");
        exec("INSERT INTO b VALUES (1, 'one'), (2, 'two'), (NULL, NULL);");
        exec("CREATE TABLE c ( k bigint NOT NULL );");
        exec("INSERT INTO c VALUES (10), (20);");
        exec("CREATE TABLE empty ( e integer );");
        const std::vector<std::string> queries = {
                "SELECT count(*), sum(i), count(s), max(s), min(t), sum(j), sum(k) FROM a, b, c;", "SELECT t, k, count(*), sum(i) FROM a, b, c GROUP BY t, k;",
                "SELECT count(*), sum(i + j + k) FROM a, b, c WHERE i > j * 100 AND i + j < k * 100;", "SELECT count(*) FROM a, b;", "SELECT count(*) FROM a, empty;",
                "SELECT count(*), sum(x.i), sum(j) FROM a x, b, a y WHERE x.i = y.i;", "SELECT s, t FROM a, b WHERE i < 4;", "SELECT d, sum(f(i, k)) FROM a, c, fo GROUP BY d;",
                "SELECT g.d, f.d, sum(g.g(i, k, 1, f.f)) FROM a, c, fo f, ho g GROUP BY g.d, f.d;", "SELECT row_number() OVER (ORDER BY i, j), s FROM a, b WHERE i < 3;"};
        for (const std::string & sql : queries) {
            Parallel::threads = 1;
            const rows_t expected = query(sql);
            Parallel::threads = 4;
            for (size_t size : {size_t(64), size_t(1000), size_t(16384)}) {
                Parallel::morselSize = size;
                EXPECT_EQ(query(sql), expected) << sql << " with morsels of " << size;
            }
            Parallel::morselSize = morselSize;
        }
        Parallel::threads = threads;
    }

    TEST_F(LambdaTest, Workers) {
        // many rows with many lambdas, whose workers compile them
        const size_t threads = Parallel::threads, morselSize = Parallel::morselSize;
        exec("CREATE TABLE d ( x float8 NOT NULL );");
        exec("INSERT INTO d SELECT CAST(i AS float8) FROM generate_series(1, 20000) AS g(i);");
        exec("CREATE TABLE many ( k integer, f lambda(float8 -> float8), g lambda(float8, (float8 -> float8) -> float8) );");
        std::string values;
        for (int i = 0; i < 60; ++i) {
            values += (i ? ", (" : "(") + std::to_string(i) + ", lambda(x)(x * " + std::to_string(i) + "), lambda(x, f)(f(x + 1) - f(x) + " + std::to_string(i % 7) + "))";
        }
        exec("INSERT INTO many VALUES " + values + ";");
        for (size_t workers : {size_t(1), size_t(4)}) {
            Parallel::threads = workers;
            Parallel::morselSize = 1024;
            EXPECT_EQ(query("SELECT count(*), sum(f(x)) FROM d, many;"), (rows_t{"(1200000, 354017700000)"}));
            // f(x + 1) - f(x) is k
            EXPECT_EQ(query("SELECT sum(a.g(x, b.f) - b.k - CAST(a.k - 7 * (a.k / 7) AS float8)) FROM d, many a, many b WHERE a.k < 10;"), (rows_t{"(0)"}));
            EXPECT_EQ(query("SELECT count(*) FROM d, many WHERE f(x) = x * k;"), (rows_t{"(1200000)"}));
        }
        Parallel::threads = threads;
        Parallel::morselSize = morselSize;
        // an error in a lambda ends the query
        exec("INSERT INTO many VALUES (60, lambda(x)(ln(x - 10000)), NULL);");
        EXPECT_NE(error("SELECT sum(f(x)) FROM d, many WHERE k = 60;").find("logarithm"), std::string::npos);
        EXPECT_EQ(query("SELECT sum(f(x)) FROM d, many WHERE k = 1;"), (rows_t{"(200010000)"}));
    }

} // end anonymous namespace
