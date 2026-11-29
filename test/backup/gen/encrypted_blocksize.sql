-- Encrypted and TDE backups in the backup's blocks (BLOCKSIZE; a BACKUP TO URL writes 64 KB ones), under the
-- committed TEST-ONLY sample certificates (test/data/backup/encryption, their password public by design):
-- generate.sh copies them into $(GEN) before this runs. $(MKPASS) the master key's password.
--   eb_enc_stored_<n>   WITH ENCRYPTION (AES_256, sample_enc_cert), not compressed, at 4 / 16 / 64 KB
--   eb_enc_xpress_<n>   WITH ENCRYPTION, MS_XPRESS, at 4 / 64 KB (eb_enc_xpress_4k the differential's base)
--   eb_enc_zstd_64k     WITH ENCRYPTION, ZSTD, at 64 KB (2025)
--   eb_enc_stripe_64k   two families, WITH ENCRYPTION, MS_XPRESS, at 64 KB
--   eb_enc_diff_64k     a differential WITH ENCRYPTION, MS_XPRESS, at 64 KB, over eb_enc_xpress_4k
--   eb_tde_stored_64k   a TDE database (its DEK under sample_tde_cert), not compressed, at 64 KB
--   eb_tde_xpress_<n>   the TDE database, MS_XPRESS, at 4 / 64 KB
--   eb_tde_enc_64k      the TDE database WITH ENCRYPTION and MS_XPRESS, at 64 KB (two keys)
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
DECLARE @db sysname;
DECLARE dbs CURSOR FOR SELECT v FROM (VALUES ('bak_eb_enc'), ('bak_eb_tde')) t(v);
OPEN dbs; FETCH NEXT FROM dbs INTO @db;
WHILE @@FETCH_STATUS = 0
BEGIN
	EXEC (N'IF DB_ID(''' + @db + N''') IS NOT NULL DROP DATABASE ' + @db + N'; CREATE DATABASE ' + @db + N';');
	EXEC (N'ALTER DATABASE ' + @db + N' SET RECOVERY FULL;');
	EXEC (N'USE ' + @db + N';
CREATE TABLE dbo.t (id int PRIMARY KEY, v varchar(20) NOT NULL);
INSERT INTO dbo.t VALUES (1, ''one''), (2, ''two''), (3, ''three'');
CREATE TABLE dbo.big (id int PRIMARY KEY, name nvarchar(40) NOT NULL);
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.big SELECT i, CONCAT(N''row '', i) FROM n;
CREATE TABLE dbo.lob (id int PRIMARY KEY, body nvarchar(max) NOT NULL);
INSERT INTO dbo.lob VALUES (1, REPLICATE(CAST(N''lob '' AS nvarchar(max)), 20000));');
	FETCH NEXT FROM dbs INTO @db;
END
CLOSE dbs; DEALLOCATE dbs;
GO
USE bak_eb_tde;
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE sample_tde_cert;
ALTER DATABASE bak_eb_tde SET ENCRYPTION ON;
GO
USE master;
DECLARE @tries int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID('bak_eb_tde') AND k.encryption_state <> 3) AND @tries < 120
BEGIN WAITFOR DELAY '00:00:01'; SET @tries += 1; END
IF EXISTS (SELECT 1 FROM sys.dm_database_encryption_keys k WHERE k.database_id = DB_ID('bak_eb_tde') AND k.encryption_state <> 3)
	THROW 50000, 'encrypted_blocksize.sql: the TDE encryption scan did not end within 120 s', 1;
GO
DECLARE @major int = CAST(SERVERPROPERTY('ProductMajorVersion') AS int);
DECLARE @x nvarchar(60) = CASE WHEN @major >= 16 THEN N'COMPRESSION (ALGORITHM = MS_XPRESS)' ELSE N'COMPRESSION' END;
DECLARE @e nvarchar(200) = N'ENCRYPTION (ALGORITHM = AES_256, SERVER CERTIFICATE = sample_enc_cert)';
DECLARE @b TABLE (name sysname, db sysname, opts nvarchar(400), files nvarchar(400) NULL);
INSERT INTO @b VALUES
	('eb_enc_xpress_4k', 'bak_eb_enc', CONCAT(N'CHECKSUM, ', @x, N', ', @e, N', BLOCKSIZE = 4096'), NULL),
	('eb_enc_stored_4k', 'bak_eb_enc', CONCAT(N'COPY_ONLY, CHECKSUM, NO_COMPRESSION, ', @e, N', BLOCKSIZE = 4096'), NULL),
	('eb_enc_stored_16k', 'bak_eb_enc', CONCAT(N'COPY_ONLY, CHECKSUM, NO_COMPRESSION, ', @e, N', BLOCKSIZE = 16384'), NULL),
	('eb_enc_stored_64k', 'bak_eb_enc', CONCAT(N'COPY_ONLY, CHECKSUM, NO_COMPRESSION, ', @e, N', BLOCKSIZE = 65536'), NULL),
	('eb_enc_xpress_64k', 'bak_eb_enc', CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', ', @e, N', BLOCKSIZE = 65536'), NULL),
	('eb_enc_stripe_64k', 'bak_eb_enc', CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', ', @e, N', BLOCKSIZE = 65536'),
		N'DISK = ''$(DIR)/eb_enc_stripe_64k_1.bak'', DISK = ''$(DIR)/eb_enc_stripe_64k_2.bak'''),
	('eb_tde_stored_64k', 'bak_eb_tde', N'CHECKSUM, NO_COMPRESSION, BLOCKSIZE = 65536', NULL),
	('eb_tde_xpress_4k', 'bak_eb_tde', CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', BLOCKSIZE = 4096'), NULL),
	('eb_tde_xpress_64k', 'bak_eb_tde', CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', BLOCKSIZE = 65536'), NULL),
	('eb_tde_enc_64k', 'bak_eb_tde', CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', ', @e, N', BLOCKSIZE = 65536'), NULL);
