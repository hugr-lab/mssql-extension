"""Spec 085 PR 2d: mssql_backup_scan against the restored database, read through TYPE mssql.

    MSSQL_ROWS_PORT=14330 MSSQL_ROWS_PASSWORD=... MSSQL_ROWS_DATABASE=cmp \\
        python3 -I test/backup/compare_rows.py --duckdb build/release/duckdb /tmp/bak/2022/catalog_full.bak

The backup (a file, or its stripes comma-separated) has been restored on a server of the version that
made it (test/backup/compare_rows.sh does that, one set at a time) as MSSQL_ROWS_DATABASE, reached on
localhost:MSSQL_ROWS_PORT as sa with MSSQL_ROWS_PASSWORD (the password goes to DuckDB on stdin, never
on a command line, and is masked in anything printed). For every table mssql_backup_tables says the
scan reads, every column it converts (not one read as its stored bytes, not one that is not readable)
is compared both ways with EXCEPT ALL against the restored table attached with native types off (D6:
the types TYPE mssql reads), and the row counts too; values stored off row (row-overflow, LOB trees,
text pointers) are compared like any others since PR 3, and each table's _mssql_lob is built for every
row (its map of them, NULL where a row has none).
Exits 1 on any difference or failure, or when fewer than --min-tables tables were compared.

With --log FILES (spec 085 task 27) the backup's log is compared instead: mssql_backup_transaction_records
against fn_dump_dblog on the server over the same files (FILES: their paths on the server, comma-separated),
record by record on the LSN, the operation, the context, the transaction id, the page and the allocation
unit, and a BEGIN_XACT's transaction name; up to the backup's LastLSN (a data backup's tail ends there).

With --fuzzy (spec 085 D11, task 27: a backup taken under load, which RESTORE recovers and the reader
does not) a table may differ, and its fuzzy_status (mssql_backup_tables) is checked against it instead:
a table that differs from the restored one must not be 'consistent', and one that does not differ must be
(acceptance 6: every differing table flagged, no consistent table flagged). Only the rows are compared
there: a fuzzy backup may hold a row twice (a split torn by the backup, E3§3), so _mssql_rid and
_mssql_lob are not. A table differs too when a column's system type is not the restored one's (an ALTER
COLUMN in the tail: the values may compare equal across the two types). --flagged-equal names the tables
(schema.table, comma-separated) that may read 'stale' while equal: the status's known price (an index
rebuilt in the tail frees its old extents as a TRUNCATE does, backup_fuzzy). Which tables differ is the
server's timing (how far its copy was when a change was made: tail_window's holds do not decide it), so no
table is required to differ: the scenarios are checked on the committed tail_window backup.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import threading


def sql_string(s):
    return "'" + s.replace("'", "''") + "'"


def ident(s):
    return '"' + s.replace('"', '""') + '"'


def tsql_ident(s):
    # A T-SQL bracketed name: ] doubled (names.sql's dbo.[q]]t'x]).
    return "[" + s.replace("]", "]]") + "]"


QUERY_TIMEOUT = 1800  # seconds: a query still running then is stuck, its DuckDB killed


class Session:
    current = None  # the one main ends

    def __init__(self, binary, port, password, database, geometry_as="", datetime2_7_as=""):
        self.binary = binary
        self.password = password
        self.duckdb = None
        Session.current = self
        dsn = (f"Server=localhost,{port};Database={database};User Id=sa;Password={password};"
               "Encrypt=yes;TrustServerCertificate=yes")
        # No log on the console: a WARNING (a curve read as NULL, spec 093 T8) would be printed into the JSON.
        self.preamble = (".output /dev/null\n"
                         "SET enable_logging = false;\n"
                         f"ATTACH {sql_string(dsn)} AS srv (TYPE mssql, native_types false"
                         f"{', geometry_as ' + sql_string(geometry_as) if geometry_as else ''}"
                         f"{', datetime2_7_as ' + sql_string(datetime2_7_as) if datetime2_7_as else ''});\n"
                         ".output\n")

    def mask(self, text):
        return text.replace(self.password, "***") if self.password else text

    def start(self):
        """One DuckDB for every query: one login. A process a query cost 0.2 s and more of start and login each, most of
        the time of a set of many small tables. The scans read the backup the listing opened (mssql_backup_cache): a scan
        that is the first to open it is the SQL tests' to check (without the cache a chain took 4 to 5 times as long)."""
        self.errors = tempfile.TemporaryFile()
        self.queries, self.read, self.failed = 0, 0, False
        self.duckdb = subprocess.Popen([self.binary, "-no-agent"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=self.errors, text=True)
        self.duckdb.stdin.write(self.preamble + ".mode json\n")

    def close(self):
        """Ends the DuckDB: None, or what was wrong with its end (a crash as it closes its databases, or a hang)."""
        duckdb, self.duckdb = self.duckdb, None
        if duckdb is None:
            return None
        try:
            duckdb.communicate(timeout=120)
        except subprocess.TimeoutExpired:
            duckdb.kill()
            duckdb.wait()
            return "duckdb did not end within 120 s"
        # 1 after a query that failed, which its caller was told.
        if duckdb.returncode == 0 or (duckdb.returncode == 1 and self.failed):
            return None
        self.errors.seek(self.read)
        return self.mask(f"duckdb ended with {duckdb.returncode}: {self.errors.read().decode(errors='replace').strip()}")

    def query(self, statement):
        """(True, rows) or (False, the error)."""
        if self.duckdb is None:
            self.start()
        self.queries += 1
        # What the query prints ends with this line; what went wrong is on stderr, a file (a pipe not read could fill).
        end = f"-- end of query {self.queries} --"
        lines, ended = [], False
        stuck = threading.Timer(QUERY_TIMEOUT, self.duckdb.kill)
        stuck.start()
        try:
            self.duckdb.stdin.write(statement.rstrip().rstrip(";") + f"\n;\n.print {end}\n")
            self.duckdb.stdin.flush()
        except BrokenPipeError:
            pass  # it has ended: no line below
        for line in self.duckdb.stdout:
            line = line.rstrip("\n")
            if line.endswith(end):  # after the "[" of a result that failed, on its line
                lines.append(line[:-len(end)])
                ended = True
                break
            lines.append(line)
        stuck.cancel()
        code = None if ended else self.duckdb.wait()
        self.errors.seek(self.read)
        error = self.errors.read()
        self.read += len(error)
        out = "\n".join(lines).strip()
        error = error.decode(errors="replace").strip()
        if not ended:
            self.duckdb = None  # the next query starts another
            return False, self.mask(f"{error}\n{out}".strip() + f"\nduckdb ended with {code} (-9: killed, "
                                    f"by this script after {QUERY_TIMEOUT} s)")
        if error:
            self.failed = True
            if self.queries == 1 or "database has been invalidated" in error:
                self.duckdb.kill()  # the ATTACH may be what failed, or nothing more runs: the next query starts another
                self.duckdb.wait()
                self.duckdb = None
            return False, self.mask(f"{error}\n{out}".strip())
        try:
            return True, (json.loads(out) if out else [])
        except json.JSONDecodeError as e:
            # Named, not a traceback that ends every set's comparison (spec 086 PR 1).
            return False, self.mask(f"not JSON ({e}): {out[:300]!r}")


def lsn_text(value):
    """fn_dblog's spelling of an LSN given as HEADERONLY's number."""
    n = int(value)
    return f"{n // 10**15:08X}:{(n // 10**5) % 10**10:08X}:{n % 10**5:04X}"


BOUNDED = ("BOOLEAN", "TINYINT", "SMALLINT", "INTEGER", "BIGINT", "UTINYINT", "FLOAT", "DOUBLE", "DECIMAL", "DATE",
           "TIME", "TIMESTAMP")
# The server's types read as one of BOUNDED: the integers, bit, real / float, decimal / numeric, money, the dates and
# times (sys.types' system_type_id).
BOUNDED_SERVER_TYPES = {48, 52, 56, 127, 104, 59, 62, 106, 108, 60, 122, 40, 41, 61, 58, 42, 43}
COMPARISONS = ("=", "<", "<=", ">", ">=")


def check_rowgroup_bounds(session, scan, columns, where):
    """Spec 088 task 7c: a compressed rowgroup ruled out by its segment's min and max must hold no row the filter
    passes, on every server's metadata. Each numeric, date and time column is filtered by every comparison at its own
    min and max and at each compressed rowgroup's (the review of #763: a rowgroup whose metadata bound is narrower than
    its values passed while the column's extreme lay in another rowgroup): the count through the scan (rowgroups ruled
    out) against the same over the scan under a LIMIT (no filter reaches it, none ruled out). Two queries a column. A
    compressed row's _mssql_rid is 0x02 ‖ u64 rowset ‖ u32 rowgroup ‖ u32 tuple (D3): its first 13 bytes name its
    rowgroup. The failures, as lines."""
    failures = []
    for c in columns:
        if not c["decodable"] or int(c["system_type_id"]) not in BOUNDED_SERVER_TYPES:
            continue
        name = ident(c["name"])
        ok, b = session.query(
            f"SELECT min({name})::VARCHAR AS lo, max({name})::VARCHAR AS hi, typeof(any_value({name})) AS t, "
            f"(SELECT list(DISTINCT k) FROM (SELECT unnest([min({name}), max({name})])::VARCHAR AS k FROM {scan} "
            f"WHERE starts_with(hex(_mssql_rid), '02') GROUP BY left(hex(_mssql_rid), 26))) AS rowgroups "
            f"FROM {scan}")
        if not ok:
            failures.append(f"{where}: the bounds of {c['name']}: {b.splitlines()[0] if b else 'failed'}")
            continue
        t = str(b[0]["t"])
        if b[0]["lo"] is None or not t.startswith(BOUNDED) or t.startswith("TIME WITH"):
            continue
        bounds = sorted({b[0]["lo"], b[0]["hi"]} | {k for k in (b[0]["rowgroups"] or []) if k is not None})
        checks = [(bound, op) for bound in bounds for op in COMPARISONS]
        keys = [f"{name} {op} CAST({sql_string(bound)} AS {t})" for bound, op in checks]
        ok, e = session.query(
            "SELECT [" + ", ".join(f"(SELECT count(*) FROM {scan} WHERE {k})" for k in keys) + "] AS ruled, "
            "(SELECT [" + ", ".join(f"count(*) FILTER (WHERE {k})" for k in keys) + "] "
            f"FROM (SELECT {name} FROM {scan} LIMIT 9223372036854775807)) AS every")
        if not ok:
            failures.append(f"{where}: rowgroups ruled out by {c['name']}: {e.splitlines()[0] if e else 'failed'}")
            continue
        for (bound, op), ruled, every in zip(checks, e[0]["ruled"], e[0]["every"]):
            if ruled != every:
                failures.append(f"{where}: rowgroups ruled out by {c['name']} {op} {bound}: {ruled} rows read, "
                                f"{every} pass")
    return failures


def compare_log(session, args, paths):
    """mssql_backup_transaction_records against fn_dump_dblog: 0 when every record agrees."""
    server_files = [f for f in args.log.split(",") if f]
    devices = ", ".join("'" + f.replace("'", "''") + "'" for f in server_files) + ", DEFAULT" * (64 - len(server_files))
    dblog = ("SELECT [Current LSN] AS lsn, Operation AS operation, Context AS context, [Transaction ID] AS xid, "
             "[Page ID] AS page, AllocUnitId AS au, [Transaction Name] AS name "
             f"FROM fn_dump_dblog(NULL, NULL, 'DISK', {args.position}, {devices})")
    # Spec 101: the set by its position in files of several -- fn_dump_dblog's fourth argument is RESTORE's FILE.
    at = f", position := {args.position}" if args.position != 1 else ""
    ok, info = session.query(f"SELECT backup_type, last_lsn FROM mssql_backup_info({paths}{at})")
    if not ok:
        print(f"compare_rows --log: mssql_backup_info failed on {args.backup}:\n{info}")
        return 1
    last = lsn_text(info[0]["last_lsn"])
    ok, server = session.query(f"SELECT * FROM mssql_scan('srv', {sql_string(dblog)})")
    if not ok:
        print(f"compare_rows --log: fn_dump_dblog failed on {args.backup}:\n{server}")
        return 1
    ok, ours = session.query(
        f"SELECT lsn::VARCHAR AS lsn, operation, context, transaction_id AS xid, page, allocation_unit AS au, "
        f"CASE WHEN operation = 'LOP_BEGIN_XACT' THEN contents.name::VARCHAR END AS name "
        f"FROM mssql_backup_transaction_records({paths}{at})")
    if not ok:
        print(f"compare_rows --log: mssql_backup_transaction_records failed on {args.backup}:\n{ours}")
        return 1

    def server_page(p):
        if not p:
            return None
        f, n = p.split(":")
        return f"{int(f, 16)}:{int(n, 16)}"

    want = {}
    for r in server:
        # Up to 2019 the server spells an LSN's hex in lower case (00000028:000007d0:000a), from 2022 on in
        # upper case, as lsn_text does: compared, and ordered against LastLSN, in upper case. A transaction id
        # is compared in lower case, as the reader spells it.
        lsn = r["lsn"].upper()
        xid = r["xid"].lower() if r["xid"] else r["xid"]
        if lsn >= last:
            continue  # LastLSN is the next record after the backup's (HEADERONLY): not the backup's
        want[lsn] = (r["operation"], r["context"], xid if xid != "0000:00000000" else None,
                          server_page(r["page"]), int(r["au"]) if r["au"] not in (None, "") else None, r["name"])
    got = {}
    duplicates = []
    for r in ours:
        key = lsn_text(r["lsn"])
        if key in got:
            duplicates.append(key)  # the reader under test giving one record twice (review of #591)
        got[key] = (r["operation"], r["context"], r["xid"].lower() if r["xid"] else r["xid"], r["page"], int(r["au"]) if r["au"] is not None else None,
                    r["name"])
    failures = [f"{lsn}: given twice by the reader" for lsn in duplicates]
    for lsn in sorted(set(want) | set(got)):
        w, g = want.get(lsn), got.get(lsn)
        if w is None or g is None:
            failures.append(f"{lsn}: {'only ours' if w is None else 'only the server'}: {g or w}")
            continue
        fields = ["operation", "context", "transaction", "page", "allocation unit", "name"]
        for name, a, b in zip(fields, w, g):
            # The server prints no page or unit where the record names none (and some records name a unit
            # on page 0:0); only what it does print is compared.
            if name in ("page", "allocation unit") and a in (None, "0:0", 0):
                continue
            if name == "name" and not a:
                continue
            if a != b:
                failures.append(f"{lsn} {w[0]}: {name} {a!r} on the server, {b!r} here")
    print(f"compare_rows --log: {args.backup}: {len(want)} records of the server, {len(got)} here, "
          f"{len(failures)} differences")
    for f in failures[:40]:
        print(f"  FAIL {f}")
    return 1 if failures or not want else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("backup", help="the backup: a file, or its stripes comma-separated")
    parser.add_argument("--duckdb", required=True)
    parser.add_argument("--min-tables", type=int, default=1)
    parser.add_argument("--diff", default="", help="a differential to lay over the backup: its stripes comma-separated")
    parser.add_argument("--position", type=int, default=1,
                        help="spec 101: which backup set of the backup's files (RESTORE's FILE = n)")
    parser.add_argument("--diff-position", type=int, default=1,
                        help="spec 101: which backup set of the differential's files")
    parser.add_argument("--version", type=int, default=0,
                        help="spec 090 C4: a version of the history the files make (version := n; its log versions "
                             "with --recovery), the backup then every file of a chain, comma-separated")
    parser.add_argument("--as-of", default="",
                        help="spec 090 C5: a time of the history the files make (as_of := t, with --recovery), the "
                             "database RESTOREd WITH STOPAT = t")
    parser.add_argument("--log", default="",
                        help="compare the backup's log with fn_dump_dblog over these server paths (comma-separated)")
    parser.add_argument("--geometry-as", default="",
                        help="read geometry / geography as this on both sides (spec 093 T8: 'native' compares the "
                             "stored bytes, the curves included, with the server's own)")
    parser.add_argument("--datetime2-7-as", default="",
                        help="read datetime2(7) as this on both sides (spec 093 T8c: 'timestamp' compares the values "
                             "TIMESTAMP_NS cannot hold, NULL on both under the default)")
    parser.add_argument("--unrecoverable", default="",
                        help="under --recovery: the tables (schema.table, comma-separated) the set's restore mode is "
                             "allowed to name unrecoverable; any other, or one of these recovered, fails (review of "
                             "#724: the lane must not go green comparing less)")
    parser.add_argument("--recovery", action="store_true",
                        help="spec 090 restore mode: read with recovery := true, every table recovered equal to the "
                             "RESTOREd one row for row (a table recovery names unrecoverable is reported, not compared)")
    parser.add_argument("--row-counts-approximate", action="store_true",
                        help="accelerated database recovery, whose aborted rows the server counts until its cleaner "
                             "came by: a listing's row_count is compared with the rows read, not with the server's, "
                             "and may be NULL")
    parser.add_argument("--whole", default="",
                        help="tables (schema.table, comma-separated) the set must compare whole: listed, not skipped, "
                             "no column left out -- a version-gated cell that became unreadable fails, not passes with "
                             "the rest (the review of #793)")
    parser.add_argument("--events", default="",
                        help="with --diff: a file of the schema events mssql_backup_schema_changes must give between "
                             "the full and the differential, one `change_type|name|partitions` a line of the objects "
                             "not ms-shipped, ordered by name, a NULL name or partitions as NULL (spec 088 acceptance 8 "
                             "on every version: task 8's leftover)")
    parser.add_argument("--fuzzy", action="store_true",
                        help="a backup taken under load: check each table's fuzzy_status against whether it differs")
    parser.add_argument("--flagged-equal", default="",
                        help="with --fuzzy: tables (schema.table, comma-separated) that may read 'stale' while equal")
    args = parser.parse_args()
    try:
        session = Session(args.duckdb, os.environ["MSSQL_ROWS_PORT"], os.environ["MSSQL_ROWS_PASSWORD"],
                          os.environ["MSSQL_ROWS_DATABASE"], args.geometry_as, args.datetime2_7_as)
    except KeyError as e:
        sys.exit(f"compare_rows: set {e.args[0]}")
    files = [f for f in args.backup.split(",") if f]
    paths = "[" + ", ".join(sql_string(f) for f in files) + "]"
    diff = [f for f in args.diff.split(",") if f]
    # Spec 085 PR 4c: every call reads the differential over the full (a named parameter, last).
    opts = (", diff := [" + ", ".join(sql_string(f) for f in diff) + "]") if diff else ""
    # Spec 101: the sets of files of several (named parameters too, on every call).
    if args.position != 1:
        opts += f", position := {args.position}"
    if diff and args.diff_position != 1:
        opts += f", diff_position := {args.diff_position}"
    if args.version:
        opts += f", version := {args.version}"
    if args.as_of:
        opts += f", as_of := TIMESTAMP {sql_string(args.as_of)}"
    # A table's status is checked from the listing; its scan reads it whatever the status (no WARNING in the output).
    scan_opts = opts + (", fuzzy := 'ignore'" if args.fuzzy else "")
    if args.recovery:
        scan_opts = opts + ", recovery := true, fuzzy := 'error'"
    unrecoverable = []
    if args.geometry_as:
        scan_opts += f", geometry_as := {sql_string(args.geometry_as)}"
    if args.datetime2_7_as:
        scan_opts += f", datetime2_7_as := {sql_string(args.datetime2_7_as)}"

    if args.log:
        sys.exit(compare_log(session, args, paths))

    ok, tables = session.query(
        f"SELECT schema_name, table_name, is_ms_shipped, shape, decodable, reason, fuzzy_status, open_transactions, "
        f"stale_transactions, row_count, is_memory_optimized, "
        f"to_json([{{'name': c.name, 'decodable': c.decodable, 'reason': c.reason, 'system_type_id': c.system_type_id, "
        f"'duckdb_type': c.duckdb_type}} "
        f"FOR c IN columns]) AS columns "
        # The user tables, which the RESTOREd database gives through TYPE mssql (a system or internal table is
        # read through the DAC only); compare_catalog.py reads every other table whole. Change data capture's tables
        # (schema cdc, user tables the server ships: the table_kinds fixture) too, through a query of the server.
        # Restore mode (spec 090 PR 2) lists the final catalog: a table created in the tail is there, one dropped not.
        f"FROM mssql_backup_tables({paths}{opts}{', recovery := true' if args.recovery else ''}) "
        f"WHERE type = 'U' AND (NOT is_ms_shipped OR schema_name = 'cdc') ORDER BY schema_name, table_name")
    if not ok:
        sys.exit(f"compare_rows: mssql_backup_tables failed on {args.backup}:\n{tables}")

    compared, failures, rows_total, queues_compared = 0, [], 0, 0
    if args.recovery:
        # The final catalog's user tables are the RESTOREd database's, by name (a created, dropped or renamed one).
        ok, server_tables = session.query(
            "SELECT schema_name, table_name FROM mssql_scan('srv', 'SELECT SCHEMA_NAME(schema_id) AS schema_name, "
            "name AS table_name FROM sys.tables WHERE is_ms_shipped = 0')")
        if not ok:
            failures.append(f"the RESTOREd database's tables: {server_tables}")
        else:
            ours = {(t["schema_name"], t["table_name"]) for t in tables if t["is_ms_shipped"] in (False, "false")}
            theirs = {(t["schema_name"], t["table_name"]) for t in server_tables}
            for s_, t_ in sorted(ours - theirs):
                failures.append(f"{s_}.{t_}: in the recovered catalog, not in the RESTOREd database")
            for s_, t_ in sorted(theirs - ours):
                failures.append(f"{s_}.{t_}: in the RESTOREd database, not in the recovered catalog")
    statuses = {}
    whole = {t for t in args.whole.split(",") if t}
    listed = set()
    for t in tables:
        schema, table = t["schema_name"], t["table_name"]
        where = f"{schema}.{table}"
        listed.add(where)
        if t["decodable"] in (False, "false"):
            print(f"  skip {where}: {t['reason']}")
            if where in whole:
                failures.append(f"{where}: to be compared whole, and skipped: {t['reason']}")
            continue
        columns = json.loads(t["columns"]) if isinstance(t["columns"], str) else t["columns"]
        # A column under Always Encrypted (spec 101, E10) reads as its ciphertext, which the server returns to a client
        # that does not ask for its decryption: compared too, through a query (TYPE mssql reads its declared type).
        encrypted = {c["name"] for c in columns if "under Always Encrypted" in (c["reason"] or "")}
        cols = [c["name"] for c in columns if c["decodable"] and (c["reason"] is None or c["name"] in encrypted)]
        # A column the scan cannot read is left out of SELECT * and refuses a query that names it, by
        # name (owner, review of #552): checked on the first such column of each table.
        # A graph table's internal columns are left out of SELECT *, as the server leaves them, and read when named (the
        # server lets no query name them: nothing to compare).
        by_name = [c["name"] for c in columns if "read when it is named" in (c["reason"] or "")]
        if by_name:
            scan_of = f"mssql_backup_scan({paths}, {sql_string(schema)}, {sql_string(table)}{scan_opts})"
            ok, result = session.query(f"SELECT {', '.join(ident(c) for c in by_name)} FROM {scan_of} LIMIT 1")
            if not ok:
                failures.append(f"{where}: its internal columns, named, were not read: {result.splitlines()[0]}")
        columns = [c for c in columns if c["name"] not in by_name]
        unread = [c["name"] for c in columns if not c["decodable"]]
        if unread:
            scan_of = f"mssql_backup_scan({paths}, {sql_string(schema)}, {sql_string(table)}{scan_opts})"
            ok, result = session.query(f"SELECT {ident(unread[0])} FROM {scan_of} LIMIT 1")
            if ok or "is not read" not in str(result):
                failures.append(f"{where}: naming {unread[0]}, which is not read, was not refused by name")
        if args.recovery:
            # A table restore mode does not cover is bound in the copy's schema, which DDL in the tail makes another
            # than the listing's (the final catalog's): its refusal asked for first, by one row, before its columns.
            probe = f"mssql_backup_scan({paths}, {sql_string(schema)}, {sql_string(table)}{scan_opts})"
            ok, result = session.query(f"SELECT 1 AS one FROM {probe} LIMIT 1")
            if not ok and ("is unrecoverable" in str(result) or "(not recovered: " in str(result)):
                unrecoverable.append(where)
                print(f"  unrecoverable {where}: {str(result).splitlines()[0]}")
                continue
        left_out = {c["name"]: c["reason"] for c in columns if c["name"] not in cols}
        if where in whole and left_out:
            failures.append(f"{where}: to be compared whole, and columns are left out ({left_out})")
        while True:
            if not cols:
                failures.append(f"{where}: no column left to compare ({left_out})")
                break
            select = ", ".join(ident(c) for c in cols)
            scan = f"mssql_backup_scan({paths}, {sql_string(schema)}, {sql_string(table)}{scan_opts})"
            server = f"srv.{ident(schema)}.{ident(table)}"
            if t["is_ms_shipped"] in (True, "true") or encrypted:
                # Not in TYPE mssql's catalog (it lists no table the server ships): the server's own query of it.
                server = "mssql_scan('srv', " + sql_string(f"SELECT * FROM {tsql_ident(schema)}.{tsql_ident(table)}") + ")"
            ok, result = session.query(
                f"SELECT (SELECT count(*) FROM (SELECT {select} FROM {scan} EXCEPT ALL SELECT {select} FROM {server})) "
                f"AS only_backup, (SELECT count(*) FROM (SELECT {select} FROM {server} EXCEPT ALL "
                f"SELECT {select} FROM {scan})) AS only_server, (SELECT count(*) FROM {scan}) AS backup_rows, "
                f"(SELECT count(*) FROM {server}) AS server_rows")
            if not ok:
                # Restore mode names a table it cannot make exact (unrecoverable), or one it does not cover that is
                # not consistent as copied (not recovered: a guarded table, D11's status refusing it).
                if args.recovery and ("is unrecoverable" in str(result) or "(not recovered: " in str(result)):
                    unrecoverable.append(where)
                    print(f"  unrecoverable {where}: {str(result).splitlines()[0]}")
                    break
                failures.append(f"{where}: {result.splitlines()[0] if result else 'failed'}")
                break
            r = result[0]
            only_backup, only_server = int(r["only_backup"]), int(r["only_server"])
            backup_rows, server_rows = int(r["backup_rows"]), int(r["server_rows"])
            differs = (only_backup, only_server) != (0, 0) or backup_rows != server_rows
            if args.fuzzy:
                fuzzy = t["fuzzy_status"]
                statuses[fuzzy] = statuses.get(fuzzy, 0) + 1
                # The columns' system types against the restored table's.
                object_name = (tsql_ident(schema) + "." + tsql_ident(table)).replace("'", "''")
                types_sql = ("SELECT name, CAST(system_type_id AS int) AS system_type_id FROM sys.columns "
                             f"WHERE object_id = OBJECT_ID(N'{object_name}')")
                ok, server_types = session.query(f"SELECT * FROM mssql_scan('srv', {sql_string(types_sql)})")
                if not ok:
                    failures.append(f"{where}: its columns on the server: {server_types.splitlines()[0] if server_types else 'failed'}")
                    break
                backup_typed = sorted((c["name"], int(c["system_type_id"])) for c in columns)
                server_typed = sorted((c["name"], int(c["system_type_id"])) for c in server_types)
                retyped = backup_typed != server_typed
                differs = differs or retyped
                verdict = "ok"
                allowed = where in [n for n in args.flagged_equal.split(",") if n]
                if differs and fuzzy == "consistent":
                    verdict = "MISSED"
                    failures.append(f"{where}: differs from the restored table ({only_backup} rows only in the backup, "
                                    f"{only_server} only on the server) but its fuzzy_status is 'consistent'")
                elif not differs and fuzzy == "stale" and allowed:
                    verdict = "known"
                elif not differs and fuzzy != "consistent":
                    verdict = "FLAGGED"
                    failures.append(f"{where}: equal to the restored table but its fuzzy_status is '{fuzzy}' "
                                    f"({t['open_transactions']} open, {t['stale_transactions']} stale transactions)")
                print(f"  {verdict:7} {where}: {fuzzy} ({t['open_transactions']} open, {t['stale_transactions']} stale), "
                      f"{'differs' if differs else 'equal'}{' (its columns retyped)' if retyped else ''}: "
                      f"{only_backup} rows only in the backup, {only_server} only "
                      f"on the server, {backup_rows} against {server_rows} rows")
                compared += 1
                rows_total += backup_rows
                break
            status = "DIFF" if differs else "ok"
            if status != "ok":
                failures.append(f"{where}: {only_backup} rows only in the backup, {only_server} only on the server, "
                                f"{backup_rows} against {server_rows} rows")
            # Spec 101 part 2: a memory-optimized table's rows are in no page: no count of them in the catalog, no
            # %%physloc%% (error 207), and a value stored off row has no map.
            in_memory = t["is_memory_optimized"] in (True, "true")
            if in_memory and t["row_count"] is not None:
                status = "DIFF"
                failures.append(f"{where}: row_count {t['row_count']}, where a memory-optimized table's is not known")
            if args.recovery and not in_memory:
                # Spec 090 (row counts): under recovery the listing's row_count is RESTORE's (sys.partitions), the
                # count the log last set plus the rows changed after it -- not the catalog's as copied.
                object_name = (tsql_ident(schema) + "." + tsql_ident(table)).replace("'", "''")
                count_sql = ("SELECT CAST(COALESCE(SUM(row_count), 0) AS bigint) AS n FROM sys.dm_db_partition_stats "
                             f"WHERE object_id = OBJECT_ID(N'{object_name}') AND index_id IN (0, 1)")
                if t["shape"] == "columnstore":
                    # A REORGANIZE's tombstones are in dm_db_partition_stats (up to 2022): its live rowgroups instead.
                    count_sql = ("SELECT CAST(COALESCE(SUM(total_rows - COALESCE(deleted_rows, 0)), 0) AS bigint) AS n "
                                 "FROM sys.dm_db_column_store_row_group_physical_stats "
                                 f"WHERE object_id = OBJECT_ID(N'{object_name}') AND index_id = 1 AND state IN (1, 2, 3)")
                ok, counted = session.query(f"SELECT n FROM mssql_scan('srv', {sql_string(count_sql)})")
                if ok and args.row_counts_approximate:
                    # A heap's count the server's cleaner left wrong for good is the server's own (spec 090).
                    kept = t["shape"] == "heap" and t["row_count"] is not None and int(t["row_count"]) == int(counted[0]["n"])
                    if t["row_count"] is not None and int(t["row_count"]) != backup_rows and not kept:
                        status = "DIFF"
                        failures.append(f"{where}: row_count {t['row_count']}, {backup_rows} rows read")
                    elif t["row_count"] is None:
                        print(f"  note    {where}: row_count NULL here, {backup_rows} rows read, "
                              f"{counted[0]['n']} on the server")
                elif not ok or t["row_count"] is None or int(counted[0]["n"]) != int(t["row_count"]):
                    status = "DIFF"
                    failures.append(f"{where}: row_count {t['row_count']} here, "
                                    f"{counted[0]['n'] if ok else counted} on the server")
            # _mssql_rid (D8): one per row; a heap row's is 0x00 ‖ its %%physloc%% (its original place:
            # the server answers a forwarded row's stub, E1§3).
            ok, rid = session.query(f"SELECT count(DISTINCT _mssql_rid) AS rids FROM {scan}")
            rid_note = ""
            if not ok or int(rid[0]["rids"]) != backup_rows:
                status = "DIFF"
                failures.append(f"{where}: _mssql_rid is not one per row ({rid if not ok else rid[0]['rids']})")
            elif t["shape"] == "heap" and not in_memory:
                loc_sql = f"SELECT CAST(%%physloc%% AS varbinary(8)) AS loc FROM {tsql_ident(schema)}.{tsql_ident(table)}"
                physloc = f"mssql_scan('srv', {sql_string(loc_sql)})"
                ok, rid = session.query(
                    f"SELECT (SELECT count(*) FROM (SELECT _mssql_rid FROM {scan} EXCEPT ALL "
                    f"SELECT '\\x00'::BLOB || loc FROM {physloc})) AS only_backup, "
                    f"(SELECT count(*) FROM (SELECT '\\x00'::BLOB || loc FROM {physloc} EXCEPT ALL "
                    f"SELECT _mssql_rid FROM {scan})) AS only_server")
                if not ok or (int(rid[0]["only_backup"]), int(rid[0]["only_server"])) != (0, 0):
                    status = "DIFF"
                    failures.append(f"{where}: _mssql_rid against %%physloc%%: {rid if not ok else rid[0]}")
                else:
                    rid_note = ", _mssql_rid = %%physloc%%"
            # _mssql_lob (PR 3): built for every row -- every off-row value of it, projected or not -- and
            # present at least for each row the server holds a value of more than 8,000 bytes in (no such
            # value fits in a row).
            # An xml value may be compressed into its row (XML_COMPRESSION, 2022 on), DATALENGTH its size uncompressed:
            # it says nothing of its place there.
            xml_wrapped = any(c["system_type_id"] in (241, "241") for c in columns)
            if xml_wrapped:
                ok, wrapped = session.query("SELECT * FROM mssql_scan('srv', " + sql_string(
                    "SELECT name FROM sys.all_columns WHERE object_id = OBJECT_ID('sys.partitions') AND name = 'xml_compression'")
                    + ")")
                xml_wrapped = bool(ok and wrapped)
            if xml_wrapped:
                ok, wrapped = session.query("SELECT * FROM mssql_scan('srv', " + sql_string(
                    "SELECT count(*) AS n FROM sys.partitions WHERE xml_compression = 1 AND index_id < 2 AND object_id = "
                    f"OBJECT_ID(N'{(tsql_ident(schema) + '.' + tsql_ident(table)).replace(chr(39), chr(39) * 2)}')") + ")")
                xml_wrapped = bool(ok) and int(wrapped[0]["n"]) > 0
            readable = [c["name"] for c in columns
                        if c["decodable"] and not (xml_wrapped and c["system_type_id"] in (241, "241"))]
            long_sql = (f"SELECT count(*) AS n FROM {tsql_ident(schema)}.{tsql_ident(table)} WHERE " +
                        " OR ".join(f"DATALENGTH({tsql_ident(c)}) > 8000" for c in readable)) if readable else None
            if t["shape"] == "columnstore" and not in_memory:
                # Spec 088 D3: a compressed row (_mssql_rid 0x02...) has no page and no map; a delta store's
                # (0x03...) is a rowstore row, its off-row values mapped (review of #712) -- but none past 8,000
                # bytes: that one is a blob container of the columnstore's LOB unit, no tree of the value (measured,
                # columnstore_more's cs_long), so the server's lengths give no least number of maps
                # (mssql_backup_columnstore_more.test pins them by value).
                ok, lob = session.query(
                    f"SELECT count(*) AS n, count(_mssql_lob) AS maps, "
                    f"count(_mssql_lob) FILTER (WHERE starts_with(hex(_mssql_rid), '02')) AS compressed_maps "
                    f"FROM {scan}")
                ok_long, long_rows = ok, [{"n": 0}]
                if ok and int(lob[0]["compressed_maps"]) > 0:
                    status = "DIFF"
                    failures.append(f"{where}: _mssql_lob in {lob[0]['compressed_maps']} compressed rows, which "
                                    f"have none")
                ruled_out = check_rowgroup_bounds(session, scan, columns, where)
                if ruled_out:
                    status = "DIFF"
                    failures.extend(ruled_out)
            else:
                ok, lob = session.query(f"SELECT count(*) AS n, count(_mssql_lob) AS maps FROM {scan}")
                ok_long, long_rows = (session.query(f"SELECT n FROM mssql_scan('srv', {sql_string(long_sql)})")
                                      if long_sql and not in_memory else (True, [{"n": 0}]))
                if in_memory and ok and int(lob[0]["maps"]) != 0:
                    status = "DIFF"
                    failures.append(f"{where}: _mssql_lob in {lob[0]['maps']} memory-optimized rows, which have none")
            lob_note = ""
            if not ok or not ok_long:
                status = "DIFF"
                error = lob if not ok else long_rows
                failures.append(f"{where}: _mssql_lob: {error.splitlines()[0] if error else 'failed'}")
            elif int(lob[0]["n"]) != backup_rows or int(lob[0]["maps"]) < int(long_rows[0]["n"]):
                status = "DIFF"
                failures.append(f"{where}: _mssql_lob in {lob[0]['maps']} rows, where the server holds "
                                f"{long_rows[0]['n']} rows with a value past 8,000 bytes")
            elif int(lob[0]["maps"]) > 0:
                lob_note = f", {lob[0]['maps']} rows with values off row"
            note = f"; left out: {', '.join(sorted(left_out))}" if left_out else ""
            print(f"  {status:4} {where}: {backup_rows} rows, {len(cols)} columns{rid_note}{lob_note}{note}")
            compared += 1
            rows_total += backup_rows
            break

    # An indexed view's rows (task 16f): its unique clustered index, read as a clustered table's, against
    # the view through TYPE mssql (the same rows as WITH (NOEXPAND) in a backup at rest, typed as the
    # catalog types them); every column the scan returns, _mssql_rid one per row.
    # A log version (spec 090 C4) is read only recovered: its views too.
    view_opts = opts + (", recovery := true" if args.recovery and args.version else "")
    ok, views = session.query(f"SELECT schema_name, view_name, decodable, scan_reason FROM mssql_backup_views({paths}{view_opts}) "
                              "WHERE is_indexed ORDER BY schema_name, view_name")
    if not ok:
        sys.exit(f"compare_rows: mssql_backup_views failed on {args.backup}:\n{views}")
    # Not on a backup taken under load (--fuzzy): a view's rows may differ there, and no fuzzy status is
    # given for a view, so its exact comparison would fail where nothing is wrong (review of #591).
    for v in ([] if args.fuzzy else views):
        schema, view = v["schema_name"], v["view_name"]
        where = f"{schema}.{view} (indexed view)"
        if v["decodable"] in (False, "false"):
            print(f"  skip {where}: {v['scan_reason']}")
            continue
        scan = f"mssql_backup_scan({paths}, {sql_string(schema)}, {sql_string(view)}{scan_opts})"
        server = f"srv.{ident(schema)}.{ident(view)}"
        ok, described = session.query(f"DESCRIBE SELECT * FROM {scan}")
        ok_server, server_described = session.query(f"DESCRIBE SELECT * FROM {server}")
        if not ok or not ok_server:
            failures.append(f"{where}: {(described if not ok else server_described).splitlines()[0]}")
            continue
        if [c["column_name"] for c in described] != [c["column_name"] for c in server_described]:
            failures.append(f"{where}: the scan's columns {[c['column_name'] for c in described]} are not the "
                            f"server view's {[c['column_name'] for c in server_described]}")
            continue
        select = ", ".join(ident(c["column_name"]) for c in described)
        ok, result = session.query(
            f"SELECT (SELECT count(*) FROM (SELECT {select} FROM {scan} EXCEPT ALL SELECT {select} FROM {server})) "
            f"AS only_backup, (SELECT count(*) FROM (SELECT {select} FROM {server} EXCEPT ALL "
            f"SELECT {select} FROM {scan})) AS only_server, (SELECT count(*) FROM {scan}) AS backup_rows, "
            f"(SELECT count(*) FROM {server}) AS server_rows, (SELECT count(DISTINCT _mssql_rid) FROM {scan}) AS rids")
        if not ok:
            failures.append(f"{where}: {result.splitlines()[0] if result else 'failed'}")
            continue
        r = result[0]
        backup_rows = int(r["backup_rows"])
        status = "ok" if (int(r["only_backup"]), int(r["only_server"])) == (0, 0) and backup_rows == int(
            r["server_rows"]) and int(r["rids"]) == backup_rows else "DIFF"
        if status != "ok":
            failures.append(f"{where}: {r}")
        print(f"  {status:4} {where}: {backup_rows} rows, {len(described)} columns")
        compared += 1
        rows_total += backup_rows

    # A Service Broker queue's messages (table_kinds): its internal table, queue_messages_<object id>, against the
    # queue's own view on the RESTOREd database (object ids are kept by RESTORE). Not under load (--fuzzy) or recovery.
    # Every queue, the database's own system queues too (empty); one named in --whole is required to be compared.
    if not args.fuzzy and not args.recovery:
        ok, queues = session.query(
            f"SELECT table_name FROM mssql_backup_tables({paths}{opts}) "
            "WHERE schema_name = 'sys' AND type = 'IT' AND table_name LIKE 'queue_messages_%' ORDER BY table_name")
        if not ok:
            failures.append(f"the queues' internal tables: {queues.splitlines()[0] if queues else 'failed'}")
            queues = []
        for q in queues:
            table = q["table_name"]
            where = f"sys.{table} (queue)"
            view_sql = ("SELECT SCHEMA_NAME(q.schema_id) AS schema_name, q.name AS queue_name "
                        "FROM sys.internal_tables it JOIN sys.service_queues q ON q.object_id = it.parent_object_id "
                        f"WHERE it.name = N'{table}'")
            ok, named = session.query(f"SELECT * FROM mssql_scan('srv', {sql_string(view_sql)})")
            if not ok or len(named) != 1:
                failures.append(f"{where}: its queue on the server: {named if not ok else 'not found'}")
                continue
            queue = f"{tsql_ident(named[0]['schema_name'])}.{tsql_ident(named[0]['queue_name'])}"
            columns = ("status, priority, queuing_order, conversation_group_id, conversation_handle, "
                       "message_sequence_number, service_id, service_contract_id, message_type_id, validation")
            scan = (f"(SELECT {columns}, binary_message_body AS body FROM mssql_backup_scan({paths}, 'sys', "
                    f"{sql_string(table)}{scan_opts}))")
            server = ("mssql_scan('srv', " +
                      sql_string(f"SELECT {columns}, message_body AS body FROM {queue}") + ")")
            ok, result = session.query(
                f"SELECT (SELECT count(*) FROM (SELECT * FROM {scan} EXCEPT ALL SELECT * FROM {server})) AS only_backup, "
                f"(SELECT count(*) FROM (SELECT * FROM {server} EXCEPT ALL SELECT * FROM {scan})) AS only_server, "
                f"(SELECT count(*) FROM {scan}) AS backup_rows")
            if not ok or (int(result[0]["only_backup"]), int(result[0]["only_server"])) != (0, 0):
                failures.append(f"{where}: {result.splitlines()[0] if not ok else result[0]}")
                print(f"  DIFF {where}")
                continue
            print(f"  ok   {where}: {result[0]['backup_rows']} messages, as {queue} gives them")
            listed.add(f"{named[0]['schema_name']}.{named[0]['queue_name']}")
            queues_compared += 1  # not in `compared`, which --min-tables bounds: every database has empty system queues

    # Spec 086 acceptance 2: a compressed table <x>_row beside its uncompressed twin <x>_plain (the same rows,
    # cd.sql) reads alike, _mssql_rid included -- the key bytes are the uncompressed form's.
    # Not on a backup taken under load (--fuzzy): its tables may differ, which the status checks above judge.
    names = {} if args.fuzzy else {(t["schema_name"], t["table_name"]): t for t in tables}
    for (schema, table), t in sorted(names.items()):
        twin = names.get((schema, table[:-4] + "_plain")) if table.endswith("_row") else None
        if not twin or t["decodable"] in (False, "false") or twin["decodable"] in (False, "false"):
            continue
        where = f"{schema}.{table} against {twin['table_name']}"
        a = f"mssql_backup_scan({paths}, {sql_string(schema)}, {sql_string(table)}{scan_opts})"
        b = f"mssql_backup_scan({paths}, {sql_string(schema)}, {sql_string(twin['table_name'])}{scan_opts})"
        ok, result = session.query(
            f"SELECT (SELECT count(*) FROM (SELECT *, _mssql_rid FROM {a} EXCEPT ALL SELECT *, _mssql_rid FROM {b})) "
            f"AS only_row, (SELECT count(*) FROM (SELECT *, _mssql_rid FROM {b} EXCEPT ALL "
            f"SELECT *, _mssql_rid FROM {a})) AS only_plain")
        if not ok or (int(result[0]["only_row"]), int(result[0]["only_plain"])) != (0, 0):
            failures.append(f"{where}: {result if not ok else result[0]}")
            print(f"  DIFF {where}")
            continue
        # Review of #569: each column projected alone beside _mssql_rid, so the compressed scan converts
        # that column only (CdRow::Read's `needed`: the others are located, not read) -- and still reads
        # alike, the key columns converted for the rid though not projected.
        ok, described = session.query(f"DESCRIBE SELECT * FROM {a}")
        if not ok:
            failures.append(f"{where}: {described.splitlines()[0] if described else 'DESCRIBE failed'}")
            print(f"  DIFF {where}")
            continue
        differing = []
        for column in (c["column_name"] for c in described):
            sel = f"{ident(column)}, _mssql_rid"
            ok, result = session.query(
                f"SELECT (SELECT count(*) FROM (SELECT {sel} FROM {a} EXCEPT ALL SELECT {sel} FROM {b})) AS only_row, "
                f"(SELECT count(*) FROM (SELECT {sel} FROM {b} EXCEPT ALL SELECT {sel} FROM {a})) AS only_plain")
            if not ok or (int(result[0]["only_row"]), int(result[0]["only_plain"])) != (0, 0):
                differing.append(f"{column}: {(result.splitlines()[0] if result else 'failed') if not ok else result[0]}")
        if differing:
            failures.extend(f"{where}, projected {d}" for d in differing)
            print(f"  DIFF {where}: projected alone, {len(differing)} columns differ")
        else:
            print(f"  ok   {where}: equal, _mssql_rid included; each of {len(described)} columns alone too")

    if args.fuzzy:
        print(f"compare_rows: fuzzy_status of the tables compared: "
              f"{', '.join(f'{n} {k}' for k, n in sorted(statuses.items())) or 'none'}")
    for w in sorted(whole - listed):
        failures.append(f"{w}: to be compared whole, and not in the backup")
    if args.events:
        # The events are the reader's view of two catalogs, the same on every server version for the same script
        # (measured on 2022 and 2025; 2017 and 2019 by this check): what the importer applies before the rows.
        want = [line for line in open(args.events, encoding="utf-8").read().splitlines()
                if line and not line.startswith("#")]
        ok, events = session.query(
            "SELECT change_type || '|' || coalesce(name, 'NULL') || '|' || coalesce(CAST(partitions AS VARCHAR), 'NULL') "
            "AS e "
            f"FROM mssql_backup_schema_changes({paths}{opts}) WHERE NOT is_ms_shipped ORDER BY name, change_type")
        got = [e["e"] for e in events] if ok else None
        if got != want:
            failures.append(f"schema events: {events.splitlines()[0] if not ok and events else got}, expected {want} "
                            f"({args.events})")
        else:
            print(f"  ok   schema events: {len(got)} as {args.events} lists")
    if args.recovery:
        print(f"compare_rows: recovered (restore mode); unrecoverable, not compared: "
              f"{', '.join(unrecoverable) or 'none'}")
        allowed = {t for t in args.unrecoverable.split(",") if t}
        named = set(unrecoverable)
        for t in sorted(named - allowed):
            failures.append(f"{t}: unrecoverable, and the set's expected list does not name it")
        for t in sorted(allowed - named):
            failures.append(f"{t}: the set's expected list names it unrecoverable, and it was recovered (update the list)")
    print(f"compare_rows: {args.backup}: {compared} tables and indexed views, {rows_total} rows compared, "
          f"{queues_compared} queues, {len(failures)} failures")
    for f in failures:
        print(f"  FAIL {f}")
    if failures or compared < args.min_tables:
        sys.exit(1)


if __name__ == "__main__":
    try:
        main()
    finally:
        wrong = Session.current.close() if Session.current else None
        if wrong:
            sys.exit(f"compare_rows: {wrong}")
