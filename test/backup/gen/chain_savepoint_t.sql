-- Spec 090 (C5, row counts): the chain_savepoint fixture's transaction T, run in the background (chain_savepoint.sql
-- names what it does to each table), open across csp_log1 and committed when told.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain_save;
BEGIN TRANSACTION chain_savepoint_t;
EXEC dbo.add_rows 'save_ck', 700, 2;
SAVE TRANSACTION s;
TRUNCATE TABLE dbo.save_ck;
EXEC dbo.add_rows 'save_ck', 500, 5;
CHECKPOINT;
ROLLBACK TRANSACTION s;
EXEC dbo.add_rows 'save_ck', 800, 10;
SAVE TRANSACTION s;
TRUNCATE TABLE dbo.[save];
ROLLBACK TRANSACTION s;
EXEC dbo.add_rows 'save', 800, 10;
TRUNCATE TABLE dbo.kept;
EXEC dbo.add_rows 'kept', 500, 5;
CHECKPOINT;
SAVE TRANSACTION s;
TRUNCATE TABLE dbo.twice;
ROLLBACK TRANSACTION s;
TRUNCATE TABLE dbo.twice;
EXEC dbo.add_rows 'twice', 500, 6;
CHECKPOINT;
UPDATE dbo.ready SET t_ready = 1;
WHILE (SELECT t_commit FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
COMMIT;
GO
