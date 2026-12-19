-- Spec 089 PR 1a: the chain fixture's point c01 (L), chain.sql's tables: T0 told to commit and waited for; committed
-- changes -- k's and h's rows updated, deleted and inserted, lob_t's values stored off row replaced, grown and shrunk in
-- row -- then its log backup.
SET NOCOUNT ON;
GO
UPDATE bak_chain.dbo.control SET t0_commit = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_chain') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50005, 'chain: T0 did not end 60 s after it was told to commit', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF (SELECT COUNT(*) FROM bak_chain.dbo.h_load) <> 1200 OR (SELECT COUNT(*) FROM bak_chain.dbo.k WHERE id BETWEEN 4001 AND 4005) <> 5
	OR (SELECT COUNT(*) FROM bak_chain.dbo.t0_upd WHERE v > 1000) <> 20
	THROW 50006, 'chain: T0 ended without committing its changes', 1;
GO
USE bak_chain;
GO
UPDATE dbo.k SET v = v + 100, note = CONCAT('k ', id, ' c01') WHERE id % 50 = 0;
DELETE FROM dbo.k WHERE id BETWEEN 700 AND 709;
INSERT INTO dbo.k SELECT 3000 + id, id, CONCAT('k new ', id), 'k' FROM dbo.quiet WHERE id <= 20;
UPDATE dbo.h SET v = v + 100 WHERE id % 50 = 0;
DELETE FROM dbo.h WHERE id BETWEEN 700 AND 709;
INSERT INTO dbo.h SELECT 3000 + id, id, CONCAT('h new ', id), 'h' FROM dbo.quiet WHERE id <= 20;
UPDATE dbo.lob_t SET doc = REPLICATE(CAST(CONCAT('lob c01 ', id, ' ') AS varchar(max)), 2500) WHERE id % 4 = 2;
UPDATE dbo.lob_t SET doc = REPLICATE(CAST(CONCAT('grown ', id, ' ') AS varchar(max)), 2000) WHERE id % 8 = 1;
UPDATE dbo.lob_t SET doc = CONCAT('shrunk ', id) WHERE id % 8 = 6;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c01_log.trn' WITH FORMAT, INIT, NAME = 'chain_c01_log';
GO
