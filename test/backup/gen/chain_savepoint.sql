-- Spec 090 (C5, row counts): TRUNCATEs rolled back, whole by transactions of their own and to a savepoint by T, a
-- transaction open across a log backup. generate.sh runs this (the tables, the full, two transactions rolled back), then chain_savepoint_t.sql in the
-- background and chain_savepoint_l1.sql, chain_savepoint_l2.sql in order. Every table holds 100 rows in the full.
--   back, back2   TRUNCATEd in a transaction rolled back whole, a checkpoint writing the undone count, rows after it
--   save_ck       in T: TRUNCATEd after a savepoint, a checkpoint, rolled back to it, 10 rows
--   save          in T: the same with no checkpoint
--   kept          in T: TRUNCATEd and loaded, a checkpoint
--   twice         in T: TRUNCATEd and rolled back to a savepoint, then TRUNCATEd for good, a checkpoint
--   marks         one row a transaction, committed while T is open: the times compare_rows.sh's STOPAT_CHAIN reads
-- csp_log1 ends with T open; T commits in csp_log2, after the marks; csp_log3 adds rows. A sysrowsets count a checkpoint
-- wrote is T's own where T is undone at the time read, and must not be the table's.
-- The full is compressed (the fixture is committed); the log backups are not. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_chain_save') IS NOT NULL DROP DATABASE bak_chain_save;
GO
CREATE DATABASE bak_chain_save;
ALTER DATABASE bak_chain_save SET RECOVERY FULL;
GO
USE bak_chain_save;
GO
CREATE TABLE dbo.control (t_commit bit NOT NULL);
INSERT INTO dbo.control VALUES (0);
CREATE TABLE dbo.ready (t_ready bit NOT NULL);
INSERT INTO dbo.ready VALUES (0);
CREATE TABLE dbo.marks (n int NOT NULL PRIMARY KEY);
CREATE TABLE dbo.back (id int NOT NULL PRIMARY KEY, pad char(50) NOT NULL);
CREATE TABLE dbo.back2 (id int NOT NULL PRIMARY KEY, pad char(50) NOT NULL);
CREATE TABLE dbo.save_ck (id int NOT NULL PRIMARY KEY, pad char(50) NOT NULL);
CREATE TABLE dbo.[save] (id int NOT NULL PRIMARY KEY, pad char(50) NOT NULL);
CREATE TABLE dbo.kept (id int NOT NULL PRIMARY KEY, pad char(50) NOT NULL);
CREATE TABLE dbo.twice (id int NOT NULL PRIMARY KEY, pad char(50) NOT NULL);
GO
-- k rows from id a + 1 on.
CREATE PROCEDURE dbo.add_rows @t sysname, @a int, @k int AS
BEGIN
	DECLARE @s nvarchar(500) = N'INSERT INTO dbo.' + QUOTENAME(@t)
		+ N' SELECT TOP (@k) @a + ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), ''x'' FROM sys.all_objects';
	EXEC sp_executesql @s, N'@a int, @k int', @a, @k;
END;
GO
EXEC dbo.add_rows 'back', 0, 100;
EXEC dbo.add_rows 'back2', 0, 100;
EXEC dbo.add_rows 'save_ck', 0, 100;
EXEC dbo.add_rows 'save', 0, 100;
EXEC dbo.add_rows 'kept', 0, 100;
EXEC dbo.add_rows 'twice', 0, 100;
GO
USE master;
GO
BACKUP DATABASE bak_chain_save TO DISK = '$(DIR)/csp_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'csp_full';
GO
-- The full's own second ends before any time compared: a finish has no fraction, so a STOPAT in it may be before it.
WAITFOR DELAY '00:00:01.100';
GO
USE bak_chain_save;
GO
BEGIN TRANSACTION;
TRUNCATE TABLE dbo.back;
EXEC dbo.add_rows 'back', 500, 7;
CHECKPOINT;
ROLLBACK;
EXEC dbo.add_rows 'back', 600, 3;
CHECKPOINT;
BEGIN TRANSACTION;
TRUNCATE TABLE dbo.back2;
EXEC dbo.add_rows 'back2', 500, 7;
CHECKPOINT;
ROLLBACK;
EXEC dbo.add_rows 'back2', 600, 4;
GO
