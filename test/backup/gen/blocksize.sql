-- Containers in the backup's blocks (BLOCKSIZE; a BACKUP TO URL writes 64 KB ones): a small database's backups at
-- 4, 16 and 64 KB, committed under test/data/backup/blocksize (SQL Server 2025). backup_options.sql is the
-- oracle lane's wider matrix of the same and the other options.
--   bs_full_4k      the full, compressed (MS_XPRESS), in 4 KB blocks: the differential's base
--   bs_full_16k     a copy-only full at BLOCKSIZE = 16384
--   bs_full_64k     a copy-only full at BLOCKSIZE = 65536
--   bs_zstd_64k     the same under ZSTD
--   bs_stripe_64k   two families at BLOCKSIZE = 65536
--   bs_diff_64k     a differential at BLOCKSIZE = 65536 over bs_full_4k, after changes
--   bs_log_64k      a log backup at BLOCKSIZE = 65536
SET NOCOUNT ON;
GO
IF DB_ID('bak_blocksize') IS NOT NULL DROP DATABASE bak_blocksize;
GO
CREATE DATABASE bak_blocksize;
ALTER DATABASE bak_blocksize SET RECOVERY FULL;
GO
USE bak_blocksize;
GO
CREATE TABLE dbo.heap (id int NOT NULL, v varchar(100) NOT NULL);
CREATE TABLE dbo.keyed (id int NOT NULL PRIMARY KEY, v nvarchar(60) NOT NULL, d datetime2 NOT NULL);
CREATE TABLE dbo.lobs (id int NOT NULL PRIMARY KEY, b varchar(max) NOT NULL);
GO
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.heap SELECT i, REPLICATE(CONCAT('h', i % 97), 5) FROM n;
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.keyed SELECT i, CONCAT(N'k ', i, N' ÄÖ €'), DATEADD(second, i, '2026-01-01') FROM n;
INSERT INTO dbo.lobs SELECT TOP (20) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)),
	REPLICATE(CONVERT(varchar(max), 'lob-'), 3000) FROM sys.all_objects;
GO
BACKUP DATABASE bak_blocksize TO DISK = '$(DIR)/bs_full_4k.bak'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION (ALGORITHM = MS_XPRESS), BLOCKSIZE = 4096, NAME = 'bs_full_4k';
BACKUP DATABASE bak_blocksize TO DISK = '$(DIR)/bs_full_16k.bak'
	WITH FORMAT, INIT, COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = MS_XPRESS), BLOCKSIZE = 16384, NAME = 'bs_full_16k';
BACKUP DATABASE bak_blocksize TO DISK = '$(DIR)/bs_full_64k.bak'
	WITH FORMAT, INIT, COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = MS_XPRESS), BLOCKSIZE = 65536, NAME = 'bs_full_64k';
BACKUP DATABASE bak_blocksize TO DISK = '$(DIR)/bs_zstd_64k.bak'
	WITH FORMAT, INIT, COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = ZSTD), BLOCKSIZE = 65536, NAME = 'bs_zstd_64k';
BACKUP DATABASE bak_blocksize TO DISK = '$(DIR)/bs_stripe_64k_1.bak', DISK = '$(DIR)/bs_stripe_64k_2.bak'
	WITH FORMAT, INIT, COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = MS_XPRESS), BLOCKSIZE = 65536, NAME = 'bs_stripe_64k';
GO
UPDATE dbo.keyed SET v = CONCAT(v, N' changed') WHERE id % 10 = 0;
INSERT INTO dbo.heap SELECT id + 100000, v FROM dbo.heap WHERE id <= 500;
GO
BACKUP DATABASE bak_blocksize TO DISK = '$(DIR)/bs_diff_64k.bak'
	WITH FORMAT, INIT, DIFFERENTIAL, CHECKSUM, COMPRESSION (ALGORITHM = MS_XPRESS), BLOCKSIZE = 65536, NAME = 'bs_diff_64k';
BACKUP LOG bak_blocksize TO DISK = '$(DIR)/bs_log_64k.trn'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION (ALGORITHM = MS_XPRESS), BLOCKSIZE = 65536, NAME = 'bs_log_64k';
GO
