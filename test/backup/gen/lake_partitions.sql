-- Spec 089 D12: partitioned tables mssql_backup_apply proposes a DuckLake partitioning for, and what happens to them
-- after (test/sql/ducklake/ducklake_apply_partitions.test):
--   lp_full1  one table a kind of partition function: consecutive integers (t_ident), a day (t_day), a month from RANGE
--             RIGHT starts (t_month, its key; t_dt2, a datetime2(7)) and from RANGE LEFT ends (t_end, a datetime), a
--             quarter (t_quarter), an instant (t_dto, one boundary off UTC's midnight), ones no transform fits (t_off, a
--             month's boundaries on the 15th; t_code, a string; t_one, one boundary), and t_open, consecutive integers
--             whose last partition holds 2,000 other values; t_wide, 1,021 columns; t_cci, a clustered columnstore whose row
--             count the listing does not know after rowgroups with deleted rows merged; t_json (2025), a json column
--             whose documents repeat a key
--   lp_log2   rows in a new month, a SPLIT for it, rows moved between months; t_day's partition column renamed; t_ident
--             MERGEd; a partitioned table made (t_new)
--   lp_log3   t_month built anew under its name with a datetime2(0) partition column; t_dt2's oldest partition TRUNCATEd
-- Every row is generated (spec 085 T4). Run by generate.sh with the sqlcmd variable DIR.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_lake_partitions') IS NOT NULL DROP DATABASE bak_lake_partitions;
GO
CREATE DATABASE bak_lake_partitions COLLATE SQL_Latin1_General_CP1_CI_AS;
ALTER DATABASE bak_lake_partitions SET RECOVERY FULL;
GO
USE bak_lake_partitions;
GO
CREATE PARTITION FUNCTION pf_ident (int) AS RANGE RIGHT FOR VALUES (1, 2, 3, 4);
CREATE PARTITION FUNCTION pf_open (int) AS RANGE RIGHT FOR VALUES (1, 2, 3);
CREATE PARTITION FUNCTION pf_day (date) AS RANGE RIGHT FOR VALUES ('2026-01-30', '2026-01-31', '2026-02-01', '2026-02-02');
CREATE PARTITION FUNCTION pf_month (date) AS RANGE RIGHT FOR VALUES ('2025-12-01', '2026-01-01', '2026-02-01', '2026-03-01');
CREATE PARTITION FUNCTION pf_dt2 (datetime2(7)) AS RANGE RIGHT FOR VALUES ('2025-12-01', '2026-01-01', '2026-02-01');
CREATE PARTITION FUNCTION pf_end (datetime) AS RANGE LEFT FOR VALUES
	('2025-12-31T23:59:59.997', '2026-01-31T23:59:59.997', '2026-02-28T23:59:59.997');
CREATE PARTITION FUNCTION pf_quarter (datetime2(3)) AS RANGE RIGHT FOR VALUES ('2025-07-01', '2025-10-01', '2026-01-01');
CREATE PARTITION FUNCTION pf_dto (datetimeoffset(0)) AS RANGE RIGHT FOR VALUES
	('2026-01-01T00:00:00+00:00', '2026-02-01T00:00:00+02:00', '2026-03-01T00:00:00+00:00');
CREATE PARTITION FUNCTION pf_off (date) AS RANGE RIGHT FOR VALUES ('2025-11-15', '2025-12-15', '2026-01-15');
CREATE PARTITION FUNCTION pf_code (varchar(10)) AS RANGE RIGHT FOR VALUES ('G', 'N');
CREATE PARTITION FUNCTION pf_one (date) AS RANGE RIGHT FOR VALUES ('2026-01-01');
CREATE PARTITION SCHEME ps_ident AS PARTITION pf_ident ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_open AS PARTITION pf_open ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_day AS PARTITION pf_day ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_month AS PARTITION pf_month ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_dt2 AS PARTITION pf_dt2 ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_end AS PARTITION pf_end ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_quarter AS PARTITION pf_quarter ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_dto AS PARTITION pf_dto ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_off AS PARTITION pf_off ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_code AS PARTITION pf_code ALL TO ([PRIMARY]);
CREATE PARTITION SCHEME ps_one AS PARTITION pf_one ALL TO ([PRIMARY]);
GO
CREATE TABLE dbo.t_ident (k int NOT NULL, id int NOT NULL, v varchar(40) NULL, CONSTRAINT pk_t_ident PRIMARY KEY (k, id)) ON ps_ident (k);
CREATE TABLE dbo.t_open (k int NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_open (k);
CREATE TABLE dbo.t_day (d date NOT NULL, id int NOT NULL, v varchar(40) NULL, CONSTRAINT pk_t_day PRIMARY KEY (d, id)) ON ps_day (d);
CREATE TABLE dbo.t_month (d date NOT NULL, id int NOT NULL, v varchar(40) NULL, CONSTRAINT pk_t_month PRIMARY KEY (d, id)) ON ps_month (d);
CREATE TABLE dbo.t_dt2 (ts datetime2(7) NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_dt2 (ts);
CREATE TABLE dbo.t_end (ts datetime NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_end (ts);
CREATE TABLE dbo.t_quarter (ts datetime2(3) NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_quarter (ts);
CREATE TABLE dbo.t_dto (ts datetimeoffset(0) NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_dto (ts);
CREATE TABLE dbo.t_off (d date NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_off (d);
CREATE TABLE dbo.t_code (code varchar(10) NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_code (code);
CREATE TABLE dbo.t_one (d date NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_one (d);
GO
SELECT TOP (400) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i INTO #n FROM sys.all_objects;
INSERT INTO dbo.t_ident SELECT 1 + i % 4, i, CONCAT('ident row ', i) FROM #n;
INSERT INTO dbo.t_open SELECT 1 + i % 2, i, CONCAT('open row ', i) FROM #n;
INSERT INTO dbo.t_open SELECT 1000 + a.i * 5 + b.i, a.i * 5 + b.i, 'far' FROM #n a JOIN #n b ON b.i <= 5;
INSERT INTO dbo.t_day SELECT DATEADD(day, i % 4, '2026-01-30'), i, CONCAT('day row ', i) FROM #n;
INSERT INTO dbo.t_month SELECT DATEADD(day, i % 90, '2025-12-01'), i, CONCAT('month row ', i) FROM #n;
INSERT INTO dbo.t_dt2 SELECT DATEADD(hour, i * 5, CAST('2025-12-01' AS datetime2(7))), i, CONCAT('dt2 row ', i) FROM #n;
INSERT INTO dbo.t_dt2 VALUES ('2025-12-31T23:59:59.9999999', 1001, 'the last of a month');
INSERT INTO dbo.t_end SELECT DATEADD(hour, i * 5, CAST('2025-12-01' AS datetime)), i, CONCAT('end row ', i) FROM #n;
INSERT INTO dbo.t_end VALUES ('2025-12-31T23:59:59.997', 1001, 'the last of a month');
INSERT INTO dbo.t_quarter SELECT DATEADD(hour, i * 10, CAST('2025-07-01' AS datetime2(3))), i, CONCAT('quarter row ', i) FROM #n;
INSERT INTO dbo.t_dto SELECT TODATETIMEOFFSET(DATEADD(hour, i * 3, CAST('2026-01-01T06:00:00' AS datetime2(0))), (i % 9 - 4) * 60), i,
	CONCAT('dto row ', i) FROM #n;
INSERT INTO dbo.t_off SELECT DATEADD(day, i % 90, '2025-11-01'), i, CONCAT('off row ', i) FROM #n;
INSERT INTO dbo.t_code SELECT CHAR(65 + i % 26), i, CONCAT('code row ', i) FROM #n;
INSERT INTO dbo.t_one SELECT DATEADD(day, i % 60, '2025-12-01'), i, CONCAT('one row ', i) FROM #n;
GO
DECLARE @cols nvarchar(max) = N'', @i int = 1;
WHILE @i <= 1018 BEGIN SET @cols += CONCAT(N', c', @i, N' tinyint NULL'); SET @i += 1; END;
EXEC (N'CREATE TABLE dbo.t_wide (d date NOT NULL, id int NOT NULL, v varchar(40) NULL' + @cols + N') ON ps_month (d);');
INSERT INTO dbo.t_wide (d, id, v, c1, c1018) SELECT DATEADD(day, i % 90, '2025-12-01'), i, CONCAT('wide row ', i), 1, 2 FROM #n;
CREATE TABLE dbo.t_cci (d date NOT NULL, id int NOT NULL, v varchar(40) NULL) ON ps_month (d);
CREATE CLUSTERED COLUMNSTORE INDEX cci_t_cci ON dbo.t_cci ON ps_month (d);
INSERT INTO dbo.t_cci SELECT DATEADD(day, i % 90, '2025-12-01'), i, CONCAT('cci row ', i) FROM #n;
ALTER INDEX cci_t_cci ON dbo.t_cci REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
INSERT INTO dbo.t_cci SELECT DATEADD(day, i % 90, '2025-12-01'), 1000 + i, CONCAT('cci row ', i) FROM #n;
ALTER INDEX cci_t_cci ON dbo.t_cci REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
DELETE FROM dbo.t_cci WHERE id % 5 = 0;
ALTER INDEX cci_t_cci ON dbo.t_cci REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 17
BEGIN
	EXEC (N'CREATE TABLE dbo.t_json (d date NOT NULL, id int NOT NULL, j json NULL) ON ps_month (d);');
	EXEC (N'INSERT INTO dbo.t_json SELECT DATEADD(day, i % 90, ''2025-12-01''), i, CONCAT(''{"a":'', i, '',"a":2}'') FROM #n;');
END;
GO
BACKUP DATABASE bak_lake_partitions TO DISK = '$(DIR)/lp_full1.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lp_full1';
GO

ALTER PARTITION SCHEME ps_month NEXT USED [PRIMARY];
ALTER PARTITION FUNCTION pf_month () SPLIT RANGE ('2026-04-01');
INSERT INTO dbo.t_month SELECT DATEADD(day, i % 40, '2026-03-20'), 1000 + i, 'added' FROM #n WHERE i <= 120;
UPDATE dbo.t_month SET d = DATEADD(month, 1, d), v = 'moved' WHERE id % 40 = 0;
DELETE FROM dbo.t_month WHERE id % 50 = 1;
EXEC sp_rename 'dbo.t_day.d', 'day_of', 'COLUMN';
GO
INSERT INTO dbo.t_day (day_of, id, v) VALUES ('2026-02-03', 1001, 'a new day'), ('2026-01-30', 1002, 'an old one');
ALTER PARTITION FUNCTION pf_ident () MERGE RANGE (2);
UPDATE dbo.t_ident SET v = 'changed' WHERE id % 100 = 3;
CREATE TABLE dbo.t_new (d date NOT NULL, id int NOT NULL, v varchar(40) NULL, CONSTRAINT pk_t_new PRIMARY KEY (d, id)) ON ps_month (d);
INSERT INTO dbo.t_new SELECT DATEADD(day, i % 90, '2025-12-01'), i, CONCAT('new row ', i) FROM #n;
GO
BACKUP LOG bak_lake_partitions TO DISK = '$(DIR)/lp_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lp_log2';
GO

CREATE PARTITION FUNCTION pf_month2 (datetime2(0)) AS RANGE RIGHT FOR VALUES ('2025-12-01', '2026-01-01', '2026-02-01');
CREATE PARTITION SCHEME ps_month2 AS PARTITION pf_month2 ALL TO ([PRIMARY]);
CREATE TABLE dbo.t_month_anew (d datetime2(0) NOT NULL, id int NOT NULL, v varchar(40) NULL,
	CONSTRAINT pk_t_month_anew PRIMARY KEY (d, id)) ON ps_month2 (d);
INSERT INTO dbo.t_month_anew SELECT d, id, v FROM dbo.t_month;
DROP TABLE dbo.t_month;
EXEC sp_rename 'dbo.t_month_anew', 't_month';
TRUNCATE TABLE dbo.t_dt2 WITH (PARTITIONS (2));
GO
BACKUP LOG bak_lake_partitions TO DISK = '$(DIR)/lp_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lp_log3';
GO
