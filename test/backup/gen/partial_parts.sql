-- Spec 101 E12: a database put together from its parts -- partial backups whose read-only filegroup fg_old another
-- backup supplies, made read-only twice:
--   pp_full       the whole database, fg_old still read-write
--   pp_diff       the whole database's differential, fg_old read-only since r1, changed after pp_full: supplies r1
--   pp_partial_1  a partial backup, fg_old left out at r1; pp_whole_1 (copy-only) the same state whole
-- fg_old made read-write, changed and made read-only again (r2):
--   pp_old_1, _2  FILEGROUP fg_old striped over two files: supplies r2
--   pp_partial_2  a partial backup, fg_old left out at r2; pp_whole_2 (copy-only) the same state whole
--   pp_log        every change since pp_full, a transaction more; pp_whole_3 (copy-only) the state at its end, whole
--   pp_old_own    FILEGROUP fg_old again, not copy-only; pp_diff_own the database's differential after it: its changes
--                 to fg_old are since pp_old_own, those to the rest since pp_full, so it supplies no r2 over pp_full
-- Synthetic rows only (spec 085 T4). Written for every version (no GENERATE_SERIES).
SET NOCOUNT ON;
GO
IF DB_ID('bak_parts') IS NOT NULL DROP DATABASE bak_parts;
GO
CREATE DATABASE bak_parts ON PRIMARY (NAME = 'pp', FILENAME = '/var/opt/mssql/data/bak_parts.mdf'),
	FILEGROUP fg_old (NAME = 'pp_old1', FILENAME = '/var/opt/mssql/data/bak_parts_old1.ndf', SIZE = 2MB),
		(NAME = 'pp_old2', FILENAME = '/var/opt/mssql/data/bak_parts_old2.ndf', SIZE = 2MB)
	LOG ON (NAME = 'pp_log', FILENAME = '/var/opt/mssql/data/bak_parts_log.ldf');
ALTER DATABASE bak_parts SET RECOVERY FULL;
GO
USE bak_parts;
GO
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (1500);
CREATE PARTITION SCHEME ps AS PARTITION pf TO (fg_old, [PRIMARY]);
CREATE TABLE dbo.t_new (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON [PRIMARY];
CREATE TABLE dbo.t_old (id int NOT NULL PRIMARY KEY, v varchar(max) NOT NULL) ON fg_old TEXTIMAGE_ON fg_old;
CREATE TABLE dbo.t_part (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON ps (id);
GO
INSERT INTO dbo.t_new SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'new'
	FROM sys.all_objects a CROSS JOIN sys.all_objects b;
INSERT INTO dbo.t_old SELECT id, CASE WHEN id % 500 = 0 THEN REPLICATE(CAST('o' AS varchar(max)), 20000 + id) ELSE CONCAT('old ', id) END
	FROM dbo.t_new;
INSERT INTO dbo.t_part SELECT id, CONCAT('part ', id) FROM dbo.t_new;
GO
BACKUP DATABASE bak_parts TO DISK = '$(DIR)/pp_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'pp_full';
GO
UPDATE dbo.t_old SET v = CONCAT('first ', id) WHERE id % 100 = 1;
UPDATE dbo.t_part SET v = CONCAT('first ', id) WHERE id % 100 = 1;
UPDATE dbo.t_new SET v = 'first' WHERE id % 100 = 1;
GO
USE master;
GO
ALTER DATABASE bak_parts MODIFY FILEGROUP fg_old READ_ONLY;
GO
BACKUP DATABASE bak_parts TO DISK = '$(DIR)/pp_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'pp_diff';
UPDATE bak_parts.dbo.t_new SET v = 'partial 1' WHERE id % 100 = 2;
BACKUP DATABASE bak_parts READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pp_partial_1.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pp_partial_1';
BACKUP DATABASE bak_parts TO DISK = '$(DIR)/pp_whole_1.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pp_whole_1';
GO
ALTER DATABASE bak_parts MODIFY FILEGROUP fg_old READ_WRITE;
GO
UPDATE bak_parts.dbo.t_old SET v = CONCAT('second ', id) WHERE id % 100 = 3;
DELETE FROM bak_parts.dbo.t_old WHERE id = 1000;
UPDATE bak_parts.dbo.t_part SET v = CONCAT('second ', id) WHERE id % 100 = 3;
GO
ALTER DATABASE bak_parts MODIFY FILEGROUP fg_old READ_ONLY;
GO
BACKUP DATABASE bak_parts FILEGROUP = 'fg_old' TO DISK = '$(DIR)/pp_old_1.bak', DISK = '$(DIR)/pp_old_2.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pp_old';
UPDATE bak_parts.dbo.t_new SET v = 'partial 2' WHERE id % 100 = 4;
BACKUP DATABASE bak_parts READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pp_partial_2.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pp_partial_2';
BACKUP DATABASE bak_parts TO DISK = '$(DIR)/pp_whole_2.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pp_whole_2';
UPDATE bak_parts.dbo.t_new SET v = 'log' WHERE id % 100 = 5;
UPDATE bak_parts.dbo.t_part SET v = 'log' WHERE id % 100 = 5 AND id >= 1500;
BACKUP LOG bak_parts TO DISK = '$(DIR)/pp_log.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'pp_log';
BACKUP DATABASE bak_parts TO DISK = '$(DIR)/pp_whole_3.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pp_whole_3';
-- A filegroup backup that is not copy-only is its files' differential base from then on.
BACKUP DATABASE bak_parts FILEGROUP = 'fg_old' TO DISK = '$(DIR)/pp_old_own.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'pp_old_own';
BACKUP DATABASE bak_parts TO DISK = '$(DIR)/pp_diff_own.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'pp_diff_own';
GO
