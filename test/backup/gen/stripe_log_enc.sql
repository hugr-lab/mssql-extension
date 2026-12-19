-- Spec 101 part 4 (oluies's review of #821, (5)): striped log backups WITH ENCRYPTION, committed under
-- test/data/backup/stripe_log beside stripe_log_short (made by its generate.sh; not run by default: the oracle lane
-- holds no key), so the SQL tests read a striped log whose families are each a container decrypted. AES_256 under the
-- committed TEST-ONLY sample certificate sample_enc_cert (test/data/backup/encryption, its password public by design:
-- generate.sh copies it into $(GEN) first); $(MKPASS) the master key's password. The full the log chain starts at, and
-- a log backup that empties the log, go to files not committed. What they hold:
--   stripe_log_enc_short   a row inserted into dbo.t: a log of one unit a VLF, its second file no log stream (as
--                          stripe_log_short's)
--   stripe_log_enc         600 rows inserted into dbo.wide, 100 a transaction, then 50 of them updated in one: about
--                          1.5 MB of log, units in both files
-- Synthetic rows only (T4).
SET NOCOUNT ON;
GO
USE master;
GO
IF NOT EXISTS (SELECT 1 FROM sys.symmetric_keys WHERE name = '##MS_DatabaseMasterKey##')
	CREATE MASTER KEY ENCRYPTION BY PASSWORD = '$(MKPASS)';
GO
IF CERT_ID('sample_enc_cert') IS NULL
	CREATE CERTIFICATE sample_enc_cert FROM FILE = '$(GEN)/sample_enc_cert.cer'
		WITH PRIVATE KEY (FILE = '$(GEN)/sample_enc_cert.pvk', DECRYPTION BY PASSWORD = 'test-only sample key 087!');
GO
IF DB_ID('bak_stripe_log_enc') IS NOT NULL DROP DATABASE bak_stripe_log_enc;
GO
CREATE DATABASE bak_stripe_log_enc;
ALTER DATABASE bak_stripe_log_enc SET RECOVERY FULL;
GO
USE bak_stripe_log_enc;
GO
CREATE TABLE dbo.t (id int PRIMARY KEY, v varchar(20) NOT NULL);
INSERT INTO dbo.t VALUES (1, 'one'), (2, 'two');
-- char(2000): a few hundred rows make a log of many 64 KB units.
CREATE TABLE dbo.wide (id int PRIMARY KEY, n int NOT NULL, pad char(2000) NOT NULL);
GO
BACKUP DATABASE bak_stripe_log_enc TO DISK = '$(DIR)/stripe_log_enc_base.bak' WITH FORMAT, INIT, NAME = 'stripe_log_enc_base';
GO
BACKUP LOG bak_stripe_log_enc TO DISK = '$(DIR)/stripe_log_enc_before.trn' WITH FORMAT, INIT, NAME = 'stripe_log_enc_before';
GO
INSERT INTO dbo.t VALUES (3, 'three');
GO
BACKUP LOG bak_stripe_log_enc TO DISK = '$(DIR)/stripe_log_enc_short_1.trn', DISK = '$(DIR)/stripe_log_enc_short_2.trn'
	WITH FORMAT, INIT, NAME = 'stripe_log_enc_short',
	ENCRYPTION (ALGORITHM = AES_256, SERVER CERTIFICATE = sample_enc_cert);
GO
DECLARE @k int = 0;
WHILE @k < 6
BEGIN
	WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
	INSERT INTO dbo.wide (id, n, pad) SELECT @k * 100 + i, i, CONCAT('row ', @k * 100 + i) FROM n;
	SET @k += 1;
END
UPDATE dbo.wide SET pad = 'updated' WHERE id % 12 = 0;
GO
BACKUP LOG bak_stripe_log_enc TO DISK = '$(DIR)/stripe_log_enc_1.trn', DISK = '$(DIR)/stripe_log_enc_2.trn'
	WITH FORMAT, INIT, NAME = 'stripe_log_enc',
	ENCRYPTION (ALGORITHM = AES_256, SERVER CERTIFICATE = sample_enc_cert);
GO
