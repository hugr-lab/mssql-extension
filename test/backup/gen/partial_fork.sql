-- Spec 101 E12: a database restored to an earlier point and changed again, so two recovery forks have the same LSNs:
--   pf_full       the whole database, every filegroup read-write
--   pf_early      FILEGROUP fg_early, read-only before the fork: the same file on both forks
--   pf_log        the log up to the restore's point
-- Restored from pf_full and pf_log twice, and the same statements run after each, their rows' values apart:
--   pf_old_a, _b      FILEGROUP fg_old, made read-only on the fork: the same ReadOnlyLSN, other rows
--   pf_partial_a, _b  the partial backup, both filegroups left out
--   pf_whole_b        the second fork's database, whole
-- Synthetic rows only (spec 085 T4). Not run by default; SQL Server 2022's committed under test/data/backup/partial_fork.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
CREATE DATABASE bak_fork ON PRIMARY (NAME = 'pf', FILENAME = '/var/opt/mssql/data/pf.mdf'),
	FILEGROUP fg_old (NAME = 'pf_old', FILENAME = '/var/opt/mssql/data/pf_old.ndf', SIZE = 2MB),
	FILEGROUP fg_early (NAME = 'pf_early', FILENAME = '/var/opt/mssql/data/pf_early.ndf', SIZE = 2MB)
	LOG ON (NAME = 'pf_log', FILENAME = '/var/opt/mssql/data/pf_log.ldf', SIZE = 8MB);
ALTER DATABASE bak_fork SET RECOVERY FULL;
GO
USE bak_fork;
CREATE TABLE dbo.t_new (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL);
CREATE TABLE dbo.t_old (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_old;
CREATE TABLE dbo.t_early (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_early;
INSERT INTO dbo.t_new SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 'new' FROM sys.all_objects;
INSERT INTO dbo.t_old SELECT id, 'old' FROM dbo.t_new;
INSERT INTO dbo.t_early SELECT id, 'early' FROM dbo.t_new;
GO
USE master;
BACKUP DATABASE bak_fork TO DISK = '$(DIR)/pf_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'pf_full';
UPDATE bak_fork.dbo.t_early SET v = 'early 2' WHERE id % 2 = 0;
GO
ALTER DATABASE bak_fork MODIFY FILEGROUP fg_early READ_ONLY;
GO
BACKUP DATABASE bak_fork FILEGROUP = 'fg_early' TO DISK = '$(DIR)/pf_early.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pf_early';
BACKUP LOG bak_fork TO DISK = '$(DIR)/pf_log.trn' WITH FORMAT, INIT, COMPRESSION, NORECOVERY, NAME = 'pf_log';
RESTORE DATABASE bak_fork FROM DISK = '$(DIR)/pf_full.bak' WITH NORECOVERY, REPLACE;
RESTORE LOG bak_fork FROM DISK = '$(DIR)/pf_log.trn' WITH RECOVERY;
GO
UPDATE bak_fork.dbo.t_old SET v = 'fork a' WHERE id % 3 = 0;
GO
ALTER DATABASE bak_fork MODIFY FILEGROUP fg_old READ_ONLY;
GO
BACKUP DATABASE bak_fork FILEGROUP = 'fg_old' TO DISK = '$(DIR)/pf_old_a.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pf_old_a';
BACKUP DATABASE bak_fork READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pf_partial_a.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pf_partial_a';
ALTER DATABASE bak_fork SET SINGLE_USER WITH ROLLBACK IMMEDIATE;
RESTORE DATABASE bak_fork FROM DISK = '$(DIR)/pf_full.bak' WITH NORECOVERY, REPLACE;
RESTORE LOG bak_fork FROM DISK = '$(DIR)/pf_log.trn' WITH RECOVERY;
ALTER DATABASE bak_fork SET MULTI_USER;
GO
UPDATE bak_fork.dbo.t_old SET v = 'fork b' WHERE id % 3 = 0;
GO
ALTER DATABASE bak_fork MODIFY FILEGROUP fg_old READ_ONLY;
GO
BACKUP DATABASE bak_fork FILEGROUP = 'fg_old' TO DISK = '$(DIR)/pf_old_b.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pf_old_b';
BACKUP DATABASE bak_fork READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pf_partial_b.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pf_partial_b';
BACKUP DATABASE bak_fork TO DISK = '$(DIR)/pf_whole_b.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pf_whole_b';
GO
