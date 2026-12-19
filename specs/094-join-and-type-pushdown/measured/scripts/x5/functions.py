"""X5 (spec 094 D5, P4): each candidate spatial function -- DuckDB's (spatial extension) over the column as the catalog
reads it, against the server's method over the stored value -- on every shape kind, EMPTY ones, Z / M, invalid
shapes, curves, NULL and geography (planar). Writes the DuckDB CLI script to stdout (run by ../x4/run.sh).

A row's DuckDB value is TRY(f(g)): NULL where DuckDB raises (ST_X of a line); `duck_err` says which. The server's is
the method over the stored value, guarded by STIsValid() (NULL for an invalid row: then `srv_valid` is 0), and a curve
/ FullGlobe is NULL as DuckDB reads it."""
import math
import random
import sys

random.seed(94_5)


def rnd():
    digits = random.choice([0, 3, 7, 12])
    return f"{random.uniform(-1000, 1000):.{digits}f}"


def line(n):
    return "LINESTRING (" + ", ".join(f"{rnd()} {rnd()}" for _ in range(n)) + ")"


def star(n, cx=0.0, cy=0.0, r0=50.0, r1=400.0):
    # A star-shaped ring by increasing angle: valid, multi-segment, random coordinates.
    angles = sorted(random.uniform(0, 2 * math.pi) for _ in range(n))
    pts = [(cx + random.uniform(r0, r1) * math.cos(a), cy + random.uniform(r0, r1) * math.sin(a)) for a in angles]
    pts.append(pts[0])
    # Fixed-point text: the server's WKT reader takes no exponent.
    return "(" + ", ".join(f"{x:.12f} {y:.12f}" for x, y in pts) + ")"


GEOMETRY = [
    (1, 0, 'POINT (1.5 2.25)'),
    (2, 0, 'POINT (-10000000000 3)'),
    (3, 0, 'POINT (1 2 3)'),                     # Z
    (4, 0, 'POINT (1 2 3 4)'),                   # Z M
    (5, 0, 'POINT EMPTY'),
    (6, 0, line(7)),
    (7, 0, line(40)),
    (8, 0, 'LINESTRING EMPTY'),
    (9, 0, 'POLYGON (' + star(9) + ')'),
    (10, 0, 'POLYGON (' + star(30) + ', ' + star(6, 0, 0, 5, 20) + ')'),   # a hole
    (11, 0, 'POLYGON EMPTY'),
    (12, 0, 'MULTIPOINT ((1 2), (3 4), (5 6))'),
    (13, 0, 'MULTIPOINT EMPTY'),
    (14, 0, 'MULTILINESTRING (' + line(5)[len('LINESTRING '):] + ', ' + line(3)[len('LINESTRING '):] + ')'),
    (15, 0, 'MULTILINESTRING EMPTY'),
    (16, 0, 'MULTIPOLYGON ((' + star(8, 0, 0) + '), (' + star(5, 2000, 2000) + '))'),
    (17, 0, 'MULTIPOLYGON EMPTY'),
    (18, 0, 'GEOMETRYCOLLECTION (POINT (1 1), ' + line(4) + ')'),
    (19, 0, 'GEOMETRYCOLLECTION EMPTY'),
    (20, 0, 'POLYGON ((0 0, 10 10, 10 0, 0 10, 0 0))'),                   # bow tie: invalid
    (21, 0, 'POLYGON ((0 0, 10 0, 10 10, 5 10, 5 20, 5 10, 0 10, 0 0))'),   # a spike: invalid
    (22, 0, 'CIRCULARSTRING (0 0, 1 1, 2 0)'),                            # curves: NULL in DuckDB
    (23, 0, 'COMPOUNDCURVE ((0 0, 1 0), CIRCULARSTRING (1 0, 2 1, 3 0))'),
    (24, 0, 'CURVEPOLYGON (CIRCULARSTRING (0 0, 4 0, 4 4, 0 4, 0 0))'),
    (25, 0, None),
    (26, 4326, 'POINT (7 8)'),
    (27, 3857, 'LINESTRING (0 0, 3 4)'),
    (28, 0, 'GEOMETRYCOLLECTION (POINT (1 1), CIRCULARSTRING (0 0, 1 1, 2 0))'),  # a curve inside a collection
]
GEOGRAPHY = [
    (101, 'POINT (13.4 52.5)'),
    (102, 'LINESTRING (13.4 52.5, 2.35 48.86, -0.13 51.5)'),
    (103, 'POLYGON ((13 52, 14 52, 14 53, 13 53, 13 52))'),
    (104, 'POINT EMPTY'),
    (105, 'FULLGLOBE'),
    (106, None),
]
# name, DuckDB expression over g, T-SQL over s (the shape the server's method takes: the column, a geography's planar
# form), its DuckDB type for the comparison
FUNCS = [
    ('x', 'ST_X(g)', 's.STX', 'DOUBLE'),
    ('y', 'ST_Y(g)', 's.STY', 'DOUBLE'),
    ('numpoints', 'ST_NumPoints(g)::BIGINT', 'CAST(s.STNumPoints() AS bigint)', 'BIGINT'),
    ('isempty', 'ST_IsEmpty(g)', 'CAST(s.STIsEmpty() AS bit)', 'BOOLEAN'),
    ('geomtype', 'ST_GeometryType(g)::VARCHAR', 'UPPER(s.STGeometryType())', 'VARCHAR'),
    ('area', 'ST_Area(g)', 's.STArea()', 'DOUBLE'),
    ('length', 'ST_Length(g)', 's.STLength()', 'DOUBLE'),
]
# A curve or a FullGlobe by its WKB type (STGeometryType() refuses an invalid instance, 24144; STAsBinary() does not).
CURVED = "SUBSTRING(g.STAsBinary(), 2, 4) IN (0x08000000, 0x09000000, 0x0A000000, 0x7E000000)"


