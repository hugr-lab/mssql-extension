"""Spec 090 C4: a history's versions for the oracle lane (compare_rows.sh's RECOVERY_CHAIN), DuckDB only.

    python3 -I test/backup/compare_chain.py paths --duckdb build/release/duckdb --dir /tmp/bak/2022 \\
        --members chain_c00_full,chain_c00_log,...
    python3 -I test/backup/compare_chain.py warm --duckdb build/release/duckdb --versions 16 FILE,FILE,...

paths: the versions of the history the members' files make (mssql_backup_snapshots), one line each,
`k|backup_type|set:kind,set:kind,...` -- the sets of sets.txt RESTORE takes for version k, in order, each with what
it is to RESTORE (`full`, `diff`, `log`): its full, its differential, its log backups (a striped one's families one
set). The path is the reader's (full_files / diff_files / log_files and their positions), so the lane checks it
too: RESTORE refuses one that does not follow. Exits 1 when the history has another number of versions than the
members (a set left out of it, or one read twice), or a file of a path is no member's.

times: times inside the history's log backups for RESTORE ... WITH STOPAT (spec 090 C5), one line each,
`time|k|set:kind,...` -- the path of version k, whose log backup holds the time (the paths above). Up to `--count` of
them, no two the same, and the same for the same files: from the log backups in turn, commits of the users' own
transactions spread over each, the first's own time, 1/300 s before the second's, 1/300 s after the third's, and so on
(another commit or offset where that gives a time twice). Only commits past the LastLSN
of the path's data backup, 1/300 s or more after the log backup's first transaction begun or ended past it (RESTORE
refuses a STOPAT before the data backup's end, 4335, which is up to some 1/300 s after its last log records' times:
measured on 2017, 2019, 2022 and 2025), and with a transaction's begin or end later in the same log backup (so the log backup
holds the stop). A transaction's name is its BEGIN's, whichever log backup holds that. Exits 1 when there are none, and
says how many there were to choose from.

warm: every version of the files read twice -- each in a DuckDB of its own (cold: built from its base), then all
of them in order in one DuckDB (warm: a log version whose path holds a log backup before its own built over that
version's redo stage, spec 090 C2b) -- with recovery := true: each version's tables and their statuses, and each
recovered table's rows (their count and the sum of their hashes), the same both ways, and every such log version
built over a stage in the warm read (its DEBUG log, version by version; the path's log backups counted by their
backup sets, a striped one's families one), but one whose own log backup carries pages (a minimally logged
operation's extents), which may be built from its base, and one whose own log backup came with a data file under the id
of an earlier one of its path (spec 101 E16), which is. compare_rows.py compares the cold read with RESTORE. Exits 1
on any difference or failure.
"""
import argparse
import datetime
import json
import os
import re
import struct
import subprocess
import sys


def sql_string(s):
    return "'" + s.replace("'", "''") + "'"


def run(binary, statements, logged=False):
    """The JSON rows of each statement, in order, from one DuckDB; (True, [rows, ...]) or (False, the error). No log
    on the console (a WARNING would be printed into the JSON); `logged`: DEBUG logs kept in memory (duckdb_logs)."""
    preamble = "SET memory_limit = '4GB';\n" + (
        "SET logging_storage = 'memory';\nCALL enable_logging(level := 'debug');\n" if logged
        else "SET enable_logging = false;\n")
    script = (".output /dev/null\n" + preamble + ".output\n.mode json\n"
              + "".join(s.rstrip().rstrip(";") + ";\n" for s in statements))
    out = subprocess.run([binary, "-no-agent", "-bail"], input=script, capture_output=True, text=True)
    if out.returncode != 0:
        return False, (out.stderr + out.stdout).strip()[-2000:]
    results, text, at = [], out.stdout, 0
    decoder = json.JSONDecoder()
    while True:
        while at < len(text) and text[at].isspace():
            at += 1
        if at >= len(text):
            break
        try:
            value, at = decoder.raw_decode(text, at)
        except json.JSONDecodeError as e:
            return False, f"not JSON ({e}): {text[at:at + 300]!r}"
        results.append(value)
    if len(results) != len(statements):
        return False, f"{len(results)} results for {len(statements)} statements: {text[:300]!r}"
    return True, results


