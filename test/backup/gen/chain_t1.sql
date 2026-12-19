-- Spec 089 PR 1a: the chain fixture's T1, run in the background by generate.sh after point c01: it changes k and h in
-- one transaction, then waits -- open across c02's log backup and c03's differential -- until chain_c04.sql sets
-- dbo.control.t1_commit, and commits. Its changes are made before c03's checkpoint, so their pages' LSNs lie below it
-- in every later backup: what the older state's watermark is for (spec 089 D2). Its deletes are on another page of k
-- than its updates: the ghosts they leave are cleaned up after the commit, which writes their page again, while the
-- updated rows' page keeps the LSN of T1's update (the feed check's case, asserted by mssql_backup_chain_feed.test).
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain;
BEGIN TRANSACTION chain_t1;
UPDATE dbo.k SET v = v + 1000, note = CONCAT('k ', id, ' t1') WHERE id <= 10;
DELETE FROM dbo.k WHERE id BETWEEN 1300 AND 1302;
INSERT INTO dbo.k VALUES (5001, 1, 'k t1 5001', 'k'), (5002, 2, 'k t1 5002', 'k');
UPDATE dbo.h SET v = v + 1000, note = CONCAT('h ', id, ' t1') WHERE id <= 10;
DELETE FROM dbo.h WHERE id BETWEEN 1300 AND 1302;
INSERT INTO dbo.h VALUES (5001, 1, 'h t1 5001', 'h'), (5002, 2, 'h t1 5002', 'h');
WHILE (SELECT t1_commit FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
COMMIT;
GO
