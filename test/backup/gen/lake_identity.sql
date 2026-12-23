-- Spec 089 PR 2b, review of #851: what an applier must not take for the same thing. A column dropped and added again
-- under its name and type (another column_id, both ALTERs metadata only: no row change to list), and a table dropped,
-- then back under its object id after a RESTORE of an earlier full. For the oracle lane and local development, compressed; committed
-- under test/data/backup/lake_identity, read by test/sql/ducklake/ducklake_apply_identity.test.
--   li_full1  t(id, v int NULL), d(id, v int NOT NULL), x (2 rows), keep (1 row), and on SQL Server 2025, whose type json is, j
--             (json documents with integers of 2^63 and more)
--   li_log1   x dropped; t.v dropped and added again (NULL), d.v dropped and added again (DEFAULT 99)
--   li_full2  li_full1 restored over the database (a new recovery fork: t, d and x as they were), a row added to keep
--   li_diff2  rows of x updated and inserted, a document of j changed (a differential: the fork's first log backup spans the fork point, not read)
-- A pause before each backup: versions are numbered by HEADERONLY's finish dates, to the second.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_lake_identity') IS NOT NULL DROP DATABASE bak_lake_identity;
GO
CREATE DATABASE bak_lake_identity;
GO
ALTER DATABASE bak_lake_identity SET RECOVERY FULL;
GO
USE bak_lake_identity;
GO
CREATE TABLE dbo.t (id int NOT NULL CONSTRAINT pk_t PRIMARY KEY, v int NULL);
CREATE TABLE dbo.d (id int NOT NULL CONSTRAINT pk_d PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.x (id int NOT NULL CONSTRAINT pk_x PRIMARY KEY, v int NULL);
CREATE TABLE dbo.keep (id int NOT NULL CONSTRAINT pk_keep PRIMARY KEY);
INSERT INTO dbo.t VALUES (1, 10), (2, 20), (3, 30);
INSERT INTO dbo.d VALUES (1, 10), (2, 20);
INSERT INTO dbo.x VALUES (1, 1), (2, 2);
INSERT INTO dbo.keep VALUES (1);
-- json documents holding integers DuckLake refuses as DuckDB tags them (a UINT64 of 2^63 or more), at several depths
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 17
	EXEC (N'CREATE TABLE dbo.j (id int NOT NULL CONSTRAINT pk_j PRIMARY KEY, doc json NULL);
INSERT INTO dbo.j VALUES (1, N''{"a":1,"b":[true,null,"x"]}''), (2, N''{"id":18446744073709551615,"in":{"deep":[0,9223372036854775808,-5]}}''),
	(3, N''[9223372036854775807]''), (4, NULL);
-- and ones no 64 bits hold, which DuckDB''s cast rounds; -2^63 itself, and digits in a string, which it does not
INSERT INTO dbo.j VALUES (5, N''{"id":18446744073709551616}''), (6, N''{"in":[1,{"n":-9223372036854775809}]}''),
	(7, N''[12345678901234567890123456789]''), (8, N''{"n":-9223372036854775808,"s":"18446744073709551616"}'');');
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_lake_identity TO DISK = '$(DIR)/li_full1.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'li_full1';
GO
DROP TABLE dbo.x;
ALTER TABLE dbo.t DROP COLUMN v;
ALTER TABLE dbo.d DROP COLUMN v;
GO
ALTER TABLE dbo.t ADD v int NULL;
ALTER TABLE dbo.d ADD v int NOT NULL CONSTRAINT df_d_v DEFAULT 99;
GO
WAITFOR DELAY '00:00:02';
BACKUP LOG bak_lake_identity TO DISK = '$(DIR)/li_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'li_log1';
GO
USE master;
GO
RESTORE DATABASE bak_lake_identity FROM DISK = '$(DIR)/li_full1.bak' WITH REPLACE, RECOVERY;
GO
USE bak_lake_identity;
GO
INSERT INTO dbo.keep VALUES (2);
GO
CHECKPOINT;
GO
WAITFOR DELAY '00:00:02';
BACKUP DATABASE bak_lake_identity TO DISK = '$(DIR)/li_full2.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'li_full2';
GO
UPDATE dbo.x SET v = 20 WHERE id = 2;
INSERT INTO dbo.x VALUES (3, 3);
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 17
	EXEC (N'UPDATE dbo.j SET doc = N''{"id":9223372036854775809}'' WHERE id = 1;');
GO
CHECKPOINT;
GO
WAITFOR DELAY '00:00:02';
BACKUP DATABASE bak_lake_identity TO DISK = '$(DIR)/li_diff2.bak' WITH FORMAT, INIT, DIFFERENTIAL, CHECKSUM, COMPRESSION, NAME = 'li_diff2';
GO
