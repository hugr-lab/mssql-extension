-- Spec 088: clustered columnstore tables (E5's format, E11's states), small enough to commit
-- (test/data/backup/columnstore, made by its generate.sh) and for the oracle lane. The rowgroup states a backup
-- usually holds -- COMPRESSED, OPEN, TOMBSTONE (the delta store a REORGANIZE compressed, kept until the tuple
-- mover's cleanup, so a regeneration that runs late may lose it: the tests then say so; no CLOSED, which needs
-- trace flag 634) --, a delete bitmap, a column dropped after compression (its sysrscols row kept, status 0x2, its
-- segments deleted by the server), a (max) column
-- (its blobs wrapped in the container even under COLUMNSTORE), COLUMNSTORE_ARCHIVE, a partitioned table with a
-- delta store in each partition. Rowgroups are compressed by REORGANIZE ... COMPRESS_ALL_ROW_GROUPS or REBUILD, so
-- a few thousand rows make them (a bulk load compresses only from 102,400). Every insert MAXDOP 1 (spec 088:
-- a parallel insert splits its rows between delta stores). GENERATE_SERIES is 2022's and the UTF-8 collation 2019's:
-- below them generate.sh runs this through before_2022.py.
-- Synthetic rows only (T4). Trace flag 634 holds the background tuple mover for the run (a throwaway server), so the
-- TOMBSTONE a REORGANIZE leaves is still there when the backup and columnstore_golden.sql read it: without it, the
-- mover's cleanup could fall between the two and the goldens disagree with the backup. columnstore_golden.sql turns
-- it off after its lists.
SET NOCOUNT ON;
DBCC TRACEON (634, -1) WITH NO_INFOMSGS;
GO
IF DB_ID('bak_columnstore') IS NOT NULL DROP DATABASE bak_columnstore;
GO
CREATE DATABASE bak_columnstore;
GO
USE bak_columnstore;
GO
-- 1. Types, a compressed rowgroup, a TOMBSTONE, deletes, an open delta store, a dropped column.
CREATE TABLE dbo.cs_basic (
	id int NOT NULL,
	big bigint NULL,
	small smallint NULL,
	flag bit NULL,
	price decimal(12, 3) NULL,
	amount money NULL,
	ratio float NULL,
	d date NULL,
	ts datetime2(7) NULL,
	code char(4) NULL,
	name varchar(30) NULL,
	uname nvarchar(30) NULL,
	gone int NULL,
	note nvarchar(max) NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_basic
SELECT value, CAST(value AS bigint) * 1000003, CAST(value % 32000 AS smallint), CAST(value % 2 AS bit),
	CASE WHEN value % 10 = 0 THEN NULL ELSE CAST(value AS decimal(12, 3)) / 1000 END,
	CAST(value AS money) / 4, value * 0.25e0, DATEADD(day, value % 400, CAST('2025-01-01' AS date)),
	DATEADD(second, value, CAST('2025-06-01T12:00:00.1234567' AS datetime2(7))),
	CHAR(65 + value % 26) + 'x', 'name_' + CAST(value % 97 AS varchar(10)),
	CASE WHEN value % 3 = 0 THEN NULL ELSE N'имя_' + CAST(value % 89 AS nvarchar(10)) END,
	value % 7,
	CASE WHEN value % 500 = 0 THEN REPLICATE(N'длинное значение ', 600) ELSE N'n' + CAST(value AS nvarchar(10)) END
FROM GENERATE_SERIES(1, 3000)
OPTION (MAXDOP 1);
GO
-- The delta store compressed: a COMPRESSED rowgroup, the old delta store a TOMBSTONE until the cleanup.
ALTER INDEX cci ON dbo.cs_basic REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
-- Deletes of compressed rows (the delete bitmap), then rows left in a new, OPEN delta store.
DELETE FROM dbo.cs_basic WHERE id % 97 = 5;
INSERT INTO dbo.cs_basic (id, big, name, uname, note)
SELECT value, value, 'trickle', N'поток', N'open' FROM GENERATE_SERIES(10001, 10040) OPTION (MAXDOP 1);
DELETE FROM dbo.cs_basic WHERE id BETWEEN 10001 AND 10003;
GO
-- A column dropped after compression: its sysrscols row stays (status 0x2), its segments the server deletes.
ALTER TABLE dbo.cs_basic DROP COLUMN gone;
GO
-- 2. COLUMNSTORE_ARCHIVE: every segment and dictionary wrapped (the blob container, MS-XCA frames).
CREATE TABLE dbo.cs_arch (id int NOT NULL, v bigint NOT NULL, s varchar(30) NOT NULL, f float NULL,
	INDEX cci CLUSTERED COLUMNSTORE WITH (DATA_COMPRESSION = COLUMNSTORE_ARCHIVE));
INSERT INTO dbo.cs_arch
SELECT value, CAST(value AS bigint) * 7, 'arch_' + CAST(value % 41 AS varchar(10)), value * 0.5e0
FROM GENERATE_SERIES(1, 2500)
OPTION (MAXDOP 1);
GO
ALTER INDEX cci ON dbo.cs_arch REBUILD WITH (MAXDOP = 1, DATA_COMPRESSION = COLUMNSTORE_ARCHIVE);
GO
-- 3. Partitioned: each partition its own columnstore, delete-bitmap and delta-store rowsets.
CREATE PARTITION FUNCTION pf_cs (int) AS RANGE RIGHT FOR VALUES (1000);
CREATE PARTITION SCHEME ps_cs AS PARTITION pf_cs ALL TO ([PRIMARY]);
GO
CREATE TABLE dbo.cs_part (id int NOT NULL, s varchar(20) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE) ON ps_cs (id);
INSERT INTO dbo.cs_part SELECT value, 'p' + CAST(value % 23 AS varchar(10)) FROM GENERATE_SERIES(1, 2000)
OPTION (MAXDOP 1);
GO
ALTER INDEX cci ON dbo.cs_part REBUILD WITH (MAXDOP = 1);
GO
DELETE FROM dbo.cs_part WHERE id % 97 = 0;
INSERT INTO dbo.cs_part VALUES (5, 'trickle5'), (1500, 'trickle1500');
GO
-- 4. Every non-string type a CCI takes under encodings 1, 2 and 4 (task 3; measured on 2022, the same choices as
-- the comments say): cs_enc_dense's steps make value-based segments (encoding 1; datetime2(0) / (7) and time(7)
-- by value, 4), cs_enc_few's few values far apart dictionary ones (2), cs_enc_wide's pseudo-random spread by
-- value ones (4; the narrow integers, decimals, smallmoney, date, time(0) / (3) stay 1). Every column NULL on every
-- 11th row; f10 / r10 hold values no power of two divides (v * 0.1e0 ...): which encoding 1's float formula is, the
-- dyadic ones cannot tell. Each table beside its rows as a heap, *_rows: what the rowstore reader reads them as is what the
-- columnstore values must equal (test_backup_cs_values). One rowgroup each (REBUILD: global dictionaries).
CREATE TABLE dbo.cs_enc_shape (id int NOT NULL,
	ti tinyint NULL, si smallint NULL, i int NULL, bi bigint NULL, b bit NULL,
	d52 decimal(5, 2) NULL, d90 decimal(9, 0) NULL, d186 decimal(18, 6) NULL, n123 numeric(12, 3) NULL,
	m money NULL, sm smallmoney NULL, f float NULL, r real NULL,
	dt date NULL, dtm datetime NULL, sdt smalldatetime NULL,
	d20 datetime2(0) NULL, d23 datetime2(3) NULL, d27 datetime2(7) NULL,
	t0 time(0) NULL, t3 time(3) NULL, t7 time(7) NULL,
	o0 datetimeoffset(0) NULL, o2 datetimeoffset(2) NULL, f10 float NULL, r10 real NULL);
