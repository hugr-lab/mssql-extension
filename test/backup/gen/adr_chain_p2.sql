-- adr_chain from ac_log2 on: the two transactions open (adr_chain_rb.sql, adr_chain_com.sql) across ac_log2 and
-- ac_diff and ended before ac_log3; aborted transactions one after another; rollbacks to savepoints; DDL aborted beside
-- rows; then the version cleaner, whose records take the aborted rows off the pages (ac_log4), and changes after it.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_adr_chain;
GO
DECLARE @w int = 0;
WHILE (SELECT COUNT(*) FROM dbo.ready WITH (READUNCOMMITTED) WHERE who IN ('rb', 'com')) < 2
BEGIN
	IF @w > 300 THROW 50000, 'adr_chain: the open transactions did not make their changes', 1;
	SET @w += 1;
	WAITFOR DELAY '00:00:00.200';
END
GO
BEGIN TRAN;
EXEC dbo.change 4, 'u,d,h,hr,kp,lob,cc';
ROLLBACK;
GO
BEGIN TRAN;
EXEC dbo.change 5, 'u,d,h,hr,kp,lob,cc';
ROLLBACK;
GO
BEGIN TRAN;
UPDATE dbo.sv SET v = 20 WHERE id % 5 = 0;
SAVE TRAN one;
UPDATE dbo.sv SET v = 21, s = 'undone';
ROLLBACK TRAN one;
UPDATE dbo.sv SET v = 22 WHERE id % 5 = 1;
SAVE TRAN two;
UPDATE dbo.sv SET v = 24, s = 'undone too' WHERE id % 2 = 0;
ROLLBACK TRAN two;
UPDATE dbo.sv SET v = 23 WHERE id % 5 = 2;
COMMIT;
GO
CHECKPOINT;
GO
BACKUP LOG bak_adr_chain TO DISK = '$(DIR)/ac_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ac_log2';
BACKUP DATABASE bak_adr_chain TO DISK = '$(DIR)/ac_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'ac_diff';
GO
UPDATE dbo.go SET n = 2;
GO
DECLARE @w int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_tran_locks WHERE resource_database_id = DB_ID() AND request_session_id <> @@SPID AND resource_type = 'KEY')
BEGIN
	IF @w > 300 THROW 50000, 'adr_chain: the open transactions did not end', 1;
	SET @w += 1;
	WAITFOR DELAY '00:00:00.200';
END
GO
EXEC dbo.change 6, 'd,hr,lob,o_rb,o_com';
GO
BEGIN TRAN;
EXEC dbo.change 7, 'u,kp,ct,tr,rb,dt,o_rb,o_com';
TRUNCATE TABLE dbo.tr;
INSERT dbo.tr SELECT id, 70, 'reloaded' FROM dbo.sv WHERE id % 2 = 0;
TRUNCATE TABLE dbo.ct;
INSERT dbo.ct SELECT id, 70, 'reloaded' FROM dbo.sv WHERE id % 2 = 0;
ALTER TABLE dbo.rb REBUILD WITH (DATA_COMPRESSION = PAGE);
ALTER TABLE dbo.dt ADD extra int NOT NULL DEFAULT 5;
ALTER TABLE dbo.dt ALTER COLUMN v bigint NOT NULL;
CREATE TABLE dbo.made (id int);
ROLLBACK;
GO
CHECKPOINT;
GO
BACKUP LOG bak_adr_chain TO DISK = '$(DIR)/ac_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ac_log3';
GO
EXEC sys.sp_persistent_version_cleanup N'bak_adr_chain';
CHECKPOINT;
GO
BACKUP LOG bak_adr_chain TO DISK = '$(DIR)/ac_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ac_log4';
GO
EXEC dbo.change 8, 'u,d,h,hr,kp,lob,cc,ct,tr,rb,dt,sv,o_rb,o_com';
GO
BEGIN TRAN;
EXEC dbo.change 9, 'u,d,h,hr,kp,lob,cc,ct,tr,rb,dt,o_rb,o_com';
ROLLBACK;
GO
BACKUP LOG bak_adr_chain TO DISK = '$(DIR)/ac_log5.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ac_log5';
GO
-- The pages as they are at ac_log5's end, the aborted transaction's rows still on them.
BACKUP DATABASE bak_adr_chain TO DISK = '$(DIR)/ac_diff2.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'ac_diff2';
GO
USE master;
GO
