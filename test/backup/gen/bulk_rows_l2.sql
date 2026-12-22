-- Spec 090 (row counts): the bulk_rows fixture's second log backup, T told to commit and waited for.
SET NOCOUNT ON;
GO
UPDATE bak_bulk_rows.dbo.control SET t_commit = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_bulk_rows') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50002, 'bulk_rows: T did not end 60 s after it was told to commit', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF (SELECT COUNT(*) FROM bak_bulk_rows.dbo.open_plain) <> 1000
	THROW 50003, 'bulk_rows: T ended without committing its changes', 1;
GO
BACKUP LOG bak_bulk_rows TO DISK = '$(DIR)/br_log2.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'br_log2';
GO
DBCC TRACEOFF (3505, -1) WITH NO_INFOMSGS;
GO
