-- Spec 090 PR 4a: undo by key for every key shape. Tables keyed by every key form restore mode reads -- variable-length
-- columns, a uniquifier, NULLs, a descending column, bits, and the fixed types whose order a row re-inserted in key
-- order follows (E27) -- then a base backup. generate.sh then runs undo_keys_open.sql in the background (one
-- transaction: on every table updates of a non-key column, deletes, inserts and key updates; inserts into the middle
-- of k_nvarchar_split's full pages, which split them), undo_keys_backup.sql while it waits (a full, copy-only), and lets
-- it roll back. So the full's tail holds the transaction open at LastLSN on every table, and its RESTORE -- and its
-- restore mode -- give the base's rows (nothing else is committed between them). Committed under
-- test/data/backup/undo_keys (made by its generate.sh); compared in restore mode by compare_rows.sh's RECOVERY on every
-- version. No GENERATE_SERIES (2022's): the oracle lane makes it on 2017 too. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_undo_keys') IS NOT NULL DROP DATABASE bak_undo_keys;
GO
CREATE DATABASE bak_undo_keys;
ALTER DATABASE bak_undo_keys SET RECOVERY FULL;
GO
USE bak_undo_keys;
GO
CREATE TABLE dbo.control (backups_done bit NOT NULL);
INSERT INTO dbo.control VALUES (0);
-- The open transaction's last statement inserts a row here: generate.sh waits for it.
CREATE TABLE dbo.progress (done int NOT NULL);
-- Variable-length keys.
CREATE TABLE dbo.k_varchar (k varchar(40) NOT NULL PRIMARY KEY, v int NOT NULL, note varchar(60) NOT NULL);
CREATE TABLE dbo.k_nvarchar_split (k nvarchar(60) NOT NULL PRIMARY KEY, v int NOT NULL, pad nchar(400) NOT NULL);
CREATE TABLE dbo.k_char (k char(12) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_varbinary (k varbinary(16) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_hierarchyid (k hierarchyid NOT NULL PRIMARY KEY, v int NOT NULL);
-- A uniquifier: an int key, and a nullable varchar beside an int.
CREATE TABLE dbo.k_uniquifier (k int NOT NULL, v int NOT NULL);
CREATE CLUSTERED INDEX cx_k_uniquifier ON dbo.k_uniquifier (k);
CREATE TABLE dbo.k_uniquifier_var (s varchar(10) NULL, n int NOT NULL, v int NOT NULL);
CREATE CLUSTERED INDEX cx_k_uniquifier_var ON dbo.k_uniquifier_var (s, n);
-- A nullable key, and a descending one beside an ascending one.
CREATE TABLE dbo.k_nullable (k int NULL, v int NOT NULL);
CREATE UNIQUE CLUSTERED INDEX cx_k_nullable ON dbo.k_nullable (k);
CREATE TABLE dbo.k_descending (a int NOT NULL, b int NULL, v int NOT NULL);
CREATE UNIQUE CLUSTERED INDEX cx_k_descending ON dbo.k_descending (a ASC, b DESC);
-- The fixed types.
CREATE TABLE dbo.k_guid (k uniqueidentifier NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_datetime2 (k datetime2(7) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_datetimeoffset (k datetimeoffset(7) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_decimal (k decimal(18, 4) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_money (k money NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_float (k float NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_datetime (k datetime NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_smalldatetime (k smalldatetime NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_date (k date NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_time (k time(7) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_binary (k binary(6) NOT NULL PRIMARY KEY, v int NOT NULL);
-- Bits around an int, and a key of four types with a descending string.
CREATE TABLE dbo.k_bits (b1 bit NOT NULL, i int NOT NULL, b2 bit NOT NULL, v int NOT NULL,
	CONSTRAINT pk_k_bits PRIMARY KEY CLUSTERED (b1, i, b2));
CREATE TABLE dbo.k_mixed (t tinyint NOT NULL, s nvarchar(20) NOT NULL, d datetime2(3) NOT NULL, g uniqueidentifier NOT NULL,
	v int NOT NULL, CONSTRAINT pk_k_mixed PRIMARY KEY CLUSTERED (t, s DESC, d, g));
-- A case-insensitive key: the open transaction deletes a row and inserts it again in another case, the insert taking
-- the ghost's slot (E27: the INSERT_ROWS marked). Undo finds no ghost of the deleted row's bytes, and does not order a
-- string: unrecoverable by name (pinned in compare_rows.sh's RECOVERY_UNRECOVERABLE).
CREATE TABLE dbo.k_ci_variant (k varchar(20) COLLATE Latin1_General_CI_AS NOT NULL PRIMARY KEY, v int NOT NULL);
GO
-- 300 rows a table (k_nvarchar_split 120, nine to a page), v = i, each key a function of i (undo_keys_open.sql's new
-- rows the same functions of i above 1000).
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
SELECT i INTO #n FROM n;
INSERT INTO dbo.k_varchar SELECT CONCAT('key-', i), i, CONCAT('note ', i) FROM #n;
INSERT INTO dbo.k_nvarchar_split SELECT CONCAT(N'ключ-', RIGHT(CONCAT('00000', i * 10), 5)), i, REPLICATE(N'п', 400) FROM #n WHERE i <= 120;
INSERT INTO dbo.k_char SELECT CONCAT('c', i), i FROM #n;
INSERT INTO dbo.k_varbinary SELECT CASE WHEN i % 5 = 0 THEN CONVERT(varbinary(16), CONCAT('vb', i)) + 0x00 ELSE CONVERT(varbinary(16), CONCAT('vb', i)) END, i FROM #n;
INSERT INTO dbo.k_hierarchyid SELECT CAST(CONCAT('/', i % 17, '/', i, '/') AS hierarchyid), i FROM #n;
INSERT INTO dbo.k_uniquifier SELECT i / 4, i FROM #n;
INSERT INTO dbo.k_uniquifier_var SELECT CASE WHEN i % 9 = 0 THEN NULL ELSE CONCAT('g', i % 13) END, i % 5, i FROM #n;
INSERT INTO dbo.k_nullable SELECT CASE WHEN i = 1 THEN NULL ELSE i * 3 - 400 END, i FROM #n;
INSERT INTO dbo.k_descending SELECT i % 6, CASE WHEN i <= 6 THEN NULL ELSE i END, i FROM #n;
INSERT INTO dbo.k_guid SELECT CAST(HASHBYTES('MD5', CONCAT('g', i)) AS uniqueidentifier), i FROM #n;
INSERT INTO dbo.k_datetime2 SELECT DATEADD(NANOSECOND, (i % 97) * 100, DATEADD(SECOND, i * 7919, CAST('2001-01-01' AS datetime2(7)))), i FROM #n;
INSERT INTO dbo.k_datetimeoffset SELECT TODATETIMEOFFSET(DATEADD(MINUTE, i * 37, CAST('1999-12-31 20:00' AS datetime2(7))), (i % 29 - 14) * 60), i FROM #n;
INSERT INTO dbo.k_decimal SELECT (i - 150) * 12.3456, i FROM #n;
INSERT INTO dbo.k_money SELECT CAST((i - 150) * 1000.0001 AS money), i FROM #n;
INSERT INTO dbo.k_float SELECT (i - 150) * 3141.59 * CASE WHEN i % 2 = 0 THEN 1e-5 ELSE 1e5 END, i FROM #n;
INSERT INTO dbo.k_datetime SELECT DATEADD(MILLISECOND, i * 3331, DATEADD(DAY, i * 101 - 20000, CAST('1900-01-01' AS datetime))), i FROM #n;
INSERT INTO dbo.k_smalldatetime SELECT DATEADD(MINUTE, i * 17, DATEADD(DAY, i * 5, CAST('1950-01-01' AS smalldatetime))), i FROM #n;
INSERT INTO dbo.k_date SELECT DATEADD(DAY, i * 1201, CAST('0001-01-01' AS date)), i FROM #n;
INSERT INTO dbo.k_time SELECT DATEADD(NANOSECOND, i * 28700, DATEADD(SECOND, i * 271, CAST('00:00' AS time(7)))), i FROM #n;
INSERT INTO dbo.k_binary SELECT CAST(i * 104729 AS binary(6)), i FROM #n;
INSERT INTO dbo.k_bits SELECT i % 2, i, (i / 2) % 2, i FROM #n;
INSERT INTO dbo.k_mixed SELECT i % 3, CONCAT(N'š', i % 7), DATEADD(MILLISECOND, i, CAST('2020-01-01' AS datetime2(3))),
	CAST(HASHBYTES('MD5', CONCAT('m', i)) AS uniqueidentifier), i FROM #n;
INSERT INTO dbo.k_ci_variant SELECT CONCAT('ci-', i), i FROM #n;
DROP TABLE #n;
GO
BACKUP DATABASE bak_undo_keys TO DISK = '$(DIR)/undo_keys_base.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'undo_keys_base';
GO
