#!/usr/bin/env python3
"""Spec 090 C3 speed-ups: what the change listings read between two versions of a chain, and how long they take.

    python3 -I test/backup/bench/changes_bench.py --duckdb build/release/duckdb --dir test/data/backup/chain \\
        --pairs consecutive --mode warm --out /tmp/chain_warm.jsonl
    # over the latency lab (latency_lab.sh): a build with httpfs (make backup-oracle-build)
    LAB_ENV=.../lab/env LAB_PORT=19446 python3 -I test/backup/bench/changes_bench.py --duckdb build/release/duckdb \\
        --dir s3://lab/chain --pairs consecutive --mode warm --out /tmp/chain_100ms.jsonl

For a directory of one chain's .bak / .trn (local, or s3:// on the lab), attached as one history under recovery, and
each pair of its versions (`consecutive`: each version and the next, and the first and the last; `all`; or a list,
"3-5,1-7"): mssql_backup_changed_tables, mssql_backup_schema_changes, then EXPLAIN and the listing of
mssql_backup_table_changes for every user table of the newer version. `--mode warm` runs them in one process, as an
applier stepping through versions would; `cold` a process (and an ATTACH) each. One JSON line per statement: its run
time (the CLI's .timer), the bytes it read per file (DuckDB's FileSystem log: what reached the file system, which over
httpfs is what the external file cache did not hold), its HTTP requests (the HTTP log), and the reader's debug lines on
the step's pages, the TRUNCATEs and the tables left untouched. changes_summary.py sums them. Not run by CI.

LAB_ENV is the lab's file of generated credentials (KEY_ID, SECRET, CA); they go to DuckDB on its standard input and
are never printed (an error is printed with them masked).
"""
import argparse
import json
import os
import re
import subprocess
import sys

parser = argparse.ArgumentParser()
parser.add_argument("--duckdb", required=True)
parser.add_argument("--dir", required=True)
parser.add_argument("--pairs", default="consecutive")
parser.add_argument("--mode", choices=("warm", "cold"), default="warm")
parser.add_argument("--memory-limit", default="16GB")
parser.add_argument("--set", action="append", default=[], metavar="NAME=VALUE",
                    help="a DuckDB setting for the session, before the ATTACH (repeatable): "
                         "--set enable_http_metadata_cache=true")
parser.add_argument("--attach", action="append", default=[], metavar="NAME=VALUE",
                    help="an option of the history's ATTACH (repeatable): --attach validate_external_file_cache=false")
parser.add_argument("--out", required=True)
args = parser.parse_args()


def q(s):
    return "'" + s.replace("'", "''") + "'"


def run(script):
    r = subprocess.run([args.duckdb, "-unsigned", "-no-agent"], input=script, capture_output=True, text=True)
    return r.stdout, r.stderr


remote = ""
secrets = []
if args.dir.startswith("s3://"):
    env = dict(line.strip().split("=", 1) for line in open(os.environ["LAB_ENV"]) if "=" in line)
    secrets = [env["KEY_ID"], env["SECRET"]]
    remote = (f"SET ca_cert_file = {q(env['CA'])};\n"
              f"CREATE SECRET lab (TYPE s3, KEY_ID {q(env['KEY_ID'])}, SECRET {q(env['SECRET'])}, "
              f"ENDPOINT {q('localhost:' + os.environ['LAB_PORT'])}, USE_SSL true, REGION 'us-east-1', "
              f"URL_STYLE 'path');\n")
glob = args.dir.rstrip("/") + "/*.[bt][ar][kn]"
for kv in args.set + args.attach:
    if "=" not in kv:
        sys.exit(f"--set / --attach {kv}: give NAME=VALUE")
attach_options = "".join(f", {kv.split('=', 1)[0]} {q(kv.split('=', 1)[1])}" for kv in args.attach)
settings = "".join(f"SET {kv.split('=', 1)[0]} = {q(kv.split('=', 1)[1])};\n" for kv in args.set)
preamble = (f".output /dev/null\nSET memory_limit = {q(args.memory_limit)};\n" + settings + remote +
            f"ATTACH {q(glob)} AS ch (TYPE mssql_backup, history true, recovery true{attach_options});\n.output\n")

out, err = run(preamble + ".mode jsonlines\nSELECT max(snapshot_id) AS n FROM mssql_backup_snapshots('ch');\n")
lines = [line for line in out.strip().splitlines() if line.startswith("{")]
if not lines:
    for s in secrets:
        err = err.replace(s, "***")
    sys.exit("the history did not attach: " + err[:2000])
