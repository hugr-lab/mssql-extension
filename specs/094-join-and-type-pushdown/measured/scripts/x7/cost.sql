SET memory_limit = '16GB';
LOAD spatial;
ATTACH '__DSN__' AS hj (TYPE mssql);
SELECT mssql_exec('hj', 'IF OBJECT_ID(''dbo.x7_pts'') IS NULL BEGIN CREATE TABLE dbo.x7_pts (id int NOT NULL PRIMARY KEY, g geometry NOT NULL); WITH n AS (SELECT TOP (1000000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b CROSS JOIN sys.all_objects c) INSERT INTO dbo.x7_pts SELECT i, geometry::Point((i * 7919 % 100000) / 100.0, (i * 104729 % 100000) / 100.0, 0) FROM n; END');
CREATE TEMP TABLE small AS SELECT 1 AS id, ST_GeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))') AS g;
CREATE TEMP TABLE whole AS SELECT 1 AS id, ST_GeomFromText('POLYGON ((-1 -1, 1001 -1, 1001 1001, -1 1001, -1 -1))') AS g;
.mode list
.timer on
SET mssql_spatial_pushdown = false;
SELECT 'small off', count(*) FROM small JOIN hj.dbo.x7_pts p ON ST_Intersects(p.g, small.g);
SET mssql_spatial_pushdown = true;
SELECT 'small on', count(*) FROM small JOIN hj.dbo.x7_pts p ON ST_Intersects(p.g, small.g);
SET mssql_spatial_pushdown = false;
SELECT 'small off', count(*) FROM small JOIN hj.dbo.x7_pts p ON ST_Intersects(p.g, small.g);
SET mssql_spatial_pushdown = true;
SELECT 'small on', count(*) FROM small JOIN hj.dbo.x7_pts p ON ST_Intersects(p.g, small.g);
SET mssql_spatial_pushdown = false;
SELECT 'whole off', count(*) FROM whole JOIN hj.dbo.x7_pts p ON ST_Intersects(p.g, whole.g);
SET mssql_spatial_pushdown = true;
SELECT 'whole on', count(*) FROM whole JOIN hj.dbo.x7_pts p ON ST_Intersects(p.g, whole.g);
SET mssql_spatial_pushdown = false;
SELECT 'whole off', count(*) FROM whole JOIN hj.dbo.x7_pts p ON ST_Intersects(p.g, whole.g);
SET mssql_spatial_pushdown = true;
SELECT 'whole on', count(*) FROM whole JOIN hj.dbo.x7_pts p ON ST_Intersects(p.g, whole.g);
