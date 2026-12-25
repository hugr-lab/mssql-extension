-- Spec 101 E16: data files added to a database between its full and the log backups after it. No data backup below such a
-- log version carries a page of them: what the log laid out in them is all there is. Committed under
-- test/data/backup/added_files (SQL Server 2017's); run by default, its log versions compared with RESTORE by
-- compare_rows.sh's RECOVERY_CHAIN on every version.
--   af_full    the full the chain starts from: PRIMARY and fg_a, a file each, and fg_gone, emptied and removed after it
--   af_log1    after a second file of PRIMARY and of fg_a, small and growing; a filegroup of its own, its one file of 300
--              MB (several PFS pages) with a heap, a clustered table, one of LOB values and a partitioned one's last
--              partition; tables made, so the catalog's rows lie in the new file too
--   af_log2    after fg_gone's file is removed and another filegroup's added; rows changed, deleted and truncated in the
--              added files
--   af_log3    after a file added under the removed one's id
--   af_log4    under BULK_LOGGED: a file added and a minimally logged load into it and into the others, one of them past
--              its first PFS page's 8,088 pages: the log backup carries the loaded extents, not that later PFS page
--   af_log5    back under FULL, rows changed in what was loaded
--   af_diff    a differential, which carries the added files itself, its pass 1 in many data streams
--   af_log6    after a file added past the differential
-- Every backup compressed.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
CREATE DATABASE bak_added_files ON PRIMARY (NAME = 'af', FILENAME = '/var/opt/mssql/data/af.mdf'),
	FILEGROUP fg_a (NAME = 'af_a1', FILENAME = '/var/opt/mssql/data/af_a1.ndf', SIZE = 2MB, FILEGROWTH = 1MB),
	FILEGROUP fg_gone (NAME = 'af_gone', FILENAME = '/var/opt/mssql/data/af_gone.ndf', SIZE = 2MB)
	LOG ON (NAME = 'af_log', FILENAME = '/var/opt/mssql/data/af_log.ldf');
ALTER DATABASE bak_added_files SET RECOVERY FULL;
GO
USE bak_added_files;
GO
CREATE TABLE dbo.n (i int NOT NULL PRIMARY KEY);
INSERT INTO dbo.n SELECT TOP (4000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) FROM sys.all_objects a CROSS JOIN sys.all_objects b;
CREATE TABLE dbo.t_a (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_a;
INSERT INTO dbo.t_a SELECT i, CONCAT('full ', i, REPLICATE('a', 200)) FROM dbo.n WHERE i <= 2000;
CREATE TABLE dbo.t_gone (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_gone;
INSERT INTO dbo.t_gone SELECT i, REPLICATE('g', 300) FROM dbo.n WHERE i <= 1000;
GO
BACKUP DATABASE bak_added_files TO DISK = '$(DIR)/af_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'af_full';
GO
ALTER DATABASE bak_added_files ADD FILE (NAME = 'af_2', FILENAME = '/var/opt/mssql/data/af_2.ndf', SIZE = 64MB);
ALTER DATABASE bak_added_files ADD FILE (NAME = 'af_a2', FILENAME = '/var/opt/mssql/data/af_a2.ndf', SIZE = 1MB, FILEGROWTH = 1MB) TO FILEGROUP fg_a;
ALTER DATABASE bak_added_files ADD FILEGROUP fg_new;
ALTER DATABASE bak_added_files ADD FILE (NAME = 'af_new', FILENAME = '/var/opt/mssql/data/af_new.ndf', SIZE = 300MB) TO FILEGROUP fg_new;
GO
CREATE PARTITION FUNCTION pf_af (int) AS RANGE RIGHT FOR VALUES (1001, 2001);
CREATE PARTITION SCHEME ps_af AS PARTITION pf_af TO ([PRIMARY], fg_a, fg_new);
CREATE TABLE dbo.t_heap (id int NOT NULL, v varchar(400) NOT NULL) ON fg_new;
CREATE TABLE dbo.t_key (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_new;
CREATE TABLE dbo.t_lob (id int NOT NULL PRIMARY KEY, v varchar(max) NOT NULL) ON fg_new TEXTIMAGE_ON fg_a;
CREATE TABLE dbo.t_part (id int NOT NULL PRIMARY KEY, v varchar(200) NOT NULL) ON ps_af (id);
INSERT INTO dbo.t_heap SELECT i, CONCAT('log 1 ', i, REPLICATE('h', i % 300)) FROM dbo.n;
INSERT INTO dbo.t_key SELECT i, CONCAT('log 1 ', i, REPLICATE('k', i % 300)) FROM dbo.n;
INSERT INTO dbo.t_lob SELECT i, REPLICATE(CONVERT(varchar(max), CONCAT('lob ', i, ' ')), 1500) FROM dbo.n WHERE i <= 60;
INSERT INTO dbo.t_part SELECT i, CONCAT('log 1 ', i) FROM dbo.n WHERE i <= 3000;
INSERT INTO dbo.t_a SELECT i, CONCAT('log 1 ', i, REPLICATE('a', 300)) FROM dbo.n WHERE i > 2000;
GO
DECLARE @i int = 1, @sql nvarchar(max);
WHILE @i <= 60
BEGIN
	SET @sql = CONCAT('CREATE TABLE dbo.many_', @i, ' (id int NOT NULL PRIMARY KEY, a_column_', @i, ' varchar(50) NULL, b int NULL); INSERT INTO dbo.many_', @i, ' (id, b) VALUES (1, ', @i, ')');
	EXEC sys.sp_executesql @sql; SET @i += 1;
END;
GO
BACKUP LOG bak_added_files TO DISK = '$(DIR)/af_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'af_log1';
GO
DROP TABLE dbo.t_gone;
CHECKPOINT;
DBCC SHRINKFILE ('af_gone', EMPTYFILE) WITH NO_INFOMSGS;
ALTER DATABASE bak_added_files REMOVE FILE af_gone;
ALTER DATABASE bak_added_files REMOVE FILEGROUP fg_gone;
GO
BACKUP LOG bak_added_files TO DISK = 'NUL' WITH COPY_ONLY;
CHECKPOINT;
GO
ALTER DATABASE bak_added_files ADD FILEGROUP fg_again;
ALTER DATABASE bak_added_files ADD FILE (NAME = 'af_again', FILENAME = '/var/opt/mssql/data/af_again.ndf', SIZE = 2MB) TO FILEGROUP fg_again;
GO
CREATE TABLE dbo.t_again (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_again;
INSERT INTO dbo.t_again SELECT i, CONCAT('log 2 ', i, REPLICATE('r', 100)) FROM dbo.n WHERE i <= 700;
UPDATE dbo.t_heap SET v = CONCAT('log 2 ', id, REPLICATE('H', 350)) WHERE id % 7 = 0;	-- some forwarded
DELETE FROM dbo.t_heap WHERE id % 11 = 0;
UPDATE dbo.t_key SET v = CONCAT('log 2 ', id, REPLICATE('K', 380)) WHERE id % 5 = 0;	-- pages split
DELETE FROM dbo.t_lob WHERE id % 3 = 0;
TRUNCATE TABLE dbo.t_part;
INSERT INTO dbo.t_part SELECT i, CONCAT('log 2 ', i) FROM dbo.n WHERE i > 500;
GO
BACKUP LOG bak_added_files TO DISK = '$(DIR)/af_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'af_log2';
GO
ALTER DATABASE bak_added_files ADD FILE (NAME = 'af_a3', FILENAME = '/var/opt/mssql/data/af_a3.ndf', SIZE = 8MB) TO FILEGROUP fg_a;
GO
CREATE TABLE dbo.t_after (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_a;
INSERT INTO dbo.t_after SELECT i, CONCAT('log 3 ', i, REPLICATE('f', 200)) FROM dbo.n;
UPDATE dbo.t_a SET v = CONCAT('log 3 ', id, REPLICATE('A', 390)) WHERE id % 4 = 0;
BACKUP LOG bak_added_files TO DISK = '$(DIR)/af_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'af_log3';
GO
ALTER DATABASE bak_added_files SET RECOVERY BULK_LOGGED;
ALTER DATABASE bak_added_files ADD FILEGROUP fg_bulk;
ALTER DATABASE bak_added_files ADD FILE (NAME = 'af_bulk', FILENAME = '/var/opt/mssql/data/af_bulk.ndf', SIZE = 2MB) TO FILEGROUP fg_bulk;
GO
CREATE TABLE dbo.t_bulk (id int NOT NULL, v varchar(400) NOT NULL) ON fg_bulk;
INSERT INTO dbo.t_bulk WITH (TABLOCK) SELECT i, CONCAT('bulk ', i, REPLICATE('b', 300)) FROM dbo.n;
SELECT id, v INTO dbo.t_into ON fg_new FROM dbo.t_after;
INSERT INTO dbo.t_again SELECT i, CONCAT('log 4 ', i) FROM dbo.n WHERE i > 700;
BACKUP LOG bak_added_files TO DISK = '$(DIR)/af_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'af_log4';
GO
ALTER DATABASE bak_added_files SET RECOVERY FULL;
UPDATE dbo.t_bulk SET v = CONCAT('log 5 ', id) WHERE id % 9 = 0;
DELETE FROM dbo.t_into WHERE id % 2 = 0;
INSERT INTO dbo.t_bulk SELECT i + 4000, 'log 5' FROM dbo.n WHERE i <= 100;
BACKUP LOG bak_added_files TO DISK = '$(DIR)/af_log5.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'af_log5';
GO
UPDATE dbo.t_key SET v = CONCAT('diff ', id) WHERE id % 13 = 0;
BACKUP DATABASE bak_added_files TO DISK = '$(DIR)/af_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'af_diff';
GO
ALTER DATABASE bak_added_files ADD FILEGROUP fg_last;
ALTER DATABASE bak_added_files ADD FILE (NAME = 'af_last', FILENAME = '/var/opt/mssql/data/af_last.ndf', SIZE = 2MB) TO FILEGROUP fg_last;
GO
CREATE TABLE dbo.t_last (id int NOT NULL PRIMARY KEY, v varchar(400) NOT NULL) ON fg_last;
INSERT INTO dbo.t_last SELECT i, CONCAT('log 6 ', i) FROM dbo.n;
UPDATE dbo.t_into SET v = CONCAT('log 6 ', id) WHERE id % 9 = 0;
BACKUP LOG bak_added_files TO DISK = '$(DIR)/af_log6.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'af_log6';
-- The cases the fixture is for, or none: af_a3 under af_gone's id, t_into's pages past page 8088 of af_new.
IF (SELECT file_id FROM sys.database_files WHERE name = 'af_a3') <> 4 OR NOT EXISTS (SELECT 1 FROM
	sys.dm_db_database_page_allocations(DB_ID(), OBJECT_ID('dbo.t_into'), 0, NULL, 'LIMITED') WHERE allocated_page_page_id > 8088)
	THROW 50000, 'added_files: no file took the removed one''s id, or t_into lies before page 8088', 1;
GO
