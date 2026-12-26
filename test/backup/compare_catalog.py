#!/usr/bin/env python3
"""Spec 085 PR 2b: mssql_backup_tables / mssql_backup_views against the server's own catalog.

    python3 -I test/backup/compare_catalog.py --duckdb build/release/duckdb /tmp/bak/2022
    python3 -I test/backup/compare_catalog.py --duckdb build/release/duckdb s3://bucket/oracle/<key>/2019

DIR is compare_info.py's (a directory or an s3:// prefix, a DONE file naming the run's subdirectory
in the lane's layout); the sets compared are those with a golden <set>.tables.txt / .columns.txt /
.views.txt beside them (test/backup/gen/catalog_golden.sql, run by generate.sh right after the set's
backup). Per table: schema, name, object id, shape, partitions, rows, created and modified (to the
millisecond: the server rounds a datetime's 1/300 s ticks to it, TYPE mssql reads them truncated
to the microsecond); per column: id, name, type name (sql_type's base, or an alias type's name), the
type's schema (type_schema),
system type id, length, precision, scale, collation, nullable, identity, computed, sparse; per view:
object id, encrypted, and the definition's length and SHA-256 over UTF-16LE (sys.sql_modules'
nvarchar) -- the user tables, as sys.tables lists them. Every other table of the database (the system base
tables, the internal ones, the MS-shipped ones: owner, 2026-11-22, no table refused) listed readable and read
whole by the scan, its count the rowset's, and <set>.modules.txt's sysobjvalues rows among the ones read (the
table whole since spec 085 § Security's revision, 2026-11-21). Partitioning (PR 2c):
per partitioned table its function, scheme, column, parameter type, side, fanout and NEXT USED, every
boundary (as the server prints it, a datetimeoffset as its UTC instant), and every table's partitions
(filegroup, rows, compression). A full set with no
golden (one taken under a workload) is opened too: mssql_backup_tables lists it or refuses by name. Exits 1 on any
difference, or when fewer than --min-fields fields were compared.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import re
import subprocess
import sys
from datetime import datetime, timedelta

_spec = importlib.util.spec_from_file_location(
    "compare_info", os.path.join(os.path.dirname(os.path.abspath(__file__)), "compare_info.py"))
compare_info = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(compare_info)
sql_string, DuckDB = compare_info.sql_string, compare_info.DuckDB


def try_query(self, statement):
    """compare_info's DuckDB.query, but a failure is (False, its message) rather than an exit."""
    script = self.preamble + ".mode json\n" + statement.rstrip().rstrip(";") + ";\n"
    run = subprocess.run([self.binary, "-no-agent", "-bail"], input=script, capture_output=True, text=True)
    return run.returncode == 0, (run.stdout if run.returncode == 0 else run.stderr + run.stdout)


DuckDB.try_query = try_query


# sqlcmd's own lines among a golden's rows: "(N rows affected)" (a golden written without NOCOUNT), and the ANSI
# warning an aggregate over a NULL writes (the views query, beside a memory-optimized table's clustered columnstore:
# spec 101 part 2).
SQLCMD_NOISE = re.compile(r"\(\d+ rows? affected\)|Warning: Null value is eliminated by an aggregate or other SET operation\.")


def parse_golden(text):
    """compare_info's, with sqlcmd's own lines dropped (SQLCMD_NOISE)."""
    return compare_info.parse_golden(
        "\n".join(line for line in text.splitlines() if not SQLCMD_NOISE.fullmatch(line.strip())))


class Comparison:
    def __init__(self):
        self.fields = 0
        self.differences = []
        self.skipped = []

    def skip(self, what):
        self.skipped.append(what)

    def check(self, where, field, ours, theirs):
        self.fields += 1
        if ours != theirs:
            self.differences.append(f"{where}: {field}: reader {ours!r}, server {theirs!r}")


def millis(ts):
    """A DuckDB TIMESTAMP's text rounded to the millisecond, as CONVERT(varchar(23), d, 121) prints it."""
    if ts is None:
        return None
    t = datetime.strptime(ts if "." in ts else ts + ".0", "%Y-%m-%d %H:%M:%S.%f") + timedelta(microseconds=500)
    return t.strftime("%Y-%m-%d %H:%M:%S.") + f"{t.microsecond // 1000:03d}"


