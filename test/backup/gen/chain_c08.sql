-- Spec 089 PR 1a: the chain fixture's point c08 (L): T2 (chain_t2.sql) has made its changes -- waited for by its last
-- statement's rows -- and stays open; the log backup taken under it.
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT COUNT(*) FROM bak_chain.dbo.h_slots WITH (READUNCOMMITTED) WHERE id > 6000) < 2
BEGIN
	IF @waited >= 300 THROW 50003, 'chain: T2 made no change in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c08_log.trn' WITH FORMAT, INIT, NAME = 'chain_c08_log';
GO
