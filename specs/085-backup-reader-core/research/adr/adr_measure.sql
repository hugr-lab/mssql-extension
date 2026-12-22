SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
CREATE DATABASE bak_table_kinds;
GO
ALTER DATABASE bak_table_kinds SET RECOVERY FULL;
ALTER DATABASE bak_table_kinds SET ACCELERATED_DATABASE_RECOVERY = ON;
GO
USE bak_table_kinds;
GO
CREATE TABLE dbo.a_small (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(4000) NULL);
INSERT INTO dbo.a_small SELECT TOP (60000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1, 'orig' FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.a_key (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(4000) NULL);
INSERT INTO dbo.a_key SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1, 'orig' FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.a_heap (id int NOT NULL, v int NOT NULL, s varchar(4000) NULL);
INSERT INTO dbo.a_heap SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1, 'orig' FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.a_multi (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(4000) NULL);
INSERT INTO dbo.a_multi SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1, 'orig' FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.a_save (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(4000) NULL);
INSERT INTO dbo.a_save SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1, 'orig' FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.a_after (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(4000) NULL);
INSERT INTO dbo.a_after SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1, 'orig' FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.a_wide (id int NOT NULL PRIMARY KEY, v int NOT NULL, s varchar(4000) NULL);
INSERT INTO dbo.a_wide SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1, 'orig' FROM sys.all_columns a CROSS JOIN sys.all_columns b;
GO
CHECKPOINT;
GO
BEGIN TRANSACTION; UPDATE dbo.a_small SET v = -100 WHERE id <= 100; ROLLBACK;
GO
SELECT 'ABT' AS k, 'rows 100' AS step, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();
GO
BEGIN TRANSACTION; UPDATE dbo.a_small SET v = -1000 WHERE id <= 1000; ROLLBACK;
GO
SELECT 'ABT' AS k, 'rows 1000' AS step, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();
GO
BEGIN TRANSACTION; UPDATE dbo.a_small SET v = -5000 WHERE id <= 5000; ROLLBACK;
GO
SELECT 'ABT' AS k, 'rows 5000' AS step, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();
GO
BEGIN TRANSACTION; UPDATE dbo.a_small SET v = -20000 WHERE id <= 20000; ROLLBACK;
GO
SELECT 'ABT' AS k, 'rows 20000' AS step, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();
GO
BEGIN TRANSACTION; UPDATE dbo.a_small SET v = -60000 WHERE id <= 60000; ROLLBACK;
GO
SELECT 'ABT' AS k, 'rows 60000' AS step, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();
GO
BEGIN TRANSACTION; UPDATE dbo.a_key SET v = -1; UPDATE dbo.a_key SET s = REPLICATE('k', 60) WHERE id % 7 = 0; DELETE FROM dbo.a_key WHERE id % 10 = 0; INSERT INTO dbo.a_key SELECT id + 100000, -9, 'ab' FROM dbo.a_key WHERE id <= 3000; ROLLBACK;
GO
BEGIN TRANSACTION; UPDATE dbo.a_heap SET v = -2; UPDATE dbo.a_heap SET s = REPLICATE('h', 900) WHERE id % 5 = 0; DELETE FROM dbo.a_heap WHERE id % 10 = 1; ROLLBACK;
GO
UPDATE dbo.a_multi SET v = 2 WHERE id <= 10000;
GO
BEGIN TRANSACTION; UPDATE dbo.a_multi SET v = -3; UPDATE dbo.a_multi SET v = -33; UPDATE dbo.a_multi SET v = -333; ROLLBACK;
GO
UPDATE dbo.a_multi SET v = v + 10 WHERE id % 2 = 0;
GO
BEGIN TRANSACTION; UPDATE dbo.a_save SET v = 5; SAVE TRANSACTION sp; UPDATE dbo.a_save SET v = -5; DELETE FROM dbo.a_save WHERE id % 3 = 0; ROLLBACK TRANSACTION sp; COMMIT;
GO
BEGIN TRANSACTION; UPDATE dbo.a_wide SET s = REPLICATE('w', 3500) WHERE id <= 12000; ROLLBACK;
GO
SELECT 'ABT' AS k, 'before full' AS step, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();
GO
CHECKPOINT;
BACKUP DATABASE bak_table_kinds TO DISK = '$(DIR)/table_kinds_full.bak' WITH FORMAT, INIT, CHECKSUM;
GO
SELECT 'SRV' AS k, 'full' AS b, 'a_small' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_small UNION ALL SELECT 'SRV' AS k, 'full' AS b, 'a_key' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_key UNION ALL SELECT 'SRV' AS k, 'full' AS b, 'a_heap' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_heap UNION ALL SELECT 'SRV' AS k, 'full' AS b, 'a_multi' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_multi UNION ALL SELECT 'SRV' AS k, 'full' AS b, 'a_save' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_save UNION ALL SELECT 'SRV' AS k, 'full' AS b, 'a_after' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_after UNION ALL SELECT 'SRV' AS k, 'full' AS b, 'a_wide' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_wide;
GO
BEGIN TRANSACTION; UPDATE dbo.a_after SET v = -7; ROLLBACK;
GO
SELECT 'ABT' AS k, 'before log, diff' AS step, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();
GO
BACKUP LOG bak_table_kinds TO DISK = '$(DIR)/ad_log.trn' WITH FORMAT, INIT, CHECKSUM;
BACKUP DATABASE bak_table_kinds TO DISK = '$(DIR)/ad_diff.bak' WITH DIFFERENTIAL, FORMAT, INIT, CHECKSUM;
GO
SELECT 'SRV' AS k, 'diff' AS b, 'a_small' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_small UNION ALL SELECT 'SRV' AS k, 'diff' AS b, 'a_key' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_key UNION ALL SELECT 'SRV' AS k, 'diff' AS b, 'a_heap' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_heap UNION ALL SELECT 'SRV' AS k, 'diff' AS b, 'a_multi' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_multi UNION ALL SELECT 'SRV' AS k, 'diff' AS b, 'a_save' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_save UNION ALL SELECT 'SRV' AS k, 'diff' AS b, 'a_after' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_after UNION ALL SELECT 'SRV' AS k, 'diff' AS b, 'a_wide' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(LEN(s) AS bigint)) AS ls, SUM(CAST(id AS bigint)) AS si FROM dbo.a_wide;
GO
SELECT 'ABT' AS k, 'end' AS step, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();
GO
