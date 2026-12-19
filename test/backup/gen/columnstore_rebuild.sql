-- Spec 088 acceptance 8: a clustered columnstore's schema events between a full and its differential
-- (columnstore_rebuild_changes.sql). A REBUILD gives a columnstore new rowsets (E11), and a compressed row's key
-- holds its rowset (D3): a reload of the partitions rebuilt. A heap made a columnstore, and a columnstore made a heap
-- again, are reloads of the whole table (every key changes form); a TRUNCATE keeps the rowset (table_truncated).
-- Not events: a sliding window over empty partitions (a switch out to a table since dropped, a MERGE, a SPLIT), a
-- REORGANIZE (new rowgroups in the same rowset), a rowstore's REBUILD (its pages written anew, which the row
-- changes see). Rowgroups compressed by REBUILD, MAXDOP 1: one rowgroup a partition. GENERATE_SERIES
-- is 2022's: below it generate.sh runs this through before_2022.py.
-- Trace flag 634 holds the background tuple mover (a throwaway server), so only the scripts' steps move rowgroups.
DBCC TRACEON (634, -1) WITH NO_INFOMSGS;
GO
CREATE DATABASE bak_cs_rebuild;
GO
ALTER DATABASE bak_cs_rebuild SET RECOVERY FULL;
GO
USE bak_cs_rebuild;
GO
CREATE PARTITION FUNCTION pf_rb (int) AS RANGE RIGHT FOR VALUES (1000, 2000, 3000);
CREATE PARTITION SCHEME ps_rb AS PARTITION pf_rb ALL TO ([PRIMARY]);
CREATE PARTITION FUNCTION pf_win (int) AS RANGE RIGHT FOR VALUES (1000, 2000, 3000);
CREATE PARTITION SCHEME ps_win AS PARTITION pf_win ALL TO ([PRIMARY]);
CREATE PARTITION FUNCTION pf_slide (int) AS RANGE RIGHT FOR VALUES (1000, 2000, 3000);
CREATE PARTITION SCHEME ps_slide AS PARTITION pf_slide ALL TO ([PRIMARY]);
GO
-- Partitions 1-3 hold rows, 4 none; the changes rebuild partition 2.
CREATE TABLE dbo.cs_part (id int NOT NULL, v int NULL, INDEX cci CLUSTERED COLUMNSTORE) ON ps_rb (id);
INSERT INTO dbo.cs_part SELECT value, value % 7 FROM GENERATE_SERIES(1, 2999);
ALTER INDEX cci ON dbo.cs_part REBUILD WITH (MAXDOP = 1);
-- Rebuilt whole.
CREATE TABLE dbo.cs_whole (id int NOT NULL, s varchar(20) NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_whole SELECT value, CONCAT('s', value % 13) FROM GENERATE_SERIES(1, 3000);
ALTER INDEX cci ON dbo.cs_whole REBUILD WITH (MAXDOP = 1);
-- A heap, made a clustered columnstore.
CREATE TABLE dbo.cs_from_heap (id int NOT NULL, v int NULL);
INSERT INTO dbo.cs_from_heap SELECT value, value FROM GENERATE_SERIES(1, 500);
-- A clustered columnstore, made a heap again (its index dropped).
CREATE TABLE dbo.cs_to_heap (id int NOT NULL, v int NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_to_heap SELECT value, value FROM GENERATE_SERIES(1, 400);
ALTER INDEX cci ON dbo.cs_to_heap REBUILD WITH (MAXDOP = 1);
-- Truncated, then a few rows again.
CREATE TABLE dbo.cs_trunc (id int NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_trunc SELECT value FROM GENERATE_SERIES(1, 1000);
ALTER INDEX cci ON dbo.cs_trunc REBUILD WITH (MAXDOP = 1);
-- A sliding window: rows in partitions 1 and 3; partition 1 switched out to a table since dropped, the empty
-- partitions 1 and 2 merged, a new empty one split at the top (E11: a columnstore's SPLIT / MERGE of non-empty
-- partitions is refused, 35346 / 35344).
CREATE TABLE dbo.cs_window (id int NOT NULL, v int NULL, INDEX cci CLUSTERED COLUMNSTORE) ON ps_win (id);
INSERT INTO dbo.cs_window SELECT value, value FROM GENERATE_SERIES(1, 999);
INSERT INTO dbo.cs_window SELECT value, value FROM GENERATE_SERIES(2000, 2999);
ALTER INDEX cci ON dbo.cs_window REBUILD WITH (MAXDOP = 1);
-- A slide and a REBUILD in one window (review of #717): rows in partitions 1, 3 and 4; partition 1 switched out to a
-- table since dropped, the empty 1 and 2 merged, then the old partition 3 -- now 2 -- rebuilt. Its rows arrive under
-- another number than they left: the table's reload.
CREATE TABLE dbo.cs_slide (id int NOT NULL, v int NULL, INDEX cci CLUSTERED COLUMNSTORE) ON ps_slide (id);
INSERT INTO dbo.cs_slide SELECT value, value FROM GENERATE_SERIES(1, 999);
INSERT INTO dbo.cs_slide SELECT value, value FROM GENERATE_SERIES(2000, 3499);
ALTER INDEX cci ON dbo.cs_slide REBUILD WITH (MAXDOP = 1);
-- An empty clustered columnstore, made an empty heap: a change of shape with no rows.
CREATE TABLE dbo.cs_empty (id int NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
-- A delta store, compressed by a REORGANIZE.
CREATE TABLE dbo.cs_reorg (id int NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_reorg SELECT value FROM GENERATE_SERIES(1, 1000);
-- A rowstore heap, rebuilt.
CREATE TABLE dbo.rs_heap (id int NOT NULL, v int NULL);
INSERT INTO dbo.rs_heap SELECT value, value FROM GENERATE_SERIES(1, 1000);
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_cs_rebuild TO DISK = '$(DIR)/columnstore_rebuild_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'columnstore_rebuild_full';
GO
