-- Spec 101 part 1 (E1): files holding several backup sets, appended with NOINIT. Each set is read by its position
-- (RESTORE's FILE = n); its golden HEADERONLY / FILELISTONLY are taken WITH FILE = n (generate.sh's positions.txt).
-- Committed under test/data/backup/sets (SQL Server 2025's); run by default, so the oracle lane checks every version.
--   sets_plain.bak    plain media: 1 the full, 2 a differential, 3 a log backup, 4 another database's full
--   sets_comp.bak     compressed media (an MSSQLBAK container of three set bodies): 1 the full, 2 a differential,
--                     3 a log backup
--   sets_stripe_1/2   two families, compressed: 1 the full, 2 a differential
--   sets_zstd.bak     (2025 only) ZSTD: 1 the full, 2 a differential
-- SQL Server refuses to append a compressed set to plain media or the reverse (3098), and any set to an encrypted
-- media set (3095): a file's sets share their form, so these are every form a file of several sets takes.
SET NOCOUNT ON;
GO
IF DB_ID('bak_sets') IS NOT NULL DROP DATABASE bak_sets;
IF DB_ID('bak_sets_other') IS NOT NULL DROP DATABASE bak_sets_other;
GO
CREATE DATABASE bak_sets;
ALTER DATABASE bak_sets SET RECOVERY FULL;
CREATE DATABASE bak_sets_other;
GO
USE bak_sets;
GO
CREATE TABLE dbo.keyed (id int NOT NULL PRIMARY KEY, v nvarchar(60) NOT NULL, d datetime2 NOT NULL);
CREATE TABLE dbo.heap (id int NOT NULL, v varchar(100) NOT NULL);
GO
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.keyed SELECT i, CONCAT(N'k ', i, N' ÄÖ €'), DATEADD(second, i, '2026-01-01') FROM n;
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.heap SELECT i, REPLICATE(CONCAT('h', i % 97), 5) FROM n;
GO
USE bak_sets_other;
GO
CREATE TABLE dbo.other (id int NOT NULL PRIMARY KEY, v varchar(40) NOT NULL);
INSERT INTO dbo.other SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'other' FROM sys.all_objects;
GO
USE bak_sets;
GO
-- Plain media.
BACKUP DATABASE bak_sets TO DISK = '$(DIR)/sets_plain.bak' WITH FORMAT, INIT, CHECKSUM, NAME = 'sets_plain_1';
GO
UPDATE dbo.keyed SET v = CONCAT(v, N' p2') WHERE id % 10 = 0;
INSERT INTO dbo.heap SELECT id + 100000, v FROM dbo.heap WHERE id <= 300;
GO
BACKUP DATABASE bak_sets TO DISK = '$(DIR)/sets_plain.bak' WITH NOINIT, DIFFERENTIAL, CHECKSUM, NAME = 'sets_plain_2';
GO
DELETE FROM dbo.keyed WHERE id % 7 = 0;
GO
BACKUP LOG bak_sets TO DISK = '$(DIR)/sets_plain.bak' WITH NOINIT, CHECKSUM, NAME = 'sets_plain_3';
GO
BACKUP DATABASE bak_sets_other TO DISK = '$(DIR)/sets_plain.bak' WITH NOINIT, CHECKSUM, NAME = 'sets_plain_4';
GO
-- Compressed media.
BACKUP DATABASE bak_sets TO DISK = '$(DIR)/sets_comp.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'sets_comp_1';
GO
UPDATE dbo.keyed SET v = CONCAT(v, N' c2') WHERE id % 11 = 0;
INSERT INTO dbo.heap SELECT id + 200000, v FROM dbo.heap WHERE id <= 200;
GO
BACKUP DATABASE bak_sets TO DISK = '$(DIR)/sets_comp.bak'
	WITH NOINIT, DIFFERENTIAL, CHECKSUM, COMPRESSION, NAME = 'sets_comp_2';
GO
DELETE FROM dbo.heap WHERE id % 13 = 0;
GO
BACKUP LOG bak_sets TO DISK = '$(DIR)/sets_comp.bak' WITH NOINIT, CHECKSUM, COMPRESSION, NAME = 'sets_comp_3';
GO
-- Two families.
BACKUP DATABASE bak_sets TO DISK = '$(DIR)/sets_stripe_1.bak', DISK = '$(DIR)/sets_stripe_2.bak'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'sets_stripe_1';
GO
UPDATE dbo.keyed SET v = CONCAT(v, N' s2') WHERE id % 13 = 0;
GO
BACKUP DATABASE bak_sets TO DISK = '$(DIR)/sets_stripe_1.bak', DISK = '$(DIR)/sets_stripe_2.bak'
	WITH NOINIT, DIFFERENTIAL, CHECKSUM, COMPRESSION, NAME = 'sets_stripe_2';
GO
-- ZSTD, a 2025 algorithm: the statement compiled only there.
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 17
BEGIN
	EXEC (N'BACKUP DATABASE bak_sets TO DISK = ''$(DIR)/sets_zstd.bak''
		WITH FORMAT, INIT, CHECKSUM, COMPRESSION (ALGORITHM = ZSTD), NAME = ''sets_zstd_1''');
	UPDATE dbo.keyed SET v = CONCAT(v, N' z2') WHERE id % 17 = 0;
	EXEC (N'BACKUP DATABASE bak_sets TO DISK = ''$(DIR)/sets_zstd.bak''
		WITH NOINIT, DIFFERENTIAL, CHECKSUM, COMPRESSION (ALGORITHM = ZSTD), NAME = ''sets_zstd_2''');
END
GO
