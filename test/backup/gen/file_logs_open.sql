-- Spec 101 E15: the file_logs fixture's transaction (file_logs.sql), run in the background by generate.sh: changes rows
-- of every filegroup, then waits, open, over file_logs_backup.sql's first backups, and rolls back when told.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_filelogs;
BEGIN TRANSACTION;
UPDATE dbo.t_main SET v = 'open' WHERE id % 100 = 99;
UPDATE dbo.t_a SET v = 'open' WHERE id % 100 = 99;
UPDATE dbo.t_b SET v = 'open' WHERE id % 100 = 99;
UPDATE dbo.t_part SET v = 'open' WHERE id % 100 = 99;
INSERT INTO dbo.t_heap SELECT i + 900000, 'open' FROM dbo.n WHERE i <= 100;
INSERT INTO dbo.opened VALUES (1);
WHILE NOT EXISTS (SELECT 1 FROM dbo.told WITH (READUNCOMMITTED))
	WAITFOR DELAY '00:00:00.200';
ROLLBACK;
GO
