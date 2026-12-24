-- Spec 101 E11: the partial fixture's last backups, taken while partial_open.sql's transaction is open; it is
-- told when they are done.
SET NOCOUNT ON;
GO
CHECKPOINT;
BACKUP DATABASE bak_partial FILEGROUP = 'PRIMARY' TO DISK = '$(DIR)/pa_open_primary.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_open_primary';
BACKUP DATABASE bak_partial READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pa_open_partial.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_open_partial';
INSERT INTO bak_partial.dbo.told VALUES (1);
GO
