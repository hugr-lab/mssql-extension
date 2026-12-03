-- Spec 090 PR 2: ddl_window.sql's open transaction, run by generate.sh in the background once ddl_window_hold.sql has
-- run (an open DDL holds metadata locks of the whole database that the hold's DROP TABLE waits for: measured on 2025,
-- 1222): DDL of each kind, held open past the backup's end (phase 3), then rolled back. A RESTORE undoes all of it.
SET NOCOUNT ON;
SET XACT_ABORT ON;
GO
USE bak_ddl_window;
GO
BEGIN TRANSACTION dw_open;
ALTER TABLE op.open_added ADD c int NULL;
EXEC (N'UPDATE op.open_added SET c = id WHERE id <= 10');
TRUNCATE TABLE op.open_trunc;
EXEC sp_rename 'op.open_renamed', 'open_renamed2';
CREATE TABLE op.open_created (id int PRIMARY KEY, v int NOT NULL);
INSERT INTO op.open_created SELECT id, v FROM dbo.src WHERE id <= 100;
DROP TABLE op.open_dropped;
UPDATE dw_control.dbo.opened SET n = 1;
WHILE (SELECT n FROM dw_control.dbo.phase) < 3
	WAITFOR DELAY '00:00:00.200';
ROLLBACK TRANSACTION dw_open;
EXEC sys.sp_flush_log;
UPDATE dw_control.dbo.opened SET n = 2;
GO