SELECT * INTO dbo.cs_enc_dense FROM dbo.cs_enc_shape;
SELECT * INTO dbo.cs_enc_few FROM dbo.cs_enc_shape;
SELECT * INTO dbo.cs_enc_wide FROM dbo.cs_enc_shape;
DROP TABLE dbo.cs_enc_shape;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_enc_dense;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_enc_few;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_enc_wide;
GO
INSERT INTO dbo.cs_enc_dense
SELECT v, v % 200, v - 1500, v * 3, CAST(v AS bigint) * 5, v % 2,
	v / 100.0, v * 10, v / 1000000.0 + 7, v / 8.0,
	v / 4.0, v / 100.0, v * 0.25e0, CAST(v AS real) / 2,
	DATEADD(day, v, CAST('2001-01-01' AS date)), DATEADD(second, v * 7, CAST('2020-02-02T10:00:00' AS datetime)),
	DATEADD(minute, v, CAST('2020-02-02T10:00:00' AS smalldatetime)),
	DATEADD(second, v, CAST('2021-03-03T00:00:00' AS datetime2(0))),
	DATEADD(millisecond, v * 3, CAST('2021-03-03T00:00:00.123' AS datetime2(3))),
	DATEADD(second, v, CAST('2021-03-03T00:00:00.1234567' AS datetime2(7))),
	DATEADD(second, v, CAST('01:00:00' AS time(0))), DATEADD(millisecond, v * 5, CAST('01:00:00.007' AS time(3))),
	DATEADD(second, v, CAST('01:00:00.1234567' AS time(7))),
	DATEADD(second, v, CAST('2022-04-04T00:00:00+02:00' AS datetimeoffset(0))),
	DATEADD(second, v, CAST('2022-04-04T00:00:00.12-05:30' AS datetimeoffset(2))),
	v * 0.1e0, CAST(v * 0.3e0 AS real)