def geom_value(r):
    i, srid, wkt = r
    return f"({i}, NULL)" if wkt is None else f"({i}, geometry::STGeomFromText(N'{wkt}', {srid}))"


def geog_value(r):
    i, wkt = r
    return f"({i}, NULL)" if wkt is None else f"({i}, geography::STGeomFromText(N'{wkt}', 4326))"


setup = ("DROP TABLE IF EXISTS dbo.x5_g; DROP TABLE IF EXISTS dbo.x5_y; "
         "CREATE TABLE dbo.x5_g (id int NOT NULL PRIMARY KEY, g geometry NULL); "
         "CREATE TABLE dbo.x5_y (id int NOT NULL PRIMARY KEY, g geography NULL); "
         f"INSERT INTO dbo.x5_g (id, g) VALUES {', '.join(geom_value(r) for r in GEOMETRY)}; "
         f"INSERT INTO dbo.x5_y (id, g) VALUES {', '.join(geog_value(r) for r in GEOGRAPHY)};")

out = ["SET memory_limit = '16GB';", "LOAD spatial;",
       "ATTACH '__DSN__' AS x5 (TYPE mssql, remote_pushdown false);",
       "SELECT mssql_exec('x5', '" + setup.replace("'", "''") + "');",
       "SELECT mssql_invalidate_cache('x5');",
       "CREATE TEMP TABLE rows AS SELECT id, g FROM x5.dbo.x5_g UNION ALL SELECT id, g::GEOMETRY FROM x5.dbo.x5_y;"]
duck = ", ".join(f"TRY({d}) AS {n}, (g IS NOT NULL AND TRY({d}) IS NULL) AS {n}_null" for n, d, _, _ in FUNCS)
out.append(f"CREATE TEMP TABLE duck AS SELECT id, {duck} FROM rows;")
# DuckDB raises, or answers? Per function and row, outside TRY, one statement each: a raise aborts its INSERT, so a
# (row, function) missing from duck_ok is one DuckDB raises on.
out.append("CREATE TEMP TABLE duck_ok (id INTEGER, fn VARCHAR, v VARCHAR);")
for n, d, _, _ in FUNCS:
    for r in [x[0] for x in GEOMETRY] + [x[0] for x in GEOGRAPHY]:
        # the value kept (a pruned call would raise nothing)
        out.append(f"INSERT INTO duck_ok SELECT id, '{n}', ({d})::VARCHAR FROM rows WHERE id = {r};")
