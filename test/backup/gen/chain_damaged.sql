-- Spec 090 C4b (C4b-2): a tail-log backup of a damaged database -- its data file gone, the database RECOVERY_PENDING --
-- taken WITH NO_TRUNCATE (COPY_ONLY with CONTINUE_AFTER_ERROR): HEADERONLY's HasIncompleteMetaData (Flags 0x80), a
-- copy-only log backup a version over its path like any other (D12). RESTORE of cdm_full, cdm_log1 and cdm_tail gives the
-- database as it was when its file was removed; the reader's version 3 the same (measured on 2025: 990 rows of k).
--   cdm_full   the full (compressed)
--   cdm_log1   rows updated
--   cdm_tail   rows updated and deleted, a CHECKPOINT; the database taken offline, its data file removed by generate.sh,
--              brought online (it fails: RECOVERY_PENDING), then this backup (chain_damaged_tail.sql)
-- Committed under test/data/backup/chain_damaged; run by default.
SET NOCOUNT ON;
GO
IF DB_ID('bak_chain_damaged') IS NOT NULL DROP DATABASE bak_chain_damaged;
GO
CREATE DATABASE bak_chain_damaged;
ALTER DATABASE bak_chain_damaged SET RECOVERY FULL;
GO
USE bak_chain_damaged;
GO
CREATE TABLE dbo.k (id int NOT NULL PRIMARY KEY, v int NOT NULL);
WITH n AS (SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.k SELECT i, 1 FROM n;
GO
BACKUP DATABASE bak_chain_damaged TO DISK = '$(DIR)/cdm_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'cdm_full';
GO
UPDATE dbo.k SET v = 2 WHERE id <= 100;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_damaged TO DISK = '$(DIR)/cdm_log1.trn' WITH FORMAT, INIT, NAME = 'cdm_log1';
GO
UPDATE dbo.k SET v = 3 WHERE id BETWEEN 200 AND 250;
DELETE FROM dbo.k WHERE id > 990;
CHECKPOINT;
GO
USE master;
GO
ALTER DATABASE bak_chain_damaged SET OFFLINE WITH ROLLBACK IMMEDIATE;
GO
