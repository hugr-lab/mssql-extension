-- Spec 090 chain mode, the columnstore part (097): the chain fixture's point c13 (L): T3 (chain_t3.sql) has made its
-- changes -- waited for by its last statement's rows -- and stays open; the log backup taken under it.
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT COUNT(*) FROM bak_chain.dbo.cci_ds WITH (READUNCOMMITTED) WHERE id > 7000) < 2
BEGIN
	IF @waited >= 300 THROW 50011, 'chain: T3 made no change in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c13_log.trn' WITH FORMAT, INIT, NAME = 'chain_c13_log';
GO
