-- Spec 101 E15: file and filegroup backups at different times, brought to one point by the logs:
--   fl_full     the whole database: starts the log chain
--   fl_log_1
--   fl_a        FILEGROUP fg_a (two files), before the primary file's
--   fl_log_2
-- then, file_logs_backup.sql, under file_logs_open.sql's transaction and with changes between every two:
--   fl_main     FILE fl, the primary one
--   fl_b        FILEGROUP fg_b
--   fl_log_3    fl_a, fl_main and fl_b brought to its end; fl_whole_3 (copy-only) the same state whole
--   fl_a_diff   FILEGROUP fg_a, a differential over fl_a
--   fl_log_4    fl_whole_4 (the transaction rolled back)
--   fl_a_2      FILEGROUP fg_a again: every other file's backup is before it
--   fl_log_5    fl_whole_5
-- Synthetic rows only (spec 085 T4). Written for every version (no GENERATE_SERIES).
SET NOCOUNT ON;
GO
IF DB_ID('bak_filelogs') IS NOT NULL DROP DATABASE bak_filelogs;
GO
CREATE DATABASE bak_filelogs ON PRIMARY (NAME = 'fl', FILENAME = '/var/opt/mssql/data/bak_filelogs.mdf'),
	FILEGROUP fg_a (NAME = 'fl_a1', FILENAME = '/var/opt/mssql/data/bak_filelogs_a1.ndf', SIZE = 2MB),
		(NAME = 'fl_a2', FILENAME = '/var/opt/mssql/data/bak_filelogs_a2.ndf', SIZE = 2MB),
	FILEGROUP fg_b (NAME = 'fl_b1', FILENAME = '/var/opt/mssql/data/bak_filelogs_b1.ndf', SIZE = 2MB)
	LOG ON (NAME = 'fl_log', FILENAME = '/var/opt/mssql/data/bak_filelogs_log.ldf');
