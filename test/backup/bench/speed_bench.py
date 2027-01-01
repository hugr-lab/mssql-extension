#!/usr/bin/env python3
"""How long the backup reader takes, by operation: every kind of table, container form, version and change listing, and a
chain by its depth. Not run by CI (`make bench-backup`, `make bench-backup-remote`; README.md).

    python3 -I test/backup/bench/speed_bench.py --duckdb build/release/duckdb --root ~/.cache/mssql-backup-speed \\
        --out /tmp/speed.json
    # two builds, their runs in turn (an answer that differs, a build's own second one too, is an error):
    ... --duckdb /tmp/duckdb-main --duckdb build/release/duckdb
    # over the latency lab (latency_lab.sh), a build with httpfs (make backup-oracle-build):
    LAB_ENV=.../env LAB_PORT=19445 ... --root s3://lab

--root is speed.sh's OUT, or a prefix that holds the same directories. Each case is a DuckDB process of its own: `cold` is
its statement's first run, `warm` the same statement again in the process; the history it reads is attached before it, and
not in the time (`attach ...` are cases of their own). Medians of --repeats (a walk through
every step of a chain: one run). Then, unless --no-reads, once more on one
thread with DuckDB's log on, not timed: the reads that reached the file system, their bytes and the HTTP requests, which do
not change from run to run and tell a regression where times are noise. (Read-ahead that needs more than one thread, the
log tail's, does not run there: what it fetches too much shows in the times alone.)

--suite scale (not in `all`) reads 7 GB of tables, `speed.sh OUT scale`'s, and says GB/s: the bytes a table has on its
pages in SQL Server, by --sizes (default ROOT/scale/sizes.csv), over the cold time. Small tables' times are mostly the
open; these say what a large one takes. --suite encrypted (not in `all` either) reads the same
tables from the plain backups, from encrypted ones of the same database, and from its backups under TDE (`speed.sh OUT
encrypted`'s); an answer that is not the plain backup's fails the run (in both suites a table's
answer is compared with that of the first backup measured: with --only, maybe not the plain one).

--against FILE compares with an earlier --out: a case that reads 5% (and 1 MB) more, or takes 1.3 times (and 30 ms) longer
is marked. Exit code 1 for a statement that failed, a timeout or a different answer; a slower case is not an error.

LAB_ENV is the lab's file of generated credentials (KEY_ID, SECRET, CA); they go to DuckDB on its standard input and are
never printed.
"""
import argparse
import json
import os
import re
import statistics
import subprocess
import sys

parser = argparse.ArgumentParser()
parser.add_argument("--duckdb", action="append", required=True, help="a DuckDB CLI; twice: the first against the second")
parser.add_argument("--root", required=True)
parser.add_argument("--suite", choices=("all", "tables", "chain", "depth", "scale", "encrypted"), default="all")
parser.add_argument("--sizes", help="scale: a table's name, rows and bytes a line (speed.sh's sizes.csv)")
parser.add_argument("--only", default="", help="a regular expression: the cases whose name it finds")
parser.add_argument("--repeats", type=int, default=3)
parser.add_argument("--threads", type=int, default=0, help="DuckDB's threads (default: its own)")
parser.add_argument("--memory-limit", default="16GB")
parser.add_argument("--timeout", type=int, default=300, help="seconds a process may take")
parser.add_argument("--no-reads", action="store_true")
parser.add_argument("--against")
parser.add_argument("--out")
args = parser.parse_args()
root = args.root.rstrip("/")
if len(args.duckdb) > 2 or (len(args.duckdb) == 2 and args.against):
    parser.error("two builds at most, and --against with one")


def q(s):
    return "'" + s.replace("'", "''") + "'"


preamble = f"SET memory_limit = {q(args.memory_limit)};\n"
secrets = []
if root.startswith("s3://"):
    env = dict(line.strip().split("=", 1) for line in open(os.environ["LAB_ENV"]) if "=" in line)
    secrets = [env["KEY_ID"], env["SECRET"]]
    preamble += (f"SET ca_cert_file = {q(env['CA'])};\n"
                 f"CREATE SECRET lab (TYPE s3, KEY_ID {q(env['KEY_ID'])}, SECRET {q(env['SECRET'])}, "
                 f"ENDPOINT {q('localhost:' + os.environ['LAB_PORT'])}, USE_SSL true, REGION 'us-east-1', "
                 f"URL_STYLE 'path');\n")


if args.suite == "encrypted":  # the committed test-only certificates, their password public
    keys = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../data/backup/encryption")
    password = open(os.path.join(keys, "pvk_password")).read().strip()
    for c in ("sample_enc_cert", "sample_tde_cert"):
        preamble += (f"CREATE SECRET {c} (TYPE mssql_backup_key, CERTIFICATE {q(f'{keys}/{c}.cer')}, "
                     f"PRIVATE_KEY {q(f'{keys}/{c}.pvk')}, PASSWORD {q(password)});\n")


