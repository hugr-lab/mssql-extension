-- Spec 085 D11: undo_window.sql's deletes, run by generate.sh in the background before the backup and committed inside its
-- last data pass (phase 1): until then the server cannot remove the deleted rows nor unlink their pages.
SET NOCOUNT ON;
SET XACT_ABORT ON;
GO
USE bak_undo_window;
GO
BEGIN TRANSACTION uw_delete;
DELETE FROM dbo.emptied WHERE id BETWEEN 101 AND 1900;
UPDATE uw_control.dbo.opened SET n = 1 WHERE who = 'delete';
WHILE (SELECT n FROM uw_control.dbo.phase) < 1
	WAITFOR DELAY '00:00:00.100';
COMMIT TRANSACTION uw_delete;
GO
