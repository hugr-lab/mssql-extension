-- Spec 090 chain mode, the columnstore part (097): the chain fixture's point c11 (L): cci_bm, cci_ds and cci_control
-- made; cci_bm loaded straight into one compressed rowgroup, then its first deletes from it -- its delete bitmap's
-- first rows inside this log backup -- and an update (a delete there and an insert into a delta store); cci_ds's delta
-- store made and grown; the log backup.
SET NOCOUNT ON;
GO
USE bak_chain;
GO
CREATE TABLE dbo.cci_bm (id int NOT NULL, v int NOT NULL, s varchar(20) NOT NULL);
CREATE CLUSTERED COLUMNSTORE INDEX cci_bm_cci ON dbo.cci_bm;
CREATE TABLE dbo.cci_ds (id int NOT NULL, v int NOT NULL, s varchar(20) NOT NULL);
CREATE CLUSTERED COLUMNSTORE INDEX cci_ds_cci ON dbo.cci_ds;
CREATE TABLE dbo.cci_control (t3_commit bit NOT NULL);
INSERT INTO dbo.cci_control VALUES (0);
GO
-- 102400 rows in one statement go straight into a compressed rowgroup; MAXDOP 1, or each thread's share would be a
-- delta store of its own.
WITH n AS (SELECT TOP (102400) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.cci_bm WITH (TABLOCK) SELECT i, i % 1000, CONCAT('b', i % 50) FROM n OPTION (MAXDOP 1);
WITH n AS (SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.cci_ds SELECT i, i % 31, CONCAT('e', i % 5) FROM n;
GO
IF (SELECT COUNT(*) FROM sys.dm_db_column_store_row_group_physical_stats
	WHERE object_id = OBJECT_ID('dbo.cci_bm') AND state_desc = 'COMPRESSED' AND total_rows = 102400) <> 1
	THROW 50014, 'chain: cci_bm''s load did not go straight into one compressed rowgroup', 1;
GO
DELETE FROM dbo.cci_bm WHERE id % 100 = 1;
UPDATE dbo.cci_bm SET v = v + 1000, s = CONCAT('u', id % 7) WHERE id % 100 = 2;
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.cci_ds SELECT 1000 + i, i % 31, CONCAT('f', i % 5) FROM n;
GO
IF NOT EXISTS (SELECT 1 FROM sys.dm_db_column_store_row_group_physical_stats
	WHERE object_id = OBJECT_ID('dbo.cci_bm') AND state_desc = 'COMPRESSED' AND deleted_rows = 2048)
	OR NOT EXISTS (SELECT 1 FROM sys.dm_db_column_store_row_group_physical_stats
	WHERE object_id = OBJECT_ID('dbo.cci_bm') AND state_desc = 'OPEN' AND total_rows = 1024)
	THROW 50015, 'chain: c11''s deletes and update of cci_bm did not go through its delete bitmap and a delta store', 1;
GO
USE master;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c11_log.trn' WITH FORMAT, INIT, NAME = 'chain_c11_log';
GO
