-- The tde_2017 fixture (spec 101 E14): compressed backups of a TDE database WITH MAXTRANSFERSIZE above 64 KB, which SQL
-- Server 2016 and 2017 write in a container of their own -- flags 0x1B, 0x1F WITH ENCRYPTION too --, the end of its first
-- set's data in pieces, each after a filemark. (Up to 64 KB, 2017 compresses the encrypted pages; 2019 writes 0x2B
-- whatever the size.) Run it on 2017: a later server makes the same sets in its own form. Under the committed TEST-ONLY
-- sample certificates (test/data/backup/encryption, their password public by design: generate.sh copies them into $(GEN)
-- first); $(MKPASS) the master key's password. Not run by default: the lane holds no key. 2017's committed under
-- test/data/backup/tde_2017. Synthetic rows only (T4): k.v is 'row <id>', h.v SHA2_256 of the id's text, l.v 'x' id * 40
-- times.
--
-- t17_full (0x1B), t17_enc (0x1F), t17_block (BLOCKSIZE 16384), t17_str_1 / _2 (striped); then every 10th k.v 'changed
-- <id>' and every 7th row of h gone: t17_diff and t17_log. t17_sets holds four sets: a full in 0x1B's form, then --
-- every k.id ending in 1 'later <id>' -- a copy-only log backup and a full of the same database, and a full of
-- bak_t17_clear, which has no TDE: 2017 writes what it appends as any compressed backup, the first two's pages encrypted.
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
IF CERT_ID('sample_enc_cert') IS NULL
	CREATE CERTIFICATE sample_enc_cert FROM FILE = '$(GEN)/sample_enc_cert.cer'
		WITH PRIVATE KEY (FILE = '$(GEN)/sample_enc_cert.pvk', DECRYPTION BY PASSWORD = 'test-only sample key 087!');
GO
IF DB_ID('bak_t17') IS NOT NULL DROP DATABASE bak_t17;
IF DB_ID('bak_t17_clear') IS NOT NULL DROP DATABASE bak_t17_clear;
GO
CREATE DATABASE bak_t17;
CREATE DATABASE bak_t17_clear;
GO
ALTER DATABASE bak_t17 SET RECOVERY FULL;
ALTER DATABASE bak_t17_clear SET RECOVERY SIMPLE;
GO
USE bak_t17_clear;
GO
CREATE TABLE dbo.c (id int NOT NULL PRIMARY KEY, v varchar(40) NOT NULL);
INSERT dbo.c SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'clear' FROM sys.all_objects;
GO
USE bak_t17;
GO
CREATE TABLE dbo.k (id int NOT NULL PRIMARY KEY, v varchar(40) NOT NULL);
CREATE TABLE dbo.h (id int NOT NULL, v varbinary(32) NOT NULL);
CREATE TABLE dbo.l (id int NOT NULL, v varchar(max) NOT NULL);
INSERT dbo.k SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), '' FROM sys.all_objects;
UPDATE dbo.k SET v = CONCAT('row ', id);
INSERT dbo.h SELECT id, HASHBYTES('SHA2_256', CAST(id AS varchar(12))) FROM dbo.k;
INSERT dbo.l SELECT id, REPLICATE(CAST('x' AS varchar(max)), id * 40) FROM dbo.k WHERE id % 50 = 0;
GO
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_t17 SET ENCRYPTION ON;
GO
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
	AND @tries < 120
BEGIN
	WAITFOR DELAY '00:00:01';
	SET @tries += 1;
END;
IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
	THROW 50000, 'tde_2017.sql: the TDE encryption scan did not end within 120 s', 1;
CHECKPOINT;
GO
BACKUP DATABASE bak_t17 TO DISK = '$(DIR)/t17_full.bak' WITH FORMAT, INIT, COMPRESSION, CHECKSUM, MAXTRANSFERSIZE = 131072, NAME = 't17_full';
BACKUP DATABASE bak_t17 TO DISK = '$(DIR)/t17_enc.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, MAXTRANSFERSIZE = 131072, NAME = 't17_enc',
	ENCRYPTION (ALGORITHM = AES_256, SERVER CERTIFICATE = sample_enc_cert);
BACKUP DATABASE bak_t17 TO DISK = '$(DIR)/t17_block.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, BLOCKSIZE = 16384, MAXTRANSFERSIZE = 1048576, NAME = 't17_block';
BACKUP DATABASE bak_t17 TO DISK = '$(DIR)/t17_str_1.bak', DISK = '$(DIR)/t17_str_2.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, MAXTRANSFERSIZE = 131072, NAME = 't17_str';
GO
UPDATE dbo.k SET v = CONCAT('changed ', id) WHERE id % 10 = 0;
DELETE dbo.h WHERE id % 7 = 0;
GO
BACKUP DATABASE bak_t17 TO DISK = '$(DIR)/t17_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, MAXTRANSFERSIZE = 131072, NAME = 't17_diff';
BACKUP LOG bak_t17 TO DISK = '$(DIR)/t17_log.trn' WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, NAME = 't17_log';
BACKUP DATABASE bak_t17 TO DISK = '$(DIR)/t17_sets.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, MAXTRANSFERSIZE = 131072, NAME = 't17_sets 1';
GO
UPDATE dbo.k SET v = CONCAT('later ', id) WHERE id % 10 = 1;
GO
BACKUP LOG bak_t17 TO DISK = '$(DIR)/t17_sets.bak' WITH NOINIT, COMPRESSION, COPY_ONLY, MAXTRANSFERSIZE = 131072, NAME = 't17_sets 2';
BACKUP DATABASE bak_t17 TO DISK = '$(DIR)/t17_sets.bak' WITH NOINIT, COMPRESSION, COPY_ONLY, MAXTRANSFERSIZE = 131072, NAME = 't17_sets 3';
GO
USE master;
GO
-- 2019 on refuses to append another database's backup to one under TDE (3098).
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) <= 14
	BACKUP DATABASE bak_t17_clear TO DISK = '$(DIR)/t17_sets.bak' WITH NOINIT, COMPRESSION, COPY_ONLY, MAXTRANSFERSIZE = 131072, NAME = 't17_sets 4';
GO
