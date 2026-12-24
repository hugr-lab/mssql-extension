-- in_memory_chain_changes.sql's transaction open across imc_log1: it changes both kinds of tables, waits for the log
-- backup and commits, its changes imc_log2's.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
USE bak_in_memory_chain;
GO
BEGIN TRANSACTION;
UPDATE dbo.c_hash WITH (SNAPSHOT) SET v = v + 1000000 WHERE id BETWEEN 1900 AND 1950;
DELETE dbo.c_long WITH (SNAPSHOT) WHERE id = 119;
INSERT dbo.c_pair WITH (SNAPSHOT) VALUES (90001, 'open across a log', 1, NULL);
INSERT dbo.d_rows VALUES (90001, 1);
INSERT tempdb.dbo.imc_steps VALUES ('open');
EXEC tempdb.dbo.imc_wait 'taken';
COMMIT;
INSERT tempdb.dbo.imc_steps VALUES ('done');
GO
