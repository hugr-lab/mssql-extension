-- Spec 089 PR 2d: the tables of mssql_backup_apply's modes `accumulate` and `retain`
-- (test/sql/ducklake/ducklake_apply_modes.test); each table is applied in every mode:
--   lm_full1  acc (keyed, a purge by age and columns that change), slots (a keyless heap), trunc (keyed), part (keyed,
--             partitioned), gone, mover, back, ages (dates old, new and NULL), instants (datetimeoffset), named (a
--             column named as the one the modes mark kept rows in), dated (a date)
--   lm_log2   acc: ids 1-20 purged; slots: 40 of its rows deleted and their slots refilled; ages, instants: old, new and
--             NULL dates deleted
--   lm_log3   acc: ids 1-5 used again, 30 deleted and made again in the step (an update), 31-35 purged; trunc: TRUNCATEd
--             and the same keys loaded again; part: its oldest partition SWITCHed OUT; slots: purged again
--   lm_log4   acc: `dropped` dropped, `renamed` renamed, `widened` int -> bigint, `narrowed` int -> smallint (every value
--             fits), `retyped` varchar -> int (values that are no number); gone and back dropped; mover moved to another
--             schema; ages: its date column renamed; trunc's v decimal(9,3) -> decimal(9,1), which rounds
--             The partitioned tables whose layout the step takes apart: lay_drop loses its partition column, lay_type's gets
--             another type (and function), lay_key only its clustered key's first column
--   lm_log5   acc: `dropped` added again as another type with a default, rows deleted and added; back made again under its
--             name; mover changed; ages: rows deleted, by the renamed column
--   lm_log6   acc: `dropped` dropped and added a third time; rows of every table deleted; ages' date column dropped, dated's made a varchar
--   Rows deleted and columns changed in ONE log backup (lm_log4), so the archive takes them in the step that changes the
--             column: alt (conv varchar -> int, every value a number; mixed varchar -> int, a deleted row's no number;
--             dec decimal(9,3) -> decimal(9,1), a deleted row's rounded), altk (its key int -> smallint), aged (retain's
--             own column date -> datetimeoffset, old, new and NULL dates deleted)
--   sw / sw_new: sw_new made beside sw in lm_log2, in lm_log3 sw dropped and sw_new renamed to sw
--   flt_in / flt_ex: exact numerics made float / real in lm_log4, some of flt_in's values not exact in it, all of flt_ex's
--   cased: dropped and made again as Cased in lm_log3
--   rot / rot_old: rotated in lm_log3 and lm_log5 (rot_old dropped, rot renamed to it, rot made), rows deleted between
--   rr / rr_new: rebuilt beside and renamed over, the new one seen in lm_log2 and renamed in lm_log3, seen in lm_log4
--             and renamed in lm_log5; built and renamed within lm_log6
--   nm / nm_new: rebuilt so in lm_log2 and lm_log3, the new one with a column of the archive's own name
--   mover2: moved to another schema in lm_log4, another table made under its old name in lm_log5
--   mark / mark_ren: the source's own column _mssql_deleted_at, dropped / renamed in lm_log4
-- Every row is generated (spec 085 T4). Run by generate.sh with the sqlcmd variable DIR.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_lake_modes') IS NOT NULL DROP DATABASE bak_lake_modes;
GO
CREATE DATABASE bak_lake_modes COLLATE SQL_Latin1_General_CP1_CI_AS;
ALTER DATABASE bak_lake_modes SET RECOVERY FULL;
GO
USE bak_lake_modes;
GO
CREATE SCHEMA other;
GO
CREATE PARTITION FUNCTION pf_m (date) AS RANGE RIGHT FOR VALUES ('2025-02-01', '2025-03-01');
CREATE PARTITION SCHEME ps_m AS PARTITION pf_m ALL TO ([PRIMARY]);
GO
CREATE TABLE dbo.acc (id int NOT NULL CONSTRAINT pk_acc PRIMARY KEY, created date NOT NULL, dropped varchar(20) NULL,
	renamed varchar(20) NULL, widened int NULL, narrowed int NULL, retyped varchar(20) NULL);
