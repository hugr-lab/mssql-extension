-- The table_kinds fixture's changes after its full (#850's review): change-tracked rows set to themselves -- change
-- tracking rewrites its column on every UPDATE, a value's change or none -- beside one real change, on the uncompressed,
-- the ROW and the PAGE tables; then a differential. mssql_backup_table_changes over the pair lists the real change only.
-- Synthetic values only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_table_kinds;
GO
UPDATE dbo.ct_item SET v = v WHERE id = 1;
UPDATE dbo.ct_item SET s = N'y' WHERE id = 2;
UPDATE dbo.ct_before SET v = v WHERE id IN (1, 2);
UPDATE dbo.ct_row SET v = v WHERE id IN (2, 3);  -- 3 written before tracking began: no tracking column in its record
UPDATE dbo.ct_page SET v = v WHERE id = 5;
-- Graph rows: an edge's own column, an edge gone and one new, a node deleted and one added in a columnstore.
UPDATE dbo.g_friend SET since = 1 WHERE since = 2021;
DELETE FROM dbo.g_ends WHERE what = 'escaped name';
INSERT INTO dbo.g_ends ($from_id, $to_id, what) SELECT a.$node_id, b.$node_id, 'new' FROM dbo.g_city a, dbo.g_city b WHERE a.id = 1 AND b.id = 2;
DELETE FROM dbo.g_cs WHERE id = 2;
INSERT INTO dbo.g_cs VALUES (6);
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_table_kinds TO DISK = '$(DIR)/table_kinds_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL,
	NAME = 'table_kinds_diff';
GO
