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
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_table_kinds TO DISK = '$(DIR)/table_kinds_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL,
	NAME = 'table_kinds_diff';
GO
