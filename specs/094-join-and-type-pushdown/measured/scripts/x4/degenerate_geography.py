"""X4c (spec 094 D3): degenerate extents (a POINT, a horizontal and a vertical LINESTRING constant) sent as the
extent's own type, and geography through its planar form (FullGlobe, an invalid geography, NULL), against
DuckDB's spatial extension. Losses = rows DuckDB's predicate keeps that the server's envelope form drops."""
import sys
out = ["SET memory_limit = '16GB';", "LOAD spatial;", "ATTACH '__DSN__' AS x4c (TYPE mssql, remote_pushdown false);"]
setup = r"""
DROP TABLE IF EXISTS dbo.x4c_g; DROP TABLE IF EXISTS dbo.x4c_y;
CREATE TABLE dbo.x4c_g (id int NOT NULL PRIMARY KEY, g geometry NULL);
INSERT INTO dbo.x4c_g VALUES
 (1, geometry::STGeomFromText('POINT (5 5)', 0)), (2, geometry::STGeomFromText('POINT (5 5.0000000001)', 0)),
 (3, geometry::STGeomFromText('LINESTRING (0 5, 10 5)', 0)), (4, geometry::STGeomFromText('LINESTRING (5 0, 5 10)', 0)),
 (5, geometry::STGeomFromText('POLYGON ((5 5, 6 5, 6 6, 5 6, 5 5))', 0)), (6, geometry::STGeomFromText('POLYGON ((0 0, 10 0, 10 10, 0 10, 0 0))', 0)),
 (7, geometry::STGeomFromText('LINESTRING (0 0, 10 10)', 0)), (8, geometry::STGeomFromText('POINT (3 5)', 0)),
 (9, geometry::STGeomFromText('POINT (5 3)', 0)), (10, geometry::STGeomFromText('POINT (7 5)', 4326)),
 (11, geometry::STGeomFromText('LINESTRING (4 4, 6 6)', 0)), (12, geometry::STGeomFromText('POINT (5 7)', 0));
CREATE TABLE dbo.x4c_y (id int NOT NULL PRIMARY KEY, y geography NULL);
INSERT INTO dbo.x4c_y VALUES
 (1, geography::STGeomFromText('POINT (10 50)', 4326)), (2, geography::STGeomFromText('POINT (0 0)', 4326)),
 (3, geography::STGeomFromText('LINESTRING (-20 40, 40 40)', 4326)),
 (4, geography::STGeomFromText('POLYGON ((5 45, 15 45, 15 55, 5 55, 5 45))', 4326)),
 (5, geography::STGeomFromText('FULLGLOBE', 4326)), (6, NULL),
 (7, geography::STGeomFromText('POINT (179.9 0)', 4326)), (8, geography::STGeomFromText('LINESTRING (170 10, -170 10)', 4326)),
 (9, geography::STGeomFromText('POINT (-179.9 0)', 4326)), (10, geography::STGeomFromText('POINT (10 89.9)', 4326));
"""
out.append("SELECT mssql_exec('x4c', '" + setup.replace("'", "''").replace("\n", " ") + "');")
# an invalid geography (a self-intersecting ring), made valid-or-not by the server: inserted with MakeValid off
out.append("SELECT mssql_exec('x4c', 'INSERT INTO dbo.x4c_y VALUES (11, geography::STGeomFromText(''POLYGON ((0 0, 10 10, 10 0, 0 10, 0 0))'', 4326))');")
out.append("SELECT mssql_invalidate_cache('x4c');")
# degenerate constants: DuckDB ST_Intersects vs the envelope form with the extent sent as its own type
CONSTS = {'pt': ('POINT (5 5)', 'POINT (5 5)'),
          'hline': ('LINESTRING (2 5, 8 5)', 'LINESTRING (2 5, 8 5)'),
          'vline': ('LINESTRING (5 2, 5 8)', 'LINESTRING (5 2, 5 8)')}
out.append("CREATE TEMP TABLE dg (cn VARCHAR, id INT, isect BOOLEAN, ext BOOLEAN, srv INT);")
for cn, (wkt, env) in CONSTS.items():
    q = (f"SELECT id, CAST(CASE WHEN g IS NULL THEN NULL WHEN g.STIsValid() = 1 THEN g.STEnvelope().STIntersects(geometry::STGeomFromText('{env}', g.STSrid)) ELSE 1 END AS int) AS srv FROM dbo.x4c_g")
    out.append(f"INSERT INTO dg SELECT '{cn}', d.id, ST_Intersects(d.g, ST_GeomFromText('{wkt}')), ST_Intersects_Extent(d.g, ST_GeomFromText('{wkt}')), s.srv "
               f"FROM x4c.dbo.x4c_g d JOIN mssql_scan('x4c', '{q.replace(chr(39), chr(39) * 2)}') s USING (id);")
out.append(".mode list")
out.append("SELECT 'degenerate: lost', cn, count(*) FILTER (WHERE (isect OR ext) AND srv = 0), 'extra', count(*) FILTER (WHERE NOT ext AND srv = 1) FROM dg GROUP BY cn ORDER BY cn;")
# geography: DuckDB reads it as GEOMETRY('OGC:CRS84'); the planar form on the server
gconst = 'POLYGON ((0 40, 20 40, 20 60, 0 60, 0 40))'
gq = ("SELECT id, CAST(CASE WHEN y IS NULL THEN NULL WHEN y.STIsValid() = 0 THEN 1 WHEN y.STGeometryType() = 'FullGlobe' THEN 1 "
      "ELSE geometry::STGeomFromWKB(y.STAsBinary(), y.STSrid).STEnvelope().STIntersects(geometry::STGeomFromText('" + gconst + "', y.STSrid)) END AS int) AS srv, "
      "CAST(y.STIsValid() AS int) AS valid, CASE WHEN y.STIsValid() = 1 THEN y.STGeometryType() END AS t FROM dbo.x4c_y")
out.append(f"CREATE TEMP TABLE gy AS SELECT d.id, d.y IS NULL AS is_null, ST_Intersects(d.y::GEOMETRY, ST_GeomFromText('{gconst}')) AS isect, s.srv, s.valid, s.t "
           f"FROM x4c.dbo.x4c_y d JOIN mssql_scan('x4c', '{gq.replace(chr(39), chr(39) * 2)}') s USING (id);")
out.append("SELECT 'geography', id, is_null, isect, srv, valid, t FROM gy ORDER BY id;")
out.append("SELECT 'geography lost', count(*) FILTER (WHERE isect AND srv = 0) FROM gy;")
out.append("SELECT mssql_exec('x4c', 'DROP TABLE IF EXISTS dbo.x4c_g; DROP TABLE IF EXISTS dbo.x4c_y');")
sys.stdout.write("\n".join(out) + "\n")
