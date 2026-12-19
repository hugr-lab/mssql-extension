-- E25: log backups whose log holds bulk-logged changes. Under BULK_LOGGED a SELECT … INTO and an INSERT … WITH
-- (TABLOCK) into an empty heap are minimally logged, and the next log backup carries the extents they changed as a
-- data stream (HEADERONLY HasBulkLoggedData). The reader took a backup's kind from that stream's presence and read
-- such a file as a full; it takes it from the trailer's SCIN record now. Committed under
-- test/data/backup/bulk_logged (SQL Server 2025's); run by default, so the oracle lane checks every version.
--   bl_full             the full the chain starts from
--   bl_log_bulk_copy    a copy-only log backup of the bulk-logged window, taken under BULK_LOGGED, compressed (it
--                       truncates nothing)
--   bl_log_bulk         the log backup of that window, taken under FULL again
--   bl_log              a log backup after it: no bulk-logged data in its range
SET NOCOUNT ON;
GO
IF DB_ID('bak_bulk_logged') IS NOT NULL DROP DATABASE bak_bulk_logged;
GO
CREATE DATABASE bak_bulk_logged;
ALTER DATABASE bak_bulk_logged SET RECOVERY FULL;
GO
USE bak_bulk_logged;
GO
CREATE TABLE dbo.base (id int NOT NULL PRIMARY KEY, v varchar(50) NOT NULL);
CREATE TABLE dbo.heap (id int NOT NULL, v varchar(200) NOT NULL);
GO
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.base SELECT i, CONCAT('base ', i) FROM n;
GO
BACKUP DATABASE bak_bulk_logged TO DISK = '$(DIR)/bl_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'bl_full';
GO
-- The bulk-logged window: two minimally logged loads (about 100 pages each, in extents of their own) and a fully
-- logged update beside them.
ALTER DATABASE bak_bulk_logged SET RECOVERY BULK_LOGGED;
GO
WITH n AS (SELECT TOP (2500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
SELECT i AS id, CONCAT('loaded ', i, ' ', REPLICATE('x', 150)) AS v INTO dbo.loaded FROM n;
WITH n AS (SELECT TOP (2500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.heap WITH (TABLOCK) SELECT i, CONCAT('heap ', i, ' ', REPLICATE('y', 150)) FROM n;
UPDATE dbo.base SET v = CONCAT(v, ' (bulk window)') WHERE id % 10 = 0;
GO
BACKUP LOG bak_bulk_logged TO DISK = '$(DIR)/bl_log_bulk_copy.trn'
	WITH FORMAT, INIT, COPY_ONLY, CHECKSUM, COMPRESSION, NAME = 'bl_log_bulk_copy';
GO
ALTER DATABASE bak_bulk_logged SET RECOVERY FULL;
GO
BACKUP LOG bak_bulk_logged TO DISK = '$(DIR)/bl_log_bulk.trn' WITH FORMAT, INIT, CHECKSUM, NAME = 'bl_log_bulk';
GO
UPDATE dbo.base SET v = CONCAT(v, ' (after)') WHERE id % 7 = 0;
GO
BACKUP LOG bak_bulk_logged TO DISK = '$(DIR)/bl_log.trn' WITH FORMAT, INIT, CHECKSUM, NAME = 'bl_log';
GO
