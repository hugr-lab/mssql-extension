"""Spec 089 PR 1a / 1c, spec 090 C3: the change feed's check on one version's chain, chain_fulls, chain_bulk, bulk_logged and
moves fixtures (test/backup/gen/chain*.sql, bulk_logged.sql, moves*.sql), DuckDB only.

    python3 -I test/backup/compare_feed.py --duckdb build/release/duckdb /tmp/bak/2022

DIR holds generate.sh's output for one version (chain_c00_full.bak, chain_cNN_diff.bak and chain_cNN_log.trn, chain_fulls'
cf_*, bulk_logged's bl_*, moves_full.bak, moves_log.trn and moves_diff.bak among others). Each fixture's backups, its log
backups among them, are attached as one history under recovery -- so its log versions are versions too (spec 090 C3),
and the moves fixture's log backup says what the step's TRUNCATEs emptied (review of #823). For every pair of its
versions, consecutive or not, and every table both states have (a clustered columnstore too, since spec 089 PR 1d),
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
read the pages they wrote from the log backups between them. chain_shapes (spec 090 C4b): a copy-only log backup, a full
in the middle and its differential, a RESTORE starting a new recovery fork -- across which every table reloads, its rows
the newer state's as inserts --, a tail-log backup, a TRUNCATE in a transaction open across two log backups; chain_damaged
(C4b-2): a tail-log backup of a damaged database. For every pair of every fixture also the schema: the tables made,
dropped and renamed and the columns added, dropped, renamed or retyped between the two recovered catalogs, by object and
column id (by name across a history break), each one mssql_backup_schema_changes names, and nothing else (spec 090 C4b).
Exits 1 on any failure, or when no pair was compared.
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
    ("chain_bulk", "cb_full1.bak", "cb_*.[bt][ar][kn]", "grown", ("false", "true"), 6),
    ("bulk_logged", "bl_full.bak", "bl_*.[bt][ar][kn]", "base", ("false", "true"), 4),
    ("moves", "moves_full.bak", "moves_*.[bt][ar][kn]", "h_rebuild", ("false", "true"), 3),
    ("chain_shapes", "csh_full1.bak", "csh_*.[bt][ar][kn]", "k", ("false", "true"), 13),
    ("chain_damaged", "cdm_full.bak", "cdm_*.[bt][ar][kn]", "k", ("false", "true"), 3),
)
# Accelerated database recovery's (SQL Server 2019 on): aborted transactions whose rows stay on the pages.
FIXTURES_2019 = (
    ("adr", "adr_full.bak", "adr_[fd]*.bak", "a_key", ("false", "true"), 2),
    ("adr_columnstore", "adr_columnstore_full.bak", "adr_columnstore_[fd][ui]*.bak", "c_open", ("false", "true"), 2),
    ("adr_chain", "ac_full.bak", "ac_*.[bt][ar][kn]", "u", ("false", "true"), 8),
    ("adr_on", "ao_full.bak", "ao_*.[bt][ar][kn]", "u", ("false", "true"), 5),
    # Clustered columnstores of such a database along a log chain: aborted rows in delta stores and delete bitmaps, loads
    # and DDL rolled back, the tuple mover and the version cleaner over them (spec 090).
    ("adr_columnstore_chain", "kc_full.bak", "kc_*.[bt][ar][kn]", "mover", ("false", "true"), 9),
    ("adr_columnstore_bulk", "kb_full.bak", "kb_*.[bt][ar][kn]", "src", ("false", "true"), 9),
    ("adr_forget", "ff_full.bak", "ff_*.[bt][ar][kn]", "heap_mv", ("false", "true"), 5),
    ("adr_counts", "an_full.bak", "an_*.[bt][ar][kn]", "k", ("false", "true"), 3),
)

# The moves fixture's rows deleted for a cause between its first and last versions, by table, and none in any other
# table of the newer state (moves_changes.sql:
# p_part's partition 2 truncated, then merged away, 3 switched out; p_str's first partition, t_big -- past 128 extents,
# a deferred drop --, t_nu, t_trunc -- its reload maybe on the page it freed -- and t_trunc_ck truncated).
MOVES_CAUSES = {
    ("p_part", "switch_out"): 100,
    ("p_part", "truncate"): 100,
    ("k_trunc", "truncate"): 3000,
    ("k_trunc_rows", "truncate"): 3000,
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


def feed_check(table, a, b, rid_moves, columns, reload=False):
    """The check of one table over one pair, as test/sql/backup/mssql_backup_chain_feed.test's and
    mssql_backup_moves.test's macros, on `columns` (those both states have: a column added in the step is the schema's
    change for the older rows; spec 089 PR 1d). `reload`: the pair crosses a history break (a RESTORE between them, a
    new recovery fork), across which every table reloads -- its listing every row of the newer state as an insert and
    nothing deleted (mssql_backup_history_break.test) --, so the insertions alone are the newer state (spec 090 C4b)."""
    t = sql_string(table)
    cols = ", ".join('"' + c.replace('"', '""') + '"' for c in columns) + ", _mssql_rid"
    return (f"WITH p AS (SELECT {cols} FROM mssql_backup_scan('ch', 'dbo', {t}, version := {a})), "
            f"q AS (SELECT {cols} FROM mssql_backup_scan('ch', 'dbo', {t}, version := {b})), "
            f"c AS (FROM mssql_backup_table_changes('ch', 'dbo', {t}, start_version := {a}, end_version := {b}, "
            f"rid_moves := {rid_moves})), "
            f"del AS (SELECT {cols} FROM c WHERE change_type IN ('delete', 'update_preimage')), "
            f"ins AS (SELECT {cols} FROM c WHERE change_type IN ('insert', 'update_postimage')), "
            + ("applied AS (SELECT * FROM ins), " if reload else
               "applied AS (SELECT * FROM p WHERE _mssql_rid NOT IN (SELECT _mssql_rid FROM del) "
               "UNION ALL SELECT * FROM ins), ") +
            f"post AS (SELECT {cols.replace(', _mssql_rid', ', _mssql_old_rid')} FROM c WHERE _mssql_old_rid IS NOT NULL), "
            f"pre AS (SELECT {cols} FROM c "
            "WHERE change_type = 'update_preimage' AND _mssql_rid IN (SELECT _mssql_old_rid FROM c)) "
            "SELECT (SELECT count(*) FROM del) AS deleted, (SELECT count(*) FROM ins) AS inserted, "
            "(SELECT count(*) FROM post) AS moves, "
            + ("(SELECT count(*) FROM del) AS stray, " if reload else
               "(SELECT count(*) FROM (FROM del EXCEPT ALL FROM p)) AS stray, ") +
            "(SELECT count(*) FROM (FROM applied EXCEPT ALL FROM q)) + "
            "(SELECT count(*) FROM (FROM q EXCEPT ALL FROM applied)) AS differ, "
            "(SELECT count(*) FROM (FROM post EXCEPT ALL FROM pre)) + (SELECT count(*) FROM (FROM pre EXCEPT ALL FROM post)) "
            "+ (SELECT count(*) FROM c WHERE _mssql_old_rid = _mssql_rid OR (_mssql_old_rid IS NOT NULL AND "
            "(change_type <> 'update_postimage' OR _mssql_old_rid NOT IN (SELECT _mssql_rid FROM p)))) AS bad_moves, "
            "(SELECT count(*) FROM c WHERE _mssql_cause IS NOT NULL AND change_type <> 'delete') AS bad_causes")


def schema_statements(a, b):
    """Spec 090 C4b (owner, 2026-12-20: schema changes between any two versions): each state's user tables and their
    columns, by object and column id, and mssql_backup_schema_changes' table events between them."""
    def tables(v):
        return (f"SELECT object_id AS o, schema_name AS s, table_name AS n, shape AS sh, "
                f"[u.rowset_id FOR u IN allocation_units] AS rs FROM mssql_backup_tables('ch', version := {v}) "
                "WHERE type = 'U' AND NOT is_ms_shipped")

    def columns(v):
        return (f"SELECT t.object_id AS o, c.column_id AS i, c.column_name AS n, c.sql_type AS ty FROM "
                f"mssql_backup_columns('ch', version := {v}) c JOIN mssql_backup_tables('ch', version := {v}) t "
                "USING (schema_name, table_name) WHERE t.type = 'U' AND NOT t.is_ms_shipped")
    events = (f"SELECT change_type AS e, object_id AS o, old_object_id AS oo, column_id AS i, schema_name AS s, "
              f"name AS n, old_schema_name AS os, old_name AS onm FROM "
              f"mssql_backup_schema_changes('ch', start_version := {a}, end_version := {b}) "
              "WHERE object_type = 'table' AND NOT is_ms_shipped")
    return [tables(a), tables(b), columns(a), columns(b), events]


