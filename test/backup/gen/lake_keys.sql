-- Spec 089 task 13: the keys mssql_backup_apply matches a table's rows by (D4), where a key is hard to match or changes in
-- the step (test/sql/ducklake/ducklake_apply_keys.test; committed under test/data/backup/lake_keys):
--   lk_full1  the tables
--   lk_log2   and lk_log3, each a round of changes:
--     nullkey   a unique clustered index on a nullable column, a row with a NULL key: no key for the applier
--     time7, dto7  keys a microsecond holds two of: no key either
--     dt2       a datetime2(7) key past 2262, which TIMESTAMP_NS cannot hold: no key
--     heap_pk   a heap with a nonclustered primary key: keys updated, a deleted row's slot taken by another
--     swap, swap_h, swap_ab  keys swapped, and moved along a chain, in one statement: clustered, a heap, two columns (their dates
--               and heap_pk's, old and to come, are for the applier's retain)
--     rebuilt   a heap with a primary key, REBUILT in lk_log2: no row of it changes; one does in lk_log3
--     repick    two unique indexes: the one that is the key dropped in lk_log2, where rows changed in both columns
--     folded    a varchar key changed in case and by a trailing blank, under a case-insensitive collation
--     padded    a varbinary key changed by a trailing zero byte
--     tie       a keyless heap: a row deleted and another given its values, rows alike among them
--     cci_key, cci_free  a clustered columnstore with a unique index and one with none, through the tuple mover
-- Every row is generated (spec 085 T4). Run by generate.sh with the sqlcmd variable DIR.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_lake_keys') IS NOT NULL DROP DATABASE bak_lake_keys;
GO
CREATE DATABASE bak_lake_keys COLLATE SQL_Latin1_General_CP1_CI_AS;
ALTER DATABASE bak_lake_keys SET RECOVERY FULL;
GO
USE bak_lake_keys;
GO
CREATE TABLE dbo.nullkey (k int NULL, v varchar(20) NOT NULL);
CREATE UNIQUE CLUSTERED INDEX cx_nullkey ON dbo.nullkey (k);
INSERT INTO dbo.nullkey VALUES (NULL, 'null'), (1, 'one'), (2, 'two'), (3, 'three');
CREATE TABLE dbo.time7 (k time(7) NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.time7 VALUES ('10:00:00.0000001', 1), ('10:00:00.0000002', 2), ('10:00:00.0000003', 3), ('11:00:00', 4);
CREATE TABLE dbo.dto7 (k datetimeoffset(7) NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.dto7 VALUES ('2026-01-01T10:00:00.0000001+02:00', 1), ('2026-01-01T10:00:00.0000002+02:00', 2),
	('2026-01-01T10:00:00.0000003+02:00', 3), ('2026-01-02T10:00:00-05:00', 4);
CREATE TABLE dbo.dt2 (k datetime2(7) NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.dt2 VALUES ('2026-01-01T00:00:00.0000001', 1), ('2500-01-01T00:00:00', 2), ('2600-01-01T00:00:00', 3),
	('1500-01-01T00:00:00', 4);
CREATE TABLE dbo.heap_pk (id int NOT NULL CONSTRAINT pk_heap_pk PRIMARY KEY NONCLUSTERED, v int NOT NULL, pad char(200) NOT NULL,
	d date NOT NULL);
CREATE TABLE dbo.swap (id int NOT NULL PRIMARY KEY, v int NOT NULL, d date NOT NULL);
CREATE TABLE dbo.swap_h (id int NOT NULL CONSTRAINT pk_swap_h PRIMARY KEY NONCLUSTERED, v int NOT NULL, d date NOT NULL);
CREATE TABLE dbo.swap_ab (a int NOT NULL, b int NOT NULL, v int NOT NULL, d date NOT NULL, PRIMARY KEY (a, b));
CREATE TABLE dbo.rebuilt (id int NOT NULL CONSTRAINT pk_rebuilt PRIMARY KEY NONCLUSTERED, v int NOT NULL, pad char(200) NOT NULL);
CREATE TABLE dbo.repick (a int NOT NULL, b int NOT NULL, v int NOT NULL);
CREATE UNIQUE INDEX ux_repick_a ON dbo.repick (a);
CREATE UNIQUE INDEX ux_repick_b ON dbo.repick (b);
CREATE TABLE dbo.cci_key (id int NOT NULL, v int NOT NULL);
CREATE CLUSTERED COLUMNSTORE INDEX cci_cci_key ON dbo.cci_key;
CREATE UNIQUE NONCLUSTERED INDEX ux_cci_key ON dbo.cci_key (id);
CREATE TABLE dbo.cci_free (id int NOT NULL, v int NOT NULL);
CREATE CLUSTERED COLUMNSTORE INDEX cci_cci_free ON dbo.cci_free;
SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i INTO #n FROM sys.all_objects;
INSERT INTO dbo.heap_pk SELECT i, i, 'h', CASE i % 2 WHEN 0 THEN '2001-01-01' ELSE '2100-01-01' END FROM #n;
INSERT INTO dbo.swap SELECT i, i, CASE i % 2 WHEN 0 THEN '2001-01-01' ELSE '2100-01-01' END FROM #n WHERE i <= 30;
INSERT INTO dbo.swap_h SELECT i, i, CASE i % 2 WHEN 0 THEN '2001-01-01' ELSE '2100-01-01' END FROM #n WHERE i <= 30;
INSERT INTO dbo.swap_ab SELECT i, i + 1, i, CASE i % 2 WHEN 0 THEN '2001-01-01' ELSE '2100-01-01' END FROM #n WHERE i <= 30;
INSERT INTO dbo.swap_ab VALUES (2, 1, 100, '2001-01-01');
INSERT INTO dbo.rebuilt SELECT i, i, 'r' FROM #n;
DELETE FROM dbo.rebuilt WHERE id % 3 = 0;
INSERT INTO dbo.repick SELECT i, 1000 + i, i FROM #n WHERE i <= 30;
INSERT INTO dbo.cci_key SELECT i, i FROM #n;
INSERT INTO dbo.cci_free SELECT i, i FROM #n;
CREATE TABLE dbo.folded (k varchar(20) NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.folded VALUES ('abc', 1), ('blank', 2), ('both', 3), ('gone', 4), ('same', 5);
CREATE TABLE dbo.padded (k varbinary(8) NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.padded VALUES (0x01, 1), (0x0200, 2), (0x03, 3), (0x04, 4);
CREATE TABLE dbo.tie (a int NOT NULL, b int NOT NULL);
INSERT INTO dbo.tie VALUES (1, 1), (2, 2), (3, 3), (7, 7), (7, 7), (7, 7);
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_lake_keys TO DISK = '$(DIR)/lk_full1.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lk_full1';
GO
UPDATE dbo.nullkey SET v = 'null, updated' WHERE k IS NULL;
UPDATE dbo.nullkey SET k = 20 WHERE k = 2;
UPDATE dbo.time7 SET v = 20 WHERE k = '10:00:00.0000002';
DELETE FROM dbo.time7 WHERE k = '10:00:00.0000003';
UPDATE dbo.dto7 SET v = 20 WHERE k = '2026-01-01T10:00:00.0000002+02:00';
DELETE FROM dbo.dto7 WHERE k = '2026-01-01T10:00:00.0000003+02:00';
UPDATE dbo.dt2 SET v = 20 WHERE k = '2500-01-01T00:00:00';
DELETE FROM dbo.dt2 WHERE k = '1500-01-01T00:00:00';
UPDATE dbo.heap_pk SET id = id + 1000 WHERE id <= 5;
DELETE FROM dbo.heap_pk WHERE id BETWEEN 10 AND 40;
INSERT INTO dbo.heap_pk SELECT i + 2000, i, 'slot', '2001-01-01' FROM #n WHERE i <= 31;
UPDATE dbo.swap SET id = CASE id WHEN 1 THEN 2 ELSE 1 END WHERE id IN (1, 2);
UPDATE dbo.swap SET id = id + 1 WHERE id BETWEEN 26 AND 30;
UPDATE dbo.swap_h SET id = CASE id WHEN 1 THEN 2 ELSE 1 END WHERE id IN (1, 2);
UPDATE dbo.swap_h SET id = id + 1 WHERE id BETWEEN 26 AND 30;
UPDATE dbo.swap_ab SET a = b, b = a WHERE a + b = 3;
UPDATE dbo.swap_ab SET a = a + 1, b = b + 1 WHERE a >= 26;
ALTER TABLE dbo.rebuilt REBUILD;
DROP INDEX ux_repick_a ON dbo.repick;
UPDATE dbo.repick SET a = 100 + a WHERE b <= 1003;
UPDATE dbo.repick SET b = 2000 + a WHERE a BETWEEN 5 AND 7;
UPDATE dbo.repick SET b = CASE b WHEN 1010 THEN 1011 ELSE 1010 END WHERE b IN (1010, 1011);
DELETE FROM dbo.repick WHERE a = 20;
INSERT INTO dbo.repick VALUES (21, 3000, 21);
UPDATE dbo.folded SET k = 'ABC' WHERE k = 'abc';
UPDATE dbo.folded SET k = 'blank ' WHERE k = 'blank';
UPDATE dbo.folded SET k = 'BOTH ', v = 30 WHERE k = 'both';
DELETE FROM dbo.folded WHERE k = 'gone';
INSERT INTO dbo.folded VALUES ('GONE', 40);
UPDATE dbo.padded SET k = 0x0100 WHERE k = 0x01;
UPDATE dbo.padded SET k = 0x02, v = 20 WHERE k = 0x0200;
DELETE FROM dbo.padded WHERE k = 0x03;
INSERT INTO dbo.padded VALUES (0x0300, 30);
DELETE FROM dbo.tie WHERE a = 1;
UPDATE dbo.tie SET a = 1, b = 1 WHERE a = 2;
DELETE TOP (1) FROM dbo.tie WHERE a = 7;
DELETE FROM dbo.cci_key WHERE id <= 10;
UPDATE dbo.cci_key SET id = id + 1000 WHERE id BETWEEN 11 AND 15;
DELETE FROM dbo.cci_free WHERE id <= 10;
UPDATE dbo.cci_free SET v = -v WHERE id BETWEEN 11 AND 15;
ALTER INDEX cci_cci_key ON dbo.cci_key REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci_cci_free ON dbo.cci_free REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_keys TO DISK = '$(DIR)/lk_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lk_log2';
GO
UPDATE dbo.nullkey SET k = 30 WHERE k IS NULL;
UPDATE dbo.nullkey SET k = NULL WHERE k = 3;
UPDATE dbo.time7 SET k = '10:00:00.0000003' WHERE k = '10:00:00.0000001';
UPDATE dbo.dto7 SET k = '2026-01-01T10:00:00.0000003+02:00' WHERE k = '2026-01-01T10:00:00.0000001+02:00';
UPDATE dbo.dt2 SET k = '2700-01-01T00:00:00' WHERE k = '2500-01-01T00:00:00';
UPDATE dbo.heap_pk SET id = id - 1000 WHERE id BETWEEN 1001 AND 1005;
DELETE FROM dbo.heap_pk WHERE id > 2000;
INSERT INTO dbo.heap_pk SELECT i + 9, i, 'again', '2001-01-01' FROM #n WHERE i <= 31;
UPDATE dbo.swap SET id = CASE id WHEN 1 THEN 2 ELSE 1 END, v = v + 100 WHERE id IN (1, 2);
UPDATE dbo.swap SET id = id - 1 WHERE id BETWEEN 27 AND 31;
UPDATE dbo.swap_h SET id = CASE id WHEN 1 THEN 2 ELSE 1 END, v = v + 100 WHERE id IN (1, 2);
UPDATE dbo.swap_h SET id = id - 1 WHERE id BETWEEN 27 AND 31;
UPDATE dbo.swap_ab SET a = b, b = a, v = v + 100 WHERE a + b = 3;
UPDATE dbo.rebuilt SET v = -1 WHERE id = 50;
UPDATE dbo.repick SET a = a + 1, v = -v WHERE b >= 1025;
UPDATE dbo.folded SET k = 'abc' WHERE k = 'abc';
UPDATE dbo.folded SET k = 'blank' WHERE k = 'blank';
DELETE FROM dbo.folded WHERE k = 'both';
UPDATE dbo.padded SET k = 0x01 WHERE k = 0x01;
DELETE FROM dbo.padded WHERE k = 0x02;
INSERT INTO dbo.padded VALUES (0x0200, 200);
DELETE FROM dbo.tie WHERE a = 3;
UPDATE TOP (1) dbo.tie SET a = 3, b = 3 WHERE a = 7;
UPDATE dbo.cci_key SET v = v + 1 WHERE id > 90;
UPDATE dbo.cci_free SET v = v + 1 WHERE id > 90;
ALTER INDEX cci_cci_key ON dbo.cci_key REBUILD;
ALTER INDEX cci_cci_free ON dbo.cci_free REBUILD;
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_keys TO DISK = '$(DIR)/lk_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lk_log3';
GO
USE master;
DROP DATABASE bak_lake_keys;
GO
