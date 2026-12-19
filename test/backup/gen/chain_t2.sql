-- Spec 089 PR 1a: the chain fixture's T2, run in the background by generate.sh after point c07: it changes k and h_slots
-- in one transaction, then waits -- open across c08's log backup and c09's differential -- until chain_c09.sql sets
-- dbo.control.t2_end, and rolls back.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain;
BEGIN TRANSACTION chain_t2;
UPDATE dbo.k SET v = v + 7000 WHERE id BETWEEN 100 AND 119;
DELETE FROM dbo.k WHERE id BETWEEN 200 AND 204;
INSERT INTO dbo.k VALUES (6001, 1, 'k t2 6001', 'k'), (6002, 2, 'k t2 6002', 'k');
DELETE FROM dbo.h_slots WHERE id % 10 = 7;
INSERT INTO dbo.h_slots VALUES (6001, 1, 't2 6001'), (6002, 2, 't2 6002');
WHILE (SELECT t2_end FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
ROLLBACK;
GO
