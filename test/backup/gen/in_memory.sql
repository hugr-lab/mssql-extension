-- Spec 101 part 2: a database with a memory-optimized filegroup -- its container carried as the backup's PH6S block
-- (E4) -- beside disk-based tables. in_memory_full, plain (the block walked in the file), and in_memory_xpress,
-- compressed (the container's pad block before it); in_memory_changes.sql changes both kinds of tables, takes a log
-- backup (in_memory_log: its own PH6S block, LOP_HK records) and a differential (in_memory_over). Step A reads the
-- disk-based tables and lists the memory-optimized ones, not read, by name; step B reads them. Run by default, so
-- the oracle lane compares the disk-based tables with RESTORE on every version; 2025's committed under
-- test/data/backup/in_memory (made by its generate.sh). Synthetic values only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_in_memory') IS NOT NULL DROP DATABASE bak_in_memory;
GO
CREATE DATABASE bak_in_memory;
GO
-- Under FULL recovery, so in_memory_log holds the changes' records.
ALTER DATABASE bak_in_memory SET RECOVERY FULL;
ALTER DATABASE bak_in_memory ADD FILEGROUP fg_mem CONTAINS MEMORY_OPTIMIZED_DATA;
ALTER DATABASE bak_in_memory ADD FILE (NAME = 'bak_in_memory_mod', FILENAME = '/var/opt/mssql/data/bak_in_memory_mod')
	TO FILEGROUP fg_mem;
GO
USE bak_in_memory;
GO
-- Disk-based: a clustered table and a heap, read and compared.
CREATE TABLE dbo.d_keyed (id int NOT NULL PRIMARY KEY, v nvarchar(40) NOT NULL, d decimal(18, 4) NULL);
CREATE TABLE dbo.d_heap (id int NOT NULL, v varchar(40) NULL);
-- Memory-optimized: durable with a column of most types and a (max) one, and SCHEMA_ONLY (empty after a restore).
CREATE TABLE dbo.m_rows (id int NOT NULL PRIMARY KEY NONCLUSTERED, b tinyint NULL, s smallint NULL, g bigint NULL,
	d decimal(18, 4) NULL, w decimal(38, 10) NULL, f float NULL, dt datetime2(7) NULL, dd date NULL,
	c char(5) NULL, vc varchar(20) NULL, nv nvarchar(20) NULL, vb varbinary(16) NULL, u uniqueidentifier NULL,
	bt bit NULL, doc nvarchar(max) NULL) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.m_hash (id int NOT NULL PRIMARY KEY NONCLUSTERED HASH WITH (BUCKET_COUNT = 1024), v int NOT NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.m_schema_only (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_ONLY);
-- A clustered columnstore index on a memory-optimized table: its rowsets are not in the FX filegroup (review of #845:
-- found by sysschobjs.status2 alone, it read as 0 rows).
CREATE TABLE dbo.m_cci (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL, INDEX cci CLUSTERED COLUMNSTORE)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
GO
INSERT dbo.d_keyed SELECT TOP (500) n, CONCAT(N'keyed ', n), n * 1.25 FROM
	(SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x;
INSERT dbo.d_heap SELECT TOP (300) n, CONCAT('heap ', n) FROM
	(SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.m_rows SELECT TOP (400) n, n % 256, n - 200, n * 1000000007, n * 0.0001, n * -1.5, n / 3.0,
	DATEADD(SECOND, n, CAST('2026-12-21 01:02:03.4567891' AS datetime2(7))), DATEADD(DAY, n, CAST('2026-01-01' AS date)),
	'c', CONCAT('vc', n), CONCAT(N'nv', n), CONVERT(varbinary(16), n), NEWID(), n % 2,
	CASE WHEN n % 50 = 0 THEN REPLICATE(CONVERT(nvarchar(max), N'L'), 5000) END FROM
	(SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.m_rows (id) VALUES (100000);
INSERT dbo.m_hash SELECT TOP (300) n, n * 7 FROM (SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.m_schema_only VALUES (1, 1), (2, 2);
INSERT dbo.m_cci SELECT TOP (5000) n, n % 97 FROM
	(SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x;
GO
-- Its rows in the checkpoint files (DATA / DELTA / LARGE DATA), not only in the log.
CHECKPOINT;
GO
BACKUP DATABASE bak_in_memory TO DISK = '$(DIR)/in_memory_full.bak' WITH FORMAT, INIT, CHECKSUM, NAME = 'in_memory_full';
-- COPY_ONLY: in_memory_diff's base stays in_memory_full.
BACKUP DATABASE bak_in_memory TO DISK = '$(DIR)/in_memory_xpress.bak'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION, COPY_ONLY, NAME = 'in_memory_xpress';
GO
