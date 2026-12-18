"""Spec 089 task 7: the VARIANT tags the reader gives a sql_variant (codec/variant/variant_envelope.cpp) and a JSON
value under json_as := 'variant' (codec/json/json_codec.cpp EmitDecimal), through DuckLake.

A sql_variant column holds values of many base types, so the column a step writes mixes tags. DuckLake writes a
column of one tag shredded and a mixed one unshredded, and the two accept different tags: part 1 writes each value
alone, part 2 writes them mixed, as the applier will. Each part runs with the rows in Parquet and inlined, then
flushed."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from t7_lib import fresh, q, section

# (what gives it, literal)
READER = [
    ("bit", "true"),
    ("tinyint", "200::UTINYINT"),
    ("smallint", "-300::SMALLINT"),
    ("int", "-2000000000::INTEGER"),
    ("bigint", "9000000000000000000::BIGINT"),
    ("real", "1.5::FLOAT"),
    ("float", "1.5::DOUBLE"),
    ("decimal(9,2)", "3.25::DECIMAL(9,2)"),
    ("smallmoney", "1234.5678::DECIMAL(10,4)"),
    ("decimal(18,4)", "12345678901234.5678::DECIMAL(18,4)"),
    ("money", "922337203685477.5807::DECIMAL(19,4)"),
    ("decimal(25,3)", "1234567890123456789012.345::DECIMAL(25,3)"),
    ("decimal(38,0)", "12345678901234567890123456789012345678::DECIMAL(38,0)"),
    ("nvarchar", "'text'"),
    ("varbinary", "'\\x00\\xff'::BLOB"),
    ("uniqueidentifier", "'7d4bd1b2-0c5e-4a3e-9a63-1f0f1d2a5b6c'::UUID"),
    ("date", "DATE '2024-02-29'"),
    ("time(0-6)", "TIME '12:34:56.789'"),
    ("time(7)", "'12:34:56.1234567'::TIME_NS"),
    ("datetime, smalldatetime, datetime2(4-6)", "TIMESTAMP '2024-02-29 12:34:56.123456'"),
    ("datetime2(0)", "TIMESTAMP_S '2024-02-29 12:34:00'"),
    ("datetime2(1-3)", "TIMESTAMP_MS '2024-02-29 12:34:56.123'"),
    ("datetime2(7)", "TIMESTAMP_NS '2024-02-29 12:34:56.1234567'"),
    ("datetimeoffset(0-6)", "TIMESTAMPTZ '2024-02-29 12:34:56.123456+00'"),
    ("datetimeoffset(7)", "'2024-02-29 12:34:56.1234567+00'::TIMESTAMPTZ_NS"),
    ("json integer >= 0", "42::UBIGINT"),
    ("json integer 2^63-1", "9223372036854775807::UBIGINT"),
    ("json integer 2^63", "9223372036854775808::UBIGINT"),
    ("json integer 2^64-1", "18446744073709551615::UBIGINT"),
    ("retag of 2^63..2^64-1", "18446744073709551615::DECIMAL(20,0)"),
]


def expect(con, lit):
    return q(con, f"SELECT (({lit})::VARIANT)::VARCHAR, variant_typeof(({lit})::VARIANT)")[0]


def show(con, rows, label):
    got = dict((k, (v, t)) for k, v, t in q(con, "SELECT k, v::VARCHAR, variant_typeof(v) FROM lake.v"))
    for k, (src, lit) in rows:
        want = expect(con, lit)
        g = got.get(k)
        if g is None:
            continue
        mark = "" if g == want else "   <-- " + ("tag" if g[0] == want[0] else "value") + " differs"
        print(f"     {src:40s} {want[1]:22s} -> {g[1]:22s}{mark}")


section("1. each value written alone (a column of one tag)")
for inline in (0, 1000):
    con, d = fresh(f"vt1_{inline}", inline=inline)
    con.execute("SET TimeZone='UTC'")
    con.execute("CREATE TABLE lake.v (k INTEGER, v VARIANT)")
    rows = []
    for i, (src, lit) in enumerate(READER):
        try:
            con.execute(f"INSERT INTO lake.v VALUES ({i}, ({lit})::VARIANT)")
            rows.append((i, (src, lit)))
        except Exception as e:
            print(f"     {src:40s} refused: {str(e).splitlines()[0][:90]}")
    print(f"  inline={inline}, as written:")
    show(con, rows, "written")
    if inline:
        con.execute("CALL ducklake_flush_inlined_data('lake')")
        print(f"  inline={inline}, after a flush:")
        show(con, rows, "flushed")
    con.close()

section("2. the values written together (a sql_variant column), and each refused tag beside an INT32")
ok = [(s, l) for s, l in READER]
for inline in (0, 1000):
    con, d = fresh(f"vt2_{inline}", inline=inline)
    con.execute("SET TimeZone='UTC'")
    con.execute("CREATE TABLE lake.v (k INTEGER, v VARIANT)")
    con.execute("CREATE TEMP TABLE src (k INTEGER, v VARIANT)")
    for i, (src, lit) in enumerate(READER):
        con.execute(f"INSERT INTO src VALUES ({i}, ({lit})::VARIANT)")
    con.execute("INSERT INTO src VALUES (999, (1::INTEGER)::VARIANT)")
    refused = []
    for i, (src, lit) in enumerate(READER):
        try:
            con.execute(f"CREATE OR REPLACE TABLE lake.probe AS SELECT * FROM src WHERE k IN ({i}, 999)")
        except Exception as e:
            refused.append(i)
            print(f"     beside an INT32, {src:28s} refused: {str(e).splitlines()[0][:80]}")
    keep = ", ".join(str(i) for i in range(len(READER)) if i not in refused)
    con.execute(f"INSERT INTO lake.v SELECT * FROM src WHERE k IN ({keep})")
    rows = [(i, READER[i]) for i in range(len(READER)) if i not in refused]
    print(f"  inline={inline}, the other {len(rows)} written together, as written:")
    show(con, rows, "written")
    if inline:
        con.execute("CALL ducklake_flush_inlined_data('lake')")
        print(f"  inline={inline}, after a flush:")
        show(con, rows, "flushed")
    con.close()
