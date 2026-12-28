-- Spec 090: the version cleaner's work told by a log backup alone (accelerated database recovery, SQL Server 2019 on). A
-- full taken between a transaction's end and the cleaner: the log after it holds the transaction's LOP_FORGET_XACT and no
-- other record of it, neither its BEGIN nor its COMMIT, and it is not a transaction open at the log's end.
--   sp_com   a committed transaction that rolled a part back to a savepoint: its own rows stay tagged with it
--   heap_mv  a heap whose rows an aborted transaction made too long for their pages: once put back, the same rows in
--            records of another form -- no change between two versions
--   ff_full  the rows; ff_log1 both transactions; ff_full2 their rows still on the pages; ff_log2 the cleaner;
--   ff_diff  the same state as copied pages
-- 2025's committed under test/data/backup/adr_forget. Synthetic rows only (T4); every backup compressed.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_forget') IS NOT NULL
BEGIN
	ALTER DATABASE bak_adr_forget SET SINGLE_USER WITH ROLLBACK IMMEDIATE; -- a missed attempt ended inside it
	DROP DATABASE bak_adr_forget;
END
GO
CREATE DATABASE bak_adr_forget;
GO
ALTER DATABASE bak_adr_forget SET RECOVERY FULL;
ALTER DATABASE bak_adr_forget SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_forget;
GO
CREATE TABLE dbo.src (id int NOT NULL PRIMARY KEY);
INSERT dbo.src SELECT TOP 3000 ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.sp_com (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.heap_mv (id int NOT NULL, v int NOT NULL, s varchar(3000) NULL);
INSERT dbo.sp_com SELECT id, 1, REPLICATE('a', 100) FROM dbo.src;
INSERT dbo.heap_mv SELECT id, 1, REPLICATE('a', 200) FROM dbo.src;
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_forget TO DISK = '$(DIR)/ff_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ff_full';
GO
BEGIN TRAN;
UPDATE dbo.sp_com SET v = 2 WHERE id % 2 = 0;
INSERT dbo.sp_com SELECT id + 10000, 7, 'kept' FROM dbo.src WHERE id <= 500;
SAVE TRAN one;
UPDATE dbo.sp_com SET v = 99, s = 'undone';
ROLLBACK TRAN one;
UPDATE dbo.sp_com SET v = v + 10 WHERE id % 3 = 0;
COMMIT;
GO
BEGIN TRAN;
UPDATE dbo.heap_mv SET s = REPLICATE('b', 2500) WHERE id % 5 = 0;
UPDATE dbo.heap_mv SET v = 99;
ROLLBACK;
IF NOT EXISTS (SELECT 1 FROM sys.dm_tran_aborted_transactions WHERE database_id = DB_ID())
	THROW 50000, 'no aborted transaction is kept: its rows were undone on the pages', 1;
CHECKPOINT;
GO
BACKUP LOG bak_adr_forget TO DISK = '$(DIR)/ff_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ff_log1';
BACKUP DATABASE bak_adr_forget TO DISK = '$(DIR)/ff_full2.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ff_full2';
IF NOT EXISTS (SELECT 1 FROM sys.dm_tran_aborted_transactions WHERE database_id = DB_ID())
	THROW 50000, 'the version cleaner came before the full ended: the log after it would not test it', 1;
GO
EXEC sys.sp_persistent_version_cleanup N'bak_adr_forget';
DECLARE @w int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_tran_aborted_transactions WHERE database_id = DB_ID())
BEGIN
	IF @w > 100 THROW 50000, 'the version cleaner did not finish', 1;
	SET @w += 1;
	WAITFOR DELAY '00:00:00.200';
	EXEC sys.sp_persistent_version_cleanup N'bak_adr_forget';
END
CHECKPOINT;
GO
BACKUP LOG bak_adr_forget TO DISK = '$(DIR)/ff_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ff_log2';
BACKUP DATABASE bak_adr_forget TO DISK = '$(DIR)/ff_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'ff_diff';
GO
USE master;
GO
