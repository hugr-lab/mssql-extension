"""Spec 089 task 13: mssql_backup_apply against RESTORE, for the oracle lane (compare_rows.sh's RECOVERY_CHAIN).

    python3 -I test/backup/compare_apply.py apply --duckdb build/release/duckdb --lake /tmp/lakes/chain \\
        --name chain --versions 21 FILE,FILE,...
    MSSQL_ROWS_PORT=14339 MSSQL_ROWS_PASSWORD=... MSSQL_ROWS_DATABASE=cmp \\
        python3 -I test/backup/compare_apply.py version --duckdb build/release/duckdb --lake /tmp/lakes/chain --version 3

apply: the files, one history, applied to three DuckLakes under --lake, DuckDB only: `each` (step := 'each', mirror),
`latest` (step := 'latest') and `kept` (every table in accumulate with keep_history). Checked there:
- a snapshot for each of --versions versions, and no table skipped but those SKIPPED names for the chain;
- the route: `latest`'s tables equal `each`'s last snapshot's;
- `kept` at each version, less the rows it keeps after their delete, equals `each` at that version;
- `kept`'s last tables with their histories undone back to version k ("as of" k) equal `each` at k, over the columns
  that are the same column at k and at the end.
version: `each` at version k against the database RESTOREd to that version (compare_rows.sh has it as cmp): the same
tables, the same columns, the same rows (EXCEPT ALL both ways, and the counts). A lake column is of the type TYPE mssql
reads, but the pairs LAKE_TYPES lists, compared as the lake's type.
Every lake's own tables and columns are checked against its registry, which the comparisons go by.

So each step's lake is RESTORE's, and the other two lakes are by way of `each`. Exits 1 on any difference or failure,
or when nothing was compared. The server's password goes to DuckDB on stdin, never on a command line, and is masked
in anything printed.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys

# The tables a chain's steps skip, by chain: any other skipped table fails, and so does one named here that is applied
# (update the list). None: every table of every chain of the lane is applied.
SKIPPED = {}

# Those the lake in accumulate with keep_history skips besides, by chain, at one step or more: a column named as one that
# lake adds (_mssql_deleted_at, _mssql_op), and a table renamed over another whose kept rows stay beside it.
KEPT_SKIPPED = {
    "lake_history": ("dbo.own",),
    "lake_modes": ("dbo.mark", "dbo.mark_ren", "dbo.named", "dbo.nm", "dbo.nm_new", "dbo.rot_old", "dbo.rr", "dbo.sw"),
}

# The tables of that lake whose rows cannot be read back as of an earlier version, by chain, at one version or more: one
# whose name another table has at the end, with a history of its own (a rotation, a rebuild renamed over it), or none of
# whose columns is the same at the end (each of another type). Any other fails -- a history the applier began anew is seen
# so --, and one named here that is not such.
APART = {
    "lake_ddl": ("dbo.rb", "dbo.small"),
    "lake_modes": ("dbo.rot", "dbo.rot_old", "dbo.rr", "dbo.sw"),
}

# Computed columns that are not persisted: the server computes them, a backup holds no value of them, and the lake has no
# such column (the applier says so in a WARNING). A lake that has one fails.
NOT_STORED = {("dbo.c05", "x")}

# The lake types that are not the type TYPE mssql reads, as (server's, lake's): any other difference fails, as a value
# cast to a narrower lake type would hide what the lake lost.
LAKE_TYPES = {("JSON", "VARIANT")}

# A column's values as text where EXCEPT ALL would compare the encoding, not the value (a VARIANT's tags).
AS_TEXT = ("VARIANT",)


def sql_string(s):
    return "'" + s.replace("'", "''") + "'"


def ident(s):
    return '"' + s.replace('"', '""') + '"'


def run(binary, preamble, statements, secret=""):
    """(True, the JSON rows of each statement) or (False, the error)."""
    script = (".output /dev/null\nSET enable_logging = false;\nSET memory_limit = '4GB';\nSET TimeZone = 'UTC';\n"
              + preamble + ".output\n.mode jsonlines\n"
              + "".join(f"SELECT {i} AS _q, * FROM ({s.rstrip().rstrip(';')});\n" for i, s in enumerate(statements)))
    out = subprocess.run([binary, "-no-agent", "-bail"], input=script, capture_output=True, text=True)
    if out.returncode != 0:
        text = (out.stderr + out.stdout).strip()[-3000:]
        return False, text.replace(secret, "***") if secret else text
    rows = [[] for _ in statements]
    try:
        for line in out.stdout.splitlines():
            if line.strip():
                r = json.loads(line)
                rows[int(r.pop("_q"))].append(r)
    except (json.JSONDecodeError, KeyError, ValueError, IndexError) as e:
        return False, f"not JSON lines ({e}): {out.stdout[:300]!r}"
    return True, rows


def attach_lake(directory, name, alias, read_only=True, sid=None):
    options = ", READ_ONLY" if read_only else ""
    options += f", SNAPSHOT_VERSION {sid}" if sid is not None else ""
    return (f"ATTACH {sql_string('ducklake:' + os.path.join(directory, name + '.ducklake'))} AS {alias} "
            f"(DATA_PATH {sql_string(os.path.join(directory, name) + '/')}{options});\n")


def columns_held(alias):
    """What the lake holds, whatever its registry says: every table's columns but the registry's own."""
    return ("SELECT schema_name AS s, table_name AS t, list({'name': column_name, 'type': data_type} "
            f"ORDER BY column_index) AS columns FROM duckdb_columns() WHERE database_name = {sql_string(alias)} "
            "AND schema_name <> '__mssql_backup' GROUP BY ALL")


def check_held(what, tables, held, failures, others=False):
    """The lake's tables and their columns, names and types, are those its registry lists -- beside them the row's id
    in a table with no key. `others`: a lake that keeps deleted rows has tables and columns of its own too."""
    held = {(r["s"], r["t"]): {(c["name"], c["type"]) for c in r["columns"]} for r in held}
    for t in tables:
        got = held.pop((t["lake_schema"], t["lake_table"]), set())
        want = {(c["lake"], c["type"]) for c in t["columns"]}
        if not int(t["keys"]):
            want.add(("_mssql_rid", "BLOB"))
        if want - got or (got - want and not others):
            failures.append(f"{what} {name_of(t)}: its registry lists {sorted(want - got)}, which the lake's table "
                            f"has not; the table has {sorted(got - want)} besides")
    if held and not others:
        failures.append(f"{what}: tables its registry does not list: {sorted(held)}")


def tables_at(alias, sid):
    """A lake's live tables at a snapshot, each with its columns in order, from the registry there."""
    at = f"AT (VERSION => {sid})"
    return (f"SELECT t.object_id, t.schema_name, t.table_name, t.lake_schema, t.lake_table, t.history_table, "
            f"t.history_since::VARCHAR AS since, "
            f"len(t.key_columns) AS keys, "
            f"(SELECT list({{'id': c.column_id, 'name': c.name, 'lake': c.lake_name, 'type': c.lake_type}} "
            f"ORDER BY c.column_id) FROM {alias}.__mssql_backup.columns c {at} WHERE c.object_id = t.object_id "
            f"AND c.lake_name IS NOT NULL AND NOT coalesce(c.kept, false)) AS columns "
            f"FROM {alias}.__mssql_backup.tables t {at} WHERE t.status = 'live' ORDER BY 2, 3")


