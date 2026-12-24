-- Spec 101 part 2: a memory-optimized table of a TDE database, under the committed TEST-ONLY sample certificate
-- sample_tde_cert (test/data/backup/encryption, its password public by design: generate.sh copies it into $(GEN)
-- first); $(MKPASS) the master key's password. A full WITH neither COMPRESSION nor CHECKSUM carries the checkpoint
-- files as they lie on disk, encrypted; one WITH either (here COMPRESSION) carries them decrypted and flags them in the
-- PH6S block's tree. Last, in_memory_tde_rotated (step B-2): the DEK regenerated under another algorithm, then wrapped by
-- sample_enc_cert, rows written after each -- its checkpoint files under both DEKs and both certificates, its pages under
-- the second DEK, which marks them by a flag of its own. Not run by default: the lane holds no key. Committed under test/data/backup/in_memory_tde. Synthetic
-- rows only (T4).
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
IF DB_ID('bak_in_memory_tde') IS NOT NULL DROP DATABASE bak_in_memory_tde;
GO
CREATE DATABASE bak_in_memory_tde;
ALTER DATABASE bak_in_memory_tde SET RECOVERY FULL;
ALTER DATABASE bak_in_memory_tde ADD FILEGROUP mo CONTAINS MEMORY_OPTIMIZED_DATA;
ALTER DATABASE bak_in_memory_tde ADD FILE (NAME = 'bak_in_memory_tde_mo',
	FILENAME = '/var/opt/mssql/data/bak_in_memory_tde_mo') TO FILEGROUP mo;
GO
USE bak_in_memory_tde;
GO
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_in_memory_tde SET ENCRYPTION ON;
GO
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
		AND @tries < 120
BEGIN
	WAITFOR DELAY '00:00:01';
	SET @tries += 1;
END;
IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
	THROW 50000, 'in_memory_tde.sql: the TDE encryption scan did not end within 120 s', 1;
