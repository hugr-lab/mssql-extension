-- Spec 101 E11: backups that leave data files out -- partial (READ_WRITE_FILEGROUPS), filegroup and file ones, their
-- differentials and a log backup -- of a database of three filegroups (PRIMARY; fg_rw, two files; fg_ro, read-only).
-- What they hold:
--   pa_full          the whole database; the tables of the next five are as here
--   pa_fg_ro         FILEGROUP fg_ro alone
--   pa_partial_ro    a partial backup that names the read-only filegroup too: every file
--   pa_partial       PRIMARY and fg_rw
--   pa_primary       PRIMARY alone, copy-only
--   pa_files         the primary file and one of fg_rw's two, copy-only
-- then partial_changes.sql's:
--   pa_partial_diff  the partial differential over pa_partial; pa_full_2 (copy-only) the same state whole
--   pa_fg_rw, pa_fg_rw_diff  fg_rw and its differential, changes between them; pa_file_rw2 one of its files, copy-only
--   pa_log           every change since pa_full; pa_full_3 (copy-only) the state at its end, whole
-- and pa_open_primary, pa_open_partial: copy-only, taken while partial_open.sql's transaction is open on tables of
-- both filegroups (a tail that changes files the first leaves out).
-- and of a second database, bak_partial_moved, whose partition 1 is in the first and rebuilt before its filegroup is made
-- read-only and left out of the second:
--   pa_moved_1, pa_moved_2   partial backups
-- and of a third, bak_partial_crossed, rows of whose table change partition both ways, then the first one's filegroup is
-- made read-only:
--   pa_cross_1       a partial backup before that, every file in it
--   pa_cross_2       one after it, without that filegroup
--   pa_cross_3       a full, two rows changed since
-- and of a fourth, bak_partial_merged, columnstores with rowgroups a REORGANIZE replaced, over a filegroup of two files:
--   pa_merged        the primary file and the second of the two, copy-only
-- Synthetic rows only (spec 085 T4). Written for every version (no GENERATE_SERIES).
SET NOCOUNT ON;
GO
IF DB_ID('bak_partial') IS NOT NULL DROP DATABASE bak_partial;
GO
CREATE DATABASE bak_partial ON PRIMARY (NAME = 'pa', FILENAME = '/var/opt/mssql/data/bak_partial.mdf'),
	FILEGROUP fg_rw (NAME = 'pa_rw1', FILENAME = '/var/opt/mssql/data/bak_partial_rw1.ndf', SIZE = 2MB),
		(NAME = 'pa_rw2', FILENAME = '/var/opt/mssql/data/bak_partial_rw2.ndf', SIZE = 2MB),
	FILEGROUP fg_ro (NAME = 'pa_ro', FILENAME = '/var/opt/mssql/data/bak_partial_ro.ndf', SIZE = 2MB)
	LOG ON (NAME = 'pa_log', FILENAME = '/var/opt/mssql/data/bak_partial_log.ldf');
