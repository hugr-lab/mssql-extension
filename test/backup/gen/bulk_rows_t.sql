-- Spec 090 (row counts): the bulk_rows fixture's transaction T, run in the background: two loads, a checkpoint after
-- the first, held open across br_log1 and committed when told.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_bulk_rows;
BEGIN TRANSACTION bulk_rows_t;
INSERT INTO dbo.open_ckpt SELECT id, v FROM dbo.src;
CHECKPOINT;
INSERT INTO dbo.open_plain SELECT id, v FROM dbo.src;
UPDATE dbo.ready SET t_ready = 1;
WHILE (SELECT t_commit FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
COMMIT;
GO