def flag(v):
    return None if v is None else ("1" if v in ("true", "1") else "0")


def keyed(rows, *names):
    out = {}
    for r in rows:
        k = tuple(r[n] for n in names)
        if k in out:
            sys.exit(f"compare_catalog: {k} twice")
        out[k] = r
    return out


def compare_keys(c, what, ours, theirs):
    c.fields += 1
    if set(ours) != set(theirs):
        c.differences.append(f"{what}: reader only {sorted(set(ours) - set(theirs))}, "
                             f"server only {sorted(set(theirs) - set(ours))}")


def fraction7(text):
    """A 'YYYY-MM-DD hh:mm:ss[.f]' or 'hh:mm:ss[.f]' with its fraction padded to 7 digits."""
    head, _, frac = text.partition(".")
    return head + "." + (frac + "0000000")[:7]


def blob_hex(text):
    """DuckDB's BLOB text (printable bytes as themselves, the others as \\xNN) as 0x hex, upper case."""
    out, i = [], 0
    while i < len(text):
        if text.startswith("\\x", i):
            out.append(int(text[i + 2:i + 4], 16))
            i += 4
        else:
            out.append(ord(text[i]))
            i += 1
    return "0x" + "".join(f"{b:02X}" for b in out)


def boundary_text(base_type, ours):
    """Our boundary (a VARIANT's text, TimeZone UTC) as catalog_golden.sql prints the server's."""
    if ours is None:
        return None
    if base_type == "datetime":
        return millis(ours)
    if base_type in ("datetime2", "smalldatetime", "time"):
        text = fraction7(ours)
        return text[:23] if base_type == "smalldatetime" else text
    if base_type == "datetimeoffset":
        return ours  # compared as instants below
    if base_type in ("varbinary", "binary"):
        return blob_hex(ours)
    if base_type in ("char", "nchar"):
        return ours.rstrip(" ")  # compared without the padding (the golden's is right-padded)
    if base_type == "bit":
        return {"true": "1", "false": "0"}.get(ours, ours)
    return ours


def utc_instant(text):
    """'YYYY-MM-DD hh:mm:ss[.f] +hh:mm' (the server) or '... +00' / '+00:00' (DuckDB, UTC) as UTC."""
    m = re.fullmatch(r"(\S+ \S+?)\s*([+-])(\d\d)(?::?(\d\d))?", text.strip())
    stamp, sign, hh, mm = m.group(1), m.group(2), int(m.group(3)), int(m.group(4) or 0)
    t = datetime.strptime(fraction7(stamp)[:26], "%Y-%m-%d %H:%M:%S.%f")
    offset = timedelta(hours=hh, minutes=mm) * (1 if sign == "+" else -1)
    return (t - offset).strftime("%Y-%m-%d %H:%M:%S.%f") + fraction7(stamp)[26:]


def declaration(type_name, max_length, precision, scale):
    """The golden's parameter type as SqlTypeText declares it (a system type with its arguments)."""
    n = int(max_length)
    if type_name in ("varbinary", "varchar", "binary", "char"):
        return f"{type_name}({'max' if n < 0 else n})"
    if type_name in ("nvarchar", "nchar"):
        return f"{type_name}({'max' if n < 0 else n // 2})"
    if type_name in ("decimal", "numeric"):
        return f"{type_name}({precision},{scale})"
    if type_name in ("time", "datetime2", "datetimeoffset"):
        return f"{type_name}({scale})"
    return type_name


