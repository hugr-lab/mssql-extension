-- Spec 101 part 2: in_memory.sql's database changed -- both kinds of tables, some memory-optimized changes after the
-- last checkpoint (in the log only) -- then a log backup (in_memory_log) and a differential over in_memory_full
-- (in_memory_over).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_in_memory;
GO
UPDATE dbo.d_keyed SET v = CONCAT(v, N' changed') WHERE id % 10 = 0;
DELETE dbo.d_keyed WHERE id % 25 = 0;
INSERT dbo.d_heap VALUES (1000, 'heap after');
UPDATE dbo.m_rows SET vc = 'changed', d = -d WHERE id % 10 = 0;
DELETE dbo.m_rows WHERE id % 25 = 0;
INSERT dbo.m_hash VALUES (1000, 1);
GO
CHECKPOINT;
GO
-- After the checkpoint: in the log alone.
INSERT dbo.m_rows (id, nv, doc) VALUES (200000, N'after the checkpoint', REPLICATE(CONVERT(nvarchar(max), N'T'), 9000));
UPDATE dbo.m_hash SET v = -v WHERE id <= 10;
DELETE dbo.m_hash WHERE id BETWEEN 11 AND 20;
INSERT dbo.d_keyed VALUES (100000, N'after the checkpoint', NULL);
GO
BACKUP LOG bak_in_memory TO DISK = '$(DIR)/in_memory_log.trn' WITH FORMAT, INIT, CHECKSUM, NAME = 'in_memory_log';
BACKUP DATABASE bak_in_memory TO DISK = '$(DIR)/in_memory_diff.bak'
	WITH FORMAT, INIT, CHECKSUM, DIFFERENTIAL, NAME = 'in_memory_diff';
GO
