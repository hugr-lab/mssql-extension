-- Spec 090 C3's speed-ups (PR 6): the chain_bulk fixture after cb_log1: T told to go on and waited for, then the rest.
SET NOCOUNT ON;
GO
UPDATE bak_chain_bulk.dbo.control SET t_go = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_chain_bulk') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50002, 'chain_bulk: T did not end 60 s after it was told to go on', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF (SELECT COUNT(*) FROM bak_chain_bulk.dbo.open_load) <> 3050
	THROW 50003, 'chain_bulk: T ended without committing its rows', 1;
GO
USE bak_chain_bulk;
GO
UPDATE dbo.loaded SET v = CONCAT('updated again ', id) WHERE id % 400 = 0;
DELETE FROM dbo.grown WHERE id % 100 = 7;
GO
BACKUP LOG bak_chain_bulk TO DISK = '$(DIR)/cb_log2.trn' WITH FORMAT, INIT, NAME = 'cb_log2';
GO
SELECT id, v INTO dbo.loaded_before_full FROM dbo.src;
INSERT INTO dbo.taken WITH (TABLOCK) SELECT id + 10000, v FROM dbo.src;
UPDATE dbo.appended SET v.WRITE('and before the full', NULL, NULL) WHERE id % 5 = 0;
GO
BACKUP DATABASE bak_chain_bulk TO DISK = '$(DIR)/cb_full2.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'cb_full2';
GO
UPDATE dbo.indexed SET v = 'in cb_log3' WHERE id = 5;
DROP TABLE dbo.taken;
CHECKPOINT;
SELECT id, v INTO dbo.taker FROM dbo.src;
INSERT INTO dbo.grown WITH (TABLOCK) SELECT id + 20000, v FROM dbo.src;
GO
BACKUP LOG bak_chain_bulk TO DISK = '$(DIR)/cb_log3.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'cb_log3';
GO
ALTER DATABASE bak_chain_bulk SET RECOVERY FULL;
GO
UPDATE dbo.loaded SET v = 'last' WHERE id = 1;
GO
BACKUP LOG bak_chain_bulk TO DISK = '$(DIR)/cb_log4.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'cb_log4';
GO