def compare_partitioning(c, db, name, arg, texts):
    """partitioning / boundaries / partitions against <set>.partitioning / .boundaries / .partitions."""
    ours = keyed(db.query(
        "SELECT schema_name, table_name, partitioning.function_name, partitioning.scheme_name, "
        "partitioning.column_name, partitioning.column_id::VARCHAR AS column_id, partitioning.parameter_type, "
        "partitioning.range_right::VARCHAR AS range_right, partition_count::VARCHAR AS fanout, "
        "partitioning.next_used, partitioning.reason, partitioning.destinations::VARCHAR[] AS destinations "
        f"FROM mssql_backup_tables({arg}) WHERE partitioning IS NOT NULL"), "schema_name", "table_name")
    theirs = keyed(parse_golden(texts[f"{name}.partitioning.txt"]), "schema_name", "table_name")
    compare_keys(c, f"{name}: partitioned tables", ours, theirs)
    for k in sorted(set(ours) & set(theirs)):
        o, t = ours[k], theirs[k]
        where = f"{name}: {'.'.join(k)} partitioning"
        for field in ("function_name", "scheme_name", "column_name", "column_id", "fanout", "next_used"):
            c.check(where, field, o[field], t[field])
        c.check(where, "parameter_type", o["parameter_type"],
                declaration(t["parameter_type"], t["max_length"], t["precision"], t["scale"]))
        c.check(where, "range_right", flag(o["range_right"]), t["range_right"])
        c.check(where, "reason", o["reason"], None)

    # Each partition's destination in the scheme against the server's (sys.destination_data_spaces).
    filegroups = {}
    for r in parse_golden(texts[f"{name}.partitions.txt"]):
        filegroups.setdefault((r["schema_name"], r["table_name"]), {})[int(r["partition_number"])] = r["filegroup"]
    for k in sorted(set(ours) & set(theirs)):
        expected = [filegroups.get(k, {}).get(i) for i in range(1, int(theirs[k]["fanout"]) + 1)]
        c.check(f"{name}: {'.'.join(k)} partitioning", "destinations", ours[k]["destinations"], expected)

    golden = parse_golden(texts[f"{name}.boundaries.txt"])
    base_types = {(r["schema_name"], r["table_name"], r["boundary_id"]): r["base_type"] for r in golden}
    theirs = {(r["schema_name"], r["table_name"], r["boundary_id"]): r["value_text"] for r in golden}
    ours = {}
    for r in db.query(
            "SET TimeZone = 'UTC'; SELECT schema_name, table_name, i::VARCHAR AS i, b::VARCHAR AS b FROM "
            "(SELECT schema_name, table_name, unnest(partitioning.boundaries) AS b, "
            "generate_subscripts(partitioning.boundaries, 1) AS i "
            f"FROM mssql_backup_tables({arg}) WHERE partitioning IS NOT NULL)"):
        key = (r["schema_name"], r["table_name"], r["i"])
        ours[key] = boundary_text(base_types.get(key), r["b"])
    compare_keys(c, f"{name}: boundaries", ours, theirs)
    for k in sorted(set(ours) & set(theirs)):
        o, t = ours[k], theirs[k]
        if base_types[k] == "datetimeoffset":
            o, t = utc_instant(o), utc_instant(t)
        elif base_types[k] in ("char", "nchar"):
            t = t.rstrip(" ")
        elif base_types[k] in ("float", "real"):
            o, t = float(o), float(t)  # the same double, whatever its notation
        c.check(f"{name}: {'.'.join(k[:2])} boundary {k[2]}", base_types[k], o, t)

    ours = keyed(db.query(
        "SELECT schema_name, table_name, p.partition_number::VARCHAR AS partition_number, p.filegroup, "
        "p.rows::VARCHAR AS rows, upper(p.compression) AS compression, shape, in_memory FROM "
        "(SELECT schema_name, table_name, shape, is_memory_optimized::VARCHAR AS in_memory, unnest(partitions) AS p "
        f"FROM mssql_backup_tables({arg}) "
        f"WHERE {USER_TABLE})"),
        "schema_name", "table_name", "partition_number")
    theirs = keyed(parse_golden(texts[f"{name}.partitions.txt"]), "schema_name", "table_name", "partition_number")
    compare_keys(c, f"{name}: partitions", ours, theirs)
    for k in sorted(set(ours) & set(theirs)):
        for field in ("filegroup", "rows", "compression"):
            if field == "rows" and ours[k]["shape"] == "columnstore":
                c.skip(f"{name}: {'.'.join(k)} rows (a clustered columnstore: tombstone delta stores, spec 088)")
                continue
            if field == "rows" and ours[k]["in_memory"] == "true" and ours[k]["rows"] is None:
                c.skip(f"{name}: {'.'.join(k)} rows (a memory-optimized table: its rows not counted in the catalog)")
                continue
            if field == "filegroup" and ours[k]["in_memory"] == "true" and theirs[k]["filegroup"] is None:
                # The golden's partitions query joins FG filegroups only (catalog_golden.sql): its FX filegroup, NULL.
                c.skip(f"{name}: {'.'.join(k)} filegroup (a memory-optimized table's, FX: not in the golden's query)")
                continue
            c.check(f"{name}: {'.'.join(k)}", field, ours[k][field], theirs[k][field])


