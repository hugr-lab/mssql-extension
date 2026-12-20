-- Spec 090 chain mode, the columnstore part (097): the chain fixture's T3, run in the background by generate.sh after
-- point c12: it deletes from both of cci_bm's compressed rowgroups (through its delete bitmap), updates and grows
-- cci_ds's delta store, in one transaction, then waits -- open across c13's log backup -- until chain_c14.sql sets
-- dbo.cci_control.t3_commit, and commits: undone in c13's version, redone and kept in c14's.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain;
BEGIN TRANSACTION chain_t3;
DELETE FROM dbo.cci_bm WHERE id % 100 = 3;
UPDATE dbo.cci_ds SET v = v + 500 WHERE id <= 20;
INSERT INTO dbo.cci_ds VALUES (7001, 1, 't3 7001'), (7002, 2, 't3 7002');
WHILE (SELECT t3_commit FROM dbo.cci_control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
COMMIT;
GO