def full(name):
    return q(f"{root}/full/{name}.bak")


def scan(path, table, options=""):
    return f"mssql_backup_scan({path}, 'dbo', {q(table)}{options})"


def every_column(source):
    return f"SELECT min(COLUMNS(*)) FROM {source}"


def history(directory):
    return f"ATTACH {q(root + '/' + directory + '/*.[bt][ar][kn]')} AS h (TYPE mssql_backup, history true, recovery true)"


def changes(table, a, b):
    return (f"SELECT change_type, count(*) FROM mssql_backup_table_changes('h', 'dbo', {q(table)}, start_version := {a}, "
            f"end_version := {b}) GROUP BY 1 ORDER BY 1")


def changed(a, b):
    return (f"SELECT schema_name, name, type FROM mssql_backup_changed_tables('h', start_version := {a}, "
            f"end_version := {b}) ORDER BY ALL")


# (suite, name, set up, statement, once: a long one, run once and not again in its process)
cases = []


def case(suite, name, statement, setup="", once=False):
    cases.append((suite, name, setup, statement, once))


for name in ("sp_full", "many", "im"):
    bk = f"ATTACH {full(name)} AS bk (TYPE mssql_backup)"
    case("tables", f"info {name}", f"SELECT database_name, backup_type FROM mssql_backup_info({full(name)})")
    case("tables", f"attach {name}", bk)
    case("tables", f"tables {name}", f"SELECT * FROM mssql_backup_tables({full(name)}) ORDER BY ALL")
    case("tables", f"every column of the catalog {name}",
         "SELECT count(*) FROM duckdb_columns() WHERE database_name = 'bk'", bk)
for table in ("t_heap", "t_clustered", "t_row", "t_page", "t_part", "t_cci", "t_cci_arch"):
    case("tables", f"scan {table}", every_column(scan(full("sp_full"), table)))
    case("tables", f"scan {table}, one column", f"SELECT sum(v) FROM {scan(full('sp_full'), table)}")
case("tables", "scan t_lob", f"SELECT sum(length(doc)) FROM {scan(full('sp_full'), 't_lob')}")
case("tables", "scan t_small", every_column(scan(full("sp_full"), "t_small")))
case("tables", "scan t_mem", every_column(scan(full("im"), "t_mem")))
for form in ("sp_none", "sp_zstd"):
    for table in ("t_heap", "t_page", "t_cci"):
        case("tables", f"scan {table}, {form}", every_column(scan(full(form), table)))

chain_full, chain_diff = q(f"{root}/chain/sp_full.bak"), q(f"{root}/chain/sp_diff.bak")
for table in ("t_heap", "t_clustered", "t_cci"):
    for name, options in (("recovery", ", recovery := true"), ("diff", f", diff := {chain_diff}"),
                          ("diff, recovery", f", diff := {chain_diff}, recovery := true")):
        case("chain", f"scan {table}, {name}", every_column(scan(chain_full, table, options)))
case("chain", "attach history", history("chain"))
case("chain", "snapshots", "SELECT snapshot_id, backup_type FROM mssql_backup_snapshots('h')", history("chain"))
# Versions 1 full, 2 log1 (2% of every million-row table), 3 the differential, 4 log2 (10% of t_clustered), 5 log3 (a row
# of t_small).
for version in (2, 5):
    for table in ("t_heap", "t_clustered", "t_cci", "t_small"):
        case("chain", f"version {version} {table}", every_column(f"h.dbo.{table} AT (VERSION => {version})"),
             history("chain"))
for a, b, tables in ((1, 2, ("t_heap", "t_clustered", "t_page", "t_cci", "t_lob")), (3, 4, ("t_clustered",)),
                     (4, 5, ("t_small", "t_clustered"))):
    case("chain", f"changed_tables {a}-{b}", changed(a, b), history("chain"))
    for table in tables:
        case("chain", f"table_changes {a}-{b} {table}", changes(table, a, b), history("chain"))

# (directory, its last version): the full is version 1, every log backup and differential one more.
for directory, last in (("logs01", 2), ("logs04", 5), ("logs16", 17), ("logs64", 65), ("diffs64", 68)):
    h = history(directory)
    case("depth", f"attach {directory}", h)
    for table in ("t_cold", "t_once", "t_hot", "t_cci"):
        case("depth", f"last version {table} {directory}", every_column(f"h.dbo.{table} AT (VERSION => {last})"), h)
    case("depth", f"changed_tables of the last step {directory}", changed(last - 1, last), h)
    case("depth", f"table_changes of the last step t_hot {directory}", changes("t_hot", last - 1, last), h)
    case("depth", f"table_changes of all steps at once t_hot {directory}", changes("t_hot", 1, last), h)
    # As an applier goes through the versions: each step's changed tables and its rows, in one process.
    case("depth", f"every step in turn t_hot {directory}",
         ";\n".join(changed(v, v + 1) + ";\n" + changes("t_hot", v, v + 1) for v in range(1, last)), h, once=True)

