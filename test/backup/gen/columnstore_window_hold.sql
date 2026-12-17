-- Spec 090 PR 4: run while generate.sh holds columnstore_window's backup inside its last data pass: each table's change
-- committed (columnstore_window.sql lists them). Each is in the tail, after the tables' pages' copies.
SET NOCOUNT ON;
SET XACT_ABORT ON;
SET LOCK_TIMEOUT 60000;
GO
USE bak_cs_window;
GO
INSERT INTO dbo.cs_delta SELECT id, v, s FROM dbo.src WHERE id BETWEEN 2001 AND 2300 OPTION (MAXDOP 1);
DELETE FROM dbo.cs_delta WHERE id BETWEEN 101 AND 150;
UPDATE dbo.cs_delta SET v = -v, s = CONCAT('u', id) WHERE id BETWEEN 201 AND 220;
GO
ALTER INDEX cci ON dbo.cs_reorg REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.cs_reorg_big REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
INSERT INTO dbo.cs_bulk WITH (TABLOCK) SELECT id, v, s FROM dbo.src WHERE id <= 110000 OPTION (MAXDOP 1);
GO
INSERT INTO dbo.cs_new_delta SELECT id, v, s FROM dbo.src WHERE id BETWEEN 5001 AND 5100 OPTION (MAXDOP 1);
DELETE FROM dbo.cs_bitmap WHERE id % 50 = 1;
DELETE FROM dbo.cs_bitmap_split WHERE id % 4 = 0;
GO
