-- Spec 094 X4 (measured/X4.md): the server's cost of each form of the envelope test. Run with sqlcmd in a
-- scratch database: it creates dbo.x4_pts (1M points), dbo.x4_poly (100k polygons), dbo.x4_geo (100k
-- geography points) and drops them at the end.
SET NOCOUNT ON;
DROP TABLE IF EXISTS dbo.x4_pts; DROP TABLE IF EXISTS dbo.x4_poly; DROP TABLE IF EXISTS dbo.x4_geo;
CREATE TABLE dbo.x4_pts (id int NOT NULL PRIMARY KEY, g geometry NOT NULL);
WITH n AS (SELECT TOP (1000000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b CROSS JOIN sys.all_objects c)
INSERT INTO dbo.x4_pts SELECT i, geometry::Point((i * 7919 % 100000) / 100.0, (i * 104729 % 100000) / 100.0, 0) FROM n;
CREATE TABLE dbo.x4_poly (id int NOT NULL PRIMARY KEY, g geometry NOT NULL);
WITH n AS (SELECT TOP (100000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.x4_poly SELECT i, geometry::Point((i * 7919 % 100000) / 100.0, (i * 104729 % 100000) / 100.0, 0).STBuffer(2) FROM n;
CREATE TABLE dbo.x4_geo (id int NOT NULL PRIMARY KEY, y geography NOT NULL);
WITH n AS (SELECT TOP (100000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.x4_geo SELECT i, geography::Point(((i * 104729) % 17000) / 100.0 - 85, ((i * 7919) % 36000) / 100.0 - 180, 4326) FROM n;
GO
DECLARE @x0 float, @y0 float, @x1 float, @y1 float, @env varbinary(max);
DECLARE @t0 datetime2, @c0 bigint, @c1 bigint, @n int;
SELECT @x0 = 100, @y0 = 100, @x1 = 200, @y1 = 200, @env = geometry::STGeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))', 0).STAsBinary();
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_pts WHERE DATALENGTH(g) > 0;
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('points, read only: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 100, @y0 = 100, @x1 = 200, @y1 = 200, @env = geometry::STGeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))', 0).STAsBinary();
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_pts WHERE g IS NOT NULL AND CASE WHEN g.STIsValid() = 1 THEN g.STEnvelope().STIntersects(geometry::STGeomFromWKB(@env, g.STSrid)) ELSE 1 END = 1;
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('points, D3 as specified (the constant per row): rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 100, @y0 = 100, @x1 = 200, @y1 = 200, @env = geometry::STGeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))', 0).STAsBinary();
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_pts WHERE (CASE WHEN [g].STIsValid() = 0 THEN 1 WHEN (SELECT CASE WHEN ([__mssql_env].[e].STPointN(1).STX <= @x1 OR [__mssql_env].[e].STPointN(3).STX <= @x1) AND ([__mssql_env].[e].STPointN(1).STX >= @x0 OR [__mssql_env].[e].STPointN(3).STX >= @x0) AND ([__mssql_env].[e].STPointN(1).STY <= @y1 OR [__mssql_env].[e].STPointN(3).STY <= @y1) AND ([__mssql_env].[e].STPointN(1).STY >= @y0 OR [__mssql_env].[e].STPointN(3).STY >= @y0) THEN 1 ELSE 0 END FROM (SELECT [g].STEnvelope() AS [e]) AS [__mssql_env]) = 1 THEN 1 ELSE 0 END = 1);
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('points, the envelope corners, no point path: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 100, @y0 = 100, @x1 = 200, @y1 = 200, @env = geometry::STGeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))', 0).STAsBinary();
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_pts WHERE (CASE WHEN [g].STIsValid() = 0 THEN 1 WHEN [g].STY IS NOT NULL THEN CASE WHEN [g].STX >= @x0 AND [g].STX <= @x1 AND [g].STY >= @y0 AND [g].STY <= @y1 THEN 1 ELSE 0 END WHEN (SELECT CASE WHEN ([__mssql_env].[e].STPointN(1).STX <= @x1 OR [__mssql_env].[e].STPointN(3).STX <= @x1) AND ([__mssql_env].[e].STPointN(1).STX >= @x0 OR [__mssql_env].[e].STPointN(3).STX >= @x0) AND ([__mssql_env].[e].STPointN(1).STY <= @y1 OR [__mssql_env].[e].STPointN(3).STY <= @y1) AND ([__mssql_env].[e].STPointN(1).STY >= @y0 OR [__mssql_env].[e].STPointN(3).STY >= @y0) THEN 1 ELSE 0 END FROM (SELECT [g].STEnvelope() AS [e]) AS [__mssql_env]) = 1 THEN 1 ELSE 0 END = 1);
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('points, as shipped: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 100, @y0 = 100, @x1 = 200, @y1 = 200, @env = geometry::STGeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))', 0).STAsBinary();
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_pts WHERE g.STIntersects(geometry::STGeomFromWKB(@env, g.STSrid)) = 1;
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('points, STIntersects (P2b form): rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 100, @y0 = 100, @x1 = 200, @y1 = 200, @env = geometry::STGeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))', 0).STAsBinary();
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_poly WHERE DATALENGTH(g) > 0;
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('polygons, read only: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 100, @y0 = 100, @x1 = 200, @y1 = 200, @env = geometry::STGeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))', 0).STAsBinary();
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_poly WHERE g IS NOT NULL AND CASE WHEN g.STIsValid() = 1 THEN g.STEnvelope().STIntersects(geometry::STGeomFromWKB(@env, g.STSrid)) ELSE 1 END = 1;
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('polygons, D3 as specified: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 100, @y0 = 100, @x1 = 200, @y1 = 200, @env = geometry::STGeomFromText('POLYGON ((100 100, 200 100, 200 200, 100 200, 100 100))', 0).STAsBinary();
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_poly WHERE (CASE WHEN [g].STIsValid() = 0 THEN 1 WHEN [g].STY IS NOT NULL THEN CASE WHEN [g].STX >= @x0 AND [g].STX <= @x1 AND [g].STY >= @y0 AND [g].STY <= @y1 THEN 1 ELSE 0 END WHEN (SELECT CASE WHEN ([__mssql_env].[e].STPointN(1).STX <= @x1 OR [__mssql_env].[e].STPointN(3).STX <= @x1) AND ([__mssql_env].[e].STPointN(1).STX >= @x0 OR [__mssql_env].[e].STPointN(3).STX >= @x0) AND ([__mssql_env].[e].STPointN(1).STY <= @y1 OR [__mssql_env].[e].STPointN(3).STY <= @y1) AND ([__mssql_env].[e].STPointN(1).STY >= @y0 OR [__mssql_env].[e].STPointN(3).STY >= @y0) THEN 1 ELSE 0 END FROM (SELECT [g].STEnvelope() AS [e]) AS [__mssql_env]) = 1 THEN 1 ELSE 0 END = 1);
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('polygons, as shipped: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 0, @y0 = 40, @x1 = 20, @y1 = 60;
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_geo WHERE DATALENGTH(y) > 0;
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('geography points, read only: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 0, @y0 = 40, @x1 = 20, @y1 = 60;
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_geo WHERE (CASE WHEN [y].STIsValid() = 0 THEN 1 WHEN (SELECT CASE WHEN ([__mssql_env].[e].STPointN(1).STX <= @x1 OR [__mssql_env].[e].STPointN(3).STX <= @x1) AND ([__mssql_env].[e].STPointN(1).STX >= @x0 OR [__mssql_env].[e].STPointN(3).STX >= @x0) AND ([__mssql_env].[e].STPointN(1).STY <= @y1 OR [__mssql_env].[e].STPointN(3).STY <= @y1) AND ([__mssql_env].[e].STPointN(1).STY >= @y0 OR [__mssql_env].[e].STPointN(3).STY >= @y0) THEN 1 ELSE 0 END FROM (SELECT CASE WHEN [y].STGeometryType() = 'FullGlobe' THEN NULL ELSE geometry::STGeomFromWKB([y].STAsBinary(), 0).STEnvelope() END AS [e]) AS [__mssql_env]) = 1 THEN 1 ELSE 0 END = 1);
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('geography points, no point path: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
SELECT @x0 = 0, @y0 = 40, @x1 = 20, @y1 = 60;
SELECT @t0 = SYSDATETIME(), @c0 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
SELECT @n = COUNT(*) FROM dbo.x4_geo WHERE (CASE WHEN [y].STIsValid() = 0 THEN 1 WHEN [y].Lat IS NOT NULL THEN CASE WHEN [y].Long >= @x0 AND [y].Long <= @x1 AND [y].Lat >= @y0 AND [y].Lat <= @y1 THEN 1 ELSE 0 END WHEN (SELECT CASE WHEN ([__mssql_env].[e].STPointN(1).STX <= @x1 OR [__mssql_env].[e].STPointN(3).STX <= @x1) AND ([__mssql_env].[e].STPointN(1).STX >= @x0 OR [__mssql_env].[e].STPointN(3).STX >= @x0) AND ([__mssql_env].[e].STPointN(1).STY <= @y1 OR [__mssql_env].[e].STPointN(3).STY <= @y1) AND ([__mssql_env].[e].STPointN(1).STY >= @y0 OR [__mssql_env].[e].STPointN(3).STY >= @y0) THEN 1 ELSE 0 END FROM (SELECT CASE WHEN [y].STGeometryType() = 'FullGlobe' THEN NULL ELSE geometry::STGeomFromWKB([y].STAsBinary(), 0).STEnvelope() END AS [e]) AS [__mssql_env]) = 1 THEN 1 ELSE 0 END = 1);
SELECT @c1 = cpu_time FROM sys.dm_exec_requests WHERE session_id = @@SPID;
PRINT CONCAT('geography points, as shipped: rows=', @n, ' cpu_ms=', @c1 - @c0, ' wall_ms=', DATEDIFF(ms, @t0, SYSDATETIME()));
GO
DROP TABLE IF EXISTS dbo.x4_pts; DROP TABLE IF EXISTS dbo.x4_poly; DROP TABLE IF EXISTS dbo.x4_geo;
GO