# (name of a case: its rows, its bytes on SQL Server's pages)
sizes = {}
same = {}  # a case: what its answer is compared with, the same for every form of the backup
if args.suite in ("scale", "encrypted"):
    lines = [line.strip().split(",") for line in open(args.sizes or f"{root}/scale/sizes.csv") if line.strip()]
    tables = {name: (int(rows), int(size)) for name, rows, size in lines}
    forms = [("scale", form) for form in ("xpress", "zstd", "none")]
    if args.suite == "encrypted":
        forms = [(d, p + form) for form in ("none", "xpress", "zstd")
                 for d, p in (("scale", ""), ("encrypted", "enc_"), ("encrypted", "tde_"))]
    for directory, form in forms:
        path = q(f"{root}/{directory}/{form}.bak")
        case(args.suite, f"attach, {form}", f"ATTACH {path} AS bk (TYPE mssql_backup)")
        for table in tables:
            case(args.suite, f"{table}, {form}", every_column(scan(path, table)))
            same[f"{table}, {form}"] = table
            sizes[f"{table}, {form}"] = tables[table]
        same[f"every table, {form}"] = "every table"
        case(args.suite, f"every table, {form}", ";\n".join(every_column(scan(path, t)) for t in tables))
        sizes[f"every table, {form}"] = tuple(sum(t[i] for t in tables.values()) for i in (0, 1))

cases = [c for c in cases if args.suite == c[0] or (args.suite == "all" and c[0] not in ("scale", "encrypted"))]
cases = [c for c in cases if re.search(args.only, c[1])]
if not cases:
    sys.exit("no such case")


def run(duckdb, script, timeout=args.timeout):
    try:
        r = subprocess.run([duckdb, "-unsigned", "-no-agent", "-init", "/dev/null"], input=script, capture_output=True, text=True,
                           timeout=timeout)
    except subprocess.TimeoutExpired:
        return "", f"no answer in {timeout} s"
    err = r.stderr
    for s in secrets:
        err = err.replace(s, "***")
    # A WARNING of the reader's is not a failure; DuckDB's own errors name their kind.
    m = re.search(r"^.*\bError: .*$", err, re.M)
    if not m and r.returncode != 0:
        return r.stdout, f"exit code {r.returncode}: {err[:300]}"
    return r.stdout, m.group(0)[:300] if m else ""


def seconds(text, statements):
    """What the statements took together; None where a time is missing."""
    times = re.findall(r"Run Time \(s\): real ([0-9.]+)", text)
    return sum(float(t) for t in times) if len(times) == statements else None


def timed(duckdb, setup, statement, once):
    """One process (with no ~/.duckdbrc: -init): (cold, warm, the answers, the error)."""
    again = "" if once or statement.startswith("ATTACH") else statement + ";\n"
    script = preamble + (f"SET threads = {args.threads};\n" if args.threads else "")
    out, err = run(duckdb, script + (setup + ";\n" if setup else "") +
                   f".mode csv\n.timer on\n.print @@cold\n{statement};\n.print @@warm\n{again}")
    cold, _, warm = out.partition("@@cold")[2].partition("@@warm")
    answers = ["\n".join(line for line in text.splitlines() if line.strip() and not line.startswith("Run Time"))
               for text in ((cold, warm) if again else (cold,))]
    n = statement.count(";\n") + 1
    times = seconds(cold, n), seconds(warm, n)
    if not err and (times[0] is None or (again and times[1] is None)):
        err = "a time is missing in the CLI's output"
    return times[0], times[1], answers, err


def reads(duckdb, setup, statement):
    """The same on one thread, the log on: (HTTP requests, reads, bytes)."""
    out, err = run(duckdb, ".output /dev/null\n" + preamble + "SET threads = 1;\n" + (setup + ";\n" if setup else "") +
                   "CALL enable_logging(level := 'trace', storage := 'memory');\nCALL truncate_duckdb_logs();\n" +
                   statement + ";\n.output\n.mode jsonlines\n"
                   "SELECT count(*) FILTER (type = 'HTTP') AS http, count(*) FILTER (type = 'FileSystem') AS reads, "
                   "coalesce(sum(bytes), 0)::BIGINT AS bytes FROM (SELECT type, CASE WHEN type = 'FileSystem' THEN "
                   "CAST(json_extract_string(message, '$.bytes') AS BIGINT) END AS bytes FROM duckdb_logs WHERE "
                   "type = 'HTTP' OR (type = 'FileSystem' AND message LIKE '%\"op\":\"READ\"%'));\n",
                   4 * args.timeout)  # one thread
    lines = [line for line in out.splitlines() if line.startswith("{")]
    if err or not lines:
        return None, err or "no log"
    r = json.loads(lines[-1])
    return {k: int(r[k]) for k in ("http", "reads", "bytes")}, ""


