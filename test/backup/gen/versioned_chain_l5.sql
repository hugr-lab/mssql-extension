-- The versioned_chain fixture's last two log backups: vc_log5 with T (versioned_chain_t.sql) open at its end, vc_log6 with
-- T rolled back and the ghosts cleaned up.
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT t_ready FROM bak_versioned.dbo.ready WITH (READUNCOMMITTED)) = 0
BEGIN
	IF @waited >= 300 THROW 50001, 'versioned_chain: T did not make its changes in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP LOG bak_versioned TO DISK = '$(DIR)/vc_log5.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'vc_log5';
GO
UPDATE bak_versioned.dbo.control SET t_end = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_versioned') AND session_id <> @@SPID AND is_user_process = 1)
BEGIN
	IF @waited >= 300 THROW 50002, 'versioned_chain: T did not end 60 s after it was told to', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
WAITFOR DELAY '00:00:11';
GO
BACKUP LOG bak_versioned TO DISK = '$(DIR)/vc_log6.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'vc_log6';
GO
