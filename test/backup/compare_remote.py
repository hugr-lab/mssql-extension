#!/usr/bin/env python3
"""Spec 085 task 25: the backup functions read through object storage answer as they do over local files.

    python3 -I test/backup/compare_remote.py --duckdb cli/duckdb --local test/data/backup \\
        --remote s3://backups/samples --remote https://localhost:9000/backups/samples

LOCAL is a directory of the committed samples (test/data/backup: sets.txt, the backups, and the
directories of other databases beside them, each with a sets.txt of its own); each REMOTE holds the same
files under the same names (an s3:// prefix, or an http(s):// one the files are served under, read by
range requests). Every statement below is run with LOCAL's paths and with each REMOTE's, through one
DuckDB build (httpfs linked in: the oracle lane's), and the answers must be equal, a path in them read
as LOCAL's. The statements: mssql_backup_info of each set; the listings of each full, and of the full
with its differential; each table's rows (a count and a hash over every column and the virtual ones);
mssql_backup_table_changes and _schema_changes of the overlays; and over s3:// (a glob needs a listing:
http has none) a history attached from a glob, its snapshots and each version's rows. Last, the backup files a
DuckLake import is done with are deleted from the bucket (cleanup_check: a build with DuckLake linked in, or its
extension installed).

Credentials come from the environment, reach DuckDB on its stdin and are never printed:
MSSQL_S3_KEY_ID, MSSQL_S3_SECRET, MSSQL_S3_ENDPOINT (host:port) for s3://; MSSQL_CA_CERT_FILE, when set,
is the certificate httpfs trusts (a test server's own, self-signed) and https is used for both.
Exits 1 on any difference -- a differential that lies over no full beside it, or a state with no table
read, counts as one: the comparisons must not shrink unseen -- or when fewer than --min-statements
comparisons were made.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile


def sql_string(s):
    return "'" + s.replace("'", "''") + "'"


class DuckDB:
    def __init__(self, binary):
        self.binary = binary
        self.secrets = []
        lines = [".output /dev/null"]
        ca = os.environ.get("MSSQL_CA_CERT_FILE")
        if ca:
            lines.append(f"SET ca_cert_file = {sql_string(ca)};")
        key, secret, endpoint = (os.environ.get(n) for n in ("MSSQL_S3_KEY_ID", "MSSQL_S3_SECRET",
                                                               "MSSQL_S3_ENDPOINT"))
        if key and secret and endpoint:
            self.secrets = [v for s in (key, secret) if s for v in {s, s.replace("'", "''")}]
            # One option a line: a parser error echoes the line it stopped on, never the key's.
            lines += ["CREATE SECRET remote_backups (TYPE s3,", f"KEY_ID {sql_string(key)},",
                      f"SECRET {sql_string(secret)},", f"ENDPOINT {sql_string(endpoint)},",
                      f"USE_SSL {'true' if ca else 'false'},", "REGION 'us-east-1', URL_STYLE 'path');"]
        lines.append(".output")
        self.preamble = "\n".join(lines) + "\n"
        self.warnings = []

    def add_backup_keys(self, local, remotes):
        """Spec 087: one mssql_backup_key secret per <name>.cer with a <name>.pvk in a samples directory that has a
        pvk_password (the committed encryption samples: test-only keys), scoped to that directory locally and in
        every remote, so each backup is read with its key wherever it is read from."""
        lines = [".output /dev/null"]
        n = 0
        for sub in sorted(d for d in os.listdir(local) if os.path.isfile(os.path.join(local, d, "pvk_password"))):
            base = os.path.join(local, sub)
            with open(os.path.join(base, "pvk_password")) as f:
                password = f.read().strip()
            self.secrets += [v for v in {password, password.replace("'", "''")} if v]
            scopes = [base + "/"] + [r.rstrip("/") + "/" + sub + "/" for r in remotes]
            scope_list = "[" + ", ".join(sql_string(x) for x in scopes) + "]"
            for cer in sorted(f for f in os.listdir(base) if f.endswith(".cer")):
                pvk = cer[:-4] + ".pvk"
                if not os.path.isfile(os.path.join(base, pvk)):
                    continue
                lines += [f"CREATE SECRET backup_key_{n} (TYPE mssql_backup_key,",
                          f"CERTIFICATE {sql_string(os.path.join(base, cer))},",
                          f"PRIVATE_KEY {sql_string(os.path.join(base, pvk))},",
                          f"PASSWORD {sql_string(password)},", f"SCOPE {scope_list});"]
                n += 1
        lines.append(".output")
        if n:
            self.preamble += "\n".join(lines) + "\n"

    def mask(self, text):
        for s in sorted(self.secrets, key=len, reverse=True):
            text = text.replace(s, "***")
        return text

    def query(self, statement, setup=""):
        """The rows of one statement (a list of dicts), or the error's first line; `setup` runs before it,
        its output dropped."""
        script = self.preamble + (f".output /dev/null\n{setup}\n.output\n" if setup else "") + ".mode json\n" + \
            statement.rstrip().rstrip(";") + ";\n"
        self.warnings = []
        run = subprocess.run([self.binary, "-no-agent", "-bail"], input=script, capture_output=True, text=True)
        if run.returncode != 0:
            first = next((line for line in run.stderr.splitlines() if line.strip()), "(no message)")
            return "ERROR: " + self.mask(first)
        # The CLI prints a WARNING (a fuzzy table's, spec 085 PR 5; a clamped max_threads) in grey, where it
        # is logged: before the rows for one from the bind, inside the JSON once its '[' is out for one from
        # the init (the fuzzy check moved there, review of #591). Every grey block is kept apart, in
        # self.warnings, so that the rows are the JSON left and the warnings are compared too.
        grey = re.compile(r"\x1b\[90m(.*?)\x1b\[0*m", re.S)
        blocks = grey.findall(run.stdout)
        text = re.sub(r"\x1b\[[0-9;]*m", "", grey.sub("", run.stdout))
        # Sorted: a scan's tasks may warn in either order.
        self.warnings = sorted(w for w in (line.strip() for b in blocks for line in b.splitlines())
                               if w and w != "WARNING:")
        out = text.strip()
        return json.loads(out) if out else []


def read_sets(path):
    """sets.txt's (name, [file, ...])."""
    sets = []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line:
                name, files = line.split("|", 1)
                sets.append((name, files.split(",")))
    return sets


