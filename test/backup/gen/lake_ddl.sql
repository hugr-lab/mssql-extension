-- Spec 089 PR 2c: the schema changes an applier turns into a lake table's DDL (D5), one kind or several a log backup,
-- rows changed beside them, and the steps no change set tells, whose rows it compares (D7). For the oracle lane and local development,
-- compressed; committed under test/data/backup/lake_ddl, read by test/sql/ducklake/ducklake_apply_ddl.test.
--   ld_full1  the tables as made
--   ld_log2   ev: columns a and b swap names, e and f (NOT NULL DEFAULT) added; hv, keyless with rows alike: g added
--             with a default; s1 and s2 swap names; views made
--   ld_log3   ev: a widened (int to bigint), d too (decimal), dt a date made a datetime2, e an int made a string, f
--             dropped; hv.a an int made a string; pk_wide's key widened; so's column, first in its clustered key, dropped
--             small, three rows: its key narrowed (a type DuckLake does not change into), a date holding 9999-12-31 and
--             0001-01-01 made a datetime2(7)
--   ld_log4   small.p, a date (the test partitions by its year), dropped and added again an int;
--             keys: kc's another column, kh's added, kd's dropped, kt's an int made a string; rb built anew and renamed
--             over the old; mv moved to another schema; a view altered, another dropped
--   ld_log5   ev: dt made a datetimeoffset, b dropped and added again, c renamed as b was before; hv truncated, a column
--             added, loaded; kh rebuilt with a column added; rb dropped and another table made under its name
--   ld_diff6  rows only
-- A pause before each backup: versions are numbered by HEADERONLY's finish dates, to the second.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_lake_ddl') IS NOT NULL DROP DATABASE bak_lake_ddl;
GO
CREATE DATABASE bak_lake_ddl;
GO
ALTER DATABASE bak_lake_ddl SET RECOVERY FULL;
GO
USE bak_lake_ddl;
GO
CREATE SCHEMA s2;
GO
CREATE TABLE dbo.ev (id int NOT NULL CONSTRAINT pk_ev PRIMARY KEY, a int NULL, b int NULL, c varchar(20) NULL, d decimal(10, 2) NULL, dt date NULL);
CREATE TABLE dbo.hv (a int NULL, b varchar(20) NULL);
CREATE TABLE dbo.s1 (id int NOT NULL CONSTRAINT pk_s1 PRIMARY KEY, v varchar(10) NULL);
CREATE TABLE dbo.s2 (id int NOT NULL CONSTRAINT pk_s2 PRIMARY KEY, w int NULL);
CREATE TABLE dbo.pk_wide (id int NOT NULL CONSTRAINT pk_pk_wide PRIMARY KEY, v int NULL);
CREATE TABLE dbo.so (grp int NOT NULL, id int NOT NULL, v int NULL, CONSTRAINT pk_so PRIMARY KEY CLUSTERED (grp, id));
CREATE TABLE dbo.kc (id int NOT NULL CONSTRAINT pk_kc PRIMARY KEY, code int NOT NULL, v int NULL);
CREATE TABLE dbo.kh (id int NOT NULL, v int NULL);
CREATE TABLE dbo.kd (id int NOT NULL CONSTRAINT pk_kd PRIMARY KEY, v int NULL);
CREATE TABLE dbo.kt (id int NOT NULL CONSTRAINT pk_kt PRIMARY KEY, v int NULL);
CREATE TABLE dbo.rb (id int NOT NULL CONSTRAINT pk_rb PRIMARY KEY, v int NULL, old_only int NULL);
CREATE TABLE dbo.mv (id int NOT NULL CONSTRAINT pk_mv PRIMARY KEY, v int NULL);
CREATE TABLE dbo.small (id bigint NOT NULL CONSTRAINT pk_small PRIMARY KEY, d date NULL, p date NULL);
CREATE TABLE dbo.quiet (id int NOT NULL CONSTRAINT pk_quiet PRIMARY KEY, v int NULL);
GO
DECLARE @n TABLE (n int PRIMARY KEY);
INSERT INTO @n SELECT TOP (400) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) FROM sys.all_columns;
INSERT INTO dbo.ev SELECT n, n * 10, n * 100, CONCAT('c', n), n + 0.25, DATEADD(day, n, '2024-01-01') FROM @n;
UPDATE dbo.ev SET a = NULL, d = NULL, dt = NULL WHERE id % 50 = 0;
INSERT INTO dbo.hv SELECT n % 40, CONCAT('b', n % 4) FROM @n;
INSERT INTO dbo.s1 SELECT n, CONCAT('one', n) FROM @n WHERE n <= 20;
INSERT INTO dbo.s2 SELECT n, -n FROM @n WHERE n <= 30;
INSERT INTO dbo.pk_wide SELECT n, n FROM @n;
INSERT INTO dbo.so SELECT n % 5, n, n FROM @n;
INSERT INTO dbo.kc SELECT n, 1000 - n, n FROM @n;
INSERT INTO dbo.kh SELECT n, n FROM @n;
INSERT INTO dbo.kd SELECT n, n % 7 FROM @n;
INSERT INTO dbo.kt SELECT n, n % 7 FROM @n;
INSERT INTO dbo.rb SELECT n, n, n FROM @n;
INSERT INTO dbo.mv SELECT n, n FROM @n WHERE n <= 50;
INSERT INTO dbo.small VALUES (1, '9999-12-31', '2024-01-01'), (2, '0001-01-01', '2025-01-01'), (3, '2024-05-06', NULL);
INSERT INTO dbo.quiet SELECT n, n FROM @n WHERE n <= 50;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_lake_ddl TO DISK = '$(DIR)/ld_full1.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ld_full1';
GO
EXEC sp_rename 'dbo.ev.a', 'x', 'COLUMN';
EXEC sp_rename 'dbo.ev.b', 'a', 'COLUMN';
EXEC sp_rename 'dbo.ev.x', 'b', 'COLUMN';
ALTER TABLE dbo.ev ADD e int NULL, f int NOT NULL CONSTRAINT df_ev_f DEFAULT 7;
GO
UPDATE dbo.ev SET e = id, a = a + 1 WHERE id <= 30;
UPDATE dbo.ev SET f = 8 WHERE id = 40;
DELETE FROM dbo.ev WHERE id = 41;
INSERT INTO dbo.ev (id, a, b, c, d, dt, e) VALUES (1001, 1, 2, 'new', 3.5, '2025-01-01', 4);
ALTER TABLE dbo.hv ADD g varchar(5) NOT NULL CONSTRAINT df_hv_g DEFAULT 'g';
GO
UPDATE TOP (3) dbo.hv SET g = 'h' WHERE a = 1;
DELETE TOP (2) FROM dbo.hv WHERE a = 2;
INSERT INTO dbo.hv VALUES (1, 'b1', 'g'), (1, 'b1', 'g'), (NULL, NULL, 'z');
EXEC sp_rename 'dbo.s1', 's0';
EXEC sp_rename 'dbo.s2', 's1';
EXEC sp_rename 'dbo.s0', 's2';
GO
CREATE VIEW dbo.v_ev AS SELECT id, a FROM dbo.ev;
GO
CREATE VIEW dbo.v_gone AS SELECT 1 AS one;
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_ddl TO DISK = '$(DIR)/ld_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ld_log2';
GO
ALTER TABLE dbo.ev ALTER COLUMN a bigint NULL;
ALTER TABLE dbo.ev ALTER COLUMN d decimal(14, 4) NULL;
ALTER TABLE dbo.ev ALTER COLUMN dt datetime2(0) NULL;
ALTER TABLE dbo.ev ALTER COLUMN e varchar(20) NULL;
ALTER TABLE dbo.ev DROP CONSTRAINT df_ev_f;
ALTER TABLE dbo.ev DROP COLUMN f;
GO
UPDATE dbo.ev SET a = 5000000000, d = 1.2345, dt = '2024-05-06T07:08:09', e = 'text' WHERE id = 7;
ALTER TABLE dbo.hv ALTER COLUMN a varchar(12) NULL;
GO
UPDATE dbo.hv SET a = 'none' WHERE a IS NULL;
ALTER TABLE dbo.pk_wide DROP CONSTRAINT pk_pk_wide;
ALTER TABLE dbo.pk_wide ALTER COLUMN id bigint NOT NULL;
ALTER TABLE dbo.pk_wide ADD CONSTRAINT pk_pk_wide PRIMARY KEY (id);
GO
UPDATE dbo.pk_wide SET v = -1 WHERE id = 9;
INSERT INTO dbo.pk_wide VALUES (5000000000, 1);
ALTER TABLE dbo.small DROP CONSTRAINT pk_small;
ALTER TABLE dbo.small ALTER COLUMN id int NOT NULL;
ALTER TABLE dbo.small ADD CONSTRAINT pk_small PRIMARY KEY (id);
ALTER TABLE dbo.small ALTER COLUMN d datetime2(7) NULL;
ALTER TABLE dbo.so DROP CONSTRAINT pk_so;
ALTER TABLE dbo.so DROP COLUMN grp;
ALTER TABLE dbo.so ADD CONSTRAINT pk_so PRIMARY KEY CLUSTERED (id);
GO
UPDATE dbo.so SET v = 0 WHERE id = 3;
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_ddl TO DISK = '$(DIR)/ld_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ld_log3';
GO
ALTER TABLE dbo.small DROP COLUMN p;
ALTER TABLE dbo.kc DROP CONSTRAINT pk_kc;
ALTER TABLE dbo.small ADD p int NULL;
ALTER TABLE dbo.kc ADD CONSTRAINT pk_kc PRIMARY KEY (code);
UPDATE dbo.kc SET v = -v WHERE id <= 5;
UPDATE dbo.kc SET code = code + 5000 WHERE id = 6;
DELETE FROM dbo.kc WHERE id = 7;
UPDATE dbo.kh SET v = -v WHERE id <= 5;
DELETE FROM dbo.kh WHERE id = 6;
ALTER TABLE dbo.kh ADD CONSTRAINT pk_kh PRIMARY KEY (id);
INSERT INTO dbo.kh VALUES (2001, 1);
ALTER TABLE dbo.kd DROP CONSTRAINT pk_kd;
UPDATE dbo.kd SET v = 100 WHERE id = 8;
INSERT INTO dbo.kd VALUES (9, 2), (9, 2);
ALTER TABLE dbo.kt DROP CONSTRAINT pk_kt;
ALTER TABLE dbo.kt ALTER COLUMN id varchar(12) NOT NULL;
ALTER TABLE dbo.kt ADD CONSTRAINT pk_kt PRIMARY KEY (id);
GO
UPDATE dbo.kt SET v = -1 WHERE id = '9';
INSERT INTO dbo.kt VALUES ('nine', 9);
GO
CREATE TABLE dbo.rb_new (id int NOT NULL, added varchar(10) NULL, v int NULL, CONSTRAINT pk_rb_new PRIMARY KEY (id));
GO
INSERT INTO dbo.rb_new SELECT id, CONCAT('r', id), CASE WHEN id = 3 THEN 33 ELSE v END FROM dbo.rb WHERE id <> 4;
INSERT INTO dbo.rb_new VALUES (3001, 'only new', 1);
DROP TABLE dbo.rb;
EXEC sp_rename 'dbo.rb_new', 'rb';
ALTER SCHEMA s2 TRANSFER dbo.mv;
UPDATE s2.mv SET v = 0 WHERE id = 1;
GO
ALTER VIEW dbo.v_ev AS SELECT id, a, b FROM dbo.ev;
GO
DROP VIEW dbo.v_gone;
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_ddl TO DISK = '$(DIR)/ld_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ld_log4';
GO
ALTER TABLE dbo.ev ALTER COLUMN dt datetimeoffset(3) NULL;
ALTER TABLE dbo.ev DROP COLUMN b;
GO
EXEC sp_rename 'dbo.ev.c', 'b', 'COLUMN';
ALTER TABLE dbo.ev ADD c varchar(20) NOT NULL CONSTRAINT df_ev_c DEFAULT 'again';
GO
UPDATE dbo.ev SET c = 'set', b = 'moved' WHERE id = 11;
TRUNCATE TABLE dbo.hv;
ALTER TABLE dbo.hv ADD h int NULL;
GO
INSERT INTO dbo.hv VALUES ('1', 'b1', 'g', 1), ('1', 'b1', 'g', 1), ('2', 'b2', 'g', NULL);
ALTER TABLE dbo.kh ADD extra int NOT NULL CONSTRAINT df_kh_extra DEFAULT 5;
GO
ALTER INDEX pk_kh ON dbo.kh REBUILD;
DROP TABLE dbo.rb;
CREATE TABLE dbo.rb (other uniqueidentifier NOT NULL CONSTRAINT pk_rb_other PRIMARY KEY, w float NULL);
GO
INSERT INTO dbo.rb VALUES ('11111111-2222-3333-4444-555555555555', 0.5), ('21111111-2222-3333-4444-555555555555', NULL);
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_ddl TO DISK = '$(DIR)/ld_log5.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ld_log5';
GO
UPDATE dbo.ev SET c = 'last' WHERE id BETWEEN 100 AND 110;
UPDATE dbo.kd SET v = 3 WHERE id = 9;
INSERT INTO dbo.hv VALUES ('3', 'b3', 'g', 3);
UPDATE dbo.kt SET v = 5 WHERE id = 'nine';
UPDATE dbo.rb SET w = 1.5 WHERE w IS NULL;
GO
CHECKPOINT;
GO
WAITFOR DELAY '00:00:02';
BACKUP DATABASE bak_lake_ddl TO DISK = '$(DIR)/ld_diff6.bak' WITH FORMAT, INIT, DIFFERENTIAL, CHECKSUM, COMPRESSION, NAME = 'ld_diff6';
GO
