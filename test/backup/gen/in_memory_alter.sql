-- Spec 101 part 2 step B: memory-optimized tables whose rows are of several versions of the table. ALTER COLUMN rewrites
-- no row (an old one is converted as it is read) but for a move off row and, on 2022 and 2025, a text made a date.
-- Some of it is in the checkpoint files, some, after the CHECKPOINT, in the backup's own log tail alone: the ALTERs,
-- a row updated twice (its second UPDATE names the version the first made), keys of every length, a table dropped.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_in_memory_alter') IS NOT NULL DROP DATABASE bak_in_memory_alter;
GO
CREATE DATABASE bak_in_memory_alter;
GO
ALTER DATABASE bak_in_memory_alter SET RECOVERY FULL;
ALTER DATABASE bak_in_memory_alter ADD FILEGROUP fg_mem CONTAINS MEMORY_OPTIMIZED_DATA;
ALTER DATABASE bak_in_memory_alter ADD FILE (NAME = 'bak_in_memory_alter_mod',
	FILENAME = '/var/opt/mssql/data/bak_in_memory_alter_mod') TO FILEGROUP fg_mem;
GO
USE bak_in_memory_alter;
GO
-- A column a conversion, each altered below; doc moves off row.
CREATE TABLE dbo.a_types (id int NOT NULL PRIMARY KEY NONCLUSTERED, int_text int NULL, int_bytes int NULL,
	num_date decimal(9, 2) NULL, money_text money NULL, text_date varchar(40) NULL, bytes_int varbinary(8) NULL,
	short_text varchar(20) NULL, flt_dec float NULL, dt_dt2 datetime NULL, doc nvarchar(100) NULL, gone int NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
-- A description of more than 4096 bytes, so of several pieces, in the root and in the log.
CREATE TABLE dbo.a_wide (id bigint NOT NULL PRIMARY KEY NONCLUSTERED, c01 int, c02 bigint, c03 smallint, c04 tinyint,
	c05 bit, c06 bit, c07 date, c08 time(3), c09 smalldatetime, c10 datetime2(7), c11 real, c12 decimal(38, 5),
	c13 decimal(18, 2), c14 smallmoney, c15 uniqueidentifier, c16 nchar(7), c17 binary(6), c18 varchar(30),
	c19 nvarchar(30), c20 varbinary(30), c21 int, c22 int, c23 int, c24 int, c25 int, c26 int, c27 int, c28 int, c29 int,
	c30 int, c31 int, c32 int, c33 int, c34 int, c35 int, c36 int, c37 int, c38 int, c39 int, c40 int)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
-- Each column altered more than once, a type that loses digits between: a row's value goes through every one. The columns
-- added read, in the rows before them, the default they were added with, whatever became of it.
CREATE TABLE dbo.a_steps (id int NOT NULL PRIMARY KEY NONCLUSTERED, a decimal(9, 4), b varbinary(8), c datetime2(7), e int,
	f nvarchar(20), g float, z int) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
-- Keys of 1, 16 and a varying number of bytes: a LOP_HK UPDATE and DELETE carry the key.
CREATE TABLE dbo.a_key1 (id tinyint NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL, s nvarchar(30) NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.a_guid (id uniqueidentifier NOT NULL PRIMARY KEY NONCLUSTERED HASH WITH (BUCKET_COUNT = 1024),
	v int NOT NULL) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.a_text (a nvarchar(60) NOT NULL, b int NOT NULL, v int NOT NULL, doc varchar(max) NULL,
	PRIMARY KEY NONCLUSTERED (a, b)) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
-- A row past 8060 bytes: its longest columns off row, none of them (max).
CREATE TABLE dbo.a_long (id int IDENTITY(1, 1) NOT NULL PRIMARY KEY NONCLUSTERED, v int NOT NULL, c char(6000) NULL,
	b varbinary(5000) NULL, n nvarchar(2000) NULL) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
-- Texts made dates and times: SQL Server 2022 and 2025 rewrite the rows, 2017 and 2019 leave the texts to be converted as
-- they are read. Apart, a_late's columns added with a default its older rows are not given.
-- Both from 2022 on: with them in it, RESTORE of this backup hung on 2017 and on 2019 (the oracle lane, 2026-12-22, an
-- hour each). That 2019 backup restores on 2022, equal to what is read of it.
IF @@MICROSOFTVERSION / 0x1000000 >= 16 CREATE TABLE dbo.a_dates (id int IDENTITY(1, 1) NOT NULL PRIMARY KEY NONCLUSTERED, d varchar(40), t nvarchar(40),
	s varchar(40), dt nvarchar(40), dt2 varchar(40), dt0 nvarchar(40))
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
IF @@MICROSOFTVERSION / 0x1000000 >= 16 CREATE TABLE dbo.a_late (id int NOT NULL PRIMARY KEY NONCLUSTERED, v int NULL)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.a_dropped (id int NOT NULL PRIMARY KEY NONCLUSTERED)
	WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
GO
INSERT dbo.a_types SELECT TOP (100) n, n * 37 - 1000, n - 50, n * 1.25 - 20, n * 1.005 - 30,
	CONVERT(varchar(40), DATEADD(MINUTE, n * 777, CAST('2026-01-01' AS datetime2(0))), 120), CONVERT(varbinary(8), n * 65537),
	CONCAT('t', n, SPACE(n % 5)), n / 7.0, DATEADD(MILLISECOND, n * 12345, CAST('2026-12-21' AS datetime)),
	CONCAT(N'док ', n), n FROM (SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.a_types (id) VALUES (1000);
INSERT dbo.a_wide SELECT TOP (150) n * CAST(10000000000 AS bigint), n, -n, n, n, n % 2, n % 3, DATEADD(DAY, n, CAST('2026-01-01' AS date)),
	DATEADD(MILLISECOND, n * 777, CAST('00:00' AS time(3))), DATEADD(HOUR, n, CAST('2026-01-01' AS smalldatetime)),
	DATEADD(NANOSECOND, n * 100, CAST('2026-01-01' AS datetime2(7))), n / 3.0, -n * 1.00001, n * 0.01, n * 1.5, NEWID(), CONCAT(N'n', n),
	CONVERT(binary(6), n), CONCAT('v', n), CONCAT(N'ñ', n), CONVERT(varbinary(30), n), n, n, n, n, n, n, n, n, n, n, NULL, n, n, n,
	n, n, n, n, n, n FROM (SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.a_key1 SELECT TOP (200) n, n, N's' FROM (SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.a_guid SELECT TOP (200) NEWID(), n FROM (SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.a_text SELECT TOP (200) CONCAT(N'ключ', n % 50), n, n, NULL FROM
	(SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
INSERT dbo.a_long (v, c, b, n) SELECT TOP (60) n, 'c', CONVERT(varbinary(5000), REPLICATE('b', n * 80)), REPLICATE(N'n', n * 30) FROM
	(SELECT ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_objects) x;
IF @@MICROSOFTVERSION / 0x1000000 >= 16 INSERT dbo.a_dates SELECT x, x, x, x, x, x FROM (VALUES ('2026-01-02 14:51:07.123'), ('20260102'), ('Jan 2 2026 2:51PM'),
	('1/2/49 23:59:29.999'), ('2026-01-02T14:51:07'), (''), ('14:51:07.9'), ('2 January 2026 12:30 AM'), (NULL)) v (x);
IF @@MICROSOFTVERSION / 0x1000000 >= 16 INSERT dbo.a_late VALUES (1, 1), (2, 2);
INSERT dbo.a_dropped VALUES (1), (2);
INSERT dbo.a_steps VALUES (1, 1.2345, 0xFFFFFFFF, '2026-01-02T03:04:05.6789012', 12345, N'12', 1.23456789, 1),
	(2, -1.9999, 0x01, '2026-01-02T23:59:59.9999999', 7, N'3', -2.5, 2);
GO
-- Two versions in the checkpoint files.
ALTER TABLE dbo.a_types ALTER COLUMN int_text varchar(3) NULL;  -- '*' where it does not fit
GO
ALTER TABLE dbo.a_types ALTER COLUMN int_bytes varbinary(2) NULL;
GO
ALTER TABLE dbo.a_types ALTER COLUMN num_date datetime NULL;
GO
ALTER TABLE dbo.a_types ADD added int NOT NULL DEFAULT 7, added_text nvarchar(20) NOT NULL DEFAULT N'было',
	added_null decimal(20, 3) NULL;
GO
INSERT dbo.a_types (id, int_text, num_date, added) VALUES (2000, 'new', '2026-12-21T10:11:12', 8);
GO
ALTER TABLE dbo.a_steps ALTER COLUMN a decimal(9, 2) NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN b int NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN c datetime2(0) NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN e varchar(3) NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN f int NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN g real NULL;
GO
ALTER TABLE dbo.a_steps ADD dropped int NOT NULL CONSTRAINT a_steps_1 DEFAULT 7;
GO
ALTER TABLE dbo.a_steps DROP CONSTRAINT a_steps_1;
GO
ALTER TABLE dbo.a_steps ADD late int NULL;
GO
ALTER TABLE dbo.a_steps ADD CONSTRAINT a_steps_2 DEFAULT 7 FOR late;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 ALTER TABLE dbo.a_dates ALTER COLUMN d date NULL;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 ALTER TABLE dbo.a_dates ALTER COLUMN t time(3) NULL;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 ALTER TABLE dbo.a_dates ALTER COLUMN s smalldatetime NULL;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 ALTER TABLE dbo.a_late ADD late1 int NULL DEFAULT 7;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 INSERT dbo.a_late (id, v) VALUES (3, 3);
GO
CHECKPOINT;
GO
-- The rest in the log's tail.
ALTER TABLE dbo.a_steps ALTER COLUMN a decimal(9, 4) NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN b bigint NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN c datetime2(7) NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN e varchar(10) NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN f varchar(20) NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN g float NULL;
GO
ALTER TABLE dbo.a_steps ALTER COLUMN z bigint NULL;
GO
INSERT dbo.a_steps (id, z, dropped) VALUES (3, 3, 9);
GO
ALTER TABLE dbo.a_types ALTER COLUMN money_text char(30) NULL;
GO
ALTER TABLE dbo.a_types ALTER COLUMN text_date datetime2(3) NULL;
GO
ALTER TABLE dbo.a_types ALTER COLUMN bytes_int int NULL;
GO
ALTER TABLE dbo.a_types ALTER COLUMN short_text varchar(4) NULL;
GO
ALTER TABLE dbo.a_types ALTER COLUMN flt_dec decimal(9, 4) NULL;
GO
ALTER TABLE dbo.a_types DROP COLUMN gone;
GO
ALTER TABLE dbo.a_wide ADD last_one varchar(10) NOT NULL DEFAULT 'x';
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 ALTER TABLE dbo.a_dates ALTER COLUMN dt datetime NULL;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 ALTER TABLE dbo.a_dates ALTER COLUMN dt2 datetime2(7) NULL;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 ALTER TABLE dbo.a_dates ALTER COLUMN dt0 datetime2(0) NULL;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 ALTER TABLE dbo.a_late ADD late2 int NULL DEFAULT 8;
GO
IF @@MICROSOFTVERSION / 0x1000000 >= 16 INSERT dbo.a_late (id, v) VALUES (4, 4);
GO
INSERT dbo.a_types (id, int_text, bytes_int, text_date) VALUES (3000, 'end', 5, '2026-12-21T10:11:12.345');
UPDATE dbo.a_types SET added_null = id WHERE id % 10 = 0;
UPDATE dbo.a_key1 SET v = v + 1;
UPDATE dbo.a_key1 SET v = v + 1, s = N'длиннее' WHERE v % 2 = 0;
DELETE dbo.a_key1 WHERE v % 5 = 0;
UPDATE dbo.a_guid SET v = v + 1;
UPDATE dbo.a_guid SET v = v + 1 WHERE v % 2 = 0;
DELETE dbo.a_guid WHERE v % 5 = 0;
UPDATE dbo.a_text SET v = v + 1, doc = REPLICATE(CONVERT(varchar(max), 'd'), v * 60);
UPDATE dbo.a_text SET v = v + 1 WHERE v % 2 = 0;
DELETE dbo.a_text WHERE v % 5 = 0;
UPDATE dbo.a_long SET v = v + 1, c = 'cc' WHERE v % 2 = 0;
UPDATE dbo.a_long SET b = 0x, n = NULL WHERE v % 3 = 0;
DROP TABLE dbo.a_dropped;
GO
BACKUP DATABASE bak_in_memory_alter TO DISK = '$(DIR)/in_memory_alter_full.bak'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'in_memory_alter_full';
GO
