-- Spec 090 chain mode, the columnstore part (097): the chain fixture's point c12 (L): a BULK_LOGGED window -- cci_bulk
-- made and loaded straight into a compressed rowgroup, and a second compressed rowgroup bulk loaded into cci_bm, both
-- minimally logged, so the log backup carries their extents as a data stream (E25) --; cci_ds's delta store grown;
-- back to FULL; the log backup.
SET NOCOUNT ON;
GO
ALTER DATABASE bak_chain SET RECOVERY BULK_LOGGED;
GO
USE bak_chain;
GO
CREATE TABLE dbo.cci_bulk (id int NOT NULL, v int NOT NULL, s varchar(20) NOT NULL);
CREATE CLUSTERED COLUMNSTORE INDEX cci_bulk_cci ON dbo.cci_bulk;
GO
WITH n AS (SELECT TOP (102400) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.cci_bulk WITH (TABLOCK) SELECT i, i % 503, CONCAT('g', i % 11) FROM n OPTION (MAXDOP 1);
WITH n AS (SELECT TOP (102400) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.cci_bm WITH (TABLOCK) SELECT 200000 + i, i % 997, CONCAT('l', i % 23) FROM n OPTION (MAXDOP 1);
WITH n AS (SELECT TOP (200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.cci_ds SELECT 2000 + i, i % 29, CONCAT('h', i % 5) FROM n;
GO
IF (SELECT COUNT(*) FROM sys.dm_db_column_store_row_group_physical_stats
	WHERE object_id IN (OBJECT_ID('dbo.cci_bm'), OBJECT_ID('dbo.cci_bulk')) AND state_desc = 'COMPRESSED'
	AND total_rows = 102400) <> 3
	THROW 50016, 'chain: c12''s bulk loads did not go straight into compressed rowgroups', 1;
GO
USE master;
GO
ALTER DATABASE bak_chain SET RECOVERY FULL;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c12_log.trn' WITH FORMAT, INIT, NAME = 'chain_c12_log';
GO
-- The loads minimally logged: the log backup carries their extents (its HasBulkLoggedData), or the case is not one.
IF NOT EXISTS (SELECT 1 FROM msdb.dbo.backupset WHERE database_name = 'bak_chain' AND name = 'chain_c12_log'
	AND has_bulk_logged_data = 1)
	THROW 50018, 'chain: c12''s log backup carries no bulk-logged data', 1;
GO
