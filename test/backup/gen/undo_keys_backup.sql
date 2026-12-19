-- Spec 090 PR 4a: the undo_keys fixture's backup (undo_keys.sql), taken while undo_keys_open.sql holds its transaction
-- open: a full, copy-only, compressed (MS_XPRESS: the committed fixture's size). Then the open transaction is told to end.
SET NOCOUNT ON;
GO
BACKUP DATABASE bak_undo_keys TO DISK = '$(DIR)/undo_keys_full.bak' WITH FORMAT, INIT, COPY_ONLY, COMPRESSION, NAME = 'undo_keys_full';
GO
UPDATE bak_undo_keys.dbo.control SET backups_done = 1;
GO
