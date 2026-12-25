-- Spec 089 PR 6: 58 changes of a source's schema, one a table, each with rows changed beside it, for the oracle lane
-- (LAKE_CHAIN: mssql_backup_apply's lakes compared with RESTORE at every version). Not committed: lake_ddl holds the
-- cases test/sql/ducklake reads.
--   lc_full1  a table a change, dbo.base's 100 rows in each
--   lc_log2   rows deleted and updated in every table
--   lc_log3   the changes, and rows inserted, updated and deleted after them
--   lc_log4   rows again; c25's column and t16's table back
--   lc_diff5  rows of the c and r tables
-- The tables: c01-c25 columns, k01-k12 keys, r01-r04 relations, t01-t17 tables; each change is named where it is made.
-- A pause before each backup: versions are numbered by HEADERONLY's finish dates, to the second.
-- Every row is generated (spec 085 T4). Run by generate.sh with the sqlcmd variable DIR.
SET QUOTED_IDENTIFIER ON;
SET NOCOUNT ON;
GO
IF DB_ID('bak_lake_changes') IS NOT NULL DROP DATABASE bak_lake_changes;
GO
CREATE DATABASE bak_lake_changes;
GO
ALTER DATABASE bak_lake_changes SET RECOVERY FULL;
GO
USE bak_lake_changes;
GO
CREATE SCHEMA s2;
GO
CREATE PARTITION FUNCTION pf(int) AS RANGE LEFT FOR VALUES (50,150);
CREATE PARTITION SCHEME ps AS PARTITION pf ALL TO ([PRIMARY]);
GO
CREATE TABLE dbo.base (id int NOT NULL CONSTRAINT pk_base PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.base SELECT n,n+500,n*10,-n,CONCAT('b',n),CONCAT('',n),n+0.25,CASE WHEN n%2=1 THEN DATEADD(day,n,'2020-01-01') ELSE DATEADD(day,n,'2026-06-01') END FROM (SELECT TOP (100) CAST(ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS int) n FROM sys.all_columns) q;
GO
CREATE TABLE dbo.c01 (id int NOT NULL CONSTRAINT pk_c01 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c01 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c02 (id int NOT NULL CONSTRAINT pk_c02 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c02 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c03 (id int NOT NULL CONSTRAINT pk_c03 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c03 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c04 (id int NOT NULL CONSTRAINT pk_c04 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c04 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c05 (id int NOT NULL CONSTRAINT pk_c05 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c05 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c06 (id int NOT NULL CONSTRAINT pk_c06 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c06 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c07 (id int NOT NULL CONSTRAINT pk_c07 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c07 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c08 (id int NOT NULL CONSTRAINT pk_c08 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c08 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c09 (id int NOT NULL CONSTRAINT pk_c09 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c09 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c10 (id int NOT NULL CONSTRAINT pk_c10 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c10 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c11 (id int NOT NULL CONSTRAINT pk_c11 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c11 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c12 (id int NOT NULL CONSTRAINT pk_c12 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c12 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c13 (id int NOT NULL CONSTRAINT pk_c13 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c13 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c14 (id int NOT NULL CONSTRAINT pk_c14 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c14 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c15 (id int NOT NULL CONSTRAINT pk_c15 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c15 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c16 (id int NOT NULL CONSTRAINT pk_c16 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c16 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c17 (id int NOT NULL CONSTRAINT pk_c17 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c17 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c18 (id int NOT NULL CONSTRAINT pk_c18 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c18 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c19 (id int NOT NULL CONSTRAINT pk_c19 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c19 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c20 (id int NOT NULL CONSTRAINT pk_c20 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c20 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c21 (id int NOT NULL CONSTRAINT pk_c21 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c21 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c22 (id int NOT NULL CONSTRAINT pk_c22 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c22 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c23 (id int NOT NULL CONSTRAINT pk_c23 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c23 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c24 (id int NOT NULL CONSTRAINT pk_c24 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c24 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.c25 (id int NOT NULL CONSTRAINT pk_c25 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.c25 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k01 (id int NOT NULL CONSTRAINT pk_k01 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k01 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k02 (id int NOT NULL, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k02 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k03 (id int NOT NULL CONSTRAINT pk_k03 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k03 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k04 (id int NOT NULL CONSTRAINT pk_k04 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k04 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k05 (id int NOT NULL CONSTRAINT pk_k05 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k05 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k06 (id int NOT NULL CONSTRAINT pk_k06 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k06 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k07 (id int NOT NULL CONSTRAINT pk_k07 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k07 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k08 (id int NOT NULL CONSTRAINT pk_k08 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k08 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k09 (id int NOT NULL CONSTRAINT pk_k09 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k09 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k10 (id int NOT NULL, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k10 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k11 (id int NOT NULL CONSTRAINT pk_k11 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k11 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.k12 (id int NOT NULL CONSTRAINT pk_k12 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.k12 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.r01 (id int NOT NULL CONSTRAINT pk_r01 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.r01 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.r02_p (id int NOT NULL CONSTRAINT pk_r02_p PRIMARY KEY);
INSERT INTO dbo.r02_p SELECT id FROM dbo.base;
INSERT INTO dbo.r02_p VALUES (201),(202);
CREATE TABLE dbo.r02 (id int NOT NULL CONSTRAINT pk_r02 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.r02 SELECT * FROM dbo.base;
ALTER TABLE dbo.r02 ADD CONSTRAINT fk_r02 FOREIGN KEY (id) REFERENCES dbo.r02_p(id) ON DELETE CASCADE;
GO
CREATE TABLE dbo.r03 (id int NOT NULL CONSTRAINT pk_r03 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.r03 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.r04 (id int NOT NULL CONSTRAINT pk_r04 PRIMARY KEY, u int NULL, a int NULL CONSTRAINT df_r04 DEFAULT 3, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.r04 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t02 (id int NOT NULL CONSTRAINT pk_t02 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t02 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t03 (id int NOT NULL CONSTRAINT pk_t03 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t03 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t04 (id int NOT NULL CONSTRAINT pk_t04 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t04 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t05 (id int NOT NULL CONSTRAINT pk_t05 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t05 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t06 (id int NOT NULL CONSTRAINT pk_t06 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t06 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t07 (id int NOT NULL CONSTRAINT pk_t07 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t07 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t08 (id int NOT NULL CONSTRAINT pk_t08 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
CREATE TABLE dbo.t08_b (id int NOT NULL CONSTRAINT pk_t08_b PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t08_b SELECT id+300,u,a,c,'second',s,m,d FROM dbo.base WHERE id<=40;
GO
INSERT INTO dbo.t08 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t09 (id int NOT NULL CONSTRAINT pk_t09 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t09 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t10 (id int NOT NULL CONSTRAINT pk_t10 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t10 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t11 (id int NOT NULL CONSTRAINT pk_t11 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t11 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t12 (id int NOT NULL CONSTRAINT pk_t12 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t12 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t13 (id int NOT NULL CONSTRAINT pk_t13 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t13 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t14 (id int NOT NULL CONSTRAINT pk_t14 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t14 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t15 (id int NOT NULL CONSTRAINT pk_t15 PRIMARY KEY ON ps(id), u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL) ON ps(id);
CREATE TABLE dbo.t15_out (id int NOT NULL CONSTRAINT pk_t15_out PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t15 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t16 (id int NOT NULL CONSTRAINT pk_t16 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t16 SELECT * FROM dbo.base;
GO
CREATE TABLE dbo.t17 (id int NOT NULL CONSTRAINT pk_t17 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t17 SELECT * FROM dbo.base;
GO
GO
CHECKPOINT;
WAITFOR DELAY '00:00:02';
BACKUP DATABASE bak_lake_changes TO DISK = N'$(DIR)/lc_full1.bak' WITH FORMAT,INIT,CHECKSUM,COMPRESSION;
GO
DELETE FROM dbo.c01 WHERE id<=6;
UPDATE dbo.c01 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c02 WHERE id<=6;
UPDATE dbo.c02 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c03 WHERE id<=6;
UPDATE dbo.c03 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c04 WHERE id<=6;
UPDATE dbo.c04 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c05 WHERE id<=6;
UPDATE dbo.c05 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c06 WHERE id<=6;
UPDATE dbo.c06 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c07 WHERE id<=6;
UPDATE dbo.c07 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c08 WHERE id<=6;
UPDATE dbo.c08 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c09 WHERE id<=6;
UPDATE dbo.c09 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c10 WHERE id<=6;
UPDATE dbo.c10 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c11 WHERE id<=6;
UPDATE dbo.c11 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c12 WHERE id<=6;
UPDATE dbo.c12 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c13 WHERE id<=6;
UPDATE dbo.c13 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c14 WHERE id<=6;
UPDATE dbo.c14 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c15 WHERE id<=6;
UPDATE dbo.c15 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c16 WHERE id<=6;
UPDATE dbo.c16 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c17 WHERE id<=6;
UPDATE dbo.c17 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c18 WHERE id<=6;
UPDATE dbo.c18 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c19 WHERE id<=6;
UPDATE dbo.c19 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c20 WHERE id<=6;
UPDATE dbo.c20 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c21 WHERE id<=6;
UPDATE dbo.c21 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c22 WHERE id<=6;
UPDATE dbo.c22 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c23 WHERE id<=6;
UPDATE dbo.c23 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c24 WHERE id<=6;
UPDATE dbo.c24 SET b='upd2' WHERE id=7;
DELETE FROM dbo.c25 WHERE id<=6;
UPDATE dbo.c25 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k01 WHERE id<=6;
UPDATE dbo.k01 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k02 WHERE id<=6;
UPDATE dbo.k02 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k03 WHERE id<=6;
UPDATE dbo.k03 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k04 WHERE id<=6;
UPDATE dbo.k04 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k05 WHERE id<=6;
UPDATE dbo.k05 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k06 WHERE id<=6;
UPDATE dbo.k06 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k07 WHERE id<=6;
UPDATE dbo.k07 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k08 WHERE id<=6;
UPDATE dbo.k08 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k09 WHERE id<=6;
UPDATE dbo.k09 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k10 WHERE id<=6;
UPDATE dbo.k10 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k11 WHERE id<=6;
UPDATE dbo.k11 SET b='upd2' WHERE id=7;
DELETE FROM dbo.k12 WHERE id<=6;
UPDATE dbo.k12 SET b='upd2' WHERE id=7;
DELETE FROM dbo.r01 WHERE id<=6;
UPDATE dbo.r01 SET b='upd2' WHERE id=7;
DELETE FROM dbo.r02 WHERE id<=6;
UPDATE dbo.r02 SET b='upd2' WHERE id=7;
DELETE FROM dbo.r03 WHERE id<=6;
UPDATE dbo.r03 SET b='upd2' WHERE id=7;
DELETE FROM dbo.r04 WHERE id<=6;
UPDATE dbo.r04 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t02 WHERE id<=6;
UPDATE dbo.t02 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t03 WHERE id<=6;
UPDATE dbo.t03 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t04 WHERE id<=6;
UPDATE dbo.t04 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t05 WHERE id<=6;
UPDATE dbo.t05 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t06 WHERE id<=6;
UPDATE dbo.t06 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t07 WHERE id<=6;
UPDATE dbo.t07 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t08 WHERE id<=6;
UPDATE dbo.t08 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t09 WHERE id<=6;
UPDATE dbo.t09 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t10 WHERE id<=6;
UPDATE dbo.t10 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t11 WHERE id<=6;
UPDATE dbo.t11 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t12 WHERE id<=6;
UPDATE dbo.t12 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t13 WHERE id<=6;
UPDATE dbo.t13 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t14 WHERE id<=6;
UPDATE dbo.t14 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t15 WHERE id<=6;
UPDATE dbo.t15 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t16 WHERE id<=6;
UPDATE dbo.t16 SET b='upd2' WHERE id=7;
DELETE FROM dbo.t17 WHERE id<=6;
UPDATE dbo.t17 SET b='upd2' WHERE id=7;
GO
CHECKPOINT;
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_changes TO DISK = N'$(DIR)/lc_log2.trn' WITH FORMAT,INIT,CHECKSUM,COMPRESSION;
GO
-- c01: ADD column NULL
ALTER TABLE dbo.c01 ADD x int NULL;
GO
UPDATE dbo.c01 SET b='upd' WHERE id=12;
DELETE FROM dbo.c01 WHERE id IN (10,11);
INSERT INTO dbo.c01 (id,b) VALUES (201,'new');
GO
-- c02: ADD column NOT NULL DEFAULT
ALTER TABLE dbo.c02 ADD x int NOT NULL CONSTRAINT df_c02 DEFAULT 7;
GO
UPDATE dbo.c02 SET b='upd' WHERE id=12;
DELETE FROM dbo.c02 WHERE id IN (10,11);
INSERT INTO dbo.c02 (id,b) VALUES (201,'new');
GO
-- c03: ADD column, then fill it
ALTER TABLE dbo.c03 ADD x varchar(10) NULL;
GO
UPDATE dbo.c03 SET x='x'+b WHERE id>50;
GO
UPDATE dbo.c03 SET b='upd' WHERE id=12;
DELETE FROM dbo.c03 WHERE id IN (10,11);
INSERT INTO dbo.c03 (id,b) VALUES (201,'new');
GO
-- c04: ADD computed column (persisted)
ALTER TABLE dbo.c04 ADD x AS (a*2) PERSISTED;
GO
UPDATE dbo.c04 SET b='upd' WHERE id=12;
DELETE FROM dbo.c04 WHERE id IN (10,11);
INSERT INTO dbo.c04 (id,b) VALUES (201,'new');
GO
-- c05: ADD computed column (not persisted)
ALTER TABLE dbo.c05 ADD x AS (a*2);
GO
UPDATE dbo.c05 SET b='upd' WHERE id=12;
DELETE FROM dbo.c05 WHERE id IN (10,11);
INSERT INTO dbo.c05 (id,b) VALUES (201,'new');
GO
-- c06: DROP column
ALTER TABLE dbo.c06 DROP COLUMN a;
GO
UPDATE dbo.c06 SET b='upd' WHERE id=12;
DELETE FROM dbo.c06 WHERE id IN (10,11);
INSERT INTO dbo.c06 (id,b) VALUES (201,'new');
GO
-- c07: DROP + ADD same name, same type
ALTER TABLE dbo.c07 DROP COLUMN a;
GO
ALTER TABLE dbo.c07 ADD a int NULL;
GO
UPDATE dbo.c07 SET a=1 WHERE id<50;
GO
UPDATE dbo.c07 SET b='upd' WHERE id=12;
DELETE FROM dbo.c07 WHERE id IN (10,11);
INSERT INTO dbo.c07 (id,b) VALUES (201,'new');
GO
-- c08: DROP + ADD same name, other type
ALTER TABLE dbo.c08 DROP COLUMN a;
GO
ALTER TABLE dbo.c08 ADD a varchar(10) NULL;
GO
UPDATE dbo.c08 SET a='t' WHERE id<50;
GO
UPDATE dbo.c08 SET b='upd' WHERE id=12;
DELETE FROM dbo.c08 WHERE id IN (10,11);
INSERT INTO dbo.c08 (id,b) VALUES (201,'new');
GO
-- c09: RENAME column
EXEC sp_rename 'dbo.c09.a','a2','COLUMN';
GO
UPDATE dbo.c09 SET b='upd' WHERE id=12;
DELETE FROM dbo.c09 WHERE id IN (10,11);
INSERT INTO dbo.c09 (id,b) VALUES (201,'new');
GO
-- c10: two columns swap names
EXEC sp_rename 'dbo.c10.a','zz','COLUMN';
EXEC sp_rename 'dbo.c10.c','a','COLUMN';
EXEC sp_rename 'dbo.c10.zz','c','COLUMN';
GO
UPDATE dbo.c10 SET b='upd' WHERE id=12;
DELETE FROM dbo.c10 WHERE id IN (10,11);
INSERT INTO dbo.c10 (id,b) VALUES (201,'new');
GO
-- c11: RENAME column by case only
EXEC sp_rename 'dbo.c11.a','A','COLUMN';
GO
UPDATE dbo.c11 SET b='upd' WHERE id=12;
DELETE FROM dbo.c11 WHERE id IN (10,11);
INSERT INTO dbo.c11 (id,b) VALUES (201,'new');
GO
-- c12: type widened: int -> bigint
ALTER TABLE dbo.c12 ALTER COLUMN a bigint NULL;
GO
UPDATE dbo.c12 SET a=5000000000 WHERE id=14;
GO
UPDATE dbo.c12 SET b='upd' WHERE id=12;
DELETE FROM dbo.c12 WHERE id IN (10,11);
INSERT INTO dbo.c12 (id,b) VALUES (201,'new');
GO
-- c13: type narrowed: int -> smallint
ALTER TABLE dbo.c13 ALTER COLUMN a smallint NULL;
GO
UPDATE dbo.c13 SET b='upd' WHERE id=12;
DELETE FROM dbo.c13 WHERE id IN (10,11);
INSERT INTO dbo.c13 (id,b) VALUES (201,'new');
GO
-- c14: type changed: int -> varchar
ALTER TABLE dbo.c14 ALTER COLUMN a varchar(20) NULL;
GO
UPDATE dbo.c14 SET a='abc' WHERE id=14;
GO
UPDATE dbo.c14 SET b='upd' WHERE id=12;
DELETE FROM dbo.c14 WHERE id IN (10,11);
INSERT INTO dbo.c14 (id,b) VALUES (201,'new');
GO
-- c15: type changed: varchar -> int
ALTER TABLE dbo.c15 ALTER COLUMN s int NULL;
GO
UPDATE dbo.c15 SET b='upd' WHERE id=12;
DELETE FROM dbo.c15 WHERE id IN (10,11);
INSERT INTO dbo.c15 (id,b) VALUES (201,'new');
GO
-- c16: length: varchar(20) -> varchar(max)
ALTER TABLE dbo.c16 ALTER COLUMN b varchar(max) NULL;
GO
UPDATE dbo.c16 SET b='upd' WHERE id=12;
DELETE FROM dbo.c16 WHERE id IN (10,11);
INSERT INTO dbo.c16 (id,b) VALUES (201,'new');
GO
-- c17: length: varchar(20) -> varchar(10)
ALTER TABLE dbo.c17 ALTER COLUMN b varchar(10) NULL;
GO
UPDATE dbo.c17 SET b='upd' WHERE id=12;
DELETE FROM dbo.c17 WHERE id IN (10,11);
INSERT INTO dbo.c17 (id,b) VALUES (201,'new');
GO
-- c18: decimal(10,2) -> decimal(14,4)
ALTER TABLE dbo.c18 ALTER COLUMN m decimal(14,4) NULL;
GO
UPDATE dbo.c18 SET m=1.2345 WHERE id=14;
GO
UPDATE dbo.c18 SET b='upd' WHERE id=12;
DELETE FROM dbo.c18 WHERE id IN (10,11);
INSERT INTO dbo.c18 (id,b) VALUES (201,'new');
GO
-- c19: date -> datetime2(3)
ALTER TABLE dbo.c19 ALTER COLUMN d datetime2(3) NULL;
GO
UPDATE dbo.c19 SET d='2026-06-01T10:11:12.345' WHERE id=14;
GO
UPDATE dbo.c19 SET b='upd' WHERE id=12;
DELETE FROM dbo.c19 WHERE id IN (10,11);
INSERT INTO dbo.c19 (id,b) VALUES (201,'new');
GO
-- c20: varchar -> nvarchar
ALTER TABLE dbo.c20 ALTER COLUMN b nvarchar(20) NULL;
GO
UPDATE dbo.c20 SET b=N'жы' WHERE id=14;
GO
UPDATE dbo.c20 SET b='upd' WHERE id=12;
DELETE FROM dbo.c20 WHERE id IN (10,11);
INSERT INTO dbo.c20 (id,b) VALUES (201,'new');
GO
-- c21: NULL -> NOT NULL
ALTER TABLE dbo.c21 ALTER COLUMN a int NOT NULL;
GO
ALTER TABLE dbo.c21 ADD CONSTRAINT df_c21 DEFAULT 0 FOR a;
GO
UPDATE dbo.c21 SET b='upd' WHERE id=12;
DELETE FROM dbo.c21 WHERE id IN (10,11);
INSERT INTO dbo.c21 (id,b) VALUES (201,'new');
GO
-- c22: collation changed
ALTER TABLE dbo.c22 ALTER COLUMN b varchar(20) COLLATE Cyrillic_General_CI_AS NULL;
GO
UPDATE dbo.c22 SET b='upd' WHERE id=12;
DELETE FROM dbo.c22 WHERE id IN (10,11);
INSERT INTO dbo.c22 (id,b) VALUES (201,'new');
GO
-- c23: ADD an IDENTITY column
ALTER TABLE dbo.c23 ADD x int IDENTITY(1,1) NOT NULL;
GO
UPDATE dbo.c23 SET b='upd' WHERE id=12;
DELETE FROM dbo.c23 WHERE id IN (10,11);
INSERT INTO dbo.c23 (id,b) VALUES (201,'new');
GO
-- c24: ADD, RENAME, DROP and widen at once
ALTER TABLE dbo.c24 ADD x int NULL;
ALTER TABLE dbo.c24 DROP COLUMN c;
ALTER TABLE dbo.c24 ALTER COLUMN a bigint NULL;
EXEC sp_rename 'dbo.c24.m','m2','COLUMN';
GO
UPDATE dbo.c24 SET b='upd' WHERE id=12;
DELETE FROM dbo.c24 WHERE id IN (10,11);
INSERT INTO dbo.c24 (id,b) VALUES (201,'new');
GO
-- c25: DROP, next version ADD again
ALTER TABLE dbo.c25 DROP COLUMN a;
GO
UPDATE dbo.c25 SET b='upd' WHERE id=12;
DELETE FROM dbo.c25 WHERE id IN (10,11);
INSERT INTO dbo.c25 (id,b) VALUES (201,'new');
GO
-- k01: PK moved to another column
ALTER TABLE dbo.k01 DROP CONSTRAINT pk_k01;
ALTER TABLE dbo.k01 ALTER COLUMN u int NOT NULL;
GO
ALTER TABLE dbo.k01 ADD CONSTRAINT pk_k01 PRIMARY KEY (u);
GO
UPDATE dbo.k01 SET b='upd' WHERE id=12;
DELETE FROM dbo.k01 WHERE id IN (10,11);
INSERT INTO dbo.k01 (id,u,b) VALUES (201,701,'new');
GO
-- k02: PK added to a table without one
ALTER TABLE dbo.k02 ADD CONSTRAINT pk_k02 PRIMARY KEY (id);
GO
UPDATE dbo.k02 SET b='upd' WHERE id=12;
DELETE FROM dbo.k02 WHERE id IN (10,11);
INSERT INTO dbo.k02 (id,b) VALUES (201,'new');
GO
-- k03: PK dropped
ALTER TABLE dbo.k03 DROP CONSTRAINT pk_k03;
GO
UPDATE dbo.k03 SET b='upd' WHERE id=12;
DELETE FROM dbo.k03 WHERE id IN (10,11);
INSERT INTO dbo.k03 (id,b) VALUES (201,'new');
GO
-- k04: PK (id) -> (id, u)
ALTER TABLE dbo.k04 DROP CONSTRAINT pk_k04;
ALTER TABLE dbo.k04 ALTER COLUMN u int NOT NULL;
GO
ALTER TABLE dbo.k04 ADD CONSTRAINT pk_k04 PRIMARY KEY (id,u);
GO
UPDATE dbo.k04 SET b='upd' WHERE id=12;
DELETE FROM dbo.k04 WHERE id IN (10,11);
INSERT INTO dbo.k04 (id,u,b) VALUES (201,701,'new');
GO
-- k05: PK column renamed
EXEC sp_rename 'dbo.k05.id','id2','COLUMN';
GO
UPDATE dbo.k05 SET b='upd' WHERE id2=12;
DELETE FROM dbo.k05 WHERE id2 IN (10,11);
INSERT INTO dbo.k05 (id2,b) VALUES (201,'new');
GO
-- k06: PK column int -> bigint
ALTER TABLE dbo.k06 DROP CONSTRAINT pk_k06;
ALTER TABLE dbo.k06 ALTER COLUMN id bigint NOT NULL;
GO
ALTER TABLE dbo.k06 ADD CONSTRAINT pk_k06 PRIMARY KEY (id);
GO
UPDATE dbo.k06 SET b='upd' WHERE id=12;
DELETE FROM dbo.k06 WHERE id IN (10,11);
INSERT INTO dbo.k06 (id,b) VALUES (201,'new');
GO
-- k07: PK column int -> varchar
ALTER TABLE dbo.k07 DROP CONSTRAINT pk_k07;
ALTER TABLE dbo.k07 ALTER COLUMN id varchar(12) NOT NULL;
GO
ALTER TABLE dbo.k07 ADD CONSTRAINT pk_k07 PRIMARY KEY (id);
GO
UPDATE dbo.k07 SET b='upd' WHERE id='12';
DELETE FROM dbo.k07 WHERE id IN ('10','11');
INSERT INTO dbo.k07 (id,b) VALUES ('201','new');
GO
-- k08: PK clustered -> nonclustered
ALTER TABLE dbo.k08 DROP CONSTRAINT pk_k08;
ALTER TABLE dbo.k08 ADD CONSTRAINT pk_k08 PRIMARY KEY NONCLUSTERED (id);
GO
UPDATE dbo.k08 SET b='upd' WHERE id=12;
DELETE FROM dbo.k08 WHERE id IN (10,11);
INSERT INTO dbo.k08 (id,b) VALUES (201,'new');
GO
-- k09: PK replaced by a UNIQUE constraint
ALTER TABLE dbo.k09 DROP CONSTRAINT pk_k09;
ALTER TABLE dbo.k09 ADD CONSTRAINT uq_k09 UNIQUE (id);
GO
UPDATE dbo.k09 SET b='upd' WHERE id=12;
DELETE FROM dbo.k09 WHERE id IN (10,11);
INSERT INTO dbo.k09 (id,b) VALUES (201,'new');
GO
-- k10: heap rebuilt (no key)
ALTER TABLE dbo.k10 REBUILD;
GO
UPDATE dbo.k10 SET b='upd' WHERE id=12;
DELETE FROM dbo.k10 WHERE id IN (10,11);
INSERT INTO dbo.k10 (id,b) VALUES (201,'new');
GO
-- k11: rowstore -> clustered columnstore
ALTER TABLE dbo.k11 DROP CONSTRAINT pk_k11;
CREATE CLUSTERED COLUMNSTORE INDEX cci_k11 ON dbo.k11;
GO
UPDATE dbo.k11 SET b='upd' WHERE id=12;
DELETE FROM dbo.k11 WHERE id IN (10,11);
INSERT INTO dbo.k11 (id,b) VALUES (201,'new');
GO
-- k12: key values changed (id + 1000)
UPDATE dbo.k12 SET id=id+1000 WHERE id BETWEEN 30 AND 39;
GO
UPDATE dbo.k12 SET b='upd' WHERE id=12;
DELETE FROM dbo.k12 WHERE id IN (10,11);
INSERT INTO dbo.k12 (id,b) VALUES (201,'new');
GO
-- r01: FOREIGN KEY added, then dropped
CREATE TABLE dbo.r01_p (id int NOT NULL CONSTRAINT pk_r01_p PRIMARY KEY);
INSERT INTO dbo.r01_p SELECT id FROM dbo.r01;
ALTER TABLE dbo.r01 ADD CONSTRAINT fk_r01 FOREIGN KEY (id) REFERENCES dbo.r01_p(id);
INSERT INTO dbo.r01_p VALUES (201),(202);
GO
UPDATE dbo.r01 SET b='upd' WHERE id=12;
DELETE FROM dbo.r01 WHERE id IN (10,11);
INSERT INTO dbo.r01 (id,b) VALUES (201,'new');
GO
-- r02: rows gone by ON DELETE CASCADE
DELETE FROM dbo.r02_p WHERE id BETWEEN 60 AND 69;
GO
UPDATE dbo.r02 SET b='upd' WHERE id=12;
DELETE FROM dbo.r02 WHERE id IN (10,11);
INSERT INTO dbo.r02 (id,b) VALUES (201,'new');
GO
-- r03: CHECK, DEFAULT, UNIQUE, index added
ALTER TABLE dbo.r03 ADD CONSTRAINT ck_r03 CHECK (id>0);
ALTER TABLE dbo.r03 ADD CONSTRAINT df_r03 DEFAULT 1 FOR a;
ALTER TABLE dbo.r03 ADD CONSTRAINT uq_r03 UNIQUE (id);
CREATE INDEX ix_r03 ON dbo.r03(b) INCLUDE (a);
GO
UPDATE dbo.r03 SET b='upd' WHERE id=12;
DELETE FROM dbo.r03 WHERE id IN (10,11);
INSERT INTO dbo.r03 (id,b) VALUES (201,'new');
GO
-- r04: DEFAULT constraint value changed
ALTER TABLE dbo.r04 DROP CONSTRAINT df_r04;
ALTER TABLE dbo.r04 ADD CONSTRAINT df_r04 DEFAULT 9 FOR a;
GO
UPDATE dbo.r04 SET b='upd' WHERE id=12;
DELETE FROM dbo.r04 WHERE id IN (10,11);
INSERT INTO dbo.r04 (id,b) VALUES (201,'new');
GO
-- t01: CREATE TABLE
CREATE TABLE dbo.t01 (id int NOT NULL CONSTRAINT pk_t01 PRIMARY KEY, b varchar(20) NULL, d date NULL);
GO
INSERT INTO dbo.t01 SELECT id,b,d FROM dbo.base;
GO
UPDATE dbo.t01 SET b='upd' WHERE id=12;
DELETE FROM dbo.t01 WHERE id IN (10,11);
INSERT INTO dbo.t01 (id,b) VALUES (201,'new');
GO
-- t02: DROP TABLE
DROP TABLE dbo.t02;
GO

GO
-- t03: DROP + CREATE, same structure
DROP TABLE dbo.t03;
GO
CREATE TABLE dbo.t03 (id int NOT NULL CONSTRAINT pk_t03 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t03 SELECT * FROM dbo.base WHERE id<=80;
GO
UPDATE dbo.t03 SET b='upd' WHERE id=12;
DELETE FROM dbo.t03 WHERE id IN (10,11);
INSERT INTO dbo.t03 (id,b) VALUES (201,'new');
GO
-- t04: DROP + CREATE, other structure
DROP TABLE dbo.t04;
GO
CREATE TABLE dbo.t04 (id int NOT NULL CONSTRAINT pk_t04 PRIMARY KEY, b varchar(20) NULL, d date NULL, other float NULL);
GO
INSERT INTO dbo.t04 SELECT id,b,d,id*0.5 FROM dbo.base WHERE id<=80;
GO
UPDATE dbo.t04 SET b='upd' WHERE id=12;
DELETE FROM dbo.t04 WHERE id IN (10,11);
INSERT INTO dbo.t04 (id,b) VALUES (201,'new');
GO
-- t05: RENAME table
EXEC sp_rename 'dbo.t05','t05_new';
GO
UPDATE dbo.t05_new SET b='upd' WHERE id=12;
DELETE FROM dbo.t05_new WHERE id IN (10,11);
INSERT INTO dbo.t05_new (id,b) VALUES (201,'new');
GO
-- t06: rebuild: copy, DROP, RENAME (SSMS)
CREATE TABLE dbo.t06_tmp (id int NOT NULL CONSTRAINT pk_t06_tmp PRIMARY KEY, x int NULL, a int NULL, b varchar(20) NULL, d date NULL);
GO
INSERT INTO dbo.t06_tmp SELECT id,NULL,a,b,d FROM dbo.t06;
DROP TABLE dbo.t06;
EXEC sp_rename 'dbo.t06_tmp','t06';
GO
UPDATE dbo.t06 SET b='upd' WHERE id=12;
DELETE FROM dbo.t06 WHERE id IN (10,11);
INSERT INTO dbo.t06 (id,b) VALUES (201,'new');
GO
-- t07: rotation: t -> t_old, a new t
EXEC sp_rename 'dbo.t07','t07_old';
EXEC sp_rename 'pk_t07','pk_t07_old';
GO
CREATE TABLE dbo.t07 (id int NOT NULL CONSTRAINT pk_t07 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
UPDATE dbo.t07 SET b='upd' WHERE id=12;
DELETE FROM dbo.t07 WHERE id IN (10,11);
INSERT INTO dbo.t07 (id,b) VALUES (201,'new');
GO
-- t08: two tables swap names
EXEC sp_rename 'dbo.t08','t08_x';
EXEC sp_rename 'dbo.t08_b','t08';
EXEC sp_rename 'dbo.t08_x','t08_b';
GO
UPDATE dbo.t08 SET b='upd' WHERE id=12;
DELETE FROM dbo.t08 WHERE id IN (10,11);
INSERT INTO dbo.t08 (id,b) VALUES (201,'new');
GO
-- t09: moved to another schema
ALTER SCHEMA s2 TRANSFER dbo.t09;
GO
UPDATE s2.t09 SET b='upd' WHERE id=12;
DELETE FROM s2.t09 WHERE id IN (10,11);
INSERT INTO s2.t09 (id,b) VALUES (201,'new');
GO
-- t10: TRUNCATE and load
TRUNCATE TABLE dbo.t10;
INSERT INTO dbo.t10 SELECT * FROM dbo.base WHERE id>=9 AND id<=50;
GO
UPDATE dbo.t10 SET b='upd' WHERE id=12;
DELETE FROM dbo.t10 WHERE id IN (10,11);
INSERT INTO dbo.t10 (id,b) VALUES (201,'new');
GO
-- t11: RENAME by case only
EXEC sp_rename 'dbo.t11','T11';
GO
UPDATE dbo.t11 SET b='upd' WHERE id=12;
DELETE FROM dbo.t11 WHERE id IN (10,11);
INSERT INTO dbo.t11 (id,b) VALUES (201,'new');
GO
-- t12: RENAME table and column, ADD column
EXEC sp_rename 'dbo.t12','t12_new';
EXEC sp_rename 'dbo.t12_new.a','a2','COLUMN';
ALTER TABLE dbo.t12_new ADD x int NULL;
GO
UPDATE dbo.t12_new SET b='upd' WHERE id=12;
DELETE FROM dbo.t12_new WHERE id IN (10,11);
INSERT INTO dbo.t12_new (id,b) VALUES (201,'new');
GO
-- t13: made temporal (system versioning)
ALTER TABLE dbo.t13 ADD vf datetime2 GENERATED ALWAYS AS ROW START HIDDEN NOT NULL CONSTRAINT df_vf DEFAULT '2020-01-01', vt datetime2 GENERATED ALWAYS AS ROW END HIDDEN NOT NULL CONSTRAINT df_vt DEFAULT '9999-12-31 23:59:59.9999999', PERIOD FOR SYSTEM_TIME (vf,vt);
GO
ALTER TABLE dbo.t13 SET (SYSTEM_VERSIONING=ON (HISTORY_TABLE=dbo.t13_hist));
GO
UPDATE dbo.t13 SET b='upd' WHERE id=12;
DELETE FROM dbo.t13 WHERE id IN (10,11);
INSERT INTO dbo.t13 (id,b) VALUES (201,'new');
GO
-- t14: put on a partition scheme
ALTER TABLE dbo.t14 DROP CONSTRAINT pk_t14;
ALTER TABLE dbo.t14 ADD CONSTRAINT pk_t14 PRIMARY KEY (id) ON ps(id);
GO
UPDATE dbo.t14 SET b='upd' WHERE id=12;
DELETE FROM dbo.t14 WHERE id IN (10,11);
INSERT INTO dbo.t14 (id,b) VALUES (201,'new');
GO
-- t15: partition SWITCHed OUT
ALTER TABLE dbo.t15 SWITCH PARTITION 1 TO dbo.t15_out;
GO
UPDATE dbo.t15 SET b='upd' WHERE id=12;
DELETE FROM dbo.t15 WHERE id IN (10,11);
INSERT INTO dbo.t15 (id,b) VALUES (201,'new');
GO
-- t16: DROP, next version CREATE again
DROP TABLE dbo.t16;
GO

GO
-- t17: compression PAGE, index rebuilt
ALTER TABLE dbo.t17 REBUILD WITH (DATA_COMPRESSION=PAGE);
GO
UPDATE dbo.t17 SET b='upd' WHERE id=12;
DELETE FROM dbo.t17 WHERE id IN (10,11);
INSERT INTO dbo.t17 (id,b) VALUES (201,'new');
GO
GO
CHECKPOINT;
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_changes TO DISK = N'$(DIR)/lc_log3.trn' WITH FORMAT,INIT,CHECKSUM,COMPRESSION;
GO
-- c01
UPDATE dbo.c01 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c01 WHERE id=20;
INSERT INTO dbo.c01 (id,b) VALUES (202,'new4');
GO
-- c02
UPDATE dbo.c02 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c02 WHERE id=20;
INSERT INTO dbo.c02 (id,b) VALUES (202,'new4');
GO
-- c03
UPDATE dbo.c03 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c03 WHERE id=20;
INSERT INTO dbo.c03 (id,b) VALUES (202,'new4');
GO
-- c04
UPDATE dbo.c04 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c04 WHERE id=20;
INSERT INTO dbo.c04 (id,b) VALUES (202,'new4');
GO
-- c05
UPDATE dbo.c05 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c05 WHERE id=20;
INSERT INTO dbo.c05 (id,b) VALUES (202,'new4');
GO
-- c06
UPDATE dbo.c06 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c06 WHERE id=20;
INSERT INTO dbo.c06 (id,b) VALUES (202,'new4');
GO
-- c07
UPDATE dbo.c07 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c07 WHERE id=20;
INSERT INTO dbo.c07 (id,b) VALUES (202,'new4');
GO
-- c08
UPDATE dbo.c08 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c08 WHERE id=20;
INSERT INTO dbo.c08 (id,b) VALUES (202,'new4');
GO
-- c09
UPDATE dbo.c09 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c09 WHERE id=20;
INSERT INTO dbo.c09 (id,b) VALUES (202,'new4');
GO
-- c10
UPDATE dbo.c10 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c10 WHERE id=20;
INSERT INTO dbo.c10 (id,b) VALUES (202,'new4');
GO
-- c11
UPDATE dbo.c11 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c11 WHERE id=20;
INSERT INTO dbo.c11 (id,b) VALUES (202,'new4');
GO
-- c12
UPDATE dbo.c12 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c12 WHERE id=20;
INSERT INTO dbo.c12 (id,b) VALUES (202,'new4');
GO
-- c13
UPDATE dbo.c13 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c13 WHERE id=20;
INSERT INTO dbo.c13 (id,b) VALUES (202,'new4');
GO
-- c14
UPDATE dbo.c14 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c14 WHERE id=20;
INSERT INTO dbo.c14 (id,b) VALUES (202,'new4');
GO
-- c15
UPDATE dbo.c15 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c15 WHERE id=20;
INSERT INTO dbo.c15 (id,b) VALUES (202,'new4');
GO
-- c16
UPDATE dbo.c16 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c16 WHERE id=20;
INSERT INTO dbo.c16 (id,b) VALUES (202,'new4');
GO
-- c17
UPDATE dbo.c17 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c17 WHERE id=20;
INSERT INTO dbo.c17 (id,b) VALUES (202,'new4');
GO
-- c18
UPDATE dbo.c18 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c18 WHERE id=20;
INSERT INTO dbo.c18 (id,b) VALUES (202,'new4');
GO
-- c19
UPDATE dbo.c19 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c19 WHERE id=20;
INSERT INTO dbo.c19 (id,b) VALUES (202,'new4');
GO
-- c20
UPDATE dbo.c20 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c20 WHERE id=20;
INSERT INTO dbo.c20 (id,b) VALUES (202,'new4');
GO
-- c21
UPDATE dbo.c21 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c21 WHERE id=20;
INSERT INTO dbo.c21 (id,b) VALUES (202,'new4');
GO
-- c22
UPDATE dbo.c22 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c22 WHERE id=20;
INSERT INTO dbo.c22 (id,b) VALUES (202,'new4');
GO
-- c23
UPDATE dbo.c23 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c23 WHERE id=20;
INSERT INTO dbo.c23 (id,b) VALUES (202,'new4');
GO
-- c24
UPDATE dbo.c24 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c24 WHERE id=20;
INSERT INTO dbo.c24 (id,b) VALUES (202,'new4');
GO
-- c25
ALTER TABLE dbo.c25 ADD a int NULL;
GO
UPDATE dbo.c25 SET a=4 WHERE id<60;
GO
UPDATE dbo.c25 SET b='upd4' WHERE id=13;
DELETE FROM dbo.c25 WHERE id=20;
INSERT INTO dbo.c25 (id,b) VALUES (202,'new4');
GO
-- k01
UPDATE dbo.k01 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k01 WHERE id=20;
INSERT INTO dbo.k01 (id,u,b) VALUES (202,702,'new4');
GO
-- k02
UPDATE dbo.k02 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k02 WHERE id=20;
INSERT INTO dbo.k02 (id,b) VALUES (202,'new4');
GO
-- k03
UPDATE dbo.k03 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k03 WHERE id=20;
INSERT INTO dbo.k03 (id,b) VALUES (202,'new4');
GO
-- k04
UPDATE dbo.k04 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k04 WHERE id=20;
INSERT INTO dbo.k04 (id,u,b) VALUES (202,702,'new4');
GO
-- k05
UPDATE dbo.k05 SET b='upd4' WHERE id2=13;
DELETE FROM dbo.k05 WHERE id2=20;
INSERT INTO dbo.k05 (id2,b) VALUES (202,'new4');
GO
-- k06
UPDATE dbo.k06 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k06 WHERE id=20;
INSERT INTO dbo.k06 (id,b) VALUES (202,'new4');
GO
-- k07
UPDATE dbo.k07 SET b='upd4' WHERE id='13';
DELETE FROM dbo.k07 WHERE id='20';
INSERT INTO dbo.k07 (id,b) VALUES ('202','new4');
GO
-- k08
UPDATE dbo.k08 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k08 WHERE id=20;
INSERT INTO dbo.k08 (id,b) VALUES (202,'new4');
GO
-- k09
UPDATE dbo.k09 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k09 WHERE id=20;
INSERT INTO dbo.k09 (id,b) VALUES (202,'new4');
GO
-- k10
UPDATE dbo.k10 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k10 WHERE id=20;
INSERT INTO dbo.k10 (id,b) VALUES (202,'new4');
GO
-- k11
UPDATE dbo.k11 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k11 WHERE id=20;
INSERT INTO dbo.k11 (id,b) VALUES (202,'new4');
GO
-- k12
UPDATE dbo.k12 SET b='upd4' WHERE id=13;
DELETE FROM dbo.k12 WHERE id=20;
INSERT INTO dbo.k12 (id,b) VALUES (202,'new4');
GO
-- r01
ALTER TABLE dbo.r01 DROP CONSTRAINT fk_r01;
GO
UPDATE dbo.r01 SET b='upd4' WHERE id=13;
DELETE FROM dbo.r01 WHERE id=20;
INSERT INTO dbo.r01 (id,b) VALUES (202,'new4');
GO
-- r02
UPDATE dbo.r02 SET b='upd4' WHERE id=13;
DELETE FROM dbo.r02 WHERE id=20;
INSERT INTO dbo.r02 (id,b) VALUES (202,'new4');
GO
-- r03
UPDATE dbo.r03 SET b='upd4' WHERE id=13;
DELETE FROM dbo.r03 WHERE id=20;
INSERT INTO dbo.r03 (id,b) VALUES (202,'new4');
GO
-- r04
UPDATE dbo.r04 SET b='upd4' WHERE id=13;
DELETE FROM dbo.r04 WHERE id=20;
INSERT INTO dbo.r04 (id,b) VALUES (202,'new4');
GO
-- t01
UPDATE dbo.t01 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t01 WHERE id=20;
INSERT INTO dbo.t01 (id,b) VALUES (202,'new4');
GO
-- t02

GO
-- t03
UPDATE dbo.t03 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t03 WHERE id=20;
INSERT INTO dbo.t03 (id,b) VALUES (202,'new4');
GO
-- t04
UPDATE dbo.t04 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t04 WHERE id=20;
INSERT INTO dbo.t04 (id,b) VALUES (202,'new4');
GO
-- t05
UPDATE dbo.t05_new SET b='upd4' WHERE id=13;
DELETE FROM dbo.t05_new WHERE id=20;
INSERT INTO dbo.t05_new (id,b) VALUES (202,'new4');
GO
-- t06
UPDATE dbo.t06 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t06 WHERE id=20;
INSERT INTO dbo.t06 (id,b) VALUES (202,'new4');
GO
-- t07
UPDATE dbo.t07 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t07 WHERE id=20;
INSERT INTO dbo.t07 (id,b) VALUES (202,'new4');
GO
-- t08
UPDATE dbo.t08 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t08 WHERE id=20;
INSERT INTO dbo.t08 (id,b) VALUES (202,'new4');
GO
-- t09
UPDATE s2.t09 SET b='upd4' WHERE id=13;
DELETE FROM s2.t09 WHERE id=20;
INSERT INTO s2.t09 (id,b) VALUES (202,'new4');
GO
-- t10
UPDATE dbo.t10 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t10 WHERE id=20;
INSERT INTO dbo.t10 (id,b) VALUES (202,'new4');
GO
-- t11
UPDATE dbo.t11 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t11 WHERE id=20;
INSERT INTO dbo.t11 (id,b) VALUES (202,'new4');
GO
-- t12
UPDATE dbo.t12_new SET b='upd4' WHERE id=13;
DELETE FROM dbo.t12_new WHERE id=20;
INSERT INTO dbo.t12_new (id,b) VALUES (202,'new4');
GO
-- t13
UPDATE dbo.t13 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t13 WHERE id=20;
INSERT INTO dbo.t13 (id,b) VALUES (202,'new4');
GO
-- t14
UPDATE dbo.t14 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t14 WHERE id=20;
INSERT INTO dbo.t14 (id,b) VALUES (202,'new4');
GO
-- t15
UPDATE dbo.t15 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t15 WHERE id=20;
INSERT INTO dbo.t15 (id,b) VALUES (202,'new4');
GO
-- t16
CREATE TABLE dbo.t16 (id int NOT NULL CONSTRAINT pk_t16 PRIMARY KEY, u int NULL, a int NULL, c int NULL, b varchar(20) NULL, s varchar(10) NULL, m decimal(10,2) NULL, d date NULL);
GO
INSERT INTO dbo.t16 SELECT * FROM dbo.base WHERE id<=30;
GO
-- t17
UPDATE dbo.t17 SET b='upd4' WHERE id=13;
DELETE FROM dbo.t17 WHERE id=20;
INSERT INTO dbo.t17 (id,b) VALUES (202,'new4');
GO
GO
CHECKPOINT;
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_changes TO DISK = N'$(DIR)/lc_log4.trn' WITH FORMAT,INIT,CHECKSUM,COMPRESSION;
GO
UPDATE dbo.c01 SET b='upd5' WHERE id=15;
UPDATE dbo.c02 SET b='upd5' WHERE id=15;
UPDATE dbo.c03 SET b='upd5' WHERE id=15;
UPDATE dbo.c04 SET b='upd5' WHERE id=15;
UPDATE dbo.c05 SET b='upd5' WHERE id=15;
UPDATE dbo.c06 SET b='upd5' WHERE id=15;
UPDATE dbo.c07 SET b='upd5' WHERE id=15;
UPDATE dbo.c08 SET b='upd5' WHERE id=15;
UPDATE dbo.c09 SET b='upd5' WHERE id=15;
UPDATE dbo.c10 SET b='upd5' WHERE id=15;
UPDATE dbo.c11 SET b='upd5' WHERE id=15;
UPDATE dbo.c12 SET b='upd5' WHERE id=15;
UPDATE dbo.c13 SET b='upd5' WHERE id=15;
UPDATE dbo.c14 SET b='upd5' WHERE id=15;
UPDATE dbo.c15 SET b='upd5' WHERE id=15;
UPDATE dbo.c16 SET b='upd5' WHERE id=15;
UPDATE dbo.c17 SET b='upd5' WHERE id=15;
UPDATE dbo.c18 SET b='upd5' WHERE id=15;
UPDATE dbo.c19 SET b='upd5' WHERE id=15;
UPDATE dbo.c20 SET b='upd5' WHERE id=15;
UPDATE dbo.c21 SET b='upd5' WHERE id=15;
UPDATE dbo.c22 SET b='upd5' WHERE id=15;
UPDATE dbo.c23 SET b='upd5' WHERE id=15;
UPDATE dbo.c24 SET b='upd5' WHERE id=15;
UPDATE dbo.c25 SET b='upd5' WHERE id=15;
UPDATE dbo.r01 SET b='upd5' WHERE id=15;
UPDATE dbo.r02 SET b='upd5' WHERE id=15;
UPDATE dbo.r03 SET b='upd5' WHERE id=15;
UPDATE dbo.r04 SET b='upd5' WHERE id=15;
GO
CHECKPOINT;
WAITFOR DELAY '00:00:02';
BACKUP DATABASE bak_lake_changes TO DISK = N'$(DIR)/lc_diff5.bak' WITH FORMAT,INIT,CHECKSUM,COMPRESSION,DIFFERENTIAL;
GO
