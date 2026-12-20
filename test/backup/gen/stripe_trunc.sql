-- Review of #823 (roborev job 3047): moves' t_trunc case with its log backup striped over two files. A table TRUNCATEd
-- and loaded again before anything else takes a page, so the reload may take back the page the TRUNCATE freed (the
-- server's allocation decides; on the committed 2025 fixture it did, which the SQL test checks): then only the log
-- tells the TRUNCATE. Then more than 64 KB of log (rows into pad), so the log backup's log is dealt over both files (spec
-- 101 part 4), and a differential over the full: mssql_backup_schema_changes over full, log, differential reads the
-- TRUNCATE from the striped log. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_stripe_trunc') IS NOT NULL DROP DATABASE bak_stripe_trunc;
GO
CREATE DATABASE bak_stripe_trunc;
ALTER DATABASE bak_stripe_trunc SET RECOVERY FULL;
GO
USE bak_stripe_trunc;
GO
CREATE TABLE dbo.t_trunc (id int NOT NULL, v int NOT NULL);
CREATE TABLE dbo.pad (id int NOT NULL, note char(400) NOT NULL);
GO
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_trunc SELECT i, i * 10 FROM n;
GO
USE master;
GO
BACKUP DATABASE bak_stripe_trunc TO DISK = '$(DIR)/stripe_trunc_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION,
	NAME = 'stripe_trunc_full';
GO
USE bak_stripe_trunc;
GO
TRUNCATE TABLE dbo.t_trunc;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.t_trunc SELECT i, i * 10 + 1 FROM n;
GO
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.pad SELECT i, CONCAT('pad ', i) FROM n;
GO
USE master;
GO
BACKUP LOG bak_stripe_trunc TO DISK = '$(DIR)/stripe_trunc_log_1.trn', DISK = '$(DIR)/stripe_trunc_log_2.trn'
	WITH FORMAT, INIT, CHECKSUM, NAME = 'stripe_trunc_log';
GO
BACKUP DATABASE bak_stripe_trunc TO DISK = '$(DIR)/stripe_trunc_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION,
	DIFFERENTIAL, NAME = 'stripe_trunc_diff';
GO
