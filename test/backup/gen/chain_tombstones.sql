-- Spec 090 (row counts, the review of #922): clustered columnstores whose rowgroups a REORGANIZE merged, in a log chain:
-- ct_full, ct_log1 (merged, the replaced rowgroups tombstones), ct_log2 (the tombstones dropped, their tuples deleted from
-- the delete bitmaps), ct_diff.
--   t_live  nothing deleted before the merge, 10 rows of the merged rowgroup after it: with the tombstones there, every
--           tuple of the bitmap is a live rowgroup's (4,990 rows)
--   t_both  400 rows deleted before the merge, 7 after it: tuples of both (4,593 rows)
--   t_neg   1,000 of a rowgroup's 1,010 rows deleted, then it merged with 490 more: the bitmap's count the log last set
--           (1,000, ct_full's checkpoint) is above the 500 rows left; 2017 logs no later one in ct_log2, 2019 on do
-- No checkpoint between ct_full and ct_diff: its counts would hide what the tail's records change. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_chain_tomb') IS NOT NULL DROP DATABASE bak_chain_tomb;
GO
CREATE DATABASE bak_chain_tomb;
ALTER DATABASE bak_chain_tomb SET RECOVERY FULL;
ALTER DATABASE bak_chain_tomb SET TARGET_RECOVERY_TIME = 0 SECONDS;
GO
USE bak_chain_tomb;
GO
CREATE TABLE dbo.t_live (id int NOT NULL, v int NOT NULL, INDEX c CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.t_both (id int NOT NULL, v int NOT NULL, INDEX c CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.t_neg (id int NOT NULL, v int NOT NULL, INDEX c CLUSTERED COLUMNSTORE);
GO
-- @n rows from id @from + 1 into dbo.@t, its delta stores compressed.
CREATE PROCEDURE dbo.fill @t sysname, @from int, @n int AS
BEGIN
	DECLARE @s nvarchar(max) = N'WITH n AS (SELECT TOP (@n) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_columns a '
		+ N'CROSS JOIN sys.all_columns b) INSERT INTO dbo.' + QUOTENAME(@t) + N' SELECT @from + i, i % 7 FROM n; ALTER INDEX c ON dbo.'
		+ QUOTENAME(@t) + N' REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);';
	EXEC sp_executesql @s, N'@from int, @n int', @from, @n;
END;
GO
EXEC dbo.fill N't_live', 0, 2000;
EXEC dbo.fill N't_live', 10000, 3000;
EXEC dbo.fill N't_both', 0, 2000;
EXEC dbo.fill N't_both', 10000, 3000;
DELETE FROM dbo.t_both WHERE id <= 400;
EXEC dbo.fill N't_neg', 0, 1010;
DELETE FROM dbo.t_neg WHERE id <= 1000;
WITH n AS (SELECT TOP (490) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_columns)
INSERT INTO dbo.t_neg SELECT 20000 + i, i % 7 FROM n;
GO
CHECKPOINT;
GO
DBCC TRACEON (3505, -1) WITH NO_INFOMSGS;
GO
BACKUP DATABASE bak_chain_tomb TO DISK = '$(DIR)/ct_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'ct_full';
GO
ALTER INDEX c ON dbo.t_neg REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX c ON dbo.t_neg REORGANIZE;
ALTER INDEX c ON dbo.t_live REORGANIZE;
ALTER INDEX c ON dbo.t_both REORGANIZE;
DELETE FROM dbo.t_live WHERE id BETWEEN 11 AND 20;
DELETE FROM dbo.t_both WHERE id BETWEEN 10001 AND 10007;
GO
BACKUP LOG bak_chain_tomb TO DISK = '$(DIR)/ct_log1.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'ct_log1';
GO
-- The tuple mover drops the tombstones, asked again until it has.
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_db_column_store_row_group_physical_stats WHERE state = 4)
BEGIN
	IF @waited >= 120 THROW 50001, 'chain_tombstones: the tombstones are still there after 120 s', 1;
	WAITFOR DELAY '00:00:01';
	ALTER INDEX c ON dbo.t_neg REORGANIZE;
	ALTER INDEX c ON dbo.t_live REORGANIZE;
	ALTER INDEX c ON dbo.t_both REORGANIZE;
	SET @waited += 1;
END;
GO
BACKUP LOG bak_chain_tomb TO DISK = '$(DIR)/ct_log2.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'ct_log2';
GO
DBCC TRACEOFF (3505, -1) WITH NO_INFOMSGS;
GO
USE master;
GO
BACKUP DATABASE bak_chain_tomb TO DISK = '$(DIR)/ct_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'ct_diff';
GO
