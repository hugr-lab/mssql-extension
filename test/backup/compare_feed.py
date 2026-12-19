"""Spec 089 PR 1a / 1c: the change feed's check on one version's chain and moves fixtures (test/backup/gen/chain*.sql,
moves*.sql), DuckDB only.

    python3 -I test/backup/compare_feed.py --duckdb build/release/duckdb /tmp/bak/2022

DIR holds generate.sh's output for one version (chain_c00_full.bak and chain_cNN_diff.bak, moves_full.bak, moves_log.trn
and moves_diff.bak among others). Each fixture's backups are attached as one history under recovery -- the chain's data
backups, the moves fixture's with its log backup, which says what the step's TRUNCATEs emptied (review of #823). For
every pair of its data versions, consecutive or not, and every table both states have (a clustered columnstore excluded
until spec 089 PR 1d), the listing taken both ways, with rid_moves := true and without:
- the older recovered state, less the rows the deletions (delete, update_preimage) name by _mssql_rid, plus the
  insertions (insert, update_postimage), equals the newer recovered state, row for row with _mssql_rid (EXCEPT ALL both
  ways);
- every row the deletions name is one of the older state's;
- every move (an update_postimage with _mssql_old_rid) names a preimage of the same values at that rid, one of the older
  state's rows, never its own rid; a cause (_mssql_cause) only on a delete;
- mssql_backup_changed_tables lists every table whose rows changed (spec 089 acceptance 4);
- the moves fixture's rows of rowsets read whole carry their cause, as many as each TRUNCATE and SWITCH OUT took (the
  log tells a truncate whatever the server's allocation did on this version: review of #823).
compare_rows.sh compares each recovered state with RESTORE (its RECOVERY and RECOVERY_OVERLAYS lists), so together the
feed carries RESTORE of the older state to RESTORE of the newer (spec 089 § Testing, acceptance 1). Whether the chain
holds the watermark's case -- T1's updated rows of k on a page written before version 2's CheckpointLSN, which a later
write of the page (ghost cleanup, say) would take away -- is said, not required: the server's timing decides it. Exits 1
on any failure, or when no pair was compared.
"""
import argparse
import glob
import json
import os
import subprocess
import sys

# Each fixture: its files' prefix, the files of its history (the chain's logs are spec 090's chain mode, read apart), a
# table every version has (an empty or short list would pass with nothing compared; review of #811), and the rid_moves
# values checked.
FIXTURES = (
    ("chain", "chain_*.bak", "k", ("false", "true")),
    ("moves", "moves_*.[bt][ar]?", "h_rebuild", ("false", "true")),
)

# The moves fixture's rows deleted for a cause between its first and last data versions, by table, and none in any other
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


def check_fixture(binary, directory, prefix, files, anchor, modes, failures):
    """The fixture's pairs into `failures`; the number compared, or None when the directory has no such fixture."""
    if not glob.glob(os.path.join(directory, prefix + "_*.bak")):
        return None
    session = Session(binary, directory, files)
    # Its data versions: a log version is no bound of a listing until spec 090's C3.
    ok, versions = session.query("SELECT snapshot_id AS v FROM ch.snapshots() WHERE backup_type <> 'log' ORDER BY 1")
    if not ok:
        failures.append(f"{prefix}: the versions: {versions}")
        return 0
    versions = [int(r["v"]) for r in versions]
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
            ok, listed = session.query(
                f"SELECT name FROM mssql_backup_changed_tables('ch', start_version := {a}, end_version := {b}) "
                "WHERE row_changes")
            if not ok:
                failures.append(f"{prefix} {a}-{b}: changed_tables: {listed.splitlines()[0] if listed else 'failed'}")
                continue
            listed = {r["name"] for r in listed}
            pairs += 1
            for t in tables:
                for rid_moves in modes:
                    ok, r = session.query(feed_check(t, a, b, rid_moves))
                    what = f"{prefix} {a}-{b} {t}" + (" (rid_moves)" if rid_moves == "true" else "")
                    if not ok:
                        failures.append(f"{what}: {r.splitlines()[0] if r else 'failed'}")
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
        ok, guard = session.query(
            "SELECT (SELECT max(_mssql_page_lsn) FROM mssql_backup_scan('ch', 'dbo', 'k', version := 3) WHERE id <= 10) "
            "< (SELECT checkpoint_lsn FROM ch.snapshots() WHERE snapshot_id = 2) AS held")
        if ok and guard and guard[0]["held"] is not True:
            print("compare_feed: WARNING: k's rows T1 updated lie, in version 3, on a page written again after version "
                  "2's checkpoint: the older state's watermark is not exercised on this version's fixture")
    return pairs


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("dir")
    args = parser.parse_args()
    failures = []
    pairs = 0
    for prefix, files, anchor, modes in FIXTURES:
        compared = check_fixture(args.duckdb, args.dir, prefix, files, anchor, modes, failures)
        if compared is None:
            # Both are run by default on every version: a fixture missing is a generator that did not run it.
            failures.append(f"{prefix}: no fixture in {args.dir} ({prefix}_*.bak)")
            continue
        if compared == 0:
            failures.append(f"{prefix}: no pair compared")
        pairs += compared
    for f in failures:
        print(f"  FAIL {f}")
    print(f"compare_feed: {pairs} pairs, {len(failures)} failures ({args.dir})")
    return 1 if failures or pairs == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
