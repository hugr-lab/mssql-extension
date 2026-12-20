-- Spec 090 C3: chain_fulls after cf_log2 (chain_fulls.sql), T (chain_fulls_t.sql) running in the background: the second
-- full taken while T is open, then T committed, and the log backups and the differential after it.
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT COUNT(*) FROM bak_chain_fulls.dbo.k WITH (READUNCOMMITTED) WHERE id > 5000) < 2
BEGIN
	IF @waited >= 300 THROW 50001, 'chain_fulls: T made no change in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP DATABASE bak_chain_fulls TO DISK = '$(DIR)/cf_full2.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'cf_full2';
GO
USE bak_chain_fulls;
GO
UPDATE dbo.k SET v = v + 300, note = CONCAT('k ', id, ' f2') WHERE id BETWEEN 60 AND 80;
WITH n AS (SELECT TOP (30) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.h SELECT 4000 + i, i, CONCAT('h ', 4000 + i, ' f2') FROM n;
UPDATE dbo.control SET t_commit = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_tran_active_transactions WHERE name = 'chain_fulls_t')
BEGIN
	IF @waited >= 300 THROW 50002, 'chain_fulls: T did not commit in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP LOG bak_chain_fulls TO DISK = '$(DIR)/cf_log3.trn' WITH FORMAT, INIT, NAME = 'cf_log3';
GO
UPDATE dbo.lob SET doc = REPLICATE(N'changed ', 1200) WHERE id BETWEEN 20 AND 30;
DELETE FROM dbo.k WHERE id BETWEEN 400 AND 420;
GO
BACKUP DATABASE bak_chain_fulls TO DISK = '$(DIR)/cf_diff2.bak' WITH DIFFERENTIAL, FORMAT, INIT, COMPRESSION,
	NAME = 'cf_diff2';
GO
TRUNCATE TABLE dbo.tr;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.tr SELECT i, i * 10 FROM n;
UPDATE dbo.h SET v = v + 400 WHERE id BETWEEN 1000 AND 1010;
GO
BACKUP LOG bak_chain_fulls TO DISK = '$(DIR)/cf_log4.trn' WITH FORMAT, INIT, NAME = 'cf_log4';
GO
USE master;
GO
