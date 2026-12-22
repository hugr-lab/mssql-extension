-- vardecimal's transaction, run in the background by generate.sh: open across vardecimal_log1, then rolled back.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_vardecimal;
BEGIN TRANSACTION vardecimal_t;
UPDATE dbo.vd_many SET v = v * 3 + 0.01 WHERE k BETWEEN -300 AND -100;
DELETE FROM dbo.vd_many WHERE k BETWEEN 10 AND 60;
INSERT INTO dbo.vd_many SELECT k + 0.0005, -v, 'in T' FROM dbo.vd_many WHERE k > 500;
UPDATE dbo.vd_many SET k = k + 100000 WHERE k BETWEEN 200 AND 220;
UPDATE dbo.vd_dup SET v = -v WHERE k BETWEEN -1 AND 1;
DELETE FROM dbo.vd_dup WHERE k = 2.5;
INSERT INTO dbo.vd_dup SELECT TOP (40) -2.5, 5000 + column_id FROM sys.all_columns;
UPDATE dbo.vd_heap SET a = 1, d = NULL, e = 0.25 WHERE id IN (2, 3);
DELETE FROM dbo.vd_heap WHERE id = 6;
UPDATE dbo.control SET ready = 1;
WHILE (SELECT COUNT(*) FROM sys.extended_properties WHERE class = 0 AND name = 'vardecimal_done') = 0
	WAITFOR DELAY '00:00:00.200';
ROLLBACK;
GO
