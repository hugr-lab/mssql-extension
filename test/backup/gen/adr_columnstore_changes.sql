-- adr_columnstore's differential: committed changes over rows the aborted transactions of adr_columnstore.sql left
-- versions of, and another aborted transaction.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_adr_columnstore;
GO
DELETE dbo.c_del WHERE id % 9 = 0 AND id % 2 = 0;
UPDATE dbo.c_open SET v = 100 WHERE id % 9 = 3;
UPDATE dbo.c_mixed SET v = 100 WHERE id % 9 = 4;
INSERT dbo.d_trunc VALUES (9001, 1, 'after');
GO
BEGIN TRAN;
DELETE dbo.c_del WHERE id % 9 = 1;
UPDATE dbo.c_open SET v = 0, s = 'undone' WHERE id % 2 = 0;
DELETE dbo.c_arch;
TRUNCATE TABLE dbo.d_heap;
ROLLBACK;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_columnstore TO DISK = '$(DIR)/adr_columnstore_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'adr_columnstore_diff';
GO
