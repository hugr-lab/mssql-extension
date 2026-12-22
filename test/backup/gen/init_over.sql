-- Backups made WITH INIT over files that are there (no FORMAT): the media's header stays, and the BackupSize the server
-- records leaves its 4 KB out, once a file -- compressed, plain and striped. What a job that writes to the same file
-- every night makes. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_init_over') IS NOT NULL DROP DATABASE bak_init_over;
GO
CREATE DATABASE bak_init_over;
ALTER DATABASE bak_init_over SET RECOVERY FULL;
GO
USE bak_init_over;
GO
CREATE TABLE dbo.t (id int NOT NULL PRIMARY KEY, v int NOT NULL);
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t SELECT i, i * 10 FROM n;
GO
USE master;
GO
-- The files, to be written over.
BACKUP DATABASE bak_init_over TO DISK = '$(DIR)/init_over_full.bak' WITH FORMAT, INIT, COMPRESSION;
BACKUP DATABASE bak_init_over TO DISK = '$(DIR)/init_over_diff.bak' WITH FORMAT, INIT, DIFFERENTIAL, NO_COMPRESSION;
BACKUP LOG bak_init_over TO DISK = '$(DIR)/init_over_log_1.trn', DISK = '$(DIR)/init_over_log_2.trn'
	WITH FORMAT, INIT, NO_COMPRESSION;
GO
INSERT INTO bak_init_over.dbo.t VALUES (101, 1010);
BACKUP DATABASE bak_init_over TO DISK = '$(DIR)/init_over_full.bak' WITH INIT, COMPRESSION, CHECKSUM,
	NAME = 'init_over_full';
INSERT INTO bak_init_over.dbo.t VALUES (102, 1020);
BACKUP DATABASE bak_init_over TO DISK = '$(DIR)/init_over_diff.bak' WITH INIT, DIFFERENTIAL, NO_COMPRESSION,
	NAME = 'init_over_diff';
BACKUP LOG bak_init_over TO DISK = '$(DIR)/init_over_log_1.trn', DISK = '$(DIR)/init_over_log_2.trn'
	WITH INIT, NO_COMPRESSION, NAME = 'init_over_log';
GO
DROP DATABASE bak_init_over;
GO
