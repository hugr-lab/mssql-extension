-- Spec 089 PR 2d (D10): what mssql_backup_apply's keep_history logs that lake_modes does not have
-- (test/sql/ducklake/ducklake_apply_history.test; committed under test/data/backup/lake_history):
--   lh_full1  wide (keyed), t and t__history (a source table of the name t's history would have), own (a column named as
--             one of a history's own), named (columns x and x__v1),
--             retyped (x its only column beside the key)
--   lh_log2   wide built anew beside and renamed over, so its rows are compared: s varchar(10) -> varchar(20), n int ->
--             bigint, at datetime -> datetime2(3), an added column with a default; a row updated in s, one in n, one in
--             nothing, one deleted, one added. named: x made a varchar, so its old column wants x__v1, which is taken.
--             t and t__history changed. retyped built anew so too, x int -> varchar: one row updated in x alone, one not;
--             retyped2 the other way, varchar -> int, a value no int is made NULL among them; retyped3 decimal(10,4) ->
--             decimal(10,2), one value rounded, one not; retyped4 bit -> varchar, one row changed
--   lh_log3   rows of every table deleted or updated; t__history dropped
-- Every row is generated (spec 085 T4). Run by generate.sh with the sqlcmd variable DIR.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_lake_history') IS NOT NULL DROP DATABASE bak_lake_history;
GO
CREATE DATABASE bak_lake_history COLLATE SQL_Latin1_General_CP1_CI_AS;
ALTER DATABASE bak_lake_history SET RECOVERY FULL;
GO
USE bak_lake_history;
GO
CREATE TABLE dbo.wide (id int NOT NULL PRIMARY KEY, s varchar(10) NULL, n int NULL, at datetime NULL);
INSERT INTO dbo.wide VALUES (1, 'one', 1, '2026-01-01T00:00:00'), (2, 'two', 2, '2026-01-02T00:00:00'),
	(3, 'three', 3, '2026-01-03T00:00:00'), (4, 'four', 4, '2026-01-04T00:00:00');
CREATE TABLE dbo.t (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
CREATE TABLE dbo.t__history (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.t VALUES (1, 't1'), (2, 't2');
INSERT INTO dbo.t__history VALUES (1, 'h1'), (2, 'h2');
CREATE TABLE dbo.own (id int NOT NULL PRIMARY KEY, _mssql_op varchar(20) NULL);
INSERT INTO dbo.own VALUES (1, 'a');
CREATE TABLE dbo.named (id int NOT NULL PRIMARY KEY, x int NULL, x__v1 int NULL);
INSERT INTO dbo.named VALUES (1, 10, 100), (2, 20, 200), (3, 30, 300);
CREATE TABLE dbo.retyped (id int NOT NULL PRIMARY KEY, x int NULL);
INSERT INTO dbo.retyped VALUES (1, 5), (2, 6), (3, NULL);
CREATE TABLE dbo.retyped2 (id int NOT NULL PRIMARY KEY, x varchar(10) NULL);
INSERT INTO dbo.retyped2 VALUES (1, '5'), (2, '6'), (3, 'six'), (4, 'seven');
CREATE TABLE dbo.retyped3 (id int NOT NULL PRIMARY KEY, x decimal(10, 4) NULL);
INSERT INTO dbo.retyped3 VALUES (1, 1.2345), (2, 2.5);
CREATE TABLE dbo.retyped4 (id int NOT NULL PRIMARY KEY, x bit NULL);
INSERT INTO dbo.retyped4 VALUES (1, 1), (2, 0), (3, 1), (4, NULL);
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_lake_history TO DISK = '$(DIR)/lh_full1.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lh_full1';
GO
CREATE TABLE dbo.wide_new (id int NOT NULL PRIMARY KEY, s varchar(20) NULL, n bigint NULL, at datetime2(3) NULL,
	more int NOT NULL DEFAULT 7);
INSERT INTO dbo.wide_new (id, s, n, at) VALUES (1, 'one, updated', 1, '2026-01-01T00:00:00'), (2, 'two', 22, '2026-01-02T00:00:00'),
	(3, 'three', 3, '2026-01-03T00:00:00'), (5, 'five', 5, '2026-01-05T00:00:00');
DROP TABLE dbo.wide;
EXEC sp_rename 'dbo.wide_new', 'wide';
CREATE TABLE dbo.retyped_new (id int NOT NULL PRIMARY KEY, x varchar(10) NULL);
INSERT INTO dbo.retyped_new VALUES (1, '99'), (2, '6'), (3, NULL);
DROP TABLE dbo.retyped;
EXEC sp_rename 'dbo.retyped_new', 'retyped';
CREATE TABLE dbo.retyped2_new (id int NOT NULL PRIMARY KEY, x int NULL);
INSERT INTO dbo.retyped2_new VALUES (1, 99), (2, 6), (3, 6), (4, NULL);
DROP TABLE dbo.retyped2;
EXEC sp_rename 'dbo.retyped2_new', 'retyped2';
CREATE TABLE dbo.retyped3_new (id int NOT NULL PRIMARY KEY, x decimal(10, 2) NULL);
INSERT INTO dbo.retyped3_new SELECT id, ROUND(x, 2) FROM dbo.retyped3;
DROP TABLE dbo.retyped3;
EXEC sp_rename 'dbo.retyped3_new', 'retyped3';
CREATE TABLE dbo.retyped4_new (id int NOT NULL PRIMARY KEY, x varchar(10) NULL);
INSERT INTO dbo.retyped4_new SELECT id, CASE WHEN id = 3 THEN '0' ELSE CAST(x AS varchar(10)) END FROM dbo.retyped4;
DROP TABLE dbo.retyped4;
EXEC sp_rename 'dbo.retyped4_new', 'retyped4';
DELETE FROM dbo.named WHERE id = 1;
ALTER TABLE dbo.named ALTER COLUMN x varchar(20) NULL;
GO
UPDATE dbo.named SET x = 'thirty' WHERE id = 3;
UPDATE dbo.t SET v = 't1, updated' WHERE id = 1;
UPDATE dbo.t__history SET v = 'h1, updated' WHERE id = 1;
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_history TO DISK = '$(DIR)/lh_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lh_log2';
GO
DELETE FROM dbo.wide WHERE id = 2;
DELETE FROM dbo.t WHERE id = 2;
DELETE FROM dbo.named WHERE id = 2;
DROP TABLE dbo.t__history;
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_history TO DISK = '$(DIR)/lh_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lh_log3';
GO
USE master;
DROP DATABASE bak_lake_history;
GO