def read_positions(path):
    """positions.txt's {name: n} (spec 101: a set by its position in files of several); none, every set is 1."""
    positions = {}
    if os.path.isfile(path):
        with open(path) as f:
            for line in f:
                line = line.strip()
                if line:
                    name, n = line.split("|", 1)
                    positions[name] = int(n)
    return positions


def at(template, base):
    """`template` with {P} -- always inside a SQL string literal -- the directory `base`."""
    return template.replace("{P}", base.replace("'", "''"))


def relocated(value, remote, local):
    """`value` (an answer, decoded) with each string's `remote` prefix read as `local`."""
    if isinstance(value, str):
        return value.replace(remote, local)
    if isinstance(value, list):
        return [relocated(v, remote, local) for v in value]
    if isinstance(value, dict):
        return {k: relocated(v, remote, local) for k, v in value.items()}
    return value


def statements(local):
    """(label, template[, setup, s3 only]) for every comparison, {P} a directory of the files (LOCAL or a
    REMOTE); and what the local files did not give that a comparison needs (a differential with no full
    it lies over, a state with no table read): reported as differences, so coverage cannot drop unseen."""
    out, problems = [], []
    db = DuckDB(ARGS.duckdb)
    db.add_backup_keys(local, [])
    # Each database's directory: the samples, and every directory beside them with a sets.txt.
    dirs = [""] + sorted(d + "/" for d in os.listdir(local)
                         if os.path.isfile(os.path.join(local, d, "sets.txt")))
    for sub in dirs:
        sets = read_sets(os.path.join(local, sub, "sets.txt"))
        positions = read_positions(os.path.join(local, sub, "positions.txt"))
        fulls, diffs, by_file, files_alone = [], [], False, False
        for name, files in sets:
            listed = "[" + ", ".join(sql_string("{P}/" + sub + f) for f in files) + "]"
            position = positions.get(name, 1)
            at_set = f", position := {position}" if position != 1 else ""
            out.append((f"info {sub}{name}", f"SELECT * FROM mssql_backup_info({listed}{at_set})"))
            info = db.query(at(f"SELECT backup_type, differential_base_guid::VARCHAR AS base "
                               f"FROM mssql_backup_info({listed}{at_set})", local))
            kind = info[0]["backup_type"] if isinstance(info, list) and info else None
            if kind in ("full", "partial"):
                fulls.append((name, listed, at_set))
            elif kind in ("differential", "partial differential") and info[0]["base"] is None:
                by_file = True  # its files have different bases: read over all of them, as a history (spec 101 E13)
            elif kind == "file":
                files_alone = True  # versions the logs bring several of them to (spec 101 E15), when there are any
            elif kind in ("differential", "partial differential"):
                diffs.append((name, listed, f", diff_position := {position}" if position != 1 else ""))
            elif kind is None:
                problems.append(f"info {sub}{name}: local: {info}")
        # A differential over the backup it can lie over: its base, by the backup set's GUID, a full or a
        # partial backup; any other is refused. File backups and their differentials: mssql_backup_info alone.
        pairs = [(f, None) for f in fulls]
        for d in diffs:
            bases = 0
            for f in fulls:
                probe = db.query(at(f"SELECT count(*) AS n FROM mssql_backup_tables({f[1]}{f[2]}, diff := {d[1]}{d[2]})",
                                    local))
                if isinstance(probe, list):
                    pairs.append((f, d))
                    bases += 1
            if bases == 0:
                problems.append(f"{sub}{d[0]}: a differential over none of the fulls beside it")
        if by_file or files_alone:
            every = "[" + ", ".join(sql_string("{P}/" + sub + f) for _, files in sets for f in files) + "]"
            out.append((f"snapshots {sub}", f"SELECT * FROM mssql_backup_snapshots({every}) ORDER BY snapshot_id"))
            versions = db.query(at(f"SELECT snapshot_id AS v FROM mssql_backup_snapshots({every}) "
                                   f"WHERE part_files IS NOT NULL ORDER BY 1", local))
            if by_file and (not isinstance(versions, list) or not versions):
                problems.append(f"snapshots {sub}: no version read over several backups ({versions})")
            for v in versions if isinstance(versions, list) else []:
                over = f", version := {v['v']}, recovery := true"
                tables = db.query(at(f"SELECT schema_name, table_name FROM mssql_backup_tables({every}{over}) "
                                     f"WHERE decodable AND type = 'U' ORDER BY ALL", local))
                if not isinstance(tables, list) or not tables:
                    problems.append(f"tables {sub} version {v['v']}: no table read locally ({tables})")
                for t in tables if isinstance(tables, list) else []:
                    args = f"{every}, {sql_string(t['schema_name'])}, {sql_string(t['table_name'])}{over}"
                    out.append((f"scan {sub} version {v['v']} {t['schema_name']}.{t['table_name']}",
                                f"SELECT count(*) AS n, sum(hash(x)) AS h FROM mssql_backup_scan({args}) x"))
        for (fname, flisted, fset), d in pairs:
            over = fset + (f", diff := {d[1]}{d[2]}" if d else "")
            label = fname + (f"+{d[0]}" if d else "")
            for listing in ("tables", "views", "columns", "schemas"):
                out.append((f"{listing} {sub}{label}",
                            f"SELECT * FROM mssql_backup_{listing}({flisted}{over}) ORDER BY ALL"))
            # The user tables' rows, each a statement (the listings above hold every table, those of schema sys
            # too; their rows compare_catalog.py reads whole).
            tables = db.query(at(f"SELECT schema_name, table_name, shape "
                                 f"FROM mssql_backup_tables({flisted}{over}) "
                                 f"WHERE decodable AND type = 'U' ORDER BY ALL", local))
            if not isinstance(tables, list) or not tables:
                problems.append(f"tables {sub}{label}: no table read locally ({tables})")
            for t in tables if isinstance(tables, list) else []:
                schema, table = t["schema_name"], t["table_name"]
                args = f"{flisted}, {sql_string(schema)}, {sql_string(table)}{over}"
                out.append((f"scan {sub}{label} {schema}.{table}",
                            f"SELECT count(*) AS n, sum(hash(x)) AS h FROM (SELECT *, _mssql_rid, _mssql_page, "
                            f"_mssql_page_lsn, _mssql_lob FROM mssql_backup_scan({args})) x"))
                # A clustered columnstore's row changes are refused by name until spec 088 D7 lists them (review
                # of #712: the refusal counted as a difference); its rows are compared by the scan above.
                if d and t["shape"] != "columnstore":
                    out.append((f"table_changes {sub}{label} {schema}.{table}",
                                f"SELECT change_type, count(*) AS n, sum(hash(x)) AS h FROM "
                                f"mssql_backup_table_changes({args}) x GROUP BY ALL ORDER BY ALL"))
            if d:
                out.append((f"schema_changes {sub}{label}",
                            f"SELECT * EXCLUDE (start_version, end_version) FROM "
                            f"mssql_backup_schema_changes({flisted}{over}) ORDER BY ALL"))
    # A history attached from a glob (s3 only: http has no listing): its versions, and each one's rows.
    attach = "ATTACH '{P}/*.bak' AS h (TYPE mssql_backup, history true);"
    out.append(("history snapshots", "SELECT * FROM h.snapshots() ORDER BY snapshot_id", attach, True))
    versions = db.query("SELECT max(snapshot_id) AS n FROM h.snapshots()", at(attach, local))
    count = (versions[0]["n"] or 0) if isinstance(versions, list) and versions else 0
    if count == 0:
        problems.append(f"history: no version locally ({versions})")
    for v in range(1, count + 1):
        out.append((f"history version {v}", f"SELECT count(*) AS n, sum(hash(x)) AS h FROM "
                    f"(SELECT *, _mssql_rid FROM h.dbo.items AT (VERSION => {v})) x", attach, True))
    return out, problems


