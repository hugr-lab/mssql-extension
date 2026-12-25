-- Spec 090: a small log chain of clustered columnstores under accelerated database recovery (SQL Server 2019
-- on), made for the SQL test (test/sql/backup/mssql_backup_adr_columnstore_chain.test): the forms of
-- adr_columnstore_chain a log version was once wrong for, without its open transactions. Not run by default; 2025's is
-- committed under test/data/backup/adr_columnstore_log.
--   kl_full  300 rows of each table in a compressed rowgroup, 100 more in a delta store
--   kl_log1  a large transaction rolled back: rows of every table, (max) values off row in max_delta's delta store, a
--            column added to ddl_add; savepoint's committed transaction with two rollbacks to savepoints; a load straight
--            into a compressed rowgroup rolled back (load_again)
--   kl_log2  another aborted transaction over max_delta; the load, committed
--   kl_log3  a row committed, then, seconds later, the version cleaner: the aborted rows leave the pages, the version
--            store's pages are freed
--   kl_log4  a committed change of every table, and an aborted one
--   kl_diff  the pages as they are at kl_log4's end
-- Synthetic rows only (T4); every backup compressed.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_columnstore_log') IS NOT NULL DROP DATABASE bak_adr_columnstore_log;
GO
CREATE DATABASE bak_adr_columnstore_log;
GO
ALTER DATABASE bak_adr_columnstore_log SET RECOVERY FULL;
ALTER DATABASE bak_adr_columnstore_log SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_columnstore_log;
GO
CREATE TABLE dbo.src (id int NOT NULL PRIMARY KEY);
INSERT dbo.src SELECT TOP 1200 ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_columns a CROSS JOIN sys.all_columns b;
-- Rows that make an aborted transaction a large one, whose changes stay on the pages.
CREATE TABLE dbo.filler (id int NOT NULL, v int NOT NULL);
CREATE TABLE dbo.max_delta (id int NOT NULL, v int NOT NULL, s varchar(max) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.ddl_add (id int NOT NULL, v int NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.savepoint (id int NOT NULL, v int NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.load_again (id int NOT NULL, v int NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT dbo.max_delta SELECT id, 1, 'row' FROM dbo.src WHERE id <= 300;
INSERT dbo.ddl_add SELECT id, 1, 'row' FROM dbo.src WHERE id <= 300;
INSERT dbo.savepoint SELECT id, 1, 'row' FROM dbo.src WHERE id <= 300;
ALTER INDEX cci ON dbo.max_delta REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.ddl_add REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.savepoint REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
INSERT dbo.max_delta SELECT id, 1, REPLICATE(CONVERT(varchar(max), CONCAT(id, '.')), 3000) FROM dbo.src WHERE id BETWEEN 301 AND 400;
INSERT dbo.ddl_add SELECT id, 1, 'delta' FROM dbo.src WHERE id BETWEEN 301 AND 400;
INSERT dbo.savepoint SELECT id, 1, 'delta' FROM dbo.src WHERE id BETWEEN 301 AND 400;
INSERT dbo.load_again SELECT id, 1, 'before' FROM dbo.src WHERE id <= 100;
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_columnstore_log TO DISK = '$(DIR)/kl_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kl_full';
GO
BEGIN TRAN;
INSERT dbo.filler SELECT id, 1 FROM dbo.src;
UPDATE dbo.max_delta SET v = 2, s = REPLICATE(CONVERT(varchar(max), CONCAT(id, '-')), 3000) WHERE id % 4 = 0;
DELETE dbo.max_delta WHERE id % 4 = 1;
UPDATE dbo.ddl_add SET v = 2 WHERE id % 3 = 0;
DELETE dbo.ddl_add WHERE id % 3 = 1;
ALTER TABLE dbo.ddl_add ADD extra int NOT NULL DEFAULT 5;
ROLLBACK;
GO
BEGIN TRAN;
UPDATE dbo.savepoint SET v = 20 WHERE id % 5 = 0;
SAVE TRAN one;
UPDATE dbo.savepoint SET v = 21, s = 'undone';
ROLLBACK TRAN one;
UPDATE dbo.savepoint SET v = 22 WHERE id % 5 = 1;
SAVE TRAN two;
DELETE dbo.savepoint WHERE id % 2 = 0;
INSERT dbo.savepoint SELECT id + 30000, 24, 'undone too' FROM dbo.src;
ROLLBACK TRAN two;
DELETE dbo.savepoint WHERE id % 5 = 2;
COMMIT;
GO
-- 102,400 rows or more go straight into a compressed rowgroup; the values repeat, so its segments are small.
BEGIN TRAN;
INSERT dbo.load_again WITH (TABLOCK) SELECT 200000 + a.id / 100, 8, 'aborted' FROM dbo.src a CROSS JOIN dbo.src b WHERE b.id <= 90 OPTION (MAXDOP 1);
ROLLBACK;
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_log TO DISK = '$(DIR)/kl_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kl_log1';
GO
BEGIN TRAN;
INSERT dbo.filler SELECT id, 2 FROM dbo.src;
UPDATE dbo.max_delta SET v = 3, s = REPLICATE(CONVERT(varchar(max), CONCAT(id, '+')), 2000) WHERE id % 3 = 0;
DELETE dbo.max_delta WHERE id % 3 = 1;
ROLLBACK;
INSERT dbo.load_again WITH (TABLOCK) SELECT 300000 + a.id / 100, 9, 'again' FROM dbo.src a CROSS JOIN dbo.src b WHERE b.id <= 90 OPTION (MAXDOP 1);
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_log TO DISK = '$(DIR)/kl_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kl_log2';
GO
-- A point between kl_log2 and the cleaner's work, about 4.5 s after kl_log2: the aborted rows still on the pages.
WAITFOR DELAY '00:00:02';
INSERT dbo.savepoint VALUES (500, 70, 'before the cleaner');
WAITFOR DELAY '00:00:03';
EXEC sys.sp_persistent_version_cleanup N'bak_adr_columnstore_log';
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_log TO DISK = '$(DIR)/kl_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kl_log3';
GO
UPDATE dbo.max_delta SET v = 40 WHERE id % 10 = 0;
UPDATE dbo.ddl_add SET v = 40 WHERE id % 10 = 0;
UPDATE dbo.savepoint SET v = 40 WHERE id % 10 = 0;
DELETE dbo.load_again WHERE id = 300000;
GO
BEGIN TRAN;
INSERT dbo.filler SELECT id, 3 FROM dbo.src;
UPDATE dbo.max_delta SET v = 50, s = NULL;
DELETE dbo.ddl_add;
UPDATE dbo.savepoint SET v = 50, s = 'undone';
ROLLBACK;
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_log TO DISK = '$(DIR)/kl_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kl_log4';
BACKUP DATABASE bak_adr_columnstore_log TO DISK = '$(DIR)/kl_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'kl_diff';
GO
USE master;
GO