ALTER DATABASE bak_filelogs SET RECOVERY FULL;
GO
USE bak_filelogs;
GO
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (1000, 2000);
CREATE PARTITION SCHEME ps AS PARTITION pf TO ([PRIMARY], fg_a, fg_b);
CREATE TABLE dbo.t_main (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON [PRIMARY];
CREATE TABLE dbo.t_a (id int NOT NULL PRIMARY KEY, v varchar(max) NOT NULL) ON fg_a TEXTIMAGE_ON fg_a;
CREATE TABLE dbo.t_b (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_b;
CREATE TABLE dbo.t_heap (id int NOT NULL, v char(900) NOT NULL) ON fg_a;
CREATE TABLE dbo.t_part (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON ps (id);
CREATE TABLE dbo.t_moved (id int NOT NULL, v varchar(100) NOT NULL, CONSTRAINT pk_moved PRIMARY KEY (id) ON fg_a) ON fg_a;
CREATE TABLE dbo.t_dropped (id int NOT NULL, v varchar(100) NOT NULL) ON fg_a;
CREATE TABLE dbo.opened (i int NOT NULL);
CREATE TABLE dbo.told (i int NOT NULL);
CREATE TABLE dbo.n (i int NOT NULL PRIMARY KEY);
GO
INSERT INTO dbo.n SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) FROM sys.all_objects a CROSS JOIN sys.all_objects b;
INSERT INTO dbo.t_main SELECT i, 'main' FROM dbo.n;
INSERT INTO dbo.t_a SELECT i, CASE WHEN i % 500 = 0 THEN REPLICATE(CAST('a' AS varchar(max)), 20000 + i)
	ELSE CONCAT('a ', i) END FROM dbo.n;
INSERT INTO dbo.t_b SELECT i, CONCAT('b ', i) FROM dbo.n;
INSERT INTO dbo.t_heap SELECT i, 'heap' FROM dbo.n;
INSERT INTO dbo.t_part SELECT i, CONCAT('part ', i) FROM dbo.n;
INSERT INTO dbo.t_moved SELECT i, CONCAT('moved ', i) FROM dbo.n;
INSERT INTO dbo.t_dropped SELECT i, CONCAT('dropped ', i) FROM dbo.n;
GO
-- Step @s: rows changed, deleted and inserted in every table, the heap grown by @grow rows. Rows of id % 100 = 99 are
-- file_logs_open.sql's, whose locks it passes by.
CREATE PROCEDURE dbo.step @s int, @grow int AS
BEGIN
	SET NOCOUNT ON;
	UPDATE dbo.t_main WITH (ROWLOCK, READPAST) SET v = CONCAT('step ', @s) WHERE id % 100 = @s;
	UPDATE dbo.t_a WITH (ROWLOCK, READPAST) SET v = CASE WHEN id % 500 = 0 THEN REPLICATE(CAST('s' AS varchar(max)), 9000 + id + @s)
		ELSE CONCAT('step ', @s) END WHERE id % 100 = @s OR id = 500 * @s;
	UPDATE dbo.t_b WITH (ROWLOCK, READPAST) SET v = CONCAT('step ', @s) WHERE id % 100 = @s;
	UPDATE dbo.t_part WITH (ROWLOCK, READPAST) SET v = CONCAT('step ', @s) WHERE id % 100 = @s;
	UPDATE dbo.t_moved WITH (ROWLOCK, READPAST) SET v = CONCAT('step ', @s) WHERE id % 100 = @s;
	DELETE FROM dbo.t_a WITH (ROWLOCK, READPAST) WHERE id % 1000 = 50 + @s;
	DELETE FROM dbo.t_part WITH (ROWLOCK, READPAST) WHERE id % 1000 = 50 + @s;
	DELETE FROM dbo.t_heap WITH (ROWLOCK, READPAST) WHERE id BETWEEN 100 * @s AND 100 * @s + 60;
	INSERT INTO dbo.t_heap SELECT 10000 * @s + i, CONCAT('step ', @s) FROM dbo.n WHERE i <= @grow;
	INSERT INTO dbo.t_b SELECT 10000 * @s + i, CONCAT('step ', @s) FROM dbo.n WHERE i <= 200;
END;
GO
BACKUP DATABASE bak_filelogs TO DISK = '$(DIR)/fl_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_full';
EXEC dbo.step 1, 600;
BACKUP LOG bak_filelogs TO DISK = '$(DIR)/fl_log_1.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_log_1';
EXEC dbo.step 2, 200;
GO
BACKUP DATABASE bak_filelogs FILEGROUP = 'fg_a' TO DISK = '$(DIR)/fl_a.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_a';
EXEC dbo.step 3, 300;
DROP TABLE dbo.t_dropped;
BACKUP LOG bak_filelogs TO DISK = '$(DIR)/fl_log_2.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_log_2';
GO
EXEC dbo.step 4, 100;
GO

-- A PRIMARY filegroup of two files, each backed up by itself while tables are created and one dropped: the catalog's rows
-- are in copies of two times, those a page split moved between in both.
CREATE DATABASE bak_fileparts ON PRIMARY (NAME = 'p1', FILENAME = '/var/opt/mssql/data/fl_parts_p1.mdf'), (NAME = 'p2', FILENAME = '/var/opt/mssql/data/fl_parts_p2.ndf', SIZE = 256MB) LOG ON (NAME = 'pl', FILENAME = '/var/opt/mssql/data/fl_parts_pl.ldf');
ALTER DATABASE bak_fileparts SET RECOVERY FULL;
GO
USE bak_fileparts;
GO
CREATE TABLE dbo.t_p (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL);
INSERT INTO dbo.t_p SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'p' FROM sys.all_objects a CROSS JOIN sys.all_objects b;
GO
CREATE PROCEDURE dbo.many @from int, @to int AS
BEGIN
	DECLARE @i int = @from, @sql nvarchar(max);
	WHILE @i <= @to
	BEGIN
		SET @sql = CONCAT('CREATE TABLE dbo.many_', @i, ' (id int NOT NULL PRIMARY KEY, a_column_', @i, ' varchar(50) NULL, b int NULL, c datetime2 NULL); INSERT INTO dbo.many_', @i, ' (id, b) VALUES (1, ', @i, ')');
		EXEC sys.sp_executesql @sql; SET @i += 1;
	END;
END;
GO
EXEC dbo.many 1, 150;
BACKUP DATABASE bak_fileparts TO DISK = 'NUL' WITH COMPRESSION;
BACKUP DATABASE bak_fileparts FILE = 'p1' TO DISK = '$(DIR)/fl_p_1.bak' WITH FORMAT, INIT, COMPRESSION;
-- Columns for tables that are there, so the catalog's full pages split, into the larger file for the most part.
DECLARE @i int = 1, @sql nvarchar(max);
WHILE @i <= 150
BEGIN
	SET @sql = CONCAT('ALTER TABLE dbo.many_', @i, ' ADD d1_', @i, ' int NULL, d2_', @i, ' int NULL, d3_', @i, ' int NULL, d4_', @i, ' int NULL');
	EXEC sys.sp_executesql @sql; SET @i += 1;
END;
EXEC dbo.many 151, 300; DROP TABLE dbo.many_7; UPDATE dbo.t_p SET v = 'two' WHERE id % 10 = 2;
GO
BACKUP DATABASE bak_fileparts FILE = 'p2' TO DISK = '$(DIR)/fl_p_2.bak' WITH FORMAT, INIT, COMPRESSION;
EXEC dbo.many 301, 400; UPDATE dbo.t_p SET v = 'three' WHERE id % 10 = 3;
EXEC dbo.many 401, 420;
BACKUP LOG bak_fileparts TO DISK = '$(DIR)/fl_p_log.trn' WITH FORMAT, INIT, COMPRESSION;
BACKUP DATABASE bak_fileparts TO DISK = '$(DIR)/fl_p_whole.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY;
GO

-- Files added between the files' backups: the path starts with a log backup that lists neither.
--   fl_n_a       FILEGROUP fg_a
--   fl_n_log_1
-- then PRIMARY and fg_a each get a second file, tables created and altered, so the catalog goes on in PRIMARY's
--   fl_n_1, fl_n_2   FILE n1, n2
--   fl_n_a_diff  FILEGROUP fg_a, a differential over fl_n_a: its new file whole
--   fl_n_log_2   fl_n_whole (copy-only) the same state whole
CREATE DATABASE bak_filenew ON PRIMARY (NAME = 'n1', FILENAME = '/var/opt/mssql/data/fl_new_n1.mdf'),
	FILEGROUP fg_a (NAME = 'na1', FILENAME = '/var/opt/mssql/data/fl_new_a1.ndf', SIZE = 2MB)
	LOG ON (NAME = 'nl', FILENAME = '/var/opt/mssql/data/fl_new_nl.ldf');
ALTER DATABASE bak_filenew SET RECOVERY FULL;
GO
USE bak_filenew;
GO
CREATE TABLE dbo.t_a (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_a;
INSERT INTO dbo.t_a SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'a' FROM sys.all_objects a CROSS JOIN sys.all_objects b;
GO
CREATE PROCEDURE dbo.many @from int, @to int AS
BEGIN
	DECLARE @i int = @from, @sql nvarchar(max);
	WHILE @i <= @to
	BEGIN
		SET @sql = CONCAT('CREATE TABLE dbo.many_', @i, ' (id int NOT NULL PRIMARY KEY, a_column_', @i, ' varchar(50) NULL, b int NULL, c datetime2 NULL); INSERT INTO dbo.many_', @i, ' (id, b) VALUES (1, ', @i, ')');
		EXEC sys.sp_executesql @sql; SET @i += 1;
	END;
END;
GO
EXEC dbo.many 1, 100;
BACKUP DATABASE bak_filenew TO DISK = 'NUL' WITH COMPRESSION;
BACKUP DATABASE bak_filenew FILEGROUP = 'fg_a' TO DISK = '$(DIR)/fl_n_a.bak' WITH FORMAT, INIT, COMPRESSION;
UPDATE dbo.t_a SET v = 'one' WHERE id % 10 = 1;
BACKUP LOG bak_filenew TO DISK = '$(DIR)/fl_n_log_1.trn' WITH FORMAT, INIT, COMPRESSION;
ALTER DATABASE bak_filenew ADD FILE (NAME = 'n2', FILENAME = '/var/opt/mssql/data/fl_new_n2.ndf', SIZE = 256MB) TO FILEGROUP [PRIMARY];
ALTER DATABASE bak_filenew ADD FILE (NAME = 'na2', FILENAME = '/var/opt/mssql/data/fl_new_a2.ndf', SIZE = 64MB) TO FILEGROUP fg_a;
GO
EXEC dbo.many 101, 250;
DECLARE @i int = 1, @sql nvarchar(max);
WHILE @i <= 100
BEGIN
	SET @sql = CONCAT('ALTER TABLE dbo.many_', @i, ' ADD d1_', @i, ' int NULL, d2_', @i, ' int NULL, d3_', @i, ' int NULL, d4_', @i, ' int NULL');
	EXEC sys.sp_executesql @sql; SET @i += 1;
END;
CREATE TABLE dbo.t_new (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_a;
INSERT INTO dbo.t_new SELECT id, CONCAT('new ', id) FROM dbo.t_a;
BACKUP DATABASE bak_filenew FILE = 'n1' TO DISK = '$(DIR)/fl_n_1.bak' WITH FORMAT, INIT, COMPRESSION;
UPDATE dbo.t_a SET v = 'two' WHERE id % 10 = 2; UPDATE dbo.t_new SET v = 'two' WHERE id % 10 = 2;
BACKUP DATABASE bak_filenew FILE = 'n2' TO DISK = '$(DIR)/fl_n_2.bak' WITH FORMAT, INIT, COMPRESSION;
BACKUP DATABASE bak_filenew FILEGROUP = 'fg_a' TO DISK = '$(DIR)/fl_n_a_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL;
UPDATE dbo.t_a SET v = 'three' WHERE id % 10 = 3; UPDATE dbo.t_new SET v = 'three' WHERE id % 10 = 3;
EXEC dbo.many 251, 255;
BACKUP LOG bak_filenew TO DISK = '$(DIR)/fl_n_log_2.trn' WITH FORMAT, INIT, COMPRESSION;
BACKUP DATABASE bak_filenew TO DISK = '$(DIR)/fl_n_whole.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY;
GO
