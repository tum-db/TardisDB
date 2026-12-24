#!/usr/bin/env python3
"""Web interface of TardisDB: the branch graph, an SQL editor and the benchmarks, served from this machine.

Starts pgserver (or connects to a running one) and relays the queries of the page to it over the PostgreSQL
protocol; starts branchBench runs and the phases of run.sh, one at a time, and serves their CSV results.
Python standard library only. Listens on 127.0.0.1: the page starts processes, so reach it from elsewhere
through ssh -L instead of binding it to a public address.

Usage: benchmark/branch-native/web/server.py [--port 8080] [--snapshot FILE] [--connect] [--pg-port 55432] ...
"""
import argparse, ctypes, datetime, json, mimetypes, os, re, secrets, signal, socket, struct, subprocess, sys, threading, time
from http.cookies import SimpleCookie
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
BENCH = os.path.dirname(HERE)
REPO = os.path.dirname(os.path.dirname(BENCH))
MAX_ROWS = 2000  # rows of a result sent to the page; the count covers all


# PostgreSQL protocol ------------------------------------------------------------------------------------

class PgError(Exception):
    pass


class PgConnection:
    """A connection to pgserver: startup without password and the simple query protocol (text values)."""

    def __init__(self, host, port, database, user="web"):
        self.sock = socket.create_connection((host, port))
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buffer = b""
        self.lock = threading.Lock()
        self.used = time.time()
        params = b"".join(k.encode() + b"\0" + v.encode() + b"\0" for k, v in
                          (("user", user), ("database", database), ("application_name", "tardisdb-web"))) + b"\0"
        body = struct.pack("!i", 196608) + params
        self.sock.sendall(struct.pack("!i", len(body) + 4) + body)
        while True:
            kind, payload = self._message()
            if kind == b"R" and struct.unpack("!i", payload[:4])[0] != 0:
                raise PgError("pgserver asks for a password, which this bridge does not send")
            if kind == b"E":
                raise PgError(self._fields(payload).get("M", "connection refused"))
            if kind == b"Z":
                return

    def close(self):
        try:
            self.sock.sendall(b"X" + struct.pack("!i", 4))
            self.sock.close()
        except OSError:
            pass

    def _read(self, n):
        while len(self.buffer) < n:
            chunk = self.sock.recv(1 << 20)
            if not chunk:
                raise PgError("pgserver closed the connection")
            self.buffer += chunk
        out, self.buffer = self.buffer[:n], self.buffer[n:]
        return out

    def _message(self):
        head = self._read(5)
        return head[:1], self._read(struct.unpack("!i", head[1:])[0] - 4)

    @staticmethod
    def _fields(payload):
        fields, i = {}, 0
        while i < len(payload) and payload[i] != 0:
            end = payload.index(b"\0", i + 1)
            fields[chr(payload[i])] = payload[i + 1:end].decode(errors="replace")
            i = end + 1
        return fields

    def query(self, sql):
        """Runs the statements of sql; returns one result per statement, up to the first error."""
        with self.lock:
            self.used = time.time()
            body = sql.encode() + b"\0"
            self.sock.sendall(b"Q" + struct.pack("!i", len(body) + 4) + body)
            results, current, notices = [], None, []
            while True:
                kind, payload = self._message()
                if kind == b"T":
                    count, i, columns = struct.unpack("!h", payload[:2])[0], 2, []
                    for _ in range(count):
                        end = payload.index(b"\0", i)
                        columns.append(payload[i:end].decode())
                        i = end + 1 + 18
                    current = {"columns": columns, "rows": [], "count": 0}
                elif kind == b"D":
                    if current is None:
                        current = {"columns": [], "rows": [], "count": 0}
                    current["count"] += 1
                    if len(current["rows"]) < MAX_ROWS:
                        count, i, row = struct.unpack("!h", payload[:2])[0], 2, []
                        for _ in range(count):
                            size = struct.unpack("!i", payload[i:i + 4])[0]
                            i += 4
                            row.append(None if size < 0 else payload[i:i + size].decode(errors="replace"))
                            i += max(size, 0)
                        current["rows"].append(row)
                elif kind in (b"C", b"I", b"E"):
                    result = current or {}
                    if kind == b"C":
                        result["tag"] = payload.rstrip(b"\0").decode()
                    elif kind == b"E":
                        f = self._fields(payload)
                        result["error"] = {"message": f.get("M", ""), "code": f.get("C", ""), "position": f.get("P")}
                    if notices:
                        result["notices"], notices = notices, []
                    results.append(result)
                    current = None
                elif kind == b"N":
                    notices.append(self._fields(payload).get("M", ""))
                elif kind == b"Z":
                    return results