out.append("CREATE TEMP TABLE duck_valid AS SELECT id, TRY(ST_IsValid(g)) AS valid FROM rows;")
# The server's values: one statement over each table, guarded by STIsValid(), curves / FullGlobe NULL.
STRUCTURAL = ('numpoints', 'isempty', 'geomtype')
for table, planar in (('x5_g', 'g'), ('x5_y', 'geometry::STGeomFromWKB(g.STAsBinary(), 0)')):
    def on(n, t):
        # a geography's structure from the geography itself (its planar form of POINT EMPTY is a MULTIPOINT)
        return t.replace('s.', 'g.') if table == 'x5_y' and n in STRUCTURAL else t
    sel = ", ".join(
        f"CASE WHEN s IS NULL OR s.STIsValid() = 0 THEN NULL ELSE {on(n, t)} END AS {n}" for n, _, t, _ in FUNCS)
    q = (f"SELECT id, CAST(CASE WHEN g IS NULL THEN NULL ELSE g.STIsValid() END AS int) AS srv_valid, {sel} "
         f"FROM dbo.{table} CROSS APPLY (SELECT CASE WHEN g IS NULL OR {CURVED} THEN NULL ELSE {planar} END AS s) AS p")
    q = q.replace("'", "''")
    out.append(("CREATE TEMP TABLE srv_raw AS " if table == 'x5_g' else "INSERT INTO srv_raw ")
               + f"SELECT * FROM mssql_scan('x5', '{q}');")
out.append("CREATE TEMP TABLE srv_unguarded (id INTEGER, fn VARCHAR, v VARCHAR);")
for n, _, t, _ in FUNCS:
    q = (f"SELECT id, CAST({t.replace('s.', 'g.')} AS nvarchar(100)) AS v FROM dbo.x5_g WHERE g IS NOT NULL AND g.STIsValid() = 0")
    q = q.replace("'", "''")
    out.append(f"INSERT INTO srv_unguarded SELECT id, '{n}', v FROM mssql_scan('x5', '{q}');")
out.append(".mode list")
out.append("SELECT 'rows where DuckDB raises (outside TRY)';")
out.append("SELECT f.fn, string_agg(r.id::VARCHAR, ' ' ORDER BY r.id) FROM rows r CROSS JOIN (SELECT DISTINCT fn FROM duck_ok) f "
           "WHERE NOT EXISTS (SELECT 1 FROM duck_ok o WHERE o.id = r.id AND o.fn = f.fn) GROUP BY f.fn ORDER BY f.fn;")
out.append("SELECT 'per function: rows compared / equal / differ (and which)';")
for n, _, _, ty in FUNCS:
    cmp = (f"abs(d.{n} - s.{n}::DOUBLE) <= 1e-9 * greatest(1, abs(d.{n}))" if ty == 'DOUBLE' else
           f"d.{n} = s.{n}::{ty}")
    exact = f"d.{n} IS NOT DISTINCT FROM s.{n}::{ty}"
    out.append(
        f"SELECT '{n}' AS fn, count(*) AS compared, count(*) FILTER (WHERE {exact}) AS exact, "
        f"count(*) FILTER (WHERE NOT ({exact}) AND coalesce({cmp}, false)) AS within_1e9, "
        f"string_agg(CASE WHEN NOT ({exact}) AND NOT coalesce({cmp}, false) THEN d.id::VARCHAR || '(d ' || coalesce(d.{n}::VARCHAR, 'NULL') || ' s ' || coalesce(s.{n}::VARCHAR, 'NULL') || ')' END, ' ') AS differ "
        f"FROM duck d JOIN srv_raw s USING (id);")
out.append("SELECT 'DuckDB ST_IsValid of the rows the server calls invalid';")
out.append("SELECT s.id, v.valid AS duck_valid FROM srv_raw s JOIN duck_valid v USING (id) WHERE s.srv_valid = 0 ORDER BY id;")
out.append("SELECT 'invalid rows: the server unguarded (a function missing = the server raised) against DuckDB';")
out.append("SELECT u.fn, u.id, u.v AS server, o.v AS duck FROM srv_unguarded u LEFT JOIN duck_ok o USING (id, fn) ORDER BY u.fn, u.id;")
out.append("SELECT 'invalid rows (srv_valid = 0): DuckDB answers';")
out.append("SELECT d.* EXCLUDE (x_null, y_null, numpoints_null, isempty_null, geomtype_null, area_null, length_null) "
           "FROM duck d JOIN srv_raw s USING (id) WHERE s.srv_valid = 0 ORDER BY id;")
out.append("SELECT mssql_exec('x5', 'DROP TABLE IF EXISTS dbo.x5_g; DROP TABLE IF EXISTS dbo.x5_y');")
sys.stdout.write("\n".join(out) + "\n")
