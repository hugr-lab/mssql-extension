"""X4b (spec 094 D3, the margin): the envelope form with @env = the constant's exact extent (no margin) against
DuckDB's ST_Intersects_Extent / ST_Intersects, rows on and just outside the extent's edges at magnitudes 0 .. 1e15.
A row DuckDB keeps and the server's envelope test drops is a loss: the margin must cover it."""
import sys
import math

MAGS = [0.0, 1e-9, 1e-3, 1.0, 1e3, 1e6, 1e9, 1e12, 1e15]
WIDTHS = [1e-12, 1e-3, 1.0, 1e3]
rows = []   # (id, wkt, mag_index, width_index, kind)
consts = []  # (mi, wi, xmin, ymin, xmax, ymax)
rid = 0


def r(v):
    return repr(float(v))


for mi, m in enumerate(MAGS):
    for wi, w in enumerate(WIDTHS):
        x0, y0 = m, -m
        x1, y1 = x0 + w, y0 + w
        if x1 == x0 or y1 == y0:
            continue  # the width vanishes at this magnitude
        consts.append((mi, wi, x0, y0, x1, y1))
        xm, ym = (x0 + x1) / 2, (y0 + y1) / 2
        pts = {
            'corner_ll': (x0, y0), 'corner_ur': (x1, y1), 'edge_l': (x0, ym), 'edge_r': (x1, ym),
            'edge_b': (xm, y0), 'edge_t': (xm, y1),
            'out_l': (math.nextafter(x0, -math.inf), ym), 'out_r': (math.nextafter(x1, math.inf), ym),
            'out_b': (xm, math.nextafter(y0, -math.inf)), 'out_t': (xm, math.nextafter(y1, math.inf)),
        }
        for kind, (x, y) in pts.items():
            rid += 1
            rows.append((rid, f'POINT ({r(x)} {r(y)})', mi, wi, kind))
        # a polygon whose envelope touches the constant's right edge from outside, and a long line from far away
        rid += 1
        rows.append((rid, f'POLYGON (({r(x1)} {r(y0)}, {r(x1 + w)} {r(y0)}, {r(x1 + w)} {r(y1)}, {r(x1)} {r(y1)}, {r(x1)} {r(y0)}))', mi, wi, 'poly_touch_r'))
        rid += 1
        rows.append((rid, f'LINESTRING ({r(x0 - 1e6 * (abs(m) + 1))} {r(ym)}, {r(x0)} {r(ym)})', mi, wi, 'line_from_far'))

out = ["SET memory_limit = '16GB';", "LOAD spatial;", "ATTACH '__DSN__' AS x4b (TYPE mssql, remote_pushdown false);",
       "SELECT mssql_exec('x4b', 'DROP TABLE IF EXISTS dbo.x4b_g; DROP TABLE IF EXISTS dbo.x4b_c; "
       "CREATE TABLE dbo.x4b_g (id int NOT NULL PRIMARY KEY, mi int, wi int, kind varchar(20), g geometry); "
       "CREATE TABLE dbo.x4b_c (mi int, wi int, env geometry)');"]
# rows and constants inserted in batches through mssql_exec (T-SQL parses the repr() text exactly)
B = 200
for i in range(0, len(rows), B):
    vals = ", ".join(f"({rid}, {mi}, {wi}, ''{k}'', geometry::STGeomFromText(N''{wkt}'', 0))" for rid, wkt, mi, wi, k in rows[i:i + B])
    out.append(f"SELECT mssql_exec('x4b', 'INSERT INTO dbo.x4b_g VALUES {vals}');")
cvals = ", ".join(
    f"({mi}, {wi}, geometry::STGeomFromText(N''POLYGON (({r(a)} {r(b)}, {r(c)} {r(b)}, {r(c)} {r(d)}, {r(a)} {r(d)}, {r(a)} {r(b)}))'', 0))"
    for mi, wi, a, b, c, d in consts)
out.append(f"SELECT mssql_exec('x4b', 'INSERT INTO dbo.x4b_c VALUES {cvals}');")
out.append("SELECT mssql_invalidate_cache('x4b');")
# DuckDB's answers, the constant from the server's own polygon (read back as WKB, so the same doubles)
out.append("CREATE TEMP TABLE duck AS SELECT g.id, g.mi, g.wi, g.kind, ST_Intersects_Extent(g.g, c.env) AS ext, ST_Intersects(g.g, c.env) AS isect "
           "FROM x4b.dbo.x4b_g g JOIN x4b.dbo.x4b_c c ON c.mi = g.mi AND c.wi = g.wi;")
# The server's envelope form, the constant's exact extent (no margin), rebuilt in the row's SRID
q = ("SELECT g.id, CAST(CASE WHEN g.g.STIsValid() = 0 THEN 1 "
     "WHEN (CASE WHEN p1.STX < p3.STX THEN p1.STX ELSE p3.STX END) <= kx1 AND (CASE WHEN p1.STX < p3.STX THEN p3.STX ELSE p1.STX END) >= kx0 "
     " AND (CASE WHEN p1.STY < p3.STY THEN p1.STY ELSE p3.STY END) <= ky1 AND (CASE WHEN p1.STY < p3.STY THEN p3.STY ELSE p1.STY END) >= ky0 THEN 1 ELSE 0 END AS int) AS srv "
     "FROM dbo.x4b_g g JOIN dbo.x4b_c c ON c.mi = g.mi AND c.wi = g.wi "
     "CROSS APPLY (SELECT g.g.STEnvelope() AS e) x CROSS APPLY (SELECT x.e.STPointN(1) AS p1, x.e.STPointN(3) AS p3) y "
     "CROSS APPLY (SELECT c.env.STPointN(1).STX AS kx0, c.env.STPointN(1).STY AS ky0, c.env.STPointN(3).STX AS kx1, c.env.STPointN(3).STY AS ky1) k")
out.append("CREATE TEMP TABLE srv AS SELECT * FROM mssql_scan('x4b', '" + q.replace("'", "''") + "');")
out.append(".mode list")
out.append("SELECT 'rows', count(*) FROM duck;")
out.append("SELECT 'lost (DuckDB extent or intersects true, server envelope false)', count(*) FROM duck d JOIN srv s USING (id) WHERE (d.ext OR d.isect) AND s.srv = 0;")
out.append("SELECT d.mi, d.wi, d.kind, d.ext, d.isect, s.srv FROM duck d JOIN srv s USING (id) WHERE (d.ext OR d.isect) AND s.srv = 0 ORDER BY d.mi, d.wi, d.kind;")
out.append("SELECT 'extra (server true, DuckDB extent false)', count(*) FROM duck d JOIN srv s USING (id) WHERE NOT d.ext AND s.srv = 1;")
out.append("SELECT d.mi, d.wi, string_agg(d.kind, ',' ORDER BY d.kind) FROM duck d JOIN srv s USING (id) WHERE NOT d.ext AND s.srv = 1 GROUP BY ALL ORDER BY ALL;")
out.append("SELECT 'DuckDB isect true but extent false (would break the superset)', count(*) FROM duck WHERE isect AND NOT ext;")
out.append("SELECT mssql_exec('x4b', 'DROP TABLE IF EXISTS dbo.x4b_g; DROP TABLE IF EXISTS dbo.x4b_c');")
sys.stdout.write("\n".join(out) + "\n")
sys.stderr.write(f"{len(rows)} rows, {len(consts)} constants\n")
