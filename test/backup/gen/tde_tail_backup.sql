-- Spec 101 part 5: the tde_tail fixture's backups (tde_tail.sql), taken while tde_tail_open.sql holds its transaction
-- open: first changes committed inside the tail (redone by a recovery), then a full (its log blocks encrypted), a
-- compressed full (E4c's container under the DEK, the log inside it in clear) and a log backup over tde_tail_base (its
-- log from before TDE across the encryption scan; copy-only fulls, so it follows the base). Then the open transaction
-- is told to end.
SET NOCOUNT ON;
GO
WITH n AS (SELECT TOP (120) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO bak_tde_tail.dbo.wide (id, n, pad) SELECT 2000 + i, i, CONCAT('committed ', i) FROM n;
DELETE FROM bak_tde_tail.dbo.wide WHERE id BETWEEN 91 AND 100;
GO
BACKUP DATABASE bak_tde_tail TO DISK = '$(DIR)/tde_tail_full.bak' WITH FORMAT, INIT, COPY_ONLY, NAME = 'tde_tail_full';
GO
BACKUP DATABASE bak_tde_tail TO DISK = '$(DIR)/tde_tail_x.bak' WITH FORMAT, INIT, COPY_ONLY, COMPRESSION, NAME = 'tde_tail_x';
GO
BACKUP LOG bak_tde_tail TO DISK = '$(DIR)/tde_tail_log.trn' WITH FORMAT, INIT, NAME = 'tde_tail_log';
GO
UPDATE bak_tde_tail.dbo.control SET backups_done = 1;
GO