CREATE TABLE dbo.slots (n int NOT NULL, v char(100) NOT NULL);
CREATE TABLE dbo.trunc (id int NOT NULL CONSTRAINT pk_trunc PRIMARY KEY, v decimal(9, 3) NULL);
CREATE TABLE dbo.part (d date NOT NULL, id int NOT NULL, v varchar(20) NULL, CONSTRAINT pk_part PRIMARY KEY (d, id)) ON ps_m (d);
CREATE TABLE dbo.part_out (d date NOT NULL, id int NOT NULL, v varchar(20) NULL, CONSTRAINT pk_part_out PRIMARY KEY (d, id)) ON [PRIMARY];
CREATE TABLE dbo.gone (id int NOT NULL CONSTRAINT pk_gone PRIMARY KEY, v varchar(20) NULL);
CREATE TABLE dbo.back (id int NOT NULL CONSTRAINT pk_back PRIMARY KEY, v varchar(20) NULL);
CREATE TABLE dbo.mover (id int NOT NULL CONSTRAINT pk_mover PRIMARY KEY, v varchar(20) NULL);
CREATE TABLE dbo.ages (id int NOT NULL CONSTRAINT pk_ages PRIMARY KEY, at datetime2(3) NULL, v int NULL);
CREATE TABLE dbo.instants (id int NOT NULL CONSTRAINT pk_instants PRIMARY KEY, at datetimeoffset(0) NULL);
GO
;WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.acc SELECT i, DATEADD(day, i, '2025-01-01'), CONCAT('d', i), CONCAT('r', i), i, i,
	CASE WHEN i % 2 = 0 THEN CAST(i AS varchar(20)) ELSE CONCAT('x', i) END FROM n;
