-- Spec 101 part 4: a striped set's log tail, committed under test/data/backup/stripe_tail (made by its generate.sh),
-- so the SQL tests read a tail its families split with no server. generate.sh runs this (the tables, a full the log
-- chain starts at), then stripe_tail_open.sql in the background -- inserts and updates in one transaction, held open --
-- then stripe_tail_backup.sql while it waits (committed changes, then the striped backups), then lets it roll back.
-- A small log of small VLFs, so the tail -- from the open transaction's first record, about 1 MB -- runs across
-- several VLFs and every family holds units of each (the log is cut in 64 KB units, dealt to the families in turn
-- from the first in each VLF: E2). What the backups hold, recovered:
--   wide     100 rows; the open transaction's 400 inserts and 40 updates undone; 120 rows inserted and 10 deleted
--            by transactions committed inside the tail, redone: 210 rows
--   static   never changed after the first full
-- Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_stripe_tail') IS NOT NULL DROP DATABASE bak_stripe_tail;
GO
CREATE DATABASE bak_stripe_tail ON PRIMARY (NAME = bak_stripe_tail, FILENAME = '/var/opt/mssql/data/bak_stripe_tail.mdf')
	LOG ON (NAME = bak_stripe_tail_log, FILENAME = '/var/opt/mssql/data/bak_stripe_tail_log.ldf', SIZE = 2MB,
	FILEGROWTH = 1MB);
ALTER DATABASE bak_stripe_tail SET RECOVERY FULL;
GO
USE bak_stripe_tail;
GO
CREATE TABLE dbo.control (backups_done bit NOT NULL);
INSERT INTO dbo.control VALUES (0);
-- char(2000): two rows a log block's worth of a page, so a few hundred rows make a tail of many 64 KB units.
CREATE TABLE dbo.wide (id int PRIMARY KEY, n int NOT NULL, pad char(2000) NOT NULL);
CREATE TABLE dbo.static (id int PRIMARY KEY, v int NOT NULL);
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.wide (id, n, pad) SELECT i, i, CONCAT('base ', i) FROM n;
WITH n AS (SELECT TOP (100) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.static (id, v) SELECT i, i FROM n;
GO
BACKUP DATABASE bak_stripe_tail TO DISK = '$(DIR)/stripe_tail_base.bak' WITH FORMAT, INIT, NAME = 'stripe_tail_base';
GO
