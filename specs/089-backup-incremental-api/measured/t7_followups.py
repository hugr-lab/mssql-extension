"""Spec 089 task 7: follow-ups to t7_checks.py."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import duckdb
from t7_lib import fresh, q, section

# 1. TIMESTAMP -> TIMESTAMPTZ: is the old row's instant the reader's time zone?
section("1. TIMESTAMP -> TIMESTAMPTZ promotion: old rows under two readers' time zones")
for inline in (0, 100):
    con, d = fresh(f"tz_{inline}", inline=inline)
    con.execute("SET TimeZone='UTC'")
    con.execute("CREATE TABLE lake.t (k INTEGER, c TIMESTAMP)")
    con.execute("INSERT INTO lake.t VALUES (1, TIMESTAMP '2024-02-29 12:00:00')")
    con.execute("ALTER TABLE lake.t ALTER COLUMN c SET DATA TYPE TIMESTAMPTZ")
    out = []
    for tz in ("UTC", "America/New_York", "Asia/Tokyo"):
        con.execute(f"SET TimeZone='{tz}'")
        out.append((tz, q(con, "SELECT epoch(c) FROM lake.t")[0][0]))
    print(f"  inline={inline}: epoch of the old row per reader time zone {out}")
    con.close()

# 2. what an equal-value MERGE costs, per mode
section("2. D3's step: rows the step's snapshot inserted and deleted")
for mode, inline in (("inlined", 1000), ("parquet", 0)):
    con, d = fresh(f"merge2_{mode}", inline=inline)
    con.execute("CREATE TABLE lake.t (k INTEGER, v VARCHAR, _mssql_deleted_at TIMESTAMP)")
    con.execute("INSERT INTO lake.t SELECT i, 'v' || i, NULL FROM range(1, 11) r(i)")
    con.execute("""
        MERGE INTO lake.t USING (VALUES (4, 'v4*'), (5, 'v5'), (11, 'v11')) s(k, v)
        ON t.k = s.k AND t._mssql_deleted_at IS NULL
        WHEN MATCHED AND t.v IS DISTINCT FROM s.v THEN UPDATE SET v = s.v
        WHEN NOT MATCHED THEN INSERT (k, v) VALUES (s.k, s.v)""")
    s = q(con, "SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")[0][0]
    ins = q(con, f"SELECT k, v FROM ducklake_table_insertions('lake', 'main', 't', {s}, {s}) ORDER BY k")
    dels = q(con, f"SELECT k, v FROM ducklake_table_deletions('lake', 'main', 't', {s}, {s}) ORDER BY k")
    chg = q(con, f"SELECT change_type, k, v FROM ducklake_table_changes('lake', 'main', 't', {s}, {s}) ORDER BY k, change_type")
    print(f"  {mode}: inserted {ins}; deleted {dels}\n           table_changes {chg}")
    con.close()

# 3. conflicts: a compaction that rewrites the files a step deletes from; the error text
section("3. a step against a concurrent compaction of the same files; the conflict's text")


def two(label, inline, setup, a_sql, b_sql):
    con, d = fresh(f"c3_{label}", inline=inline)
    for s in setup:
        con.execute(s)
    a, b = con.cursor(), con.cursor()
    a.execute("BEGIN")
    for s in a_sql:
        a.execute(s)
    b.execute("BEGIN")
    for s in b_sql:
        b.execute(s)
    res = []
    for name, cur in (("B", b), ("A", a)):
        try:
            cur.execute("COMMIT")
            res.append(f"{name} committed")
        except Exception as e:
            res.append(f"{name} refused:\n      " + str(e).replace("\n", "\n      "))
    print(f"  {label} (inline={inline}): " + "; ".join(res))
    con.close()


MANY = ["CREATE TABLE lake.config (k VARCHAR, n BIGINT)", "INSERT INTO lake.config VALUES ('head', 0)",
        "CREATE TABLE lake.t1 (k INTEGER, v VARCHAR)"] + \
       [f"INSERT INTO lake.t1 SELECT i, 'x' FROM range({j * 10}, {j * 10 + 10}) r(i)" for j in range(5)]
two("delete_vs_merge_adjacent", 0, MANY,
    ["UPDATE lake.config SET n = n + 1 WHERE k = 'head'", "DELETE FROM lake.t1 WHERE k = 1"],
    ["CALL ducklake_merge_adjacent_files('lake')"])
two("insert_vs_merge_adjacent", 0, MANY,
    ["UPDATE lake.config SET n = n + 1 WHERE k = 'head'", "INSERT INTO lake.t1 VALUES (1000, 'y')"],
    ["CALL ducklake_merge_adjacent_files('lake')"])
two("head_vs_head", 0, MANY,
    ["UPDATE lake.config SET n = n + 1 WHERE k = 'head'"], ["UPDATE lake.config SET n = n + 1 WHERE k = 'head'"])
two("head_vs_head", 1000, MANY,
    ["UPDATE lake.config SET n = n + 1 WHERE k = 'head'"], ["UPDATE lake.config SET n = n + 1 WHERE k = 'head'"])

# 4. GEOMETRY's CRS: a DuckDB table against a DuckLake one
section("4. GEOMETRY('OGC:CRS84'): DuckDB's own table against DuckLake's")
con, d = fresh("geom2", inline=0)
con.execute("CREATE TABLE mem_g (g GEOMETRY('OGC:CRS84'))")
con.execute("INSERT INTO mem_g VALUES ('POINT(30 10)'::GEOMETRY('OGC:CRS84'))")
print("  duckdb table:   ", q(con, "SELECT column_type FROM (DESCRIBE mem_g)"), q(con, "SELECT typeof(g) FROM mem_g"))
con.execute("CREATE TABLE lake.g (g GEOMETRY('OGC:CRS84'))")
con.execute("INSERT INTO lake.g SELECT * FROM mem_g")
print("  ducklake table: ", q(con, "SELECT column_type FROM (DESCRIBE lake.g)"), q(con, "SELECT typeof(g) FROM lake.g"))
print("  ducklake_column:", q(con, "SELECT column_name, column_type FROM __ducklake_metadata_lake.ducklake_column WHERE column_name = 'g'"))
try:
    print("  ST_CRS:", q(con, "SELECT ST_CRS(g) FROM lake.g"), q(con, "SELECT ST_CRS(g) FROM mem_g"))
except Exception as e:
    print("  ST_CRS:", str(e).splitlines()[0][:150])
con.close()

# 5. VARIANT, one value at a time
section("5. VARIANT and JSON, one value at a time")
VALS = ["42::INTEGER", "'text'", "3.25::DECIMAL(9,2)", "12345678901234.5678::DECIMAL(38,4)",
        "TIMESTAMP '2024-02-29 12:34:56.123456'", "TIMESTAMP_NS '2024-02-29 12:34:56.123456789'",
        "TIMESTAMPTZ '2024-02-29 12:34:56+00'", "'7d4bd1b2-0c5e-4a3e-9a63-1f0f1d2a5b6c'::UUID",
        "'\\x00\\xff'::BLOB", "{'a': 1, 'b': [1, 2]}", "NULL::INTEGER", "1.5::DOUBLE", "1.5::FLOAT",
        "DATE '2024-02-29'", "TIME '12:34:56.789'", "true", "200::UTINYINT", "-5::TINYINT",
        "12345678901234567890123::HUGEINT", "INTERVAL 3 DAY", "[1, 2, 3]", "'2024-02-29'::DATE::VARIANT"]
for inline in (0, 1000):
    con, d = fresh(f"variant2_{inline}", inline=inline)
    con.execute("CREATE TABLE lake.v (k INTEGER, v VARIANT)")
    con.execute("CREATE TABLE lake.j (k INTEGER, j JSON)")
    bad = []
    for i, lit in enumerate(VALS):
        try:
            con.execute(f"INSERT INTO lake.v VALUES ({i}, ({lit})::VARIANT)")
        except Exception as e:
            bad.append((lit, "variant insert: " + str(e).splitlines()[0][:120]))
        try:
            con.execute(f"INSERT INTO lake.j VALUES ({i}, to_json({lit}))")
        except Exception as e:
            bad.append((lit, "json insert: " + str(e).splitlines()[0][:120]))
    con.execute("DETACH lake")
    con.execute(f"ATTACH 'ducklake:{d}/meta.ducklake' AS lake")
    for i, lit in enumerate(VALS):
        try:
            got = q(con, f"SELECT v::VARCHAR, variant_typeof(v) FROM lake.v WHERE k = {i}")
            want = q(con, f"SELECT (({lit})::VARIANT)::VARCHAR, variant_typeof(({lit})::VARIANT)")
            if got and got != want:
                bad.append((lit, f"variant want {want} got {got}"))
        except Exception as e:
            bad.append((lit, "variant read: " + str(e).splitlines()[0][:120]))
        try:
            got = q(con, f"SELECT j::VARCHAR FROM lake.j WHERE k = {i}")
            want = q(con, f"SELECT to_json({lit})::VARCHAR")
            if got and got != want:
                bad.append((lit, f"json want {want} got {got}"))
        except Exception as e:
            bad.append((lit, "json read: " + str(e).splitlines()[0][:120]))
    print(f"  inline={inline}: {len(VALS)} values; {len(bad)} problems; column types "
          f"{q(con, 'SELECT column_type FROM (DESCRIBE lake.v)')} {q(con, 'SELECT column_type FROM (DESCRIBE lake.j)')}")
    for b in bad:
        print("     ", b)
    con.close()

# 6. maintenance in the snapshot log and in DuckLake's own change feed
section("6. maintenance: snapshot changes and ducklake_table_changes over it")
con, d = fresh("maint", inline=10)
con.execute("CREATE TABLE lake.t (k INTEGER, v VARCHAR)")
con.execute("INSERT INTO lake.t VALUES (1, 'a'), (2, 'b')")             # inlined
for j in range(3):
    con.execute(f"INSERT INTO lake.t SELECT i, 'x' FROM range({100 + j * 100}, {200 + j * 100}) r(i)")  # files
con.execute("DELETE FROM lake.t WHERE k = 150")                          # inlined delete of a file row
for label, sql in (("flush", "CALL ducklake_flush_inlined_data('lake')"),
                   ("merge adjacent", "CALL ducklake_merge_adjacent_files('lake')"),
                   ("delete many", "DELETE FROM lake.t WHERE k BETWEEN 300 AND 395"),
                   ("rewrite deletes", "CALL ducklake_rewrite_data_files('lake', 't', delete_threshold => 0.1)"),
                   ("set option", "CALL lake.set_option('parquet_compression', 'zstd', table_name => 't')")):
    before = q(con, "SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")[0][0]
    con.execute(sql)
    s = q(con, "SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")[0][0]
    ch = q(con, f"SELECT changes FROM ducklake_snapshots('lake') WHERE snapshot_id = {s}")[0][0]
    raw = q(con, f"SELECT changes_made FROM __ducklake_metadata_lake.ducklake_snapshot_changes WHERE snapshot_id = {s}")
    n = q(con, f"SELECT count(*) FROM ducklake_table_changes('lake', 'main', 't', {s}, {s})")[0][0] if s != before else None
    print(f"  {label:16s} snapshot {before}->{s}; changes {ch}; changes_made {raw}; ducklake_table_changes rows {n}")
con.close()
