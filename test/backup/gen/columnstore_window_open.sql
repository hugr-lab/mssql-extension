-- Spec 090 PR 4: columnstore_window.sql's open transaction, run by generate.sh in the background once
-- columnstore_window_hold.sql has run: changes in an OPEN delta store and a rowgroup compressed directly, held open past
-- the backup's end (phase 3), then rolled back. A RESTORE undoes all of it.
SET NOCOUNT ON;
SET XACT_ABORT ON;
GO
USE bak_cs_window;
GO
BEGIN TRANSACTION cw_open;
INSERT INTO dbo.cs_open SELECT id, v, s FROM dbo.src WHERE id BETWEEN 2001 AND 2200 OPTION (MAXDOP 1);
DELETE FROM dbo.cs_open WHERE id BETWEEN 11 AND 20;
UPDATE dbo.cs_open SET v = -v WHERE id BETWEEN 31 AND 35;
INSERT INTO dbo.cs_open_bulk WITH (TABLOCK) SELECT id, v, s FROM dbo.src WHERE id <= 110000 OPTION (MAXDOP 1);
UPDATE cw_control.dbo.opened SET n = 1;
WHILE (SELECT n FROM cw_control.dbo.phase) < 3
	WAITFOR DELAY '00:00:00.200';
ROLLBACK TRANSACTION cw_open;
EXEC sys.sp_flush_log;
UPDATE cw_control.dbo.opened SET n = 2;
GO