builds = args.duckdb
where = f"remote, +{os.environ.get('LAB_DELAY', '?')} ms each way" if secrets else "local"
results = {"where": where, "threads": args.threads, "repeats": args.repeats,
           "builds": [os.path.abspath(b) for b in builds], "cases": {}}
before = {}
if args.against:
    earlier = json.load(open(args.against))
    for k in ("where", "threads"):
        if earlier.get(k) != results[k]:
            sys.exit(f"--against: {k} was {earlier.get(k)}, and is {results[k]} here")
    before = earlier["cases"]
failed = 0
given = {}  # same's key: the first form's answer


def cell(x, form="{:.3f}"):
    return "-" if x is None else form.format(x)


def spread(e, k):
    """The fastest and the slowest run; nothing for an entry of an older file, which lacks them."""
    low, high = e.get(k + "_min"), e.get(k + "_max")
    return "" if low is None else f" ({low:.3f}-{high:.3f})"


header = f"{'':58}" + "".join(f"{'cold':>9}{'warm':>9}" for _ in builds)
if not args.no_reads:
    header += "".join(f"{'http':>7}{'reads':>7}{'MB':>9}" for _ in builds)
for i, b in enumerate(builds):
    print(f"{'the older build' if len(builds) == 2 and i == 0 else 'measured'}: {b}")
print(where)
print(header)
for number, (suite, name, setup, statement, once) in enumerate(cases):
    runs = [[] for _ in builds]
    notes = []
    for r in range(1 if once else args.repeats):
        # In turn, the first one another each time: what else the machine does, and a file's first read, fall on both.
        for i in list(range(len(builds)))[::-1 if (number + r) % 2 else 1]:
            runs[i].append(timed(builds[i], setup, statement, once))
    for i in range(len(builds)):
        notes += sorted({r[3] for r in runs[i] if r[3]})
    answers = {a for build in runs for r in build if not r[3] for a in r[2]}
    if len(answers) > 1:
        notes.append("the answers differ")
    if name in same and answers and given.setdefault(same[name], answers) != answers:
        notes.append("the answer is not the other backups'")
    entry = []
    for i, b in enumerate(builds):
        cold, warm = ([r[k] for r in runs[i] if r[k] is not None and not r[3]] for k in (0, 1))
        e = {"cold": statistics.median(cold) if cold else None, "warm": statistics.median(warm) if warm else None,
             "cold_min": min(cold, default=None), "cold_max": max(cold, default=None),
             "warm_min": min(warm, default=None), "warm_max": max(warm, default=None)}
        if name in sizes:
            e["rows"], e["data"] = sizes[name]
        if not args.no_reads and cold:
            counted, err = reads(b, setup, statement)
            if err:
                notes.append(err)
            e.update(counted or {})
        entry.append(e)
    failed += bool(notes)
    old = entry[0] if len(entry) == 2 else (before.get(name) or [None])[-1]
    new = entry[-1]
    if old:
        if old.get("bytes") is not None and new.get("bytes", 0) > max(old["bytes"] * 1.05, old["bytes"] + 1e6):
            notes.append(f"reads more: {old['bytes'] / 1e6:.1f} -> {new['bytes'] / 1e6:.1f} MB")
        for k in ("cold", "warm"):
            if old.get(k) is not None and new.get(k) is not None and new[k] > max(old[k] * 1.3, old[k] + 0.03):
                notes.append(f"{k} slower: {old[k]:.3f}{spread(old, k)} -> {new[k]:.3f}{spread(new, k)} s")
    results["cases"][name] = entry
    line = f"{name:58}" + "".join(f"{cell(e['cold']):>9}{cell(e['warm']):>9}" for e in entry)
    if not args.no_reads:
        line += "".join(f"{cell(e.get('http'), '{}'):>7}{cell(e.get('reads'), '{}'):>7}"
                        f"{cell(e['bytes'] / 1e6 if 'bytes' in e else None, '{:.1f}'):>9}" for e in entry)
    if name in sizes:
        line += "".join(f"{e['data'] / 1e9 / e['cold']:>8.2f} GB/s{e['rows'] / 1e6 / e['cold']:>8.1f} M rows/s"
                        for e in entry if e["cold"])
    print(line + ("   ! " + "; ".join(notes) if notes else ""), flush=True)
    if args.out:  # after every case: a run cut short keeps what it measured
        with open(args.out, "w") as f:
            json.dump(results, f, indent=1)
print(f"{len(cases)} cases, {failed} failed")
sys.exit(1 if failed else 0)
