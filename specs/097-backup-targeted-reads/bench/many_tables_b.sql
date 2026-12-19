-- Spec 097 task 6: a synthetic database of 20000 tables of mixed sizes, the small ones in mixed extents.
-- Variant B: every table (and index) created first, the rows inserted after, so the catalog lies at the
-- file's head. Deterministic: table i's class, row count, keys and values follow from i.
--   i % 100 <  80: tiny,   1-30 rows (one page: a mixed extent)
--   i % 100 <  95: small,  60-359 rows (2-6 pages: mixed extents)
--   i % 100 <  99: medium, 1000-9999 rows
--   i % 100 == 99: large,  10000-69999 rows
-- Even i: a clustered primary key; odd i: a heap. Medium and large tables with i % 3 = 0 carry a nonclustered index.
SET NOCOUNT ON;
USE master;
IF DB_ID('many_tables_b') IS NOT NULL BEGIN ALTER DATABASE many_tables_b SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE many_tables_b; END;
CREATE DATABASE many_tables_b ON (NAME = many_tables_b, FILENAME = '/var/opt/mssql/data/many_tables_b.mdf', SIZE = 2048MB)
  LOG ON (NAME = many_tables_b_log, FILENAME = '/var/opt/mssql/data/many_tables_b_log.ldf', SIZE = 512MB);
ALTER DATABASE many_tables_b SET RECOVERY SIMPLE;
ALTER DATABASE many_tables_b SET MIXED_PAGE_ALLOCATION ON;
GO
USE many_tables_b;
GO
SET NOCOUNT ON;
CREATE TABLE dbo.numbers (n int NOT NULL PRIMARY KEY);
INSERT INTO dbo.numbers (n)
SELECT TOP (70000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) FROM sys.all_objects a CROSS JOIN sys.all_objects b;
DECLARE @s int = 0, @ddl nvarchar(100);
WHILE @s < 20 BEGIN
  SET @ddl = N'CREATE SCHEMA s' + RIGHT(N'0' + CAST(@s AS nvarchar(2)), 2);
  EXEC (@ddl);
  SET @s += 1;
END;
GO
SET NOCOUNT ON;
DECLARE @i int = 0, @rows int, @c int, @name nvarchar(200), @sql nvarchar(max);
WHILE @i < 20000 BEGIN
  SET @c = @i % 100;
  SET @rows = CASE WHEN @c < 80 THEN 1 + (@i * 37) % 30
                   WHEN @c < 95 THEN 60 + (@i * 53) % 300
                   WHEN @c < 99 THEN 1000 + (@i * 97) % 9000
                   ELSE 10000 + (@i * 131) % 60000 END;
  SET @name = N's' + RIGHT(N'0' + CAST(@i % 20 AS nvarchar(2)), 2) + N'.t' + RIGHT(N'0000' + CAST(@i AS nvarchar(5)), 5);
  SET @sql = N'CREATE TABLE ' + @name + N' (id int NOT NULL' + CASE WHEN @i % 2 = 0 THEN N' PRIMARY KEY' ELSE N'' END
    + N', k bigint NOT NULL, name varchar(40) NOT NULL, amount decimal(12, 2) NOT NULL, ts datetime2(3) NOT NULL);'
    + CASE WHEN @c >= 95 AND @i % 3 = 0 THEN N' CREATE INDEX ix_k ON ' + @name + N' (k);' ELSE N'' END;
  EXEC (@sql);
  SET @i += 1;
  IF @i % 2000 = 0 RAISERROR ('%d tables', 0, 1, @i) WITH NOWAIT;
END;
GO
SET NOCOUNT ON;
DECLARE @i int = 0, @rows int, @c int, @name nvarchar(200), @sql nvarchar(max);
WHILE @i < 20000 BEGIN
  SET @c = @i % 100;
  SET @rows = CASE WHEN @c < 80 THEN 1 + (@i * 37) % 30
                   WHEN @c < 95 THEN 60 + (@i * 53) % 300
                   WHEN @c < 99 THEN 1000 + (@i * 97) % 9000
                   ELSE 10000 + (@i * 131) % 60000 END;
  SET @name = N's' + RIGHT(N'0' + CAST(@i % 20 AS nvarchar(2)), 2) + N'.t' + RIGHT(N'0000' + CAST(@i AS nvarchar(5)), 5);
  SET @sql = N'INSERT INTO ' + @name + CASE WHEN @i % 2 = 1 THEN N' WITH (TABLOCK)' ELSE N'' END
    + N' (id, k, name, amount, ts) SELECT n, (CAST(n AS bigint) * 2654435761 + ' + CAST(@i AS nvarchar(10)) + N') % 4294967291,'
    + N' CONCAT(''item-'', (n * 7919 + ' + CAST(@i AS nvarchar(10)) + N') % 100003),'
    + N' CAST(((n * 31 + ' + CAST(@i AS nvarchar(10)) + N') % 100000) / 100.0 AS decimal(12, 2)),'
    + N' DATEADD(second, n * 17 + ' + CAST(@i AS nvarchar(10)) + N', ''2020-01-01'')'
    + N' FROM dbo.numbers WHERE n <= ' + CAST(@rows AS nvarchar(10)) + N';';
  EXEC (@sql);
  SET @i += 1;
  IF @i % 2000 = 0 RAISERROR ('%d tables', 0, 1, @i) WITH NOWAIT;
END;
GO
DROP TABLE dbo.numbers;
CHECKPOINT;
SELECT COUNT(*) AS tables FROM sys.tables;
SELECT SUM(a.total_pages) * 8 / 1024 AS used_mb, SUM(CASE WHEN a.total_pages < 8 THEN 1 ELSE 0 END) AS small_units
FROM sys.allocation_units a;
GO
