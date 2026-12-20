-- Spec 090 C3: chain_fulls' T, run in the background by generate.sh after cf_log2: it changes k and h in one
-- transaction and waits -- open across cf_full2 -- until chain_fulls_f2.sql sets dbo.control.t_commit, then commits.
-- Its changes lie below cf_full2's LastLSN and are undone in cf_full2's recovered state, committed in every version
-- after it: what a version's W is for, across the full.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain_fulls;
BEGIN TRANSACTION chain_fulls_t;
UPDATE dbo.k SET v = v + 1000, note = CONCAT('k ', id, ' t') WHERE id <= 10;
DELETE FROM dbo.h WHERE id BETWEEN 300 AND 302;
INSERT INTO dbo.k VALUES (5001, 1, 'k t 5001'), (5002, 2, 'k t 5002');
WHILE (SELECT t_commit FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
COMMIT;
GO
