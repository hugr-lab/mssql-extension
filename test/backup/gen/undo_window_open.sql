-- Spec 085 D11: undo_window.sql's transaction, run by generate.sh in the background before the backup: `big` first, the
-- small tables last, so its rollback -- told to start inside the last data pass (phase 2) -- undoes these first.
SET NOCOUNT ON;
SET XACT_ABORT ON;
GO
USE bak_undo_window;
GO
BEGIN TRANSACTION uw_undo;
UPDATE dbo.big SET v = v + 1;
UPDATE dbo.small_heap SET v = v + 1, pad = REPLICATE('x', 300) WHERE id % 5 = 0;
INSERT INTO dbo.small_heap SELECT id + 100000, 1, 'n' FROM dbo.static;
DELETE FROM dbo.small_heap WHERE id BETWEEN 700 AND 800;
UPDATE dbo.small_tree SET v = v + 1, pad = REPLICATE('x', 300) WHERE id % 5 = 0;
INSERT INTO dbo.small_tree SELECT id + 100000, 1, 'n' FROM dbo.static;
DELETE FROM dbo.small_tree WHERE id BETWEEN 700 AND 800;
UPDATE uw_control.dbo.opened SET n = 1 WHERE who = 'open';
WHILE (SELECT n FROM uw_control.dbo.phase) < 2
	WAITFOR DELAY '00:00:00.020';
ROLLBACK TRANSACTION uw_undo;
-- A ROLLBACK does not harden the log (tail_window_open.sql).
EXEC sys.sp_flush_log;
UPDATE uw_control.dbo.phase SET undone = (SELECT CAST(CONVERT(bigint, CONVERT(varbinary(4), LEFT(l, 8), 2)) AS decimal(25, 0))
	* 1000000000000000 + CONVERT(bigint, CONVERT(varbinary(4), SUBSTRING(l, 10, 8), 2)) * 100000
	+ CONVERT(int, CONVERT(varbinary(2), RIGHT(l, 4), 2))
	FROM (SELECT log_end_lsn AS l FROM sys.dm_db_log_stats(DB_ID(N'bak_undo_window'))) d);
UPDATE uw_control.dbo.opened SET n = 2 WHERE who = 'open';
GO
