-- The adr_columnstore fixture: clustered columnstores of a database under accelerated database recovery (SQL Server 2019
-- on), where a large rollback leaves the aborted transaction's rows on the pages: delete bitmaps, delta stores, the
-- rowgroups' and segments' own catalog rows. Rows deleted and updated in compressed rowgroups and in delta stores, one
-- table's by two aborted transactions with a committed one between, one's rolled back to savepoints, a bulk load rolled
-- back (its rowgroup stays, INVISIBLE), and DDL rolled back: TRUNCATE, one partition's TRUNCATE and SWITCH, REBUILD, a
-- heap made a columnstore and one made a heap, a column added (one dropped: adr_columnstore_drop.sql). adr_columnstore_full, compressed; then
-- adr_columnstore_changes.sql's differential. Not on 2017. Synthetic rows only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_columnstore') IS NOT NULL DROP DATABASE bak_adr_columnstore;
GO
CREATE DATABASE bak_adr_columnstore;
GO
ALTER DATABASE bak_adr_columnstore SET RECOVERY SIMPLE;
ALTER DATABASE bak_adr_columnstore SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_columnstore;
GO
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (1001, 2001);
CREATE PARTITION SCHEME ps AS PARTITION pf ALL TO ([PRIMARY]);
GO
CREATE TABLE dbo.c_del (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.c_arch (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE WITH (DATA_COMPRESSION = COLUMNSTORE_ARCHIVE));
CREATE TABLE dbo.c_open (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.c_mixed (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.c_max (id int NOT NULL, v int NOT NULL, s varchar(max) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.c_key (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE, INDEX ux UNIQUE NONCLUSTERED (id));
CREATE TABLE dbo.c_twice (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.c_save (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.c_part (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE) ON ps (id);
CREATE TABLE dbo.c_part_out (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE) ON [PRIMARY];
CREATE TABLE dbo.d_trunc (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.d_rebuild (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.d_made (id int NOT NULL, v int NOT NULL, s varchar(200) NULL);
CREATE TABLE dbo.d_heap (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.d_add (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.d_bulk (id int NOT NULL, v int NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
GO
-- 3,000 rows each, compressed but in c_open, d_bulk and the heap d_made; then 500 more in a delta store of c_mixed, c_part,
-- c_max and c_key; a few of c_del's and c_mixed's deleted by a committed statement.
SELECT TOP 3000 CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS id INTO #n FROM sys.all_columns a CROSS JOIN sys.all_columns b;
DECLARE @t sysname, @q nvarchar(max);
DECLARE c CURSOR LOCAL FOR SELECT name FROM sys.tables WHERE name LIKE '[cd][_]%' AND name NOT IN ('d_bulk', 'c_part_out') ORDER BY name;
OPEN c;
FETCH c INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @q = N'INSERT dbo.~ SELECT id, id * 3, CONCAT(REPLICATE(CHAR(65 + id % 26), id % 30), id) FROM #n;';
	IF @t NOT IN ('c_open', 'd_made')
		SET @q += N'ALTER INDEX cci ON dbo.~ REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);';
	IF @t IN ('c_mixed', 'c_part', 'c_max', 'c_key')
		SET @q += N'INSERT dbo.~ SELECT id + 3000, id, CONCAT(''delta'', id) FROM #n WHERE id <= 500;';
	IF @t IN ('c_del', 'c_mixed')
		SET @q += N'DELETE dbo.~ WHERE id % 50 = 7;';
	SET @q = REPLACE(@q, '~', @t);
	EXEC (@q);
	FETCH c INTO @t;
END
UPDATE dbo.c_max SET s = REPLICATE(CONVERT(varchar(max), CONCAT(id, '.')), 3000) WHERE id > 3400;
INSERT dbo.d_bulk SELECT id, id * 3 FROM #n;
DROP TABLE #n;
GO
CHECKPOINT;
GO
-- The large transaction, aborted.
BEGIN TRAN;
DECLARE @t sysname, @q nvarchar(max);
DECLARE c CURSOR LOCAL FOR SELECT name FROM sys.tables WHERE name LIKE 'c[_]%' AND name NOT IN ('c_save', 'c_part_out') ORDER BY name;
OPEN c;
FETCH c INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @q = REPLACE(N'DELETE dbo.~ WHERE id % 9 = 0;
UPDATE dbo.~ SET v = 2, s = ''changed'' WHERE id % 9 = 3;
UPDATE dbo.~ SET s = NULL WHERE id % 9 = 3;
UPDATE dbo.~ SET v = 3 WHERE id % 9 = 4;
DELETE dbo.~ WHERE id % 9 = 4;
INSERT dbo.~ SELECT id + 10000, 4, ''inserted'' FROM dbo.d_made WHERE id % 3 = 0;
DELETE dbo.~ WHERE id > 12000;', '~', @t);
	EXEC (@q);
	FETCH c INTO @t;
END
TRUNCATE TABLE dbo.c_part WITH (PARTITIONS (1));
ALTER TABLE dbo.c_part SWITCH PARTITION 2 TO dbo.c_part_out;
TRUNCATE TABLE dbo.d_trunc;
ALTER INDEX cci ON dbo.d_rebuild REBUILD;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.d_made;
DROP INDEX cci ON dbo.d_heap;
ALTER TABLE dbo.d_add ADD extra int NOT NULL DEFAULT 5;
INSERT dbo.d_bulk WITH (TABLOCK) SELECT TOP 110000 100000 + CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))), 1 FROM sys.all_columns a CROSS JOIN sys.all_columns b;
ROLLBACK;
GO
-- A committed transaction over c_twice, then another aborted one, over rows the first aborted one changed as well.
UPDATE dbo.c_twice SET v = 10 WHERE id % 6 = 0;
DELETE dbo.c_twice WHERE id % 27 = 0;
GO
BEGIN TRAN;
UPDATE dbo.c_twice SET v = 11, s = 'second' WHERE id % 3 <> 0;
DELETE dbo.c_twice WHERE id % 3 = 0;
ROLLBACK;
GO
-- A committed transaction that rolled back to a savepoint twice: its rows before and after stay.
BEGIN TRAN;
UPDATE dbo.c_save SET v = 20 WHERE id % 5 = 0;
SAVE TRAN one;
UPDATE dbo.c_save SET v = 21, s = 'undone';
ROLLBACK TRAN one;
UPDATE dbo.c_save SET v = 22 WHERE id % 5 = 1;
SAVE TRAN two;
DELETE dbo.c_save WHERE id % 2 = 0;
ROLLBACK TRAN two;
DELETE dbo.c_save WHERE id % 5 = 2;
COMMIT;
GO
CHECKPOINT;
GO
-- The row counts the backup holds, for generate.sh's steady_golden: the server corrects them on its own a while later.
DROP TABLE IF EXISTS tempdb.dbo.row_counts;
SELECT p.partition_id, p.rows INTO tempdb.dbo.row_counts FROM sys.partitions p JOIN sys.tables t ON t.object_id = p.object_id JOIN sys.indexes i ON i.object_id = p.object_id AND i.index_id = p.index_id WHERE i.type IN (0, 1);
GO
BACKUP DATABASE bak_adr_columnstore TO DISK = '$(DIR)/adr_columnstore_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'adr_columnstore_full';
GO
