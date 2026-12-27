-- Spec 090: clustered columnstores in a chain where accelerated database recovery is turned on, off and on again,
-- and whose loads run under BULK_LOGGED (SQL Server 2019 on; a database beside adr_columnstore_chain's, which has the
-- cases). generate.sh runs this (the tables, kb_full without the setting, kb_log1 with it on), then
-- adr_columnstore_open.sql in the background and adr_columnstore_bulk_p2.sql (kb_log2 to kb_full2).
--   setting                    changed, committed and rolled back, at every step
--   load_open_com, load_open_rb  loads open across kb_log2 under BULK_LOGGED, committed / rolled back before kb_log3
--   load_again                 one rolled back, then a committed one, both under BULK_LOGGED
-- Synthetic rows only (T4); every backup compressed.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_columnstore_bulk') IS NOT NULL DROP DATABASE bak_adr_columnstore_bulk;
GO
CREATE DATABASE bak_adr_columnstore_bulk;
GO
ALTER DATABASE bak_adr_columnstore_bulk SET RECOVERY FULL;
GO
USE bak_adr_columnstore_bulk;
GO
CREATE TABLE dbo.go (n int NOT NULL);
INSERT dbo.go VALUES (0);
CREATE TABLE dbo.ready (who sysname NOT NULL);
CREATE TABLE dbo.ended (who sysname NOT NULL);
CREATE TABLE dbo.src (id int NOT NULL PRIMARY KEY);
INSERT dbo.src SELECT TOP 1200 ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.setting (id int NOT NULL, v bigint NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.load_open_com (id int NOT NULL, v bigint NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.load_open_rb (id int NOT NULL, v bigint NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.load_again (id int NOT NULL, v bigint NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT dbo.setting SELECT id, 1, REPLICATE(CHAR(65 + id % 26), 40) FROM dbo.src;
ALTER INDEX cci ON dbo.setting REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
INSERT dbo.setting SELECT id + 20000, 1, 'delta' FROM dbo.src WHERE id <= 300;
INSERT dbo.load_open_com SELECT id, 1, 'before' FROM dbo.src;
INSERT dbo.load_open_rb SELECT id, 1, 'before' FROM dbo.src;
INSERT dbo.load_again SELECT id, 1, 'before' FROM dbo.src;
GO
CREATE PROCEDURE dbo.change @n int, @tables varchar(400) AS
BEGIN
	-- Every way a row changes, of compressed rowgroups and delta stores both, over rows chosen by @n.
	DECLARE @t sysname, @q nvarchar(max);
	DECLARE c CURSOR LOCAL FOR SELECT value FROM STRING_SPLIT(@tables, ',');
	OPEN c;
	FETCH c INTO @t;
	WHILE @@FETCH_STATUS = 0
	BEGIN
		SET @q = REPLACE(REPLACE(N'UPDATE dbo.~ SET v = v * 10 + # WHERE (id + #) % 3 = 0;
UPDATE dbo.~ SET s = REPLICATE(CHAR(96 + #), 40 * #) WHERE (id + #) % 4 = 0;
UPDATE dbo.~ SET s = NULL WHERE (id + #) % 23 = 0;
DELETE dbo.~ WHERE (id + #) % 10 = 0;
INSERT dbo.~ SELECT id, #, ''again'' FROM dbo.src WHERE (id + #) % 20 = 0;
INSERT dbo.~ SELECT id + 1200 * #, #, ''inserted'' FROM dbo.src WHERE id % 15 = 0;', '~', @t), '#', CONVERT(varchar(3), @n));
		EXEC (@q);
		FETCH c INTO @t;
	END
END
GO
-- Fails unless a rolled back transaction's rows are still on the pages: a small one is undone physically, and its case
-- would test nothing.
CREATE PROCEDURE dbo.aborted_kept @step varchar(40) AS
BEGIN
	DECLARE @n int = (SELECT COUNT(*) FROM sys.dm_tran_aborted_transactions WHERE database_id = DB_ID());
	PRINT CONCAT(@step, ': ', @n, ' aborted transactions kept');
	IF @n = 0 THROW 50000, 'no aborted transaction is kept: its rows were undone on the pages', 1;
END
GO
CREATE PROCEDURE dbo.wait_for @table sysname, @n int AS
BEGIN
	DECLARE @w int = 0, @c int = 0, @q nvarchar(200) = N'SELECT @c = COUNT(*) FROM dbo.' + QUOTENAME(@table) + N' WITH (READUNCOMMITTED)';
	WHILE 1 = 1
	BEGIN
		EXEC sp_executesql @q, N'@c int OUTPUT', @c OUTPUT;
		IF @c >= @n RETURN;
		IF @w > 600 THROW 50000, 'the background transactions did not get there', 1;
		SET @w += 1;
		WAITFOR DELAY '00:00:00.200';
	END
END
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kb_full';
GO
USE master;
ALTER DATABASE bak_adr_columnstore_bulk SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_columnstore_bulk;
GO
EXEC dbo.change 1, 'setting';
BEGIN TRAN;
EXEC dbo.change 2, 'setting';
ROLLBACK;
EXEC dbo.aborted_kept 'kb_log1';
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kb_log1';
GO
ALTER DATABASE bak_adr_columnstore_bulk SET RECOVERY BULK_LOGGED;
GO
