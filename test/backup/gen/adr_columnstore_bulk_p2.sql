-- adr_columnstore_bulk from kb_log2 on: two loads open under BULK_LOGGED (kb_log2), ended before kb_log3 beside a load
-- rolled back and a committed one; FULL again (kb_log4); accelerated database recovery off, an ordinary rollback
-- (kb_log5); on again (kb_log6); then the same state as copied pages, a differential and a second full.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_adr_columnstore_bulk;
GO
EXEC dbo.wait_for 'ready', 2;
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kb_log2';
GO
UPDATE dbo.go SET n = 1;
EXEC dbo.wait_for 'ended', 2;
GO
BEGIN TRAN;
INSERT dbo.load_again WITH (TABLOCK) SELECT 200000 + a.id / 10, 8, 'aborted' FROM dbo.src a CROSS JOIN dbo.src b WHERE b.id <= 90 OPTION (MAXDOP 1);
ROLLBACK;
INSERT dbo.load_again WITH (TABLOCK) SELECT 300000 + a.id / 10, 9, 'again' FROM dbo.src a CROSS JOIN dbo.src b WHERE b.id <= 90 OPTION (MAXDOP 1);
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kb_log3';
GO
ALTER DATABASE bak_adr_columnstore_bulk SET RECOVERY FULL;
GO
EXEC dbo.change 3, 'setting';
BEGIN TRAN;
EXEC dbo.change 4, 'setting';
DELETE dbo.load_again WHERE id % 2 = 0;
ROLLBACK;
EXEC dbo.aborted_kept 'kb_log4';
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kb_log4';
GO
EXEC sys.sp_persistent_version_cleanup N'bak_adr_columnstore_bulk';
GO
USE master;
ALTER DATABASE bak_adr_columnstore_bulk SET ACCELERATED_DATABASE_RECOVERY = OFF WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_columnstore_bulk;
GO
EXEC dbo.change 5, 'setting';
BEGIN TRAN;
EXEC dbo.change 6, 'setting';
ROLLBACK;
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_log5.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kb_log5';
GO
USE master;
ALTER DATABASE bak_adr_columnstore_bulk SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_columnstore_bulk;
GO
EXEC dbo.change 7, 'setting';
BEGIN TRAN;
EXEC dbo.change 8, 'setting';
ROLLBACK;
EXEC dbo.aborted_kept 'kb_log6';
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_log6.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kb_log6';
BACKUP DATABASE bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'kb_diff';
BACKUP DATABASE bak_adr_columnstore_bulk TO DISK = '$(DIR)/kb_full2.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kb_full2';
GO
USE master;
GO
