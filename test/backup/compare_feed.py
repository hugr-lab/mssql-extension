"""Spec 089 PR 1a: the change feed's check on one version's chain fixture (test/backup/gen/chain*.sql), DuckDB only.

    python3 -I test/backup/compare_feed.py --duckdb build/release/duckdb /tmp/bak/2022

DIR holds generate.sh's output for one version (chain_c00_full.bak and chain_cNN_diff.bak among others). The chain's
data versions are attached as one history under recovery. For every pair of them, consecutive or not, and every table
both states have (a clustered columnstore excluded until spec 089 PR 1d):
- the older recovered state, less the rows mssql_backup_table_deletions names by _mssql_rid, plus
  mssql_backup_table_insertions, equals the newer recovered state, row for row with _mssql_rid (EXCEPT ALL both ways);
- every row the deletions name is one of the older state's;
- mssql_backup_changed_tables lists every table whose rows changed (spec 089 acceptance 4).
compare_rows.sh compares each recovered state with RESTORE (its RECOVERY and RECOVERY_OVERLAYS lists), so together the
feed carries RESTORE of the older state to RESTORE of the newer (spec 089 § Testing, acceptance 1). Whether the
fixture holds the watermark's case -- T1's updated rows of k on a page written before version 2's CheckpointLSN, which
a later write of the page (ghost cleanup, say) would take away -- is said, not required: the server's timing decides it.
Exits 1 on any failure, or when no pair was compared.
"""
import argparse
import glob
import json
import os
import subprocess
import sys


def sql_string(s):
    return "'" + s.replace("'", "''") + "'"


class Session:
    def __init__(self, binary, directory):
        self.binary = binary
        self.preamble = (".output /dev/null\n"
                         "SET enable_logging = false;\n"
                         "SET memory_limit = '4GB';\n"
                         f"ATTACH {sql_string(os.path.join(directory, 'chain_*.bak'))} AS ch "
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


def feed_check(table, a, b):
    """The check of one table over one pair, as test/sql/backup/mssql_backup_chain_feed.test's macro."""
    t = sql_string(table)
    return (f"WITH p AS (SELECT *, _mssql_rid FROM mssql_backup_scan('ch', 'dbo', {t}, version := {a})), "
            f"q AS (SELECT *, _mssql_rid FROM mssql_backup_scan('ch', 'dbo', {t}, version := {b})), "
            f"del AS (SELECT * EXCLUDE (change_type) FROM mssql_backup_table_deletions('ch', 'dbo', {t}, "
            f"start_version := {a}, end_version := {b})), "
            f"ins AS (SELECT * EXCLUDE (change_type) FROM mssql_backup_table_insertions('ch', 'dbo', {t}, "
            f"start_version := {a}, end_version := {b})), "
            "applied AS (SELECT * FROM p WHERE _mssql_rid NOT IN (SELECT _mssql_rid FROM del) "
            "UNION ALL SELECT * FROM ins) "
            "SELECT (SELECT count(*) FROM del) AS deleted, (SELECT count(*) FROM ins) AS inserted, "
            "(SELECT count(*) FROM (FROM del EXCEPT ALL FROM p)) AS stray, "
            "(SELECT count(*) FROM (FROM applied EXCEPT ALL FROM q)) + "
            "(SELECT count(*) FROM (FROM q EXCEPT ALL FROM applied)) AS differ")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("dir")
    args = parser.parse_args()
    if not glob.glob(os.path.join(args.dir, "chain_c00_full.bak")):
        print(f"compare_feed: no chain fixture in {args.dir} (chain_c00_full.bak)", file=sys.stderr)
        return 1
    session = Session(args.duckdb, args.dir)
    ok, versions = session.query("SELECT snapshot_id AS v FROM ch.snapshots() ORDER BY 1")
    if not ok:
        print(f"compare_feed: the chain's versions: {versions}", file=sys.stderr)
        return 1
    versions = [int(r["v"]) for r in versions]
    failures = []
    pairs = 0
    for i, a in enumerate(versions):
        for b in versions[i + 1:]:
            ok, rows = session.query(
                "SELECT a.table_name AS t FROM mssql_backup_tables('ch', version := " + str(a) + ") a "
                "JOIN mssql_backup_tables('ch', version := " + str(b) + ") b USING (schema_name, table_name) "
                "WHERE a.type = 'U' AND a.schema_name = 'dbo' AND a.shape <> 'columnstore' AND "
                "b.shape <> 'columnstore' ORDER BY 1")
            if not ok:
                failures.append(f"{a}-{b}: the tables: {rows.splitlines()[0] if rows else 'failed'}")
                continue
            tables = [r["t"] for r in rows]
            if "k" not in tables:
                # The chain has dbo.k at every point: an empty or short list would pass with nothing compared (review
                # of #811).
                failures.append(f"{a}-{b}: the tables both states have do not include dbo.k: {tables}")
                continue
            ok, listed = session.query(
                f"SELECT name FROM mssql_backup_changed_tables('ch', start_version := {a}, end_version := {b}) "
                "WHERE row_changes")
            if not ok:
                failures.append(f"{a}-{b}: changed_tables: {listed.splitlines()[0] if listed else 'failed'}")
                continue
            listed = {r["name"] for r in listed}
            pairs += 1
            for t in tables:
                ok, r = session.query(feed_check(t, a, b))
                if not ok:
                    failures.append(f"{a}-{b} {t}: {r.splitlines()[0] if r else 'failed'}")
                    continue
                r = r[0]
                note = f"{a}-{b} {t}: {r['deleted']} deleted, {r['inserted']} inserted"
                if int(r["stray"]) or int(r["differ"]):
                    failures.append(f"{note}; {r['stray']} deleted rows not in the older state, {r['differ']} rows "
                                    "differ after the changes are applied")
                elif (int(r["deleted"]) or int(r["inserted"])) and t not in listed:
                    failures.append(f"{note}, and mssql_backup_changed_tables does not list it")
                else:
                    print(f"  ok   {note}")
    ok, guard = session.query(
        "SELECT (SELECT max(_mssql_page_lsn) FROM mssql_backup_scan('ch', 'dbo', 'k', version := 3) WHERE id <= 10) "
        "< (SELECT checkpoint_lsn FROM ch.snapshots() WHERE snapshot_id = 2) AS held")
    if ok and guard and guard[0]["held"] is not True:
        print("compare_feed: WARNING: k's rows T1 updated lie, in version 3, on a page written again after version 2's "
              "checkpoint: the older state's watermark is not exercised on this version's fixture")
    for f in failures:
        print(f"  FAIL {f}")
    print(f"compare_feed: {pairs} pairs of {len(versions)} versions, {len(failures)} failures ({args.dir})")
    return 1 if failures or pairs == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
