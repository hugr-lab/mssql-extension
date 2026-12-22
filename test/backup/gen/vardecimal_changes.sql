-- vardecimal's changes after its full: rows changed under the format, and the format turned on (vd_plain) and off (vd_off)
-- over rows whose values stay as they are, which the change functions list as no change; a log backup taken while
-- vardecimal_t.sql's transaction is open, one after it rolled back and the changes, then a differential.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_vardecimal;
GO
DECLARE @waited int = 0;
WHILE (SELECT ready FROM dbo.control WITH (READUNCOMMITTED)) = 0
BEGIN
	IF @waited >= 300 THROW 50001, 'vardecimal: the transaction did not make its changes in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP LOG bak_vardecimal TO DISK = '$(DIR)/vardecimal_log1.trn' WITH FORMAT, INIT, NAME = 'vardecimal_log1';
GO
EXEC sp_addextendedproperty 'vardecimal_done', 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID('bak_vardecimal') AND session_id <> @@SPID)
BEGIN
	IF @waited >= 300 THROW 50002, 'vardecimal: the transaction did not end in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
UPDATE dbo.vd_many SET v = NULL WHERE k BETWEEN 0 AND 30;
INSERT INTO dbo.vd_many SELECT k + 0.0007, v, REPLICATE('n', 60) FROM dbo.vd_many WHERE k BETWEEN -900 AND -700;
DELETE FROM dbo.vd_dup WHERE v % 7 = 0;
UPDATE dbo.vd_heap SET b = 0.5 WHERE id = 2;
UPDATE dbo.vd_heap SET s = 'same decimals' WHERE id = 5;
DELETE FROM dbo.vd_key WHERE id = 4;
INSERT INTO dbo.vd_key VALUES (2.5, 5, -3, N'e');
UPDATE dbo.vd_after SET a = -a WHERE id = 7;
EXEC sp_tableoption 'dbo.vd_plain', 'vardecimal storage format', 1;
EXEC sp_tableoption 'dbo.vd_off', 'vardecimal storage format', 0;
GO
BACKUP LOG bak_vardecimal TO DISK = '$(DIR)/vardecimal_log2.trn' WITH FORMAT, INIT, NAME = 'vardecimal_log2';
GO
BACKUP DATABASE bak_vardecimal TO DISK = '$(DIR)/vardecimal_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL,
	NAME = 'vardecimal_diff';
GO
