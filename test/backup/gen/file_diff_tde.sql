-- Spec 101 E13 of a TDE database: a filegroup's backup the base of its file in two differentials, the DEK changed between
-- them (ALTER DATABASE ENCRYPTION KEY REGENERATE). Under the committed TEST-ONLY sample certificate sample_tde_cert, as
-- partial_parts_tde.sql. Three times over, one form of backup each (<x> plain: uncompressed; small, large: compressed at
-- MAXTRANSFERSIZE 65536 and 131072): ft_<x>_full, ft_<x>_base (FILEGROUP fg_a), ft_<x>_diff_1, ft_<x>_whole_1,
-- REGENERATE, ft_<x>_diff_2, ft_<x>_whole_2. Then a log chain (spec 101 E15) with such a change inside it, compressed as
-- small: ft_logs_a (FILEGROUP fg_a), ft_logs_1, REGENERATE, ft_logs_main (FILEGROUP PRIMARY), ft_logs_2, ft_logs_whole.
-- Not run by default: the lane holds no key. Synthetic rows only (T4).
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
IF DB_ID('bak_filediff_tde') IS NOT NULL DROP DATABASE bak_filediff_tde;
GO
CREATE DATABASE bak_filediff_tde ON PRIMARY (NAME = 'ft', FILENAME = '/var/opt/mssql/data/bak_filediff_tde.mdf'),
	FILEGROUP fg_a (NAME = 'ft_a', FILENAME = '/var/opt/mssql/data/bak_filediff_tde_a.ndf', SIZE = 2MB)
	LOG ON (NAME = 'ft_log', FILENAME = '/var/opt/mssql/data/bak_filediff_tde_log.ldf');