FROM (SELECT value AS v FROM GENERATE_SERIES(1, 3000)) s
OPTION (MAXDOP 1);
INSERT INTO dbo.cs_enc_few
SELECT v, (v % 3) * 100, (v % 5) * 7000 - 14000, (v % 6) * 300000007, (v % 4) * 1000000000007, v % 2,
	(v % 5) * 211.37, (v % 4) * 99999991, (v % 3) * 123456.654321 - 99999, (v % 6) * 98765.432,
	(v % 4) * 123456.7891, (v % 3) * 21474.3647, (v % 5) * 1.0e10 + 0.5, (v % 4) * 3.5e6,
	DATEADD(day, (v % 4) * 900, CAST('1901-01-01' AS date)),
	DATEADD(day, (v % 5) * 10000, CAST('1900-03-03T13:14:15.997' AS datetime)),
	DATEADD(day, (v % 3) * 9000, CAST('1950-05-05T23:59:00' AS smalldatetime)),
	DATEADD(year, (v % 4) * 1000, CAST('0001-01-01T12:34:56' AS datetime2(0))),
	DATEADD(year, (v % 5) * 1500, CAST('0101-06-06T06:06:06.666' AS datetime2(3))),
	DATEADD(year, (v % 3) * 3000, CAST('0601-07-07T07:07:07.7777777' AS datetime2(7))),
	DATEADD(hour, (v % 4) * 6, CAST('00:00:01' AS time(0))), DATEADD(hour, (v % 5) * 4, CAST('00:00:00.999' AS time(3))),
	DATEADD(hour, (v % 3) * 7, CAST('00:00:00.0000001' AS time(7))),
	DATEADD(year, (v % 4) * 2000, CAST('0001-02-02T03:04:05-14:00' AS datetimeoffset(0))),
	DATEADD(year, (v % 3) * 3000, CAST('0501-02-02T03:04:05.99+14:00' AS datetimeoffset(2))),
	(v % 5) * 0.3e0 - 0.1e0, CAST((v % 4) * 0.7e0 AS real)