def schema_check_across_break(ta, tb, events):
    """Across a history break tables match by name, as the listings match them, and every table of both states
    reloads (mssql_backup_history_break.test): each name of both states a table_reload, each of the newer alone made or
    reloaded, each of the older alone dropped; no column event. The same (missing, spurious) as schema_check."""
    older = {(r["s"], r["n"]) for r in ta}
    newer = {(r["s"], r["n"]) for r in tb}
    named = {}
    for r in events:
        name = (r["s"], r["n"]) if r["n"] is not None else (r["os"], r["onm"])
        named.setdefault(name, set()).add(r["e"])
    missing, spurious = [], []
    for name in sorted(older | newer):
        got = named.get(name, set())
        want = ({"table_reload"} if name in older and name in newer else
                {"table_reload", "table_created"} if name in newer else {"table_dropped"})
        if not got & want:
            missing.append((name, sorted(want)))
        if got - want - {"table_truncated", "table_key_changed", "partition_switched_out"}:
            spurious.append((name, sorted(got - want)))
    spurious += [(name, sorted(got)) for name, got in named.items() if name not in older | newer]
    return missing, sorted(spurious, key=str)


def schema_check(ta, tb, ca, cb, events):
    """The differences of the two recovered catalogs no event names (missing), and the events no difference makes
    (spurious): a table made, dropped or renamed, a column added, dropped, renamed or of another type -- by object and
    column id. A table_reload (a new object under one name, a clustered columnstore REBUILT, a partition switched in)
    stands for its table's whole change -- the importer reads it again --, and is itself spurious with none of those
    causes in the catalogs. Nullability is not listed by
    mssql_backup_columns, so not checked; the other events (a TRUNCATE, a key, a partition) make no catalog difference
    here."""
    older = {r["o"]: (r["s"], r["n"]) for r in ta}
    newer = {r["o"]: (r["s"], r["n"]) for r in tb}
    # A reload has a cause the catalogs show (review of C4b: a spurious one passed): its name another object in the older
    # state (made again), a clustered columnstore in either state (its REBUILD, or one made or unmade: spec 088
    # acceptance 8), or a rowset of the newer table another table's in the older state (a partition switched in).
    shape_a = {r["o"]: r["sh"] for r in ta}
    shape_b = {r["o"]: r["sh"] for r in tb}
    owner_a = {rs: r["o"] for r in ta for rs in (r["rs"] or [])}
    by_name_a = {(r["s"], r["n"]): r["o"] for r in ta}
    reloaded = set()
    unexplained = []
    for r in events:
        if r["e"] != "table_reload":
            continue
        reloaded.update(x for x in (r["o"], r["oo"]) if x is not None)
        o = r["o"]
        made_again = o in newer and by_name_a.get(newer[o], o) != o
        columnstore = "columnstore" in (shape_a.get(o), shape_b.get(o)) or shape_a.get(o, shape_b.get(o)) != shape_b.get(o)
        switched_in = any(owner_a.get(rs, o) != o for t in tb if t["o"] == o for rs in (t["rs"] or []))
        if not (made_again or columnstore or switched_in):
            unexplained.append(("table_reload", o, None))
    expected = {("table_created", o, None) for o in newer.keys() - older.keys()}
    expected |= {("table_dropped", o, None) for o in older.keys() - newer.keys()}
    expected |= {("table_renamed", o, None) for o in older.keys() & newer.keys() if older[o] != newer[o]}
    col_a = {(r["o"], r["i"]): (r["n"], r["ty"]) for r in ca}
    col_b = {(r["o"], r["i"]): (r["n"], r["ty"]) for r in cb}
    both = older.keys() & newer.keys()
    expected |= {("column_added", o, i) for o, i in col_b.keys() - col_a.keys() if o in both}
    expected |= {("column_dropped", o, i) for o, i in col_a.keys() - col_b.keys() if o in both}
    for k in col_a.keys() & col_b.keys():
        if col_a[k][0] != col_b[k][0]:
            expected.add(("column_renamed",) + k)
        if col_a[k][1] != col_b[k][1]:
            expected.add(("column_type_changed",) + k)
    named = set()
    for r in events:
        if r["e"] in ("table_created", "table_dropped", "table_renamed"):
            named.add((r["e"], r["o"], None))
        elif r["e"] in ("column_added", "column_dropped", "column_renamed", "column_type_changed"):
            named.add((r["e"], r["o"], r["i"]))
    missing = sorted((x for x in expected - named if x[1] not in reloaded), key=str)
    spurious = sorted(list(named - expected) + unexplained, key=str)
    return missing, spurious


