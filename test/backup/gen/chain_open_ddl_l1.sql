-- Spec 090 (row counts): the chain_open_ddl fixture's first log backup, taken while T is open (T's changes made).
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT t_ready FROM bak_chain_ddl.dbo.ready WITH (READUNCOMMITTED)) = 0
BEGIN
	IF @waited >= 300 THROW 50001, 'chain_open_ddl: T did not make its changes in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
BACKUP LOG bak_chain_ddl TO DISK = '$(DIR)/cod_log1.trn' WITH FORMAT, INIT, NAME = 'cod_log1';
GO