def read_sets(directory):
    """sets.txt (name|file,file) and positions.txt (name|n): {name: (files, position)}."""
    positions = {}
    path = os.path.join(directory, "positions.txt")
    if os.path.exists(path):
        with open(path) as f:
            for line in f:
                if "|" in line:
                    name, n = line.strip().split("|", 1)
                    positions[name] = int(n)
    sets = {}
    with open(os.path.join(directory, "sets.txt")) as f:
        for line in f:
            if "|" in line:
                name, files = line.strip().split("|", 1)
                sets[name] = ([x for x in files.split(",") if x], positions.get(name, 1))
    return sets


def history(args):
    """The versions of the members' files (mssql_backup_snapshots), each with its path as [(set, kind), ...]."""
    sets = read_sets(args.dir)
    members = [m for m in args.members.split(",") if m]
    missing = [m for m in members if m not in sets]
    if missing:
        sys.exit(f"compare_chain: {', '.join(missing)} not in {args.dir}/sets.txt")
    files = []
    for m in members:
        for f in sets[m][0]:
            p = os.path.join(args.dir, f)
            if p not in files:
                files.append(p)
    # A file and a position name one member (a file of several sets holds several).
    by_file = {}
    for m in members:
        for f in sets[m][0]:
            by_file[(os.path.basename(f), sets[m][1])] = m
    listing = "[" + ", ".join(sql_string(f) for f in files) + "]"
    ok, results = run(args.duckdb, [
        "SELECT snapshot_id, backup_type, full_files, full_position, diff_files, diff_position, log_files, "
        f"log_positions, last_lsn::VARCHAR AS last_lsn FROM mssql_backup_snapshots({listing}) "
        "ORDER BY snapshot_id"])
    if not ok:
        sys.exit(f"compare_chain: mssql_backup_snapshots failed:\n{results}")
    versions = results[0] if results else []
    if len(versions) != len(members):
        sys.exit(f"compare_chain: the history of {len(members)} sets has {len(versions)} versions: "
                 + ", ".join(f"{v['snapshot_id']} {v['backup_type']}" for v in versions))

    def member_of(f, position):
        m = by_file.get((os.path.basename(f), position))
        if m is None:
            sys.exit(f"compare_chain: {f} (position {position}) is in a path, and of no member")
        return m

    for v in versions:
        path = [(member_of(f, v["full_position"]), "full") for f in v["full_files"] or []]
        path += [(member_of(f, v["diff_position"]), "diff") for f in v["diff_files"] or []]
        for f, position in zip(v["log_files"] or [], v["log_positions"] or []):
            path.append((member_of(f, position), "log"))
        ordered = []
        for step in path:	# a striped backup's families are one set
            if step not in ordered:
                ordered.append(step)
        v["path"] = ordered
    return sets, versions


def path_text(v):
    return ",".join(m + ":" + kind for m, kind in v["path"])


def paths(args):
    for v in history(args)[1]:
        print(f"{v['snapshot_id']}|{v['backup_type']}|{path_text(v)}")
    return 0


# A datetime as the log's records hold it: 1/300 s of the day and days since 1900 (BEGIN_XACT @40, COMMIT_XACT and
# ABORT_XACT @24), counted here in 1/300 s since 1900.
DAY = 300 * 86400
EPOCH = datetime.datetime(1900, 1, 1)
TIME_AT = {"LOP_BEGIN_XACT": 40, "LOP_COMMIT_XACT": 24, "LOP_ABORT_XACT": 24}


