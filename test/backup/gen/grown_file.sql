-- A data file of the full that grows past its first PFS page's 8,088 pages (63 MB) in the log only: no backup before the
-- differential has its page 8088. Every version compared with RESTORE by compare_rows.sh's RECOVERY_CHAIN;
-- committed under test/data/backup/grown_file (SQL Server 2017's).
--   gf_full    fg_g's one file of 2 MB
--   gf_log1    grown, filled past page 8088, a table made and changed there
--   gf_log2    under BULK_LOGGED: a minimally logged load past page 8088, whose extents the log backup carries, not the PFS
--   gf_log3    back under FULL, its rows changed
--   gf_log4    and removed in part, a table of one-page rowsets made there
--   gf_diff    a differential, which carries the file's PFS pages itself
--   gf_log5    rows changed after it
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
CREATE DATABASE bak_grown_file ON PRIMARY (NAME = 'gf', FILENAME = '/var/opt/mssql/data/gf.mdf'),
	FILEGROUP fg_g (NAME = 'gf_g', FILENAME = '/var/opt/mssql/data/gf_g.ndf', SIZE = 2MB, FILEGROWTH = 16MB)
	LOG ON (NAME = 'gf_log', FILENAME = '/var/opt/mssql/data/gf_log.ldf', SIZE = 128MB);
ALTER DATABASE bak_grown_file SET RECOVERY FULL;
GO
USE bak_grown_file;
GO
CREATE TABLE dbo.n (i int NOT NULL PRIMARY KEY);
INSERT INTO dbo.n SELECT TOP (4000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) FROM sys.all_objects a CROSS JOIN sys.all_objects b;
CREATE TABLE dbo.t_old (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_g;
INSERT INTO dbo.t_old SELECT i, CONCAT('full ', i) FROM dbo.n WHERE i <= 1000;
BACKUP DATABASE bak_grown_file TO DISK = '$(DIR)/gf_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'gf_full';
GO
CREATE TABLE dbo.t_fill (id int NOT NULL, v char(8000) NOT NULL) ON fg_g;
INSERT INTO dbo.t_fill SELECT TOP (8100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'f' FROM dbo.n a CROSS JOIN dbo.n b;
CREATE TABLE dbo.t_logged (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_g;
INSERT INTO dbo.t_logged SELECT i, CONCAT('log 1 ', i, REPLICATE('l', i % 200)) FROM dbo.n;
UPDATE dbo.t_logged SET v = CONCAT('log 1 again ', id) WHERE id % 5 = 0;
BACKUP LOG bak_grown_file TO DISK = '$(DIR)/gf_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'gf_log1';
GO
ALTER DATABASE bak_grown_file SET RECOVERY BULK_LOGGED;
SELECT id, v INTO dbo.t_into ON fg_g FROM dbo.t_logged;
SELECT id, v INTO dbo.t_still ON fg_g FROM dbo.t_logged;
UPDATE dbo.t_logged SET v = CONCAT('log 2 ', id) WHERE id % 7 = 0;
BACKUP LOG bak_grown_file TO DISK = '$(DIR)/gf_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'gf_log2';
GO
ALTER DATABASE bak_grown_file SET RECOVERY FULL;
UPDATE dbo.t_into SET v = CONCAT('log 3 ', id, REPLICATE('i', 300)) WHERE id % 9 = 0;	-- some forwarded
DELETE FROM dbo.t_into WHERE id % 4 = 0;
BACKUP LOG bak_grown_file TO DISK = '$(DIR)/gf_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'gf_log3';
GO
DELETE FROM dbo.t_into WITH (TABLOCK) WHERE id > 3000;
CREATE TABLE dbo.t_small (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_g;
INSERT INTO dbo.t_small VALUES (1, 'log 4');
BACKUP LOG bak_grown_file TO DISK = '$(DIR)/gf_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'gf_log4';
GO
BACKUP DATABASE bak_grown_file TO DISK = '$(DIR)/gf_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'gf_diff';
GO
UPDATE dbo.t_into SET v = CONCAT('log 5 ', id) WHERE id % 3 = 0;
BACKUP LOG bak_grown_file TO DISK = '$(DIR)/gf_log5.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'gf_log5';
-- The case the fixture is for, or none.
IF NOT EXISTS (SELECT 1 FROM sys.dm_db_database_page_allocations(DB_ID(), OBJECT_ID('dbo.t_into'), 0, NULL, 'LIMITED')
	WHERE allocated_page_page_id > 8088)
	THROW 50000, 'grown_file: t_into lies before page 8088', 1;
GO
