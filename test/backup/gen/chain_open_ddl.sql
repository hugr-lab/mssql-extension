-- Spec 090 (row counts, roborev job 3045 on #827): a chain variant in which a transaction that changes sysrowsets is
-- open across a log backup and commits in the next. generate.sh runs this (the tables and the full), then
-- chain_open_ddl_t.sql in the background and chain_open_ddl_l1.sql, chain_open_ddl_l2.sql in order.
--   r        a clustered table T REBUILDs (a new rowset, its sysrowsets row inserted with its count)
--   hr       a heap T REBUILDs
--   tr       a clustered table T TRUNCATEs, then inserts 50 rows into
--   control  T's signal to commit; ready, T's that its changes are made (a table of its own: T holds its row's lock)
-- Version 2 (the full, then cod_log1) ends with T open: its changes undone, its rows none of the counts. Version 3
-- (then cod_log2) has T committed and rows changed after it: read over version 2's redo stage, the count T's rowset
-- rows set must be each rowset's base there too, as it is when version 3 is read from its base.
-- The full is compressed (the fixture is committed); the log backups are not. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_chain_ddl') IS NOT NULL DROP DATABASE bak_chain_ddl;
GO
CREATE DATABASE bak_chain_ddl;
ALTER DATABASE bak_chain_ddl SET RECOVERY FULL;
GO
USE bak_chain_ddl;
GO
CREATE TABLE dbo.control (t_commit bit NOT NULL);
INSERT INTO dbo.control VALUES (0);
CREATE TABLE dbo.ready (t_ready bit NOT NULL);
INSERT INTO dbo.ready VALUES (0);
CREATE TABLE dbo.r (id int NOT NULL PRIMARY KEY, v int NOT NULL, pad char(100) NOT NULL);
CREATE TABLE dbo.hr (id int NOT NULL, v int NOT NULL, pad char(100) NOT NULL);
CREATE TABLE dbo.tr (id int NOT NULL PRIMARY KEY, v int NOT NULL, pad char(100) NOT NULL);
GO
WITH n AS (SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.r SELECT i, i, 'r' FROM n;
WITH n AS (SELECT TOP (600) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.hr SELECT i, i, 'h' FROM n;
WITH n AS (SELECT TOP (800) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.tr SELECT i, i, 't' FROM n;
GO
CHECKPOINT;
GO
USE master;
GO
BACKUP DATABASE bak_chain_ddl TO DISK = '$(DIR)/cod_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'cod_full';
GO
-- No automatic checkpoint until cod_log2 (chain_open_ddl_l2.sql turns it back on): a checkpoint's counts would set
-- every rowset's base and hide what the rows after the last one are counted from.
DBCC TRACEON (3505, -1) WITH NO_INFOMSGS;
GO
-- Rows into tr after the full, committed before T: counted from the full's base, before T's TRUNCATE sets tr's count.
USE bak_chain_ddl;
GO
WITH n AS (SELECT TOP (20) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.tr SELECT 1000 + i, i, 't before' FROM n;
GO