FROM (SELECT value AS v FROM GENERATE_SERIES(1, 3000)) s
OPTION (MAXDOP 1);
-- h: a pseudo-random spread of v in [0, 2^31 - 1).
INSERT INTO dbo.cs_enc_wide
SELECT v, h % 256, h % 65536 - 32768, CAST(h % 4294967296 - 2147483648 AS int), h * 2147483647 - 4611686018427387904,
	h % 2, (h % 199999 - 99999) / 100.0, h % 1999999999 - 999999999, (h % 1999999999999 - 999999999999) / 1000000.0,
	(h % 1999999999 - 999999999) / 1000.0, (h % 1999999999999 - 999999999999) / 10000.0,
	(h % 400000000 - 200000000) / 10000.0, CAST(h AS float) * 1.0e290 / 4294967296.0 * (1 - 2 * (h % 2)),
	CAST(h % 1000003 AS real) / 7.0 * (1 - 2 * (h % 2)),
	DATEADD(day, h % 3652058, CAST('0001-01-01' AS date)),
	DATEADD(millisecond, h % 86400000, DATEADD(day, h % 2958463, CAST('1753-01-01' AS datetime))),
	DATEADD(minute, h % 1440, DATEADD(day, h % 65000, CAST('1900-01-01' AS smalldatetime))),
	DATEADD(second, h % 86400, DATEADD(day, h % 3652058, CAST('0001-01-01' AS datetime2(0)))),
	DATEADD(millisecond, h % 86400000, DATEADD(day, h % 3652058, CAST('0001-01-01' AS datetime2(3)))),
	DATEADD(nanosecond, (h % 10000000) * 100, DATEADD(second, h % 86400, DATEADD(day, h % 3652058,
		CAST('0001-01-01' AS datetime2(7))))),
	DATEADD(second, h % 86400, CAST('00:00:00' AS time(0))), DATEADD(millisecond, h % 86400000, CAST('00:00:00' AS time(3))),
	DATEADD(nanosecond, (h % 10000000) * 100, DATEADD(second, h % 86400, CAST('00:00:00' AS time(7)))),
	TODATETIMEOFFSET(DATEADD(second, h % 86400, DATEADD(day, h % 3652000, CAST('0001-01-02' AS datetime2(0)))),
		CAST(h % 1681 AS int) - 840),
	TODATETIMEOFFSET(DATEADD(millisecond, (h % 8640000) * 10, DATEADD(day, h % 3652000, CAST('0001-01-02' AS datetime2(2)))),
		CAST(h % 1681 AS int) - 840),
	h * 0.001e0 - 1000000.0e0, CAST((h % 100003) * 0.01e0 AS real)
FROM (SELECT value AS v,
		(CAST(value AS bigint) * 2862933555777941757 % 9223372036854775807 + 3037000493) % 2147483647 AS h
	FROM GENERATE_SERIES(1, 3000)) s
OPTION (MAXDOP 1);
GO
-- NULL on every 11th row, every column but id.
DECLARE @t sysname, @set nvarchar(max);
DECLARE c CURSOR LOCAL FOR SELECT name FROM sys.tables WHERE name LIKE 'cs[_]enc[_]%';
OPEN c;
FETCH NEXT FROM c INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @set = (SELECT STRING_AGG(QUOTENAME(name) + N' = NULL', N', ') FROM sys.columns
		WHERE object_id = OBJECT_ID(N'dbo.' + @t) AND name <> 'id');
	EXEC (N'UPDATE dbo.' + @t + N' SET ' + @set + N' WHERE id % 11 = 0 OPTION (MAXDOP 1);');
	FETCH NEXT FROM c INTO @t;
