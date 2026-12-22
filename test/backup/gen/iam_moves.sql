-- The iam_moves fixture: a log chain in which DBCC SHRINKFILE moves the IAM pages of tables on two data files, whose IAM
-- chains are of two pages and more: a page moved is written whole in the log, and its links and its neighbours' changed.
--   im_full  six heaps (h), keyed tables (k) and tables of values off row (l), a filler before them
--   im_log1  the filler dropped, file 1 shrunk     im_log2  file 2 shrunk     im_log3  file 1 shrunk again
--   im_log4  file 2 emptied (EMPTYFILE): every IAM page there moved or given up
-- A table's first eight pages are single ones, of mixed extents (MIXED_PAGE_ALLOCATION): the first IAM page of a chain
-- lists them, and gives them to the next when it leaves the chain. The m tables are of such pages only.
-- No row changes after the full: every version holds the same rows.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_iam_moves') IS NOT NULL DROP DATABASE bak_iam_moves;
GO
CREATE DATABASE bak_iam_moves ON PRIMARY (NAME = f1, FILENAME = '/var/opt/mssql/data/bak_iam_moves_1.mdf', SIZE = 8MB, FILEGROWTH = 4MB), (NAME = f2, FILENAME = '/var/opt/mssql/data/bak_iam_moves_2.ndf', SIZE = 8MB, FILEGROWTH = 4MB) LOG ON (NAME = l1, FILENAME = '/var/opt/mssql/data/bak_iam_moves_log.ldf', SIZE = 16MB);
GO
ALTER DATABASE bak_iam_moves SET RECOVERY FULL;
ALTER DATABASE bak_iam_moves SET MIXED_PAGE_ALLOCATION ON;
GO
USE bak_iam_moves;
GO
CREATE TABLE dbo.n (id int NOT NULL PRIMARY KEY);
INSERT dbo.n SELECT TOP 3000 ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.filler (id int NOT NULL, c char(8000) NOT NULL);
INSERT dbo.filler SELECT id, 'x' FROM dbo.n WHERE id <= 800;
GO
DECLARE @i int = 1, @q nvarchar(max);
WHILE @i <= 6
BEGIN
	SET @q = REPLACE(N'CREATE TABLE dbo.h@ (id int NOT NULL, c char(400) NOT NULL); CREATE TABLE dbo.k@ (id int NOT NULL PRIMARY KEY, c char(400) NOT NULL);
	INSERT dbo.h@ SELECT id, CONVERT(char(400), id * 7) FROM dbo.n; INSERT dbo.k@ SELECT id, CONVERT(char(400), id * 9) FROM dbo.n;
	CREATE TABLE dbo.l@ (id int NOT NULL PRIMARY KEY, c varchar(max) NOT NULL); INSERT dbo.l@ SELECT id, REPLICATE(CONVERT(varchar(max), ''L''), 9000 + id) FROM dbo.n WHERE id <= 80;', '@', @i);
	EXEC (@q);
	SET @q = REPLACE(N'CREATE TABLE dbo.m@ (id int NOT NULL, c char(2000) NOT NULL); INSERT dbo.m@ SELECT id, CONVERT(char(2000), id * 11) FROM dbo.n WHERE id <= 20;', '@', @i);
	EXEC (@q); SET @i += 1;
END;
GO
CHECKPOINT;
BACKUP DATABASE bak_iam_moves TO DISK = '$(DIR)/im_full.bak' WITH FORMAT, INIT, COMPRESSION;
GO
DROP TABLE dbo.filler;
GO
WAITFOR DELAY '00:00:02';
DBCC SHRINKFILE (1, 9) WITH NO_INFOMSGS;
BACKUP LOG bak_iam_moves TO DISK = '$(DIR)/im_log1.trn' WITH FORMAT, INIT, COMPRESSION;
GO
DBCC SHRINKFILE (3, 1) WITH NO_INFOMSGS;
BACKUP LOG bak_iam_moves TO DISK = '$(DIR)/im_log2.trn' WITH FORMAT, INIT, COMPRESSION;
GO
DBCC SHRINKFILE (1, 1) WITH NO_INFOMSGS;
BACKUP LOG bak_iam_moves TO DISK = '$(DIR)/im_log3.trn' WITH FORMAT, INIT, COMPRESSION;
GO
DBCC SHRINKFILE (3, EMPTYFILE) WITH NO_INFOMSGS;
BACKUP LOG bak_iam_moves TO DISK = '$(DIR)/im_log4.trn' WITH FORMAT, INIT, COMPRESSION;
GO