ALTER DATABASE bak_partial SET RECOVERY FULL;
GO
USE bak_partial;
GO
CREATE TABLE dbo.n (i int NOT NULL PRIMARY KEY);
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
	FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.n SELECT i FROM n;
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (1000, 2000);
CREATE PARTITION SCHEME ps AS PARTITION pf TO (fg_ro, fg_rw, [PRIMARY]);
GO
CREATE TABLE dbo.t_primary (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON [PRIMARY];
CREATE TABLE dbo.t_rw (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_rw;
CREATE TABLE dbo.t_ro (id int NOT NULL, v varchar(100) NOT NULL) ON fg_ro;
-- Its rows in fg_rw, its values off row in fg_ro.
CREATE TABLE dbo.t_lob_ro (id int NOT NULL PRIMARY KEY, n int NOT NULL, v varchar(max) NOT NULL) ON fg_rw TEXTIMAGE_ON fg_ro;
-- An index in fg_ro, which no scan reads.
CREATE TABLE dbo.t_ix_ro (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_rw;
CREATE INDEX ix ON dbo.t_ix_ro (v) ON fg_ro;
-- Partition 1 in fg_ro, 2 in fg_rw, 3 in PRIMARY.
CREATE TABLE dbo.t_part (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON ps (id);
-- Never a page: empty, wherever it is.
CREATE TABLE dbo.t_empty_ro (id int NOT NULL, v varchar(100) NOT NULL) ON fg_ro;
CREATE TABLE dbo.cs_rw (id int NOT NULL, v varchar(100) NOT NULL) ON fg_rw;
CREATE TABLE dbo.cs_ro (id int NOT NULL, v varchar(100) NOT NULL) ON fg_ro;
CREATE TABLE dbo.cs_part (id int NOT NULL, v varchar(100) NOT NULL) ON ps (id);
GO
INSERT INTO dbo.t_primary SELECT i, CONCAT('primary ', i) FROM dbo.n;
INSERT INTO dbo.t_rw SELECT i, CONCAT('rw ', i) FROM dbo.n;
INSERT INTO dbo.t_ro SELECT i, CONCAT('ro ', i) FROM dbo.n;
INSERT INTO dbo.t_lob_ro SELECT i, 0, CASE WHEN i % 2 = 0 THEN REPLICATE(CAST('L' AS varchar(max)), 9000 + i) ELSE 'short' END
	FROM dbo.n WHERE i <= 20;
INSERT INTO dbo.t_ix_ro SELECT i, CONCAT('ix ', i) FROM dbo.n;
INSERT INTO dbo.t_part SELECT i, CONCAT('part ', i) FROM dbo.n;
INSERT INTO dbo.cs_rw SELECT i, CONCAT('cs ', i) FROM dbo.n;
INSERT INTO dbo.cs_ro SELECT i, CONCAT('cs ', i) FROM dbo.n;
INSERT INTO dbo.cs_part SELECT i, CONCAT('cs ', i) FROM dbo.n;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_rw ON fg_rw;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_ro ON fg_ro;
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_part ON ps (id);
-- opened: partial_open.sql has made its changes; told: its backups are done.
CREATE TABLE dbo.opened (i int NOT NULL);
CREATE TABLE dbo.told (i int NOT NULL);
GO
USE master;
GO
ALTER DATABASE bak_partial MODIFY FILEGROUP fg_ro READ_ONLY;
GO
BACKUP DATABASE bak_partial TO DISK = '$(DIR)/pa_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_full';
BACKUP DATABASE bak_partial FILEGROUP = 'fg_ro' TO DISK = '$(DIR)/pa_fg_ro.bak'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_fg_ro';
BACKUP DATABASE bak_partial READ_WRITE_FILEGROUPS, FILEGROUP = 'fg_ro' TO DISK = '$(DIR)/pa_partial_ro.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_partial_ro';
BACKUP DATABASE bak_partial READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pa_partial.bak'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_partial';
BACKUP DATABASE bak_partial FILEGROUP = 'PRIMARY' TO DISK = '$(DIR)/pa_primary.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_primary';
BACKUP DATABASE bak_partial FILE = 'pa', FILE = 'pa_rw1' TO DISK = '$(DIR)/pa_files.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_files';
GO
IF DB_ID('bak_partial_moved') IS NOT NULL DROP DATABASE bak_partial_moved;
GO
CREATE DATABASE bak_partial_moved ON PRIMARY (NAME = 'pm', FILENAME = '/var/opt/mssql/data/bak_partial_moved.mdf'),
	FILEGROUP fg_old (NAME = 'pm_old', FILENAME = '/var/opt/mssql/data/bak_partial_moved_old.ndf', SIZE = 2MB)
	LOG ON (NAME = 'pm_log', FILENAME = '/var/opt/mssql/data/bak_partial_moved_log.ldf');
ALTER DATABASE bak_partial_moved SET RECOVERY SIMPLE;
GO
USE bak_partial_moved;
GO
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (1000);
CREATE PARTITION SCHEME ps AS PARTITION pf TO (fg_old, [PRIMARY]);
CREATE TABLE dbo.t_moved (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON ps (id);
INSERT INTO dbo.t_moved SELECT i, CONCAT('moved ', i) FROM bak_partial.dbo.n;
-- its second partition is merged into the first, in the filegroup then left out
CREATE PARTITION FUNCTION pf_merged (int) AS RANGE RIGHT FOR VALUES (1000, 2000);
CREATE PARTITION SCHEME ps_merged AS PARTITION pf_merged TO (fg_old, [PRIMARY], [PRIMARY]);
CREATE TABLE dbo.t_merged (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON ps_merged (id);
INSERT INTO dbo.t_merged SELECT i, CONCAT('merged ', i) FROM bak_partial.dbo.n;
GO
USE master;
BACKUP DATABASE bak_partial_moved READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pa_moved_1.bak'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_moved_1';
GO
ALTER TABLE bak_partial_moved.dbo.t_moved REBUILD PARTITION = 1;
UPDATE bak_partial_moved.dbo.t_moved SET v = 'changed' WHERE id IN (1001, 1002);
GO
USE bak_partial_moved;
ALTER PARTITION FUNCTION pf_merged() MERGE RANGE (1000);
UPDATE dbo.t_merged SET v = 'changed' WHERE id IN (2001, 2002);
GO
USE master;
GO
ALTER DATABASE bak_partial_moved MODIFY FILEGROUP fg_old READ_ONLY;
GO
BACKUP DATABASE bak_partial_moved READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pa_moved_2.bak'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_moved_2';
GO
IF DB_ID('bak_partial_crossed') IS NOT NULL DROP DATABASE bak_partial_crossed;
GO
CREATE DATABASE bak_partial_crossed ON PRIMARY (NAME = 'pc', FILENAME = '/var/opt/mssql/data/bak_partial_crossed.mdf'),
	FILEGROUP fg_old (NAME = 'pc_old', FILENAME = '/var/opt/mssql/data/bak_partial_crossed_old.ndf', SIZE = 2MB)
	LOG ON (NAME = 'pc_log', FILENAME = '/var/opt/mssql/data/bak_partial_crossed_log.ldf');
ALTER DATABASE bak_partial_crossed SET RECOVERY SIMPLE;
GO
USE bak_partial_crossed;
GO
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (1);
CREATE PARTITION SCHEME ps AS PARTITION pf TO (fg_old, [PRIMARY]);
-- Its key does not hold the partitioning column, so a row that changes partition is the same row.
CREATE TABLE dbo.t_cross (id int NOT NULL, part int NOT NULL, v varchar(100) NOT NULL,
	CONSTRAINT pk_cross PRIMARY KEY NONCLUSTERED (id) ON [PRIMARY]) ON ps (part);
CREATE CLUSTERED INDEX ci ON dbo.t_cross (id) ON ps (part);
INSERT INTO dbo.t_cross SELECT i, i % 2, CONCAT('cross ', i) FROM bak_partial.dbo.n WHERE i <= 200;
CREATE TABLE dbo.t_whole (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON [PRIMARY];
INSERT INTO dbo.t_whole SELECT i, CONCAT('whole ', i) FROM bak_partial.dbo.n WHERE i <= 200;
GO
USE master;
BACKUP DATABASE bak_partial_crossed READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pa_cross_1.bak'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_cross_1';
GO
-- 1 to 5 (odd: partition 2) into partition 1, 2 and 4 into partition 2.
UPDATE bak_partial_crossed.dbo.t_cross SET part = 1 - part WHERE id <= 5;
GO
ALTER DATABASE bak_partial_crossed MODIFY FILEGROUP fg_old READ_ONLY;
GO
BACKUP DATABASE bak_partial_crossed READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pa_cross_2.bak'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_cross_2';
GO
UPDATE bak_partial_crossed.dbo.t_cross SET v = 'later' WHERE id IN (101, 103);
GO
BACKUP DATABASE bak_partial_crossed TO DISK = '$(DIR)/pa_cross_3.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_cross_3';
GO
-- pa_merged: clustered columnstores whose rowgroups a REORGANIZE merged, the replaced ones still there with 400 tuples in
-- the delete bitmap beside 7 of the live one (4,593 rows a table), over two files of a filegroup, one of them in the
-- backup (spec 090 row counts, the review of #922). A table takes its extents from both in turn: on 2025 cs_4's rowset
-- begins in the file left out, so recovery does not cover it, and its bitmap lies in the one the backup holds (on 2017
-- and 2022, too, some table's did).
IF DB_ID('bak_partial_merged') IS NOT NULL DROP DATABASE bak_partial_merged;
GO
CREATE DATABASE bak_partial_merged ON PRIMARY (NAME = 'pg', FILENAME = '/var/opt/mssql/data/bak_partial_merged.mdf'),
	FILEGROUP fg (NAME = 'pg_1', FILENAME = '/var/opt/mssql/data/bak_partial_merged_1.ndf', SIZE = 2MB),
	(NAME = 'pg_2', FILENAME = '/var/opt/mssql/data/bak_partial_merged_2.ndf', SIZE = 2MB)
	LOG ON (NAME = 'pg_log', FILENAME = '/var/opt/mssql/data/bak_partial_merged_log.ldf');
ALTER DATABASE bak_partial_merged SET RECOVERY FULL;
GO
USE bak_partial_merged;
GO
DECLARE @i int = 1, @s nvarchar(max);
WHILE @i <= 5
BEGIN
	SET @s = N'CREATE TABLE dbo.t (id int NOT NULL, v int NOT NULL, INDEX c CLUSTERED COLUMNSTORE) ON fg;
		INSERT INTO dbo.t SELECT i, i % 7 FROM bak_partial.dbo.n WHERE i <= 2000;
		ALTER INDEX c ON dbo.t REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
		INSERT INTO dbo.t SELECT 10000 + i, i % 7 FROM bak_partial.dbo.n;
		ALTER INDEX c ON dbo.t REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
		DELETE FROM dbo.t WHERE id <= 400;
		ALTER INDEX c ON dbo.t REORGANIZE;
		DELETE FROM dbo.t WHERE id BETWEEN 10001 AND 10007;';
	SET @s = REPLACE(@s, N'dbo.t ', CONCAT(N'dbo.cs_', @i, N' '));
	EXEC (@s);
	SET @i += 1;
END;
CHECKPOINT;
GO
USE master;
BACKUP DATABASE bak_partial_merged FILE = 'pg', FILE = 'pg_2' TO DISK = '$(DIR)/pa_merged.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_merged';
GO
