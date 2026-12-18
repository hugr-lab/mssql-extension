-- Spec 089 PR 1a: the chain fixture's point c04 (L): T1 told to commit and waited for; h_rebuild REBUILT (every row
-- moved); its log backup.
SET NOCOUNT ON;
GO
UPDATE bak_chain.dbo.control SET t1_commit = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_chain') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50002, 'chain: T1 did not end 60 s after it was told to commit', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF (SELECT COUNT(*) FROM bak_chain.dbo.k WHERE id > 5000) <> 2 OR (SELECT COUNT(*) FROM bak_chain.dbo.h WHERE id > 5000) <> 2
	THROW 50007, 'chain: T1 ended without committing its changes', 1;
GO
USE bak_chain;
GO
ALTER TABLE dbo.h_rebuild REBUILD;
GO
USE master;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c04_log.trn' WITH FORMAT, INIT, NAME = 'chain_c04_log';
GO
