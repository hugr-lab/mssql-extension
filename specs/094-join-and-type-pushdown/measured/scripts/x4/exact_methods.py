"""X4 (spec 094 D3, owner 2026-12-17: ST_* pushed natively): each spatial predicate with a constant, the server's
native method against DuckDB's spatial extension, row by row, on boundary cases. Writes x4.sql (run by run_cli.sh)."""
import sys
ROWS = [
    # id, srid, wkt  (geometry rows; SRID 0 unless noted)
    (1, 0, 'POINT (5 5)'),
    (2, 0, 'POINT (0 0)'),
    (3, 0, 'POINT (10 5)'),
    (4, 0, 'POINT (10.0000001 5)'),
    (5, 0, 'POINT (5 10)'),
    (6, 0, 'LINESTRING (-5 5, 15 5)'),
    (7, 0, 'LINESTRING (10 0, 20 0)'),
    (8, 0, 'POLYGON ((10 0, 20 0, 20 10, 10 10, 10 0))'),
    (9, 0, 'POLYGON ((2 2, 4 2, 4 4, 2 4, 2 2))'),
    (10, 0, 'POLYGON ((-1 -1, 11 -1, 11 11, -1 11, -1 -1))'),
    (11, 0, 'POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))'),
    (12, 0, 'POLYGON ((5 5, 15 5, 15 15, 5 15, 5 5))'),
    (13, 0, 'POINT (1000000 1000000)'),
    (14, 0, 'POLYGON ((0 0, 10 10, 10 0, 0 10, 0 0))'),           # bow tie, invalid
    (15, 0, 'POINT EMPTY'),
    (16, 0, None),                                                 # NULL
    (17, 4326, 'POINT (5 5)'),
    (18, 3857, 'POLYGON ((2 2, 4 2, 4 4, 2 4, 2 2))'),
    (19, 0, 'POINT (3.3333333333333335 6.666666666666667)'),       # on T's hypotenuse, as doubles round
    (20, 0, 'LINESTRING (0 0, 10 10)'),
    (21, 0, 'MULTIPOINT ((1 1), (20 20))'),
    (22, 0, 'GEOMETRYCOLLECTION (POINT (5 5), LINESTRING (20 20, 30 30))'),
    (23, 0, 'POINT (5 5.000000000001)'),
    (24, 0, 'POINT (0.1 0.7)'),
    (25, 0, 'POINT (7 3)'),
    (26, 0, 'LINESTRING (0 10, 10 0)'),                            # T's hypotenuse itself
    (27, 0, 'POLYGON ((0 0, 5 0, 0 5, 0 0))'),                     # inside T, sharing two edges
    (28, 0, 'POINT (1e-300 1e-300)'),
    (29, 0, 'POINT (9.999999999999998 10)'),
    (30, 0, 'LINESTRING (10 10, 10 10.5)'),                        # touches B's corner from outside
    (31, 0, 'POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0), (2 2, 8 2, 8 8, 2 8, 2 2))'),  # B with a hole
    (32, 0, 'POINT (5 5.5)'),                                      # in the hole of 31? (constant side)
    (33, 0, 'LINESTRING (2 2, 8 8)'),
    (34, 0, 'POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))'),            # duplicate of B
    (35, 0, 'LINESTRING (-1 11, 11 -1)'),                          # crosses the box
]
CONSTS = {
    'B': 'POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))',
    'T': 'POLYGON ((0 0, 10 0, 0 10, 0 0))',
    'L': 'LINESTRING (0 0, 10 10)',
    'P': 'POINT (5 5)',
    'H': 'POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0), (2 2, 8 2, 8 8, 2 8, 2 2))',
    'F': 'POLYGON ((100 100, 110 100, 110 110, 100 110, 100 100))',
}
# DuckDB predicate -> T-SQL over g (row) and k (the constant rebuilt in the row's SRID). NULL when g is invalid.
PREDS = [
    ('intersects', 'ST_Intersects(g, c)', 'g.STIntersects(k)'),
    ('within', 'ST_Within(g, c)', 'g.STWithin(k)'),
    ('contains', 'ST_Contains(g, c)', 'g.STContains(k)'),
    ('covers', 'ST_Covers(g, c)', "CASE WHEN k.STIsEmpty() = 0 AND g.STRelate(k, 'T*****FF*') | g.STRelate(k, '*T****FF*') | g.STRelate(k, '***T**FF*') | g.STRelate(k, '****T*FF*') = 1 THEN 1 ELSE 0 END"),
    ('coveredby', 'ST_CoveredBy(g, c)', "CASE WHEN g.STIsEmpty() = 0 AND g.STRelate(k, 'T*F**F***') | g.STRelate(k, '*TF**F***') | g.STRelate(k, '**FT*F***') | g.STRelate(k, '**F*TF***') = 1 THEN 1 ELSE 0 END"),
    ('touches', 'ST_Touches(g, c)', 'g.STTouches(k)'),
    ('overlaps', 'ST_Overlaps(g, c)', 'g.STOverlaps(k)'),
    ('crosses', 'ST_Crosses(g, c)', 'g.STCrosses(k)'),
    ('equals', 'ST_Equals(g, c)', 'g.STEquals(k)'),
    ('disjoint', 'ST_Disjoint(g, c)', 'g.STDisjoint(k)'),
    ('dwithin1', 'ST_DWithin(g, c, 1.0)', 'CASE WHEN g.STDistance(k) <= 1.0 THEN 1 ELSE 0 END'),
    ('extent', 'ST_Intersects_Extent(g, c)', 'g.STEnvelope().STIntersects(k.STEnvelope())'),
]


