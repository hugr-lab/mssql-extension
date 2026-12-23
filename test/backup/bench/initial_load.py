#!/usr/bin/env python3
"""The initial load of a DuckLake from a backup, against its parts (spec 089 D11, task 13; not run by CI).

    initial_load.py --duckdb build/release/duckdb --backup initial_full.bak [--memory 16GB] [--threads 8] [--rounds 3]

What a Parquet export of the versions could save is what DuckLake's writer costs over writing the same files. So each
table, and then the whole backup, by three ways in turn, `rounds` times, a process each:
  scan    its rows read under recovery and thrown away: the reader's own time;
  copy    the same rows into Parquet files by COPY, the table's own order, one directory a table: an export's time;
  apply   mssql_backup_apply into a new lake.
Printed: the median wall time of each, the CPU time, the process's peak memory, and the size written.
"""
import argparse
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

TABLES = ["fact", "texts", "heap_t", "cci", "docs"]


def sql_string(value):
    return "'" + value.replace("'", "''") + "'"


def size_of(path):
    return sum(os.path.getsize(os.path.join(d, f)) for d, _, files in os.walk(path) for f in files)


def script(way, tables, args, directory):
    out = [f"SET memory_limit = '{args.memory}'", f"SET threads = {args.threads}",
           f"SET temp_directory = {sql_string(os.path.join(directory, 'spill'))}",
           f"ATTACH {sql_string(args.backup)} AS src (TYPE mssql_backup, recovery true)"]
    if way == "scan":
        # Every column read: a hash of each row, summed.
        out += [f"SELECT sum(hash(t)) FROM src.dbo.{t} t" for t in tables]
    elif way == "copy":
        out += [f"COPY src.dbo.{t} TO {sql_string(os.path.join(directory, t))} (FORMAT parquet, PER_THREAD_OUTPUT true)"
                for t in tables]
    else:
        lake = os.path.join(directory, "lake")
        out[-1] = f"ATTACH {sql_string(args.backup)} AS src (TYPE mssql_backup, history true, recovery true)"
        out += [f"ATTACH {sql_string('ducklake:' + lake + '.ducklake')} AS lake (DATA_PATH {sql_string(lake + '_files/')})",
                "SELECT version, tables_changed, duration FROM mssql_backup_apply('src', 'lake', tables := ["
                + ", ".join(sql_string("dbo." + t) for t in tables) + "])"]
    return ";\n".join(out)


def measure(way, tables, args):
    with tempfile.TemporaryDirectory(prefix="initial_load.", dir=args.work) as directory:
        started = time.monotonic()
        p = subprocess.Popen([args.duckdb, "-no-init", "-bail", "-batch", "-c", script(way, tables, args, directory)],
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        err = p.stderr.read()
        _, status, usage = os.wait4(p.pid, 0)
        wall = time.monotonic() - started
        if status:
            sys.exit(f"{way} {tables}: {err.strip()[-800:]}")
        peak = usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024)
        shutil.rmtree(os.path.join(directory, "spill"), ignore_errors=True)
        return wall, usage.ru_utime + usage.ru_stime, peak, size_of(directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("--backup", required=True)
    parser.add_argument("--memory", default="16GB")
    parser.add_argument("--threads", type=int, default=8)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--tables", default=",".join(TABLES))
    parser.add_argument("--work", default=None, help="where the files are written (default: the temporary directory)")
    args = parser.parse_args()
    tables = args.tables.split(",")
    print(f"backup {os.path.getsize(args.backup) / 1e6:.0f} MB, memory_limit {args.memory}, {args.threads} threads, "
          f"median of {args.rounds}")
    print(f"{'table':8} {'way':6} {'wall s':>8} {'CPU s':>8} {'peak MB':>8} {'written MB':>10}")
    for what in [[t] for t in tables] + ([tables] if len(tables) > 1 else []):
        taken = {}
        for _ in range(args.rounds):
            for way in ("scan", "copy", "apply"):
                taken.setdefault(way, []).append(measure(way, what, args))
        for way, runs in taken.items():
            wall, cpu, peak, size = (statistics.median(r[i] for r in runs) for i in range(4))
            print(f"{what[0] if len(what) == 1 else 'all':8} {way:6} {wall:8.2f} {cpu:8.1f} {peak / 1e6:8.0f} "
                  f"{(size if way != 'scan' else 0) / 1e6:10.0f}", flush=True)


if __name__ == "__main__":
    main()
