"""ALTER COLUMN TYPE at n tuples through pgserver (port 55433): eager or lazy, in main or a fork; then sum(b). Usage: altertype.py eager|lazy main|fork n"""
import statistics, sys, time
import psycopg2
from psycopg2.extensions import ISOLATION_LEVEL_AUTOCOMMIT
mode, where, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
c = psycopg2.connect(host="127.0.0.1", port=55433, dbname="tardisdb", user="u", sslmode="disable")
c.set_isolation_level(ISOLATION_LEVEL_AUTOCOMMIT)
cur = c.cursor()
def q(s):
    cur.execute(s)
    return cur.fetchall() if cur.description else None
def timed(s):
    t = time.perf_counter(); r = q(s); return (time.perf_counter() - t) * 1000, r
def med(s, runs=7):
    times = [timed(s)[0] for _ in range(runs)]
    return statistics.median(times)
q("CREATE TABLE t ( a INTEGER NOT NULL, b INTEGER NOT NULL, g INTEGER NOT NULL )")
for start in range(0, n, 10000):
    q("INSERT INTO t (a, b, g) VALUES " + ", ".join(f"({i}, {i % 100000}, {i % 100})" for i in range(start, min(n, start + 10000))))
q(f"SET alter_column_type = {mode}")
branch = "main"
if where == "fork":
    q("CREATE BRANCH f FROM master"); branch = "f"
v = "" if branch == "main" else " VERSION f"
before = med(f"SELECT sum(b) FROM t{v}")
alter, _ = timed(f"ALTER TABLE t{v} ALTER COLUMN b TYPE numeric(12,2) USING b * 0.01")
after = med(f"SELECT sum(b) FROM t{v}")
check = q(f"SELECT sum(b) FROM t{v}")[0][0]
mat, after_mat = "", ""
if mode == "lazy":
    m, _ = timed(f"UPDATE t{v} SET b = b"); mat = f"{m:.0f}"
    after_mat = f"{med(f'SELECT sum(b) FROM t{v}'):.2f}"
print(f"{mode},{where},{n},{before:.2f},{alter:.0f},{after:.2f},{mat},{after_mat},{check}", flush=True)
