"""Spec 089 task 7: what the design assumes of DuckLake, checked on DuckDB 2.0.1 + ducklake 08089b16."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import duckdb

from t7_lib import fresh, q, section, attempt

# ---------------------------------------------------------------- A. versions
section("A. versions")
con = duckdb.connect()
con.execute("LOAD ducklake")
print("  ", q(con, "SELECT version()"), q(con, "SELECT extension_version FROM duckdb_extensions() WHERE extension_name='ducklake'"))

# ---------------------------------------------------------------- B. promotion (D5)
section("B. type changes (D5): ALTER COLUMN SET DATA TYPE on a table with rows in Parquet and inlined")
CASES = [
    # (sql server change, old duckdb type, new duckdb type, value literal)
    ("tinyint -> smallint", "UTINYINT", "SMALLINT", "200"),
    ("tinyint -> int", "UTINYINT", "INTEGER", "200"),
    ("smallint -> int", "SMALLINT", "INTEGER", "-300"),
    ("int -> bigint", "INTEGER", "BIGINT", "-2000000000"),
    ("int -> decimal(10,0)", "INTEGER", "DECIMAL(10,0)", "-2000000000"),
    ("int -> decimal(12,2)", "INTEGER", "DECIMAL(12,2)", "-2000000000"),
    ("int -> float(53)", "INTEGER", "DOUBLE", "-2000000000"),
    ("int -> real", "INTEGER", "FLOAT", "16777217"),
    ("bigint -> decimal(19,0)", "BIGINT", "DECIMAL(19,0)", "9000000000000000000"),
    ("bigint -> float(53)", "BIGINT", "DOUBLE", "9007199254740993"),
    ("decimal(10,2) -> decimal(12,2)", "DECIMAL(10,2)", "DECIMAL(12,2)", "12345678.91"),
    ("decimal(10,2) -> decimal(12,4)", "DECIMAL(10,2)", "DECIMAL(12,4)", "12345678.91"),
    ("decimal(10,2) -> decimal(10,4)", "DECIMAL(10,2)", "DECIMAL(10,4)", "123456.91"),
    ("decimal(18,2) -> decimal(19,2)", "DECIMAL(18,2)", "DECIMAL(19,2)", "1234567890123456.78"),
    ("decimal(18,2) -> decimal(38,2)", "DECIMAL(18,2)", "DECIMAL(38,2)", "1234567890123456.78"),
    ("decimal(4,0) -> decimal(9,0)", "DECIMAL(4,0)", "DECIMAL(9,0)", "1234"),
    ("smallmoney -> money", "DECIMAL(10,4)", "DECIMAL(19,4)", "214748.3647"),
    ("decimal(10,2) -> float(53)", "DECIMAL(10,2)", "DOUBLE", "12345678.91"),
    ("real -> float(53)", "FLOAT", "DOUBLE", "1.5"),
    ("bit -> int", "BOOLEAN", "INTEGER", "true"),
    ("bit -> tinyint", "BOOLEAN", "UTINYINT", "true"),
    ("date -> datetime2(6)", "DATE", "TIMESTAMP", "'2024-02-29'"),
    ("datetime2(3) -> datetime2(7)", "TIMESTAMP", "TIMESTAMP_NS", "'2024-02-29 12:34:56.789'"),
    ("date -> datetime2(7)", "DATE", "TIMESTAMP_NS", "'2024-02-29'"),
    ("datetime2 -> datetimeoffset", "TIMESTAMP", "TIMESTAMPTZ", "'2024-02-29 12:34:56'"),
    ("date -> datetimeoffset", "DATE", "TIMESTAMPTZ", "'2024-02-29'"),
    ("datetime2(7) -> datetimeoffset", "TIMESTAMP_NS", "TIMESTAMPTZ", "'2024-02-29 12:34:56.1234567'"),
    ("decimal(10,2) -> decimal(11,4)", "DECIMAL(10,2)", "DECIMAL(11,4)", "1234567.91"),
    ("time(3) -> time(7)  (same TIME)", "TIME", "TIME", "'12:34:56.789'"),
    ("int -> varchar", "INTEGER", "VARCHAR", "42"),
    ("uniqueidentifier -> varchar", "UUID", "VARCHAR", "'7d4bd1b2-0c5e-4a3e-9a63-1f0f1d2a5b6c'"),
    ("varchar -> int", "VARCHAR", "INTEGER", "'42'"),
    ("bigint -> int (narrowing)", "BIGINT", "INTEGER", "42"),
    ("datetime2(7) -> datetime2(6)", "TIMESTAMP_NS", "TIMESTAMP", "'2024-02-29 12:34:56.1234567'"),
    ("binary -> varchar", "BLOB", "VARCHAR", "'\\x41\\x42'::BLOB"),
]
for inline in (0, 100):
    print(f"  -- inlining limit {inline} ({'rows in Parquet' if inline == 0 else 'rows inlined'})")
    for i, (label, old, new, lit) in enumerate(CASES):
        con, d = fresh(f"promo_{inline}_{i}", inline=inline)
        try:
            con.execute(f"CREATE TABLE lake.t (k INTEGER, c {old})")
            con.execute(f"INSERT INTO lake.t VALUES (1, {lit}::{old})")
            before = q(con, "SELECT c::VARCHAR FROM lake.t")[0][0]
            try:
                con.execute(f"ALTER TABLE lake.t ALTER COLUMN c SET DATA TYPE {new}")
            except Exception as e:
                print(f"     refused  {label:34s} {old} -> {new}: {str(e).splitlines()[0][:150]}")
                continue
            con.execute(f"INSERT INTO lake.t VALUES (2, {lit}::{old}::{new})")
            rows = q(con, "SELECT k, c::VARCHAR, typeof(c) FROM lake.t ORDER BY k")
            v1 = q(con, "SELECT c::VARCHAR, typeof(c) FROM lake.t AT (VERSION => 2)")
            print(f"     ACCEPTED {label:34s} {old} -> {new}: before {before!r}, after {rows}, at v2 {v1}")
        except Exception as e:
            print(f"     ERROR    {label:34s}: {type(e).__name__}: {str(e).splitlines()[0][:150]}")
        finally:
            con.close()

# ---------------------------------------------------------------- C. MERGE / DELETE / UPDATE over inlined data (D3, D7)
section("C. D3's statements over inlined data, Parquet data, and both")
for mode in ("inlined", "parquet", "mixed"):
    inline = {"inlined": 1000, "parquet": 0, "mixed": 1000}[mode]
    con, d = fresh(f"merge_{mode}", inline=inline)
    con.execute("CREATE TABLE lake.t (k INTEGER, v VARCHAR, _mssql_deleted_at TIMESTAMP)")
    if mode == "mixed":
        con.execute("CALL lake.set_option('data_inlining_row_limit', 0)")
        con.execute("INSERT INTO lake.t SELECT i, 'v' || i, NULL FROM range(1, 6) r(i)")  # 1..5 in Parquet
        con.execute("CALL lake.set_option('data_inlining_row_limit', 1000)")
        con.execute("INSERT INTO lake.t SELECT i, 'v' || i, NULL FROM range(6, 11) r(i)")  # 6..10 inlined
    else:
        con.execute("INSERT INTO lake.t SELECT i, 'v' || i, NULL FROM range(1, 11) r(i)")
    files = q(con, "SELECT count(*) FROM ducklake_list_files('lake', 't')")[0][0]
    # step: delete 2, 7 (mirror), archive 3, 8 (accumulate), update 4, 9, equal-value 5, 10, insert 11, 12
    con.execute("BEGIN")
    con.execute("DELETE FROM lake.t WHERE k IN (2, 7) AND _mssql_deleted_at IS NULL")
    con.execute("UPDATE lake.t SET _mssql_deleted_at = TIMESTAMP '2026-12-18 10:00:00' WHERE k IN (3, 8) AND _mssql_deleted_at IS NULL")
    con.execute("""
        MERGE INTO lake.t USING (VALUES (4, 'v4*'), (9, 'v9*'), (5, 'v5'), (10, 'v10'), (11, 'v11'), (12, 'v12')) s(k, v)
        ON t.k = s.k AND t._mssql_deleted_at IS NULL
        WHEN MATCHED AND t.v IS DISTINCT FROM s.v THEN UPDATE SET v = s.v
        WHEN NOT MATCHED THEN INSERT (k, v) VALUES (s.k, s.v)""")
    con.execute("COMMIT")
    got = q(con, "SELECT k, v, _mssql_deleted_at IS NOT NULL FROM lake.t ORDER BY k")
    want = [(1, 'v1', False), (3, 'v3', True), (4, 'v4*', False), (5, 'v5', False), (6, 'v6', False),
            (8, 'v8', True), (9, 'v9*', False), (10, 'v10', False), (11, 'v11', False), (12, 'v12', False)]
    snaps = q(con, "SELECT snapshot_id, changes FROM ducklake_snapshots('lake') ORDER BY snapshot_id DESC LIMIT 1")
    # a key purged earlier and used again: the archived row must not match
    con.execute("""
        MERGE INTO lake.t USING (VALUES (3, 'new3')) s(k, v)
        ON t.k = s.k AND t._mssql_deleted_at IS NULL
        WHEN MATCHED AND t.v IS DISTINCT FROM s.v THEN UPDATE SET v = s.v
        WHEN NOT MATCHED THEN INSERT (k, v) VALUES (s.k, s.v)""")
    got3 = q(con, "SELECT k, v, _mssql_deleted_at IS NOT NULL FROM lake.t WHERE k = 3 ORDER BY 3 DESC")
    print(f"  {mode:8s} files before step={files}; one step == want: {got == want}; step snapshot {snaps}")
    if got != want:
        print("     got ", got)
    print(f"           reused key 3 next step: {got3}")
    con.close()

# ---------------------------------------------------------------- D. conflicts (D13)
section("D. two transactions on one lake (D13)")


def two(inline, setup, a_sql, b_sql, label, b_first=True):
    con, d = fresh(f"conf_{label.replace(' ', '_')}_{inline}", inline=inline)
    for s in setup:
        con.execute(s)
    a = con.cursor()
    b = con.cursor()
    a.execute("BEGIN")
    for s in a_sql:
        a.execute(s)
    b.execute("BEGIN")
    for s in b_sql:
        b.execute(s)
    snap = lambda: q(con.cursor(), "SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")[0][0]
    before = snap()
    out = []
    for name, cur in (("B", b), ("A", a)) if b_first else (("A", a), ("B", b)):
        try:
            cur.execute("COMMIT")
            out.append(f"{name} committed")
        except Exception as e:
            out.append(f"{name} refused ({str(e).splitlines()[0][:140]})")
            try:
                cur.execute("ROLLBACK")
            except Exception:
                pass
    made = snap() - before
    print(f"  inline={inline:<4d} {label:52s}: " + "; ".join(out) + f"  [{made} snapshot(s)]")
    con.close()


SETUP = [
    "CREATE TABLE lake.config (k VARCHAR, last_backup_set VARCHAR, counter BIGINT)",
    "INSERT INTO lake.config VALUES ('head', 'bs0', 0)",
    "CREATE TABLE lake.t1 (k INTEGER, v VARCHAR)",
    "CREATE TABLE lake.t2 (k INTEGER, v VARCHAR)",
    "INSERT INTO lake.t1 SELECT i, 'x' FROM range(0, 4) r(i)",
    "INSERT INTO lake.t1 SELECT i, 'x' FROM range(4, 7) r(i)",
    "INSERT INTO lake.t1 SELECT i, 'x' FROM range(7, 10) r(i)",
    "INSERT INTO lake.t2 SELECT i, 'x' FROM range(10) r(i)",
]
HEAD = "UPDATE lake.config SET last_backup_set = '{bs}', counter = counter + 1 WHERE k = 'head'"
for inline in (0, 1000):
    two(inline, SETUP, ["INSERT INTO lake.t1 VALUES (100, 'a')"], ["INSERT INTO lake.t1 VALUES (200, 'b')"],
        "insert vs insert, same table")
    two(inline, SETUP, ["DELETE FROM lake.t1 WHERE k = 1"], ["INSERT INTO lake.t1 VALUES (200, 'b')"],
        "delete vs insert, same table")
    two(inline, SETUP, ["DELETE FROM lake.t1 WHERE k = 1"], ["DELETE FROM lake.t1 WHERE k = 2"],
        "delete vs delete, same table, other rows")
    two(inline, SETUP, [HEAD.format(bs='bs1')], [HEAD.format(bs='bs1')],
        "head vs head (two no-op steps)")
    two(inline, SETUP, [HEAD.format(bs='bs1'), "INSERT INTO lake.t1 VALUES (100, 'a')"],
        [HEAD.format(bs='bs1'), "INSERT INTO lake.t2 VALUES (100, 'a')"],
        "head + t1 vs head + t2")
    two(inline, SETUP, [HEAD.format(bs='bs1'), "DELETE FROM lake.t1 WHERE k = 1"],
        ["CALL ducklake_merge_adjacent_files('lake')"], "applier step vs merge_adjacent_files")
    two(inline, SETUP, [HEAD.format(bs='bs1'), "DELETE FROM lake.t1 WHERE k = 1"],
        ["CALL ducklake_flush_inlined_data('lake')"], "applier step vs flush_inlined_data")
    two(inline, SETUP, [HEAD.format(bs='bs1'), "INSERT INTO lake.t1 VALUES (100, 'a')"],
        ["ALTER TABLE lake.t1 SET PARTITIONED BY (k)"], "applier insert vs partition ALTER")
    two(inline, SETUP, [HEAD.format(bs='bs1'), "INSERT INTO lake.t1 VALUES (100, 'a')"],
        ["COMMENT ON TABLE lake.t1 IS 'mine'"], "applier insert vs COMMENT ON TABLE")
    two(inline, SETUP, [HEAD.format(bs='bs1'), "INSERT INTO lake.t1 VALUES (100, 'a')"],
        ["ALTER TABLE lake.t1 RENAME TO t1_renamed"], "applier insert vs table rename")

# ---------------------------------------------------------------- E. GEOMETRY with a CRS (D6)
section("E. GEOMETRY('OGC:CRS84') through DuckLake (D6)")
for inline in (0, 1000):
    con, d = fresh(f"geom_{inline}", inline=inline)
    def run():
        con.execute("CREATE TABLE lake.g (k INTEGER, g GEOMETRY('OGC:CRS84'), p GEOMETRY)")
        con.execute("INSERT INTO lake.g VALUES (1, 'POINT(30 10)'::GEOMETRY('OGC:CRS84'), 'POINT(1 2)'::GEOMETRY), "
                    "(2, 'POLYGON((0 0, 1 0, 1 1, 0 0))'::GEOMETRY('OGC:CRS84'), NULL)")
        r1 = q(con, "SELECT column_name, column_type FROM (DESCRIBE lake.g)")
        r2 = q(con, "SELECT k, g::VARCHAR, typeof(g) FROM lake.g ORDER BY k")
        con.execute("DETACH lake")
        con.execute(f"ATTACH 'ducklake:{d}/meta.ducklake' AS lake")
        r3 = q(con, "SELECT column_name, column_type FROM (DESCRIBE lake.g)")
        r4 = q(con, "SELECT k, g::VARCHAR, typeof(g) FROM lake.g ORDER BY k")
        return f"\n       describe {r1}\n       rows {r2}\n       after re-attach {r3}\n       rows {r4}"
    attempt(f"inline={inline}", run)
    con.close()

# ---------------------------------------------------------------- F. VARIANT and JSON (D6)
section("F. VARIANT and JSON round trips (D6)")
VALS = ["42::INTEGER", "'text'", "3.25::DECIMAL(9,2)", "TIMESTAMP '2024-02-29 12:34:56.123456'",
        "'7d4bd1b2-0c5e-4a3e-9a63-1f0f1d2a5b6c'::UUID", "'\\x00\\xff'::BLOB", "{'a': 1, 'b': [1, 2]}",
        "NULL::INTEGER", "1.5::DOUBLE", "DATE '2024-02-29'", "TIME '12:34:56.789'", "true",
        "12345678901234567890123::HUGEINT", "INTERVAL 3 DAY"]
for inline in (0, 1000):
    con, d = fresh(f"variant_{inline}", inline=inline)
    def run():
        con.execute("CREATE TABLE lake.v (k INTEGER, v VARIANT, j JSON)")
        refused = []
        for i, lit in enumerate(VALS):
            try:
                con.execute(f"INSERT INTO lake.v VALUES ({i}, ({lit})::VARIANT, to_json({lit}))")
            except Exception as e:
                refused.append((lit, str(e).splitlines()[0][:110]))
        con.execute("DETACH lake")
        con.execute(f"ATTACH 'ducklake:{d}/meta.ducklake' AS lake")
        back = q(con, "SELECT k, v::VARCHAR, variant_typeof(v), j::VARCHAR FROM lake.v ORDER BY k")
        want = []
        for i, lit in enumerate(VALS):
            if any(r[0] == lit for r in refused):
                continue
            want.append(q(con, f"SELECT {i}, (({lit})::VARIANT)::VARCHAR, variant_typeof(({lit})::VARIANT), to_json({lit})::VARCHAR")[0])
        diffs = [(w, b) for w, b in zip(want, back) if w != b]
        types = q(con, "SELECT column_name, column_type FROM (DESCRIBE lake.v)")
        return (f"{len(VALS)} values, {len(refused)} refused, {len(diffs)} differ; describe {types}"
                + "".join(f"\n       refused {r}" for r in refused)
                + "".join(f"\n       want {w}\n       got  {b}" for w, b in diffs))
    attempt(f"inline={inline}", run)
    con.close()

# ---------------------------------------------------------------- G. encrypted lake (DQ-28)
section("G. an encrypted lake: D3's statements, then re-attach")
con, d = fresh("encrypted", inline=0, encrypted=True)
def run_enc():
    con.execute("CREATE TABLE lake.t (k INTEGER, v VARCHAR, _mssql_deleted_at TIMESTAMP)")
    con.execute("INSERT INTO lake.t SELECT i, 'v' || i, NULL FROM range(1, 11) r(i)")
    con.execute("DELETE FROM lake.t WHERE k = 2")
    con.execute("UPDATE lake.t SET _mssql_deleted_at = now() WHERE k = 3")
    con.execute("MERGE INTO lake.t USING (VALUES (4, 'v4*'), (11, 'v11')) s(k, v) ON t.k = s.k "
                "WHEN MATCHED THEN UPDATE SET v = s.v WHEN NOT MATCHED THEN INSERT (k, v) VALUES (s.k, s.v)")
    con.execute("CALL ducklake_merge_adjacent_files('lake')")
    con.execute("DETACH lake")
    con.execute(f"ATTACH 'ducklake:{d}/meta.ducklake' AS lake")
    rows = q(con, "SELECT count(*), count(_mssql_deleted_at), max(v) FILTER (WHERE k = 4) FROM lake.t")
    magic = []
    for root, _, files in os.walk(os.path.join(d, "data")):
        for f in files:
            with open(os.path.join(root, f), "rb") as fh:
                fh.seek(-4, 2)
                magic.append(fh.read(4))
    return f"rows {rows}; file trailers {sorted(set(magic))}"
attempt("encrypted lake", run_enc)
con.close()

# ---------------------------------------------------------------- H. the snapshot log's change names (D13 foreign writes)
section("H. ducklake_snapshots().changes for each kind of write (D13)")
con, d = fresh("changes", inline=10)
steps = [
    ("create", "CREATE TABLE lake.t (k INTEGER, v VARCHAR)"),
    ("insert inlined", "INSERT INTO lake.t VALUES (1, 'a'), (2, 'b')"),
    ("insert parquet", "INSERT INTO lake.t SELECT i, 'x' FROM range(100, 200) r(i)"),
    ("delete inlined", "DELETE FROM lake.t WHERE k = 1"),
    ("delete parquet", "DELETE FROM lake.t WHERE k = 150"),
    ("update", "UPDATE lake.t SET v = 'c' WHERE k = 2"),
    ("partition", "ALTER TABLE lake.t SET PARTITIONED BY (k)"),
    ("sort", "ALTER TABLE lake.t SET SORTED BY (k)"),
    ("comment table", "COMMENT ON TABLE lake.t IS 'x'"),
    ("comment column", "COMMENT ON COLUMN lake.t.v IS 'x'"),
    ("add column", "ALTER TABLE lake.t ADD COLUMN w INTEGER"),
    ("rename column", "ALTER TABLE lake.t RENAME COLUMN w TO w2"),
    ("type change", "ALTER TABLE lake.t ALTER COLUMN w2 SET DATA TYPE BIGINT"),
    ("set not null", "ALTER TABLE lake.t ALTER COLUMN k SET NOT NULL"),
    ("drop not null", "ALTER TABLE lake.t ALTER COLUMN k DROP NOT NULL"),
    ("set default", "ALTER TABLE lake.t ALTER COLUMN v SET DEFAULT 'd'"),
    ("drop column", "ALTER TABLE lake.t DROP COLUMN w2"),
    ("rename table", "ALTER TABLE lake.t RENAME TO t2"),
    ("flush inlined", "CALL ducklake_flush_inlined_data('lake')"),
    ("insert parquet 2", "INSERT INTO lake.t2 SELECT i, 'y' FROM range(300, 400) r(i)"),
    ("merge adjacent", "CALL ducklake_merge_adjacent_files('lake')"),
    ("delete many", "DELETE FROM lake.t2 WHERE k BETWEEN 300 AND 390"),
    ("rewrite deletes", "CALL ducklake_rewrite_data_files('lake', 't2', delete_threshold => 0.1)"),
    ("set option", "CALL lake.set_option('parquet_compression', 'zstd', table_name => 't2')"),
    ("drop table", "DROP TABLE lake.t2"),
]
for label, sql in steps:
    try:
        before = q(con, "SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")[0][0]
        con.execute(sql)
        s, ch = q(con, "SELECT snapshot_id, changes FROM ducklake_snapshots('lake') ORDER BY snapshot_id DESC LIMIT 1")[0]
        print(f"  {label:18s} " + (str(ch) if s != before else "(no snapshot)"))
    except Exception as e:
        print(f"  {label:18s} ERROR {str(e).splitlines()[0][:150]}")
con.close()
print("\ndone")