def lake_table(alias, t, sid=None):
    at = f" AT (VERSION => {sid})" if sid is not None else ""
    return f"{alias}.{ident(t['lake_schema'])}.{ident(t['lake_table'])}{at}"


def same_rows(what, a, b):
    """The rows only one of two queries has, and each one's count."""
    return (f"SELECT {sql_string(what)} AS what, (SELECT count(*) FROM (({a}) EXCEPT ALL ({b}))) AS only_a, "
            f"(SELECT count(*) FROM (({b}) EXCEPT ALL ({a}))) AS only_b, (SELECT count(*) FROM ({a})) AS n_a, "
            f"(SELECT count(*) FROM ({b})) AS n_b")


def value(c):
    return f"{ident(c['lake'])}::VARCHAR" if c["type"].startswith(AS_TEXT) else ident(c["lake"])


def json_as_kept(e):
    """A json column of the server as the lake's VARIANT reads as text: the document's, but the server's own text for one
    holding an integer past 64 bits, which the applier keeps so (spec 089 D6: DuckDB's cast would round it)."""
    numbers = (f"regexp_extract_all(regexp_replace({e}::VARCHAR, '\"(\\\\.|[^\"\\\\])*\"', '', 'g'), "
               "'-?[0-9][0-9.eE+-]*')")
    past = ("lambda n: regexp_full_match(n, '-?[0-9]+') AND coalesce(TRY_CAST(n AS HUGEINT) NOT BETWEEN "
            "-9223372036854775808 AND 18446744073709551615, true)")
    return f"CASE WHEN len(list_filter({numbers}, {past})) > 0 THEN {e}::VARCHAR ELSE {e}::VARIANT::VARCHAR END"


