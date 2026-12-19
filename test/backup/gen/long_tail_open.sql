-- Spec 090 D11 step 1.5: long_tail.sql's transaction open across the backup's end, run by generate.sh in the
-- background while the backup is held: rows of the hot table changed, deleted and inserted (into full pages:
-- splits), held open past the backup's end (phase 3), then rolled back. A RESTORE undoes all of it. Its rows are
-- found by key (seeks over a numbers list, never a scan of the table: a scan's page locks, held to the end, would block
-- the workload's every update), so it holds row locks only.
SET NOCOUNT ON;
SET XACT_ABORT ON;
GO
USE bak_long_tail;
GO
BEGIN TRANSACTION lt_open;
WITH n AS (SELECT TOP ($(LONG_TAIL_ROWS) / 500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS k
	FROM sys.all_objects a CROSS JOIN sys.all_objects b)
UPDATE h SET v = v - 1, pad = 'open' FROM n INNER LOOP JOIN dbo.hot h WITH (ROWLOCK) ON h.id = 1000 * n.k;
WITH n AS (SELECT TOP ($(LONG_TAIL_ROWS) / 1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS k
	FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.hot WITH (ROWLOCK) (id, v, pad) SELECT 2000 * k + 3, -1, 'open insert' FROM n;
WITH n AS (SELECT TOP ($(LONG_TAIL_ROWS) / 2500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS k
	FROM sys.all_objects a CROSS JOIN sys.all_objects b)
DELETE h FROM n INNER LOOP JOIN dbo.hot h WITH (ROWLOCK) ON h.id = 5000 * n.k + 4;
UPDATE lt_control.dbo.opened SET n = 1;
WHILE (SELECT n FROM lt_control.dbo.phase) < 3
	WAITFOR DELAY '00:00:00.200';
ROLLBACK TRANSACTION lt_open;
EXEC sys.sp_flush_log;
UPDATE lt_control.dbo.opened SET n = 2;
GO
