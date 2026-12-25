-- Spec 090: the log chain of clustered columnstores under accelerated database recovery (SQL Server 2019 on),
-- where a large rollback leaves the aborted transaction's rows on the pages: delete bitmaps, delta stores, the rowgroups'
-- and segments' own catalog rows. Each case has tables of its own, so a difference names its cause. generate.sh runs this
-- (the tables), then adr_columnstore_chain_p1.sql (kc_full, kc_log1) and _p2.sql (kc_log2 to kc_full2), and in the
-- background adr_columnstore_open.sql, a transaction per open_* / load_open_* table.
--   open_full_com, open_full_rb  changed by a transaction open across kc_full, committed / rolled back; no change after
--   open_log_com, open_log_rb    by one open across kc_log2 and kc_diff, committed / rolled back before kc_log3
--   bitmap_first, delta_made     the first deleted rows, and the delta store, an aborted transaction's
--   load_open_com, load_open_rb  a load straight into a compressed rowgroup, open across kc_log2 and kc_diff
--   load_again                   such a load rolled back, then a committed one
--   mover, mover_archive, mover_part  delta stores and bitmaps with aborted rows, then REORGANIZE, then the version cleaner
--   savepoint                    a committed transaction's rollbacks to savepoints
--   ddl_*                        DDL rolled back beside rows
--   max_delta                    (max) values off row in a delta store
--   with_index, over_rows        a unique B-tree index beside the columnstore; a nonclustered columnstore over rows
--   archive, parted              COLUMNSTORE_ARCHIVE; partitions
--   order_rb_com, order_com_rb   the same rows changed by an aborted and a committed transaction, in either order, a log
--                                backup between
-- An aborted DROP COLUMN is not here: SQL Server cannot read the table itself after it (adr_columnstore_drop.sql).
-- Synthetic rows only (T4); every backup compressed.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_columnstore_chain') IS NOT NULL DROP DATABASE bak_adr_columnstore_chain;
GO
CREATE DATABASE bak_adr_columnstore_chain;
GO
ALTER DATABASE bak_adr_columnstore_chain SET RECOVERY FULL;
ALTER DATABASE bak_adr_columnstore_chain SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_columnstore_chain;
GO
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (401, 801);
CREATE PARTITION SCHEME ps AS PARTITION pf ALL TO ([PRIMARY]);
GO
-- go: what the background transactions wait for; ready, ended: which have made their changes, and which have ended.
CREATE TABLE dbo.go (n int NOT NULL);
INSERT dbo.go VALUES (0);
CREATE TABLE dbo.ready (who sysname NOT NULL);
CREATE TABLE dbo.ended (who sysname NOT NULL);
CREATE TABLE dbo.src (id int NOT NULL PRIMARY KEY);
INSERT dbo.src SELECT TOP 1200 ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_columns a CROSS JOIN sys.all_columns b;
GO
DECLARE @t sysname, @q nvarchar(max), @s nvarchar(20), @on nvarchar(20), @with nvarchar(80);
DECLARE c CURSOR LOCAL FOR SELECT value FROM STRING_SPLIT('open_full_com,open_full_rb,open_log_com,open_log_rb,bitmap_first,delta_made,load_open_com,load_open_rb,load_again,mover,mover_archive,mover_part,savepoint,ddl_trunc,ddl_rebuild,ddl_part,ddl_part_out,ddl_made,ddl_heap,ddl_add,max_delta,with_index,over_rows,archive,parted,order_rb_com,order_com_rb', ',');
OPEN c;
FETCH c INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @s = IIF(@t = 'max_delta', 'varchar(max)', 'varchar(400)');
	SET @on = IIF(@t IN ('mover_part', 'ddl_part', 'parted'), ' ON ps (id)', ' ON [PRIMARY]');
	SET @with = IIF(@t IN ('mover_archive', 'archive'), ' WITH (DATA_COMPRESSION = COLUMNSTORE_ARCHIVE)', '');
	SET @q = N'CREATE TABLE dbo.~ (id int NOT NULL, v bigint NOT NULL, s ' + @s + N' NULL)' + @on + N';';
	IF @t NOT IN ('ddl_made', 'over_rows')
		SET @q += N'CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.~' + @with + @on + N';';
	IF @t = 'with_index'
		SET @q += N'CREATE UNIQUE NONCLUSTERED INDEX ux ON dbo.~ (id);';
	IF @t = 'over_rows'
		SET @q += N'ALTER TABLE dbo.~ ADD CONSTRAINT pk_over_rows PRIMARY KEY (id); CREATE NONCLUSTERED COLUMNSTORE INDEX ncci ON dbo.~ (id, v, s);';
	-- 1,200 rows compressed (none in ddl_part_out); 300 more in a delta store, but where the aborted transaction makes it.
	IF @t <> 'ddl_part_out'
		SET @q += N'INSERT dbo.~ SELECT id, 1, REPLICATE(CHAR(65 + id % 26), 40) FROM dbo.src;';
	IF @t NOT IN ('ddl_part_out', 'ddl_made', 'over_rows')
		SET @q += N'ALTER INDEX cci ON dbo.~ REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);';
	IF @t NOT IN ('ddl_part_out', 'delta_made', 'bitmap_first') AND @t NOT LIKE 'load%'
		SET @q += N'INSERT dbo.~ SELECT id + 20000, 1, ''delta'' FROM dbo.src WHERE id <= 300;';
	SET @q = REPLACE(@q, '~', @t);
	EXEC (@q);
	FETCH c INTO @t;
END
UPDATE dbo.max_delta SET s = REPLICATE(CONVERT(varchar(max), CONCAT(id, '.')), 3000) WHERE id > 20260;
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