def by_object(tables):
    return {t["object_id"]: t for t in tables}


def name_of(t):
    return f"{t['schema_name']}.{t['table_name']}"


def report(rows, failures):
    """The comparisons' results: their failures appended, and how many tables and rows were equal."""
    tables = total = 0
    for r in rows:
        if (int(r["only_a"]), int(r["only_b"])) != (0, 0) or int(r["n_a"]) != int(r["n_b"]):
            failures.append(f"{r['what']}: {r['only_a']} rows only in the first, {r['only_b']} only in the second, "
                            f"{r['n_a']} against {r['n_b']} rows")
        else:
            tables += 1
            total += int(r["n_a"])
    return tables, total


def check_skipped(steps, expected, listing, failures):
    """The tables a lake's steps skipped are those a list names, all of them."""
    reasons = {s.split(": ", 1)[0]: s for r in steps for s in r["skipped"] or []}
    for t in sorted(set(reasons) - expected):
        failures.append(f"skipped: {reasons[t]}")
    for t in sorted(expected - set(reasons)):
        failures.append(f"{t}: {listing} names it, and it was applied (update the list)")


def finish(what, failures, compared):
    for f in failures[:40]:
        print(f"  FAIL {f}")
    print(f"compare_apply: {what}, {len(failures)} failures")
    return 1 if failures or compared == 0 else 0


