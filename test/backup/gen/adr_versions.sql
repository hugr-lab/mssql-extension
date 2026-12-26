-- The adr_versions fixture (spec 090, ADR): versions no other adr fixture has (SQL Server 2019 on). One aborted
-- transaction changes a heap's moved rows, whose differences are of the row's record without its back pointer -- a fixed
-- column, a string kept as long, cut, grown and set to NULL, changed once and more, deleted --, inserts rows under keys
-- deleted before (r_), by a committed statement and by itself, and loads empty clustered tables and updates the rows
-- (e_), whose version tags' slots in the version store have a bit that is no part of them. Beside each table with rows is
-- <table>_want, its rows before the transaction; an e_ table has none. adr_versions_full. Not on 2017.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_versions') IS NOT NULL DROP DATABASE bak_adr_versions;
GO
CREATE DATABASE bak_adr_versions;
GO
ALTER DATABASE bak_adr_versions SET RECOVERY SIMPLE;
ALTER DATABASE bak_adr_versions SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_versions;
GO
CREATE TABLE dbo.f_heap (id int NOT NULL, v int NOT NULL, f char(6) NULL, s varchar(3000) NULL, t varchar(40) NULL);
CREATE TABLE dbo.f_heap_row (id int NOT NULL, v int NOT NULL, f char(6) NULL, s varchar(3000) NULL, t varchar(40) NULL) WITH (DATA_COMPRESSION = ROW);
CREATE TABLE dbo.f_heap_page (id int NOT NULL, v int NOT NULL, f char(6) NULL, s varchar(3000) NULL, t varchar(40) NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.r_key (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(200) NULL);
CREATE TABLE dbo.r_key_row (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = ROW), v int NOT NULL, s varchar(200) NULL);
CREATE TABLE dbo.r_key_page (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v int NOT NULL, s varchar(200) NULL);
CREATE TABLE dbo.e_key (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(200) NULL);
CREATE TABLE dbo.e_key_row (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = ROW), v int NOT NULL, s varchar(200) NULL);
CREATE TABLE dbo.e_key_page (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v int NOT NULL, s varchar(200) NULL);
SELECT TOP 1500 CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS id INTO dbo.n FROM sys.all_columns a CROSS JOIN sys.all_columns b;
GO
-- Committed: three rows in four of a heap moved, some of them cut, set to NULL or deleted since; every third key deleted.
DECLARE @t sysname, @q nvarchar(max);
DECLARE c CURSOR LOCAL STATIC FOR SELECT name FROM sys.tables WHERE name LIKE '[fr][_]%' ORDER BY name;
OPEN c;
FETCH c INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	IF @t LIKE 'f[_]%'
		SET @q = N'INSERT dbo.' + @t + N' SELECT id, 1, ''ab'', REPLICATE(CHAR(65 + id % 26), 20), NULL FROM dbo.n;
UPDATE dbo.' + @t + N' SET s = LEFT(REPLICATE(CONVERT(varchar(12), id * 7919) + ''.'', 60), 300) WHERE id % 4 <> 0;
UPDATE dbo.' + @t + N' SET t = ''tail'' + CONVERT(varchar(9), id) WHERE id % 3 = 0;
UPDATE dbo.' + @t + N' SET s = LEFT(s, 30) WHERE id % 5 = 0;
UPDATE dbo.' + @t + N' SET s = NULL WHERE id % 7 = 0;
UPDATE dbo.' + @t + N' SET s = NULL, t = NULL WHERE id % 11 = 0;
DELETE dbo.' + @t + N' WHERE id % 13 = 0;';
	ELSE
		SET @q = N'INSERT dbo.' + @t + N' SELECT id, 1, REPLICATE(CHAR(65 + id % 26), 40) FROM dbo.n;
UPDATE dbo.' + @t + N' SET v = 2 WHERE id % 4 = 0;
DELETE dbo.' + @t + N' WHERE id % 3 = 0;';
	SET @q += N'SELECT * INTO dbo.' + @t + N'_want FROM dbo.' + @t + N';';
	EXEC (@q);
	FETCH c INTO @t;
END
GO
-- The committed changes' tags taken off the rows: the version of a row that has one goes to the version store, and only
-- a row with none keeps the difference beside it.
CHECKPOINT;
EXEC sys.sp_persistent_version_cleanup N'bak_adr_versions';
WAITFOR DELAY '00:00:05';
EXEC sys.sp_persistent_version_cleanup N'bak_adr_versions';
GO
-- Aborted, by id / 4 % 16 in the heaps: a statement each.
DECLARE @t sysname, @k int, @set nvarchar(200), @q nvarchar(max) = N'';
DECLARE @c TABLE (n int IDENTITY PRIMARY KEY, k int, s nvarchar(200));
INSERT @c (k, s) VALUES (0, N'v = v + 1'), (1, N's = REVERSE(s)'), (2, N's = LEFT(s, 12)'), (3, N's = s + ''xy'''),
	(4, N't = ''new'''), (5, N's = NULL, t = NULL'), (6, N'v = v + 1'), (6, N'v = v + 1'), (7, N's = LEFT(s, 10)'),
	(7, N'v = 9'), (7, N's = ''zz'''), (8, NULL), (9, N'v = 5'), (9, NULL),
	(10, N'v = 7, s = LEFT(s, 9), t = ''q'', f = ''zz'''), (11, N'f = NULL'), (12, N's = REVERSE(s)'),
	(12, N't = ''again'''), (12, N'f = ''c'''), (12, NULL), (13, N't = NULL'), (14, N's = REPLICATE(''w'', 2500)'),
	(15, N'v = 3'), (15, N's = REPLICATE(''w'', 2500)'), (15, N'v = 4');
SELECT @q += CASE WHEN c.s IS NULL THEN N'DELETE dbo.' + t.name ELSE N'UPDATE dbo.' + t.name + N' SET ' + c.s END
	+ N' WHERE id / 4 % 16 = ' + CONVERT(nvarchar(9), c.k) + N';' + NCHAR(10)
FROM @c c CROSS JOIN sys.tables t WHERE t.name IN ('f_heap', 'f_heap_row', 'f_heap_page') ORDER BY t.name, c.n;
SELECT @q += REPLACE(N'INSERT dbo.@t SELECT id, 9, ''again'' FROM dbo.n WHERE id % 3 = 0;
DELETE dbo.@t WHERE id % 5 = 1;
INSERT dbo.@t SELECT id, 8, ''twice'' FROM dbo.n WHERE id % 5 = 1 AND id % 3 <> 0;
DELETE dbo.@t WHERE id % 7 = 2;
', N'@t', name) FROM sys.tables WHERE name IN ('r_key', 'r_key_row', 'r_key_page');
SELECT @q += REPLACE(N'INSERT dbo.@t SELECT id, 9, ''new'' FROM dbo.n;
UPDATE dbo.@t SET v = v + 1, s = REPLICATE(''u'', 60) WHERE id % 5 = 2;
', N'@t', name) FROM sys.tables WHERE name IN ('e_key', 'e_key_row', 'e_key_page');
SET @q = N'BEGIN TRAN;' + NCHAR(10) + @q + N'ROLLBACK;';
EXEC (@q);
GO
BACKUP DATABASE bak_adr_versions TO DISK = '$(DIR)/adr_versions_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'adr_versions_full';
GO
