-- in_memory_alter.sql's differential: a column moved off row (its rows rewritten), one altered again, more changes.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_in_memory_alter;
GO
ALTER TABLE dbo.a_types ALTER COLUMN doc nvarchar(max) NULL;
GO
UPDATE dbo.a_types SET doc = REPLICATE(CONVERT(nvarchar(max), N'д'), 30000) WHERE id = 5;
DELETE dbo.a_types WHERE id % 9 = 0;
GO
CHECKPOINT;
GO
ALTER TABLE dbo.a_types ALTER COLUMN dt_dt2 datetime2(2) NULL;
GO
ALTER TABLE dbo.a_types ALTER COLUMN bytes_int bigint NULL;
GO
UPDATE dbo.a_types SET doc = N'short again' WHERE id = 5;
UPDATE dbo.a_wide SET last_one = 'y', c19 = NULL WHERE c01 % 4 = 0;
DELETE dbo.a_text WHERE b < 50;
UPDATE dbo.a_long SET v = -v WHERE v < 20;
GO
BACKUP DATABASE bak_in_memory_alter TO DISK = '$(DIR)/in_memory_alter_diff.bak'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'in_memory_alter_diff';
GO