def apply(args):
    shutil.rmtree(args.lake, ignore_errors=True)
    os.makedirs(args.lake)
    # ATTACH takes a path or a glob: the history's files, and no others of their directory, linked into one of their own.
    links = os.path.join(args.lake, "files")
    os.makedirs(links)
    for f in filter(None, args.files.split(",")):
        os.symlink(os.path.abspath(f), os.path.join(links, os.path.basename(f)))
    source = f"ATTACH {sql_string(links + '/*')} AS src (TYPE mssql_backup, history true, recovery true);\n"
    versions = list(range(1, args.versions + 1))
    failures = []

    # Each lake in a DuckDB of its own, as a scheduled job would apply it.
    result = ("SELECT version, snapshot_id, backup_set_guid::VARCHAR AS guid, backup_finish_date::VARCHAR AS taken, "
              "list_transform(tables_skipped, lambda t: t.table_name || ': ' || t.reason) AS skipped FROM ")
    applied = {}
    for lake, options in (("each", ""), ("latest", ", step := 'latest'")):
        ok, rows = run(args.duckdb, source + attach_lake(args.lake, lake, "lake", False),
                       [f"{result} mssql_backup_apply('src', 'lake'{options})"])
        if not ok:
            sys.exit(f"compare_apply: {args.name}: mssql_backup_apply{options} failed:\n{rows}")
        applied[lake] = rows[0]
    got = [int(r["version"]) for r in applied["each"]]
    if got != versions:
        sys.exit(f"compare_apply: {args.name}: versions {got} applied, of {args.versions}")
    if [int(r["version"]) for r in applied["latest"]] != versions[-1:]:
        failures.append(f"step := 'latest' applied {applied['latest']}")
    expected = set(SKIPPED.get(args.name, ()))
    check_skipped([r for lake in applied.values() for r in lake], expected, "SKIPPED", failures)
    sids = {int(r["version"]): int(r["snapshot_id"]) for r in applied["each"]}
    guids, taken = [r["guid"] for r in applied["each"]], [r["taken"] for r in applied["each"]]

    # The tables of each version, from `each`'s registry there.
    lakes = attach_lake(args.lake, "each", "e") + attach_lake(args.lake, "latest", "l")
    ok, rows = run(args.duckdb, lakes, [tables_at("e", sids[k]) for k in versions] + [
        tables_at("l", int(applied["latest"][-1]["snapshot_id"])), columns_held("e"), columns_held("l")])
    if not ok:
        sys.exit(f"compare_apply: {args.name}: the registry:\n{rows}")
    each = dict(zip(versions, rows))
    latest = rows[len(versions)]
    check_held("each", each[versions[-1]], rows[-2], failures)
    check_held("latest", latest, rows[-1], failures)

    # `kept`: accumulate and keep_history for every table the history ever holds. A key of modes names a table there is.
    names = sorted({name_of(t) for tables in each.values() for t in tables})
    listed = "[" + ", ".join(sql_string(n) for n in names) + "]"
    modes = f"map_from_entries(list_transform({listed}, lambda n: {{'k': n, 'v': 'accumulate'}}))"
    kept_sids = kept_last = None
    ok, rows = run(args.duckdb, source + attach_lake(args.lake, "kept", "lake", False),
                   [f"{result} mssql_backup_apply('src', 'lake', modes := {modes}, keep_history := {listed})"])
    if not ok:
        failures.append(f"accumulate with keep_history: {rows}")
    else:
        kept_sids = {int(r["version"]): int(r["snapshot_id"]) for r in rows[0]}
        not_kept = expected | set(KEPT_SKIPPED.get(args.name, ()))
        check_skipped(rows[0], not_kept, "KEPT_SKIPPED", failures)
        # By version, the tables its step skipped: excused there, and compared at every other version.
        skipped_at = {int(r["version"]): {s.split(": ", 1)[0] for s in r["skipped"] or []} for r in rows[0]}

    # The route.
    checks = []
    last = each[versions[-1]]
    ours, theirs = by_object(last), by_object(latest)
    if sorted(map(name_of, last)) != sorted(map(name_of, latest)):
        failures.append(f"'latest' holds {sorted(map(name_of, latest))}, 'each' {sorted(map(name_of, last))}")
    for o in sorted(set(ours) ^ set(theirs)):
        failures.append(f"{name_of(ours.get(o) or theirs[o])}: object {o} in one of 'latest' and 'each'")
    for o in sorted(set(ours) & set(theirs)):
        a, b = ours[o], theirs[o]
        if a["columns"] != b["columns"]:
            failures.append(f"{name_of(a)}: columns {b['columns']} in 'latest', {a['columns']} in 'each'")
            continue
        checks.append((lakes, same_rows(
            f"{name_of(a)}: 'latest' against 'each'",
            f"SELECT {', '.join(value(c) for c in b['columns'])} FROM {lake_table('l', b)}",
            f"SELECT {', '.join(value(c) for c in a['columns'])} FROM {lake_table('e', a, sids[versions[-1]])}")))
    route = len(checks)

    # `kept` against `each`, live and as of.
    as_of = partly = gone = 0
    apart = {}
    if kept_sids:
        both = attach_lake(args.lake, "each", "e") + attach_lake(args.lake, "kept", "k")
        ok, rows = run(args.duckdb, both, [tables_at("k", kept_sids[k]) for k in versions] + [
            "SELECT object_id, column_id, lake_type, history_name FROM k.__mssql_backup.history_columns", columns_held("k")])
        if not ok:
            sys.exit(f"compare_apply: {args.name}: the registry of the lake with histories:\n{rows}")
        kept = dict(zip(versions, rows))
        in_history = {(int(r["object_id"]), int(r["column_id"]), r["lake_type"]): r["history_name"]
                      for r in rows[len(versions)]}
        kept_last = by_object(kept[versions[-1]])
        names_last = {name_of(t) for t in kept[versions[-1]]}
        check_held("kept", kept[versions[-1]], rows[len(versions) + 1], failures, others=True)
        first = {}
        by_history = {(t["lake_schema"], t["history_table"]): t for t in kept[versions[-1]]}
        for k in versions:
            theirs = by_object(kept[k])
            differ = {name_of(t) for t in each[k]} ^ {name_of(t) for t in kept[k]}
            if differ - skipped_at[k]:
                failures.append(f"version {k}: in one of accumulate's lake and mirror's: "
                                f"{sorted(differ - skipped_at[k])}")
            for a in each[k]:
                b = theirs.get(a["object_id"])
                if not b:
                    if name_of(a) not in skipped_at[k]:
                        failures.append(f"version {k} {name_of(a)}: object {a['object_id']} not in accumulate's lake")
                    continue
                first.setdefault(a["object_id"], k)
                columns = {c["id"]: c for c in b["columns"]}
                pairs = [(c, columns[c["id"]]) for c in a["columns"] if c["id"] in columns]
                if len(pairs) != len(a["columns"]):
                    failures.append(f"version {k} {name_of(a)}: accumulate lacks columns of mirror's")
                mirror = f"SELECT {', '.join(value(c) for c, _ in pairs)} FROM {lake_table('e', a, sids[k])}"
                checks.append((both, same_rows(
                    f"version {k} {name_of(a)}: accumulate's live rows against mirror's",
                    f"SELECT {', '.join(value(c) for _, c in pairs)} FROM {lake_table('k', b, kept_sids[k])} "
                    "WHERE _mssql_deleted_at IS NULL", mirror)))
                # As of k: the last live rows, less what was put in after k, and what was taken out put back.
                # The table at the end is the object, or the one renamed over it (a rebuild) that goes on with its history.
                end = kept_last.get(a["object_id"]) or by_history.get((b["lake_schema"], b["history_table"]))
                if not b["history_table"] or not b["since"]:
                    failures.append(f"version {k} {name_of(a)}: no history")
                    continue
                if b["since"] > taken[first[a["object_id"]] - 1]:
                    failures.append(f"version {k} {name_of(a)}: its history starts at {b['since']}, after "
                                    f"version {first[a['object_id']]}, its first")
                    continue
                if k == versions[-1]:
                    continue
                # One that took the name with a history of its own (a rotation) is not the table's end.
                if not end and name_of(a) not in names_last:
                    gone += 1
                    continue
                if not end or not end["since"] or end["since"] > taken[k - 1]:
                    apart.setdefault(name_of(a), f"version {k}: " + (
                        f"the table at the end has a history begun later, at {end['since']}" if end
                        else "another table has its name at the end"))
                    continue
                rebuilt = end["object_id"] != a["object_id"]
                at_end = {c["name"] if rebuilt else c["id"]: c for c in end["columns"]}
                same = []
                for c, _ in pairs:
                    e = at_end.get(c["name"] if rebuilt else c["id"])
                    h = e and in_history.get((end["object_id"], e["id"], c["type"]))
                    if e and h and (e["type"], e["name"]) == (c["type"], c["name"]):
                        same.append((c, e, dict(c, lake=h)))
                if not same:
                    apart.setdefault(name_of(a), f"version {k}: no column as it is at the end")
                    continue
                partly += len(same) < len(pairs)
                history = f"k.{ident(end['lake_schema'])}.{ident(end['history_table'])}"
                # By the backup sets after k's, not by _mssql_time: two backups may finish in one second.
                then = f"_mssql_backup_set IN ({', '.join(sql_string(g) for g in guids[k:])})"
                logged = ", ".join(value(h) for _, _, h in same)
                checks.append((both, same_rows(
                    f"version {k} {name_of(a)}: as of it, from the history, against mirror's",
                    f"(SELECT {', '.join(value(e) for _, e, _ in same)} FROM {lake_table('k', end)} "
                    f"WHERE _mssql_deleted_at IS NULL UNION ALL SELECT {logged} FROM {history} "
                    f"WHERE _mssql_op IN ('delete', 'update_preimage') AND {then}) EXCEPT ALL "
                    f"SELECT {logged} FROM {history} WHERE _mssql_op IN ('insert', 'update_postimage') AND {then}",
                    f"SELECT {', '.join(value(c) for c, _, _ in same)} FROM {lake_table('e', a, sids[k])}")))
                as_of += 1

        for t in sorted(set(apart) - set(APART.get(args.name, ()))):
            failures.append(f"{t}: not read back as of {apart[t]}")
        for t in sorted(set(APART.get(args.name, ())) - set(apart)):
            failures.append(f"{t}: APART names it, and it was read back as of every version (update the list)")

    compared = rows_total = 0
    for preamble in dict.fromkeys(p for p, _ in checks):
        ok, rows = run(args.duckdb, preamble, [q for p, q in checks if p == preamble])
        if not ok:
            failures.append(f"the lakes' comparison: {rows}")
            continue
        n, r = report([row for one in rows for row in one], failures)
        compared, rows_total = compared + n, rows_total + r
    with open(os.path.join(args.lake, "snapshots.json"), "w") as f:
        json.dump({"name": args.name, "snapshots": sids, "skipped": sorted(expected)}, f)
    return finish(f"{args.name}: {args.versions} versions applied; {route} tables by both routes, "
                  f"{len(checks) - route - as_of} kept against mirror, {as_of} as of a version ({partly} over some of "
                  f"their columns, {gone} more gone by the end, {len(apart)} tables apart); {compared} equal, "
                  f"{rows_total} rows", failures, compared)


