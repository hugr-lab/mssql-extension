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
USE bak_adr;
GO
-- PAGE indexes of one page, not full, so in ROW form still when the transaction changes it. Made before the rows have
-- version tags: a tagged one's version goes to the version store.
CREATE TABLE dbo.k_late (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v int NOT NULL, s varchar(40) NULL);
CREATE TABLE dbo.w_late (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v int NOT NULL);
SELECT TOP 100 CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS id INTO #l FROM sys.all_columns;
INSERT dbo.k_late SELECT id * 8, 1000000 + id % 5, REPLICATE(CHAR(65 + id % 7), 12) FROM #l;
INSERT dbo.w_late SELECT id * 8, 1000000 + id % 5 FROM #l;
DROP TABLE #l;
GO
USE master;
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
-- One to eight columns apart from each other changed by one statement: a difference of as many parts beside the row, its
-- page with room for it.
CREATE TABLE dbo.p_parts (id int NOT NULL PRIMARY KEY, p1 binary(24) NOT NULL DEFAULT 0x01, v1 int NOT NULL DEFAULT 1, p2 binary(24) NOT NULL DEFAULT 0x02, v2 int NOT NULL DEFAULT 2, p3 binary(24) NOT NULL DEFAULT 0x03, v3 int NOT NULL DEFAULT 3, p4 binary(24) NOT NULL DEFAULT 0x04, v4 int NOT NULL DEFAULT 4, p5 binary(24) NOT NULL DEFAULT 0x05, v5 int NOT NULL DEFAULT 5, p6 binary(24) NOT NULL DEFAULT 0x06, v6 int NOT NULL DEFAULT 6, p7 binary(24) NOT NULL DEFAULT 0x07, v7 int NOT NULL DEFAULT 7, p8 binary(24) NOT NULL DEFAULT 0x08, v8 int NOT NULL DEFAULT 8);
INSERT dbo.p_parts (id) SELECT id FROM dbo.d_add;
ALTER INDEX ALL ON dbo.p_parts REBUILD WITH (FILLFACTOR = 40);
GO
-- Short rows, changed once: the whole row before beside the one after, where a difference would be longer.
CREATE TABLE dbo.w_key (id int NOT NULL PRIMARY KEY, v bigint NOT NULL);
CREATE TABLE dbo.w_heap (id int NOT NULL, v tinyint NOT NULL);
CREATE TABLE dbo.w_key_row (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = ROW), v bigint NOT NULL);
CREATE TABLE dbo.w_key_page (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v int NOT NULL, s varchar(20) NULL);
INSERT dbo.w_key SELECT id, id % 5 FROM dbo.d_add;
INSERT dbo.w_heap SELECT id, id % 5 FROM dbo.d_add;
INSERT dbo.w_key_row SELECT id, id % 5 FROM dbo.d_add;
INSERT dbo.w_key_page SELECT id, id % 5, CASE WHEN id % 2 = 0 THEN 'abcabc' END FROM dbo.d_add;
ALTER INDEX ALL ON dbo.w_key REBUILD WITH (FILLFACTOR = 40);
ALTER INDEX ALL ON dbo.w_key_row REBUILD WITH (FILLFACTOR = 40);
ALTER INDEX ALL ON dbo.w_key_page REBUILD WITH (FILLFACTOR = 40);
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
UPDATE dbo.p_parts SET v1 = 1000000 + id,
	v2 = CASE WHEN id % 8 >= 1 THEN 2000000 + id ELSE v2 END,
	v3 = CASE WHEN id % 8 >= 2 THEN 3000000 + id ELSE v3 END,
	v4 = CASE WHEN id % 8 >= 3 THEN 4000000 + id ELSE v4 END,
	v5 = CASE WHEN id % 8 >= 4 THEN 5000000 + id ELSE v5 END,
	v6 = CASE WHEN id % 8 >= 5 THEN 6000000 + id ELSE v6 END,
	v7 = CASE WHEN id % 8 >= 6 THEN 7000000 + id ELSE v7 END,
	v8 = CASE WHEN id % 8 >= 7 THEN 8000000 + id ELSE v8 END;
DECLARE w CURSOR LOCAL FOR SELECT name FROM sys.tables WHERE name LIKE 'w[_]%' ORDER BY name;
OPEN w;
FETCH w INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @q = REPLACE(N'UPDATE dbo.~ SET v = 12 WHERE id % 6 = 0;
UPDATE dbo.~ SET v = 0 WHERE id % 6 = 1;
UPDATE dbo.~ SET v = 200 WHERE id % 6 = 2;
DELETE dbo.~ WHERE id % 6 IN (2, 3);
UPDATE dbo.~ SET v = 13 WHERE id % 6 = 4;
UPDATE dbo.~ SET v = 14 WHERE id % 6 = 4;', '~', @t);
	EXEC (@q);
	FETCH w INTO @t;
END
UPDATE dbo.k_late SET v = 2000000 + id WHERE id % 40 = 0;
UPDATE dbo.k_late SET s = STUFF(s, 6, 2, '##') WHERE id % 40 = 8;
DELETE dbo.k_late WHERE id % 40 = 16;
UPDATE dbo.w_late SET v = 2000000 + id WHERE id % 40 IN (0, 8);
DELETE dbo.w_late WHERE id % 40 = 16;
-- Rows between them until the page is full, so compressed after its rows were changed: what lies beside a row is of its
-- ROW form.
INSERT dbo.k_late SELECT id * 8 + n, 1000000 + id % 5, REPLICATE(CHAR(65 + id % 7), 12) FROM dbo.d_add CROSS JOIN (VALUES (1), (2), (3), (4), (5), (6), (7)) x (n) WHERE id <= 100;
INSERT dbo.w_late SELECT id * 8 + n, 1000000 + id % 5 FROM dbo.d_add CROSS JOIN (VALUES (1), (2), (3), (4), (5), (6), (7)) x (n) WHERE id <= 100;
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
-- The row counts the backup holds, for generate.sh's steady_golden: the server corrects them on its own a while later.
DROP TABLE IF EXISTS tempdb.dbo.row_counts;
SELECT p.partition_id, p.rows INTO tempdb.dbo.row_counts FROM sys.partitions p JOIN sys.tables t ON t.object_id = p.object_id JOIN sys.indexes i ON i.object_id = p.object_id AND i.index_id = p.index_id WHERE i.type IN (0, 1);
GO
BACKUP DATABASE bak_adr TO DISK = '$(DIR)/adr_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'adr_full';
GO
