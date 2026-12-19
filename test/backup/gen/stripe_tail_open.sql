-- Spec 101 part 4: the stripe_tail fixture's open transaction (stripe_tail.sql), run in the background by generate.sh:
-- 400 rows inserted into dbo.wide and 40 updated, then it waits -- open -- until stripe_tail_backup.sql has set
-- dbo.control.backups_done, and rolls back.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_stripe_tail;
BEGIN TRANSACTION stripe_tail;
WITH n AS (SELECT TOP (400) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.wide (id, n, pad) SELECT 1000 + i, i, CONCAT('open ', i) FROM n;
UPDATE dbo.wide SET n = n + 1000, pad = 'open update' WHERE id <= 40;
WHILE (SELECT backups_done FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
ROLLBACK;
GO
