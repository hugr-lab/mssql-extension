-- The versioned_chain fixture: a log chain of a database under READ_COMMITTED_SNAPSHOT and ALLOW_SNAPSHOT_ISOLATION. A
-- delete from a heap there leaves a version ghost in the row's slot, which the ghost cleanup takes later with a record
-- of its own. generate.sh runs this (the tables, vc_full, vc_log1 to vc_log4), then versioned_chain_t.sql in the
-- background and versioned_chain_l5.sql.
--   vc_full  taken with ghosts on its pages
--   vc_log1  committed deletes and updates of heaps and keyed tables, uncompressed, ROW and PAGE; values off row
--   vc_log2  a transaction rolled back; log 1's ghosts cleaned up, their slots taken by new rows
--   vc_log3  ALTER INDEX ... REORGANIZE
--   vc_log4  DBCC SHRINKFILE: a heap's rows and a B-tree's pages moved
--   vc_log5  the ghosts of the shrink cleaned up; a transaction with deletes from every heap open at its end
--   vc_log6  that transaction rolled back, its ghosts cleaned up
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_versioned') IS NOT NULL DROP DATABASE bak_versioned;
GO
CREATE DATABASE bak_versioned;
GO
ALTER DATABASE bak_versioned SET RECOVERY FULL;
ALTER DATABASE bak_versioned SET ALLOW_SNAPSHOT_ISOLATION ON;
ALTER DATABASE bak_versioned SET READ_COMMITTED_SNAPSHOT ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_versioned;
GO
CREATE TABLE dbo.n (id int NOT NULL PRIMARY KEY);
INSERT dbo.n SELECT TOP 2500 ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.filler (id int NOT NULL, c char(8000) NOT NULL);
INSERT dbo.filler SELECT id, 'x' FROM dbo.n WHERE id <= 700;
DECLARE @t nvarchar(max) = N'CREATE TABLE dbo.@n (id int NOT NULL@k, v int NOT NULL, s varchar(900) NOT NULL)@c;
INSERT dbo.@n SELECT id, id, REPLICATE(CHAR(65 + id % 26), 30 + id % 90) FROM dbo.n WHERE id <= 1500;', @q nvarchar(max);
DECLARE @n sysname, @k nvarchar(100), @c nvarchar(100);
DECLARE c CURSOR LOCAL FOR SELECT * FROM (VALUES ('h_none', '', ''), ('h_row', '', ' WITH (DATA_COMPRESSION = ROW)'), ('h_page', '', ' WITH (DATA_COMPRESSION = PAGE)'),
	('k_none', ' PRIMARY KEY', ''), ('k_row', ' PRIMARY KEY', ' WITH (DATA_COMPRESSION = ROW)'), ('k_page', ' PRIMARY KEY', ' WITH (DATA_COMPRESSION = PAGE)')) x (n, k, c);
