-- Spec 090 (owner, 2026-12-22): a log chain of a database under accelerated database recovery (SQL Server 2019 on),
-- where a large rollback writes no undo records: the aborted transaction's rows stay on the pages, and a version of the
-- chain is what its records leave less those transactions' changes. generate.sh runs this (the tables), then
-- adr_chain_early.sql and adr_chain_early_rb.sql in the background and adr_chain_p1.sql (ac_full, ac_log1), then
-- adr_chain_rb.sql and adr_chain_com.sql in the background and adr_chain_p2.sql (ac_log2 to ac_diff2).
--   u, d       clustered: rows updated; rows deleted and inserted again under their keys
--   h, hr, kp  a heap whose rows grow and move, a ROW-compressed one, a PAGE-compressed clustered table
--   lob        values off row, rewritten and changed in place
--   cc, ct     clustered columnstores: rows deleted, updated and inserted; one truncated and loaded again
--   tr, rb     tables an aborted transaction truncates, and rebuilds; dt, one it alters
--   sv         a committed transaction's rollbacks to savepoints
--   o_rb, o_com  rows of the two transactions open across ac_log2 and ac_diff, one rolled back, one committed
--   e_com, e_rb  rows of the two open across ac_full, one committed, one rolled back, with no change of their pages after
--   go         what those four wait for (`n`), and what they have done (`ready`)
-- Synthetic rows only (T4); every backup compressed (the fixture is committed).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_chain') IS NOT NULL DROP DATABASE bak_adr_chain;
GO
CREATE DATABASE bak_adr_chain;
GO
ALTER DATABASE bak_adr_chain SET RECOVERY FULL;
ALTER DATABASE bak_adr_chain SET ACCELERATED_DATABASE_RECOVERY = ON;
GO
USE bak_adr_chain;
GO
CREATE TABLE dbo.go (n int NOT NULL);
INSERT dbo.go VALUES (0);
CREATE TABLE dbo.ready (who varchar(10) NOT NULL);
CREATE TABLE dbo.u (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.d (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.h (id int NOT NULL, v bigint NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.hr (id int NOT NULL, v bigint NOT NULL, s varchar(3000) NULL) WITH (DATA_COMPRESSION = ROW);
CREATE TABLE dbo.kp (id int NOT NULL PRIMARY KEY WITH (DATA_COMPRESSION = PAGE), v bigint NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.lob (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(max) NULL);
CREATE TABLE dbo.cc (id int NOT NULL, v bigint NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.ct (id int NOT NULL, v bigint NOT NULL, s varchar(400) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.tr (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(400) NULL);
CREATE TABLE dbo.rb (id int NOT NULL, v bigint NOT NULL, s varchar(400) NULL);
CREATE TABLE dbo.dt (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(400) NULL);
CREATE TABLE dbo.sv (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(400) NULL);
CREATE TABLE dbo.e_com (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.e_rb (id int NOT NULL, v bigint NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.o_rb (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.o_com (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(3000) NULL);
GO
SELECT TOP 1200 CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS id INTO #n FROM sys.all_columns a CROSS JOIN sys.all_columns b;
DECLARE @t sysname, @q nvarchar(max);
DECLARE c CURSOR LOCAL FOR SELECT name FROM sys.tables WHERE name NOT IN ('go', 'ready') ORDER BY name;
OPEN c;
FETCH c INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @q = N'INSERT dbo.' + QUOTENAME(@t) + N' SELECT id, 1, REPLICATE(CHAR(65 + id % 26), 40) FROM #n;';
	IF @t = 'lob'
		SET @q += N'UPDATE dbo.lob SET s = REPLICATE(CONVERT(varchar(max), CONVERT(varchar(12), id * 7919) + ''.''), 1500) WHERE id % 6 = 0;';
	EXEC (@q);
	FETCH c INTO @t;
END
DROP TABLE #n;
ALTER INDEX cci ON dbo.cc REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.ct REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