def check_fixture(binary, directory, prefix, files, anchor, modes, fewest, failures):
    """The fixture's pairs into `failures`; the number compared."""
    session = Session(binary, directory, files)
    # Every version, its log versions too (spec 090 C3).
    ok, versions = session.query("SELECT snapshot_id AS v, history_break AS hb FROM ch.snapshots() ORDER BY 1")
    if not ok:
        failures.append(f"{prefix}: the versions: {versions}")
        return 0
    breaks = {int(r["v"]) for r in versions if r["hb"]}  # a version past a RESTORE of its database (a new fork)
    versions = [int(r["v"]) for r in versions]
    if len(versions) < fewest:
        failures.append(f"{prefix}: {len(versions)} versions, fewer than its {fewest}")
    pairs = 0
    for i, a in enumerate(versions):
        for b in versions[i + 1:]:
            ok, rows = session.query(
                "SELECT a.table_name AS t FROM mssql_backup_tables('ch', version := " + str(a) + ") a "
                "JOIN mssql_backup_tables('ch', version := " + str(b) + ") b USING (schema_name, table_name) "
                "WHERE a.type = 'U' AND a.schema_name = 'dbo' ORDER BY 1")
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
            # The columns both states have, each table's, compared (spec 089 PR 1d: a column added in the step is the
            # schema's change for the older rows), read in one process.
            ok, shared = session.query_many([
                f"SELECT column_name AS c FROM (DESCRIBE SELECT * FROM mssql_backup_scan('ch', 'dbo', {sql_string(t)}, "
                f"version := {a})) WHERE column_name IN (SELECT column_name FROM (DESCRIBE SELECT * FROM "
                f"mssql_backup_scan('ch', 'dbo', {sql_string(t)}, version := {b})))" for t in tables])
            if not ok:
                failures.append(f"{prefix} {a}-{b}: the tables' columns: {shared.splitlines()[0] if shared else 'failed'}")
                continue
            columns = {}
            for t, rows in zip(tables, shared):
                names = [r["c"] for r in rows if not r["c"].startswith("_mssql_")]
                if names:
                    columns[t] = names
                else:
                    failures.append(f"{prefix} {a}-{b} {t}: its columns: none shared")
            checks = [(t, rid_moves) for t in tables if t in columns for rid_moves in modes]
            broken = any(a < v <= b for v in breaks)  # every table reloads across it (spec 090 C4b)
            schema = schema_statements(a, b)
            ok, results = session.query_many([listing] + [feed_check(t, a, b, m, columns[t], broken)
                                                          for t, m in checks] + schema)
            if not ok:
                # A failure of its own whatever the checks alone give (one process holding the states between them).
                failures.append(f"{prefix} {a}-{b}: the pair's checks in one process: "
                                f"{results.splitlines()[0] if results else 'failed'}")
                results = None
                ok, listed = session.query(listing)
            else:
                listed = results[0]
            # The schema's changes between the two states (spec 090 C4b).
            if results is not None:
                ok_schema, schema_rows = True, results[len(checks) + 1:]
            else:
                ok_schema, schema_rows = session.query_many(schema)
            if not ok_schema:
                failures.append(f"{prefix} {a}-{b}: the schema's changes: "
                                f"{schema_rows.splitlines()[0] if schema_rows else 'failed'}")
            else:
                missing, spurious = (schema_check_across_break(schema_rows[0], schema_rows[1], schema_rows[4]) if broken
                                     else schema_check(*schema_rows))
                if missing or spurious:
                    failures.append(f"{prefix} {a}-{b}: mssql_backup_schema_changes leaves out {missing} and names "
                                    f"{spurious}, which the catalogs do not differ by")
                else:
                    print(f"  ok   {prefix} {a}-{b}: schema, {len(schema_rows[4])} events"
                          + (" (across a history break)" if broken else ""))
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
                    ok, r = session.query(feed_check(t, a, b, rid_moves, columns[t], broken))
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
            "schema_name = 'dbo' ORDER BY 1")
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
    if prefix == "adr_chain":
        # The states as copied: transactions open at ac_full's end that ended before ac_diff write no page, so the
        # listing must name their tables as the table's own changes do.
        full, diff = (sql_string(os.path.join(directory, f)) for f in ("ac_full.bak", "ac_diff.bak"))
        for t in ("e_com", "e_rb"):
            call = f"diff := {diff}, recovery := false)"
            ok, r = session.query(
                f"SELECT (SELECT count(*) FROM mssql_backup_table_changes({full}, 'dbo', '{t}', fuzzy := 'ignore', {call}) AS n, "
                f"(SELECT count(*) FROM mssql_backup_changed_tables({full}, {call} WHERE name = '{t}' AND row_changes) "
                "AS listed")
            if not ok:
                failures.append(f"{prefix} as copied {t}: {r.splitlines()[0] if r else 'failed'}")
            elif int(r[0]["n"]) > 0 and int(r[0]["listed"]) != 1:  # a page that changed, its rows not, may list it
                failures.append(f"{prefix} as copied {t}: {r[0]['n']} changes, listed {r[0]['listed']} times")
            else:
                print(f"  ok   {prefix} as copied {t}: {r[0]['n']} changes, listed {r[0]['listed']} times")
    print(f"compare_feed: {prefix}: {pairs} pairs of {len(versions)} versions")
    return pairs


