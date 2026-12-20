-- Spec 090 C3 (owner, 2026-12-20: changes between versions of a folder of several fulls): one database under FULL
-- recovery whose log chain runs across two fulls -- a full does not break it, so the changes between a version over the
-- first full and one over the second are in log backups that lie on neither version's path. Committed under
-- test/data/backup/chain_fulls (SQL Server 2025's); run by default, every pair of its versions checked by
-- mssql_backup_log_changes.test and compare_feed.py (the older state plus the changes between them equals the newer);
-- chained in chains.txt for compare_rows' RECOVERY_CHAIN, which compares each version with RESTORE (spec 090 C4a).
--   cf_full1   the first full
--   cf_log1    rows updated, deleted and inserted; LOB values grown
--   cf_log2    a clustered table REBUILT (its rows on new pages, the old ones freed); rows changed
--   cf_full2   the second full, taken while T (chain_fulls_t.sql) holds a transaction open (chain_fulls_f2.sql)
--   cf_log3    T committed after cf_full2; rows changed
--   cf_diff2   a differential over cf_full2: LOB values changed, rows deleted
--   cf_log4    a table TRUNCATEd and loaded again; rows changed
-- This script makes the database and runs up to cf_log2; generate.sh then starts T and runs chain_fulls_f2.sql. Every
-- data backup compressed.
SET NOCOUNT ON;
GO
IF DB_ID('bak_chain_fulls') IS NOT NULL
BEGIN
	ALTER DATABASE bak_chain_fulls SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
	DROP DATABASE bak_chain_fulls;
END;
GO
CREATE DATABASE bak_chain_fulls;
ALTER DATABASE bak_chain_fulls SET RECOVERY FULL;
GO
USE bak_chain_fulls;
GO
CREATE TABLE dbo.k (id int NOT NULL PRIMARY KEY, v int NOT NULL, note varchar(60) NOT NULL);
CREATE TABLE dbo.h (id int NOT NULL, v int NOT NULL, note varchar(60) NOT NULL);
CREATE TABLE dbo.lob (id int NOT NULL PRIMARY KEY, doc nvarchar(max) NULL);
CREATE TABLE dbo.r (id int NOT NULL PRIMARY KEY, v int NOT NULL, pad char(200) NOT NULL);
CREATE TABLE dbo.tr (id int NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.control (t_commit bit NOT NULL);
INSERT INTO dbo.control VALUES (0);
GO
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.k SELECT i, i, CONCAT('k ', i) FROM n;
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h SELECT i, i, CONCAT('h ', i) FROM n;
-- Half the documents off row (past 8000 bytes), half in row.
WITH n AS (SELECT TOP (200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.lob SELECT i, REPLICATE(CONVERT(nvarchar(max), CONCAT(N'doc ', i, N' ')), IIF(i % 2 = 0, 1000, 3)) FROM n;
WITH n AS (SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.r SELECT i, i, CONCAT('r ', i) FROM n;
WITH n AS (SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.tr SELECT i, i FROM n;
GO
BACKUP DATABASE bak_chain_fulls TO DISK = '$(DIR)/cf_full1.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'cf_full1';
GO
UPDATE dbo.k SET v = v + 100, note = CONCAT('k ', id, ' l1') WHERE id <= 50;
DELETE FROM dbo.h WHERE id BETWEEN 100 AND 120;
WITH n AS (SELECT TOP (20) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.k SELECT 3000 + i, i, CONCAT('k ', 3000 + i, ' l1') FROM n;
UPDATE dbo.lob SET doc = doc + REPLICATE(N'grown ', 500) WHERE id <= 10;
GO
BACKUP LOG bak_chain_fulls TO DISK = '$(DIR)/cf_log1.trn' WITH FORMAT, INIT, NAME = 'cf_log1';
GO
ALTER INDEX ALL ON dbo.r REBUILD;
UPDATE dbo.h SET v = v + 200, note = CONCAT('h ', id, ' l2') WHERE id BETWEEN 500 AND 540;
DELETE FROM dbo.k WHERE id BETWEEN 200 AND 210;
UPDATE dbo.r SET v = v + 1 WHERE id % 100 = 0;
GO
BACKUP LOG bak_chain_fulls TO DISK = '$(DIR)/cf_log2.trn' WITH FORMAT, INIT, NAME = 'cf_log2';
GO
