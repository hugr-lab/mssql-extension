-- Spec 101 E11: the partial fixture's transaction (partial.sql), run in the background by generate.sh: changes tables of
-- PRIMARY and of fg_rw, then waits, open, until partial_backup.sql is done, and rolls back.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_partial;
BEGIN TRANSACTION;
UPDATE dbo.t_primary SET v = 'open' WHERE id % 100 = 4;
UPDATE dbo.t_rw SET v = 'open' WHERE id % 100 = 4;
UPDATE dbo.t_part SET v = 'open' WHERE id % 100 = 4 AND id >= 1000;
INSERT INTO dbo.t_primary SELECT i + 7000, 'open' FROM dbo.n WHERE i <= 300;
INSERT INTO dbo.t_rw SELECT i + 7000, 'open' FROM dbo.n WHERE i <= 300;
INSERT INTO dbo.opened VALUES (1);
WHILE NOT EXISTS (SELECT 1 FROM dbo.told WITH (READUNCOMMITTED))
	WAITFOR DELAY '00:00:00.200';
ROLLBACK;
GO