def cleanup_check(db, remote):
    """Spec 089 PR 3: mssql_backup_cleanup_old_files deletes the remote files an import is done with: chain_fulls (a
    chain across two fulls) applied from a glob, then the backups before the second full listed, deleted and gone. Run
    last: it takes them out of the bucket. The problems found."""
    files = "{P}/chain_fulls/cf_*.[bt][ar][kn]"
    done = ["cf_full1.bak", "cf_log1.trn", "cf_log2.trn"]
    left = ["cf_diff2.bak", "cf_full2.bak", "cf_log3.trn", "cf_log4.trn"]
    names = "SELECT parse_filename({}) AS name FROM {} ORDER BY 1"
    call = "mssql_backup_cleanup_old_files('lake', cleanup_all := true{})"
    problems = []
    with tempfile.TemporaryDirectory() as lake:
        attach = f"ATTACH {sql_string('ducklake:' + lake + '/c.ducklake')} AS lake (DATA_PATH {sql_string(lake)});"
        apply = (attach + at(f" ATTACH '{files}' AS src (TYPE mssql_backup, history true, recovery true);", remote) +
                 " SELECT * FROM mssql_backup_apply('src', 'lake');")
        for label, statement, setup, expected in [
                ("listed", names.format("path", call.format(", dry_run := true")), apply, done),
                ("deleted", names.format("path", call.format("")), attach, done),
                ("left", at(names.format("file", f"glob('{files}')"), remote), "", left),
                ("asked again", names.format("path", call.format("")), attach, [])]:
            got = db.query(statement, setup)
            if not isinstance(got, list) or [r["name"] for r in got] != expected:
                problems.append(f"cleanup {label}: {remote}: {got} where {expected} is expected")
                break
    return problems


