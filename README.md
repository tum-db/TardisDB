# TardisDB with branch-native MVCC

This branch (`branch-native`) makes branches native to TardisDB's multi-version concurrency control:
interval labels decide visibility, one scan answers queries over many branches, and branches merge,
change their schema and are garbage-collected when dropped. `pgserver` serves PostgreSQL clients.
It contains the code and the evaluation of the paper *No Time to Branch: Multi-Version Concurrency
Control for Agentic Database Workloads* (Maximilian E. Schüle, ICDE 2027, DEFT track).

## Building with LLVM 18

Tested on Ubuntu 24.04 with GCC 13.3, LLVM 18 and Boost 1.83:

```
sudo apt install cmake g++ llvm-18-dev libboost-all-dev libreadline-dev zlib1g-dev libtinfo-dev
git clone https://github.com/tum-db/TardisDB.git && cd TardisDB && git checkout branch-native
mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Release -DINTERVAL_VISIBILITY=ON -DTARDISDB_LLVM_VERSION=18 ..
make -j branchBench tester sql pgserver
```

| Target | |
|---|---|
| `sql` | interactive shell over an empty in-memory database (see [SQL shell](#sql-shell)) |
| `pgserver` | server for PostgreSQL clients: `pgserver -p 55433`, then `psql -h 127.0.0.1 -p 55433 -d tardisdb` |
| `branchBench` | the benchmark driver of the paper (`--mode=depth`, `crossbranch`, `agentic`, `fork`, `cycles`, `verify`, ...) |
| `tester` | the test suite; it passes except for `InteropTest.*`, which crashes on the original TardisDB as well |

The paper compares four builds, selected by CMake options:

| Build | CMake options | Variant |
|---|---|---|
| lineage | `-DINTERVAL_VISIBILITY=OFF` | TardisDB's lineage map, a call into C++ per version |
| interval | `-DINTERVAL_VISIBILITY=ON` | interval labels, with a membership bitmap per branch |
| clineage | `-DINTERVAL_VISIBILITY=OFF -DCOMPILED_LINEAGE=ON` | the lineage compiled into the scans |
| lazy | `-DINTERVAL_VISIBILITY=ON -DLAZY_MEMBERSHIP=ON` | interval labels with lazy membership |

With any of them, `-DBUFFER_MANAGEMENT=ON` keeps the values of the columns in 64 KiB pages of a buffer
manager with pointer swizzling, spilled to a file beyond the budget `TARDISDB_BUFFER_POOL` (e.g. `4G`);
see `benchmark/branch-native/NOTES.md`.

A first measurement, the scan of the leaf of a branch chain over its depth:

```
./branchBench --mode=depth --n=1000000 --frac=0.01 --runs=5 --threads=18 --depths=0,1,2,4,8,16,32,64,128,256
```

## Reproducing the paper's evaluation

`benchmark/branch-native/run.sh` builds the four variants, runs the benchmarks and plots every
evaluation figure except the comparison with Dolt into `figures.pdf`. It runs natively with LLVM 18,
the environment of the paper's numbers, or in a Docker container with LLVM 7. Both give the same
results within run-to-run variation (`benchmark/branch-native/results/llvm/`).

```
NATIVE=1 benchmark/branch-native/run.sh ~/tardisdb-results     # natively, LLVM 18
benchmark/branch-native/run.sh ~/tardisdb-results              # in the container, LLVM 7
```

The output directory gets the builds (`build/`), the CSVs and `figures.pdf`. Compare `figures.pdf`
with the paper, or the CSVs with ours in `benchmark/branch-native/results/paper/` (same file names and
columns). Either way takes about 78 minutes on the machine of the paper
([below](#machine-of-the-paper)), builds included, and 90 minutes with the phases `extra` and `check`.

Requirements:

* Linux on x86-64, a git checkout (the scripts locate the source with `git rev-parse`), Python 3
  (standard library only), and `pdflatex` with `pgfplots` for the figures (on Debian and Ubuntu:
  `texlive-latex-extra`, `texlive-pictures`, `texlive-fonts-recommended`).
* Natively: the packages of [Building with LLVM 18](#building-with-llvm-18); `LLVM_VERSION` selects
  another LLVM. In the container: Docker usable without `sudo`; `Dockerfile` installs Ubuntu 20.04,
  GCC 9.4, LLVM 7 and Boost 1.71, mounts the source read-only and writes only to the output directory.
* 18 cores and 36 hardware threads for the paper setup, 8 GiB of memory, and 350 MB of disk for the
  builds. On a smaller machine, see [Fewer cores](#fewer-cores): the numbers then differ, but the shape
  of the figures should not.

### Phases

`run.sh <output directory> [phases]` runs the phases of `bench.sh`, pinned to the cores below, and
prints the time of each; the times below were the same natively and in the container. The default is
`paper scaling plot`; phases can be combined in any order, e.g. `run.sh ~/r "depth plot"`, and `plot`
alone skips the builds.

| Phase | Measures | Builds | Cores | Time |
|---|---|---|---|---|
| `paper` | `depth crossbranch loops fork gc` | | 0-17 | 25 min |
| `depth` | scan of the leaf of a branch chain over its depth, with 0 % and 1 % updates per level | lineage, clineage, interval (also with a version map) | 0-17 | 3 min |
| `crossbranch` | sum per branch over k branches forked from `main`: k queries, k scans in one query, branch-shared scan | interval, clineage | 0-17 | 10 min |
| `loops` | the agent loops mcts, beam and bisect in SQL, per phase, `LOOP_RUNS` (3) times; writes the traces | lineage, interval, lazy | 0-17 | 12 min |
| `fork` | latency of a fork over the table size, with bitmaps and with lazy membership | interval, lazy | 0-17 | <1 min |
| `gc` | versions after every snapshot and drop of bisect and the time of each, and the agent loops at their end, with and without collection | lazy | 0-17 | 2 min |
| `scaling` | the scans of `depth` (all variants) and `crossbranch` (interval, clineage) with 1, 2, 4, 8, 16, 18, 32 and 36 threads | lineage, clineage, interval (also with a version map) | 0-35 | 48 min |
| `plot` | `summarize.py` (medians, speedups, the excerpt of the listing), then `plots/plot.sh` | | | <1 min |
| `extra` | measured, not plotted: min/max, the lineage map across branches, fork without labels, `ALTER TABLE` | lineage, interval | 0-17 | 5 min |
| `check` | `tester` and `branchBench --mode=verify` against a reference model (serial, 8 and 36 threads, branch-local columns); output in `check.txt` | all | 0-35 | 9 min |

The four builds take 3 minutes. Single queries are medians of 5 runs after a warm-up, forks of 7, the
loops of `LOOP_RUNS` runs.

### Which file gives which figure

Figure numbers are those of the submitted paper. The paper inputs the figure sources of
`benchmark/branch-native/plots/` unchanged (as `figures/eval-*.tex`, with `\datadir` pointing to its
copy of the results).

| Paper | Figure source | Phase | Files | Columns |
|---|---|---|---|---|
| Figs. 6 and 9: branch trees of the benchmarks | `lineage.tex` (drawn) | | | |
| Fig. 7a: scan of the leaf of a branch chain over its depth (the paper shows 1 % updates) | `depth.tex` | `depth` | `mt18_{lineage,clineage,interval}_frac{0,0.01}.csv`; with a version map `mt18_interval_vmap_frac{0,0.01}.csv` | `depth`, `scan_leaf_ms`, `scan_main_ms` |
| Fig. 8a: sum per branch over k branches (the paper shows 1 % updates) | `crossbranch.tex` | `crossbranch` | `mt18_cb_{interval,clineage}_frac{0.01,0.001}.csv` | `k`, `separate_ms` (k queries), `perbranch_ms` (k scans in one query), `shared_ms` (branch-shared scan) |
| Figs. 7b and 8b: speedup over threads (the paper splits the curves by benchmark) | `scaling.tex` | `scaling` | `scaling_{cb,depth}_t<threads>.csv` and `scaling_{depth_lineage,depth_clineage,depth_vmap,cb_clineage}_t<threads>.csv`, collected in `scaling.csv` | `threads`, `*_speedup` |
| Listing 2: excerpt of `beam` | | `loops` | `trace_beam.sql`, cut into `trace_beam_excerpt.sql` | |
| Fig. 10: agent loops per phase | `loops.tex` | `loops` | `loops_{lineage,interval,lazy}_r{1,2,3}.csv`, medians in `loops.csv` | `fork_s`, `mutate_s` (update), `evaluate_s`, `resolve_s` (drop, merge), `compile_s`, `membership_mib` |
| Fig. 11: garbage collection in bisect | `gc.tex` | `gc` | `gc_bisect_lazy_gc{true,false}.csv` | `step` (256 snapshots, then 256 drops), `versions_mib`, `ms` (time of the step) |
| Fig. 12: TardisDB and Dolt through their servers | `compare.tex` | `compare/run.sh` | `compare_{chain,fanout}_{tardisdb,dolt}.csv`, `compare_loops_{mcts,beam,bisect}_{tardisdb,dolt}.csv`, collected in `compare_loops.csv` | `leaf_sum_ms`; `one_query_ms`, `per_branch_ms`; phases in s |
| Text of V-B and V-C | | `fork`, `gc` | `fork_{eager,lazy}.csv`, `gc_bisect_lazy_gc{true,false}.csv` | |
| not in the paper | | `extra`, `gc` | `mt18_cb_interval_minmax_frac0.01.csv`, `mt18_cb_lineage_frac0.01.csv`, `fork.csv`, `schema.csv`, `gc_loops_lazy_gc{true,false}.csv` | |

To rebuild the paper's figures from our results without running anything:

```
cp -r benchmark/branch-native/results/paper ~/paper-results
benchmark/branch-native/plots/plot.sh ~/paper-results        # ~/paper-results/figures.pdf
```

`results/paper/` holds one run of `NATIVE=1 run.sh <dir> "paper scaling extra check plot"` and one of
`NATIVE=1 compare/run.sh <dir>` from a clean checkout (LLVM 18, November 2026); `scaling` was then rerun
with the same builds for 1, 2, 4, 8, 16, 18, 32 and 36 threads, and extended by the other variants of the chain and the fan-out with compiled lineage. `gc_bisect_lazy_gc{true,false}.csv`
were measured afterwards with the same builds; the earlier create-and-drop cycles (`--mode=cycles`) are in `results/gc/`.

### The comparison with Dolt (Fig. 12)

```
NATIVE=1 DOLT=<path to dolt> PYTHON=<python with psycopg2 and pymysql> benchmark/branch-native/compare/run.sh ~/tardisdb-results
benchmark/branch-native/plots/plot.sh ~/tardisdb-results
```

`compare/run.sh` builds `pgserver` natively (or, without `NATIVE=1`, in the container) and runs it on
cores 0-17, starts
`dolt sql-server` on the same cores (Dolt 2.7.2 in the paper, from
[github.com/dolthub/dolt/releases](https://github.com/dolthub/dolt/releases)), and drives both from
cores 18-35 with `compare/compare.py`. The loops replay the traces of the `loops` phase (by default
those in `results/paper/`; a second argument names another directory). It takes 44 minutes; run it
into the same directory as `run.sh` to get all figures in one `figures.pdf`. Environment: `CORES`,
`CLIENT_CORES`, `THREADS`, `N`, `DEPTHS`, `KS`, `RUNS`, `MODES`, `TOPOLOGIES` (see the script).

### Fewer cores

| Variable | Default | Meaning |
|---|---|---|
| `CORES` | `0-17` | cores of all phases but `scaling` and `check` |
| `THREADS` | `18` | threads per query in those phases |
| `ALL_CORES` | `0-35` | cores of `scaling`, `check` and the builds in the container |
| `SCALING_THREADS` | `1 2 4 8 16 18 32 36` | thread counts of `scaling` |
| `LOOP_RUNS` | `3` | runs of each loop |
| `JOBS` | `16` | parallel build jobs |

For example, natively on 8 cores:
`NATIVE=1 CORES=0-7 THREADS=8 ALL_CORES=0-7 SCALING_THREADS="1 2 4 8" JOBS=8 benchmark/branch-native/run.sh ~/r8`.

### Contents of `benchmark/branch-native/`

| Path | Content |
|---|---|
| `run.sh`, `bench.sh` | the paper's measurements: `run.sh` builds and runs the phases of `bench.sh` |
| `summarize.py` | medians of the loop runs, speedups over threads, the excerpt of the listing |
| `plots/` | the figures of the evaluation (pgfplots/TikZ), `figures.tex` and `plot.sh` |
| `compare/` | the comparison with Dolt: `run.sh` and the driver `compare.py` |
| `Dockerfile` | the build and run environment of the paper |
| `results/paper/` | the CSVs and traces of the paper |
| `results/<experiment>/` | further measurements, one directory per experiment (`fork`, `depth`, `agentic`, `crossbranch`, `clineage`, `llvm`, `diffmerge`, `gc`, `concurrent`) |
| `experiments.sh` | reruns those experiments natively with LLVM 18, eager and lazy membership |
| `asis/` | the measurements of unmodified TardisDB (commit `9edb4a4`) |
| `visbench.cpp` | standalone comparison of the lineage-map test and interval labels |
| `web/` | the [web interface](#web-interface): `server.py` and the page `index.html` |
| `AGENTIC_BENCHMARK.md` | design of the agentic benchmark (`branchBench --mode=agentic`) |
| `NOTES.md` | what changed in TardisDB for each experiment, how it was checked, what it measured |

### Machine of the paper

Ubuntu 24.04.5 LTS (Linux 7.0), Intel Xeon W-2295 (3.00 GHz, 4.60 GHz turbo, 18 cores, 36 hardware
threads, 24.75 MiB L3), 128 GiB DDR4 ECC at 2933 MT/s, 512 GB NVMe SSD; all data resides in main memory.
The paper's numbers were measured natively with GCC 13.3 and LLVM 18.1.3.

## Branch-aware SQL

The statements run in `sql`, in `pgserver` and in `branchBench`:

```sql
CREATE BRANCH b17 FROM main;
UPDATE stock VERSION b17 SET s_quantity = s_quantity - 5 WHERE s_i_id = 42;
CREATE INDEX ON stock (s_i_id) VERSION b17;
ALTER TABLE customer VERSION b17 ADD COLUMN c_tier INTEGER DEFAULT 0;
ALTER TABLE customer VERSION b17 ALTER COLUMN c_balance TYPE numeric(14,2) USING c_balance * 1.1;
SELECT branch, sum(ol_amount) FROM order_line VERSION ALL DESCENDANTS OF main GROUP BY branch;
SELECT * FROM DIFF(customer VERSION b17, customer VERSION main);
MERGE BRANCH b17 INTO main ON CONFLICT KEEP SOURCE;
DROP BRANCH b17 CASCADE;
```

`benchmark/branch-native/NOTES.md` describes their semantics and limits;
`test/branch_statements_test.cpp`, `test/schema_test.cpp` and `test/dialect_test.cpp` test them,
including randomised comparisons with a reference model. Statements may be issued from several threads
at once (one agent per branch); NOTES.md, concurrent clients, describes what excludes what. In
`pgserver`, a transaction block (`BEGIN` ... `COMMIT`) has snapshot isolation in a private branch that
`COMMIT` merges back and `ROLLBACK` drops; `BEGIN ISOLATION LEVEL SERIALIZABLE` or `SET default_transaction_isolation =
'serializable'` also fails a commit (40001) that read a table others wrote since. A statement that fails leaves no writes (`SET atomic_statements = off`
keeps them, for comparisons), and a data directory makes the database durable ([below](#a-data-directory-sql--d-and-pgserver--d)). `ALTER COLUMN ... TYPE` puts a column of the new type in the
place of the old one in the branch; versions without its value convert the old one on read, and `SET
alter_column_type = eager` (the default) or `lazy` decides whether the statement rewrites them
(`test/alter_type_test.cpp`). Strings cast explicitly to numbers, dates and the other types, and the string
functions of PostgreSQL (`split_part`, `substr`, `replace`, `||`, ...) are there (`test/string_test.cpp`). No column may be named `tid`, the hidden column of the tuple ids (as `ctid` in PostgreSQL). Columns declared without `NOT NULL` take `NULL` values in
every branch: `WHERE` has SQL's three-valued logic, aggregates skip `NULL`s, and `MERGE` and `DIFF`
treat two `NULL`s as equal (`test/null_test.cpp`). Columns may be arrays of PostgreSQL (`integer[]`,
`text[]`, ... of any number of dimensions, with their functions and operators) and of type
`double precision`; the select list, `WHERE` and `SET` take expressions (`test/array_test.cpp`).
Queries may start with `WITH [RECURSIVE]` and combine `SELECT`s with `UNION`, `INTERSECT` and
`EXCEPT` (each also with `ALL`); `VALUES` and
`SELECT` without `FROM` are queries too (`test/cte_test.cpp`). Table functions return tables in `FROM`
(the alias names a single column, `AS f(a, b)` the columns) and, of one column, in the select list of a
query without `FROM`; their arguments are constant expressions, and `TableFunctions::add` registers more
(`test/table_function_test.cpp`). `generate_series(start, stop [, step])` of integers, bigints and
numerics is one (`test/series_test.cpp`). Subqueries in `FROM` (`(SELECT ...) [AS] s [(a, b)]`, also
without an alias and nested) are parts of the plan of the query that reads them, those with `ORDER BY`, `LIMIT`,
set operations or `WITH` run before it into temporary tables, and uncorrelated scalar subqueries (`(SELECT max(v) FROM t)`)
are computed before it as constants; a query in parentheses and a step of a recursive query that is a `WITH` statement
are queries too; `[INNER] JOIN ... ON` and `CROSS JOIN` join as a list of `FROM`, `LEFT` and `RIGHT [OUTER] JOIN` of two
relations on equalities null-extend in a hash join, `FROM t AS a` names a relation, `t.*` selects its columns,
`coalesce` gives the first argument that is not NULL, and `array_agg` collects values (arrays into one more dimension;
`test/subquery_join_test.cpp`); `LIMIT` and `OFFSET` end any query, `INSERT INTO t [(columns)] SELECT ...` inserts its rows (in the plan of the query, unless it reads `t` or is a `WITH`, set operation, `ORDER BY` or `LIMIT`), `*` may
stand among other items of the select list, `random()` gives a number in [0, 1) per row, and `CREATE
TABLE IF NOT EXISTS` leaves an existing table (`test/script_syntax_test.cpp`).
`CASE` (with conditions or an operand), `greatest`, `least`, `floor`, `ceil`, `round`, `trunc`, `sign`, `power`, `mod`, the
operators `%`, `<<`, `>>`, `&`, `|`, `#` and `~` of integers, `SELECT DISTINCT`, `GROUP BY` of expressions, aliases and positions,
aggregates of `DISTINCT` values, `FILTER (WHERE ...)`, `mode() WITHIN GROUP (ORDER BY ...)`, `CROSS JOIN LATERAL (VALUES ...) AS v(a, b)`
over the relations before it, and names in double quotes compute what PostgreSQL does (`test/sql_coverage_test.cpp`).
Arrays of numbers have linear algebra (`**` for matrix products, `transpose`,
`kroneckerproduct`, `sig`, `softmax`, ...), computed without BLAS (`test/linear_algebra_test.cpp`);
`exp`, `ln`, `log` (base 10, or `log(b, x)`), `sqrt`, `sin` and `cos` take numbers and arrays, element
by element. `derivation(TABLE (query), lambda (x) (expression))` in `FROM` returns the rows of the query
with the partial derivative `d_c` of the expression for each column `x.c` it uses, by reverse-mode
automatic differentiation of `+ - * / ^ **`, `sig`, `tanh`, `relu`, `abs`, `exp`, `ln`, `log`, `sqrt`,
`sin`, `cos`, `softmax`, `softmaxcce` and `transpose`; an array expression is summed, and
`unbroadcast(g, x)` brings a derivative to the shape of its column. Gradient descent runs it in the step
of a recursive query, as `SELECT id + 1, a - 0.05 * avg(d_a), b - 0.05 * avg(d_b) FROM derivation(TABLE
(SELECT * FROM gd, samples WHERE id < 500), lambda (x) ((x.a * x.x + x.b - x.y)^2)) GROUP BY id, a, b`
(`test/derivation_test.cpp`);
window functions (`f(...) OVER ( [PARTITION BY ...] [ORDER BY ...] [frame] )`, also `OVER w` with `WINDOW w AS (...)`) compute
`row_number`, `rank`, `dense_rank`, `percent_rank`, `cume_dist`, `ntile`, `lag`, `lead`, `first_value`, `last_value`,
`nth_value`, `count`, `sum`, `avg`, `min` and `max` in the select list and `ORDER BY`, also over the groups of `GROUP BY`,
with frames of `ROWS`, `RANGE` and `GROUPS`, whose offsets may also read the row. A `WindowAgg` per partitioning and
ordering computes them as Leis et al. describe (Efficient Processing of Window Functions in Analytical SQL Queries,
PVLDB 8(10), 2015): the workers of a parallel scan partition the tuples into hash groups of their own, which are
combined and sorted (by normalized keys) in parallel, small hash groups each by one worker, a large one by all; frames
are found by binary search, aggregates come from segment trees (or cumulatively), and the workers pass the rows on
(`test/window_test.cpp`);
`sum` and `avg` add arrays element by element, and aggregates take expressions, appear in expressions,
read joins and common table expressions, group by columns, and `HAVING` filters the groups
(`test/aggregate_test.cpp`); they run in a hash aggregation of the plan (`HashAggregate` in `EXPLAIN`),
`min` and `max` of `char` and `varchar` as `text`. A recursive query (non-recursive query `UNION ALL`
recursive query) runs in one plan: its `Recursive Union` runs the step in a loop of the generated code
over the rows the last step added (`WorkTable Scan`), until a step adds none; `UNION` without `ALL`
runs a query per step. Hash joins build their table of the smaller of two scanned tables. The
generated code keeps values in registers and is simplified before it is compiled; the machine code of
recursive queries, which runs many times, is optimised too (`test/compiled_query_test.cpp`). `EXPLAIN [ANALYZE]` returns the plan as JSON, with the rows of each
operator, and `\timing` in the `sql` shell splits the time into compilation and execution
(`test/explain_test.cpp`). `EXPLAIN VERBOSE` (or `EXPLAIN (VERBOSE, FORMAT JSON)`) adds what each operator passes on, with
every computed value named (`x1`, `x2`, ... ; a table scanned twice as `t_2`), aggregates and window functions with their names and
frames, the key of an index scan, the type of a join and the values the hash table of a hash join keeps, and `ORDER BY` and
`LIMIT` as `Sort` and `Limit` above the plan; its expressions are SQL. Such a plan of a query runs again as it is (operators,
join methods and build sides included): `\ip FILE` in the `sql` shell shows its rows, `\ipa FILE` its number of rows and times,
and `\ipe FILE` the plan as it ran, with the rows of each operator (`QueryCompiler::executePlan`, `test/json_plan_test.cpp`).
Plans of several queries (`WITH`, set operations, subqueries) and of writes do not run from JSON. `ORDER BY` sorts the result of any query by positions, names or aliases of
its columns and by expressions, also of columns that are not selected and of aggregates, with `ASC`,
`DESC`, `NULLS FIRST` and `LAST` (as in PostgreSQL, `NULL` sorts after all values ascending); strings
sort by their bytes, as in collation C (`test/order_test.cpp`). A join takes each condition `=` whose
sides read one table each, also over expressions (`a.x + 1 = b.y`), as a key of its hash join
(`test/dialect_test.cpp`). `SET enable_hashjoin = off` (in `pgserver` for the session, as in
PostgreSQL, and in the `sql` shell) joins by sorting both sides and merging them instead, if the keys
of each pair have one type with an order; `EXPLAIN` shows a `Merge Join` (`test/merge_join_test.cpp`).
`CREATE INDEX ON t (c, ...) [VERSION b]` builds an index of the branch, an adaptive radix tree
(`third_party/ART`) from the values of the columns to their tuples, which equalities with constants on all
its columns (`WHERE c = 1 AND d = 'x'`) and joins use: a join whose side scans a table with an index on
columns of its equalities, in the branch it reads, looks up each tuple of the other side in the index
(`Index Join` in `EXPLAIN`; of several, the index of the most columns), unless
the other side scans more than 1/32 of its tuples; `SET enable_indexjoin = off` turns it off
(`test/index_join_test.cpp`). A fork inherits the indexes of its parent: its index probes the parent's and holds in a tree of its
own only the tuples that it inserts or whose key it changes; `CREATE INDEX` in the fork replaces it by
one of its own.
Each type has a table of the types it casts to (`sql/SqlCasts.cpp`), as `pg_cast` of PostgreSQL:
comparisons, joins and the arithmetic cast both sides to their common type (`integer` < `bigint` <
`numeric` < `double precision`; `char` and `varchar` of different lengths to `varchar`, without the
trailing spaces of a `char`; with `text` to `text`), `SET` also narrows (`bigint` to `integer`,
numbers rounded half away from zero, `text` to `varchar(n)`, numbers, booleans, dates, timestamps and arrays to strings), and `CAST(... AS type)` truncates a
string to the length; a constant with a point or an exponent is a number of its own that is cast in the same way (`1.5` is 2 in an
integer column; `'1.5'::integer`, of a string, is an error) (`test/cast_test.cpp`). An error at run time (an overflow, a division by zero,
a string too long for its column) ends the statement with the message of PostgreSQL; an `INSERT ... SELECT`
then inserts no row.

`COPY t [VERSION b] FROM 'file'` loads a file into a branch and `COPY t [VERSION b] TO 'file'` writes
one, with the options of PostgreSQL, `WITH (FORMAT csv, HEADER, DELIMITER ';', NULL 'NA', QUOTE '"',
ESCAPE '\')` or the older `CSV HEADER DELIMITER ';'`. `FORMAT text`, the default, is PostgreSQL's text
format (tabs between fields, backslash escapes, `\N` for `NULL`); `FORMAT csv` is PostgreSQL's CSV
(fields in quotes may hold the delimiter, quotes and line breaks); `FORMAT tbl` is the format of the
TPC-H tools (`|` without quotes; a line may end with `|`). An unquoted empty field of csv and tbl, or
the text given as `NULL`, is `NULL` in a nullable column. `COPY FROM` checks every record before it inserts one, so that an error
leaves the table as it was; it reads the file into memory and converts its pieces in parallel. The
server reads and writes the files (`test/copy_test.cpp`; [saving and reloading a
database](#saving-and-reloading-a-database)). `schemas/` holds the schemas of TPC-H and TPC-C.

`pgserver` answers psql's `\d`, `\dt`, `\d table` (the columns of the session's branch), `\l` and
`\dn`, which query `pg_catalog`; TardisDB has no `pg_catalog`, so other backslash commands of psql
fail. `SHOW TABLES`, `SHOW COLUMNS FROM table`, `SHOW BRANCHES` (each branch with the branch it was
forked from), `SHOW MERGES` (the pairs of branches merged so far, source and target) and `SHOW
DATABASES` list the catalog in any client. `pgserver -l FILE` starts with a [snapshot](#snapshots-store-and-load)
as the database `tardisdb`, and `pgserver -D DIR` keeps it in a [data directory](#a-data-directory-sql--d-and-pgserver--d). The `Dockerfile` at the top builds `pgserver` with LLVM 18 and starts it on port 5432
(`docker build -t tardisdb .`, `docker run --rm -p 127.0.0.1:5432:5432 tardisdb`); it has no
authentication.

## Primary keys

`PRIMARY KEY` after a column or as `[CONSTRAINT name] PRIMARY KEY ( ... )` creates an index on the key in
every branch, named after the constraint (`t_pkey` by default), which forks inherit; the columns of the key are
`NOT NULL` (`test/primary_key_test.cpp`). The index keeps the keys of the rows a branch sees unique and serves
queries and joins as any [index](#branch-aware-sql), also the checks of foreign keys that reference the key:

* **Branches.** An `INSERT`, or an `UPDATE` that changes the key, fails if another row of its branch holds the key
  (`duplicate key value violates unique constraint "t_pkey": key (id)=(4) already exists in branch b17`); two
  branches may give their own rows the same key. The rows of one `INSERT` (and of each piece of a `COPY`) are
  checked together, so a duplicate inserts none of them; an `UPDATE` checks each row as it writes it, as
  PostgreSQL does, so `UPDATE t SET id = id + 1` fails if the next key is taken.
* **Merges.** A row that the merge writes, inserted or with a changed key, may not take the key of another row of
  the target after the merge: such a merge is a conflict, and nothing is merged, whatever its policy. The commit
  of a transaction that inserted a key another transaction committed first fails in the same way.
* The columns of the key cannot be dropped or change their type. Snapshots keep the indexes; those of an earlier
  format get them on loading. `pgserver` reports duplicate keys with SQLSTATE 23505. Loading a million rows
  into a table with a primary key takes about 0.6 s longer, which is less than building the index afterwards.

## Foreign keys

`CREATE TABLE` declares foreign keys, with `REFERENCES` after a column or as `FOREIGN KEY ( ... ) REFERENCES`
(`test/foreign_key_test.cpp`):

```sql
CREATE TABLE customer (c_id integer NOT NULL, name text, PRIMARY KEY (c_id));
CREATE TABLE orders (o_id integer NOT NULL, o_c_id integer REFERENCES customer ON DELETE CASCADE);
CREATE TABLE notes (n_c_id integer, CONSTRAINT notes_customer FOREIGN KEY (n_c_id) REFERENCES customer (c_id)
  ON DELETE SET NULL ON UPDATE CASCADE);
```

* **Declaration.** Without columns, a foreign key references the primary key of the table; the columns have the same
  types. `ON DELETE` and `ON UPDATE` take `NO ACTION` (the default), `RESTRICT`, `CASCADE` or `SET NULL`; `SET DEFAULT`,
  `MATCH`, `DEFERRABLE` and `ALTER TABLE ... ADD CONSTRAINT` are not supported. A key with a NULL in one of its columns
  is not checked (`MATCH SIMPLE`). The columns of a foreign key cannot be dropped or change their type.
* **Branches.** A write in a branch is checked against the rows that branch sees, and the actions write in that branch
  only: a `DELETE` in `b17` cascades in `b17`, while main keeps its rows.
* **When.** Each row is checked as it is written. The rows of one `INSERT` (and of each piece of a `COPY`) are checked
  together first, so they may reference each other and a violation inserts none of them. `NO ACTION` is checked like
  `RESTRICT`, at the row; an `UPDATE` or `DELETE` that fails keeps the rows it wrote before, as with other errors of
  these statements, unless it runs in a transaction, which `ROLLBACK` discards.
* **Merges.** `MERGE` checks the foreign keys of the merged tables. A row that the merge writes and that references a
  key missing afterwards is a conflict, and so is a key the merge removes under `RESTRICT` or `NO ACTION`; then
  nothing is merged. Under `CASCADE` and `SET NULL`, the target's rows take the action ("..., 2 by foreign keys"). The
  commit of a transaction fails in the same way.
* Writes of tables with foreign keys run one at a time; references to a primary key are looked up in its index.
  Snapshots keep the foreign keys, and `pgserver` reports violations with SQLSTATE 23503.

## Lambda functions

Functions are values: a column of type `lambda(T, ... -> T)` stores one per row, and its values can be called, passed to other
lambdas, and partially applied (`test/lambda_test.cpp`). A type `T` of a parameter or of the result may itself be a function,
`(T, ... -> T)`, which makes a lambda higher-order.

```sql
CREATE TABLE lambdas (id int,
  f lambda(float, float, float -> float),
  g lambda(float, float, float, (float, float, float -> float) -> float));
INSERT INTO lambdas VALUES (1, lambda(x, y, z)(x + y * z), lambda(x, y, z, f)(abs(f(x, y, z)) * 0.9 + f(x, y, z)));

-- the function of each row, applied to the function of each row
SELECT l.id, avg(l.g(a.x, a.y, a.z, l.f)) FROM nums a, lambdas l GROUP BY l.id;

-- an argument left open with _ gives a lambda of it: here lambda(x)(...), with y, z and f bound
CREATE TABLE closures (fn lambda(float -> float));
INSERT INTO closures SELECT l.g(_, a.y, a.z, l.f) FROM nums a, lambdas l WHERE a.id < 10;

-- the map operator: each row of the first query with each row of functions of the second
SELECT avg(result) FROM map(
  lambda(a:[x:float, y:float, z:float], b:[f:(float, float, float -> float), g:(float, float, float, (float, float, float -> float) -> float)])
    (b.g(a.x, a.y, a.z, b.f)),
  (SELECT x, y, z FROM nums), (SELECT f, g FROM lambdas));
```

* **Types.** A lambda takes its types from where it is written: the column of `INSERT`, `UPDATE`, `COPY` or `DEFAULT`, the
  parameter it is passed to, or `CAST(lambda(x)(x + 1) AS lambda(float -> float))`. Its body is checked then, and refers to its
  parameters only. `float` is `float8`, strings are `text`; arguments take the types of the parameters, as assignments do those
  of the result. Equal lambdas of one type are one value, which `=`, `GROUP BY` and joins compare.
* **Calls.** `t.f(x)` calls the column `f` of `t`, `f(x)` one that no built-in function hides; wherever an expression may
  stand, also over groups (`t.f(sum(x)) ... GROUP BY t.f`). A call of a NULL lambda is NULL; NULL arguments reach the body.
* **Partial application.** The values of the given arguments become constants of the body (`5::float8`), and the calls of given
  lambdas are replaced by their bodies. An argument that such a body reads several times stays a call,
  `(CAST(lambda(x)(x * x) AS lambda(float8 -> float8)))(y + 1)`, so that it is computed once.
* **Evaluation.** The analysis of a lambda, when it is written, also generates its LLVM code, which the lambda stores; a call
  takes this code on demand. A higher-order lambda is code of its own, too: it gets the lambdas passed to it as arguments and
  calls their code. `INSERT`, `UPDATE` and `COPY` compile the lambdas they store at their end, both functions of each (for
  arguments with and without NULL), in parallel; other lambdas, such as those that a query binds or a snapshot loads, are
  compiled at their first call. Code is compiled once per process. Where a lambda is called for
  many rows, the code of the lambdas passed to it is linked into its own and inlined, a function per combination; with many
  combinations and few rows, the functions of the single lambdas do. In a cross product the workers of the query share the
  compilation of the lambdas of its build side before they go on with the tuples, of which they collect blocks, so that each
  lambda is called for a block of tuples at once.
* **map** joins both queries; a table's name may replace a query, and the columns of the rows may be left out, `lambda(a, b)(...)`.
  It returns the columns of both and `result`.

Lambdas live as long as the process, so a query that binds another constant per row leaves a lambda per row in memory. Snapshots
and `COPY` write lambdas as their text, as the code holds addresses of the process; loading them generates it again.

## Web interface

`benchmark/branch-native/web/server.py` serves a page with the branch graph, an SQL editor and the
benchmarks (Python 3, standard library only):

```
python3 benchmark/branch-native/web/server.py [--snapshot FILE] [--port 8080]
```

and open http://127.0.0.1:8080/. The script starts `build/pgserver` (on port 55432; `--connect
--pg-port P` uses a running one instead) and relays the statements of the page to it; each browser tab
is a session of its own. It listens on 127.0.0.1 only, since the page starts processes: from another
machine, forward the port (`ssh -L 8080:127.0.0.1:8080 host`). Behind a reverse proxy, `--public-host NAME` also
answers the requests for that host name, to browsers that opened the page once with `?token=T` (`--token T`, or the
random one it prints), which they keep as a cookie; the page may live below a path (`location /tdb/ { proxy_pass
http://127.0.0.1:8080/; proxy_set_header Host $host; }`). The button at the top right switches between light and dark mode.

**Branches & SQL.** The graph shows every branch in a lane, beside the branch it was forked from, and
the merges as dashed arrows from source to target. Beside it are the SQL and, below it, the output: the result of one
statement at a time, with arrows to the earlier ones. The statement that runs next is highlighted: `Step` or `Shift+Enter`
runs it and goes to the next, `Ctrl+Enter` runs it and stays (both the selection, if there is one), and `Run all` or
`Ctrl+Shift+Enter` runs all statements from the top, up to the first error. The SQL outlives a reload of the page. The editor highlights keywords, types,
functions, strings, numbers and comments, the known tables, and the branches where the syntax takes one (after `VERSION`, `BRANCH`,
`MERGE ... INTO`, `CREATE BRANCH ... FROM`, `SET branch =`); after an error it underlines the token the
message names. The bubbles write SQL at the cursor:

| Gesture | Writes |
|---|---|
| click | `SELECT * FROM t VERSION b;`, with `t` the table chosen above the graph; in a statement that reads a table, sets its branch; a further click replaces the branch |
| shift+click | `SELECT * FROM DIFF(t VERSION a, t VERSION b);`, with `a` the branch clicked before (or the session's) |
| ctrl+drag from one bubble to another, or ctrl+hover and click | `MERGE BRANCH a INTO b ON CONFLICT KEEP SOURCE;` (or `KEEP TARGET`, or none, as chosen above the graph) |
| right-click | `SET branch`, `CREATE BRANCH ... FROM`, merge into the parent, `DROP BRANCH` |

The gestures only write the statements, except for the entries of the right-click menu marked `(run)`. **Examples** adds
a script (branches, merges, schema changes, transactions, keys, lambdas), whose tables and branches get a number if their names are taken.

**Benchmarks.** Starts `branchBench` in a mode with its flags (smaller defaults than the paper's, on
`taskset` cores if given) or phases of `run.sh` (natively, or in the container), one at a time, follows
their output and stops them. **Branch tree** replays the trace of a run (`branchBench --trace=FILE
--trace_timing`, which the page passes to its runs; also `results/paper/trace_*.sql`): the branches
appear as their `CREATE BRANCH` statements run, with the current statement highlighted; dropped branches
turn hollow, merges become arrows. ▶ plays the statements, the slider goes to any of them, and while a
run writes its trace the tree grows with it. Hovering over a branch (or clicking it, to keep it) shows
its changes up to that point, newest first, those it inherited along its path from main (highlighted),
and the queries that read it. A run that builds several databases (one per depth, k, ...) shows each on
its own; the layout is top-down, left to right for deep trees, or radial for wide ones. The results of `results/` and of the runs (`results-web/`; `--runs DIR`)
are plotted: x, the y columns and a column that splits the series, with logarithmic axes. More builds
with `--build NAME=DIR` (e.g. `--build interval=build-interval`). Queries in the SQL tab while a
benchmark runs share the machine with it; give `pgserver` other cores with `--pg-cores`.

## SQL shell

`sql` starts an empty in-memory database with an interactive prompt (`sql -D DIR`: the database of a [data directory](#a-data-directory-sql--d-and-pgserver--d)); `sql FILE...` executes the files and quits
(a snapshot among them is loaded instead; with only snapshots, the prompt follows).
Statements end with `;` and may span several lines. The arrow keys scroll through earlier statements,
which are kept in `~/.tardisdb_history`. `\?` lists the backslash commands: `\q` (quit), `\i FILE`
(execute a file), `\d` and `\d TABLE` (tables and their columns), `\b` (branches), `\timing`, and `\store FILE` and
`\load FILE` ([snapshots](#snapshots-store-and-load) of the whole database).
`\ip FILE`, `\ipa FILE` and `\ipe FILE` execute a plan that `EXPLAIN VERBOSE` wrote (see [Branch-aware SQL](#branch-aware-sql)).
`\o FILE` sends the rows (and plans) to a file, `\o` alone back to the terminal. The fields of a row are separated by
tabs (`\set fieldsep SEP` takes another separator), and the rows come with a line of the column names and their number
(`\t off`, the default); `\t on` shows only the rows. `\r FILE` appends the times of every statement to a CSV
file (statement, rows, compilation and execution time in seconds) until `\r` alone. `\set NAME VALUE` sets a variable, which
`:NAME` (or `:'NAME'`, as a quoted literal) stands for in statements, and a setting of the compiler such as `enable_hashjoin`;
`\set` alone lists them.
`\set repeat N` runs each query N times (showing the rows of the last run), and `\record FILE FIELDS` appends the times
of the next statement to a CSV file: the fields, then the least, greatest, median, relative median absolute deviation,
mean and deviation of the execution and compilation times of its runs, in seconds.

## Saving and reloading a database

TardisDB keeps its tables in main memory. In a data directory (`-D`), a write-ahead log makes each statement
durable before it returns, and the next start recovers the database from it. Without one, TardisDB writes nothing
to disk by itself: quitting `sql` or stopping `pgserver` loses the database unless it was stored.

### A data directory: `sql -D` and `pgserver -D`

```
~/TardisDB/build/sql -D mydata               # creates mydata if needed, or recovers its database
~/TardisDB/build/pgserver -D mydata          # the database tardisdb lives in mydata
```

* **The log**: every statement that changes the database appends a record to `mydata/wal.N` while it still holds its
  latches, so the log has the order in which statements saw each other's writes. `INSERT`, `UPDATE`, `DELETE` and
  `COPY` log the rows they wrote, with the writes of the actions of foreign keys; `CREATE`, `ALTER`, `CREATE BRANCH`,
  `MERGE` and `DROP BRANCH` log their text, which recovery executes again. A statement returns once its record is on
  disk (`fdatasync`); statements of several sessions that end together share one sync. Statements inside a transaction
  block are logged as they run, and `COMMIT` waits for the disk.
* **Recovery** loads the snapshot of the last checkpoint (`mydata/snapshot.N`), replays the log after it, and then
  drops the private branches of the transactions that were open (their writes are lost, as a crash rolls them back).
  A record that a crash cut off ends the log; it is discarded. A failed `ALTER TABLE` and the rows of undone inserts are
  logged too, so that the replay arrives at the same state.
* **Checkpoints**: `CHECKPOINT` writes a snapshot of the database as the next generation and starts an empty log; a
  statement after which the log exceeds `TARDISDB_CHECKPOINT_SIZE` (suffix K, M or G; 1 GiB by default) writes one
  itself. A checkpoint holds all statements off while it writes, and waits until no transaction is open.
  `\load FILE` in a data directory replaces the database and makes a checkpoint of it.
* A lock file keeps a second process out of the directory. Only the database `tardisdb` of `pgserver` is in the
  directory; databases made with `CREATE DATABASE` stay in memory. Copying the directory of a stopped process is a backup.

A statement that fails leaves no writes, with or without a data directory: an error in its last row also undoes
its first rows, and the actions of foreign keys that it triggered (`foundations/Journal.*`, `test/wal_test.cpp`).

### Snapshots: `\store` and `\load`

`\store FILE` in the `sql` shell writes the whole database into one file: the tables with their columns,
also those that branches added or converted, every branch with its versions, its membership and its writes,
the indexes of every branch (also inherited ones), and the bases of merges. `\load FILE` replaces the
database of the shell by the stored one, and `sql FILE` starts with it (`sql FILE script.sql` runs the
script on it and quits). The loaded database is the stored one: branches share the versions of their
parents, and `DIFF`, `MERGE` and `DROP BRANCH` work as before (`test/snapshot_test.cpp`).

```
~/TardisDB/build/sql
sql> CREATE TABLE customer ( c_id integer NOT NULL, c_name varchar(30), c_balance numeric(12,2) );
sql> COPY customer FROM 'customers.csv' WITH (FORMAT csv, HEADER);
sql> CREATE INDEX ON customer (c_id);
sql> CREATE BRANCH trial FROM main;
sql> UPDATE customer VERSION trial SET c_balance = c_balance * 1.1 WHERE c_id = 42;
sql> \store mydb.db
Stored the database in mydb.db
sql> \q

~/TardisDB/build/sql mydb.db                 # or \load mydb.db in a running shell
sql> SELECT * FROM DIFF(customer VERSION trial, customer VERSION main);
```

* Nothing is stored automatically: `\store` again before quitting to keep later changes. It writes
  `FILE.tmp` and renames it to `FILE`, so an interrupted `\store` leaves the previous snapshot as it was.
* A snapshot holds the data as the build keeps it in memory. It loads in a build with the same
  `LAZY_MEMBERSHIP`, whose membership it holds; the visibility options (`INTERVAL_VISIBILITY`,
  `COMPILED_LINEAGE`) may differ. A file of another build, or a damaged or cut one, is refused with an error.
* The file is as large as the data in memory: the 60000 rows of 785 `float` columns of the MNIST
  training set take 757 MB, stored in 0.6 s and loaded in 0.6 s. The same database gives the same bytes.
* Settings (`SET`) and the state of the shell (`\timing`, `\set repeat`) are not stored. `pgserver` has no
  `\store`, since psql executes backslash commands itself; there, use `COPY` as below.

### Tables as CSV files: `COPY`

To exchange tables with other systems, or with `pgserver`, put the schema into a script, save the tables
with `COPY ... TO`, and load them with `COPY ... FROM` the next time. The server reads and writes the
files, relative to the directory it was started in (psql's `\copy` and `COPY ... FROM STDIN` are not
supported); the directory of the files must exist. Both `FORMAT csv` and the default text format give
back every value as it was: `NULL` apart from the empty string, quotes, delimiters and line breaks in
strings, arrays, and doubles to the last bit.

A directory `~/mydb` with three scripts, here for a table `customer` and its fork `trial`:

```sql
-- schema.sql: the tables and their indexes (\d TABLE and SHOW COLUMNS FROM TABLE show the columns)
CREATE TABLE customer ( c_id integer NOT NULL, c_name varchar(30), c_balance numeric(12,2) );
CREATE INDEX ON customer (c_id);

-- save.sql: one file per table and branch
COPY customer TO 'data/customer.csv' WITH (FORMAT csv, HEADER);
COPY customer VERSION trial TO 'data/customer_trial.csv' WITH (FORMAT csv, HEADER);

-- load.sql: the schema, then the rows of main, then those of each branch
\i schema.sql
COPY customer FROM 'data/customer.csv' WITH (FORMAT csv, HEADER);
CREATE BRANCH trial FROM main;
DELETE FROM customer VERSION trial;
COPY customer VERSION trial FROM 'data/customer_trial.csv' WITH (FORMAT csv, HEADER);
```

The first time, create the tables and load the initial data, work, and save before quitting:

```
mkdir -p ~/mydb/data && cd ~/mydb
~/TardisDB/build/sql
sql> \i schema.sql
sql> COPY customer FROM 'customers.csv' WITH (FORMAT csv, HEADER);
sql> CREATE BRANCH trial FROM main;
sql> ...
sql> \i save.sql
sql> \q
```

The next time, `\i load.sql` brings the database back (from `~/mydb`, then `\i save.sql` again before
quitting); `sql load.sql queries.sql save.sql` does the same without a prompt. With `pgserver`, start it in
the directory of the files and run the scripts through psql from there too, since psql reads `\i` itself:

```
cd ~/mydb && ~/TardisDB/build/pgserver -p 55433 &
psql -h 127.0.0.1 -p 55433 -d tardisdb -f load.sql
...                                                     # work with any client
psql -h 127.0.0.1 -p 55433 -d tardisdb -f save.sql      # before stopping the server
```

What the CSV files do not keep (a snapshot keeps all of it):

* A reloaded branch shares no versions with its parent: it holds a copy of each of its rows, `DIFF`
  lists all of them, and `MERGE` deletes the rows of the target and inserts the branch's. Merge a branch
  before saving if its changes are to reach `main` as changes.
* Indexes, branches and schema changes of a branch (`CREATE INDEX ... VERSION b`, `ALTER TABLE ... VERSION
  b`) are statements of `load.sql`; repeat them there, before the `COPY` of the branch.
* Settings (`SET`), the transaction blocks of `pgserver` and the history of merged and dropped branches.

## TardisDB

The preprocessor option `USE_LLVM_SELECT` controls the build. `-DTARDISDB_LLVM_VERSION=<major>` selects the LLVM version; without it,
CMake builds against the first installed of LLVM 18 and 7. The REST server (`server`) is built only if the
Pistache HTTP library is found (`PISTACHE_INCLUDE`, `PISTACHE_LIBRARY_PATH`).
