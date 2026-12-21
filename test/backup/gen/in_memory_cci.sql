-- Spec 101 part 2 (review of #845): a memory-optimized table with a clustered columnstore index -- its rowsets are not
-- in the FX filegroup, its object's flag (sysschobjs.status2 0x8) says it -- beside a disk-based table, a compressed
-- full. A database of its own, which the oracle lane does not restore: a RESTORE of one now and then failed its
-- recovery on the lane's runners (SQL Server's XTP cleanup: "could not clean up root row within 10 seconds", then
-- "File error during C code generation", 3414). Read by mssql_backup_in_memory.test and compare_catalog.py; 2025's
-- committed under test/data/backup/in_memory_cci (made by its generate.sh). Synthetic values only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_in_memory_cci') IS NOT NULL DROP DATABASE bak_in_memory_cci;
GO
CREATE DATABASE bak_in_memory_cci;
GO
ALTER DATABASE bak_in_memory_cci SET RECOVERY FULL;
ALTER DATABASE bak_in_memory_cci ADD FILEGROUP fg_mem CONTAINS MEMORY_OPTIMIZED_DATA;
ALTER DATABASE bak_in_memory_cci ADD FILE (NAME = 'bak_in_memory_cci_mod',
	FILENAME = '/var/opt/mssql/data/bak_in_memory_cci_mod') TO FILEGROUP fg_mem;
GO
USE bak_in_memory_cci;
GO
CREATE TABLE dbo.d_rows (id int NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.m_cci (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL, INDEX cci CLUSTERED COLUMNSTORE)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
GO
INSERT dbo.d_rows SELECT TOP (200) n, n * 3 FROM (SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.m_cci SELECT TOP (5000) n, n % 97 FROM
	(SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_in_memory_cci TO DISK = '$(DIR)/in_memory_cci_full.bak'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'in_memory_cci_full';
GO
