-- Spec 101 E17: backups in 512-byte blocks, the ones a server writes by itself on a disk of 512-byte sectors; a disk
-- of 4 KB ones refuses them (3272), so generate.sh gives this script such a disk at /bak512 (a loop device, the
-- container privileged) and copies its files out of it. No BLOCKSIZE is given here: that the server takes 512 is part
-- of what is measured. Committed under test/data/backup/blocksize_512 (SQL Server 2025), under the committed
-- TEST-ONLY certificates (their password public by design). $(MKPASS) the master key's password.
--   s512_full_x      the full, compressed: the differentials' base
--   s512_diff_plain  a differential, not compressed: the media label (TAPE) in the file, two blocks long
--   s512_diff_enc    the same differential WITH ENCRYPTION, not compressed: the head's filemark four blocks in
--   s512_log.trn     two log backups in one file (NOINIT), not compressed
--   s512_tde_x       a TDE database's full, compressed: the head's filemark three blocks in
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
IF CERT_ID('sample_tde_cert') IS NULL
	CREATE CERTIFICATE sample_tde_cert FROM FILE = '$(GEN)/sample_tde_cert.cer'
		WITH PRIVATE KEY (FILE = '$(GEN)/sample_tde_cert.pvk', DECRYPTION BY PASSWORD = 'test-only sample key 087!');
GO
IF DB_ID('bak_s512') IS NOT NULL DROP DATABASE bak_s512;
IF DB_ID('bak_s512_tde') IS NOT NULL DROP DATABASE bak_s512_tde;
GO
CREATE DATABASE bak_s512;
ALTER DATABASE bak_s512 SET RECOVERY FULL;
CREATE DATABASE bak_s512_tde;
GO
USE bak_s512;
GO
CREATE TABLE dbo.heap (id int NOT NULL, v varchar(100) NOT NULL);
CREATE TABLE dbo.keyed (id int NOT NULL PRIMARY KEY, v nvarchar(60) NOT NULL);
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.heap SELECT i, REPLICATE(CONCAT('h', i % 97), 5) FROM n;
INSERT INTO dbo.keyed SELECT id, CONCAT(N'k ', id) FROM dbo.heap;
GO
USE bak_s512_tde;
GO
CREATE TABLE dbo.keyed (id int NOT NULL PRIMARY KEY, v nvarchar(60) NOT NULL);
INSERT INTO dbo.keyed SELECT id, v FROM bak_s512.dbo.keyed;
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_s512_tde SET ENCRYPTION ON;
GO
USE master;
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys WHERE database_id = DB_ID('bak_s512_tde') AND encryption_state <> 3) AND @tries < 120
BEGIN WAITFOR DELAY '00:00:01'; SET @tries += 1; END
IF @tries = 120 THROW 50000, 'blocksize_512.sql: the TDE encryption scan did not end within 120 s', 1;
GO
BACKUP DATABASE bak_s512 TO DISK = '/bak512/s512_full_x.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 's512_full_x';
BACKUP DATABASE bak_s512_tde TO DISK = '/bak512/s512_tde_x.bak'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION, MAXTRANSFERSIZE = 131072, NAME = 's512_tde_x';
GO
UPDATE bak_s512.dbo.keyed SET v = CONCAT(v, N' changed') WHERE id % 10 = 0;
INSERT INTO bak_s512.dbo.heap SELECT id + 100000, v FROM bak_s512.dbo.heap WHERE id <= 200;
GO
BACKUP LOG bak_s512 TO DISK = '/bak512/s512_log.trn' WITH FORMAT, INIT, CHECKSUM, NO_COMPRESSION, NAME = 's512_log_1';
GO
DELETE FROM bak_s512.dbo.heap WHERE id % 100 = 0;
GO
BACKUP LOG bak_s512 TO DISK = '/bak512/s512_log.trn' WITH NOINIT, CHECKSUM, NO_COMPRESSION, NAME = 's512_log_2';
BACKUP DATABASE bak_s512 TO DISK = '/bak512/s512_diff_plain.bak'
	WITH FORMAT, INIT, DIFFERENTIAL, CHECKSUM, NO_COMPRESSION, NAME = 's512_diff_plain';
BACKUP DATABASE bak_s512 TO DISK = '/bak512/s512_diff_enc.bak' WITH FORMAT, INIT, DIFFERENTIAL, CHECKSUM,
	NO_COMPRESSION, ENCRYPTION (ALGORITHM = AES_256, SERVER CERTIFICATE = sample_enc_cert), NAME = 's512_diff_enc';
GO
