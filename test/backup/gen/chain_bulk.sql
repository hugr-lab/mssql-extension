-- Spec 090 C3's speed-ups (PR 6): minimally logged operations of every kind in a log chain across two fulls -- what a
-- step over a BULK_LOGGED window takes its pages from: the extents its log backups' data carry.
--   cb_full1   the chain's base, FULL recovery
--   cb_log1    a load into a new table, into a heap with rows, of large values, into a table TRUNCATEd before it, one
--              rolled back; an index made, a clustered index REBUILT; a bulk-loaded page changed after its load; T
--              (chain_bulk_t.sql) open with rows inserted; striped over two files, compressed
--              also values appended to by .WRITE, a load into a keyed table with rows
--   cb_log2    T loads more and commits; rows of loaded pages changed and deleted; not compressed
--   cb_full2   a full inside the window, after more loads
--   cb_log3    those loads' log backup, ending past cb_full2: taken, loaded before the full, dropped after it, its
--              extents another table's when they are carried; one row of indexed, changed in no other
--   cb_log4    under FULL again: a row changed
-- quiet and quiet_heap are touched by none of them.
SET NOCOUNT ON;
GO
IF DB_ID('bak_chain_bulk') IS NOT NULL
BEGIN
	ALTER DATABASE bak_chain_bulk SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
	DROP DATABASE bak_chain_bulk;
END;
GO
CREATE DATABASE bak_chain_bulk;
ALTER DATABASE bak_chain_bulk SET RECOVERY FULL;
GO
USE bak_chain_bulk;
GO
CREATE TABLE dbo.ready (id int NOT NULL PRIMARY KEY, t_ready int NOT NULL);
CREATE TABLE dbo.control (id int NOT NULL PRIMARY KEY, t_go int NOT NULL);
INSERT INTO dbo.ready VALUES (1, 0);
INSERT INTO dbo.control VALUES (1, 0);
CREATE TABLE dbo.src (id int NOT NULL PRIMARY KEY, v varchar(200) NOT NULL);
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.src SELECT i, CONCAT('row ', i, ' ', REPLICATE('x', i % 150)) FROM n;
SELECT id, v INTO dbo.grown FROM dbo.src WHERE id <= 500;
SELECT id, v INTO dbo.reloaded FROM dbo.src;
SELECT id, v INTO dbo.indexed FROM dbo.src;
SELECT id, v INTO dbo.quiet_heap FROM dbo.src;
CREATE TABLE dbo.rebuilt (id int NOT NULL PRIMARY KEY, v varchar(200) NOT NULL);
CREATE TABLE dbo.quiet (id int NOT NULL PRIMARY KEY, v varchar(200) NOT NULL);
INSERT INTO dbo.rebuilt SELECT id, v FROM dbo.src;
INSERT INTO dbo.quiet SELECT id, v FROM dbo.src;
CREATE TABLE dbo.rolled_back (id int NOT NULL, v varchar(200) NOT NULL);
CREATE TABLE dbo.open_load (id int NOT NULL, v varchar(200) NOT NULL);
CREATE TABLE dbo.taken (id int NOT NULL, v varchar(200) NOT NULL);
INSERT INTO dbo.taken SELECT id, v FROM dbo.src WHERE id <= 200;
CREATE TABLE dbo.keyed_load (id int NOT NULL PRIMARY KEY, v varchar(200) NOT NULL);
INSERT INTO dbo.keyed_load SELECT id * 2, v FROM dbo.src;
-- Values off row, more than a page each: a .WRITE append under BULK_LOGGED is minimally logged.
CREATE TABLE dbo.appended (id int NOT NULL PRIMARY KEY, v varchar(max) NOT NULL);
EXEC sp_tableoption 'dbo.appended', 'large value types out of row', 1;
INSERT INTO dbo.appended SELECT id, REPLICATE(CONVERT(varchar(max), CHAR(65 + id % 26)), 20000 + id) FROM dbo.src WHERE id <= 40;
CREATE TABLE dbo.lob_loaded (id int NOT NULL, v varchar(max) NOT NULL);
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_chain_bulk TO DISK = '$(DIR)/cb_full1.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'cb_full1';
GO
ALTER DATABASE bak_chain_bulk SET RECOVERY BULK_LOGGED;
GO
