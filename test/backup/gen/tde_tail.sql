-- Spec 101 part 5: a TDE database's log, committed under test/data/backup/tde_tail (made by its generate.sh, 2025), so
-- the SQL tests read a log encrypted under its DEK with no server. Under the committed TEST-ONLY sample certificate
-- sample_tde_cert (test/data/backup/encryption, its password public by design: generate.sh copies it into $(GEN)
-- first); $(MKPASS) the master key's password. generate.sh runs this -- the tables, a full before TDE is turned on
-- (the log chain's start), then TDE on (AES_256) -- then tde_tail_open.sql in the background (inserts and updates in
-- one transaction, held open), then tde_tail_backup.sql while it waits (committed changes, then the backups), then
-- lets it roll back. A small log of small VLFs: the tail, about 1 MB, runs across several VLFs, each encrypted; the log
-- backup's log runs from before TDE (VLFs in clear) across the encryption scan (its ENCRYPT_PAGE records) into
-- encrypted VLFs. What the backups hold, recovered:
--   wide     100 rows; the open transaction's 400 inserts and 40 updates undone; 120 rows inserted and 10 deleted
--            by transactions committed inside the tail, redone: 210 rows
--   static   never changed after the first full
-- Synthetic rows only (T4).
SET NOCOUNT ON;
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
IF DB_ID('bak_tde_tail') IS NOT NULL DROP DATABASE bak_tde_tail;
GO
CREATE DATABASE bak_tde_tail ON PRIMARY (NAME = bak_tde_tail, FILENAME = '/var/opt/mssql/data/bak_tde_tail.mdf')
	LOG ON (NAME = bak_tde_tail_log, FILENAME = '/var/opt/mssql/data/bak_tde_tail_log.ldf', SIZE = 2MB, FILEGROWTH = 1MB);
ALTER DATABASE bak_tde_tail SET RECOVERY FULL;
GO
USE bak_tde_tail;
GO
CREATE TABLE dbo.control (backups_done bit NOT NULL);
INSERT INTO dbo.control VALUES (0);
CREATE TABLE dbo.wide (id int PRIMARY KEY, n int NOT NULL, pad char(2000) NOT NULL);
CREATE TABLE dbo.static (id int PRIMARY KEY, v int NOT NULL);
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.wide (id, n, pad) SELECT i, i, CONCAT('base ', i) FROM n;
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.static (id, v) SELECT i, i FROM n;
GO
-- The log chain's start, in clear: a log version over it reads the log from before TDE into it.
BACKUP DATABASE bak_tde_tail TO DISK = '$(DIR)/tde_tail_base.bak' WITH FORMAT, INIT, NAME = 'tde_tail_base';
GO
USE bak_tde_tail;
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_tde_tail SET ENCRYPTION ON;
GO
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID('bak_tde_tail')
		AND k.encryption_state <> 3) AND @tries < 120
BEGIN
	WAITFOR DELAY '00:00:01';
	SET @tries += 1;
END;
IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID('bak_tde_tail') AND k.encryption_state <> 3)
	THROW 50000, 'tde_tail.sql: the TDE encryption scan did not end within 120 s', 1;
GO
