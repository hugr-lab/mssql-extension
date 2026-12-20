-- Spec 090 chain mode, the columnstore part (097): the chain fixture's point c14 (D): T3 told to commit and waited
-- for; cci_ds's delta store grown; a differential, then the log backup. Spec 090's C4b appends its points after this one.
SET NOCOUNT ON;
GO
UPDATE bak_chain.dbo.cci_control SET t3_commit = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_chain') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50012, 'chain: T3 did not end 60 s after it was told to commit', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF (SELECT COUNT(*) FROM bak_chain.dbo.cci_ds WHERE id > 7000) <> 2 OR EXISTS (SELECT 1 FROM bak_chain.dbo.cci_bm WHERE id % 100 = 3)
	THROW 50013, 'chain: T3 ended without committing its changes', 1;
GO
USE bak_chain;
GO
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.cci_ds SELECT 3000 + i, i % 23, CONCAT('j', i % 5) FROM n;
GO
IF (SELECT COUNT(*) FROM sys.dm_db_column_store_row_group_physical_stats WHERE object_id = OBJECT_ID('dbo.cci_ds')) <> 1
	OR NOT EXISTS (SELECT 1 FROM sys.dm_db_column_store_row_group_physical_stats
	WHERE object_id = OBJECT_ID('dbo.cci_ds') AND state_desc = 'OPEN' AND total_rows = 1102)
	THROW 50017, 'chain: cci_ds''s delta store did not stay open across c11-c14', 1;
GO
USE master;
GO
BACKUP DATABASE bak_chain TO DISK = '$(DIR)/chain_c14_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'chain_c14_diff';
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c14_log.trn' WITH FORMAT, INIT, NAME = 'chain_c14_log';
GO
