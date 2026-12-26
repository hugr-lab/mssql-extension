-- Spec 101 E12: the parts of a TDE database: a read-only filegroup's backup carries no boot page, where a compressed
-- backup of encrypted pages keeps the database's DEK. Under the committed TEST-ONLY sample certificate sample_tde_cert
-- (test/data/backup/encryption, its password public by design: generate.sh copies it into $(GEN) first); $(MKPASS) the
-- master key's password. FILEGROUP fg_old (pt_old_*) and the rest (pt_partial_*), each three ways:
--   _plain  uncompressed
--   _small  compressed at MAXTRANSFERSIZE 65536: on 2017 the pages as the files hold them, encrypted; later as _large
--   _large  compressed at 131072: decrypted first, the blocks encrypted (on 2017 flags 0x1B, E14)
-- pt_whole is the same state, whole. Not run by default: the lane holds no key. 2017's _small ones and pt_whole are
-- committed under test/data/backup/partial_parts_tde. Synthetic rows only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE master;
GO
IF NOT EXISTS (SELECT 1 FROM sys.symmetric_keys WHERE name = '##MS_DatabaseMasterKey##')
	CREATE MASTER KEY ENCRYPTION BY PASSWORD = '$(MKPASS)';
GO
IF CERT_ID('sample_tde_cert') IS NULL
	CREATE CERTIFICATE sample_tde_cert FROM FILE = '$(GEN)/sample_tde_cert.cer'
		WITH PRIVATE KEY (FILE = '$(GEN)/sample_tde_cert.pvk', DECRYPTION BY PASSWORD = 'test-only sample key 087!');
GO
IF DB_ID('bak_parts_tde') IS NOT NULL DROP DATABASE bak_parts_tde;
GO
CREATE DATABASE bak_parts_tde ON PRIMARY (NAME = 'pt', FILENAME = '/var/opt/mssql/data/bak_parts_tde.mdf'),
	FILEGROUP fg_old (NAME = 'pt_old', FILENAME = '/var/opt/mssql/data/bak_parts_tde_old.ndf', SIZE = 2MB)
	LOG ON (NAME = 'pt_log', FILENAME = '/var/opt/mssql/data/bak_parts_tde_log.ldf');
ALTER DATABASE bak_parts_tde SET RECOVERY SIMPLE;
GO
USE bak_parts_tde;
GO
CREATE TABLE dbo.t_new (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON [PRIMARY];
CREATE TABLE dbo.t_old (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_old;
INSERT INTO dbo.t_new SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'new'
	FROM sys.all_objects a CROSS JOIN sys.all_objects b;
INSERT INTO dbo.t_old SELECT id, CONCAT('old ', id) FROM dbo.t_new;
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_parts_tde SET ENCRYPTION ON;
GO
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
		AND @tries < 120
BEGIN
	WAITFOR DELAY '00:00:01';
	SET @tries += 1;
END;
IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
	THROW 50000, 'partial_parts_tde.sql: the TDE encryption scan did not end within 120 s', 1;
CHECKPOINT;
GO
USE master;
GO
ALTER DATABASE bak_parts_tde MODIFY FILEGROUP fg_old READ_ONLY;
GO
BACKUP DATABASE bak_parts_tde FILEGROUP = 'fg_old' TO DISK = '$(DIR)/pt_old_plain.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, NAME = 'pt_old_plain';
BACKUP DATABASE bak_parts_tde FILEGROUP = 'fg_old' TO DISK = '$(DIR)/pt_old_small.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, NAME = 'pt_old_small';
BACKUP DATABASE bak_parts_tde FILEGROUP = 'fg_old' TO DISK = '$(DIR)/pt_old_large.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, NAME = 'pt_old_large';
UPDATE bak_parts_tde.dbo.t_new SET v = 'changed' WHERE id % 100 = 1;
CHECKPOINT;
BACKUP DATABASE bak_parts_tde READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pt_partial_plain.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, NAME = 'pt_partial_plain';
BACKUP DATABASE bak_parts_tde READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pt_partial_small.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, NAME = 'pt_partial_small';
BACKUP DATABASE bak_parts_tde READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pt_partial_large.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, NAME = 'pt_partial_large';
BACKUP DATABASE bak_parts_tde TO DISK = '$(DIR)/pt_whole.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, COPY_ONLY, NAME = 'pt_whole';
GO
-- The DEK a supplier takes is the database's whenever the file was read-only: the server changes none meanwhile (33118).
BEGIN TRY
	EXEC bak_parts_tde.sys.sp_executesql N'ALTER DATABASE ENCRYPTION KEY REGENERATE WITH ALGORITHM = AES_128';
	THROW 50001, 'partial_parts_tde.sql: the DEK was regenerated beside a read-only filegroup', 1;
END TRY
BEGIN CATCH
	IF ERROR_NUMBER() = 50001 THROW;
	PRINT CONCAT('REGENERATE refused: ', ERROR_NUMBER(), ' ', ERROR_MESSAGE());
END CATCH;
GO
