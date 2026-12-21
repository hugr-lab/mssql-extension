-- Spec 090 C4b (owner, 2026-12-20): the shapes a chain of backups takes, in one database under FULL recovery, each
-- log backup a version: changes between any two of them -- table_changes, changed_tables, schema_changes -- checked
-- by compare_feed.py (every pair) and mssql_backup_chain_shapes.test; each version compared with RESTORE along its path
-- by compare_rows.sh's RECOVERY_CHAIN (chains.txt). Not in `chain`, which stays as 089 and 097 pinned it.
--   csh_full1  the first full
--   csh_log1   rows changed; T (chain_shapes_t.sql) begins, updating k, and stays open
--   csh_log2   DDL: a column added to ddl_t, ren_old renamed ren_new, a table made; rows changed; T still open
--   csh_log3   T TRUNCATEd tr, loaded it again and added a column to ddl_t, then committed: the TRUNCATE's transaction
--              began before csh_log1's end, so a step from csh_log2 reads it from csh_log1 on (C3's reach-back to W)
--   csh_copy   a copy-only log backup: a version of its own, on no other's path
--   csh_log4   ddl_t's column v widened (int to bigint), the table made dropped; rows changed
--   csh_full2  a full in the middle of the chain (the log chain runs on through it)
--   csh_log5   ddl_t's column c2 dropped; rows changed
--   csh_diff2  a differential over csh_full2
--   csh_log6   rows changed
--   then csh_full2 RESTOREd WITH REPLACE over the database: a new recovery fork
--   csh_log7   the new fork's first log backup, spanning the fork point: left out (D12), no base of its fork yet
--   csh_full3  the new fork's full
--   csh_log8   a table made, rows changed on the new fork
--   csh_tail   a tail-log backup (NORECOVERY): the database left restoring
-- This script makes the database and takes csh_full1; generate.sh then starts T and runs chain_shapes_p2.sql. Every data
-- backup compressed. The signals between the sessions are in dbo.phase (the point script's, read by T uncommitted).
SET NOCOUNT ON;
GO
IF DB_ID('bak_chain_shapes') IS NOT NULL
BEGIN
	IF DATABASEPROPERTYEX('bak_chain_shapes', 'Status') = 'ONLINE'
		ALTER DATABASE bak_chain_shapes SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
	DROP DATABASE bak_chain_shapes;
END;
GO
CREATE DATABASE bak_chain_shapes;
ALTER DATABASE bak_chain_shapes SET RECOVERY FULL;
GO
USE bak_chain_shapes;
GO
CREATE TABLE dbo.k (id int NOT NULL PRIMARY KEY, v int NOT NULL, note varchar(60) NOT NULL);
CREATE TABLE dbo.h (id int NOT NULL, v int NOT NULL, note varchar(60) NOT NULL);
CREATE TABLE dbo.lob (id int NOT NULL PRIMARY KEY, doc nvarchar(max) NULL);
CREATE TABLE dbo.tr (id int NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.ddl_t (id int NOT NULL PRIMARY KEY, v int NOT NULL, note varchar(40) NOT NULL);
CREATE TABLE dbo.ren_old (id int NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.phase (n int NOT NULL);
INSERT INTO dbo.phase VALUES (0);
GO
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.k SELECT i, i, CONCAT('k ', i) FROM n;
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h SELECT i, i, CONCAT('h ', i) FROM n;
-- Half the documents off row (past 8000 bytes), half in row.
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.lob SELECT i, REPLICATE(CONVERT(nvarchar(max), CONCAT(N'doc ', i, N' ')), IIF(i % 2 = 0, 1000, 3)) FROM n;
-- tr's rows on a few pages: TRUNCATEd and loaded with a few rows again, the reload can take back the page it freed,
-- which only the log tells (089 PR 1c).
WITH n AS (SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.tr SELECT i, i FROM n;
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.ddl_t SELECT i, i, CONCAT('d ', i) FROM n;
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.ren_old SELECT i, i FROM n;
GO
BACKUP DATABASE bak_chain_shapes TO DISK = '$(DIR)/csh_full1.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'csh_full1';
GO
USE master;
GO
