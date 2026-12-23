-- The tde_regenerate fixture (spec 101 E7): a TDE database backed up while the server re-encrypts it after ALTER DATABASE
-- ENCRYPTION KEY REGENERATE, so its pages are under two DEKs: AES_256 before, AES_128 after. The key-change scan is
-- stopped half way by trace flag 5004, the data lying at both ends of a file whose middle a dropped table left free: r_low
-- is under the new DEK, r_high under the old one, which only the boot page still holds (the log is SIMPLE and turned over
-- first). Under the committed TEST-ONLY sample certificate sample_tde_cert (test/data/backup/encryption, its password
-- public by design: generate.sh copies it into $(GEN) first); $(MKPASS) the master key's password. Uncompressed: a
-- compressed backup of a TDE database carries its pages in clear. Not run by default: the lane holds no key. Committed
-- under test/data/backup/tde_regenerate. Synthetic rows only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE master;
GO
DBCC TRACEOFF (5004, -1) WITH NO_INFOMSGS;
IF NOT EXISTS (SELECT 1 FROM sys.symmetric_keys WHERE name = '##MS_DatabaseMasterKey##')
	CREATE MASTER KEY ENCRYPTION BY PASSWORD = '$(MKPASS)';
GO
IF CERT_ID('sample_tde_cert') IS NULL
	CREATE CERTIFICATE sample_tde_cert FROM FILE = '$(GEN)/sample_tde_cert.cer'
		WITH PRIVATE KEY (FILE = '$(GEN)/sample_tde_cert.pvk', DECRYPTION BY PASSWORD = 'test-only sample key 087!');
GO
IF DB_ID('bak_tde_regenerate') IS NOT NULL DROP DATABASE bak_tde_regenerate;
GO
CREATE DATABASE bak_tde_regenerate ON (NAME = 'bak_tde_regenerate', SIZE = 900MB,
	FILENAME = '/var/opt/mssql/data/bak_tde_regenerate.mdf')
	LOG ON (NAME = 'bak_tde_regenerate_log', SIZE = 16MB, FILENAME = '/var/opt/mssql/data/bak_tde_regenerate.ldf');
ALTER DATABASE bak_tde_regenerate SET RECOVERY SIMPLE;
GO
USE bak_tde_regenerate;
GO
CREATE TABLE dbo.r_low (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, pad varchar(200) NOT NULL);
INSERT dbo.r_low SELECT n, CONVERT(bigint, n) * 1000003, CONVERT(char(64), HASHBYTES('SHA2_256', CONVERT(varchar(12), n)), 2)
	FROM (SELECT TOP (2000) CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS n
		FROM sys.all_columns a CROSS JOIN sys.all_columns b) x;
SELECT TOP (100000) REPLICATE('f', 6000) AS f INTO dbo.filler FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.r_high (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, pad varchar(200) NOT NULL);
INSERT dbo.r_high SELECT id, v, pad FROM dbo.r_low;
CREATE TABLE dbo.r_page (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v bigint NOT NULL, pad varchar(200) NOT NULL);
INSERT dbo.r_page SELECT id, v % 100, 'compressed ' + LEFT(pad, 2) FROM dbo.r_low;
CREATE TABLE dbo.r_lob (id int NOT NULL, t varchar(max) NOT NULL);
INSERT dbo.r_lob SELECT id, REPLICATE(CONVERT(varchar(max), pad), 200) FROM dbo.r_low WHERE id <= 12;
DROP TABLE dbo.filler;
GO
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_tde_regenerate SET ENCRYPTION ON;
GO
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
		AND @tries < 120
BEGIN
	WAITFOR DELAY '00:00:01';
	SET @tries += 1;
END;
IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
	THROW 50000, 'tde_regenerate.sql: the TDE encryption scan did not end within 120 s', 1;
GO
CHECKPOINT;
ALTER DATABASE ENCRYPTION KEY REGENERATE WITH ALGORITHM = AES_128;
GO
DECLARE @done real = 0, @end datetime2 = DATEADD(SECOND, 60, SYSUTCDATETIME());
WHILE @done < 10 AND SYSUTCDATETIME() < @end
BEGIN
	WAITFOR DELAY '00:00:00.010';
	SELECT @done = percent_complete FROM sys.dm_database_encryption_keys WHERE database_id = DB_ID();
END;
DBCC TRACEON (5004, -1) WITH NO_INFOMSGS;
WAITFOR DELAY '00:00:02';
-- Turned over, so that the log names the old DEK nowhere.
DECLARE @i int = 0;
WHILE @i < 12
BEGIN
	SELECT TOP (300) REPLICATE('w', 6000) AS w INTO dbo.turn FROM sys.all_columns;
	UPDATE dbo.turn SET w = REPLICATE('v', 6000);
	DROP TABLE dbo.turn;
	CHECKPOINT;
	SET @i += 1;
END;
DECLARE @state int, @percent real;
SELECT @state = encryption_state, @percent = percent_complete FROM sys.dm_database_encryption_keys WHERE database_id = DB_ID();
SELECT 'key change', @state, @percent;
IF @state <> 4 THROW 50000, 'tde_regenerate.sql: the key change ended before the trace flag stopped it', 1;
GO
BACKUP DATABASE bak_tde_regenerate TO DISK = '$(DIR)/tde_regenerate_full.bak' WITH FORMAT, INIT, NO_COMPRESSION,
	NAME = 'tde_regenerate_full';
GO
UPDATE dbo.r_low SET v = -v WHERE id % 100 = 0;
UPDATE dbo.r_high SET v = -v WHERE id % 100 = 0;
DELETE dbo.r_high WHERE id > 1990;
CHECKPOINT;
GO
BACKUP DATABASE bak_tde_regenerate TO DISK = '$(DIR)/tde_regenerate_diff.bak' WITH DIFFERENTIAL, FORMAT, INIT, NO_COMPRESSION,
	NAME = 'tde_regenerate_diff';
GO
DBCC TRACEOFF (5004, -1) WITH NO_INFOMSGS;
GO