OPEN c; FETCH c INTO @n, @k, @c;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @q = REPLACE(REPLACE(REPLACE(@t, '@n', @n), '@k', @k), '@c', @c); EXEC (@q); FETCH c INTO @n, @k, @c;
END;
ALTER TABLE dbo.h_page REBUILD;
CREATE TABLE dbo.h_lob (id int NOT NULL, s varchar(max) NOT NULL);
INSERT dbo.h_lob SELECT id, REPLICATE(CONVERT(varchar(max), CHAR(65 + id % 26)), 3000 + id * 37) FROM dbo.n WHERE id <= 150;
CREATE TABLE dbo.m_heap (id int NOT NULL, c char(200) NOT NULL);
INSERT dbo.m_heap SELECT id, CONVERT(char(200), HASHBYTES('SHA2_256', CONVERT(varchar(12), id)), 2) FROM dbo.n;
CREATE TABLE dbo.m_key (id int NOT NULL PRIMARY KEY, c char(200) NOT NULL);
INSERT dbo.m_key SELECT * FROM dbo.m_heap;
CREATE TABLE dbo.r_key (id int NOT NULL PRIMARY KEY, c char(200) NOT NULL);
INSERT dbo.r_key SELECT * FROM dbo.m_heap;
CREATE TABLE dbo.r_page (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), c varchar(300) NOT NULL);
INSERT dbo.r_page SELECT id, CONVERT(varchar(300), HASHBYTES('SHA2_256', CONVERT(varchar(12), id)), 2) + c FROM dbo.m_heap;
CREATE TABLE dbo.r_split (id uniqueidentifier NOT NULL PRIMARY KEY, c char(200) NOT NULL);
INSERT dbo.r_split SELECT CONVERT(uniqueidentifier, CONVERT(binary(16), HASHBYTES('MD5', CONVERT(varchar(12), id)))), c FROM dbo.m_heap ORDER BY id;
CREATE TABLE dbo.control (t_end bit NOT NULL); INSERT dbo.control VALUES (0);
CREATE TABLE dbo.ready (t_ready bit NOT NULL); INSERT dbo.ready VALUES (0);
DELETE dbo.h_none WHERE id % 50 = 1; DELETE dbo.h_row WHERE id % 50 = 1; DELETE dbo.h_page WHERE id % 50 = 1; DELETE dbo.h_lob WHERE id % 50 = 1;
CHECKPOINT;
BACKUP DATABASE bak_versioned TO DISK = '$(DIR)/vc_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'vc_full';
GO
-- log 1: committed changes of every form
DECLARE @t nvarchar(max) = N'DELETE dbo.@n WHERE id % 7 = 0; UPDATE dbo.@n SET v = -v WHERE id % 5 = 0; UPDATE dbo.@n SET s = REPLICATE(''g'', 700) WHERE id % 11 = 0; UPDATE dbo.@n SET s = ''short'' WHERE id % 13 = 0;';
DECLARE @a nvarchar(max) = N'';
SELECT @a += REPLACE(@t, '@n', name) FROM sys.tables WHERE name LIKE '[hk][_]%' AND name <> 'h_lob';
EXEC (@a);
DELETE dbo.h_lob WHERE id % 4 = 0; UPDATE dbo.h_lob SET s = s + 'more' WHERE id % 3 = 0;
DELETE dbo.r_key WHERE id % 3 <> 0; DELETE dbo.r_page WHERE id % 3 <> 0;
GO
BACKUP LOG bak_versioned TO DISK = '$(DIR)/vc_log1.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'vc_log1';
GO
-- log 2: rolled back; the ghost cleanup of log 1's deletes, its reuse of their slots
BEGIN TRAN;
DECLARE @t nvarchar(max) = N'DELETE dbo.@n WHERE id % 3 = 0; UPDATE dbo.@n SET s = REPLICATE(''r'', 800) WHERE id % 4 = 0; INSERT dbo.@n SELECT id + 5000, 0, ''rb'' FROM dbo.n WHERE id <= 60;';
DECLARE @a nvarchar(max) = N'';
SELECT @a += REPLACE(@t, '@n', name) FROM sys.tables WHERE name LIKE '[hk][_]%' AND name <> 'h_lob';
EXEC (@a);
DELETE dbo.h_lob WHERE id % 5 = 0;
ROLLBACK;
WAITFOR DELAY '00:00:07';
SELECT COUNT(*) FROM dbo.h_none; SELECT COUNT(*) FROM dbo.k_none; SELECT COUNT(*) FROM dbo.h_row; SELECT COUNT(*) FROM dbo.h_page;
WAITFOR DELAY '00:00:06';
DECLARE @i nvarchar(max) = N'';
SELECT @i += REPLACE(N'INSERT dbo.@n SELECT id + 7000, 1, ''again'' FROM dbo.n WHERE id <= 200;', '@n', name) FROM sys.tables WHERE name LIKE '[hk][_]%' AND name <> 'h_lob';
EXEC (@i);
GO
BACKUP LOG bak_versioned TO DISK = '$(DIR)/vc_log2.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'vc_log2';
GO
-- log 3: REORGANIZE
ALTER INDEX ALL ON dbo.r_key REORGANIZE; ALTER INDEX ALL ON dbo.r_page REORGANIZE; ALTER INDEX ALL ON dbo.r_split REORGANIZE;
GO
BACKUP LOG bak_versioned TO DISK = '$(DIR)/vc_log3.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'vc_log3';
GO
UPDATE dbo.r_key SET c = 'after' WHERE id % 9 = 0; DELETE dbo.r_split WHERE c LIKE 'A%';
DROP TABLE dbo.filler;
GO
WAITFOR DELAY '00:00:02';
GO
-- log 4: SHRINKFILE
DBCC SHRINKFILE (1, 1) WITH NO_INFOMSGS;
GO
BACKUP LOG bak_versioned TO DISK = '$(DIR)/vc_log4.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'vc_log4';
GO
-- log 5, its first part: the shrink's ghosts cleaned up, rows in their slots
WAITFOR DELAY '00:00:11';
SELECT COUNT(*) FROM dbo.m_heap; SELECT COUNT(*) FROM dbo.h_none;
WAITFOR DELAY '00:00:06';
INSERT dbo.m_heap SELECT id + 10000, 'again' FROM dbo.n WHERE id <= 300;
DELETE dbo.m_heap WHERE id % 10 = 0;
GO