def tick_text(tick):
    """The time as a datetime prints: its milliseconds rounded (.000, .003, .007)."""
    seconds, thirds = divmod(tick, 300)
    t = EPOCH + datetime.timedelta(seconds=seconds, milliseconds=(thirds * 10 + 1) // 3)
    return t.strftime("%Y-%m-%d %H:%M:%S.") + f"{t.microsecond // 1000:03d}"


def times(args):
    sets, versions = history(args)
    last_lsn = {}  # a data backup's set -> its LastLSN
    for v in versions:
        if v["backup_type"] != "log":
            last_lsn[v["path"][-1][0]] = int(v["last_lsn"])
    held = []  # per log version with any: (version, its commits' times)
    names = {}  # transaction id -> its name, from the log backups read so far: one open across them commits in a later
    for v in (v for v in versions if v["backup_type"] == "log"):
        files, position = sets[v["path"][-1][0]]
        listed = "[" + ", ".join(sql_string(os.path.join(args.dir, f)) for f in files) + "]"
        ok, rows = run(args.duckdb, [
            "SELECT operation AS op, lsn::VARCHAR AS lsn, hex(record) AS record, transaction_id AS id, name FROM "
            f"mssql_backup_transaction_records({listed}, position := {position}) LEFT JOIN (SELECT transaction_id, any_value(name) AS name FROM "
            f"mssql_backup_transactions({listed}, position := {position}) GROUP BY ALL) USING (transaction_id) "
            "WHERE operation IN ('LOP_BEGIN_XACT', 'LOP_COMMIT_XACT', 'LOP_ABORT_XACT') ORDER BY lsn"])
        if not ok:
            sys.exit(f"compare_chain: the transactions of {v['path'][-1][0]}:\n{rows}")
        base = max(last_lsn[m] for m, kind in v["path"] if kind != "log")
        ends, past, commits = [], [], set()  # every begin and end, those past the data backup, the users' commits
        for r in rows[0]:
            ticks, days = struct.unpack_from("<Ii", bytes.fromhex(r["record"]), TIME_AT[r["op"]])
            ends.append(days * DAY + ticks)
            if int(r["lsn"]) > base:
                past.append(ends[-1])
            # The server's own transactions are named in camel case (SplitPage, Backup:CommitLogArchivePoint).
            if r["name"]:
                names[r["id"]] = r["name"]
            name = names.get(r["id"])
            if r["op"] == "LOP_COMMIT_XACT" and int(r["lsn"]) > base and name and not re.match(r"[A-Z]+[a-z]", name):
                commits.add(ends[-1])
        commits = sorted(t for t in commits if t - 1 >= min(past) and t + 1 <= max(ends))
        if commits:
            held.append((v, commits))
    if not held:
        sys.exit(f"compare_chain: no time to compare in the log backups of {args.members}")
    print(f"compare_chain: {sum(len(c) for _, c in held)} commits in {len(held)} log backups to take {args.count} times "
          "from", file=sys.stderr)
    if len(held) > args.count:	# fewer times than log backups: from log backups spread over the history
        held = [held[(2 * i + 1) * len(held) // (2 * args.count)] for i in range(args.count)]
    # The log backups in turn, a time from each that has one left; each one's times spread over its commits.
    share = [0] * len(held)
    while sum(share) < args.count and any(n < len(c) for n, (_, c) in zip(share, held)):
        for i, (_, commits) in enumerate(held):
            if sum(share) < args.count and share[i] < len(commits):
                share[i] += 1
    picked = [(v, commits[(2 * i + 1) * len(commits) // (2 * n)]) for (v, commits), n in zip(held, share) for i in range(n)]
    # Fewer commits than times (chain_fulls on a fast server: 2): the same ones again, a tick before and a tick after.
    every = [(v, t) for v, commits in held for t in commits]
    picked += (every * 2)[:args.count - len(picked)]
    printed = set()
    for i, (v, t) in enumerate(picked):
        offset = (0, -1, 1)[i % 3]
        # Two commits a tick apart give one time twice (t and t + 1 - 1): another commit of the log backup at the same
        # offset then, one not picked before one that is, else another offset. None left: fewer times are printed, which
        # compare_rows.sh counts.
        taken = {c for w, c in picked if w is v and c != t}
        others = sorted(next(c for w, c in held if w is v), key=lambda c: (c in taken, abs(c - t)))
        at = next((c + o for o in (offset, 0, -1, 1) for c in others if c + o not in printed), None)
        if at is not None:
            printed.add(at)
            print(f"{tick_text(at)}|{v['snapshot_id']}|{path_text(v)}")
    return 0


def digests_of(binary, listing, tables_of, versions):
    """The statements of the versions' tables' digests, in order."""
    statements = []
    for k in versions:
        for schema, table in tables_of[k]:
            scan = (f"mssql_backup_scan({listing}, {sql_string(schema)}, {sql_string(table)}, version := {k}, "
                    "recovery := true, fuzzy := 'error')")
            statements.append(f"SELECT {k} AS version, {sql_string(schema)} AS s, {sql_string(table)} AS t, "
                              f"count(*) AS n, sum(hash(_row))::VARCHAR AS h FROM {scan} _row")
    return statements


def listing_of(listing, k):
    """Version k's user tables, whether the scan reads them, and their status under recovery."""
    return (f"SELECT {k} AS version, schema_name, table_name, decodable, fuzzy_status FROM mssql_backup_tables("
            f"{listing}, version := {k}, recovery := true) WHERE type = 'U' AND NOT is_ms_shipped "
            "ORDER BY schema_name, table_name")


def warm(args):
    files = [f for f in args.files.split(",") if f]
    listing = "[" + ", ".join(sql_string(f) for f in files) + "]"
    versions = list(range(1, args.versions + 1))
    failures = []
    # Cold: each version listed and its recovered tables' rows read in a DuckDB of its own (built from its base).
    cold_tables, cold, tables_of = {}, {}, {}
    for k in versions:
        ok, listed = run(args.duckdb, [listing_of(listing, k)])
        if not ok:
            sys.exit(f"compare_chain: version {k}'s tables, cold:\n{listed}")
        cold_tables[k] = [(t["schema_name"], t["table_name"], t["decodable"], t["fuzzy_status"]) for t in listed[0]]
        # The tables recovery recovers (one named unrecoverable is compare_rows.py's --unrecoverable).
        tables_of[k] = [(s_, t_) for s_, t_, d, f in cold_tables[k] if d and f == "recovered"]
        ok, rows = run(args.duckdb, digests_of(args.duckdb, listing, tables_of, [k]))
        if not ok:
            sys.exit(f"compare_chain: version {k}, cold:\n{rows}")
        for r in (r[0] for r in rows):
            cold[(r["version"], r["s"], r["t"])] = (r["n"], r["h"])
    # Warm: every version in order in one DuckDB -- listed (pass 1 built there), then its tables' rows. The log versions
    # whose path holds a log backup before their own -- two log backups or more by their backup sets (a striped one's
    # families are one) -- are built over that one's stage, but one whose own log backup carries pages: each such
    # version's log backup named by the DEBUG log (review of #830: a total would let a version built twice hide one
    # built from its base).
    ok, paths = run(args.duckdb, ["SELECT snapshot_id, full_files, full_position, diff_files, diff_position, "
                                  f"log_files, log_positions FROM mssql_backup_snapshots({listing}) "
                                  "ORDER BY snapshot_id"])
    if not ok:
        sys.exit(f"compare_chain: the versions' paths:\n{paths}")
    # Each version's log steps as backup sets: a striped log backup's families side by side at one position, read
    # whole (one family alone does not read); a file of several sets by its positions. Each set's GUID, and whether it
    # holds a minimally logged operation (SET_BITS in the bulk-changed map): such a log backup carries its extents and
    # their interval's allocation pages, which a stage below it read as they were -- its version may be built from its
    # base or a lower stage (OpenedBackup's carried-pages rule, review of #820), so it is not expected over the one
    # before it (097's c12, 2026-12-20).
    known = {}  # (files, position) -> (guid, carrying)
    data_files = {}  # (files, position) -> {file id: the file's unique id}

    def files_of(files, position):
        """The data files a backup set lists."""
        key = (tuple(files), position)
        if key not in data_files:
            listed = "[" + ", ".join(sql_string(f) for f in files) + "]"
            ok, rows = run(args.duckdb, [
                "SELECT f.file_id AS id, f.unique_id::VARCHAR AS u FROM (SELECT unnest(files) AS f FROM "
                f"mssql_backup_info({listed}, position := {position})) WHERE f.\"type\" = 'data'"])
            if not ok:
                sys.exit(f"compare_chain: the files of {files[0]}:\n{rows}")
            data_files[key] = {r["id"]: r["u"] for r in rows[0]}
        return data_files[key]

    def reuses_an_id(v):
        """Whether the version's own log backup came with a data file under the id of an earlier one of its path, which
        starts at its differential when it has one: its recovery then starts from the base
        (OpenedBackup::ReusedFileIdAt, spec 101 E16)."""
        base = "diff" if v["diff_files"] else "full"
        steps = [files_of(v[base + "_files"], v[base + "_position"])]
        steps += [files_of(files, position) for _, _, files, position in sets_of(v)]
        return any(steps[-2].get(i) != u and any(i in s for s in steps[:-1]) for i, u in steps[-1].items())

    def set_of(files, position):
        key = (tuple(files), position)
        if key not in known:
            listed = "[" + ", ".join(sql_string(f) for f in files) + "]"
            ok, rows = run(args.duckdb, [
                f"SELECT backup_set_guid::VARCHAR AS g FROM mssql_backup_info({listed}, position := {position})",
                f"SELECT count(*) AS n FROM mssql_backup_transaction_records({listed}, position := {position}) "
                "WHERE operation = 'LOP_SET_BITS' AND context = 'LCX_ML_MAP'"])
            known[key] = (rows[0][0]["g"], rows[1][0]["n"] > 0) if ok and rows[0] else (None, False)
        return known[key]

    def sets_of(v):
        """The version's log steps as (guid, carrying, files, position) in path order, one per backup set."""
        named = list(zip(v["log_files"] or [], v["log_positions"] or []))
        out, i = [], 0
        while i < len(named):
            found = None
            j = i + 1
            while j <= len(named) and named[j - 1][1] == named[i][1]:
                guid, carrying = set_of([f for f, _ in named[i:j]], named[i][1])
                if guid:
                    found = (guid, carrying, [f for f, _ in named[i:j]], named[i][1])
                    break
                j += 1
            if not found:
                sys.exit(f"compare_chain: version {v['snapshot_id']}'s log backup at {named[i][0]} does not read as a "
                         "backup set (no backup_set_guid)")
            out.append(found)
            i = j
        return out

    # A version's own log backup's first family (the name its build logs) -> the versions expected over a stage. By
    # file name: log backups appended to one file at several positions would share it (the message names the file
    # alone); no history of the lane holds such.
    expected = {}
    for v in paths[0]:
        guids = []
        for guid, carrying, files, _ in sets_of(v):
            if not guids or guids[-1][0] != guid:
                guids.append((guid, carrying, files[0]))
        if len(guids) >= 2 and not guids[-1][1] and not reuses_an_id(v):
            name = os.path.basename(guids[-1][2])
            expected[name] = expected.get(name, 0) + 1
    statements = [listing_of(listing, k) for k in versions] + digests_of(args.duckdb, listing, tables_of, versions)
    statements.append("SELECT regexp_extract(message, '\"([^\"]*)\" recovered over the redo stage of', 1) AS f, "
                      "count(*) AS n FROM duckdb_logs WHERE type IS DISTINCT FROM 'QueryLog' "
                      "AND message LIKE '%recovered over the redo stage of%' GROUP BY ALL")
    ok, results = run(args.duckdb, statements, logged=True)
    if not ok:
        sys.exit(f"compare_chain: the versions in order, warm:\n{results}")
    for k, listed in zip(versions, results[:len(versions)]):
        warm_tables = [(t["schema_name"], t["table_name"], t["decodable"], t["fuzzy_status"]) for t in listed]
        if warm_tables != cold_tables[k]:
            failures.append(f"version {k}'s tables: warm {sorted(set(warm_tables) - set(cold_tables[k]))}, cold "
                            f"{sorted(set(cold_tables[k]) - set(warm_tables))}")
    for r in (r[0] for r in results[len(versions):-1]):
        key = (r["version"], r["s"], r["t"])
        if cold.get(key) != (r["n"], r["h"]):
            failures.append(f"version {key[0]} {key[1]}.{key[2]}: warm {r['n']} rows, cold "
                            f"{cold.get(key, ('none',))[0]} rows, or other rows")
    built = {}
    for r in results[-1]:
        built[os.path.basename(r["f"])] = built.get(os.path.basename(r["f"]), 0) + r["n"]
    for name, n in sorted(expected.items()):
        if built.get(name, 0) < n:
            failures.append(f"the version over {name} was not built over a redo stage in the warm read "
                            f"({built.get(name, 0)} of {n})")
    resumed = sum(min(built.get(name, 0), n) for name, n in expected.items())
    over_stage = sum(expected.values())
    tables = sum(len(t) for t in tables_of.values())
    for f in failures:
        print(f"  DIFF {f}")
    print(f"  warm: {len(versions)} versions, {tables} tables, {resumed} built over a stage (of {over_stage}), "
          f"{len(failures)} differences from the cold read")
    return 1 if failures or tables == 0 else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("paths")
    t = sub.add_parser("times")
    for q in (p, t):
        q.add_argument("--duckdb", required=True)
        q.add_argument("--dir", required=True, help="generate.sh's OUT: sets.txt, positions.txt, the files")
        q.add_argument("--members", required=True, help="the history's sets, comma-separated (chains.txt)")
    t.add_argument("--count", type=int, required=True)
    w = sub.add_parser("warm")
    w.add_argument("--duckdb", required=True)
    w.add_argument("--versions", type=int, required=True)
    w.add_argument("files", help="every file of the history, comma-separated")
    args = parser.parse_args()
    return {"paths": paths, "times": times, "warm": warm}[args.command](args)


if __name__ == "__main__":
    sys.exit(main())
