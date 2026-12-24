-- Spec 090 (C5, row counts): the chain_savepoint fixture's second and third log backups: marks committed one by one with
-- T open (a checkpoint among them), T told to commit and waited for, rows after it, then rows between csp_log2 and csp_log3,
-- each apart from the next (a time read must have a transaction after it in its log backup).
SET NOCOUNT ON;
GO
USE bak_chain_save;
GO
INSERT INTO dbo.marks VALUES (1);
WAITFOR DELAY '00:00:00.050';
INSERT INTO dbo.marks VALUES (2);
CHECKPOINT;
WAITFOR DELAY '00:00:00.050';
INSERT INTO dbo.marks VALUES (3);
WAITFOR DELAY '00:00:00.050';
INSERT INTO dbo.marks VALUES (4);
WAITFOR DELAY '00:00:00.050';
INSERT INTO dbo.marks VALUES (5);
WAITFOR DELAY '00:00:00.050';
UPDATE dbo.control SET t_commit = 1;
GO
USE master;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_chain_save') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50002, 'chain_savepoint: T did not end 60 s after it was told to commit', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF (SELECT COUNT(*) FROM bak_chain_save.dbo.twice) <> 6
	THROW 50003, 'chain_savepoint: T ended without committing its changes', 1;
GO
USE bak_chain_save;
GO
EXEC dbo.add_rows 'save_ck', 900, 1;
GO
BACKUP LOG bak_chain_save TO DISK = '$(DIR)/csp_log2.trn' WITH FORMAT, INIT, NAME = 'csp_log2';
GO
EXEC dbo.add_rows 'save', 900, 1;
WAITFOR DELAY '00:00:00.050';
EXEC dbo.add_rows 'kept', 900, 2;
WAITFOR DELAY '00:00:00.050';
INSERT INTO dbo.marks VALUES (6);
GO
BACKUP LOG bak_chain_save TO DISK = '$(DIR)/csp_log3.trn' WITH FORMAT, INIT, NAME = 'csp_log3';
GO