GO
CREATE TABLE dbo.m (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL, s nvarchar(max) NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.s_only (id int NOT NULL PRIMARY KEY NONCLUSTERED)	-- no rows in a backup
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_ONLY);
INSERT INTO dbo.s_only VALUES (1);
CREATE TABLE dbo.d (id int NOT NULL PRIMARY KEY, v int NOT NULL);
WITH n AS (SELECT TOP (200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.m SELECT i, i * 10, REPLICATE(N'x', i) FROM n;
WITH n AS (SELECT TOP (200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.d SELECT i, i * 10 FROM n;
GO
CHECKPOINT;
GO
-- Past the checkpoint: in the backups' log alone.
DELETE FROM dbo.m WHERE id <= 10;
INSERT INTO dbo.m VALUES (201, 2010, REPLICATE(N'y', 201));
GO
USE master;
GO
BACKUP DATABASE bak_in_memory_tde TO DISK = '$(DIR)/in_memory_tde_full.bak' WITH FORMAT, INIT, NO_CHECKSUM,
	NO_COMPRESSION, NAME = 'in_memory_tde_full';
BACKUP DATABASE bak_in_memory_tde TO DISK = '$(DIR)/in_memory_tde_xpress.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION,
	NAME = 'in_memory_tde_xpress';
GO
USE bak_in_memory_tde;
GO
ALTER DATABASE ENCRYPTION KEY REGENERATE WITH ALGORITHM = AES_128;
GO
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
		AND @tries < 120
BEGIN
	WAITFOR DELAY '00:00:01';
	SET @tries += 1;
END;
IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID() AND k.encryption_state <> 3)
	THROW 50000, 'in_memory_tde.sql: the key change did not end within 120 s', 1;
GO
INSERT INTO dbo.m SELECT id + 1000, v, s FROM dbo.m WHERE id <= 60;
INSERT INTO dbo.d SELECT id + 1000, v FROM dbo.d WHERE id <= 60;
CHECKPOINT;
GO
ALTER DATABASE ENCRYPTION KEY ENCRYPTION BY SERVER CERTIFICATE sample_enc_cert;
GO
INSERT INTO dbo.m SELECT id + 1000, v, s FROM dbo.m WHERE id BETWEEN 61 AND 90;
CHECKPOINT;
GO
DELETE FROM dbo.m WHERE id BETWEEN 11 AND 20;
GO
USE master;
GO
BACKUP DATABASE bak_in_memory_tde TO DISK = '$(DIR)/in_memory_tde_rotated.bak' WITH FORMAT, INIT, NO_CHECKSUM,
	NO_COMPRESSION, NAME = 'in_memory_tde_rotated';
GO
-- Spec 101 part 2 step B-3: log backups over a full of their own, one as the log lies on disk, encrypted, one compressed:
-- the versions in_memory_tde_c_log1 and _log2. The log before them is thrown away: _log1 would carry all of it.
BACKUP LOG bak_in_memory_tde TO DISK = 'NUL';
BACKUP DATABASE bak_in_memory_tde TO DISK = '$(DIR)/in_memory_tde_c_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION,
	NAME = 'in_memory_tde_c_full';
GO
USE bak_in_memory_tde;
GO
UPDATE dbo.m SET v = v + 1, s = CONCAT(s, N'é') WHERE id BETWEEN 21 AND 30;
DELETE dbo.m WHERE id BETWEEN 1021 AND 1030;
INSERT dbo.m VALUES (300, 3000, REPLICATE(CONVERT(nvarchar(max), N'z'), 9000));
INSERT dbo.d VALUES (300, 3000);
GO
BACKUP LOG bak_in_memory_tde TO DISK = '$(DIR)/in_memory_tde_c_log1.trn' WITH FORMAT, INIT, NO_CHECKSUM, NO_COMPRESSION,
	NAME = 'in_memory_tde_c_log1';
GO
UPDATE dbo.m SET s = NULL WHERE id = 300;
DELETE dbo.m WHERE id = 201;
INSERT dbo.m VALUES (301, 3010, N'last');
GO
BACKUP LOG bak_in_memory_tde TO DISK = '$(DIR)/in_memory_tde_c_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION,
	NAME = 'in_memory_tde_c_log2';
GO
USE master;
GO
-- What a RESTORE of them gives, the log backups' WITH RECOVERY: said by the server itself.
RESTORE DATABASE bak_in_memory_tde_r FROM DISK = '$(DIR)/in_memory_tde_c_full.bak' WITH NORECOVERY,
	MOVE 'bak_in_memory_tde' TO '/var/opt/mssql/data/imtde_r.mdf', MOVE 'bak_in_memory_tde_log' TO '/var/opt/mssql/data/imtde_r.ldf',
	MOVE 'bak_in_memory_tde_mo' TO '/var/opt/mssql/data/imtde_r_mo';
RESTORE LOG bak_in_memory_tde_r FROM DISK = '$(DIR)/in_memory_tde_c_log1.trn' WITH NORECOVERY;
RESTORE LOG bak_in_memory_tde_r FROM DISK = '$(DIR)/in_memory_tde_c_log2.trn' WITH RECOVERY;
GO
-- One transaction reads the memory-optimized tables of one database (41317).
DECLARE @restored int = (SELECT CHECKSUM_AGG(CHECKSUM(id, v, CONVERT(nvarchar(4000), LEFT(s, 4000)), LEN(s))) FROM bak_in_memory_tde_r.dbo.m);
DECLARE @source int = (SELECT CHECKSUM_AGG(CHECKSUM(id, v, CONVERT(nvarchar(4000), LEFT(s, 4000)), LEN(s))) FROM bak_in_memory_tde.dbo.m);
IF @restored <> @source THROW 50000, 'in_memory_tde.sql: the restored rows are not the database''s', 1;
SELECT 'restored' AS what, COUNT_BIG(*) AS n, SUM(CAST(id AS bigint)) AS ids, SUM(CAST(v AS bigint)) AS vs, SUM(LEN(s)) AS ls
	FROM bak_in_memory_tde_r.dbo.m;
DROP DATABASE bak_in_memory_tde_r;
GO
