-- Spec 101 E13: a differential whose files have different bases. A file or filegroup backup that is not copy-only is its
-- files' differential base from then on:
--   fd_full     the whole database, every file's base at first
--   fd_a_base   FILEGROUP fg_a (two files)
--   fd_diff_2   two bases, fd_full and fd_a_base; fd_whole_2 (copy-only) the same state whole
--   fd_b_base   FILE fd_b; then a file added to its filegroup, which has no base
--   fd_diff_3   three bases, its pass in several data streams, compressed; fd_diff_3s the same striped over two files,
--               plain; fd_whole_3
--   fd_log      every change since fd_full and more; fd_whole_4 the state at its end, whole
--   fd_main_base  FILE fd, the primary one: no file's base is fd_full any more
--   fd_diff_5   over the three file backups; fd_whole_5
-- Synthetic rows only (spec 085 T4). Written for every version (no GENERATE_SERIES).
SET NOCOUNT ON;
GO
IF DB_ID('bak_filediff') IS NOT NULL DROP DATABASE bak_filediff;
GO
CREATE DATABASE bak_filediff ON PRIMARY (NAME = 'fd', FILENAME = '/var/opt/mssql/data/bak_filediff.mdf'),
	FILEGROUP fg_a (NAME = 'fd_a1', FILENAME = '/var/opt/mssql/data/bak_filediff_a1.ndf', SIZE = 2MB),
		(NAME = 'fd_a2', FILENAME = '/var/opt/mssql/data/bak_filediff_a2.ndf', SIZE = 2MB),
	FILEGROUP fg_b (NAME = 'fd_b', FILENAME = '/var/opt/mssql/data/bak_filediff_b.ndf', SIZE = 2MB)
	LOG ON (NAME = 'fd_log', FILENAME = '/var/opt/mssql/data/bak_filediff_log.ldf');
