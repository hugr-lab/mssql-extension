-- Spec 090 PR 4 (the columnstore part): a backup whose tail changes clustered columnstore tables, made by generate.sh as
-- ddl_window's is: the backup written into a FIFO it reads, held inside its last data pass (the first on 2017), where
-- columnstore_window_hold.sql commits its changes; columnstore_window_open.sql's transaction, begun right after it,
-- makes its own and stays open past LastLSN (a RESTORE undoes it). Each table and what its tail holds:
--   cs_delta       an OPEN delta store: rows inserted, deleted and updated in it (rowstore records)
--   cs_reorg       an OPEN delta store compressed by a REORGANIZE (the tuple mover: its segments' LOB records, the
--                  syscsrowgroups / syscscolsegments / syscsdictionaries rows), its rowgroup left a TOMBSTONE
--   cs_reorg_big   the same over 60,000 rows of varied values (larger segments)
--   cs_bulk        an INSERT ... WITH (TABLOCK) of 110,000 rows: a rowgroup compressed directly
--   cs_new_delta   a compressed rowgroup and no delta store: an INSERT makes one (its sysrowsets / sysallocunits rows)
--   cs_bitmap      rows deleted from a compressed rowgroup: its delete bitmap (PAGE-compressed, one page), redone as a
--                  PAGE unit by its (rowgroup, tuple) key (spec 090 PR 4c); the open transaction deletes 100 more on
--                  that page, undone (the review of #799)
--   cs_bitmap_split 3,000 rows deleted from a compressed rowgroup of 12,000: its delete bitmap, one page at the copy
--                  (12 rows deleted before the backup), grows to a few pages in the tail and its root splits (an
--                  interior page laid out with no rows: the review of the delete bitmap's redo); the open transaction
--                  deletes 1,000 more across the split pages, its inserts splitting them again (moving tuples it
--                  inserted), undone
--   cs_static      a compressed rowgroup, a delete bitmap and a delta store, none changed in the tail: recovered, its
--                  bitmap exact as copied
--   cs_open        the open transaction's inserts, deletes and updates in its OPEN delta store: as before
--   cs_open_bulk   the open transaction's INSERT ... WITH (TABLOCK) of 110,000 rows: none
-- No GENERATE_SERIES (2022's) and no UTF-8 collation: every version runs it as written. Trace flag 634 holds the
-- background tuple mover (a throwaway server; generate.sh lets it go after the backup), so only the scripts' steps move
-- rowgroups. The signals between generate.sh and the sessions are in database cw_control, not backed up. Synthetic rows
-- only (T4).
SET NOCOUNT ON;
DBCC TRACEON (634, -1) WITH NO_INFOMSGS;
GO
IF DB_ID('bak_cs_window') IS NOT NULL DROP DATABASE bak_cs_window;
IF DB_ID('cw_control') IS NOT NULL DROP DATABASE cw_control;
GO
CREATE DATABASE cw_control;
GO
CREATE TABLE cw_control.dbo.phase (n int NOT NULL);
INSERT INTO cw_control.dbo.phase VALUES (0);
CREATE TABLE cw_control.dbo.opened (n int NOT NULL);
INSERT INTO cw_control.dbo.opened VALUES (0);
GO
CREATE DATABASE bak_cs_window;
-- FULL unless COLUMNSTORE_WINDOW_RECOVERY says otherwise (the sqlcmd variable CS_WINDOW_RECOVERY): under SIMPLE the
-- tuple mover's and a bulk load's segments are minimally logged, their content in no log record.
ALTER DATABASE bak_cs_window SET RECOVERY $(CS_WINDOW_RECOVERY);
ALTER DATABASE bak_cs_window SET QUERY_STORE = OFF;
GO
USE bak_cs_window;
GO
-- FULL from its first full backup on (before it, minimal logging: the tuple mover's segments not in the log).
BACKUP DATABASE bak_cs_window TO DISK = '$(DIR)/columnstore_window_chain.bak' WITH FORMAT, INIT;
GO
-- The rows every table takes, made as they are read (a view: a table of them would be most of the backup).
CREATE VIEW dbo.src AS
SELECT id, (id * 7919) % 100003 AS v, CAST(CONCAT('s', id % 997, '-', (id * 31) % 211) AS varchar(24)) AS s
FROM (SELECT TOP (230000) CAST(ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS int) AS id
	FROM sys.all_columns a CROSS JOIN sys.all_columns b) n;
GO
CREATE TABLE dbo.cs_delta (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_reorg (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_reorg_big (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_bulk (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_new_delta (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_bitmap (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_bitmap_split (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_static (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_open (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_open_bulk (id int NOT NULL, v int NOT NULL, s varchar(24) NOT NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
GO
-- Delta stores: under 102,400 rows an INSERT stays OPEN (MAXDOP 1: a parallel one splits the rows between threads).
INSERT INTO dbo.cs_delta SELECT id, v, s FROM dbo.src WHERE id <= 2000 OPTION (MAXDOP 1);
INSERT INTO dbo.cs_reorg SELECT id, v, s FROM dbo.src WHERE id <= 5000 OPTION (MAXDOP 1);
INSERT INTO dbo.cs_reorg_big SELECT id, v, s FROM dbo.src WHERE id <= 60000 OPTION (MAXDOP 1);
INSERT INTO dbo.cs_open SELECT id, v, s FROM dbo.src WHERE id <= 2000 OPTION (MAXDOP 1);
-- Compressed rowgroups of a few thousand rows: an OPEN one compressed by a REORGANIZE, its TOMBSTONE removed by a
-- second.
INSERT INTO dbo.cs_new_delta SELECT id, v, s FROM dbo.src WHERE id <= 5000 OPTION (MAXDOP 1);
INSERT INTO dbo.cs_bitmap SELECT id, v, s FROM dbo.src WHERE id <= 5000 OPTION (MAXDOP 1);
INSERT INTO dbo.cs_bitmap_split SELECT id, v, s FROM dbo.src WHERE id <= 12000 OPTION (MAXDOP 1);
INSERT INTO dbo.cs_static SELECT id, v, s FROM dbo.src WHERE id <= 5000 OPTION (MAXDOP 1);
ALTER INDEX cci ON dbo.cs_new_delta REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.cs_new_delta REORGANIZE;
ALTER INDEX cci ON dbo.cs_bitmap REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.cs_bitmap REORGANIZE;
ALTER INDEX cci ON dbo.cs_bitmap_split REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.cs_bitmap_split REORGANIZE;
ALTER INDEX cci ON dbo.cs_static REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.cs_static REORGANIZE;
-- cs_static's delete bitmap and delta store, before the backup; cs_bitmap_split's one page.
DELETE FROM dbo.cs_static WHERE id % 50 = 0;
DELETE FROM dbo.cs_bitmap_split WHERE id % 1000 = 7;
INSERT INTO dbo.cs_static SELECT id, v, s FROM dbo.src WHERE id BETWEEN 5001 AND 5200 OPTION (MAXDOP 1);
GO
-- Last, so its extents are the file's highest: the second pass copies them again (tail_window's filler).
CREATE TABLE dbo.filler (id int PRIMARY KEY, n int NOT NULL, b varbinary(4000) NOT NULL);
WITH n AS (SELECT TOP (128) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.filler (id, n, b) SELECT i, 0, CRYPT_GEN_RANDOM(4000) FROM n;
GO
CHECKPOINT;
GO
