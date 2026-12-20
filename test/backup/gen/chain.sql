-- Spec 089 PR 1a (task 1): the chain fixture -- one database under FULL recovery changed point by point, a BACKUP LOG
-- at every point and a differential only at the points spec 089's feed check compares (D), runs of two or three
-- log-only points (L) between them, so spec 090's chain mode reads the same files (090 D12). generate.sh runs this
-- (the tables), then chain_c00.sql ... chain_c14.sql in order, with chain_t0.sql, chain_t1.sql, chain_t2.sql and
-- chain_t3.sql in the background, each holding a transaction open across points. Each point's files are named
-- chain_cNN_<full|diff|log>, name order the point order (the 090 session globs them). c11-c14 are spec 090 chain mode's
-- columnstore part (097); spec 090's C4b appends its own points after c14 (a full mid-chain, bulk operations, a
-- BULK_LOGGED window).
--   k          a clustered table: committed changes, T0's (open at c00's full, committed at c01), T1's (open at c03,
--              committed at c04) and T2's (open at c09, rolled back after it)
--   h_load     an empty heap T0 loads WITH (TABLOCK) (page images) before c00's full: undone there, committed after; its
--              pages the full's copies, which no differential over it holds
--   t0_upd     a clustered table T0 updates in place before c00's full (undone there, committed after) and nothing writes
--              again until c05's shrink: its changed rows' pages are the full's copies, in no differential before c06
--   h          a heap: committed changes and T1's
--   h_rebuild  a heap REBUILT at c04 and twice at c05: every row moved (a delete and an insert of each, DQ-47)
--   h_shrink   a heap allocated past filler, which c05's shrink may move once filler is dropped (what it moves lies in
--              the file's tail, which the server's background work -- ghost cleanup, deallocations -- shapes as well as
--              the scripts: not the same in every generation)
--   h_slots    a heap whose deleted rows' slots are filled by new rows at c07, and T2's changes
--   lob_t      values stored off row, replaced and grown at c01 (a change that rewrites LOB pages only)
--   quiet      never changed after c00: listed by no change function
--   cci        a clustered columnstore: rows into its delta store at c07, compressed by a REORGANIZE (the tuple mover;
--              spec 089 PR 1d)
--   cci_bm     made at c11 (spec 090 chain mode, the columnstore part: 097): a clustered columnstore of one rowgroup
--              compressed at its load (102400 rows), then its first deletes and an update (its delete bitmap's first
--              rows inside the same log backup), a second rowgroup bulk loaded at c12 (BULK_LOGGED), a bitmap delete
--              of T3's open across c13's log backup
--   cci_ds     made at c11: a clustered columnstore whose delta store stays OPEN across c11-c14, grown at each point
--              and by T3
--   cci_control made at c11: T3's signal (c14 tells it to commit)
--   control    the background transactions' signals
-- The columnstore cases' tables are made at c11, not here: anything more before c05 changes the file's layout, and so
-- which tables c05's shrink moves.
-- The full and the differentials are compressed (the fixture is committed); the log backups are not.
-- Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_chain') IS NOT NULL DROP DATABASE bak_chain;
GO
CREATE DATABASE bak_chain;
ALTER DATABASE bak_chain SET RECOVERY FULL;
GO
USE bak_chain;
GO
CREATE TABLE dbo.control (t0_commit bit NOT NULL, t1_commit bit NOT NULL, t2_end bit NOT NULL);
INSERT INTO dbo.control VALUES (0, 0, 0);
-- Allocated first, so the tables after it lie past the space its drop frees (c05's shrink moves them into it).
CREATE TABLE dbo.filler (id int NOT NULL PRIMARY KEY, pad char(8000) NOT NULL);
WITH n AS (SELECT TOP (160) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.filler SELECT i, 'f' FROM n;
CREATE TABLE dbo.k (id int NOT NULL PRIMARY KEY, v int NOT NULL, note varchar(40) NOT NULL, pad char(100) NOT NULL);
CREATE TABLE dbo.h (id int NOT NULL, v int NOT NULL, note varchar(40) NOT NULL, pad char(100) NOT NULL);
CREATE TABLE dbo.h_rebuild (id int NOT NULL, v int NOT NULL, pad char(100) NOT NULL);
CREATE TABLE dbo.h_shrink (id int NOT NULL, v int NOT NULL, pad char(100) NOT NULL);
CREATE TABLE dbo.h_slots (id int NOT NULL, v int NOT NULL, note varchar(40) NOT NULL);
CREATE TABLE dbo.h_load (id int NOT NULL, v int NOT NULL, pad char(100) NOT NULL);
CREATE TABLE dbo.t0_upd (id int NOT NULL PRIMARY KEY, v int NOT NULL, pad char(100) NOT NULL);
CREATE TABLE dbo.lob_t (id int NOT NULL PRIMARY KEY, doc varchar(max) NULL);
CREATE TABLE dbo.quiet (id int NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.cci (id int NOT NULL, v int NOT NULL, s varchar(20) NOT NULL);
CREATE CLUSTERED COLUMNSTORE INDEX cci_cci ON dbo.cci;
GO
WITH n AS (SELECT TOP (1500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.k SELECT i, i, CONCAT('k ', i), 'k' FROM n;
WITH n AS (SELECT TOP (1500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h SELECT i, i, CONCAT('h ', i), 'h' FROM n;
WITH n AS (SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_rebuild SELECT i, i, 'r' FROM n;
WITH n AS (SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_shrink SELECT i, i, 's' FROM n;
WITH n AS (SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_slots SELECT i, i, CONCAT('slot ', i) FROM n;
WITH n AS (SELECT TOP (40) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.lob_t SELECT i, CASE WHEN i % 4 = 0 THEN NULL WHEN i % 2 = 0 THEN REPLICATE(CAST(CONCAT('lob ', i, ' ') AS varchar(max)), 2000) ELSE CONCAT('short ', i) END FROM n;
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.quiet SELECT i, i FROM n;
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t0_upd SELECT i, i, 'u' FROM n;
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.cci SELECT i, i % 97, CONCAT('c', i % 13) FROM n;
GO
