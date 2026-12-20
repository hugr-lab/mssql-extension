-- Spec 089 PR 1c: moves.sql's tables changed, then a log backup (moves_log) and a differential over moves_full
-- (moves_over).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_moves;
GO
-- Emptied and loaded again before anything else frees or takes a page, so the reload may take the page the TRUNCATE
-- freed -- the server's allocation decides; on the committed 2025 fixture it did, which the SQL tests check -- with other
-- values: its units then say nothing of the TRUNCATE (but the first IAM page, which a shrink moves too), the log does
-- (moves_log) -- the old rows deleted (truncate), the new ones inserted; without the log they pair by their place,
-- updates (review of #823).
TRUNCATE TABLE dbo.t_trunc;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_trunc SELECT i, i * 10 + 1 FROM n;
GO
-- Then, before anything allocates pages past h_shrink: the filler dropped and the file shrunk, h_shrink's pages moved into
-- its room.
DROP TABLE dbo.filler;
GO
DBCC SHRINKFILE (N'bak_moves', 1) WITH NO_INFOMSGS;
GO
-- Two REBUILDs in one step, a change between them: the changed rows moved and changed (a delete and an insert), the
-- others moved (a forwarded record's at its first place in the older state).
ALTER TABLE dbo.h_rebuild REBUILD;
UPDATE dbo.h_rebuild SET v = 'changed ' + CAST(id AS varchar(10)) WHERE id % 100 = 1;
ALTER TABLE dbo.h_rebuild REBUILD;
-- Identical rows deleted and inserted again; others exchanged for rows of other values.
DELETE TOP (5) FROM dbo.h_tie WHERE v = 1;
INSERT INTO dbo.h_tie VALUES (1, 'a'), (1, 'a'), (1, 'a'), (1, 'a'), (1, 'a');
DELETE TOP (3) FROM dbo.h_tie WHERE v = 2;
INSERT INTO dbo.h_tie VALUES (3, 'c'), (3, 'c'), (3, 'c');
-- A row deleted while another is updated to its values: by values first, a move of the deleted one onto the other's
-- place, and the other's old values a delete.
DELETE FROM dbo.h_swap WHERE a = 10;
UPDATE dbo.h_swap SET a = 10, b = 10 WHERE a = 20;
-- New values off row from now on; the REBUILD moves every row, its values off row and in row.
EXEC sp_tableoption 'dbo.h_lob', 'large value types out of row', 1;
ALTER TABLE dbo.h_lob REBUILD;
ALTER TABLE dbo.h_page REBUILD WITH (DATA_COMPRESSION = PAGE);
ALTER TABLE dbo.h_row REBUILD WITH (DATA_COMPRESSION = ROW);
UPDATE dbo.h_quiet SET v = v + 1000 WHERE id % 10 = 0;
-- Every row moved; ten of the first value gone, five of the third added.
DELETE TOP (10) FROM dbo.h_dups WHERE v = 1;
ALTER TABLE dbo.h_dups REBUILD;
INSERT INTO dbo.h_dups VALUES (3, 'dup'), (3, 'dup'), (3, 'dup'), (3, 'dup'), (3, 'dup');
-- Second review of #823: a column widened, every record rewritten, then the heap rebuilt: each row a delete and an
-- insert, none paired by value (its digest is the stored bytes, 4 of them before and 8 after).
ALTER TABLE dbo.h_type ALTER COLUMN v bigint NOT NULL;
ALTER TABLE dbo.h_type REBUILD;
GO
-- A clustered table and a non-unique clustered index emptied and loaded again (the same keys, one value changed; the same
-- rows, their uniquifiers started anew): deleted and inserted, not paired by key.
TRUNCATE TABLE dbo.t_trunc_ck;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_trunc_ck SELECT i, CASE WHEN i = 5 THEN -5 ELSE i * 10 END FROM n;
TRUNCATE TABLE dbo.t_nu;
WITH n AS (SELECT TOP (40) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_nu SELECT i % 5, i FROM n;
GO
-- Partition 2 (100-199) emptied and loaded again in part; 3 (200-299) switched out to p_out; 4 (300-399) to p_gone,
-- dropped; then partition 1 split at 50, which renumbers the others.
TRUNCATE TABLE dbo.p_part WITH (PARTITIONS (2));
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS i FROM sys.all_objects)
INSERT INTO dbo.p_part SELECT 100 + i, (100 + i) * 2 FROM n;
ALTER TABLE dbo.p_part SWITCH PARTITION 3 TO dbo.p_out;
ALTER TABLE dbo.p_part SWITCH PARTITION 4 TO dbo.p_gone;
DROP TABLE dbo.p_gone;
ALTER PARTITION SCHEME ps_moves NEXT USED [PRIMARY];
ALTER PARTITION FUNCTION pf_moves () SPLIT RANGE (50);
-- Review of #823: a MERGE beside the SPLIT -- the partition truncated and loaded again (100-199) merged with the one
-- below it (50-99): their rows in one rowset.
ALTER PARTITION FUNCTION pf_moves () MERGE RANGE (100);
-- The first partition of p_str (NULL to 'g', either case) emptied.
TRUNCATE TABLE dbo.p_str WITH (PARTITIONS (1));
GO
-- Second review of #823 (E): a heap past 128 extents emptied and loaded again, last, so the extents its deferred drop
-- frees take no other table's pages: its units replaced (Truncated), the log's TRUNCATE none (its own transaction frees
-- no extent).
TRUNCATE TABLE dbo.t_big;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_big SELECT i, REPLICATE('n', 100) FROM n;
GO
-- Spec 089 PR 1d: the clustered columnstores and their twins, alike. k_add: a nullable column added and set on every
-- tenth row, every 97th row's v negated (each a bitmap entry and a delta-store row), then the delta store compressed:
-- updates by the key. k_trunc: emptied and loaded with other values, compressed again (its rowgroup ids start again at
-- 0). n_merge: two of every three rows deleted, then a REORGANIZE merging the rowgroups.
ALTER TABLE dbo.k_add ADD late int NULL;
ALTER TABLE dbo.k_add_rows ADD late int NULL;
GO
UPDATE dbo.k_add SET late = 8 WHERE id % 10 = 0;
UPDATE dbo.k_add_rows SET late = 8 WHERE id % 10 = 0;
UPDATE dbo.k_add SET v = -v WHERE id % 97 = 1;
UPDATE dbo.k_add_rows SET v = -v WHERE id % 97 = 1;
GO
ALTER INDEX cci_k_add ON dbo.k_add REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
TRUNCATE TABLE dbo.k_trunc;
TRUNCATE TABLE dbo.k_trunc_rows;
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
		   FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.k_trunc SELECT i, 'after ' + CAST(i AS varchar(10)) FROM n OPTION (MAXDOP 1);
INSERT INTO dbo.k_trunc_rows SELECT id, v FROM dbo.k_trunc;
GO
ALTER INDEX cci_k_trunc ON dbo.k_trunc REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
DELETE FROM dbo.n_merge WHERE id % 3 <> 0;
DELETE FROM dbo.n_merge_rows WHERE id % 3 <> 0;
GO
ALTER INDEX cci_n_merge ON dbo.n_merge REORGANIZE;
GO
-- Spec 089 task 5: the records rebuilt without the dropped column, and in ROW form.
ALTER INDEX ALL ON dbo.c_alter REBUILD;
ALTER INDEX ALL ON dbo.c_rowcomp REBUILD WITH (DATA_COMPRESSION = ROW);
GO
CHECKPOINT;
GO
BACKUP LOG bak_moves TO DISK = '$(DIR)/moves_log.trn' WITH FORMAT, INIT, CHECKSUM, NAME = 'moves_log';
GO
BACKUP DATABASE bak_moves TO DISK = '$(DIR)/moves_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'moves_diff';
GO