ALTER DATABASE bak_filediff SET RECOVERY FULL;
GO
USE bak_filediff;
GO
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (1000, 2000);
CREATE PARTITION SCHEME ps AS PARTITION pf TO ([PRIMARY], fg_a, fg_b);
CREATE TABLE dbo.t_main (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON [PRIMARY];
CREATE TABLE dbo.t_a (id int NOT NULL PRIMARY KEY, v varchar(max) NOT NULL) ON fg_a TEXTIMAGE_ON fg_a;
CREATE TABLE dbo.t_b (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_b;
CREATE TABLE dbo.t_heap (id int NOT NULL, v char(900) NOT NULL) ON fg_a;
CREATE TABLE dbo.t_part (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON ps (id);
GO
INSERT INTO dbo.t_main SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'main'
	FROM sys.all_objects a CROSS JOIN sys.all_objects b;
INSERT INTO dbo.t_a SELECT id, CASE WHEN id % 500 = 0 THEN REPLICATE(CAST('a' AS varchar(max)), 20000 + id)
	ELSE CONCAT('a ', id) END FROM dbo.t_main;
INSERT INTO dbo.t_b SELECT id, CONCAT('b ', id) FROM dbo.t_main;
INSERT INTO dbo.t_heap SELECT id, 'heap' FROM dbo.t_main;
INSERT INTO dbo.t_part SELECT id, CONCAT('part ', id) FROM dbo.t_main;
GO
-- Step @s: rows changed, deleted and inserted in every table, the heap grown by @grow rows.
CREATE PROCEDURE dbo.step @s int, @grow int AS
BEGIN
	SET NOCOUNT ON;
	UPDATE dbo.t_main SET v = CONCAT('step ', @s) WHERE id % 100 = @s;
	UPDATE dbo.t_a SET v = CASE WHEN id % 500 = 0 THEN REPLICATE(CAST('s' AS varchar(max)), 9000 + id + @s)
		ELSE CONCAT('step ', @s) END WHERE id % 100 = @s OR id = 500 * @s;
	UPDATE dbo.t_b SET v = CONCAT('step ', @s) WHERE id % 100 = @s;
	UPDATE dbo.t_part SET v = CONCAT('step ', @s) WHERE id % 100 = @s;
	DELETE FROM dbo.t_a WHERE id % 1000 = 50 + @s;
	DELETE FROM dbo.t_part WHERE id % 1000 = 50 + @s;
	DELETE FROM dbo.t_heap WHERE id BETWEEN 100 * @s AND 100 * @s + 60;
	INSERT INTO dbo.t_heap SELECT 10000 * @s + id, CONCAT('step ', @s) FROM dbo.t_main WHERE id <= @grow;
	INSERT INTO dbo.t_b SELECT 10000 * @s + id, CONCAT('step ', @s) FROM dbo.t_main WHERE id <= 200;
END;
GO
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fd_full';
GO
EXEC dbo.step 1, 1500;
BACKUP DATABASE bak_filediff FILEGROUP = 'fg_a' TO DISK = '$(DIR)/fd_a_base.bak'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'fd_a_base';
EXEC dbo.step 2, 800;
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_diff_2.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'fd_diff_2';
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_whole_2.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'fd_whole_2';
GO
EXEC dbo.step 3, 100;
BACKUP DATABASE bak_filediff FILE = 'fd_b' TO DISK = '$(DIR)/fd_b_base.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fd_b_base';
ALTER DATABASE bak_filediff ADD FILE (NAME = 'fd_b2', FILENAME = '/var/opt/mssql/data/bak_filediff_b2.ndf', SIZE = 2MB)
	TO FILEGROUP fg_b;
GO
EXEC dbo.step 4, 100;
INSERT INTO dbo.t_b SELECT 100000 + id, REPLICATE('n', 90) FROM dbo.t_main;
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_diff_3.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'fd_diff_3';
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_diff_3s_1.bak', DISK = '$(DIR)/fd_diff_3s_2.bak'
	WITH FORMAT, INIT, NO_COMPRESSION, DIFFERENTIAL, NAME = 'fd_diff_3s';
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_whole_3.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'fd_whole_3';
GO
EXEC dbo.step 5, 100;
BACKUP LOG bak_filediff TO DISK = '$(DIR)/fd_log.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'fd_log';
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_whole_4.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'fd_whole_4';
GO
BACKUP DATABASE bak_filediff FILE = 'fd' TO DISK = '$(DIR)/fd_main_base.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fd_main_base';
EXEC dbo.step 6, 100;
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_diff_5.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'fd_diff_5';
BACKUP DATABASE bak_filediff TO DISK = '$(DIR)/fd_whole_5.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'fd_whole_5';
GO
-- A PRIMARY filegroup of two files, each backed up by itself: the catalog's pages in both.
--   fp_full, fp_1, fp_2 (FILE = one each, not copy-only), fp_diff over the two, fp_whole
IF DB_ID('bak_filediff_p') IS NOT NULL DROP DATABASE bak_filediff_p;
GO
CREATE DATABASE bak_filediff_p ON PRIMARY (NAME = 'fp1', FILENAME = '/var/opt/mssql/data/bak_filediff_p1.mdf'),
		(NAME = 'fp2', FILENAME = '/var/opt/mssql/data/bak_filediff_p2.ndf', SIZE = 8MB)
	LOG ON (NAME = 'fp_log', FILENAME = '/var/opt/mssql/data/bak_filediff_p_log.ldf');
ALTER DATABASE bak_filediff_p SET RECOVERY FULL;
GO
USE bak_filediff_p;
GO
-- Tables enough that the base tables' pages lie in both files.
DECLARE @i int = 1, @sql nvarchar(max);
WHILE @i <= 150
BEGIN
	SET @sql = CONCAT('CREATE TABLE dbo.many_', @i, ' (id int NOT NULL PRIMARY KEY, a_column_of_some_length_', @i,
		' varchar(50) NULL, b int NULL, c datetime2 NULL, d decimal(18, 4) NULL); INSERT INTO dbo.many_', @i,
		' (id, b) VALUES (1, ', @i, ')');
	EXEC sys.sp_executesql @sql;
	SET @i += 1;
END;
CREATE TABLE dbo.t_p (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL);
INSERT INTO dbo.t_p SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'p'
	FROM sys.all_objects a CROSS JOIN sys.all_objects b;
GO
BACKUP DATABASE bak_filediff_p TO DISK = '$(DIR)/fp_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fp_full';
UPDATE dbo.t_p SET v = 'one' WHERE id % 100 = 1;
BACKUP DATABASE bak_filediff_p FILE = 'fp1' TO DISK = '$(DIR)/fp_1.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fp_1';
UPDATE dbo.t_p SET v = 'two' WHERE id % 100 = 2;
BACKUP DATABASE bak_filediff_p FILE = 'fp2' TO DISK = '$(DIR)/fp_2.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fp_2';
UPDATE dbo.t_p SET v = 'three' WHERE id % 100 = 3;
BACKUP DATABASE bak_filediff_p TO DISK = '$(DIR)/fp_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'fp_diff';
BACKUP DATABASE bak_filediff_p TO DISK = '$(DIR)/fp_whole.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'fp_whole';
GO
