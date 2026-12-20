-- Spec 090 C4: log backups across ALTER DATABASE changes of the boot page's fields. A log backup carries no copy of
-- the boot page (1:9), and its trailer records the database's name, compatibility level and collation at its end: a
-- log version's boot page is its base's, redone through the log (MODIFY_ROW on the page's one row), and is checked
-- against that trailer. Before the redo every log version after such a change was refused. Committed under
-- test/data/backup/boot_change (SQL Server 2025's); run by default, its log versions compared with RESTORE by
-- compare_rows.sh's RECOVERY_CHAIN on every version.
--   bc_full            the full the chain starts from
--   bc_log_level       a log backup after SET COMPATIBILITY_LEVEL = 130 (the boot page's offset 314)
--   bc_log_name        after MODIFY NAME = bak_boot_renamed (offsets 52 and 308: the name and its length in bytes)
--   bc_log_collation   after COLLATE Cyrillic_General_100_CI_AS (offset 392), a table made after it whose varchar
--                      takes the new default (code page 1251); an existing column keeps its collation
--   bc_log_back        after the name and the level are set back (the level to model's, the server's default)
-- Rows change between every two log backups, so each version's rows differ from the one before it. Every backup
-- compressed.
SET NOCOUNT ON;
GO
IF DB_ID('bak_boot_renamed') IS NOT NULL
BEGIN
	ALTER DATABASE bak_boot_renamed SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
	DROP DATABASE bak_boot_renamed;
END;
IF DB_ID('bak_boot_change') IS NOT NULL
BEGIN
	ALTER DATABASE bak_boot_change SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
	DROP DATABASE bak_boot_change;
END;
GO
CREATE DATABASE bak_boot_change COLLATE SQL_Latin1_General_CP1_CI_AS;
ALTER DATABASE bak_boot_change SET RECOVERY FULL;
GO
USE bak_boot_change;
GO
CREATE TABLE dbo.t (id int NOT NULL PRIMARY KEY, v varchar(60) NOT NULL, n nvarchar(60) NULL);
GO
WITH n AS (SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t SELECT i, CONCAT('row ', i), NULL FROM n;
GO
BACKUP DATABASE bak_boot_change TO DISK = '$(DIR)/bc_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'bc_full';
GO
USE master;
GO
ALTER DATABASE bak_boot_change SET COMPATIBILITY_LEVEL = 130;
GO
USE bak_boot_change;
GO
UPDATE dbo.t SET v = CONCAT(v, ' level') WHERE id % 5 = 0;
GO
BACKUP LOG bak_boot_change TO DISK = '$(DIR)/bc_log_level.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'bc_log_level';
GO
USE master;
GO
ALTER DATABASE bak_boot_change SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
ALTER DATABASE bak_boot_change MODIFY NAME = bak_boot_renamed;
GO
ALTER DATABASE bak_boot_renamed SET MULTI_USER;
GO
USE bak_boot_renamed;
GO
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t SELECT 500 + i, CONCAT('renamed ', i), NULL FROM n;
DELETE FROM dbo.t WHERE id % 7 = 0;
GO
BACKUP LOG bak_boot_renamed TO DISK = '$(DIR)/bc_log_name.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'bc_log_name';
GO
USE master;
GO
ALTER DATABASE bak_boot_renamed SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
ALTER DATABASE bak_boot_renamed COLLATE Cyrillic_General_100_CI_AS;
GO
ALTER DATABASE bak_boot_renamed SET MULTI_USER;
GO
USE bak_boot_renamed;
GO
-- Its varchar column takes the database's new collation: Cyrillic letters (NCHAR, no non-ASCII byte in this script)
-- stored in code page 1251.
CREATE TABLE dbo.t_after (id int NOT NULL PRIMARY KEY, v varchar(60) NOT NULL);
GO
WITH n AS (SELECT TOP (200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_after SELECT i, CONCAT(NCHAR(1040 + i % 32), NCHAR(1072 + (i * 7) % 32), N' ', i) FROM n;
UPDATE dbo.t SET n = CONCAT(NCHAR(1046), N' ', id) WHERE id % 3 = 0;
GO
BACKUP LOG bak_boot_renamed TO DISK = '$(DIR)/bc_log_collation.trn'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'bc_log_collation';
GO
USE master;
GO
ALTER DATABASE bak_boot_renamed SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
ALTER DATABASE bak_boot_renamed MODIFY NAME = bak_boot_change;
GO
ALTER DATABASE bak_boot_change SET MULTI_USER;
GO
DECLARE @level nvarchar(200) = N'ALTER DATABASE bak_boot_change SET COMPATIBILITY_LEVEL = ' +
	(SELECT CAST(compatibility_level AS nvarchar(10)) FROM sys.databases WHERE name = 'model');
EXEC (@level);
GO
USE bak_boot_change;
GO
UPDATE dbo.t_after SET v = CONCAT(v, ' back') WHERE id % 4 = 0;
DELETE FROM dbo.t WHERE id > 550;
GO
BACKUP LOG bak_boot_change TO DISK = '$(DIR)/bc_log_back.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'bc_log_back';
GO
USE master;
GO
