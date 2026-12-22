-- The adr_chain fixture's transaction open across ac_log2 and ac_diff that ends in a COMMIT before ac_log3 (generate.sh
-- runs it in the background after ac_log1; adr_chain_p2.sql sets dbo.go to 2).
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_adr_chain;
BEGIN TRAN;
UPDATE dbo.o_com SET v = v + 100 WHERE id % 3 = 0;
UPDATE dbo.o_com SET s = REPLICATE('o', 400) WHERE id % 5 = 0;
DELETE dbo.o_com WHERE id % 7 = 0;
INSERT dbo.o_com SELECT id + 5000, 9, 'open' FROM dbo.o_com WHERE id % 11 = 0;
INSERT dbo.ready VALUES ('com');
WHILE (SELECT n FROM dbo.go WITH (READUNCOMMITTED)) < 2
	WAITFOR DELAY '00:00:00.200';
COMMIT;
GO
