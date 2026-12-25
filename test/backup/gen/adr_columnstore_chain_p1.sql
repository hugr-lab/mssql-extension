-- adr_columnstore_chain, kc_full with two transactions open (adr_columnstore_open.sql), then its first step: a large
-- aborted transaction, a load rolled back, a committed change; kc_log1.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_adr_columnstore_chain;
GO
EXEC dbo.wait_for 'ready', 2;
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kc_full';
GO
UPDATE dbo.go SET n = 1;
EXEC dbo.wait_for 'ended', 2;
DELETE dbo.ready;
GO
BEGIN TRAN;
EXEC dbo.change 1, 'bitmap_first,delta_made,mover,mover_archive,mover_part,max_delta,with_index,over_rows,archive,parted,order_rb_com';
UPDATE dbo.max_delta SET s = REPLICATE(CONVERT(varchar(max), CONCAT(id, '-')), 3000) WHERE id > 20200 AND id % 2 = 0;
ROLLBACK;
EXEC dbo.aborted_kept 'kc_log1';
GO
BEGIN TRAN;
INSERT dbo.load_again WITH (TABLOCK) SELECT 200000 + a.id / 10, 8, 'aborted' FROM dbo.src a CROSS JOIN dbo.src b WHERE b.id <= 90 OPTION (MAXDOP 1);
ROLLBACK;
GO
EXEC dbo.change 2, 'order_com_rb';
GO
CHECKPOINT;
GO
BACKUP LOG bak_adr_columnstore_chain TO DISK = '$(DIR)/kc_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'kc_log1';
GO
