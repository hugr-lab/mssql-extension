-- Spec 090 C4b-2: after generate.sh removed bak_chain_damaged's data file: the database brought online (it fails, the file
-- missing: RECOVERY_PENDING), then its tail-log backup WITH NO_TRUNCATE, then the database dropped.
SET NOCOUNT ON;
GO
BEGIN TRY
	ALTER DATABASE bak_chain_damaged SET ONLINE;
END TRY
BEGIN CATCH
	PRINT 'chain_damaged: online failed, as meant';
END CATCH;
GO
IF (SELECT state_desc FROM sys.databases WHERE name = 'bak_chain_damaged') <> 'RECOVERY_PENDING'
	THROW 50001, 'chain_damaged: the database is not RECOVERY_PENDING', 1;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_damaged TO DISK = '$(DIR)/cdm_tail.trn' WITH FORMAT, INIT, NO_TRUNCATE, NAME = 'cdm_tail';
GO
DROP DATABASE bak_chain_damaged;
GO
