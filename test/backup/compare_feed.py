"""Spec 089 PR 1a / 1c, spec 090 C3: the change feed's check on one version's chain, chain_fulls, bulk_logged and moves
fixtures (test/backup/gen/chain*.sql, bulk_logged.sql, moves*.sql), DuckDB only.

    python3 -I test/backup/compare_feed.py --duckdb build/release/duckdb /tmp/bak/2022

DIR holds generate.sh's output for one version (chain_c00_full.bak, chain_cNN_diff.bak and chain_cNN_log.trn, chain_fulls'
cf_*, bulk_logged's bl_*, moves_full.bak, moves_log.trn and moves_diff.bak among others). Each fixture's backups, its log
backups among them, are attached as one history under recovery -- so its log versions are versions too (spec 090 C3),
and the moves fixture's log backup says what the step's TRUNCATEs emptied (review of #823). For every pair of its
versions, consecutive or not, and every table both states have (a clustered columnstore excluded until spec 089 PR 1d),
the listing taken both ways, with rid_moves := true and without:
- the older recovered state, less the rows the deletions (delete, update_preimage) name by _mssql_rid, plus the
  insertions (insert, update_postimage), equals the newer recovered state, row for row with _mssql_rid (EXCEPT ALL both
  ways);
- every row the deletions name is one of the older state's;
- every move (an update_postimage with _mssql_old_rid) names a preimage of the same values at that rid, one of the older
  state's rows, never its own rid; a cause (_mssql_cause) only on a delete;
- mssql_backup_changed_tables lists every table whose rows changed (spec 089 acceptance 4);
- the moves fixture's rows of rowsets read whole carry their cause, as many as each TRUNCATE and SWITCH OUT took (the
  log tells a truncate whatever the server's allocation did on this version: review of #823).
compare_rows.sh compares each recovered state with RESTORE (its RECOVERY and RECOVERY_OVERLAYS lists; a log version
along its path in RECOVERY_CHAIN, spec 090 C4a), so together the feed carries RESTORE of the older state to RESTORE of the newer (spec 089 § Testing, acceptance 1). Whether the chain
holds the watermark's case -- T1's updated rows of k on a page written before c03's differential's CheckpointLSN, which a
later write of the page (ghost cleanup, say) would take away -- is said, not required: the server's timing decides it.
chain_fulls (spec 090 C3): a log chain across two fulls, a transaction open across the second; its steps across the fulls
read the pages they wrote from the log backups between them. Exits 1 on any failure, or when no pair was compared.
"""
import argparse
import glob
import json
import os
import subprocess
import sys

# Each fixture: its name, its first full (required: every one is run by default on every version, so a fixture missing
# is a generator that did not run it), the files of its history, a table every version has (an empty or short list
# would pass with nothing compared; review of #811), the rid_moves values checked, and the fewest versions it attaches
# with (a fixture whose log versions stopped reading attaches with its data versions alone and still compares pairs:
# review of C3).
FIXTURES = (
    ("chain", "chain_c00_full.bak", "chain_c*.[bt][ar][kn]", "k", ("false", "true"), 21),
    ("chain_fulls", "cf_full1.bak", "cf_*.[bt][ar][kn]", "k", ("false", "true"), 7),
    ("bulk_logged", "bl_full.bak", "bl_*.[bt][ar][kn]", "base", ("false", "true"), 4),
    ("moves", "moves_full.bak", "moves_*.[bt][ar][kn]", "h_rebuild", ("false", "true"), 3),
)

# The moves fixture's rows deleted for a cause between its first and last versions, by table, and none in any other
# table of the newer state (moves_changes.sql:
# p_part's partition 2 truncated, then merged away, 3 switched out; p_str's first partition, t_big -- past 128 extents,
# a deferred drop --, t_nu, t_trunc -- its reload maybe on the page it freed -- and t_trunc_ck truncated).
MOVES_CAUSES = {
    ("p_part", "switch_out"): 100,
    ("p_part", "truncate"): 100,
    ("p_str", "truncate"): 9,
    ("t_big", "truncate"): 1200,
    ("t_nu", "truncate"): 40,
    ("t_trunc", "truncate"): 10,
    ("t_trunc_ck", "truncate"): 10,
}


