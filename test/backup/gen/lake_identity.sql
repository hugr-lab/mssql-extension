-- Spec 089 PR 2b, review of #851: what an applier must not take for the same thing. A column dropped and added again
-- under its name and type (another column_id, both ALTERs metadata only: no row change to list), and a table dropped,
-- then back under its object id after a RESTORE of an earlier full. For local development only, compressed; committed
-- under test/data/backup/lake_identity, read by test/sql/ducklake/ducklake_apply_identity.test.
--   li_full1  t(id, v int NULL), d(id, v int NOT NULL), x (2 rows), keep (1 row)
--   li_log1   x dropped; t.v dropped and added again (NULL), d.v dropped and added again (DEFAULT 99)
--   li_full2  li_full1 restored over the database (a new recovery fork: t, d and x as they were), a row added to keep
--   li_diff2  rows of x updated and inserted (a differential: the fork's first log backup spans the fork point, not read)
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
GO
CHECKPOINT;
GO
WAITFOR DELAY '00:00:02';
BACKUP DATABASE bak_lake_identity TO DISK = '$(DIR)/li_diff2.bak' WITH FORMAT, INIT, DIFFERENTIAL, CHECKSUM, COMPRESSION, NAME = 'li_diff2';
GO
