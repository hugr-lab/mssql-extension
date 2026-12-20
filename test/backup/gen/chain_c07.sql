-- Spec 089 PR 1a: the chain fixture's point c07 (L): h_slots' rows deleted and new rows inserted into the slots they
-- freed; cci's rows inserted into its delta store and compressed by a REORGANIZE (the tuple mover), its deleted rows'
-- ghosts waited for; its log backup.
SET NOCOUNT ON;
GO
USE bak_chain;
GO
DELETE FROM dbo.h_slots WHERE id % 10 = 3;
INSERT INTO dbo.h_slots SELECT 2000 + id, id, CONCAT('refill ', id) FROM dbo.quiet;
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.cci SELECT 10000 + i, i % 89, CONCAT('d', i % 7) FROM n;
DELETE FROM dbo.cci WHERE id % 500 = 0;
GO
ALTER INDEX cci_cci ON dbo.cci REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
-- The ten rows deleted from cci's delta store are ghosts until the server's background cleanup expunges them, which
-- writes its pages: waited for here, or the expunge lands wherever the cleanup runs -- after c09's differential in one
-- generation, cci then listed as changed between c09 and c10 (measured 2026-12-20 on 2025: ten LOP_EXPUNGE_ROWS of no
-- transaction; sys.dm_db_index_physical_stats counts the ghosts).
DECLARE @waited int = 0;
WHILE (SELECT COALESCE(SUM(ghost_record_count), 0)
	FROM sys.dm_db_index_physical_stats(DB_ID(), OBJECT_ID('dbo.cci'), NULL, NULL, 'DETAILED')) > 0
BEGIN
	IF @waited >= 600 THROW 50010, 'chain: cci''s ghost records not cleaned up in 120 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
USE master;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c07_log.trn' WITH FORMAT, INIT, NAME = 'chain_c07_log';
GO