def sql_string(s):
    return "'" + s.replace("'", "''") + "'"


class Session:
    def __init__(self, binary, directory, files):
        self.binary = binary
        self.preamble = (".output /dev/null\n"
                         "SET enable_logging = false;\n"
                         "SET memory_limit = '4GB';\n"
                         f"ATTACH {sql_string(os.path.join(directory, files))} AS ch "
                         "(TYPE mssql_backup, history true, recovery true);\n"
                         ".output\n")

    def query(self, statement):
        """(True, rows) or (False, the error)."""
        script = self.preamble + ".mode json\n" + statement.rstrip().rstrip(";") + ";\n"
        run = subprocess.run([self.binary, "-unsigned", "-no-agent", "-bail"], input=script, capture_output=True,
                             text=True)
        if run.returncode != 0:
            return False, (run.stderr + run.stdout).strip()
        out = run.stdout.strip()
        try:
            return True, (json.loads(out) if out else [])
        except json.JSONDecodeError as e:
            return False, f"not JSON ({e}): {out[:300]!r}"

    def query_many(self, statements):
        """Several statements in one process (one ATTACH, its recovered states cached between them): (True, the rows
        of each, by its index) or (False, the error). Each statement's rows carry its index as their first column, _q."""
        script = self.preamble + ".mode jsonlines\n" + "".join(
            f"SELECT {i} AS _q, * FROM ({s.rstrip().rstrip(';')});\n" for i, s in enumerate(statements))
        run = subprocess.run([self.binary, "-unsigned", "-no-agent", "-bail"], input=script, capture_output=True,
                             text=True)
        if run.returncode != 0:
            return False, (run.stderr + run.stdout).strip()
        rows = [[] for _ in statements]
        try:
            for line in run.stdout.splitlines():
                if line.strip():
                    r = json.loads(line)
                    rows[int(r.pop("_q"))].append(r)
        except (json.JSONDecodeError, KeyError, ValueError, IndexError) as e:
            return False, f"not JSON lines ({e}): {run.stdout[:300]!r}"
        return True, rows


def feed_check(table, a, b, rid_moves):
    """The check of one table over one pair, as test/sql/backup/mssql_backup_chain_feed.test's and
    mssql_backup_moves.test's macros."""
    t = sql_string(table)
    meta = "change_type, _mssql_old_rid, _mssql_cause"
    return (f"WITH p AS (SELECT *, _mssql_rid FROM mssql_backup_scan('ch', 'dbo', {t}, version := {a})), "
            f"q AS (SELECT *, _mssql_rid FROM mssql_backup_scan('ch', 'dbo', {t}, version := {b})), "
            f"c AS (FROM mssql_backup_table_changes('ch', 'dbo', {t}, start_version := {a}, end_version := {b}, "
            f"rid_moves := {rid_moves})), "
            f"del AS (SELECT * EXCLUDE ({meta}) FROM c WHERE change_type IN ('delete', 'update_preimage')), "
            f"ins AS (SELECT * EXCLUDE ({meta}) FROM c WHERE change_type IN ('insert', 'update_postimage')), "
            "applied AS (SELECT * FROM p WHERE _mssql_rid NOT IN (SELECT _mssql_rid FROM del) "
            "UNION ALL SELECT * FROM ins), "
            "post AS (SELECT * EXCLUDE (change_type, _mssql_rid, _mssql_cause) FROM c WHERE _mssql_old_rid IS NOT NULL), "
            "pre AS (SELECT * EXCLUDE (change_type, _mssql_old_rid, _mssql_cause) FROM c "
            "WHERE change_type = 'update_preimage' AND _mssql_rid IN (SELECT _mssql_old_rid FROM c)) "
            "SELECT (SELECT count(*) FROM del) AS deleted, (SELECT count(*) FROM ins) AS inserted, "
            "(SELECT count(*) FROM post) AS moves, "
            "(SELECT count(*) FROM (FROM del EXCEPT ALL FROM p)) AS stray, "
            "(SELECT count(*) FROM (FROM applied EXCEPT ALL FROM q)) + "
            "(SELECT count(*) FROM (FROM q EXCEPT ALL FROM applied)) AS differ, "
            "(SELECT count(*) FROM (FROM post EXCEPT ALL FROM pre)) + (SELECT count(*) FROM (FROM pre EXCEPT ALL FROM post)) "
            "+ (SELECT count(*) FROM c WHERE _mssql_old_rid = _mssql_rid OR (_mssql_old_rid IS NOT NULL AND "
            "(change_type <> 'update_postimage' OR _mssql_old_rid NOT IN (SELECT _mssql_rid FROM p)))) AS bad_moves, "
            "(SELECT count(*) FROM c WHERE _mssql_cause IS NOT NULL AND change_type <> 'delete') AS bad_causes")