# sys.types' names of the system types by system_type_id: the type an alias is declared over
# (mssql_backup_columns' system_type, task 16d). CLR types (240) are named by their user type, not here.
SYSTEM_TYPE_NAMES = {
    34: "image", 35: "text", 36: "uniqueidentifier", 40: "date", 41: "time", 42: "datetime2",
    43: "datetimeoffset", 48: "tinyint", 52: "smallint", 56: "int", 58: "smalldatetime", 59: "real",
    60: "money", 61: "datetime", 62: "float", 98: "sql_variant", 99: "ntext", 104: "bit", 106: "decimal",
    108: "numeric", 122: "smallmoney", 127: "bigint", 165: "varbinary", 167: "varchar", 173: "binary",
    175: "char", 189: "timestamp", 231: "nvarchar", 239: "nchar", 241: "xml",
}


# A user table, as sys.tables lists the golden's (is_ms_shipped = 0): what the server's catalog is compared on.
USER_TABLE = "type = 'U' AND NOT is_ms_shipped"


INDEX_TYPES = {"0": "heap", "1": "clustered", "2": "nonclustered", "3": "xml", "4": "spatial",
               "5": "clustered columnstore", "6": "nonclustered columnstore", "7": "nonclustered hash"}


def compare_indexes(c, db, name, arg, texts):
    """mssql_backup_indexes (spec 089 PR 1b): every index of a user table as sys.indexes and sys.index_columns list
    it -- type, flags, key columns in key order with their direction, included columns. A set generated before
    the indexes golden existed has none."""
    if f"{name}.indexes.txt" not in texts:
        return
    rows = db.query(
        "SELECT schema_name, table_name, index_id::VARCHAR AS index_id, index_name, type, "
        "is_unique::VARCHAR AS is_unique, is_primary_key::VARCHAR AS is_primary_key, "
        "is_unique_constraint::VARCHAR AS is_unique_constraint, has_filter::VARCHAR AS has_filter, "
        "is_disabled::VARCHAR AS is_disabled, is_hypothetical::VARCHAR AS is_hypothetical, "
        "array_to_string(list_transform(key_columns, lambda k: k.column_id::VARCHAR || "
        "CASE WHEN k.is_descending THEN ' desc' ELSE '' END), ',') AS key_columns, "
        "array_to_string(list_transform(included_columns, lambda k: k.column_id::VARCHAR), ',') AS included_columns "
        f"FROM mssql_backup_indexes({arg}) WHERE (schema_name, table_name) IN "
        f"(SELECT schema_name, table_name FROM mssql_backup_tables({arg}) WHERE {USER_TABLE})")
    ours = keyed(rows, "schema_name", "table_name", "index_id")
    theirs = keyed(parse_golden(texts[f"{name}.indexes.txt"]), "schema_name", "table_name", "index_id")
    compare_keys(c, f"{name}: indexes", ours, theirs)
    for k in sorted(set(ours) & set(theirs), key=lambda k: (k[0], k[1], int(k[2]))):
        o, t = ours[k], theirs[k]
        where = f"{name}: {k[0]}.{k[1]} index {k[2]}"
        c.check(where, "index_name", o["index_name"], t["index_name"])
        c.check(where, "type", o["type"], INDEX_TYPES.get(t["type"], "type " + str(t["type"])))
        for field in ("is_unique", "is_primary_key", "is_unique_constraint", "has_filter", "is_disabled",
                      "is_hypothetical"):
            c.check(where, field, flag(o[field]), t[field])
        for field in ("key_columns", "included_columns"):
            c.check(where, field, o[field] or None, t[field])