def die_with_parent():
    """In the child: SIGTERM when the bridge ends, however it ends (Linux)."""
    try:
        ctypes.CDLL("libc.so.6", use_errno=True).prctl(1, signal.SIGTERM)  # PR_SET_PDEATHSIG
    except (OSError, AttributeError):
        pass


# pgserver and the sessions of the page -----------------------------------------------------------------

class Database:
    """pgserver, started by the bridge or already running, and a connection per page session."""

    def __init__(self, args):
        self.args, self.process, self.sessions, self.lock = args, None, {}, threading.Lock()
        if not args.connect:
            command = [args.pgserver, "-p", str(args.pg_port), "-t", str(args.threads)]
            if args.snapshot:
                command += ["-l", args.snapshot]
            if args.pg_cores:
                command = ["taskset", "-c", args.pg_cores] + command
            self.process = subprocess.Popen(command, stderr=subprocess.PIPE, text=True, preexec_fn=die_with_parent)
            line = self.process.stderr.readline()  # "listening on ..." or the error
            if args.snapshot and "loaded" in line:
                line = self.process.stderr.readline()
            if "listening" not in line:
                sys.exit(f"pgserver did not start: {line.strip()}")
            threading.Thread(target=self.process.stderr.read, daemon=True).start()
        self.catalog = self.connect()
        threading.Thread(target=self._expire, daemon=True).start()

    def connect(self):
        return PgConnection(self.args.pg_host, self.args.pg_port, self.args.database)

    def session(self, sid):
        with self.lock:
            if sid not in self.sessions:
                self.sessions[sid] = self.connect()
            return self.sessions[sid]

    def reset(self, sid):
        with self.lock:
            connection = self.sessions.pop(sid, None)
        if connection:
            connection.close()

    def _expire(self):
        while True:
            time.sleep(60)
            with self.lock:
                old = [sid for sid, c in self.sessions.items() if time.time() - c.used > 3600 and not c.lock.locked()]
                for sid in old:
                    self.sessions.pop(sid).close()

    def graph(self, sid):
        results = self.catalog.query("SHOW BRANCHES; SHOW MERGES; SHOW TABLES")
        for r in results:
            if "error" in r:
                raise PgError(r["error"]["message"])
        branch = None
        if sid in self.sessions:
            try:
                r = self.sessions[sid].query("SHOW branch")  # fails in a failed transaction block
                branch = r[0]["rows"][0][0] if r and r[0].get("rows") else None
            except (PgError, OSError):
                pass
        return {"branches": [{"name": n, "parent": p} for n, p in results[0]["rows"]],
                "merges": [{"source": s, "target": t} for s, t in results[1]["rows"]],
                "tables": [row[0] for row in results[2]["rows"]], "branch": branch}

    def stop(self):
        if self.process:
            self.process.terminate()


# benchmark jobs ---------------------------------------------------------------------------------------

PHASES = ["depth", "crossbranch", "loops", "fork", "gc", "scaling", "extra", "check", "plot"]
MODES = ["depth", "fork", "agentic", "crossbranch", "diffmerge", "cycles", "concurrent", "schema", "verify"]
FLAGS = {"aggregates", "clients", "crossbranch", "deep", "depths", "divergences", "frac", "gc", "iterations", "keep", "ks",
         "latching", "mainfrac", "maxk_baseline", "morsel", "mutations", "n", "ops", "runs", "schema", "seconds", "seed",
         "sizes", "threads", "topology", "version_map", "width"}  # of branchBench, without those that write files
VALUE = re.compile(r"^[\w.,()+*/ -]{1,200}$")
CORES = re.compile(r"^[0-9,-]{1,100}$")


