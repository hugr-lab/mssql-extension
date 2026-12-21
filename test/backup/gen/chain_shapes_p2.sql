-- Spec 090 C4b: chain_shapes after csh_full1 (chain_shapes.sql), T (chain_shapes_t.sql) running in the background: the
-- log backups, the copy-only one, the full in the middle of the chain and its differential, the RESTORE that starts a
-- new recovery fork, that fork's log backups and full, and the tail-log backup (chain_shapes.sql lists them). A pause
-- before each backup: their finish dates (HEADERONLY's, to the second) number the versions in the order they were taken,
-- as a real chain's would, not by LSN across the two forks.
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT COUNT(*) FROM bak_chain_shapes.dbo.k WITH (READUNCOMMITTED) WHERE id > 5000) < 2
BEGIN
	IF @waited >= 300 THROW 50001, 'chain_shapes: T made no change in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
USE bak_chain_shapes;
GO
UPDATE dbo.k SET v = v + 100, note = CONCAT('k ', id, ' l1') WHERE id BETWEEN 20 AND 70;
DELETE FROM dbo.h WHERE id BETWEEN 100 AND 120;
UPDATE dbo.lob SET doc = doc + REPLICATE(N'grown ', 500) WHERE id <= 10;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_log1.trn' WITH FORMAT, INIT, NAME = 'csh_log1';
GO
ALTER TABLE dbo.ddl_t ADD c2 int NULL;
GO
UPDATE dbo.ddl_t SET c2 = id * 2 WHERE id <= 100;
EXEC sp_rename 'dbo.ren_old', 'ren_new';
CREATE TABLE dbo.made (id int NOT NULL PRIMARY KEY, v int NOT NULL);
WITH n AS (SELECT TOP (50) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.made SELECT i, i FROM n;
UPDATE dbo.h SET v = v + 200, note = CONCAT('h ', id, ' l2') WHERE id BETWEEN 500 AND 540;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_log2.trn' WITH FORMAT, INIT, NAME = 'csh_log2';
GO
-- T TRUNCATEs tr, loads it again, adds ddl_t's t_col and commits.
UPDATE dbo.phase SET n = 1;
GO
DECLARE @waited int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_tran_active_transactions WHERE name = 'chain_shapes_t')
BEGIN
	IF @waited >= 300 THROW 50002, 'chain_shapes: T did not commit in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
IF (SELECT COUNT(*) FROM dbo.tr) <> 10 OR COL_LENGTH('dbo.ddl_t', 't_col') IS NULL
	THROW 50003, 'chain_shapes: T did not TRUNCATE tr and alter ddl_t', 1;
GO
UPDATE dbo.k SET v = v + 300 WHERE id BETWEEN 100 AND 120;
UPDATE dbo.ddl_t SET t_col = id WHERE id BETWEEN 200 AND 220;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_log3.trn' WITH FORMAT, INIT, NAME = 'csh_log3';
GO
UPDATE dbo.made SET v = v + 1 WHERE id <= 5;
DELETE FROM dbo.k WHERE id BETWEEN 300 AND 310;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_copy.trn' WITH FORMAT, INIT, COPY_ONLY, NAME = 'csh_copy';
GO
ALTER TABLE dbo.ddl_t ALTER COLUMN v bigint NOT NULL;
DROP TABLE dbo.made;
WITH n AS (SELECT TOP (30) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.h SELECT 4000 + i, i, CONCAT('h ', 4000 + i, ' l4') FROM n;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_log4.trn' WITH FORMAT, INIT, NAME = 'csh_log4';
GO
UPDATE dbo.k SET v = v + 400 WHERE id BETWEEN 400 AND 450;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP DATABASE bak_chain_shapes TO DISK = '$(DIR)/csh_full2.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'csh_full2';
GO
ALTER TABLE dbo.ddl_t DROP COLUMN c2;
UPDATE dbo.lob SET doc = REPLICATE(N'changed ', 1200) WHERE id BETWEEN 20 AND 30;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_log5.trn' WITH FORMAT, INIT, NAME = 'csh_log5';
GO
DELETE FROM dbo.k WHERE id BETWEEN 500 AND 520;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP DATABASE bak_chain_shapes TO DISK = '$(DIR)/csh_diff2.bak' WITH DIFFERENTIAL, FORMAT, INIT, COMPRESSION,
	NAME = 'csh_diff2';
GO
UPDATE dbo.h SET v = v + 600 WHERE id BETWEEN 1000 AND 1010;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_log6.trn' WITH FORMAT, INIT, NAME = 'csh_log6';
GO
-- A new recovery fork: csh_full2 restored over the database (REPLACE: no tail-log backup first), then changes that
-- differ from the old fork's after csh_full2.
USE master;
GO
ALTER DATABASE bak_chain_shapes SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
RESTORE DATABASE bak_chain_shapes FROM DISK = '$(DIR)/csh_full2.bak' WITH REPLACE, RECOVERY;
ALTER DATABASE bak_chain_shapes SET MULTI_USER;
GO
USE bak_chain_shapes;
GO
UPDATE dbo.k SET v = v + 7000, note = CONCAT('k ', id, ' fork') WHERE id BETWEEN 600 AND 640;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_log7.trn' WITH FORMAT, INIT, NAME = 'csh_log7';
GO
DELETE FROM dbo.h WHERE id BETWEEN 700 AND 720;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP DATABASE bak_chain_shapes TO DISK = '$(DIR)/csh_full3.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'csh_full3';
GO
CREATE TABLE dbo.fork_t (id int NOT NULL PRIMARY KEY, v int NOT NULL);
WITH n AS (SELECT TOP (40) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.fork_t SELECT i, i FROM n;
UPDATE dbo.k SET v = v + 8000 WHERE id BETWEEN 800 AND 820;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_log8.trn' WITH FORMAT, INIT, NAME = 'csh_log8';
GO
UPDATE dbo.fork_t SET v = v + 1 WHERE id <= 10;
DELETE FROM dbo.k WHERE id BETWEEN 900 AND 905;
GO
-- The tail-log backup, as one is taken before a RESTORE: the log since csh_log8, the database left restoring (not
-- NO_TRUNCATE, which is COPY_ONLY with CONTINUE_AFTER_ERROR, for a damaged database).
USE master;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_chain_shapes TO DISK = '$(DIR)/csh_tail.trn' WITH FORMAT, INIT, NORECOVERY, NAME = 'csh_tail';
GO
