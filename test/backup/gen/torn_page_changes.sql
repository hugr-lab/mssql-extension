-- The torn_page fixture's changes after its full: a log backup, a differential and another log backup, each after some
-- (torn_log1, torn_diff, paired as torn_over, torn_log2).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_torn;
GO
UPDATE dbo.torn_key SET v = -v WHERE id % 7 = 0;
DELETE dbo.torn_heap WHERE id % 10 = 0;
UPDATE dbo.torn_page SET v = -v WHERE id % 11 = 0;
GO
BACKUP LOG bak_torn TO DISK = '$(DIR)/torn_log1.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'torn_log1';
GO
UPDATE dbo.torn_before SET v = -v WHERE id > 2500;
UPDATE dbo.torn_lob SET s = s + 'more' WHERE id % 4 = 0;
DELETE dbo.torn_cs WHERE id % 13 = 0;
CHECKPOINT;
GO
BACKUP DATABASE bak_torn TO DISK = '$(DIR)/torn_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'torn_diff';
GO
UPDATE dbo.torn_key SET v = 0 WHERE id % 5 = 0;
INSERT dbo.torn_heap SELECT id + 10000, v, b FROM dbo.torn_before WHERE id <= 100;
GO
BACKUP LOG bak_torn TO DISK = '$(DIR)/torn_log2.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'torn_log2';
GO