# Spec 089 PR 1d: a clustered columnstore's changes against its heap twin's, which columnstore_more_changes.sql changes
# alike (088 task 8, A5) -- by their values, a row deleted (a delete or a preimage) or inserted (an insert or a
# postimage): cs_pk's rows pair by its key (the tuple mover's no change), cs_addcol's columns added after compression,
# cs_long's (max) values too long for a delta store's rows.
# moves.sql's columnstores likewise (k_add keyed, a column added and updated; k_trunc TRUNCATEd and compressed again),
# their causes left to MOVES_CAUSES (a heap's reload may take back its page: no cause without the log).
TWINS = (("columnstore_more", (("cs_pk", "cs_pk_rows"), ("cs_addcol", "cs_addcol_rows"),
                               ("cs_long", "cs_long_rows"))),
         ("moves", (("k_add", "k_add_rows"), ("k_trunc", "k_trunc_rows"))))


def check_twins(binary, directory, prefix, pairs, failures):
    """A fixture's twins (its full and differential) into `failures`; the number compared, or None when there is no
    such pair."""
    full = os.path.join(directory, prefix + "_full.bak")
    diff = os.path.join(directory, prefix + "_diff.bak")
    if not (os.path.exists(full) and os.path.exists(diff)):
        return None
    session = Session(binary, directory, prefix + "_*.bak")
    compared = 0
    for cci, heap in pairs:
        def sides(t):
            return (f"SELECT change_type IN ('insert', 'update_postimage') AS inserted, "
                    f"* EXCLUDE (change_type, _mssql_rid, _mssql_old_rid, _mssql_cause) FROM mssql_backup_table_changes("
                    f"{sql_string(full)}, 'dbo', {sql_string(t)}, diff := {sql_string(diff)})")
        ok, rows = session.query(f"SELECT (SELECT count(*) FROM ({sides(cci)})) AS n, "
                                 f"(SELECT count(*) FROM ({sides(cci)} EXCEPT ALL {sides(heap)})) + "
                                 f"(SELECT count(*) FROM ({sides(heap)} EXCEPT ALL {sides(cci)})) AS differ")
        if not ok:
            failures.append(f"{prefix} {cci}: {rows.splitlines()[0] if rows else 'failed'}")
            continue
        n, differ = int(rows[0]["n"]), int(rows[0]["differ"])
        if differ or n == 0:
            failures.append(f"{prefix} {cci}: {n} changes, {differ} differ from {heap}'s")
        else:
            print(f"  ok   {prefix} {cci}: {n} changes, its twin's")
        compared += 1
    return compared


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("dir")
    args = parser.parse_args()
    failures = []
    pairs = 0
    # The server that made the fixtures (generate.sh's server.txt): its major version. Without it -- a directory the
    # generator did not write whole -- the fixtures from 2019 on are compared where they are, not asked for.
    major = 0
    server = os.path.join(args.dir, "server.txt")
    if os.path.exists(server):
        with open(server, encoding="utf-8") as f:
            major = int(f.read().strip().split(".")[0])
    else:
        print(f"compare_feed: no server.txt in {args.dir}: the fixtures of SQL Server 2019 on compared only if there")
    later = [f for f in FIXTURES_2019 if major >= 15 or (not major and glob.glob(os.path.join(args.dir, f[1])))]
    for prefix, first, files, anchor, modes, fewest in list(FIXTURES) + later:
        if not glob.glob(os.path.join(args.dir, first)):
            failures.append(f"{prefix}: no fixture in {args.dir} ({first})")
            continue
        compared = check_fixture(args.duckdb, args.dir, prefix, files, anchor, modes, fewest, failures)
        if compared == 0:
            failures.append(f"{prefix}: no pair compared")
        pairs += compared
    for prefix, twins in TWINS:
        if check_twins(args.duckdb, args.dir, prefix, twins, failures) is None:
            failures.append(f"{prefix}: no pair in {args.dir} ({prefix}_full.bak, _diff.bak)")
    for f in failures:
        print(f"  FAIL {f}")
    print(f"compare_feed: {pairs} pairs, {len(failures)} failures ({args.dir})")
    return 1 if failures or pairs == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
