-- Spec 090 (C5, row counts): the chain_savepoint fixture's first log backup, taken while T is open (T's changes made).
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT t_ready FROM bak_chain_save.dbo.ready WITH (READUNCOMMITTED)) = 0
BEGIN
	IF @waited >= 300 THROW 50001, 'chain_savepoint: T did not make its changes in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP LOG bak_chain_save TO DISK = '$(DIR)/csp_log1.trn' WITH FORMAT, INIT, NAME = 'csp_log1';
GO
