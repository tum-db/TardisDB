// the buffer manager (BUFFER_MANAGEMENT): columns in pages with swizzled swips, a cooling stage and a spill file

#include "codegen/LLVMCompat.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <optional>
#include <unistd.h>

#include "foundations/Parallel.hpp"
#include "foundations/Snapshot.hpp"
#include "runtime/SqlTuple.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include <gtest/gtest.h>

#if BUFFER_MANAGEMENT

namespace {

    using rows_t = std::vector<std::string>;

    /// a pool of \p bytes while the test runs, then the default again
    class SmallPool {
    public:
        explicit SmallPool(size_t bytes) { Buffer::Manager::configure(bytes); }
        ~SmallPool() { Buffer::Manager::configure(size_t(64) << 30); }
    };

    TEST(PagedColumnTest, PagesHoldAPowerOfTwoOfValues) {
        PagedColumn ints(4), texts(24), wide(70000 / 2);
        EXPECT_EQ(ints.valuesPerPage(), Buffer::pageSize / 4);
        EXPECT_EQ(texts.valuesPerPage(), size_t(2048)); // 65536 / 24 = 2730
        EXPECT_EQ(wide.valuesPerPage(), size_t(1));
        EXPECT_THROW(PagedColumn(Buffer::pageSize + 1), std::invalid_argument);
    }

    TEST(PagedColumnTest, ErrorsLeaveNoEpoch) {
        // a runtime error ends compiled code inside a scan, which then does not reach the end of its loop
        Database db;
        auto run = [&](const std::string & sql) { QueryCompiler::execute(sql, db, "main", [](Native::Sql::SqlTuple *) { }); };
        run("create table t ( k integer not null , a integer[] );");
        run("insert into t values ( 1 , '{1,2,3}' );");
        EXPECT_THROW(run("select array_fill(1, ARRAY[-1]) from t where k = 1;"), std::exception);
        EXPECT_FALSE(Buffer::Epoch::active());
        EXPECT_EQ(Buffer::Epoch::oldestActive(), UINT64_MAX);
    }

    TEST(PagedColumnTest, ValuesSurviveEviction) {
        SmallPool pool(Buffer::pageSize * 16);
        {
            // 64 pages of a column, 4 times the pool
            PagedColumn column(8);
            const size_t count = 64 * column.valuesPerPage();
            for (uint64_t i = 0; i < count; ++i) column.push_back(&i);
            std::optional<Buffer::Epoch::Guard> epoch(std::in_place);
            uint64_t sum = 0;
            for (size_t i = 0; i < count; ++i) {
                sum += *static_cast<const uint64_t *>(column.at(i));
                // a scan leaves its epoch between tuples, so that the pages it read can be reclaimed
                if (i % 1024 == 0) Buffer::Epoch::refresh();
            }
            EXPECT_EQ(sum, count * (count - 1) / 2);
            // overwrite every other page, read back
            for (size_t i = 0; i < count; i += 2 * column.valuesPerPage()) {
                *static_cast<uint64_t *>(column.mutableAt(i)) = 7;
                Buffer::Epoch::refresh();
            }
            for (size_t i = 0; i < count; ++i) {
                const uint64_t expected = (i % (2 * column.valuesPerPage()) == 0) ? 7 : i;
                ASSERT_EQ(*static_cast<const uint64_t *>(column.at(i)), expected) << i;
                if (i % 1024 == 0) Buffer::Epoch::refresh();
            }
            // an outer Guard would keep the copy in one epoch
            epoch.reset();
            std::vector<uint64_t> out(count);
            column.copyOut(0, count, reinterpret_cast<uint8_t *>(out.data()));
            EXPECT_EQ(out[1], 1u);
            EXPECT_EQ(out[count - 1], count - 1);
            Buffer::Stats stats = Buffer::Manager::instance().stats();
            EXPECT_GT(stats.evictions, 0u);
            EXPECT_GT(stats.writes, 0u);
            EXPECT_GT(stats.reads, 0u);
            EXPECT_EQ(stats.overcommitted, 0u);
        }
        // the column freed its frames
        Buffer::Stats stats = Buffer::Manager::instance().stats();
        EXPECT_EQ(stats.hot + stats.cooling, 0u);
    }

    TEST(PagedColumnTest, CoolingPagesAreSwizzledBack) {
        SmallPool pool(Buffer::pageSize * 32);
        PagedColumn column(8);
        const size_t count = 40 * column.valuesPerPage();
        for (uint64_t i = 0; i < count; ++i) column.push_back(&i);
        Buffer::Epoch::Guard epoch;
        for (int round = 0; round < 3; ++round) {
            for (size_t i = 0; i < count; i += column.valuesPerPage()) {
                ASSERT_EQ(*static_cast<const uint64_t *>(column.at(i)), i);
                Buffer::Epoch::refresh();
            }
        }
        Buffer::Stats stats = Buffer::Manager::instance().stats();
        EXPECT_GT(stats.coolingHits, 0u);
        EXPECT_GE(stats.faults, stats.coolingHits);
    }

