-- The adr fixture (owner, 2026-12-22): a database under accelerated database recovery (SQL Server 2019 on), where a
-- large rollback leaves the aborted transaction's rows on the pages and the reader finds each row's version before it.
-- Tables of every row form -- a clustered one, heaps (uncompressed, ROW and PAGE, their rows forwarded, deleted while
-- forwarded, moved again), values off row changed in place, rewritten and deleted --, one changed by two aborted
-- transactions with a committed one between, one whose committed transaction rolled back to savepoints, and DDL rolled
-- back beside the rows: columns added, dropped and retyped, a table dropped, renamed, truncated, rebuilt. The version
-- store in a filegroup, so a file, of its own (its file id is in the rows' version tags); row versioning on as well.
-- adr_full, compressed; then adr_changes.sql's adr_diff. Not on 2017.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr') IS NOT NULL DROP DATABASE bak_adr;
GO
CREATE DATABASE bak_adr;
GO
ALTER DATABASE bak_adr SET RECOVERY SIMPLE;
ALTER DATABASE bak_adr ADD FILEGROUP versions;
ALTER DATABASE bak_adr ADD FILE (NAME = 'bak_adr_versions', FILENAME = '/var/opt/mssql/data/bak_adr_versions.ndf', SIZE = 8MB) TO FILEGROUP versions;
GO
ALTER DATABASE bak_adr SET READ_COMMITTED_SNAPSHOT ON WITH ROLLBACK IMMEDIATE;
ALTER DATABASE bak_adr SET ACCELERATED_DATABASE_RECOVERY = ON (PERSISTENT_VERSION_STORE_FILEGROUP = versions) WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr;
GO
CREATE TABLE dbo.a_key (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.a_heap (id int NOT NULL, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.a_heap_row (id int NOT NULL, v int NOT NULL, s varchar(3000) NULL) WITH (DATA_COMPRESSION = ROW);
CREATE TABLE dbo.a_heap_page (id int NOT NULL, v int NOT NULL, s varchar(3000) NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.a_key_page (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.a_lob (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(max) NULL);
CREATE TABLE dbo.a_twice (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.a_save (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.d_add (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(100) NULL);
CREATE TABLE dbo.d_drop (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(100) NULL);
CREATE TABLE dbo.d_alter (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(100) NULL);
CREATE TABLE dbo.d_gone (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(100) NULL);
CREATE TABLE dbo.d_name (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(100) NULL);
CREATE TABLE dbo.d_trunc (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(100) NULL);
CREATE TABLE dbo.d_rebuild (id int NOT NULL, v int NOT NULL, s varchar(100) NULL);
GO
-- 1,500 rows each; a third of the wide ones grown, which forwards a heap's.
SELECT TOP 1500 CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS id INTO #n FROM sys.all_columns a CROSS JOIN sys.all_columns b;
DECLARE @t sysname, @q nvarchar(max);
DECLARE c CURSOR LOCAL FOR SELECT name FROM sys.tables WHERE name LIKE '[ad][_]%' ORDER BY name;
OPEN c;
FETCH c INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @q = N'INSERT dbo.' + @t + N' SELECT id, 1, REPLICATE(CHAR(65 + id % 26), 40) FROM #n;';
	IF @t LIKE 'a[_]heap%'
		SET @q += N'UPDATE dbo.' + @t + N' SET s = REPLICATE(CONVERT(varchar(12), id * 7919), 80) WHERE id % 3 = 0;';
	IF @t = 'a_lob'
		SET @q += N'UPDATE dbo.a_lob SET s = REPLICATE(CONVERT(varchar(max), CONVERT(varchar(12), id * 7919) + ''.''), 1500) WHERE id % 3 = 0 OR id % 9 = 8;';
	EXEC (@q);
	FETCH c INTO @t;
END
DROP TABLE #n;
GO
-- A heap's rows moved twice, by committed statements alone: each leaves a ghost forwarded record where it was between.
CREATE TABLE dbo.m_heap (id int NOT NULL, v int NOT NULL, s varchar(3000) NULL);
INSERT dbo.m_heap SELECT id, 1, REPLICATE('a', 50) FROM dbo.d_add;
UPDATE dbo.m_heap SET s = REPLICATE('b', 300) WHERE id % 5 = 0;
UPDATE dbo.m_heap SET s = REPLICATE('c', 2500) WHERE id % 10 = 0;
GO
CHECKPOINT;
GO
-- The large transaction, aborted: every way a row changes, and DDL among it.
BEGIN TRAN;
DECLARE @t sysname, @q nvarchar(max);
DECLARE c CURSOR LOCAL FOR SELECT name FROM sys.tables WHERE name LIKE 'a[_]%' AND name NOT IN ('a_save') ORDER BY name;
OPEN c;
FETCH c INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @q = REPLACE(N'DELETE dbo.~ WHERE id % 9 = 0;
UPDATE dbo.~ SET v = 2, s = REPLICATE(CONVERT(varchar(12), id * 104729), 200) WHERE id % 9 = 3;
UPDATE dbo.~ SET v = 3, s = ''x'' WHERE id % 9 = 6;
UPDATE dbo.~ SET v = 4 WHERE id % 9 = 1;
UPDATE dbo.~ SET v = 5, s = s + ''longer'' WHERE id % 9 = 1;
UPDATE dbo.~ SET s = NULL WHERE id % 9 = 2;
UPDATE dbo.~ SET v = 6 WHERE id % 9 = 4;
DELETE dbo.~ WHERE id % 9 = 4;
INSERT dbo.~ SELECT id, 7, ''again'' FROM dbo.d_add WHERE id % 9 = 4;
INSERT dbo.~ SELECT id + 5000, 8, ''inserted'' FROM dbo.d_add WHERE id % 9 = 5;
DELETE dbo.~ WHERE id > 6000;', '~', @t);
	EXEC (@q);
	FETCH c INTO @t;
END
-- Values off row the transaction did not touch before: a fragment changed in place.
UPDATE dbo.a_lob SET s.WRITE('patched', 20, 7) WHERE id % 9 = 8;
ALTER TABLE dbo.d_add ADD extra int NOT NULL DEFAULT 5;
ALTER TABLE dbo.d_drop DROP COLUMN s;
ALTER TABLE dbo.d_alter ALTER COLUMN v bigint NOT NULL;
DROP TABLE dbo.d_gone;
EXEC sp_rename 'dbo.d_name', 'd_name_new';
TRUNCATE TABLE dbo.d_trunc;
ALTER TABLE dbo.d_rebuild REBUILD WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.d_made (id int);
ROLLBACK;
GO
-- A committed transaction over a_twice, then another aborted one, over rows the first aborted one changed as well.
UPDATE dbo.a_twice SET v = 10 WHERE id % 2 = 0;
GO
BEGIN TRAN;
UPDATE dbo.a_twice SET v = 11, s = 'second' WHERE id % 3 <> 0;
DELETE dbo.a_twice WHERE id % 3 = 0;
ROLLBACK;
GO
-- A committed transaction that rolled back to a savepoint twice: its rows before and after stay.
BEGIN TRAN;
UPDATE dbo.a_save SET v = 20 WHERE id % 5 = 0;
SAVE TRAN one;
UPDATE dbo.a_save SET v = 21, s = 'undone';
ROLLBACK TRAN one;
UPDATE dbo.a_save SET v = 22 WHERE id % 5 = 1;
SAVE TRAN two;
DELETE dbo.a_save WHERE id % 2 = 0;
ROLLBACK TRAN two;
UPDATE dbo.a_save SET v = 23 WHERE id % 5 = 2;
COMMIT;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_adr TO DISK = '$(DIR)/adr_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'adr_full';
GO
