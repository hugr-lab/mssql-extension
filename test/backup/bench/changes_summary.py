#!/usr/bin/env python3
"""Sums changes_bench.py's JSON lines, per kind of statement: calls, run time (sum, median, max), HTTP requests, the
bytes read from log backups (.trn) and data backups (.bak), the debug lines' counts (the step's pages read from its log
backups, or not; the tables left untouched). Given two files, the second against the first.

    python3 -I test/backup/bench/changes_summary.py /tmp/before.jsonl [/tmp/after.jsonl]
"""
import collections
import json
import sys

KINDS = ("changed_tables", "schema_changes", "table_changes:explain", "table_changes")


def summary(path):
    by = collections.defaultdict(collections.Counter)
    times = collections.defaultdict(list)
    for line in open(path):
        r = json.loads(line)
        c = by[r["kind"]]
        c["calls"] += 1
        times[r["kind"]].append(r["time"] or 0.0)
        c["requests"] += r.get("requests") or 0
        for f, (b, n) in r["files"].items():
            c["trn" if f.endswith(".trn") else "bak"] += int(b)
        d = " ".join(r["debug"])
        c["step_known"] += "step's pages from" in d
        c["step_unknown"] += "step's pages not read" in d
        c["untouched"] += "untouched by the step" in d
    return by, times


def show(path):
    by, times = summary(path)
    print(f"== {path}")
    for k in KINDS:
        if k not in by:
            continue
        c, t = by[k], sorted(times[k])
        print(f"  {k:22s} {c['calls']:5d} calls  {sum(t):8.2f} s (median {t[len(t) // 2] * 1000:6.0f} ms, max "
              f"{t[-1] * 1000:6.0f} ms)  {c['requests'] / c['calls']:5.1f} requests/call  .trn {c['trn'] / 1e6:9.1f} MB"
              f"  .bak {c['bak'] / 1e6:9.1f} MB  step known {c['step_known']}, unknown {c['step_unknown']}, "
              f"untouched {c['untouched']}")
    return by, times


first = show(sys.argv[1])
if len(sys.argv) > 2:
    second = show(sys.argv[2])
    print("== time, the second against the first")
    for k in KINDS:
        if k in first[1] and k in second[1]:
            a, b = sum(first[1][k]), sum(second[1][k])
            print(f"  {k:22s} {a:8.2f} s -> {b:8.2f} s ({(b / a if a else 0) * 100:5.1f} %)")
