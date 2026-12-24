-- in_memory_chain.sql's history past imc_full1: imc_log1 (a transaction open across it, in_memory_chain_t.sql), imc_log2,
-- imc_diff1, imc_log3, imc_log4, imc_full2, imc_log5.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
USE bak_in_memory_chain;
GO
-- 1: rows inserted, updated (twice, and back to what they were), deleted, deleted and inserted again.
EXEC tempdb.dbo.imc_wait 'open';
INSERT dbo.c_hash SELECT n, n, N'new' FROM dbo.d_numbers WHERE n BETWEEN 2001 AND 2100;
UPDATE dbo.c_hash SET v = v + 1 WHERE id BETWEEN 200 AND 260;
UPDATE dbo.c_hash SET v = v - 1 WHERE id BETWEEN 230 AND 260;
DELETE dbo.c_hash WHERE id BETWEEN 300 AND 330;
INSERT dbo.c_hash SELECT n, n * 7, CONCAT(N'строка ', n) FROM dbo.d_numbers WHERE n BETWEEN 300 AND 310;
INSERT dbo.c_hash SELECT n, 1, NULL FROM dbo.d_numbers WHERE n BETWEEN 311 AND 320;
UPDATE dbo.c_long SET doc = CONCAT(doc, N'!') WHERE id % 6 = 0;
UPDATE dbo.c_long SET n = n + 1 WHERE id % 10 = 0;
-- A key of a memory-optimized table is not updated (12302).
DELETE dbo.c_pair WHERE a = 8 AND b < 'b85';
INSERT dbo.c_pair SELECT 8, CONCAT('b', n, 'x'), n, NULL FROM dbo.d_numbers WHERE n BETWEEN 80 AND 84;
DELETE dbo.c_schema_only WHERE id = 1;
INSERT dbo.d_rows VALUES (101, 101);
GO
-- Rolled back: in no state.
BEGIN TRANSACTION;
UPDATE dbo.c_hash WITH (SNAPSHOT) SET v = 0 WHERE id BETWEEN 1 AND 50;
ROLLBACK;
GO
BACKUP LOG bak_in_memory_chain TO DISK = '$(DIR)/imc_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'imc_log1';
GO
INSERT tempdb.dbo.imc_steps VALUES ('taken');
EXEC tempdb.dbo.imc_wait 'done';
GO
-- 2: a column added with a default, one's type changed (no row rewritten), rows changed before and after them.
UPDATE dbo.c_alter SET v = v + 1 WHERE id <= 20;
ALTER TABLE dbo.c_alter ADD added int NOT NULL CONSTRAINT c_alter_added DEFAULT 5;
ALTER TABLE dbo.c_alter ALTER COLUMN w decimal(18, 4) NULL;
GO
UPDATE dbo.c_alter SET added = 6 WHERE id BETWEEN 11 AND 30;
DELETE dbo.c_alter WHERE id BETWEEN 41 AND 50;
UPDATE dbo.c_hash SET t = N'second' WHERE id BETWEEN 2050 AND 2070;
CREATE TABLE dbo.c_created (id int NOT NULL PRIMARY KEY NONCLUSTERED HASH WITH (BUCKET_COUNT = 64), v varchar(max) NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
INSERT dbo.c_created SELECT n, REPLICATE(CONVERT(varchar(max), 'c'), n * 500) FROM dbo.d_numbers WHERE n <= 30;
GO
BACKUP LOG bak_in_memory_chain TO DISK = '$(DIR)/imc_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'imc_log2';
GO
-- 3: checkpoints, a table dropped, a column moved off row (its rows rewritten), then a differential.
CHECKPOINT;
GO
DROP TABLE dbo.c_dropped;
ALTER TABLE dbo.c_alter ALTER COLUMN doc nvarchar(max) NULL;
GO
UPDATE dbo.c_alter SET doc = REPLICATE(CONVERT(nvarchar(max), N'd'), 9000) WHERE id BETWEEN 60 AND 65;
DELETE dbo.c_hash WHERE id BETWEEN 1000 AND 1400;
GO
CHECKPOINT;
GO
UPDATE dbo.c_long SET bin = NULL WHERE id = 15;
GO
BACKUP DATABASE bak_in_memory_chain TO DISK = '$(DIR)/imc_diff1.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'imc_diff1';
GO
-- 4: over the differential.
UPDATE dbo.c_hash SET v = v * 2 WHERE id BETWEEN 1 AND 40;
INSERT dbo.c_created VALUES (31, NULL);
DELETE dbo.c_created WHERE id = 1;
UPDATE dbo.c_pair SET m = m + 1, at = NULL WHERE a BETWEEN 20 AND 22;
GO
BACKUP LOG bak_in_memory_chain TO DISK = '$(DIR)/imc_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'imc_log3';
GO
-- 5: a column dropped, one added; the memory-optimized tables' rows otherwise as they were.
ALTER TABLE dbo.c_alter DROP COLUMN gone;
ALTER TABLE dbo.c_alter ADD later varchar(10) NULL;
-- c_reads: text made shorter, its blanks lost, in this step; a number's digits, lost and its type given back, in the next.
ALTER TABLE dbo.c_reads ALTER COLUMN t varchar(4) NULL;
INSERT dbo.d_rows VALUES (102, 102);
GO
BACKUP LOG bak_in_memory_chain TO DISK = '$(DIR)/imc_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'imc_log4';
GO
-- 6: a second full.
DELETE dbo.c_long WHERE id > 100;
ALTER TABLE dbo.c_reads ALTER COLUMN d decimal(9, 2) NULL;
ALTER TABLE dbo.c_reads ALTER COLUMN d decimal(9, 4) NULL;
ALTER TABLE dbo.c_reads ALTER COLUMN longer varchar(40) NULL;
UPDATE dbo.c_alter SET later = 'l' WHERE id = 1;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_in_memory_chain TO DISK = '$(DIR)/imc_full2.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'imc_full2';
GO
-- 7: every row of a table deleted, others back.
DELETE dbo.c_pair;
INSERT dbo.c_long SELECT n, n, N'back', NULL FROM dbo.d_numbers WHERE n BETWEEN 101 AND 105;
UPDATE dbo.c_created SET v = CONCAT(v, 'z');
GO
BACKUP LOG bak_in_memory_chain TO DISK = '$(DIR)/imc_log5.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'imc_log5';
GO
