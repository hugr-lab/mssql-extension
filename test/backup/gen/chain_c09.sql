-- Spec 089 PR 1a: the chain fixture's point c09 (D): a differential while T2 is open (undone in this state's recovery);
-- then T2 told to roll back and waited for; the log backup (T2's compensations in it).
SET NOCOUNT ON;
GO
BACKUP DATABASE bak_chain TO DISK = '$(DIR)/chain_c09_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'chain_c09_diff';
GO
UPDATE bak_chain.dbo.control SET t2_end = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_chain') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50004, 'chain: T2 did not end 60 s after it was told to roll back', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF EXISTS (SELECT 1 FROM bak_chain.dbo.k WHERE id > 6000) OR EXISTS (SELECT 1 FROM bak_chain.dbo.h_slots WHERE id > 6000)
	THROW 50008, 'chain: T2 ended without rolling back', 1;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c09_log.trn' WITH FORMAT, INIT, NAME = 'chain_c09_log';
GO