IF @major >= 17
	INSERT INTO @b VALUES ('eb_enc_zstd_64k', 'bak_eb_enc',
		CONCAT(N'COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = ZSTD), ', @e, N', BLOCKSIZE = 65536'), NULL);
DECLARE @name sysname, @db sysname, @opts nvarchar(400), @files nvarchar(400), @sql nvarchar(max);
DECLARE c CURSOR LOCAL FAST_FORWARD FOR SELECT name, db, opts, files FROM @b;
OPEN c; FETCH NEXT FROM c INTO @name, @db, @opts, @files;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @sql = CONCAT(N'BACKUP DATABASE ', @db, N' TO ', COALESCE(@files, CONCAT(N'DISK = ''$(DIR)/', @name, N'.bak''')),
		N' WITH FORMAT, INIT, NAME = ''', @name, N''', ', @opts);
	EXEC (@sql);
	FETCH NEXT FROM c INTO @name, @db, @opts, @files;
END
CLOSE c; DEALLOCATE c;
GO
UPDATE bak_eb_enc.dbo.big SET name = CONCAT(name, N' changed') WHERE id % 10 = 0;
GO
DECLARE @major int = CAST(SERVERPROPERTY('ProductMajorVersion') AS int);
DECLARE @x nvarchar(60) = CASE WHEN @major >= 16 THEN N'COMPRESSION (ALGORITHM = MS_XPRESS)' ELSE N'COMPRESSION' END;
DECLARE @sql nvarchar(max) = CONCAT(N'BACKUP DATABASE bak_eb_enc TO DISK = ''$(DIR)/eb_enc_diff_64k.bak'' WITH FORMAT, INIT, ',
	N'DIFFERENTIAL, CHECKSUM, ', @x, N', ENCRYPTION (ALGORITHM = AES_256, SERVER CERTIFICATE = sample_enc_cert), ',
	N'BLOCKSIZE = 65536, NAME = ''eb_enc_diff_64k''');
EXEC (@sql);
GO
