-- A differential whose base is not the database's last full: the files were backed up by themselves (READ_WRITE_FILEGROUPS,
-- not COPY_ONLY) after it, which becomes their differential base. RESTORE refuses it over the full (3136). Then a log
-- backup, whose chain starts at the full. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_diff_base') IS NOT NULL DROP DATABASE bak_diff_base;
GO
CREATE DATABASE bak_diff_base;
ALTER DATABASE bak_diff_base SET RECOVERY FULL;
GO
USE bak_diff_base;
GO
CREATE TABLE dbo.t (id int NOT NULL PRIMARY KEY, v int NOT NULL, pad char(400) NOT NULL DEFAULT 'x');
WITH n AS (SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t (id, v) SELECT i, 1 FROM n;
GO
BACKUP DATABASE bak_diff_base TO DISK = '$(DIR)/diff_base_full.bak' WITH FORMAT, INIT, COMPRESSION, CHECKSUM,
	NAME = 'diff_base_full';
UPDATE dbo.t SET v = 2 WHERE id <= 500;
BACKUP DATABASE bak_diff_base READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/diff_base_files.bak' WITH FORMAT, INIT, COMPRESSION,
	CHECKSUM, NAME = 'diff_base_files';
UPDATE dbo.t SET v = 3 WHERE id > 950;
BACKUP DATABASE bak_diff_base TO DISK = '$(DIR)/diff_base_diff.bak' WITH FORMAT, INIT, DIFFERENTIAL, COMPRESSION, CHECKSUM,
	NAME = 'diff_base_diff';
BACKUP LOG bak_diff_base TO DISK = '$(DIR)/diff_base_log.trn' WITH FORMAT, INIT, COMPRESSION, CHECKSUM,
	NAME = 'diff_base_log';
GO
USE master;
DROP DATABASE bak_diff_base;
GO
