-- Spec 101 E16: a memory-optimized filegroup added to a database between its full and the log backups after it: no
-- checkpoint below such a log version, so its tables and their rows are the log's alone. A fixture of its own beside
-- added_files: the 2017 image's server dies making a memory-optimized table on some hosts. Committed under
-- test/data/backup/added_mem (SQL Server 2022's); run by default, compared by compare_rows.sh's RECOVERY_CHAIN.
--   am_full    before the filegroup
--   am_log1    the filegroup, a table of it with values on and off its rows, rows
--   am_log2    rows changed and deleted, after a CHECKPOINT
--   am_diff    a differential, which carries the container itself
--   am_log3    rows changed after it
-- Every backup compressed.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
CREATE DATABASE bak_added_mem;
ALTER DATABASE bak_added_mem SET RECOVERY FULL;
GO
USE bak_added_mem;
GO
CREATE TABLE dbo.d (id int NOT NULL PRIMARY KEY, v varchar(50) NOT NULL);
INSERT INTO dbo.d SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'full' FROM sys.all_objects;
BACKUP DATABASE bak_added_mem TO DISK = '$(DIR)/am_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'am_full';
GO
ALTER DATABASE bak_added_mem ADD FILEGROUP fg_mem CONTAINS MEMORY_OPTIMIZED_DATA;
ALTER DATABASE bak_added_mem ADD FILE (NAME = 'am_mem', FILENAME = '/var/opt/mssql/data/am_mem') TO FILEGROUP fg_mem;
GO
CREATE TABLE dbo.m (id int NOT NULL PRIMARY KEY NONCLUSTERED, v varchar(50) NOT NULL, big varchar(max) NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
INSERT INTO dbo.m SELECT id, 'log 1', IIF(id % 10 = 0, REPLICATE(CONVERT(varchar(max), 'b'), 9000), NULL) FROM dbo.d;
UPDATE dbo.d SET v = 'log 1' WHERE id % 5 = 0;
BACKUP LOG bak_added_mem TO DISK = '$(DIR)/am_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'am_log1';
GO
UPDATE dbo.m SET v = 'log 2' WHERE id % 5 = 0;
DELETE FROM dbo.m WHERE id % 7 = 0;
CHECKPOINT;
BACKUP LOG bak_added_mem TO DISK = '$(DIR)/am_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'am_log2';
GO
BACKUP DATABASE bak_added_mem TO DISK = '$(DIR)/am_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'am_diff';
GO
INSERT INTO dbo.m VALUES (1001, 'log 3', REPLICATE(CONVERT(varchar(max), 'c'), 20000));
UPDATE dbo.m SET v = 'log 3' WHERE id % 11 = 0;
BACKUP LOG bak_added_mem TO DISK = '$(DIR)/am_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'am_log3';
GO