def validation_checks():
    """Spec 090 C3's speed-ups, PR 3b: validate_external_file_cache -- the call's and the ATTACH's -- reaches DuckDB's
    file cache. (label, setup, s3 only, check, heads only): `setup` reads once with the cache filled, turns DuckDB's
    log on and reads again; the HTTP requests of that second read (its files' HEADs only, where a glob's listing and
    the HEAD of its pattern are requests of their own) are counted and `check` says whether the count is right. A file not validated whose blocks the cache
    holds is read with no request; validated, it is asked for (a HEAD)."""
    full = sql_string("{P}/full.bak")
    log_on = "CALL enable_logging(level := 'trace', storage := 'memory');"
    info = f"SELECT count(*) FROM mssql_backup_info({full}"
    tables = f"SELECT count(*) FROM mssql_backup_tables({full}"
    attach = "ATTACH '{P}/*.bak' AS h (TYPE mssql_backup, history true@OPTION);"
    version = "SELECT count(*) FROM h.dbo.items AT (VERSION => 1);"
    none, some = (lambda n: n == 0, "none"), (lambda n: n > 0, "some")
    over = f"{full}, 'dbo', 'items', diff := {sql_string('{P}/diff.bak')}"
    changes = f"SELECT count(*) FROM mssql_backup_table_changes({over}"
    schema = f"SELECT count(*) FROM mssql_backup_schema_changes({full}, diff := {sql_string('{P}/diff.bak')}"
    glob = sql_string("{P}/*.bak")
    snapshots = f"SELECT count(*) FROM mssql_backup_snapshots({glob}"
    # A version no statement of `h` opened yet, read through `h2` first (its blocks cached): the call's value opens it
    # (the catalog's Opener, at the call's bind), not the ATTACH's.
    twice = (attach.replace("@OPTION", "") + " " + attach.replace(" AS h ", " AS h2 ").replace("@OPTION", "") +
             " SELECT count(*) FROM h2.dbo.items AT (VERSION => 1);")
    return [
        ("info := false", f"{info}); {log_on} {info}, validate_external_file_cache := false);", False, none),
        ("info := true", f"{info}); {log_on} {info}, validate_external_file_cache := true);", False, some),
        ("tables := false", f"{tables}); {log_on} {tables}, validate_external_file_cache := false);", False, none),
        ("ATTACH false", attach.replace("@OPTION", ", validate_external_file_cache false") + f" {version} {log_on} "
         f"{version}", True, none),
        ("ATTACH false, the call's := true",
         attach.replace("@OPTION", ", validate_external_file_cache false") + f" {version} {log_on} "
         "SELECT count(*) FROM mssql_backup_scan('h', 'dbo', 'items', version := 1, "
         "validate_external_file_cache := true);", True, some),
        ("ATTACH, no option", attach.replace("@OPTION", "") + f" {version} {log_on} {version}", True, some),
        ("a version first opened by a call := false", f"{twice} {log_on} SELECT count(*) FROM mssql_backup_scan("
         "'h', 'dbo', 'items', version := 1, validate_external_file_cache := false);", True, none),
        ("table_changes := false", f"{changes}); {log_on} {changes}, validate_external_file_cache := false);", False,
         none),
        ("table_changes := true", f"{changes}); {log_on} {changes}, validate_external_file_cache := true);", False,
         some),
        ("schema_changes := false", f"{schema}); {log_on} {schema}, validate_external_file_cache := false);", False,
         none),
        ("snapshots := false, HEADs", f"{snapshots}); {log_on} {snapshots}, validate_external_file_cache := false);",
         True, none, True),
        ("snapshots, HEADs", f"{snapshots}); {log_on} {snapshots});", True, some, True),
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--local", default="test/data/backup")
    parser.add_argument("--remote", action="append", required=True)
    parser.add_argument("--min-statements", type=int, default=100)
    global ARGS
    ARGS = parser.parse_args()
    local = os.path.abspath(ARGS.local)
    db = DuckDB(ARGS.duckdb)
    db.add_backup_keys(local, ARGS.remote)
    compared = 0
    kinds = {}
    entries, differences = statements(local)
    for entry in entries:
        kinds[entry[0].split()[0]] = kinds.get(entry[0].split()[0], 0) + 1
        label, template = entry[0], entry[1]
        setup = entry[2] if len(entry) > 2 else ""
        glob = len(entry) > 3 and entry[3]
        expected = db.query(at(template, local), at(setup, local))
        if not isinstance(expected, list):
            differences.append(f"{label}: local: {expected}")
            continue
        expected_text = json.dumps(expected, sort_keys=True)
        expected_warnings = db.warnings
        for remote in ARGS.remote:
            if glob and not remote.startswith("s3://"):
                continue
            remote = remote.rstrip("/")
            got = db.query(at(template, remote), at(setup, remote))
            compared += 1
            if not isinstance(got, list):
                differences.append(f"{label}: {remote}: {got}")
            elif json.dumps(relocated(got, remote, local), sort_keys=True) != expected_text:
                differences.append(f"{label}: {remote}: {json.dumps(got)[:300]} where local gives "
                                   f"{expected_text[:300]}")
            elif relocated(db.warnings, remote, local) != expected_warnings:
                differences.append(f"{label}: {remote}: warnings {db.warnings} where local gives "
                                   f"{expected_warnings}")
    requests = "SELECT count(*) AS n FROM duckdb_logs WHERE type = 'HTTP'"
    for entry in validation_checks():
        label, setup, s3_only, (check, expected) = entry[:4]
        heads = len(entry) > 4 and entry[4]
        # A glob's own requests (its listing, and the HEAD that asks whether a file has the pattern's name) are not
        # its files' checks.
        counted = requests + (" AND message LIKE '%''type'': HEAD%' AND NOT contains(message, '%2A')" if heads else "")
        kinds["validate"] = kinds.get("validate", 0) + 1
        for remote in ARGS.remote:
            if s3_only and not remote.startswith("s3://"):
                continue
            remote = remote.rstrip("/")
            got = db.query(counted, at(setup, remote))
            compared += 1
            n = got[0]["n"] if isinstance(got, list) and got else None
            if n is None or not check(n):
                differences.append(f"validate {label}: {remote}: {got} requests where {expected} are expected")
    for remote in ARGS.remote:
        if remote.startswith("s3://"):
            kinds["cleanup"] = kinds.get("cleanup", 0) + 1
            compared += 1
            differences += cleanup_check(db, remote.rstrip("/"))
    for d in differences:
        print("DIFFERENCE " + d)
    print("compare_remote: statements by kind: " + ", ".join(f"{k} {n}" for k, n in sorted(kinds.items())))
    print(f"compare_remote: {compared} comparisons over {len(ARGS.remote)} remote(s), "
          f"{len(differences)} differences")
    if differences:
        sys.exit(1)
    if compared < ARGS.min_statements:
        sys.exit(f"compare_remote: only {compared} comparisons, fewer than --min-statements "
                 f"{ARGS.min_statements}")


if __name__ == "__main__":
    main()
