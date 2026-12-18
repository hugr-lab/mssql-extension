-- Spec 089 PR 1a: the chain fixture's point c00 (D): T0 (chain_t0.sql) has loaded h_load and changed k and stays
-- open; the FULL taken under it -- the base of every differential of the chain -- and its log backup.
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT COUNT(*) FROM bak_chain.dbo.k WITH (READUNCOMMITTED) WHERE id > 4000 AND id < 5000) < 5
BEGIN
	IF @waited >= 300 THROW 50000, 'chain: T0 made no change in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP DATABASE bak_chain TO DISK = '$(DIR)/chain_c00_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'chain_c00_full';
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c00_log.trn' WITH FORMAT, INIT, NAME = 'chain_c00_log';
GO
