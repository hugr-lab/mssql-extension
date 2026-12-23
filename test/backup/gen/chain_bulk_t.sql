-- Spec 090 C3's speed-ups (PR 6): the chain_bulk fixture's transaction T, run in the background: rows
-- inserted, held open across cb_log1 (its watermark below that log's end); told to go on, a minimally logged load and a
-- commit. Not a load open at cb_log1's end: its table is not recovered there (D12, backup_opened's ChainMap).
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain_bulk;
BEGIN TRANSACTION chain_bulk_t;
INSERT INTO dbo.open_load SELECT id, v FROM dbo.src WHERE id <= 50;
UPDATE dbo.ready SET t_ready = 1;
WHILE (SELECT t_go FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
INSERT INTO dbo.open_load WITH (TABLOCK) SELECT id + 10000, v FROM dbo.src;
COMMIT;
GO