def check_fixture(binary, directory, prefix, files, anchor, modes, fewest, failures):
    """The fixture's pairs into `failures`; the number compared."""
    session = Session(binary, directory, files)
    # Every version, its log versions too (spec 090 C3).
    ok, versions = session.query("SELECT snapshot_id AS v FROM ch.snapshots() ORDER BY 1")
    if not ok:
        failures.append(f"{prefix}: the versions: {versions}")
        return 0
    versions = [int(r["v"]) for r in versions]
    if len(versions) < fewest:
        failures.append(f"{prefix}: {len(versions)} versions, fewer than its {fewest}")
    pairs = 0
    for i, a in enumerate(versions):
        for b in versions[i + 1:]:
            ok, rows = session.query(
                "SELECT a.table_name AS t FROM mssql_backup_tables('ch', version := " + str(a) + ") a "
                "JOIN mssql_backup_tables('ch', version := " + str(b) + ") b USING (schema_name, table_name) "
                "WHERE a.type = 'U' AND a.schema_name = 'dbo' AND a.shape <> 'columnstore' AND "
                "b.shape <> 'columnstore' ORDER BY 1")
            if not ok:
                failures.append(f"{prefix} {a}-{b}: the tables: {rows.splitlines()[0] if rows else 'failed'}")
                continue
            tables = [r["t"] for r in rows]
            if anchor not in tables:
                failures.append(f"{prefix} {a}-{b}: the tables both states have do not include dbo.{anchor}: {tables}")
                continue
            # The pair's listing and every table's check, both ways, in one process (review of C3: a process each
            # recovered both states again, some 3,000 of them over the four fixtures); the batch failing is a failure,
            # and each runs again on its own, to name the one that fails.
            listing = (f"SELECT name FROM mssql_backup_changed_tables('ch', start_version := {a}, end_version := {b}) "
                       "WHERE row_changes")
            checks = [(t, rid_moves) for t in tables for rid_moves in modes]
            ok, results = session.query_many([listing] + [feed_check(t, a, b, m) for t, m in checks])
            if not ok:
                # A failure of its own whatever the checks alone give (one process holding the states between them).
                failures.append(f"{prefix} {a}-{b}: the pair's checks in one process: "
                                f"{results.splitlines()[0] if results else 'failed'}")
                results = None
                ok, listed = session.query(listing)
            else:
                listed = results[0]
            if not ok:
                failures.append(f"{prefix} {a}-{b}: changed_tables: {listed.splitlines()[0] if listed else 'failed'}")
                continue
            listed = {r["name"] for r in listed}
            pairs += 1
            for i, (t, rid_moves) in enumerate(checks):
                what = f"{prefix} {a}-{b} {t}" + (" (rid_moves)" if rid_moves == "true" else "")
                if results is not None:
                    ok, r = True, results[i + 1]
                else:
                    ok, r = session.query(feed_check(t, a, b, rid_moves))
                if not ok:
                    failures.append(f"{what}: {r.splitlines()[0] if r else 'failed'}")
                    continue
                if len(r) != 1:
                    failures.append(f"{what}: {len(r)} rows")
                    continue
                r = r[0]
                note = f"{what}: {r['deleted']} deleted, {r['inserted']} inserted, {r['moves']} moved"
                if int(r["stray"]) or int(r["differ"]) or int(r["bad_moves"]) or int(r["bad_causes"]):
                    failures.append(f"{note}; {r['stray']} deleted rows not in the older state, {r['differ']} rows "
                                    f"differ after the changes are applied, {r['bad_moves']} moves and "
                                    f"{r['bad_causes']} causes wrong")
                elif (int(r["deleted"]) or int(r["inserted"])) and t not in listed:
                    failures.append(f"{note}, and mssql_backup_changed_tables does not list it")
                else:
                    print(f"  ok   {note}")
    if prefix == "moves" and len(versions) >= 2:
        a, b = versions[0], versions[-1]
        counted = {}
        # Every table of the newer state, so a cause where none is due (a REBUILD, a MERGE read as a TRUNCATE on some
        # version) fails too (second review of #823).
        ok, rows = session.query(
            f"SELECT table_name AS t FROM mssql_backup_tables('ch', version := {b}) WHERE type = 'U' AND "
            "schema_name = 'dbo' AND shape <> 'columnstore' ORDER BY 1")
        every = [r["t"] for r in rows] if ok else []
        if not ok or "h_rebuild" not in every:
            failures.append(f"moves {a}-{b}: the newer state's tables: {every if ok else rows}")
        for table in every:
            ok, rows = session.query(
                f"SELECT _mssql_cause AS cause, count(*) AS n FROM mssql_backup_table_deletions('ch', 'dbo', "
                f"{sql_string(table)}, start_version := {a}, end_version := {b}) WHERE _mssql_cause IS NOT NULL "
                "GROUP BY ALL")
            if not ok:
                failures.append(f"moves {a}-{b} {table}: the causes: {rows.splitlines()[0] if rows else 'failed'}")
                continue
            for r in rows:
                counted[(table, r["cause"])] = int(r["n"])
        if counted != MOVES_CAUSES:
            failures.append(f"moves {a}-{b}: the rows deleted for a cause are {sorted(counted.items())}, expected "
                            f"{sorted(MOVES_CAUSES.items())}")
        else:
            print(f"  ok   moves {a}-{b}: causes " + ", ".join(f"{t} {c} {n}" for (t, c), n in sorted(counted.items())))
    if prefix == "chain":
        # c06's differential (version 9) and c03's (version 5) of the history with its log versions.
        ok, guard = session.query(
            "SELECT (SELECT max(_mssql_page_lsn) FROM mssql_backup_scan('ch', 'dbo', 'k', version := 9) WHERE id <= 10) "
            "< (SELECT checkpoint_lsn FROM ch.snapshots() WHERE snapshot_id = 5) AS held")
        if ok and guard and guard[0]["held"] is not True:
            print("compare_feed: WARNING: k's rows T1 updated lie, in c06's differential, on a page written again after "
                  "c03's checkpoint: the older state's watermark is not exercised on this version's fixture")
    print(f"compare_feed: {prefix}: {pairs} pairs of {len(versions)} versions")
    return pairs


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("dir")
    args = parser.parse_args()
    failures = []
    pairs = 0
    for prefix, first, files, anchor, modes, fewest in FIXTURES:
        if not glob.glob(os.path.join(args.dir, first)):
            failures.append(f"{prefix}: no fixture in {args.dir} ({first})")
            continue
        compared = check_fixture(args.duckdb, args.dir, prefix, files, anchor, modes, fewest, failures)
        if compared == 0:
            failures.append(f"{prefix}: no pair compared")
        pairs += compared
    for f in failures:
        print(f"  FAIL {f}")
    print(f"compare_feed: {pairs} pairs, {len(failures)} failures ({args.dir})")
    return 1 if failures or pairs == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