def version(args):
    try:
        port, password = os.environ["MSSQL_ROWS_PORT"], os.environ["MSSQL_ROWS_PASSWORD"]
        database = os.environ["MSSQL_ROWS_DATABASE"]
    except KeyError as e:
        sys.exit(f"compare_apply: set {e.args[0]}")
    with open(os.path.join(args.lake, "snapshots.json")) as f:
        chain = json.load(f)
    sid = chain["snapshots"][str(args.version)]
    dsn = (f"Server=localhost,{port};Database={database};User Id=sa;Password={password};"
           "Encrypt=yes;TrustServerCertificate=yes")
    # The lake as of the version's snapshot, its catalog too: a table or column too many there is seen.
    preamble = (f"ATTACH {sql_string(dsn)} AS srv (TYPE mssql, native_types false);\n"
                + attach_lake(args.lake, "each", "e", sid=sid))
    what = f"{chain['name']} version {args.version}"
    ok, rows = run(args.duckdb, preamble, [
        tables_at("e", sid),
        "SELECT schema_name, table_name FROM mssql_scan('srv', 'SELECT SCHEMA_NAME(schema_id) AS schema_name, name AS "
        "table_name FROM sys.tables WHERE is_ms_shipped = 0')",
        "SELECT schema_name, table_name, column_name, data_type FROM duckdb_columns() WHERE database_name = 'srv' "
        "ORDER BY schema_name, table_name, column_index", columns_held("e")], password)
    if not ok:
        sys.exit(f"compare_apply: {what}: its tables:\n{rows}")
    failures = []
    check_held(what, rows[0], rows[3], failures)
    tables, server = {name_of(t): t for t in rows[0]}, {name_of(t) for t in rows[1]}
    for t in sorted(set(tables) - server):
        failures.append(f"{t}: in the lake, not in the RESTOREd database")
    for t in sorted(server - set(tables) - set(chain["skipped"])):
        failures.append(f"{t}: in the RESTOREd database, not in the lake")
    columns = {}
    for c in rows[2]:
        columns.setdefault(name_of(c), []).append((c["column_name"], c["data_type"]))
    checks, notes = [], []
    for name in sorted(set(tables) & server):
        t = tables[name]
        ours, theirs = [c["name"] for c in t["columns"]], columns.get(name, [])
        theirs = [(c, y) for c, y in theirs if (name, c) not in NOT_STORED]
        if ours != [c for c, _ in theirs]:
            failures.append(f"{name}: columns {ours} in the lake, {[c for c, _ in theirs]} in the RESTOREd database")
            continue
        restored = []
        for c, (n, server_type) in zip(t["columns"], theirs):
            e = ident(n)
            if server_type != c["type"]:
                notes.append(f"{name}.{n} {server_type} as {c['type']}")
                if (server_type, c["type"]) not in LAKE_TYPES:
                    failures.append(f"{name}.{n}: {c['type']} in the lake, {server_type} read from the server")
            if server_type == "JSON" and c["type"] == "VARIANT":
                e = json_as_kept(e)
            elif server_type != c["type"]:
                e = f"CAST({e} AS {c['type']})"
            restored.append(f"({e})::VARCHAR" if c["type"].startswith(AS_TEXT) else e)
        checks.append(same_rows(f"{name}: the lake against RESTORE",
                                f"SELECT {', '.join(value(c) for c in t['columns'])} FROM {lake_table('e', t)}",
                                f"SELECT {', '.join(restored)} FROM srv.{ident(t['schema_name'])}."
                                f"{ident(t['table_name'])}"))
    compared = total = 0
    if checks:
        ok, rows = run(args.duckdb, preamble, checks, password)
        if not ok:
            failures.append(f"the comparison: {rows}")
        else:
            compared, total = report([row for one in rows for row in one], failures)
    if notes:
        print(f"  compared as the lake's type: {'; '.join(notes)}")
    return finish(f"{what}: {compared} of {len(server)} tables equal to RESTORE's, {total} rows", failures, compared)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    a = sub.add_parser("apply")
    a.add_argument("--name", required=True, help="the chain's name in chains.txt")
    a.add_argument("--versions", type=int, required=True)
    a.add_argument("files", help="every file of the history, comma-separated")
    v = sub.add_parser("version")
    v.add_argument("--version", type=int, required=True)
    for p in (a, v):
        p.add_argument("--duckdb", required=True)
        p.add_argument("--lake", required=True, help="the directory of the chain's lakes (apply makes it anew)")
    args = parser.parse_args()
    return apply(args) if args.command == "apply" else version(args)


if __name__ == "__main__":
    sys.exit(main())