ALTER DATABASE bak_filediff_tde SET RECOVERY FULL;
GO
USE bak_filediff_tde;
GO
CREATE TABLE dbo.t_main (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON [PRIMARY];
CREATE TABLE dbo.t_a (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_a;
INSERT INTO dbo.t_main SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'main'
	FROM sys.all_objects a CROSS JOIN sys.all_objects b;
INSERT INTO dbo.t_a SELECT id, CONCAT('a ', id) FROM dbo.t_main;
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_filediff_tde SET ENCRYPTION ON;
GO
CREATE PROCEDURE dbo.wait_encrypted AS
BEGIN
	DECLARE @tries int = 0;
	WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
			AND @tries < 120
	BEGIN
		WAITFOR DELAY '00:00:01';
		SET @tries += 1;
	END;
	IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
		THROW 50000, 'file_diff_tde.sql: the TDE encryption scan did not end within 120 s', 1;
	CHECKPOINT;
END;
GO
EXEC dbo.wait_encrypted;
GO
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_plain_full.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, NAME = 'ft_plain_full';
UPDATE dbo.t_main SET v = 'plain 1' WHERE id % 100 = 1;
UPDATE dbo.t_a SET v = 'plain 1' WHERE id % 100 = 1;
BACKUP DATABASE bak_filediff_tde FILEGROUP = 'fg_a' TO DISK = '$(DIR)/ft_plain_base.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, NAME = 'ft_plain_base';
UPDATE dbo.t_main SET v = 'plain 2' WHERE id % 100 = 2;
UPDATE dbo.t_a SET v = 'plain 2' WHERE id % 100 = 2;
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_plain_diff_1.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, DIFFERENTIAL, NAME = 'ft_plain_diff_1';
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_plain_whole_1.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, COPY_ONLY, NAME = 'ft_plain_whole_1';
BACKUP LOG bak_filediff_tde TO DISK = 'NUL';	-- the server asks for one before the next scan (33122)
ALTER DATABASE ENCRYPTION KEY REGENERATE WITH ALGORITHM = AES_128;
GO
EXEC dbo.wait_encrypted;
UPDATE dbo.t_main SET v = 'plain 3' WHERE id % 100 = 3;
UPDATE dbo.t_a SET v = 'plain 3' WHERE id % 100 = 3;
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_plain_diff_2.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, DIFFERENTIAL, NAME = 'ft_plain_diff_2';
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_plain_whole_2.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, COPY_ONLY, NAME = 'ft_plain_whole_2';
GO
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_small_full.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, NAME = 'ft_small_full';
UPDATE dbo.t_main SET v = 'small 1' WHERE id % 100 = 1;
UPDATE dbo.t_a SET v = 'small 1' WHERE id % 100 = 1;
BACKUP DATABASE bak_filediff_tde FILEGROUP = 'fg_a' TO DISK = '$(DIR)/ft_small_base.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, NAME = 'ft_small_base';
UPDATE dbo.t_main SET v = 'small 2' WHERE id % 100 = 2;
UPDATE dbo.t_a SET v = 'small 2' WHERE id % 100 = 2;
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_small_diff_1.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, DIFFERENTIAL, NAME = 'ft_small_diff_1';
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_small_whole_1.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, COPY_ONLY, NAME = 'ft_small_whole_1';
BACKUP LOG bak_filediff_tde TO DISK = 'NUL';	-- the server asks for one before the next scan (33122)
ALTER DATABASE ENCRYPTION KEY REGENERATE WITH ALGORITHM = AES_256;
GO
EXEC dbo.wait_encrypted;
UPDATE dbo.t_main SET v = 'small 3' WHERE id % 100 = 3;
UPDATE dbo.t_a SET v = 'small 3' WHERE id % 100 = 3;
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_small_diff_2.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, DIFFERENTIAL, NAME = 'ft_small_diff_2';
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_small_whole_2.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, COPY_ONLY, NAME = 'ft_small_whole_2';
GO
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_large_full.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, NAME = 'ft_large_full';
UPDATE dbo.t_main SET v = 'large 1' WHERE id % 100 = 1;
UPDATE dbo.t_a SET v = 'large 1' WHERE id % 100 = 1;
BACKUP DATABASE bak_filediff_tde FILEGROUP = 'fg_a' TO DISK = '$(DIR)/ft_large_base.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, NAME = 'ft_large_base';
UPDATE dbo.t_main SET v = 'large 2' WHERE id % 100 = 2;
UPDATE dbo.t_a SET v = 'large 2' WHERE id % 100 = 2;
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_large_diff_1.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, DIFFERENTIAL, NAME = 'ft_large_diff_1';
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_large_whole_1.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, COPY_ONLY, NAME = 'ft_large_whole_1';
BACKUP LOG bak_filediff_tde TO DISK = 'NUL';	-- the server asks for one before the next scan (33122)
ALTER DATABASE ENCRYPTION KEY REGENERATE WITH ALGORITHM = AES_128;
GO
EXEC dbo.wait_encrypted;
UPDATE dbo.t_main SET v = 'large 3' WHERE id % 100 = 3;
UPDATE dbo.t_a SET v = 'large 3' WHERE id % 100 = 3;
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_large_diff_2.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, DIFFERENTIAL, NAME = 'ft_large_diff_2';
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_large_whole_2.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 131072, COPY_ONLY, NAME = 'ft_large_whole_2';
GO
BACKUP DATABASE bak_filediff_tde FILEGROUP = 'fg_a' TO DISK = '$(DIR)/ft_logs_a.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, NAME = 'ft_logs_a';
UPDATE dbo.t_main SET v = 'logs 1' WHERE id % 100 = 1;
UPDATE dbo.t_a SET v = 'logs 1' WHERE id % 100 = 1;
BACKUP LOG bak_filediff_tde TO DISK = '$(DIR)/ft_logs_1.trn'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, NAME = 'ft_logs_1';
ALTER DATABASE ENCRYPTION KEY REGENERATE WITH ALGORITHM = AES_256;
GO
EXEC dbo.wait_encrypted;
UPDATE dbo.t_main SET v = 'logs 2' WHERE id % 100 = 2;
UPDATE dbo.t_a SET v = 'logs 2' WHERE id % 100 = 2;
BACKUP DATABASE bak_filediff_tde FILEGROUP = 'PRIMARY' TO DISK = '$(DIR)/ft_logs_main.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, NAME = 'ft_logs_main';
UPDATE dbo.t_main SET v = 'logs 3' WHERE id % 100 = 3;
UPDATE dbo.t_a SET v = 'logs 3' WHERE id % 100 = 3;
BACKUP LOG bak_filediff_tde TO DISK = '$(DIR)/ft_logs_2.trn'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, NAME = 'ft_logs_2';
BACKUP DATABASE bak_filediff_tde TO DISK = '$(DIR)/ft_logs_whole.bak'
	WITH FORMAT, INIT, COMPRESSION, MAXTRANSFERSIZE = 65536, COPY_ONLY, NAME = 'ft_logs_whole';
GO