    /// queries on a table several times larger than the pool
    class BufferTest : public ::testing::TestWithParam<size_t> {
    protected:
        static constexpr int rows = 200000; // 4 columns of 4 bytes and one of 24: about 70 pages

        void SetUp() override {
            pool = std::make_unique<SmallPool>(Buffer::pageSize * 24);
            db = std::make_unique<Database>();
            exec("CREATE TABLE t ( id integer NOT NULL, a integer NOT NULL, b integer NOT NULL, c integer NOT NULL, s text );");
            exec("INSERT INTO t SELECT i, i - 7 * (i / 7), 2 * i, 1, 'v' || CAST(i - 10 * (i / 10) AS text) FROM generate_series(1, " + std::to_string(rows) + ") AS g(i);");
        }

        void TearDown() override {
            db.reset();
            pool.reset();
        }

        void exec(const std::string & sql, const std::string & branch = "master") {
            QueryCompiler::execute(sql, *db, branch, [](Native::Sql::SqlTuple *) { });
        }

        /// \returns The rows of the query with GetParam() threads and morsels of 4096 tuples, sorted
        rows_t query(const std::string & sql) {
            const size_t threads = Parallel::threads, morselSize = Parallel::morselSize;
            Parallel::threads = GetParam();
            Parallel::morselSize = 4096;
            rows_t result;
            std::mutex mutex;
            QueryCompiler::execute(sql, *db, "master", [&](Native::Sql::SqlTuple * tuple) {
                std::lock_guard<std::mutex> lock(mutex);
                result.push_back(Native::Sql::toString(*tuple));
            });
            Parallel::threads = threads;
            Parallel::morselSize = morselSize;
            std::sort(result.begin(), result.end());
            return result;
        }

        std::unique_ptr<SmallPool> pool;
        std::unique_ptr<Database> db;
    };

    TEST_P(BufferTest, ScansSpill) {
        const long long n = rows;
        EXPECT_EQ(query("SELECT count(*), sum(id), sum(b), sum(c) FROM t;"),
                  (rows_t{"(" + std::to_string(n) + ", " + std::to_string(n * (n + 1) / 2) + ", " + std::to_string(n * (n + 1)) + ", " + std::to_string(n) + ")"}));
        EXPECT_EQ(query("SELECT a, count(*) FROM t WHERE a < 2 GROUP BY a;"), (rows_t{"(0, 28571)", "(1, 28572)"}));
        EXPECT_EQ(query("SELECT s, count(*) FROM t WHERE s = 'v3' GROUP BY s;"), (rows_t{"(v3, 20000)"}));
        EXPECT_EQ(query("SELECT id, s FROM t WHERE id = 123457;"), (rows_t{"(123457, v7)"}));
        Buffer::Stats stats = Buffer::Manager::instance().stats();
        EXPECT_GT(stats.evictions, 0u);
        EXPECT_GT(stats.reads, 0u);
    }

    TEST_P(BufferTest, UpdatesAreWrittenBack) {
        exec("UPDATE t SET c = 3 WHERE a = 0;");
        exec("UPDATE t SET s = 'changed' WHERE id = 2;");
        // the pages are evicted (and written) before they are read again
        EXPECT_EQ(query("SELECT sum(c) FROM t;"), (rows_t{"(" + std::to_string(rows + 2 * 28571) + ")"}));
        EXPECT_EQ(query("SELECT id, s FROM t WHERE id < 4;"), (rows_t{"(1, v1)", "(2, changed)", "(3, v3)"}));
        EXPECT_GT(Buffer::Manager::instance().stats().writes, 0u);
    }

    TEST_P(BufferTest, BranchesReadInPlaceValues) {
        exec("CREATE BRANCH b FROM master;");
        exec("UPDATE t VERSION b SET c = 5 WHERE id <= 10;");
        exec("UPDATE t SET c = 9 WHERE id > 199990;");
        EXPECT_EQ(query("SELECT sum(c) FROM t VERSION b;"), (rows_t{"(" + std::to_string(rows + 40) + ")"}));
        EXPECT_EQ(query("SELECT sum(c) FROM t;"), (rows_t{"(" + std::to_string(rows + 80) + ")"}));
    }

    TEST_P(BufferTest, SnapshotsStoreThePages) {
        char path[] = "/tmp/tardisdb-buffer-test-XXXXXX";
        const int fd = mkstemp(path);
        ASSERT_GE(fd, 0);
        close(fd);
        Snapshot::store(*db, path);
        db = Snapshot::load(path);
        std::remove(path);
        EXPECT_EQ(query("SELECT count(*), sum(b) FROM t;"), (rows_t{"(" + std::to_string(rows) + ", " + std::to_string(1LL * rows * (rows + 1)) + ")"}));
        EXPECT_EQ(query("SELECT id, s FROM t WHERE id = 99999;"), (rows_t{"(99999, v9)"}));
    }

    INSTANTIATE_TEST_CASE_P(Threads, BufferTest, ::testing::Values(size_t(1), size_t(4)));

} // end anonymous namespace

#endif
