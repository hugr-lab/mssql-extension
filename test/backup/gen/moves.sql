-- Spec 089 PR 1c: rows that move between two states, and rowsets a TRUNCATE empties or a SWITCH OUT takes -- the full
-- (moves_full); moves_changes.sql changes it, takes a log backup (moves_log: the step's TRUNCATEs read from the log,
-- review of #823) and a differential (moves_over). mssql_backup_table_changes pairs
-- a moved row by its values under rid_moves := true, and marks the rows of a rowset read whole by _mssql_cause. Run by
-- default, so the oracle lane compares both states with RESTORE and the feed over the pair (compare_feed.py) on every
-- version; 2025's committed under test/data/backup/moves (made by its generate.sh). Spec 089 PR 1d: clustered
-- columnstores beside heap twins (k_add, k_trunc, n_merge). Compressed: small. Synthetic values only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_moves') IS NOT NULL DROP DATABASE bak_moves;
GO
CREATE DATABASE bak_moves;
GO
-- Under FULL recovery, so moves_log holds the step's records (its chain starts at moves_full).
ALTER DATABASE bak_moves SET RECOVERY FULL;
GO
USE bak_moves;
GO
-- Keyless heaps whose rows move (moves_changes.sql): two REBUILDs in one step with a change between them, and forwarded
-- records before them; identical rows deleted and inserted (a multiset tie); a row deleted while another is updated to its
-- values; values stored off row and in row; a PAGE heap rebuilt; a heap rebuilt into ROW compression; a quiet one
-- updated in place.
CREATE TABLE dbo.h_rebuild (id int NOT NULL, v varchar(200) NULL);
CREATE TABLE dbo.h_tie (v int NOT NULL, w char(10) NOT NULL);
CREATE TABLE dbo.h_swap (a int NOT NULL, b int NOT NULL);
CREATE TABLE dbo.h_lob (id int NOT NULL, doc varchar(max) NULL);
CREATE TABLE dbo.h_page (id int NOT NULL, v varchar(40) NOT NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.h_row (id int NOT NULL, v varchar(40) NOT NULL, d decimal(18, 2) NULL);
CREATE TABLE dbo.h_quiet (id int NOT NULL, v int NOT NULL);
-- Review of #823: a heap of few values over many rows, rebuilt -- every row of a value one group of the value pairing,
-- which streams through DuckDB's sort rather than holding a value's rows.
CREATE TABLE dbo.h_dups (v int NOT NULL, w char(8) NOT NULL);
-- A small heap and a clustered table TRUNCATEd and loaded again in one step (the reload may take the freed page: the
-- rows still are none of the old ones), and a non-unique clustered index (its uniquifiers start again).
CREATE TABLE dbo.t_trunc (id int NOT NULL, v int NOT NULL);
CREATE TABLE dbo.t_trunc_ck (id int NOT NULL CONSTRAINT pk_t_trunc_ck PRIMARY KEY CLUSTERED, v int NOT NULL);
CREATE TABLE dbo.t_nu (k int NOT NULL, v int NOT NULL);
CREATE CLUSTERED INDEX cx_t_nu ON dbo.t_nu (k);
-- Second review of #823: a heap past 128 extents TRUNCATEd and loaded again -- its units replaced, the old ones freed by
-- a deferred drop in transactions of their own, so the units say it and the log does not; and a heap whose column is
-- widened (int to bigint, every record rewritten) and rebuilt in one step -- the value digest is the stored bytes, so
-- no row pairs by value (D3's limit, documented).
CREATE TABLE dbo.t_big (id int NOT NULL, pad varchar(7000) NOT NULL);
CREATE TABLE dbo.h_type (id int NOT NULL, v int NOT NULL, w char(10) NOT NULL);
-- Spec 089 PR 1d: clustered columnstores, each beside a heap twin given the same rows: one keyed by a nonclustered
-- primary key, a column added in the step and updated; one TRUNCATEd and loaded again into a compressed rowgroup; one
-- keyless whose four small rowgroups a REORGANIZE merges after most of their rows are deleted.
CREATE TABLE dbo.k_add (id int NOT NULL CONSTRAINT pk_k_add PRIMARY KEY NONCLUSTERED, v int NOT NULL,
	INDEX cci_k_add CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.k_add_rows (id int NOT NULL, v int NOT NULL);
CREATE TABLE dbo.k_trunc (id int NOT NULL, v varchar(20) NOT NULL, INDEX cci_k_trunc CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.k_trunc_rows (id int NOT NULL, v varchar(20) NOT NULL);
CREATE TABLE dbo.n_merge (id int NOT NULL, v int NOT NULL, INDEX cci_n_merge CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.n_merge_rows (id int NOT NULL, v int NOT NULL);
-- Partitions: one TRUNCATEd and loaded again, one switched out to a table kept, one to a table dropped, then a SPLIT
-- that renumbers them; a string partitioning column under the database's CI collation, RANGE LEFT, NULLs in its first
-- partition.
CREATE PARTITION FUNCTION pf_moves (int) AS RANGE RIGHT FOR VALUES (100, 200, 300, 400);
CREATE PARTITION SCHEME ps_moves AS PARTITION pf_moves ALL TO ([PRIMARY]);
CREATE TABLE dbo.p_part (id int NOT NULL, v int NOT NULL) ON ps_moves (id);
CREATE TABLE dbo.p_out (id int NOT NULL, v int NOT NULL);
CREATE TABLE dbo.p_gone (id int NOT NULL, v int NOT NULL);
CREATE PARTITION FUNCTION pf_moves_str (varchar(10)) AS RANGE LEFT FOR VALUES ('g', 'p');
CREATE PARTITION SCHEME ps_moves_str AS PARTITION pf_moves_str ALL TO ([PRIMARY]);
CREATE TABLE dbo.p_str (s varchar(10) NULL, v int NOT NULL) ON ps_moves_str (s);
-- Spec 089 task 5, E25 2: a size-of-data ALTER COLUMN leaves a dropped column in the records, which a REBUILD drops (the
-- values the same); a clustered table rebuilt into ROW compression (each record in another form, the values the same).
CREATE TABLE dbo.c_alter (id int NOT NULL CONSTRAINT pk_c_alter PRIMARY KEY CLUSTERED, v int NOT NULL, w char(20) NOT NULL);
CREATE TABLE dbo.c_rowcomp (id int NOT NULL CONSTRAINT pk_c_rowcomp PRIMARY KEY CLUSTERED, v varchar(30) NOT NULL);
GO
WITH n AS (SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_rebuild SELECT i, REPLICATE('r', 20 + i % 30) FROM n WHERE i < 400;
-- Grown past their page's room: forwarded, read at their first place.
UPDATE dbo.h_rebuild SET v = REPLICATE('F', 200) WHERE id % 37 = 0;
WITH n AS (SELECT TOP (60) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i FROM sys.all_objects)
INSERT INTO dbo.h_tie SELECT 1 + i / 20, CHAR(97 + i / 20) FROM n;
WITH n AS (SELECT TOP (50) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.h_swap SELECT i, i FROM n;
-- Half of them past 8000 bytes, off row; the others in row.
WITH n AS (SELECT TOP (20) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.h_lob SELECT i, CASE WHEN i % 2 = 0 THEN REPLICATE(CAST(CHAR(65 + i) AS varchar(max)), 9000 + i)
	ELSE REPLICATE(CHAR(97 + i), 100 + i) END FROM n;
WITH n AS (SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_page SELECT i, 'page value ' + CAST(i % 13 AS varchar(10)) FROM n;
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_row SELECT i, 'row ' + CAST(i AS varchar(10)), CASE WHEN i % 7 = 0 THEN NULL ELSE i * 1.25 END FROM n;
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i FROM sys.all_objects)
INSERT INTO dbo.h_quiet SELECT i, i FROM n;
-- 12,000 rows of three values: 10,000 of one, 1,900 of another, 100 of a third.
WITH n AS (SELECT TOP (12000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_dups SELECT CASE WHEN i < 10000 THEN 1 WHEN i < 11900 THEN 2 ELSE 3 END, 'dup' FROM n;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_trunc SELECT i, i * 10 FROM n;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_trunc_ck SELECT i, i * 10 FROM n;
WITH n AS (SELECT TOP (40) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_nu SELECT i % 5, i FROM n;
-- One row a page: 1,200 pages, 150 extents.
WITH n AS (SELECT TOP (1200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.t_big SELECT i, REPLICATE('b', 7000) FROM n;
WITH n AS (SELECT TOP (200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.h_type SELECT i, i * 7, 'type ' + CAST(i % 10 AS varchar(2)) FROM n;
WITH n AS (SELECT TOP (5000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.k_add SELECT i, i * 3 FROM n OPTION (MAXDOP 1);
INSERT INTO dbo.k_add_rows SELECT id, v FROM dbo.k_add;
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.k_trunc SELECT i, 'before ' + CAST(i AS varchar(10)) FROM n OPTION (MAXDOP 1);
INSERT INTO dbo.k_trunc_rows SELECT id, v FROM dbo.k_trunc;
GO
ALTER INDEX cci_k_add ON dbo.k_add REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci_k_trunc ON dbo.k_trunc REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
-- Four compressed rowgroups of 1,000 rows each.
DECLARE @k int = 0;
WHILE @k < 4
BEGIN
	WITH n AS (SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
			   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
	INSERT INTO dbo.n_merge SELECT @k * 1000 + i, (@k * 1000 + i) % 7 FROM n OPTION (MAXDOP 1);
	ALTER INDEX cci_n_merge ON dbo.n_merge REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
	SET @k += 1;
END;
INSERT INTO dbo.n_merge_rows SELECT id, v FROM dbo.n_merge;
WITH n AS (SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.p_part SELECT i, i * 2 FROM n;
WITH n AS (SELECT TOP (26) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i FROM sys.all_objects)
INSERT INTO dbo.p_str SELECT CASE WHEN i % 2 = 0 THEN CHAR(97 + i) ELSE UPPER(CHAR(97 + i)) END, i FROM n;
INSERT INTO dbo.p_str VALUES (NULL, 100), (NULL, 101);
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.c_alter SELECT i, i * 3, 'w' + CAST(i AS varchar(10)) FROM n;
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.c_rowcomp SELECT i, 'rowcomp ' + CAST(i AS varchar(10)) FROM n;
GO
-- Size of data: every record rewritten, the old column left in them as a dropped one.
ALTER TABLE dbo.c_alter ALTER COLUMN v bigint NOT NULL;
GO
-- A shrink moves the pages at the file's end into the room a dropped table leaves (moves_changes.sql): a filler, then
-- the heap whose pages lie past it.
CREATE TABLE dbo.filler (c char(8000) NOT NULL);
GO
WITH n AS (SELECT TOP (400) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.filler SELECT CAST(i AS char(8000)) FROM n;
GO
CREATE TABLE dbo.h_shrink (id int NOT NULL, v varchar(60) NOT NULL);
GO
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_shrink SELECT i, 'shrink ' + REPLICATE('s', i % 40) FROM n;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_moves TO DISK = '$(DIR)/moves_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'moves_full';
GO
-- moves_changes.sql's changes and differential follow, after the golden catalog of moves_full.
