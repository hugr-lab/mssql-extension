-- Spec 089 PR 1a: the chain fixture's point c02 (L): T1 (chain_t1.sql) has made its changes -- waited for by its last
-- statement's rows -- and stays open; the log backup taken under it (T1 spans this log backup and the next).
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT COUNT(*) FROM bak_chain.dbo.h WITH (READUNCOMMITTED) WHERE id > 5000) < 2
BEGIN
	IF @waited >= 300 THROW 50001, 'chain: T1 made no change in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c02_log.trn' WITH FORMAT, INIT, NAME = 'chain_c02_log';
GO