def tsql_value(r):
    i, srid, wkt = r
    if wkt is None:
        return f"({i}, NULL)"
    return f"({i}, geometry::STGeomFromText(N'{wkt}', {srid}))"


rows_sql = ", ".join(tsql_value(r) for r in ROWS)
setup = ("DROP TABLE IF EXISTS dbo.x4_g; CREATE TABLE dbo.x4_g (id int NOT NULL PRIMARY KEY, g geometry NULL); "
         f"INSERT INTO dbo.x4_g (id, g) VALUES {rows_sql};")

out = []
out.append("SET memory_limit = '16GB';")
out.append("LOAD spatial;")
out.append("ATTACH '__DSN__' AS x4 (TYPE mssql, remote_pushdown false);")
out.append("SELECT mssql_exec('x4', '" + setup.replace("'", "''") + "');")
out.append("SELECT mssql_invalidate_cache('x4');")
out.append("CREATE TEMP TABLE consts(cn VARCHAR, wkt VARCHAR);")
out.append("INSERT INTO consts VALUES " + ", ".join(f"('{k}', '{v}')" for k, v in CONSTS.items()) + ";")
out.append("CREATE TEMP TABLE rows AS SELECT id, g FROM x4.dbo.x4_g;")
# DuckDB's answers
duck_cols = ", ".join(f"{d} AS {n}" for n, d, _ in PREDS)
out.append(f"CREATE TEMP TABLE duck AS SELECT cn, id, {duck_cols} FROM (SELECT cn, id, g, ST_GeomFromText(wkt) AS c FROM rows, consts);")
# The server's answers, per constant
for cn, wkt in CONSTS.items():
    sel = ", ".join(
        f"CASE WHEN g IS NULL THEN NULL WHEN g.STIsValid() = 0 THEN NULL ELSE CAST(({s}) AS int) END AS [{n}]"
        for n, _, s in PREDS)
    q = (f"SELECT N'{cn}' AS cn, id, CAST(CASE WHEN g IS NULL THEN NULL ELSE g.STIsValid() END AS int) AS valid, {sel} "
         f"FROM dbo.x4_g CROSS APPLY (SELECT geometry::STGeomFromText(N'{wkt}', ISNULL(g.STSrid, 0)) AS k) kk")
    q = q.replace("'", "''")
    out.append(("INSERT INTO srv " if cn != 'B' else "CREATE TEMP TABLE srv AS ") + f"SELECT * FROM mssql_scan('x4', '{q}');")
out.append(".mode list")
out.append("SELECT 'disagreements (server vs DuckDB), valid rows';")
for n, _, _ in PREDS:
    out.append(f"SELECT '{n}' AS pred, count(*) FILTER (WHERE s.{n} = 1 AND NOT d.{n}) AS server_only, "
               f"count(*) FILTER (WHERE s.{n} = 0 AND d.{n}) AS duck_only, "
               f"string_agg(CASE WHEN (s.{n} = 1) <> d.{n} THEN s.cn || s.id::VARCHAR || '(s' || s.{n}::VARCHAR || ')' END, ' ') AS which "
               f"FROM srv s JOIN duck d USING (cn, id) WHERE s.valid = 1;")
out.append("SELECT 'invalid / NULL / empty rows: DuckDB answers';")
out.append("SELECT d.* FROM duck d JOIN srv s USING (cn, id) WHERE s.valid IS DISTINCT FROM 1 AND cn = 'B' ORDER BY id;")
out.append("SELECT mssql_exec('x4', 'DROP TABLE IF EXISTS dbo.x4_g');")
sys.stdout.write("\n".join(out) + "\n")
