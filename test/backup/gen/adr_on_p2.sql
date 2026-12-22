-- The adr_on fixture's last log backup, taken with adr_on_open.sql's transaction open.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_adr_on;
GO
DECLARE @tries int = 0;
WHILE NOT EXISTS (SELECT 1 FROM dbo.ready WITH (READUNCOMMITTED) WHERE name = 'open')
BEGIN
	SET @tries += 1;
	IF @tries > 600 THROW 50000, 'adr_on_open.sql did not open its transaction', 1;
	WAITFOR DELAY '00:00:00.200';
END
GO
BACKUP LOG bak_adr_on TO DISK = '$(DIR)/ao_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ao_log4';
GO
UPDATE dbo.go SET n = 1;
GO
