-- adr_columnstore_chain from kc_log2 on: four transactions open across kc_log2 and kc_diff (adr_columnstore_open.sql) and
-- ended before kc_log3; savepoints and DDL rolled back; REORGANIZE over what aborted transactions left (kc_log3); the
-- version cleaner and REORGANIZE again (kc_log4); changes after it, committed and aborted (kc_log5); then the same state
-- as copied pages, a differential and a second full.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_adr_columnstore_chain;
GO
EXEC dbo.wait_for 'ready', 4;
GO
-- The rows the other kind of transaction changed before kc_log1.
EXEC dbo.change 1, 'order_rb_com';
BEGIN TRAN;
EXEC dbo.change 2, 'order_com_rb,bitmap_first';
DELETE dbo.order_com_rb WHERE id % 2 = 0;
ROLLBACK;
EXEC dbo.aborted_kept 'kc_log2';
INSERT dbo.load_again WITH (TABLOCK) SELECT 300000 + a.id / 10, 9, 'again' FROM dbo.src a CROSS JOIN dbo.src b WHERE b.id <= 90 OPTION (MAXDOP 1);
GO
BEGIN TRAN;
UPDATE dbo.savepoint SET v = 20 WHERE id % 5 = 0;
SAVE TRAN one;
UPDATE dbo.savepoint SET v = 21, s = 'undone';
ROLLBACK TRAN one;
UPDATE dbo.savepoint SET v = 22 WHERE id % 5 = 1;
SAVE TRAN two;
DELETE dbo.savepoint WHERE id % 2 = 0;
INSERT dbo.savepoint SELECT id + 30000, 24, 'undone too' FROM dbo.src;
ROLLBACK TRAN two;
DELETE dbo.savepoint WHERE id % 5 = 2;
COMMIT;
GO
BEGIN TRAN;
EXEC dbo.change 3, 'ddl_trunc,ddl_rebuild,ddl_part,ddl_made,ddl_heap,ddl_add';
TRUNCATE TABLE dbo.ddl_trunc;
INSERT dbo.ddl_trunc SELECT id, 70, 'reloaded' FROM dbo.src WHERE id % 2 = 0;
ALTER INDEX cci ON dbo.ddl_rebuild REBUILD;
TRUNCATE TABLE dbo.ddl_part WITH (PARTITIONS (1));
ALTER TABLE dbo.ddl_part SWITCH PARTITION 2 TO dbo.ddl_part_out;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.ddl_made;
DROP INDEX cci ON dbo.ddl_heap;
ALTER TABLE dbo.ddl_add ADD extra int NOT NULL DEFAULT 5;
ROLLBACK;
GO
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kc_log2';
BACKUP DATABASE bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'kc_diff';
GO
UPDATE dbo.go SET n = 2;
EXEC dbo.wait_for 'ended', 6;
GO
-- The tuple mover over delta stores and bitmaps that hold aborted rows, some rows committed since.
UPDATE dbo.mover SET v = 30 WHERE id % 9 = 0;
UPDATE dbo.mover_part SET v = 30 WHERE id % 9 = 0;
ALTER INDEX cci ON dbo.mover REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.mover_archive REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.mover_part REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
BEGIN TRAN;
EXEC dbo.change 4, 'mover,mover_archive,mover_part,delta_made,max_delta';
ROLLBACK;
EXEC dbo.aborted_kept 'kc_log3';
GO
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kc_log3';
GO
EXEC sys.sp_persistent_version_cleanup N'bak_adr_columnstore_chain';
GO
ALTER INDEX cci ON dbo.mover REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.mover_part REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kc_log4';
GO
-- Not the open_* tables: the pages kc_full or kc_diff copied stay theirs to the chain's end.
EXEC dbo.change 5, 'bitmap_first,delta_made,mover,mover_archive,mover_part,savepoint,ddl_trunc,ddl_rebuild,ddl_part,ddl_made,ddl_heap,max_delta,with_index,over_rows,archive,parted,order_rb_com,order_com_rb';
GO
BEGIN TRAN;
EXEC dbo.change 6, 'bitmap_first,delta_made,mover,mover_archive,mover_part,savepoint,ddl_trunc,ddl_rebuild,ddl_part,ddl_made,ddl_heap,max_delta,with_index,over_rows,archive,parted,order_rb_com,order_com_rb';
ROLLBACK;
EXEC dbo.aborted_kept 'kc_log5';
GO
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_log5.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kc_log5';
BACKUP DATABASE bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_diff2.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'kc_diff2';
BACKUP DATABASE bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_full2.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kc_full2';
GO
USE master;
GO
