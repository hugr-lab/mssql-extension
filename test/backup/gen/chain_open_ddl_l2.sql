-- Spec 090 (row counts): the chain_open_ddl fixture's second log backup: T told to commit and waited for, then rows
-- changed in each table after it (no checkpoint asked for: counted from the rows' records).
SET NOCOUNT ON;
GO
UPDATE bak_chain_ddl.dbo.control SET t_commit = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_chain_ddl') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50002, 'chain_open_ddl: T did not end 60 s after it was told to commit', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF (SELECT COUNT(*) FROM bak_chain_ddl.dbo.tr) <> 50
	THROW 50003, 'chain_open_ddl: T ended without committing its changes', 1;
GO
USE bak_chain_ddl;
GO
WITH n AS (SELECT TOP (7) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.r SELECT 3000 + i, i, 'r after' FROM n;
DELETE FROM dbo.hr WHERE id <= 3;
WITH n AS (SELECT TOP (5) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.tr SELECT 3000 + i, i, 't after' FROM n;
GO
USE master;
GO
BACKUP LOG bak_chain_ddl TO DISK = '$(DIR)/cod_log2.trn' WITH FORMAT, INIT, NAME = 'cod_log2';
GO
DBCC TRACEOFF (3505, -1) WITH NO_INFOMSGS;
GO