class Jobs:
    """The benchmark runs, one at a time: a measurement shares the machine with nothing else of the page."""

    def __init__(self, args):
        self.args, self.jobs, self.lock = args, [], threading.Lock()
        os.makedirs(args.runs, exist_ok=True)

    def running(self):
        return next((j for j in self.jobs if j["status"] == "running"), None)

    def start(self, spec):
        stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        env = dict(os.environ)
        trace = None
        if spec.get("kind") == "phases":
            phases = [p for p in spec.get("phases", []) if p in PHASES]
            if not phases:
                raise ValueError("choose at least one phase")
            out = os.path.join(self.args.runs, f"{stamp}-{'-'.join(phases)}")
            command = [os.path.join(BENCH, "run.sh"), out, " ".join(phases)]
            if spec.get("native", True):
                env["NATIVE"] = "1"
            for key in ("CORES", "ALL_CORES", "THREADS", "LOOP_RUNS"):
                value = str(spec.get(key, "")).strip()
                if value:
                    if not CORES.match(value):
                        raise ValueError(f"{key}: cores or a number")
                    env[key] = value
            name, csv = " ".join(phases), None
        else:
            build = self.args.builds.get(spec.get("build"))
            mode = spec.get("mode")
            if build is None or mode not in MODES:
                raise ValueError("unknown build or mode")
            command = [os.path.join(build, "branchBench"), f"--mode={mode}"]
            for key, value in spec.get("flags", {}).items():
                value = str(value).strip()
                if value == "":
                    continue
                if key not in FLAGS or not VALUE.match(value):
                    raise ValueError(f"flag {key}={value} is not allowed")
                command.append(f"--{key}={value}")
            cores = str(spec.get("cores", "")).strip()
            if cores:
                if not CORES.match(cores):
                    raise ValueError("cores: a list such as 0-17")
                command = ["taskset", "-c", cores] + command
            out, name = None, f"branchBench --mode={mode} ({spec.get('build')})"
            csv = os.path.join(self.args.runs, f"{stamp}-{spec.get('build')}-{mode}.csv")
            if spec.get("trace", True):
                # the statements with their times, for the growth of the branch tree
                trace = os.path.join(self.args.runs, f"{stamp}-{spec.get('build')}-{mode}.sql")
                command += [f"--trace={trace}", "--trace_timing"]
        with self.lock:
            if self.running():
                raise ValueError("a benchmark is running; stop it or wait")
            process = subprocess.Popen(command, cwd=REPO, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                       text=True, bufsize=1, start_new_session=True)
            job = {"id": len(self.jobs), "name": name, "command": " ".join(command), "status": "running", "started": time.time(),
                   "ended": None, "log": [], "csv": csv, "trace": trace, "out": out, "process": process, "returncode": None}
            self.jobs.append(job)
        threading.Thread(target=self._follow, args=(job,), daemon=True).start()
        return job["id"]

    def _follow(self, job):
        lines = []  # the CSV lines of branchBench: a header and the rows, not the messages of its statements
        for line in job["process"].stdout:
            job["log"].append(line.rstrip("\n"))
            if job["csv"] and re.match(r"^[^ ]+,", line):
                lines.append(line)
        job["returncode"] = job["process"].wait()
        if job["csv"] and lines:
            with open(job["csv"], "w") as f:
                f.writelines(lines)
        job["ended"] = time.time()
        job["status"] = "stopped" if job.get("stopping") else "done" if job["returncode"] == 0 else "failed"

    def stop(self, jid):
        job = self.jobs[jid]
        if job["status"] == "running":
            job["stopping"] = True
            # SIGTERM, since a server started in the background passes on an ignored SIGINT; SIGKILL if that does not end it
            for sig, delay in ((signal.SIGTERM, 0), (signal.SIGKILL, 10)):
                threading.Timer(delay, self._signal, args=(job, sig)).start()

    @staticmethod
    def _signal(job, sig):
        if job["status"] == "running":
            try:
                os.killpg(job["process"].pid, sig)
            except ProcessLookupError:
                pass

    def describe(self, job, since=0):
        out = {k: v for k, v in job.items() if k not in ("process", "log")}
        out["csv"] = self.relative(job["csv"]) if job["csv"] and os.path.exists(job["csv"]) else None
        out["trace"] = self.relative(job["trace"]) if job["trace"] and os.path.exists(job["trace"]) else None
        out["out"] = self.relative(job["out"]) if job["out"] else None
        out["lines"] = len(job["log"])
        out["log"] = job["log"][since:since + 5000]
        return out

    def roots(self):
        return {"results": os.path.join(BENCH, "results"), "runs": self.args.runs}

    def relative(self, path):
        for name, root in self.roots().items():
            if os.path.realpath(path).startswith(os.path.realpath(root) + os.sep):
                return name + "/" + os.path.relpath(os.path.realpath(path), os.path.realpath(root))
        return None

    def results(self, extension=".csv"):
        files = []
        for name, root in self.roots().items():
            for directory, _, names in os.walk(root):
                for n in names:
                    if n.endswith(extension):
                        path = os.path.join(directory, n)
                        files.append({"path": self.relative(path), "mtime": os.path.getmtime(path)})
        return sorted(files, key=lambda f: f["path"])

    def resolve(self, path, extension):
        """The file of a path as results() lists it, below one of the roots"""
        name, _, rest = path.partition("/")
        root = self.roots().get(name)
        full = os.path.realpath(os.path.join(root, rest)) if root else None
        if not full or not full.startswith(os.path.realpath(root) + os.sep) or not full.endswith(extension) or not os.path.isfile(full):
            raise ValueError("no such result")
        return full

    def csv(self, path):
        with open(self.resolve(path, ".csv"), errors="replace") as f:
            return f.read(20 << 20)

    def trace(self, path, start):
        """The complete lines of a trace from the byte offset start on, at most 4 MiB; next: where the following lines begin"""
        full = self.resolve(path, ".sql")
        with open(full, "rb") as f:
            f.seek(start)
            data = f.read(4 << 20)
        end = data.rfind(b"\n") + 1  # a line that is being written waits for the next call
        return {"text": data[:end].decode(errors="replace"), "next": start + end, "size": os.path.getsize(full)}