def holds_versions(db, arg):
    """Accelerated database recovery: rows of aborted transactions may lie on the pages, counted by the server."""
    listed = db.query(f"SELECT 1 AS n FROM mssql_backup_tables({arg}) WHERE table_name = 'persistent_version_store'")
    if not listed:
        return False
    return int(db.query(f"SELECT count(*) AS n FROM mssql_backup_scan({arg}, 'sys', 'persistent_version_store')")[0]["n"]) > 0


def compare_set(c, db, name, arg, texts):
    tables = db.query("SELECT schema_name, table_name, object_id::VARCHAR AS object_id, shape, "
                      "partition_count::VARCHAR AS partition_count, row_count::VARCHAR AS row_count, "
                      "is_memory_optimized::VARCHAR AS in_memory, "
                      f"created::VARCHAR AS created, modified::VARCHAR AS modified FROM mssql_backup_tables({arg}) "
                      f"WHERE {USER_TABLE}")
    columns = db.query("SELECT schema_name, table_name, c.column_id::VARCHAR AS column_id, c.name, c.sql_type, "
                       "c.type_schema, "
                       "c.system_type_id::VARCHAR AS system_type_id, c.max_length::VARCHAR AS max_length, "
                       "c.precision::VARCHAR AS precision, c.scale::VARCHAR AS scale, c.collation, "
                       "c.is_nullable::VARCHAR AS is_nullable, c.is_identity::VARCHAR AS is_identity, "
                       "c.is_computed::VARCHAR AS is_computed, c.is_sparse::VARCHAR AS is_sparse "
                       f"FROM (SELECT schema_name, table_name, unnest(columns) AS c FROM mssql_backup_tables({arg}) "
                       f"WHERE {USER_TABLE})")
    listed = db.query("SELECT schema_name, table_name, column_id::VARCHAR AS column_id, column_name, sql_type, "
                      f"type_schema, system_type FROM mssql_backup_columns({arg}) WHERE (schema_name, table_name) IN "
                      f"(SELECT schema_name, table_name FROM mssql_backup_tables({arg}) WHERE {USER_TABLE})")
    views = db.query("SELECT schema_name, view_name, object_id::VARCHAR AS object_id, "
                     "is_encrypted::VARCHAR AS is_encrypted, definition, reason, is_indexed::VARCHAR AS is_indexed, "
                     f"row_count::VARCHAR AS row_count FROM mssql_backup_views({arg})")

    version_store = holds_versions(db, arg)
    ours = keyed(tables, "schema_name", "table_name")
    theirs = keyed(parse_golden(texts[f"{name}.tables.txt"]), "schema_name", "table_name")
    compare_keys(c, f"{name}: tables", ours, theirs)
    for k in sorted(set(ours) & set(theirs)):
        o, t = ours[k], theirs[k]
        where = f"{name}: {'.'.join(k)}"
        for field in ("object_id", "shape", "partition_count", "row_count"):
            # A clustered columnstore's count includes the delta stores the tuple mover has not dropped yet
            # (tombstones): SQL Server 2022's sys.partitions counts them too, 2025's does not, and only the
            # rowgroup metadata (spec 088) tells them apart -- not compared until then (owner, #551).
            if field == "row_count" and o["shape"] == "columnstore":
                c.skip(f"{where} row_count (a clustered columnstore: tombstone delta stores, spec 088)")
                continue
            if field == "row_count" and o["in_memory"] == "true" and o["row_count"] is None:
                c.skip(f"{where} row_count (a memory-optimized table: its rows not counted in the catalog)")
                continue
            if field == "row_count" and o["row_count"] is None and version_store:
                c.skip(f"{where} row_count (accelerated database recovery: aborted transactions' rows may be on its pages)")
                continue
            c.check(where, field, o[field], t[field])
        for field in ("created", "modified"):
            c.check(where, field, millis(o[field]), t[field])

    ours = keyed(columns, "schema_name", "table_name", "column_id")
    theirs = keyed(parse_golden(texts[f"{name}.columns.txt"]), "schema_name", "table_name", "column_id")
    compare_keys(c, f"{name}: columns", ours, theirs)
    for k in sorted(set(ours) & set(theirs), key=lambda k: (k[0], k[1], int(k[2]))):
        o, t = ours[k], theirs[k]
        where = f"{name}: {'.'.join(k)}"
        c.check(where, "name", o["name"], t["column_name"])
        c.check(where, "type_name", re.sub(r"\(.*\)$", "", o["sql_type"]), t["type_name"])
        c.check(where, "type_schema", o["type_schema"], t["type_schema"])
        for field in ("system_type_id", "max_length", "precision", "scale"):
            c.check(where, field, o[field], t[field])
        c.check(where, "collation", o["collation"], t["collation_name"])
        for field in ("is_nullable", "is_identity", "is_computed", "is_sparse"):
            c.check(where, field, flag(o[field]), t[field])

    # mssql_backup_columns: the same columns as mssql_backup_tables' lists, the same sql_type, and the
    # system type underneath (an alias type's base) as the server declares it.
    listing = keyed(listed, "schema_name", "table_name", "column_id")
    compare_keys(c, f"{name}: mssql_backup_columns", listing, theirs)
    for k in sorted(set(listing) & set(theirs), key=lambda k: (k[0], k[1], int(k[2]))):
        o, t = listing[k], theirs[k]
        where = f"{name}: {'.'.join(k)} (mssql_backup_columns)"
        c.check(where, "column_name", o["column_name"], t["column_name"])
        c.check(where, "sql_type", o["sql_type"], ours[k]["sql_type"] if k in ours else None)
        c.check(where, "type_schema", o["type_schema"], t["type_schema"])
        base = SYSTEM_TYPE_NAMES.get(int(t["system_type_id"]))
        if base is None:
            c.skip(f"{where} system_type (system type {t['system_type_id']}: a CLR or unlisted type)")
            continue
        c.check(where, "system_type", o["system_type"],
                declaration(base, t["max_length"], t["precision"], t["scale"]))

    ours = keyed(views, "schema_name", "view_name")
    theirs = keyed(parse_golden(texts[f"{name}.views.txt"]), "schema_name", "view_name")
    compare_keys(c, f"{name}: views", ours, theirs)
    for k in sorted(set(ours) & set(theirs)):
        o, t = ours[k], theirs[k]
        where = f"{name}: view {'.'.join(k)}"
        c.check(where, "object_id", o["object_id"], t["object_id"])
        c.check(where, "is_encrypted", flag(o["is_encrypted"]), t["is_encrypted"])
        if "is_indexed" in t:  # goldens made before task 16f have none
            c.check(where, "is_indexed", flag(o["is_indexed"]), t["is_indexed"])
            if version_store and o["row_count"] is None and flag(o["is_indexed"]) == "1":
                c.skip(f"{where} row_count (accelerated database recovery: aborted transactions' rows may be on its pages)")
            else:
                c.check(where, "row_count", o["row_count"], t["row_count"])
        c.check(where, "reason", o["reason"], None)
        if o["definition"] is None:
            c.check(where, "definition", (None, None), (t["definition_length"], t["definition_sha256"]))
            continue
        utf16 = o["definition"].encode("utf-16-le")
        c.check(where, "definition length", str(len(utf16) // 2), t["definition_length"])
        c.check(where, "definition SHA-256", hashlib.sha256(utf16).hexdigest().upper(), t["definition_sha256"])

    compare_partitioning(c, db, name, arg, texts)
    compare_indexes(c, db, name, arg, texts)

    # mssql_backup_schemas (PR 2d): every schema sys.schemas lists, by id, with the tables and views
    # counted against the listings above. A set generated before the schemas golden existed has none.
    if f"{name}.schemas.txt" in texts:
        schemas = db.query("SELECT schema_id::VARCHAR AS schema_id, schema_name, table_count::VARCHAR AS table_count, "
                           f"view_count::VARCHAR AS view_count FROM mssql_backup_schemas({arg})")
        every = db.query(f"SELECT schema_name FROM mssql_backup_tables({arg})")
        ours = keyed(schemas, "schema_id")
        theirs = keyed(parse_golden(texts[f"{name}.schemas.txt"]), "schema_id")
        compare_keys(c, f"{name}: schemas", ours, theirs)
        for k in sorted(set(ours) & set(theirs), key=lambda k: int(k[0])):
            o = ours[k]
            where = f"{name}: schema {k[0]}"
            c.check(where, "schema_name", o["schema_name"], theirs[k]["schema_name"])
            # Every table of the schema, whoever made it (the tables of schema sys too): the listing's own count.
            c.check(where, "table_count", o["table_count"],
                    str(sum(1 for t in every if t["schema_name"] == o["schema_name"])))
            c.check(where, "view_count", o["view_count"],
                    str(sum(1 for v in views if v["schema_name"] == o["schema_name"])))

    # Every other table of the database -- the system base tables, the internal ones, the MS-shipped ones --
    # is listed readable and reads whole through the scan, as a user table (owner, 2026-11-22: no table
    # refused; an xtype or a storage form a version adds fails here), its count the rowset's; and
    # sysobjvalues holds every row the server's catalog views name.
    listed = db.query("SELECT schema_name, table_name, decodable::VARCHAR AS decodable, reason, "
                      f"row_count::VARCHAR AS row_count FROM mssql_backup_tables({arg}) WHERE NOT ({USER_TABLE})")
    c.check(f"{name}: system tables", "lists sys.sysschobjs",
            any((r["schema_name"], r["table_name"]) == ("sys", "sysschobjs") for r in listed), True)
    for r in listed:
        c.check(f"{name}: {r['schema_name']}.{r['table_name']}", "decodable", r["decodable"], "true")
    readable = [r for r in listed if r["decodable"] == "true"]
    # Every table in one statement: one DuckDB process rather than one a table (each call still opens the backup).
    served = {(r["s"], r["t"]): r["n"] for r in db.query(" UNION ALL ".join(
        f"SELECT {sql_string(r['schema_name'])} AS s, {sql_string(r['table_name'])} AS t, count(*)::VARCHAR AS n "
        f"FROM mssql_backup_scan({arg}, {sql_string(r['schema_name'])}, {sql_string(r['table_name'])})"
        for r in readable))} if readable else {}
    version_store = int(served.get(("sys", "persistent_version_store")) or 0) > 0
    for r in readable:
        where = f"{name}: {r['schema_name']}.{r['table_name']}"
        n = served.get((r["schema_name"], r["table_name"]))
        if r["row_count"] is None:
            # The count is a statistic: a negative one (an upgraded database until DBCC UPDATEUSAGE) or a
            # sum past int64 lists it NULL. The table must still read whole; there is no count to compare.
            c.check(where, "read", n is not None, True)
            c.skip(f"{where} rows (row_count unknown: a negative partition count or a sum past int64)")
            continue
        if version_store and r["table_name"] == "persistent_version_store":
            c.check(where, "read", n is not None, True)
            c.skip(f"{where} rows (the version store: its stored count is not kept)")
            continue
        c.check(where, "rows", n, r["row_count"])
    # main() requires <set>.modules.txt beside .tables.txt.
    ours = {(r["valclass"], r["objid"], r["subobjid"]) for r in db.query(
        "SELECT DISTINCT valclass::VARCHAR AS valclass, objid::VARCHAR AS objid, subobjid::VARCHAR AS subobjid "
        f"FROM mssql_backup_catalog({arg}, 'sysobjvalues')")}
    theirs = {(r["valclass"], r["objid"], r["subobjid"]) for r in parse_golden(texts[f"{name}.modules.txt"])}
    c.check(f"{name}: mssql_backup_catalog sysobjvalues", "rows the catalog views name, missing",
            sorted(theirs - ours), [])


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("dir", help="a directory or an s3:// prefix holding sets.txt")
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--min-fields", type=int, default=300)
    parser.add_argument("--require-done", action="store_true",
                        help="the lane's layout: fail, naming DIR, when DIR/DONE is missing")
    args = parser.parse_args()
    base = args.dir.rstrip("/")
    db = DuckDB(args.duckdb, base)

    done = db.query(f"SELECT content FROM read_text({sql_string(base + '/DONE*')})")
    if not done and args.require_done:
        sys.exit(f"compare_catalog: not stored: no DONE under {base} (its generate leg failed or never ran)")
    if done:
        run_dir = done[0]["content"].strip()
        if not run_dir or "/" in run_dir or run_dir.startswith("."):
            sys.exit(f"compare_catalog: {base}/DONE names {run_dir!r}, not a subdirectory")
        base = f"{base}/{run_dir}"
    texts = {os.path.basename(r["filename"]): r["content"]
             for r in db.query(f"SELECT filename, content FROM read_text({sql_string(base + '/*.txt')})")}
    if "sets.txt" not in texts:
        sys.exit(f"compare_catalog: no sets.txt in {base}")
    sets = [line.split("|") for line in texts["sets.txt"].splitlines() if line.strip()]
    # Spec 101: a set by its position in files of several (positions.txt, name|n); every other set is the first.
    positions = dict(line.split("|") for line in texts.get("positions.txt", "").splitlines() if line.strip())

    c = Comparison()
    compared = 0
    for name, file_list in sets:
        if f"{name}.tables.txt" not in texts:
            # No golden (a backup taken under a workload, a differential, a log): a full's catalog is
            # still opened -- it lists (a page of sysobjvalues / sysseobjvalues that became live while
            # the backup ran named on the objects that need it), or is refused by name for such a page
            # of a base table the model is built from --, never a crash or an unnamed error.
            arg = "[" + ", ".join(sql_string(f"{base}/{f}") for f in file_list.split(",")) + "]"
            if positions.get(name, "1") != "1":
                arg += f", position := {int(positions[name])}"
            kind = db.query(f"SELECT backup_type FROM mssql_backup_info({arg})")[0]["backup_type"]
            if kind == "full":
                for function in ("mssql_backup_tables", "mssql_backup_views", "mssql_backup_indexes"):
                    ok, out = db.try_query(f"SELECT count(*)::VARCHAR AS n FROM {function}({arg})")
                    # A refusal for a page of sysobjvalues / sysseobjvalues would be a regression: the
                    # model names those on the objects that need them.
                    refused = ("became live while the backup ran" in out and "(reading sysobjvalues)" not in out
                               and "(reading sysseobjvalues)" not in out)
                    c.check(f"{name}: {function} (no golden)", "lists or refuses by name", ok or refused, True)
                # How often a table that is not the user's reads dirty or stale under a workload (review of
                # #607: mssql_backup_catalog under fuzzy := 'error' refuses those): said, not checked.
                ok, out = db.try_query(
                    "SELECT type, coalesce(fuzzy_status, 'unknown') AS status, count(*)::VARCHAR AS n, "
                    "string_agg(CASE WHEN fuzzy_status IS DISTINCT FROM 'consistent' THEN table_name END, ', ' "
                    "ORDER BY table_name) AS tables "
                    f"FROM mssql_backup_tables({arg}) WHERE type <> 'U' GROUP BY ALL ORDER BY ALL")
                if ok:
                    print(f"compare_catalog: {name}: fuzzy status of the tables not the user's: " +
                          ", ".join(f"{r['type']} {r['status']} {r['n']}" + (f" ({r['tables']})" if r['tables'] else "")
                                    for r in json.loads(out or "[]")))
                else:
                    print(f"compare_catalog: {name}: fuzzy status of the tables not the user's not read: "
                          f"{(out or 'failed').splitlines()[0]}")
            continue
        for kind in ("columns", "views", "modules", "partitioning", "boundaries", "partitions"):
            if f"{name}.{kind}.txt" not in texts:
                sys.exit(f"compare_catalog: {name}.{kind}.txt missing in {base}")
        files = [f"{base}/{f}" for f in file_list.split(",")]
        compare_set(c, db, name, "[" + ", ".join(sql_string(f) for f in files) + "]", texts)
        compared += 1

    for d in c.differences:
        print(d)
    if c.skipped:
        print(f"compare_catalog: {len(c.skipped)} fields not compared, by rule: " + "; ".join(sorted(set(
            s.split(":", 1)[1].strip() for s in c.skipped))))
    print(f"compare_catalog: {compared} backup sets, {c.fields} fields compared, "
          f"{len(c.differences)} differences ({base})")
    if c.differences:
        sys.exit(1)
    if c.fields < args.min_fields:
        sys.exit(f"compare_catalog: only {c.fields} fields compared, fewer than --min-fields {args.min_fields}")


if __name__ == "__main__":
    main()
