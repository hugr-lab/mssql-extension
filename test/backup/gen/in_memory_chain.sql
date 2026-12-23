-- Spec 101 part 2 step B-3: memory-optimized tables along a history -- log backups between a full, a differential and a
-- second full -- and what changed between any two of its versions. imc_full1 here; in_memory_chain_changes.sql the rest,
-- in_memory_chain_t.sql a transaction open across imc_log1. Synthetic values only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_in_memory_chain') IS NOT NULL DROP DATABASE bak_in_memory_chain;
GO
CREATE DATABASE bak_in_memory_chain;
GO
USE tempdb;
GO
-- The steps the fixture's two sessions reached, read as written (one of them in a transaction still open), each waited
-- for 20 seconds at most.
CREATE TABLE dbo.imc_steps (step varchar(20) NOT NULL);
GO
CREATE PROCEDURE dbo.imc_wait @step varchar(20) AS
BEGIN
	DECLARE @n int = 0;
	WHILE NOT EXISTS (SELECT 1 FROM tempdb.dbo.imc_steps WITH (NOLOCK) WHERE step = @step)
	BEGIN
		SET @n += 1;
		IF @n > 100 THROW 50000, 'in_memory_chain: the other session did not reach its step', 1;
		WAITFOR DELAY '00:00:00.2';
	END
END
GO
ALTER DATABASE bak_in_memory_chain SET RECOVERY FULL;
ALTER DATABASE bak_in_memory_chain ADD FILEGROUP fg_mem CONTAINS MEMORY_OPTIMIZED_DATA;
ALTER DATABASE bak_in_memory_chain ADD FILE (NAME = 'bak_in_memory_chain_mod',
	FILENAME = '/var/opt/mssql/data/bak_in_memory_chain_mod') TO FILEGROUP fg_mem;
GO
USE bak_in_memory_chain;
GO
CREATE TABLE dbo.d_rows (id int NOT NULL PRIMARY KEY, v int NOT NULL);
-- A hash and a range primary key; values off row, some of several pieces; a key of two columns.
CREATE TABLE dbo.c_hash (id int NOT NULL PRIMARY KEY NONCLUSTERED HASH WITH (BUCKET_COUNT = 4096), v int NOT NULL,
	t nvarchar(30) NULL) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.c_long (id int NOT NULL PRIMARY KEY NONCLUSTERED, n int NOT NULL, doc nvarchar(max) NULL,
	bin varbinary(max) NULL) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.c_pair (a int NOT NULL, b varchar(20) COLLATE Latin1_General_100_BIN2 NOT NULL, m money NULL,
	at datetime2(7) NULL, PRIMARY KEY NONCLUSTERED (a, b)) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
-- Altered along the way: a column added with a default, one's type changed, one moved off row (its rows rewritten).
CREATE TABLE dbo.c_alter (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL, w decimal(9, 2) NULL,
	doc nvarchar(100) NULL, gone int NULL) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
-- Altered with no row rewritten or changed: its rows read otherwise after it.
CREATE TABLE dbo.c_reads (id int NOT NULL PRIMARY KEY NONCLUSTERED, t varchar(20) NULL, d decimal(9, 4) NULL,
	longer varchar(10) NULL) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
-- Never changed; dropped; without rows after a RESTORE.
CREATE TABLE dbo.c_still (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.c_dropped (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.c_schema_only (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_ONLY);
GO
CREATE TABLE dbo.d_numbers (n int NOT NULL PRIMARY KEY);
INSERT dbo.d_numbers SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_objects a CROSS JOIN sys.all_objects b;
INSERT dbo.d_rows SELECT n, n FROM dbo.d_numbers WHERE n <= 100;
INSERT dbo.c_hash SELECT n, n * 7, CONCAT(N'строка ', n) FROM dbo.d_numbers WHERE n <= 2000;
INSERT dbo.c_long SELECT n, n, CASE WHEN n % 3 = 0 THEN REPLICATE(CONVERT(nvarchar(max), NCHAR(64 + n % 26)), n * 700) END,
	CASE WHEN n % 5 = 0 THEN CONVERT(varbinary(max), REPLICATE('x', n * 30)) END FROM dbo.d_numbers WHERE n <= 120;
INSERT dbo.c_pair SELECT n / 10, CONCAT('b', n), n * 1.5, DATEADD(SECOND, n, CAST('2026-12-23 01:02:03.4567891' AS datetime2(7)))
	FROM dbo.d_numbers WHERE n <= 500;
INSERT dbo.c_alter SELECT n, n, n * 0.25, CONCAT(N'doc ', n), n FROM dbo.d_numbers WHERE n <= 400;
INSERT dbo.c_reads SELECT n, CONCAT('t', n, CASE WHEN n % 2 = 0 THEN SPACE(8) END), n + 0.1234 * (n % 3), 'l' FROM dbo.d_numbers
	WHERE n <= 90;
INSERT dbo.c_still SELECT n, n FROM dbo.d_numbers WHERE n <= 50;
INSERT dbo.c_dropped SELECT n, n FROM dbo.d_numbers WHERE n <= 50;
INSERT dbo.c_schema_only SELECT n, n FROM dbo.d_numbers WHERE n <= 10;
GO
CHECKPOINT;
GO
-- In the full's own log tail, over its checkpoint.
UPDATE dbo.c_hash SET v = -v WHERE id BETWEEN 100 AND 120;
DELETE dbo.c_pair WHERE a = 7;
GO
BACKUP DATABASE bak_in_memory_chain TO DISK = '$(DIR)/imc_full1.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'imc_full1';
GO
