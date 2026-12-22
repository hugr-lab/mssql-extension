-- The adr fixture's changes after its full: a committed transaction and an aborted one over rows of both kinds, then a
-- differential (adr_diff, paired as adr_over).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_adr;
GO
UPDATE dbo.a_key SET v = 30 WHERE id % 4 = 0;
DELETE dbo.a_heap WHERE id % 50 = 0;
UPDATE dbo.a_heap_row SET v = 31, s = 'committed' WHERE id % 9 = 0;
GO
BEGIN TRAN;
UPDATE dbo.a_key SET v = 32, s = REPLICATE('z', 300);
UPDATE dbo.a_heap SET v = 33 WHERE id % 2 = 0;
DELETE dbo.a_heap_row;
UPDATE dbo.a_key_page SET v = 34, s = CONVERT(varchar(12), id * 31);
ROLLBACK;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_adr TO DISK = '$(DIR)/adr_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL,
	NAME = 'adr_diff';
GO