;WITH n AS (SELECT TOP (200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.slots SELECT i, CONCAT('s', i) FROM n;
;WITH n AS (SELECT TOP (50) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.trunc SELECT i, i + 0.125 FROM n;
;WITH n AS (SELECT TOP (80) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.part SELECT DATEADD(day, i, '2025-01-01'), i, CONCAT('p', i) FROM n;
CREATE PARTITION FUNCTION pf_l (date) AS RANGE RIGHT FOR VALUES ('2025-02-01', '2025-03-01', '2025-04-01');
CREATE PARTITION SCHEME ps_l AS PARTITION pf_l ALL TO ([PRIMARY]);
CREATE PARTITION FUNCTION pf_l2 (datetime2(0)) AS RANGE RIGHT FOR VALUES ('2025-02-01', '2025-03-01', '2025-04-01');
CREATE PARTITION SCHEME ps_l2 AS PARTITION pf_l2 ALL TO ([PRIMARY]);
CREATE TABLE dbo.lay_drop (id int NOT NULL CONSTRAINT pk_lay_drop PRIMARY KEY NONCLUSTERED ON [PRIMARY], d date NOT NULL, v char(60) NOT NULL) ON ps_l (d);
CREATE TABLE dbo.lay_type (id int NOT NULL CONSTRAINT pk_lay_type PRIMARY KEY NONCLUSTERED ON [PRIMARY], d date NOT NULL, v char(60) NOT NULL) ON ps_l (d);
CREATE TABLE dbo.lay_key (id int NOT NULL CONSTRAINT pk_lay_key PRIMARY KEY NONCLUSTERED ON [PRIMARY], d date NOT NULL, a int NOT NULL, b int NOT NULL, v char(60) NOT NULL) ON ps_l (d);
CREATE CLUSTERED INDEX ci_lay_drop ON dbo.lay_drop (d) ON ps_l (d);
CREATE CLUSTERED INDEX ci_lay_type ON dbo.lay_type (d) ON ps_l (d);
CREATE CLUSTERED INDEX ci_lay_key ON dbo.lay_key (a, b) ON ps_l (d);
;WITH n AS (SELECT TOP (110) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.lay_key SELECT i, DATEADD(day, i, '2025-01-01'), 200 - i, i % 7, CONCAT('l', i) FROM n;
INSERT INTO dbo.lay_drop SELECT id, d, v FROM dbo.lay_key;
INSERT INTO dbo.lay_type SELECT id, d, v FROM dbo.lay_key;
INSERT INTO dbo.gone VALUES (1, 'a'), (2, 'b'), (3, 'c');
INSERT INTO dbo.back VALUES (1, 'a'), (2, 'b'), (3, 'c');
INSERT INTO dbo.mover VALUES (1, 'a'), (2, 'b'), (3, 'c');
-- Far on either side of any age the test judges by, whenever the fixture is generated.
INSERT INTO dbo.ages VALUES (1, '2001-01-01', 1), (2, '2001-01-01', 2), (3, '2001-01-01', 3), (4, '2001-01-01', 4),
	(11, '2091-01-01', 11), (12, '2091-01-01', 12), (13, '2091-01-01', 13), (14, '2091-01-01', 14),
	(21, NULL, 21), (22, NULL, 22), (23, NULL, 23), (24, NULL, 24);
CREATE TABLE dbo.dated (id int NOT NULL CONSTRAINT pk_dated PRIMARY KEY, at date NULL);
INSERT INTO dbo.dated VALUES (1, '2001-01-01'), (2, '2001-01-01');
CREATE TABLE dbo.named (id int NOT NULL CONSTRAINT pk_named PRIMARY KEY, _mssql_deleted_at datetime2(3) NULL);
INSERT INTO dbo.named VALUES (1, NULL), (2, '2025-01-01');
INSERT INTO dbo.instants VALUES (1, '2001-01-01T00:00:00+02:00'), (2, '2091-01-01T00:00:00+02:00'), (3, NULL), (4, NULL);
GO
CREATE TABLE dbo.alt (id int NOT NULL CONSTRAINT pk_alt PRIMARY KEY, conv varchar(20) NULL, mixed varchar(20) NULL, dec decimal(9, 3) NULL);
INSERT INTO dbo.alt VALUES (1, '1', 'x1', 1.125), (2, '2', '2', 2.5), (3, NULL, NULL, NULL), (4, '4', '4', 4.5), (5, '5', '5', 5.5);
CREATE TABLE dbo.altk (id int NOT NULL CONSTRAINT pk_altk PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.altk VALUES (1, 'a'), (2, 'b'), (3, 'c');
CREATE TABLE dbo.aged (id int NOT NULL CONSTRAINT pk_aged PRIMARY KEY, at date NULL);
INSERT INTO dbo.aged VALUES (1, '2001-01-01'), (2, '2091-01-01'), (3, NULL), (4, '2001-01-01');
CREATE TABLE dbo.sw (id int NOT NULL CONSTRAINT pk_sw PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.sw VALUES (1, 'a'), (2, 'b'), (3, 'c');
CREATE TABLE dbo.mark (id int NOT NULL CONSTRAINT pk_mark PRIMARY KEY, _mssql_deleted_at datetime2(3) NULL);
INSERT INTO dbo.mark VALUES (1, '2025-01-01'), (2, '2025-01-02');
CREATE TABLE dbo.mark_ren (id int NOT NULL CONSTRAINT pk_mark_ren PRIMARY KEY, _mssql_deleted_at datetime2(3) NULL);
INSERT INTO dbo.mark_ren VALUES (1, '2025-01-01'), (2, '2025-01-02');
CREATE TABLE dbo.flt_in (id int NOT NULL CONSTRAINT pk_flt_in PRIMARY KEY, b bigint NULL, i int NULL, d decimal(19, 0) NULL);
INSERT INTO dbo.flt_in VALUES (1, 9007199254740993, 16777217, 9007199254740993), (2, 2, 2, 2), (3, 3, 3, 3);
CREATE TABLE dbo.flt_ex (id int NOT NULL CONSTRAINT pk_flt_ex PRIMARY KEY, b bigint NULL, i int NULL, d decimal(9, 3) NULL, r real NULL);
INSERT INTO dbo.flt_ex VALUES (1, 9007199254740992, 16777216, 1.125, 0.1), (2, 2, 2, 0.1, 0.2), (3, 3, 3, NULL, NULL);
CREATE TABLE dbo.cased (id int NOT NULL CONSTRAINT pk_cased PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.cased VALUES (1, 'a'), (2, 'b'), (3, 'c');
CREATE TABLE dbo.rot (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.rot VALUES (1, 'A'), (2, 'A'), (3, 'A'), (4, 'A');
CREATE TABLE dbo.rot_old (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.rot_old VALUES (1, 'old'), (2, 'old');
CREATE TABLE dbo.rr (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.rr VALUES (1, 'first'), (2, 'first');
CREATE TABLE dbo.nm (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.nm VALUES (1, 'a'), (2, 'b');
CREATE TABLE dbo.mover2 (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.mover2 VALUES (1, 'a'), (2, 'b');
GO
BACKUP DATABASE bak_lake_modes TO DISK = '$(DIR)/lm_full1.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lm_full1';
GO
-- Versions are numbered by their finish dates, which hold whole seconds.
WAITFOR DELAY '00:00:01.100';
DELETE FROM dbo.acc WHERE id <= 20;
DELETE FROM dbo.slots WHERE n BETWEEN 11 AND 50;
;WITH n AS (SELECT TOP (40) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.slots SELECT 1000 + i, CONCAT('again', i) FROM n;
DELETE FROM dbo.ages WHERE id IN (1, 11, 21);
DELETE FROM dbo.instants WHERE id <= 3;
DELETE FROM dbo.named WHERE id = 1;
DELETE FROM dbo.dated WHERE id = 1;
CREATE TABLE dbo.sw_new (id int NOT NULL CONSTRAINT pk_sw_new PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.sw_new SELECT id, v FROM dbo.sw;
DELETE FROM dbo.rot WHERE id = 1;
DELETE FROM dbo.rot_old WHERE id = 1;
DELETE FROM dbo.rr WHERE id = 1;
CREATE TABLE dbo.rr_new (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.rr_new VALUES (1, 'second'), (2, 'second'), (3, 'second');
CREATE TABLE dbo.nm_new (id int NOT NULL PRIMARY KEY, _mssql_deleted_at datetime2(3) NULL);
INSERT INTO dbo.nm_new VALUES (1, NULL), (2, NULL);
GO
BACKUP LOG bak_lake_modes TO DISK = '$(DIR)/lm_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lm_log2';
GO
WAITFOR DELAY '00:00:01.100';
INSERT INTO dbo.acc SELECT n, '2026-01-01', 'again', 'again', n, n, 'again' FROM (VALUES (1), (2), (3), (4), (5)) v(n);
DELETE FROM dbo.acc WHERE id = 30;
INSERT INTO dbo.acc VALUES (30, '2026-01-01', 'replaced', 'replaced', 30, 30, '30');
DELETE FROM dbo.acc WHERE id BETWEEN 31 AND 35;
TRUNCATE TABLE dbo.trunc;
;WITH n AS (SELECT TOP (40) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.trunc SELECT i, i + 0.5 FROM n;
ALTER TABLE dbo.part SWITCH PARTITION 1 TO dbo.part_out;
DELETE FROM dbo.slots WHERE n BETWEEN 101 AND 110;
DELETE FROM dbo.sw_new WHERE id = 1;
UPDATE dbo.sw_new SET v = 'changed' WHERE id = 2;
INSERT INTO dbo.sw_new VALUES (4, 'd');
DROP TABLE dbo.sw;
EXEC sp_rename 'dbo.sw_new', 'sw';
DROP TABLE dbo.cased;
CREATE TABLE dbo.Cased (id int NOT NULL CONSTRAINT pk_cased PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.Cased VALUES (2, 'b'), (3, 'changed'), (4, 'd');
DELETE FROM dbo.rot WHERE id = 2;
DROP TABLE dbo.rot_old;
EXEC sp_rename 'dbo.rot', 'rot_old';
CREATE TABLE dbo.rot (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.rot VALUES (1, 'B'), (2, 'B'), (3, 'B'), (4, 'B');
DELETE FROM dbo.rr_new WHERE id = 1;
DROP TABLE dbo.rr;
EXEC sp_rename 'dbo.rr_new', 'rr';
DROP TABLE dbo.nm;
EXEC sp_rename 'dbo.nm_new', 'nm';
GO
BACKUP LOG bak_lake_modes TO DISK = '$(DIR)/lm_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lm_log3';
GO
WAITFOR DELAY '00:00:01.100';
ALTER TABLE dbo.acc DROP COLUMN dropped;
EXEC sp_rename 'dbo.acc.renamed', 'renamed2', 'COLUMN';
ALTER TABLE dbo.acc ALTER COLUMN widened bigint NULL;
ALTER TABLE dbo.acc ALTER COLUMN narrowed smallint NULL;
UPDATE dbo.acc SET retyped = CAST(id AS varchar(20));
ALTER TABLE dbo.acc ALTER COLUMN retyped int NULL;
DROP TABLE dbo.gone;
DROP TABLE dbo.back;
ALTER SCHEMA other TRANSFER dbo.mover;
EXEC sp_rename 'dbo.ages.at', 'at2', 'COLUMN';
ALTER TABLE dbo.trunc ALTER COLUMN v decimal(9, 1) NULL;
DROP INDEX ci_lay_drop ON dbo.lay_drop WITH (MOVE TO [PRIMARY]);
ALTER TABLE dbo.lay_drop DROP COLUMN d;
DROP INDEX ci_lay_type ON dbo.lay_type WITH (MOVE TO [PRIMARY]);
ALTER TABLE dbo.lay_type ALTER COLUMN d datetime2(0) NOT NULL;
CREATE CLUSTERED INDEX ci_lay_type ON dbo.lay_type (d) ON ps_l2 (d);
CREATE CLUSTERED INDEX ci_lay_key ON dbo.lay_key (b) WITH (DROP_EXISTING = ON) ON ps_l (d);
ALTER TABLE dbo.lay_key DROP COLUMN a;
DELETE FROM dbo.alt WHERE id <= 3;
ALTER TABLE dbo.alt ALTER COLUMN conv int NULL;
ALTER TABLE dbo.alt ALTER COLUMN mixed int NULL;
ALTER TABLE dbo.alt ALTER COLUMN dec decimal(9, 1) NULL;
DELETE FROM dbo.altk WHERE id = 1;
ALTER TABLE dbo.altk DROP CONSTRAINT pk_altk;
ALTER TABLE dbo.altk ALTER COLUMN id smallint NOT NULL;
ALTER TABLE dbo.altk ADD CONSTRAINT pk_altk PRIMARY KEY (id);
DELETE FROM dbo.aged WHERE id <= 3;
ALTER TABLE dbo.aged ALTER COLUMN at datetimeoffset(0) NULL;
DELETE FROM dbo.flt_in WHERE id = 1;
ALTER TABLE dbo.flt_in ALTER COLUMN b float NULL;
ALTER TABLE dbo.flt_in ALTER COLUMN i real NULL;
ALTER TABLE dbo.flt_in ALTER COLUMN d float NULL;
DELETE FROM dbo.flt_ex WHERE id = 1;
ALTER TABLE dbo.flt_ex ALTER COLUMN b float NULL;
ALTER TABLE dbo.flt_ex ALTER COLUMN i real NULL;
ALTER TABLE dbo.flt_ex ALTER COLUMN d float NULL;
ALTER TABLE dbo.flt_ex ALTER COLUMN r float NULL;
DELETE FROM dbo.mark WHERE id = 1;
ALTER TABLE dbo.mark DROP COLUMN _mssql_deleted_at;
DELETE FROM dbo.mark_ren WHERE id = 1;
EXEC sp_rename 'dbo.mark_ren._mssql_deleted_at', 'was_deleted', 'COLUMN';
DELETE FROM dbo.rot WHERE id = 1;
DELETE FROM dbo.rot_old WHERE id = 3;
DELETE FROM dbo.rr WHERE id = 2;
CREATE TABLE dbo.rr_new (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.rr_new VALUES (1, 'third'), (2, 'third'), (3, 'third');
DELETE FROM dbo.mover2 WHERE id = 1;
ALTER SCHEMA other TRANSFER dbo.mover2;
GO
BACKUP LOG bak_lake_modes TO DISK = '$(DIR)/lm_log4.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lm_log4';
GO
WAITFOR DELAY '00:00:01.100';
ALTER TABLE dbo.acc ADD dropped int NOT NULL CONSTRAINT df_dropped DEFAULT 7;
GO
DELETE FROM dbo.acc WHERE id BETWEEN 41 AND 45;
INSERT INTO dbo.acc (id, created, renamed2, widened, narrowed, retyped, dropped) VALUES (201, '2026-01-01', 'new', 5000000000, 201, 201, 201);
CREATE TABLE dbo.back (id int NOT NULL CONSTRAINT pk_back PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.back VALUES (2, 'b'), (3, 'changed'), (4, 'd');
DELETE FROM other.mover WHERE id = 1;
UPDATE other.mover SET v = 'moved' WHERE id = 2;
DELETE FROM dbo.ages WHERE id IN (2, 12, 22);
DELETE FROM dbo.rot WHERE id = 2;
DROP TABLE dbo.rot_old;
EXEC sp_rename 'dbo.rot', 'rot_old';
CREATE TABLE dbo.rot (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.rot VALUES (1, 'C'), (2, 'C'), (3, 'C'), (4, 'C');
DROP TABLE dbo.rr;
EXEC sp_rename 'dbo.rr_new', 'rr';
CREATE TABLE dbo.mover2 (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.mover2 VALUES (1, 'new'), (7, 'new');
GO
BACKUP LOG bak_lake_modes TO DISK = '$(DIR)/lm_log5.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lm_log5';
GO
WAITFOR DELAY '00:00:01.100';
ALTER TABLE dbo.acc DROP CONSTRAINT df_dropped;
ALTER TABLE dbo.acc DROP COLUMN dropped;
GO
ALTER TABLE dbo.acc ADD dropped date NULL;
GO
UPDATE dbo.acc SET dropped = '2026-02-02' WHERE id BETWEEN 60 AND 65;
DELETE FROM dbo.acc WHERE id = 50;
ALTER TABLE dbo.ages DROP COLUMN at2;
ALTER TABLE dbo.dated ALTER COLUMN at varchar(20) NULL;
GO
DELETE FROM dbo.ages WHERE id IN (3, 13, 23);
DELETE FROM dbo.trunc WHERE id = 1;
DELETE FROM dbo.slots WHERE n = 1;
DELETE FROM dbo.back WHERE id = 4;
DELETE FROM dbo.part WHERE id = 70;
DELETE FROM dbo.rot WHERE id = 1;
DELETE FROM dbo.rot_old WHERE id = 3;
DROP TABLE dbo.rr;
CREATE TABLE dbo.rr_new (id int NOT NULL PRIMARY KEY, v varchar(20) NULL);
INSERT INTO dbo.rr_new VALUES (3, 'fourth'), (4, 'fourth');
EXEC sp_rename 'dbo.rr_new', 'rr';
DELETE FROM dbo.mover2 WHERE id = 1;
DELETE FROM other.mover2 WHERE id = 2;
GO
BACKUP LOG bak_lake_modes TO DISK = '$(DIR)/lm_log6.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'lm_log6';
GO