# HTTP ---------------------------------------------------------------------------------------------------

class Handler(BaseHTTPRequestHandler):
    server_version = "TardisDB-web"
    db: Database = None
    jobs: Jobs = None
    public_host: str = None
    token: str = None

    def log_message(self, fmt, *args):
        pass

    def send(self, status, body, kind="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def allowed(self):
        # only pages of this host: the Host header defeats DNS rebinding, the header X-TardisDB requests of other sites
        host = (self.headers.get("Host") or "").rsplit(":", 1)[0]
        if host in ("127.0.0.1", "localhost", "[::1]"):
            pass
        elif self.public_host and host == self.public_host:
            if not self.authorized():
                return False
        else:
            self.send(403, {"error": "use http://127.0.0.1 or http://localhost (or the host of --public-host)"})
            return False
        if self.command == "POST" and self.headers.get("X-TardisDB") != "1":
            self.send(403, {"error": "missing header X-TardisDB"})
            return False
        return True

    def authorized(self):
        # behind a reverse proxy, anyone may reach the page: only browsers that opened the link with the token, which it keeps as a cookie
        cookies = SimpleCookie(self.headers.get("Cookie") or "")
        if "tardisdb_token" in cookies and secrets.compare_digest(cookies["tardisdb_token"].value, self.token):
            return True
        token = parse_qs(urlparse(self.path).query).get("token", [""])[0]
        if self.command == "GET" and token and secrets.compare_digest(token, self.token):
            secure = "; Secure" if self.headers.get("X-Forwarded-Proto") == "https" else ""
            self.send_response(303)
            self.send_header("Set-Cookie", f"tardisdb_token={self.token}; HttpOnly; SameSite=Strict{secure}")
            self.send_header("Location", "./")  # the page without the token in the address
            self.send_header("Content-Length", "0")
            self.end_headers()
            return False
        self.send(403, {"error": "open the link with the token that server.py printed"})
        return False

    def do_GET(self):
        if not self.allowed():
            return
        url = urlparse(self.path)
        query = parse_qs(url.query)
        try:
            if url.path in ("/", "/index.html"):
                with open(os.path.join(HERE, "index.html"), "rb") as f:
                    self.send(200, f.read(), "text/html; charset=utf-8")
            elif url.path == "/api/graph":
                self.send(200, self.db.graph(query.get("session", [""])[0]))
            elif url.path == "/api/bench":
                self.send(200, {"builds": sorted(self.jobs.args.builds), "modes": MODES, "phases": PHASES,
                                "jobs": [self.jobs.describe(j, len(j["log"])) for j in self.jobs.jobs]})
            elif url.path.startswith("/api/jobs/"):
                job = self.jobs.jobs[int(url.path.split("/")[3])]
                self.send(200, self.jobs.describe(job, int(query.get("since", ["0"])[0])))
            elif url.path == "/api/results":
                self.send(200, self.jobs.results())
            elif url.path == "/api/traces":
                self.send(200, self.jobs.results(".sql"))
            elif url.path == "/api/trace":
                self.send(200, self.jobs.trace(query.get("path", [""])[0], int(query.get("from", ["0"])[0])))
            elif url.path == "/api/csv":
                self.send(200, self.jobs.csv(query.get("path", [""])[0]).encode(), "text/csv; charset=utf-8")
            else:
                self.send(404, {"error": "not found"})
        except (ValueError, IndexError) as e:
            self.send(400, {"error": str(e)})
        except (PgError, OSError) as e:
            self.send(502, {"error": str(e)})

    def do_POST(self):
        if not self.allowed():
            return
        try:
            body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")
            if self.path == "/api/query":
                sid = str(body.get("session", ""))
                started = time.time()
                try:
                    results = self.db.session(sid).query(str(body.get("sql", "")))
                except (PgError, OSError):
                    self.db.reset(sid)  # pgserver dropped the connection: the next query opens a new one
                    raise
                running = self.jobs.running()
                self.send(200, {"results": results, "ms": (time.time() - started) * 1000,
                                "benchmark": running["name"] if running else None})
            elif self.path == "/api/reset":
                self.db.reset(str(body.get("session", "")))
                self.send(200, {})
            elif self.path == "/api/jobs":
                self.send(200, {"id": self.jobs.start(body)})
            elif self.path.startswith("/api/jobs/") and self.path.endswith("/stop"):
                self.jobs.stop(int(self.path.split("/")[3]))
                self.send(200, {})
            else:
                self.send(404, {"error": "not found"})
        except (ValueError, IndexError) as e:
            self.send(400, {"error": str(e)})
        except (PgError, OSError) as e:
            self.send(502, {"error": str(e)})


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--port", type=int, default=8080, help="port of the page (on 127.0.0.1)")
    parser.add_argument("--pgserver", default=os.path.join(REPO, "build", "pgserver"), help="pgserver to start")
    parser.add_argument("--connect", action="store_true", help="connect to a running pgserver instead of starting one")
    parser.add_argument("--pg-host", default="127.0.0.1")
    parser.add_argument("--pg-port", type=int, default=55432)
    parser.add_argument("--database", default="tardisdb")
    parser.add_argument("--snapshot", help="snapshot of \\store in sql that pgserver loads as the database tardisdb")
    parser.add_argument("--threads", type=int, default=4, help="threads per query of pgserver")
    parser.add_argument("--pg-cores", help="cores of pgserver (taskset), away from those of the benchmarks")
    parser.add_argument("--build", action="append", default=[], metavar="NAME=DIR",
                        help="a build directory with branchBench (default: build=build)")
    parser.add_argument("--public-host", metavar="NAME", help="also serve the requests a reverse proxy forwards for this host name, to browsers with the token")
    parser.add_argument("--token", help="the token of --public-host (default: a random one, printed)")
    parser.add_argument("--runs", default=os.path.join(REPO, "results-web"), help="output directory of the runs")
    args = parser.parse_args()
    args.builds = dict(b.split("=", 1) for b in args.build) or {"build": os.path.join(REPO, "build")}
    args.builds = {name: os.path.abspath(d) for name, d in args.builds.items()}
    args.runs = os.path.abspath(args.runs)

    Handler.db, Handler.jobs = Database(args), Jobs(args)
    httpd = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    httpd.daemon_threads = True
    print(f"TardisDB web interface on http://127.0.0.1:{args.port}/ (pgserver on {args.pg_host}:{args.pg_port})", flush=True)
    if args.public_host:
        Handler.public_host, Handler.token = args.public_host, args.token or secrets.token_urlsafe(24)
        print(f"for {args.public_host}: open the page with ?token={Handler.token}", flush=True)
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        for job in Handler.jobs.jobs:
            Handler.jobs.stop(job["id"])
        Handler.db.stop()


if __name__ == "__main__":
    main()
