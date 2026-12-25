-- Spec 101 E16 over a base that leaves a file out: the file, made read-write again and written to, then removed, and
-- another added under its id. Not run by default; SQL Server 2022's committed under test/data/backup/added_reused.
--   ar_partial  the partial backup the chain starts from: the read-only fg_out is left out
--   ar_log1     fg_out read-write, under BULK_LOGGED: rows of t_out changed, and a table minimally logged into the file, so
--               the log backup carries extents of a file the base lacks
--   ar_log2     after that file is removed
--   ar_log3     after fg_new's is added under its id (free once the log is backed up), with a minimally logged heap and a table
--   ar_whole    the whole database then, copy-only
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
CREATE DATABASE bak_added_reused ON PRIMARY (NAME = 'ar', FILENAME = '/var/opt/mssql/data/ar.mdf'),
	FILEGROUP fg_out (NAME = 'ar_out', FILENAME = '/var/opt/mssql/data/ar_out.ndf', SIZE = 4MB)
	LOG ON (NAME = 'ar_log', FILENAME = '/var/opt/mssql/data/ar_log.ldf');
ALTER DATABASE bak_added_reused SET RECOVERY FULL;
GO
USE bak_added_reused;
CREATE TABLE dbo.n (i int NOT NULL PRIMARY KEY);
INSERT INTO dbo.n SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) FROM sys.all_objects a CROSS JOIN sys.all_objects b;
CREATE TABLE dbo.t_out (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_out;
INSERT INTO dbo.t_out SELECT i, CONCAT('out ', i, REPLICATE('o', 200)) FROM dbo.n;
GO
USE master;
BACKUP DATABASE bak_added_reused TO DISK = 'NUL';
ALTER DATABASE bak_added_reused MODIFY FILEGROUP fg_out READ_ONLY;
GO
BACKUP DATABASE bak_added_reused READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/ar_partial.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'ar_partial';
ALTER DATABASE bak_added_reused MODIFY FILEGROUP fg_out READ_WRITE;
ALTER DATABASE bak_added_reused SET RECOVERY BULK_LOGGED;
GO
USE bak_added_reused;
UPDATE dbo.t_out SET v = CONCAT('log 1 ', id) WHERE id % 3 = 0;
SELECT id, v INTO dbo.t_out_bulk ON fg_out FROM dbo.t_out;
BACKUP LOG bak_added_reused TO DISK = '$(DIR)/ar_log1.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'ar_log1';
GO
DROP TABLE dbo.t_out, dbo.t_out_bulk;
CHECKPOINT;
DBCC SHRINKFILE ('ar_out', EMPTYFILE) WITH NO_INFOMSGS;
ALTER DATABASE bak_added_reused REMOVE FILE ar_out;
ALTER DATABASE bak_added_reused REMOVE FILEGROUP fg_out;
GO
BACKUP LOG bak_added_reused TO DISK = '$(DIR)/ar_log2.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'ar_log2';
CHECKPOINT;
GO
ALTER DATABASE bak_added_reused ADD FILEGROUP fg_new;
ALTER DATABASE bak_added_reused ADD FILE (NAME = 'ar_new', FILENAME = '/var/opt/mssql/data/ar_new.ndf', SIZE = 4MB) TO FILEGROUP fg_new;
GO
CREATE TABLE dbo.t_new (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_new;
INSERT INTO dbo.t_new SELECT i, CONCAT('new ', i) FROM dbo.n;
SELECT id, v INTO dbo.t_new_bulk ON fg_new FROM dbo.t_new;
BACKUP LOG bak_added_reused TO DISK = '$(DIR)/ar_log3.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'ar_log3';
BACKUP DATABASE bak_added_reused TO DISK = '$(DIR)/ar_whole.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'ar_whole';
IF NOT EXISTS (SELECT 1 FROM sys.database_files WHERE name = 'ar_new' AND file_id = 3)
	THROW 50000, 'added_reused: the added file did not take the removed one''s id', 1;
GO