END
CLOSE c;
DEALLOCATE c;
GO
ALTER INDEX cci ON dbo.cs_enc_dense REBUILD WITH (MAXDOP = 1);
ALTER INDEX cci ON dbo.cs_enc_few REBUILD WITH (MAXDOP = 1);
ALTER INDEX cci ON dbo.cs_enc_wide REBUILD WITH (MAXDOP = 1);
SELECT * INTO dbo.cs_enc_dense_rows FROM dbo.cs_enc_dense;
SELECT * INTO dbo.cs_enc_few_rows FROM dbo.cs_enc_few;
SELECT * INTO dbo.cs_enc_wide_rows FROM dbo.cs_enc_wide;
GO
-- 5. Strings under encoding 3 (task 4): every string, binary and uniqueidentifier form a CCI takes -- a code page's
-- varchar, nvarchar, char / nchar padded, UTF-8, Cyrillic_General's code page, the empty string (id 3), case and
-- trailing-space variants, binary(n) / varbinary, (max) inline and off row (past 8,000 bytes) --, NULL on every
-- 11th row. cs_str by REBUILD: global primary dictionaries, the (max) columns a primary AND a secondary (measured on
-- 2022); cs_str_local the same rows through the tuple mover: its rowgroup's own (secondary) dictionaries. Their rows
-- as a heap, cs_str_rows: what both must equal (test_backup_cs_strings).
CREATE TABLE dbo.cs_str (id int NOT NULL,
	c_few varchar(20) NULL, c_many varchar(40) NULL, c_nfew nvarchar(30) NULL, c_nmany nvarchar(60) NULL,
	c_long varchar(3000) NULL, c_nlong nvarchar(2000) NULL, c_char char(10) NULL, c_nchar nchar(6) NULL,
	c_utf8 varchar(40) COLLATE Latin1_General_100_CI_AS_SC_UTF8 NULL, c_empty varchar(20) NULL,
	c_case varchar(10) NULL, c_trail varchar(10) NULL, c_cp1251 varchar(20) COLLATE Cyrillic_General_CI_AS NULL,
	c_bin binary(6) NULL, c_vbin varbinary(20) NULL, c_guid uniqueidentifier NULL,
	c_vmax varchar(max) NULL, c_nvmax nvarchar(max) NULL, c_bmax varbinary(max) NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
GO
INSERT INTO dbo.cs_str
SELECT i,
	'cat_' + CHAR(65 + i % 7),
	'v' + CAST(i AS varchar(10)) + '_' + CAST(i * 31 % 1000 AS varchar(10)),
	N'Привет_' + NCHAR(0x0410 + i % 5),
	N'ключ_' + CAST(i AS nvarchar(10)) + N'_€',
	REPLICATE(CAST(CHAR(65 + i % 26) AS varchar(max)), 10 + i % 60) + CAST(i % 500 AS varchar(10)),
	REPLICATE(CAST(NCHAR(0x3042 + i % 50) AS nvarchar(max)), 20 + i % 40),
	'ch' + CAST(i % 50 AS varchar(10)),
	NCHAR(0x0430 + i % 32) + N'я',
	N'Grüße €' + CAST(i % 100 AS nvarchar(10)),
	CASE i % 4 WHEN 1 THEN '' ELSE 'n' + CAST(i % 13 AS varchar(10)) END,
	CHOOSE(i % 4 + 1, 'abc', 'ABC', 'Abc', 'abC'),
	CHOOSE(i % 3 + 1, 'a', 'a ', 'a  '),
	CHOOSE(i % 3 + 1, N'Привет', N'мир', N'abc'),
	CAST(i % 40 AS binary(6)),
	CAST(CAST(i % 60 AS varchar(10)) + 'b' AS varbinary(20)),
	CAST(HASHBYTES('MD5', CAST(i % 30 AS varchar(10))) AS uniqueidentifier),
	CASE WHEN i % 1000 = 0 THEN REPLICATE(CAST('L' AS varchar(max)), 9000) + CAST(i AS varchar(10))
		ELSE 'short_' + CAST(i % 300 AS varchar(10)) END,
	CASE WHEN i % 997 = 0 THEN REPLICATE(CAST(N'Ж' AS nvarchar(max)), 5000) ELSE N'nv_' + CAST(i % 77 AS nvarchar(10)) END,
	CASE WHEN i % 1500 = 0 THEN CAST(REPLICATE(CAST('B' AS varchar(max)), 9500) AS varbinary(max))
		ELSE CAST('bm' + CAST(i % 40 AS varchar(10)) AS varbinary(max)) END
FROM (SELECT value AS i FROM GENERATE_SERIES(1, 3000)) n
OPTION (MAXDOP 1);
GO
DECLARE @set nvarchar(max) = (SELECT STRING_AGG(QUOTENAME(name) + N' = NULL', N', ') FROM sys.columns
	WHERE object_id = OBJECT_ID(N'dbo.cs_str') AND name <> 'id');
EXEC (N'UPDATE dbo.cs_str SET ' + @set + N' WHERE id % 11 = 0 OPTION (MAXDOP 1);');
GO
ALTER INDEX cci ON dbo.cs_str REBUILD WITH (MAXDOP = 1);
GO
-- The rows as they now are (no deleted version left in a rowgroup: the delete bitmap is task 6's).
SELECT TOP (0) * INTO dbo.cs_str_local FROM dbo.cs_str;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_str_local;
GO
INSERT INTO dbo.cs_str_local SELECT * FROM dbo.cs_str OPTION (MAXDOP 1);
GO
ALTER INDEX cci ON dbo.cs_str_local REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
SELECT * INTO dbo.cs_str_rows FROM dbo.cs_str;
GO
-- 6. Encoding 5 (VLD, task 5): the types the server stores by value -- decimal / numeric of a precision past 18,
-- datetimeoffset of a scale past 2, and at 3,000 distinct values uniqueidentifier, binary(16) and char(20) (measured
-- on 2022; the variable-length strings keep a dictionary at this size) --, NULL on every 11th row, beside their rows
-- as a heap, cs_vld_rows (test_backup_cs_vld). A decimal(19)'s page holds canonical values, each twice the unscaled
-- integer (d19, and odd: odd unscaled values of both signs), unless a doubled value does not fit 64 bits (edge, at
-- int64's edges and past them: its row bytes).
CREATE TABLE dbo.cs_vld (id int NOT NULL,
	d38 decimal(38, 10) NULL, d28 numeric(28, 0) NULL, d19 decimal(19, 4) NULL,
	o3 datetimeoffset(3) NULL, o7 datetimeoffset(7) NULL,
	g uniqueidentifier NULL, b16 binary(16) NULL, c20 char(20) NULL, odd decimal(19, 4) NULL, edge decimal(19, 0) NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
GO
INSERT INTO dbo.cs_vld
SELECT i,
	CAST(i AS decimal(38, 10)) * 12345678901234567.0123456789 * CASE WHEN i % 2 = 0 THEN 1 ELSE -1 END,
	CAST(i AS numeric(28, 0)) * 1000000000000000000000 * CASE WHEN i % 3 = 0 THEN -1 ELSE 1 END,
	CAST(i AS decimal(19, 4)) * 123456789012.3456,
	TODATETIMEOFFSET(DATEADD(millisecond, i * 7919, CAST('2023-05-05T01:02:03.004' AS datetime2(3))), (i % 1681) - 840),
	TODATETIMEOFFSET(DATEADD(nanosecond, (i % 9999999) * 100, DATEADD(second, i * 31,
		CAST('1999-12-31T23:59:59' AS datetime2(7)))), (i % 61) * 15 - 450),
	CAST(HASHBYTES('MD5', CAST(i AS varchar(10))) AS uniqueidentifier),
	CAST(HASHBYTES('MD5', 'b' + CAST(i AS varchar(10))) AS binary(16)),
	CONVERT(char(20), HASHBYTES('MD5', CAST(i AS varchar(10))), 2),
	CAST(2 * i - 1 AS decimal(19, 4)) / 10000 * CASE WHEN i % 2 = 0 THEN 1 ELSE -1 END,
	CASE i WHEN 1 THEN 9223372036854775807 WHEN 2 THEN -9223372036854775807 WHEN 3 THEN 4611686018427387904
		WHEN 4 THEN 9999999999999999999 ELSE i END
FROM (SELECT value AS i FROM GENERATE_SERIES(1, 3000)) n
OPTION (MAXDOP 1);
GO
DECLARE @set nvarchar(max) = (SELECT STRING_AGG(QUOTENAME(name) + N' = NULL', N', ') FROM sys.columns
	WHERE object_id = OBJECT_ID(N'dbo.cs_vld') AND name <> 'id');
EXEC (N'UPDATE dbo.cs_vld SET ' + @set + N' WHERE id % 11 = 0 OPTION (MAXDOP 1);');
GO
ALTER INDEX cci ON dbo.cs_vld REBUILD WITH (MAXDOP = 1);
SELECT * INTO dbo.cs_vld_rows FROM dbo.cs_vld;
GO
CHECKPOINT;
GO
-- Compressed: committed under test/data/backup/columnstore, it stays small; columnstore_golden.sql lists the
-- server's rowgroups, segments and dictionaries right after it, nothing changed since.
BACKUP DATABASE bak_columnstore TO DISK = '$(DIR)/columnstore_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'columnstore_full';
GO
