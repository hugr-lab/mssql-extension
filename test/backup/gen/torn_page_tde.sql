-- The torn_page_tde fixture: a TDE database under PAGE_VERIFY TORN_PAGE_DETECTION, whose server marks a page's sectors
-- after encrypting it, so the bits it replaced go back before the page is decrypted. Under the committed TEST-ONLY sample
-- certificate sample_tde_cert (test/data/backup/encryption, its password public by design: generate.sh copies it into
-- $(GEN) first); $(MKPASS) the master key's password. torn_tde_full is uncompressed: a compressed backup of a TDE database
-- carries the pages decrypted and unmarked. Not run by default: the lane holds no key. Committed under
-- test/data/backup/torn_page_tde. Synthetic rows only (T4).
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
IF DB_ID('bak_torn_tde') IS NOT NULL DROP DATABASE bak_torn_tde;
GO
CREATE DATABASE bak_torn_tde;
GO
ALTER DATABASE bak_torn_tde SET RECOVERY SIMPLE;
ALTER DATABASE bak_torn_tde SET PAGE_VERIFY TORN_PAGE_DETECTION;
GO
USE bak_torn_tde;
GO
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_torn_tde SET ENCRYPTION ON;
GO
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
		AND @tries < 120
BEGIN
	WAITFOR DELAY '00:00:01';
	SET @tries += 1;
END;
IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
	THROW 50000, 'torn_page_tde.sql: the TDE encryption scan did not end within 120 s', 1;
GO
CREATE TABLE dbo.torn_key (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, b binary(32) NOT NULL);
INSERT dbo.torn_key SELECT TOP 2000 n, CONVERT(bigint, n) * 1000003, HASHBYTES('SHA2_256', CONVERT(varchar(12), n))
	FROM (SELECT CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS n FROM sys.all_columns a CROSS JOIN sys.all_columns b) x
	ORDER BY n;
CHECKPOINT;
GO
BACKUP DATABASE bak_torn_tde TO DISK = '$(DIR)/torn_tde_full.bak' WITH FORMAT, INIT, NO_COMPRESSION, NAME = 'torn_tde_full';
GO