n = json.loads(lines[-1])["n"]
if args.pairs == "consecutive":
    pairs = [(a, a + 1) for a in range(1, n)] + [(1, n)]
elif args.pairs == "all":
    pairs = [(a, b) for a in range(1, n + 1) for b in range(a + 1, n + 1)]
else:
    pairs = [tuple(int(x) for x in p.split("-")) for p in args.pairs.split(",")]

statements = []
for a, b in pairs:
    statements.append((a, b, "changed_tables", None,
                       f"SELECT * FROM mssql_backup_changed_tables('ch', start_version := {a}, end_version := {b})"))
    statements.append((a, b, "schema_changes", None,
                       f"SELECT * FROM mssql_backup_schema_changes('ch', start_version := {a}, end_version := {b})"))
    out, err = run(preamble + ".mode jsonlines\n" +
                   f"SELECT schema_name AS s, table_name AS t FROM mssql_backup_tables('ch', version := {b}) "
                   f"WHERE type = 'U' AND NOT is_ms_shipped AND decodable ORDER BY 1, 2;\n")
    tables = [json.loads(line) for line in out.strip().splitlines() if line.startswith("{")]
    for t in tables:
        call = (f"mssql_backup_table_changes('ch', {q(t['s'])}, {q(t['t'])}, start_version := {a}, "
                f"end_version := {b})")
        name = t["s"] + "." + t["t"]
        statements.append((a, b, "table_changes:explain", name, f"EXPLAIN SELECT * FROM {call}"))
        statements.append((a, b, "table_changes", name, f"SELECT * FROM {call}"))

start = preamble + "CALL enable_logging(level := 'trace', storage := 'memory');\n.timer on\n"
chunks = []
for i, (a, b, kind, t, sql) in enumerate(statements):
    chunks.append(f"CALL truncate_duckdb_logs();\n.print @@BEGIN {i}\n.output /dev/null\n{sql};\n.output\n"
                  f".timer off\n.mode jsonlines\n"
                  f"SELECT {i} AS i, json_extract_string(message, '$.path') AS path, sum(CAST(json_extract_string("
                  f"message, '$.bytes') AS BIGINT)) AS bytes, count(*) AS reads FROM duckdb_logs WHERE type = "
                  f"'FileSystem' AND json_extract_string(message, '$.op') = 'READ' GROUP BY ALL;\n"
                  f"SELECT {i} AS i, '#' || message AS debug FROM duckdb_logs WHERE type = '' AND (message LIKE "
                  f"'%step%' OR message LIKE '%TRUNCATE%');\n"
                  f"SELECT {i} AS i, count(*) AS requests FROM duckdb_logs WHERE type = 'HTTP';\n"
                  f".mode duckbox\n.timer on\n")
if args.mode == "cold":
    runs = [run(start + c) for c in chunks]
    out = "\n".join(o for o, e in runs)
    err = "".join(e for o, e in runs)
else:
    out, err = run(start + "".join(chunks))

results = {i: {"a": a, "b": b, "kind": kind, "table": t, "files": {}, "debug": [], "requests": 0, "time": None}
           for i, (a, b, kind, t, sql) in enumerate(statements)}
current = None
for line in out.splitlines():
    m = re.match(r"@@BEGIN (\d+)", line)
    if m:
        current = int(m.group(1))
        continue
    m = re.match(r"Run Time \(s\): real ([0-9.]+)", line)
    if m and current is not None and results[current]["time"] is None:
        results[current]["time"] = float(m.group(1))
        continue
    if line.startswith("{"):
        row = json.loads(line)
        r = results[row["i"]]
        if "requests" in row:
            r["requests"] = row["requests"]
        elif "debug" in row:
            r["debug"].append(row["debug"][1:])
        elif row.get("path"):
            r["files"][row["path"].rstrip("/").split("/")[-1]] = [int(row["bytes"]), row["reads"]]
with open(args.out, "w") as f:
    for i in sorted(results):
        f.write(json.dumps(results[i]) + "\n")
if err.strip():
    for s in secrets:
        err = err.replace(s, "***")
    print(err[:2000], file=sys.stderr)
print(f"{len(statements)} statements over {len(pairs)} pairs of {n} versions -> {args.out}")
