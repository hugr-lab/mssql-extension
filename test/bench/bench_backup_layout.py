#!/usr/bin/env python3
"""Spec 097: a backup's open and one table's scan under both layouts, each run a fresh DuckDB process.

walk = strict_layout (the chain walked), resync = the default. Per set and layout: the open
(mssql_backup_tables) and the scan timed, the open's GETs, the scan's MB / GETs / peak and mean GETs
in flight from DuckDB's HTTP log, and the result's digest (one digest across layouts: equal rows).
The median of RUNS is printed. The numbers of spec 097 § PR 1 come from this script, over R2.

usage: bench_backup_layout.py TABLE RUNS SETS
  TABLE  the table scanned, dbo.TABLE (the 087 benchmark's t1m / t10m: columns a, b, c, d)
  RUNS   runs per set and layout
  SETS   comma-separated backups under MSSQL_BENCH_BACKUP_BASE, without .bak (ebench/eb_xpress,ebench/eb_enc)
env:
  MSSQL_BENCH_BACKUP_BASE  where the sets lie: s3://bucket/prefix, or a local directory
  MSSQL_BENCH_SETUP_SQL    a DuckDB script read first: the S3 secret, the mssql_backup_key secrets (keep it 0600;
                           nothing in it is printed)
  DUCKDB_BIN               the DuckDB CLI with the extension built in (default build/release/duckdb)

The sets are the 087 benchmark's (SQL Server 2025, a database of 90112 pages: t1m of 1M rows, t10m of 10M; ten
forms -- plain, MS_XPRESS, ZSTD, encrypted stored / MS_XPRESS / ZSTD, TDE ...), made outside the repository with
test/backup/gen's machinery; any backup with a table of those four columns runs. The base is masked in errors."""
import csv, datetime, hashlib, os, re, statistics, subprocess, sys, tempfile

TABLE, RUNS, SETS = sys.argv[1], int(sys.argv[2]), sys.argv[3].split(",")
BASE = os.environ["MSSQL_BENCH_BACKUP_BASE"].rstrip("/")
SETUP = os.environ.get("MSSQL_BENCH_SETUP_SQL")
DUCKDB = os.environ.get("DUCKDB_BIN", "build/release/duckdb")
WORK = tempfile.mkdtemp(prefix="bench_backup_layout_")
RUN_NUMBER = [0]


def one(name, mode):
    path = f"{BASE}/{name}.bak"
    # Each run its own CSVs, so a run whose COPY failed never reads the run before's (review of #699).
    RUN_NUMBER[0] += 1
    gets_csv = f"{WORK}/http_{RUN_NUMBER[0]}.csv"
    open_csv = f"{WORK}/open_gets_{RUN_NUMBER[0]}.csv"
    q = (f"SELECT count(*), sum(a), sum(length(b)), max(c), sum(d) FROM mssql_backup_scan('{path}', 'dbo', '{TABLE}', "
         f"fuzzy := 'ignore')")
    strict = "true" if mode == "walk" else "false"
    script = (f".read {SETUP}\n" if SETUP else "") + (
        f"SET threads = 16;\nSET mssql_backup_strict_layout = {strict};\nSET logging_storage = 'memory';\n"
        f"CALL enable_logging('HTTP');\n.timer on\n"
        f"SELECT count(*) FROM mssql_backup_tables('{path}');\n"
        f".timer off\nCOPY (SELECT count(*) AS n FROM duckdb_logs WHERE type = 'HTTP' AND message::VARCHAR LIKE "
        f"'%type'': GET%') TO '{open_csv}' (HEADER);\n"
        f"CALL truncate_duckdb_logs();\n.timer on\n{q};\n.timer off\n"
        f"COPY (SELECT regexp_extract(message::VARCHAR, '''start_time'': ''([^'']*)''', 1) AS st, "
        f"regexp_extract(message::VARCHAR, '''duration_us'': ([0-9]+)', 1)::BIGINT AS us, "
        f"regexp_extract(message::VARCHAR, 'Content-Length=([0-9]+)', 1) AS len FROM duckdb_logs WHERE type = 'HTTP' "
        f"AND message::VARCHAR LIKE '%type'': GET%') TO '{gets_csv}' (HEADER);\n")
    run = subprocess.run([DUCKDB, "-no-agent", "-unsigned", "-list", "-noheader"], input=script, capture_output=True,
                         text=True)
    out = run.stdout + run.stderr
    times = [float(x) for x in re.findall(r"real ([0-9.]+)", out)]
    res = [l for l in run.stdout.splitlines() if l.count("|") == 4]
    if len(times) < 2 or not res:
        err = [l for l in out.splitlines() if "Error" in l]
        return None, (err[:1] or ["?"])[0].replace(BASE, "<base>")[:120]
    if not (os.path.exists(gets_csv) and os.path.exists(open_csv)):
        return None, "the HTTP log was not written (a COPY failed)"
    rows = list(csv.DictReader(open(gets_csv)))
    events, total = [], 0
    for r in rows:
        st = datetime.datetime.fromisoformat(r["st"]).timestamp()
        events += [(st, 1), (st + int(r["us"]) / 1e6, -1)]
        total += int(r["len"] or 0)
    events.sort()
    in_flight = peak = 0
    for _, d in events:
        in_flight += d
        peak = max(peak, in_flight)
    span = (events[-1][0] - events[0][0]) if events else 0
    mean = sum(int(r["us"]) for r in rows) / 1e6 / span if span else 0
    open_gets = int(list(csv.DictReader(open(open_csv)))[0]["n"])
    return (times[0], times[1], total / 1048576, len(rows), peak, mean, hashlib.md5(res[-1].encode()).hexdigest()[:8],
            open_gets), None


print("set|mode|open_s|open_gets|scan_s|scan_mb|gets|peak_in_flight|mean_in_flight|digest|error")
for name in SETS:
    for mode in ("walk", "resync"):
        results, err = [], None
        for _ in range(RUNS):
            r, e = one(name, mode)
            if e:
                err = e
                break
            results.append(r)
        if not results:
            print(f"{name}|{mode}||||||||{err}", flush=True)
            continue
        if err:
            # A run that failed after others passed: the medians are of fewer runs, and say so.
            err = f"{len(results)} of {RUNS} runs; then: {err}"
        med = [statistics.median(r[i] for r in results) for i in range(6)]
        digests = sorted({r[6] for r in results})
        open_gets = statistics.median(r[7] for r in results)
        print(f"{name}|{mode}|{med[0]:.3f}|{open_gets:.0f}|{med[1]:.3f}|{med[2]:.1f}|{med[3]:.0f}|{med[4]:.0f}|"
              f"{med[5]:.1f}|{','.join(digests)}|{err or ''}", flush=True)
