-- Spec 090 (row counts): the version cleaner's changes of a table's count, told by the log alone (accelerated database
-- recovery, SQL Server 2019 on). A rolled back transaction leaves the count wrong and its rows on the pages; the cleaner
-- takes them off and sets the count right, which no record of a checkpoint says in a log backup taken right after it: the
-- cleaner's own records do (LOP_STRIP_VERSION_INFO's rows; from 2022 the number each LOP_REVERT_ROW holds).
--   ins, del  rows inserted, and rows deleted
--   k, k_page rows deleted, inserted, inserted again under their keys, and made too long for their pages (PAGE-compressed)
--   ix, h     beside a nonclustered index, and a heap (none grown: a heap's count then stays wrong for good from 2022 on)
--   cs        a clustered columnstore: its delete bitmap and its delta store
--   cs_load   one with rows in its delta store, and a load rolled back over several of its pages: the rows it put on new
--             pages were never counted, which the cleaner's record says (its fifth element)
--   an_full   the rows; an_log1 the rolled back transaction and a checkpoint; an_log2 the cleaner, no checkpoint after it
-- Every table has its 1500 rows in every version. 2025's committed under test/data/backup/adr_counts. Synthetic rows only
-- (T4); every backup compressed.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_counts') IS NOT NULL
BEGIN
	ALTER DATABASE bak_adr_counts SET SINGLE_USER WITH ROLLBACK IMMEDIATE; -- a missed attempt ended inside it
	DROP DATABASE bak_adr_counts;
END
GO
CREATE DATABASE bak_adr_counts;
GO
ALTER DATABASE bak_adr_counts SET RECOVERY FULL;
ALTER DATABASE bak_adr_counts SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_counts;
GO
CREATE TABLE dbo.src (id int NOT NULL PRIMARY KEY);
INSERT dbo.src SELECT TOP 1500 ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.ins (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.del (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.k (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.k_page (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.ix (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(3000) NULL, INDEX ix_v (v));
CREATE TABLE dbo.h (id int NOT NULL, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.cs (id int NOT NULL, v int NOT NULL, s varchar(100) NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT dbo.ins SELECT id, 1, REPLICATE('a', 100) FROM dbo.src;
INSERT dbo.del SELECT id, 1, REPLICATE('a', 100) FROM dbo.src;
INSERT dbo.k SELECT id, 1, REPLICATE('a', 100) FROM dbo.src;
INSERT dbo.k_page SELECT id, 1, REPLICATE('a', 100) FROM dbo.src;
INSERT dbo.ix SELECT id, 1, REPLICATE('a', 100) FROM dbo.src;
INSERT dbo.h SELECT id, 1, REPLICATE('a', 100) FROM dbo.src;
INSERT dbo.cs SELECT id, 1, REPLICATE('a', 50) FROM dbo.src;
ALTER INDEX cci ON dbo.cs REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
CREATE TABLE dbo.cs_load (id int NOT NULL, v int NOT NULL, s varchar(100) NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT dbo.cs_load SELECT id, 1, REPLICATE('a', 50) FROM dbo.src WHERE id <= 1400;
ALTER INDEX cci ON dbo.cs_load REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
INSERT dbo.cs_load SELECT id, 1, REPLICATE('a', 50) FROM dbo.src WHERE id > 1400;
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_counts TO DISK = '$(DIR)/an_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'an_full';
GO
BEGIN TRAN;
INSERT dbo.ins SELECT id + 10000, 9, 'gone' FROM dbo.src WHERE id <= 350;
DELETE dbo.del WHERE id % 3 = 0;
DELETE dbo.k WHERE id % 7 = 0;
INSERT dbo.k SELECT id + 10000, 9, 'gone' FROM dbo.src WHERE id <= 200;
INSERT dbo.k SELECT id, 9, 'again' FROM dbo.src WHERE id % 14 = 0;
UPDATE dbo.k SET s = REPLICATE('b', 1500) WHERE id % 5 = 0;
DELETE dbo.k_page WHERE id % 7 = 0;
INSERT dbo.k_page SELECT id + 10000, 9, 'gone' FROM dbo.src WHERE id <= 200;
INSERT dbo.k_page SELECT id, 9, 'again' FROM dbo.src WHERE id % 14 = 0;
DELETE dbo.ix WHERE id % 7 = 0;
INSERT dbo.ix SELECT id + 10000, 9, 'gone' FROM dbo.src WHERE id <= 200;
UPDATE dbo.ix SET v = v + 1 WHERE id % 2 = 0;
DELETE dbo.h WHERE id % 7 = 0;
INSERT dbo.h SELECT id + 10000, 9, 'gone' FROM dbo.src WHERE id <= 200;
DELETE dbo.cs WHERE id % 7 = 0;
INSERT dbo.cs SELECT id + 10000, 9, 'gone' FROM dbo.src WHERE id <= 200;
INSERT dbo.cs_load SELECT id + 10000, 9, 'gone' FROM dbo.src WHERE id <= 600;
ROLLBACK;
IF NOT EXISTS (SELECT 1 FROM sys.dm_tran_aborted_transactions WHERE database_id = DB_ID())
	THROW 50000, 'no aborted transaction is kept: its rows were undone on the pages', 1;
CHECKPOINT;
GO
BACKUP LOG bak_adr_counts TO DISK = '$(DIR)/an_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'an_log1';
IF NOT EXISTS (SELECT 1 FROM sys.dm_tran_aborted_transactions WHERE database_id = DB_ID())
	THROW 50000, 'the version cleaner came before the log backup ended: the next would not test it', 1;
GO
EXEC sys.sp_persistent_version_cleanup N'bak_adr_counts';
DECLARE @w int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_tran_aborted_transactions WHERE database_id = DB_ID())
BEGIN
	IF @w > 100 THROW 50000, 'the version cleaner did not finish', 1;
	SET @w += 1;
	WAITFOR DELAY '00:00:00.200';
	EXEC sys.sp_persistent_version_cleanup N'bak_adr_counts';
END
BACKUP LOG bak_adr_counts TO DISK = '$(DIR)/an_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'an_log2';
IF EXISTS (SELECT 1 FROM sys.dm_db_partition_stats p JOIN sys.objects o ON o.object_id = p.object_id
           WHERE o.type = 'U' AND p.index_id <= 1 AND o.name NOT LIKE 'cs%' GROUP BY p.object_id HAVING SUM(p.row_count) <> 1500)
	THROW 50000, 'the version cleaner left a count wrong', 1;
GO
USE master;
GO
