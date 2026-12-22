-- The adr_on fixture's transaction open across ao_log4, accelerated database recovery off again (generate.sh runs it in
-- the background before adr_on_p2.sql, which sets dbo.go to 1): its rows carry no versions, so they are undone, though
-- a key of dbo.w is the transaction's own id.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_adr_on;
BEGIN TRAN;
UPDATE dbo.w SET v = 2;
DELETE dbo.u WHERE id % 9 = 0;
IF NOT EXISTS (SELECT 1 FROM dbo.w WHERE id = CURRENT_TRANSACTION_ID())
	THROW 50000, 'no key of dbo.w is the transaction''s id', 1;
INSERT dbo.ready VALUES ('open');
WHILE (SELECT n FROM dbo.go WITH (READUNCOMMITTED)) < 1
	WAITFOR DELAY '00:00:00.200';
ROLLBACK;
GO
