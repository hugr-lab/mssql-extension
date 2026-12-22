-- The adr_chain fixture's transaction open across ac_full that ends in a ROLLBACK before ac_log1 (generate.sh runs it in
-- the background before adr_chain_p1.sql, which sets dbo.go to 1): its rows are on ac_full's pages, and nothing writes
-- those pages after, so ac_diff holds none of them.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_adr_chain;
BEGIN TRAN;
UPDATE dbo.e_rb SET v = v + 100 WHERE id % 3 = 0;
UPDATE dbo.e_rb SET s = 'early' WHERE id % 5 = 0;
DELETE dbo.e_rb WHERE id % 7 = 0;
INSERT dbo.e_rb SELECT id + 5000, 9, 'open' FROM dbo.e_rb WHERE id % 11 = 0;
INSERT dbo.ready VALUES ('e_rb');
WHILE (SELECT n FROM dbo.go WITH (READUNCOMMITTED)) < 1
	WAITFOR DELAY '00:00:00.200';
ROLLBACK;
GO
