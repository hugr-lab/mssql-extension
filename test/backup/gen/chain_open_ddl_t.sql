-- Spec 090 (row counts): the chain_open_ddl fixture's transaction T, run in the background: a REBUILD of a clustered
-- table and of a heap, a TRUNCATE and rows inserted after it, held open across cod_log1 and committed when told.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain_ddl;
BEGIN TRANSACTION chain_open_ddl_t;
ALTER INDEX ALL ON dbo.r REBUILD;
ALTER TABLE dbo.hr REBUILD;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.tr SELECT 1500 + i, i, 't in T' FROM n;
TRUNCATE TABLE dbo.tr;
WITH n AS (SELECT TOP (50) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.tr SELECT 2000 + i, i, 't new' FROM n;
UPDATE dbo.ready SET t_ready = 1;
WHILE (SELECT t_commit FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
COMMIT;
GO
