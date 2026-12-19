-- Spec 101 part 4: the stripe_tail fixture's backups (stripe_tail.sql), taken while stripe_tail_open.sql holds its
-- transaction open: first changes committed inside the tail (redone by a recovery), then a full striped over two
-- files, a compressed full striped over three, and a log backup striped over two (copy-only fulls, so the log
-- backup follows stripe_tail_base). Then the open transaction is told to end.
SET NOCOUNT ON;
GO
WITH n AS (SELECT TOP (120) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO bak_stripe_tail.dbo.wide (id, n, pad) SELECT 2000 + i, i, CONCAT('committed ', i) FROM n;
DELETE FROM bak_stripe_tail.dbo.wide WHERE id BETWEEN 91 AND 100;
GO
BACKUP DATABASE bak_stripe_tail TO DISK = '$(DIR)/stripe_tail_1.bak', DISK = '$(DIR)/stripe_tail_2.bak'
	WITH FORMAT, INIT, COPY_ONLY, NAME = 'stripe_tail';
GO
BACKUP DATABASE bak_stripe_tail TO DISK = '$(DIR)/stripe_tail_x_1.bak', DISK = '$(DIR)/stripe_tail_x_2.bak',
	DISK = '$(DIR)/stripe_tail_x_3.bak' WITH FORMAT, INIT, COPY_ONLY, COMPRESSION, NAME = 'stripe_tail_x';
GO
BACKUP LOG bak_stripe_tail TO DISK = '$(DIR)/stripe_tail_log_1.trn', DISK = '$(DIR)/stripe_tail_log_2.trn'
	WITH FORMAT, INIT, NAME = 'stripe_tail_log';
GO
UPDATE bak_stripe_tail.dbo.control SET backups_done = 1;
GO
