-- The adr_columnstore_drop fixture: a clustered columnstore's column dropped by an aborted transaction under accelerated
-- database recovery (SQL Server 2019 on). A database of its own, and in no comparison with a restored one: SQL Server
-- cannot read the table itself after the rollback, restored (2022, 2025) or not (2022): error 7105, a LOB data type node
-- that does not exist. Its rows are the ones it had before.
-- Synthetic rows only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_columnstore_drop') IS NOT NULL DROP DATABASE bak_adr_columnstore_drop;
GO
CREATE DATABASE bak_adr_columnstore_drop;
GO
ALTER DATABASE bak_adr_columnstore_drop SET RECOVERY SIMPLE;
ALTER DATABASE bak_adr_columnstore_drop SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_columnstore_drop;
GO
CREATE TABLE dbo.d_drop (id int NOT NULL, v int NOT NULL, s varchar(200) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.filler (id int NOT NULL, v int NOT NULL);
INSERT dbo.d_drop SELECT id, id * 3, CONCAT(REPLICATE(CHAR(65 + id % 26), id % 30), id) FROM
	(SELECT TOP 3000 CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS id FROM sys.all_columns a CROSS JOIN sys.all_columns b) n;
ALTER INDEX cci ON dbo.d_drop REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
-- As the server reads it before: it cannot afterwards.
:OUT $(DIR)/adr_columnstore_drop_full.before.txt
SELECT COUNT(*) AS n, SUM(v) AS v, SUM(LEN(s)) AS s FROM dbo.d_drop;
GO
:OUT stdout
-- filler's rows make the aborted transaction a large one, whose changes stay on the pages.
BEGIN TRAN;
ALTER TABLE dbo.d_drop DROP COLUMN s;
INSERT dbo.filler SELECT TOP 110000 CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))), 1 FROM sys.all_columns a CROSS JOIN sys.all_columns b;
ROLLBACK;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_columnstore_drop TO DISK = '$(DIR)/adr_columnstore_drop_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'adr_columnstore_drop_full';
GO
