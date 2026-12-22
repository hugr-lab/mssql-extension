-- Spec 085 D11: tables a RESTORE leaves as the backup's copy has them, though the tail changes them -- they read stale or
-- dirty until 2026-12-22 --, beside ones it does not. Held as ddl_window's backup is (generate.sh): inside the last data
-- pass undo_window_delete.sql's deletes are committed and the server unlinks the pages they emptied, `truncated` is
-- truncated, and undo_window_open.sql's transaction starts its rollback, still under way at LastLSN:
--   small_heap, small_tree  changed last by that transaction, so undone first: changes and undos all in the tail
--                    (their pages copied before or between them: what the status says is the copy's)
--   big              undone over the rest of the backup (UNDO_ROWS rows): dirty where the copy holds what is not undone
--   emptied          its rows deleted before the backup by a transaction committed inside the pass; then its emptied
--                    pages leave the index and their extents the table (system transactions ShrinkD): consistent
--   truncated        a TRUNCATE inside the pass: stale
--   static, filler   not changed; changed in the first pass, so the last one copies it again
-- Signals between the sessions are in uw_control, which is not backed up. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_undo_window') IS NOT NULL DROP DATABASE bak_undo_window;
IF DB_ID('uw_control') IS NOT NULL DROP DATABASE uw_control;
GO
CREATE DATABASE uw_control;
GO
CREATE TABLE uw_control.dbo.phase (n int NOT NULL, undone decimal(25, 0) NULL);	-- undone: the log's end after the rollback
INSERT INTO uw_control.dbo.phase VALUES (0, NULL);
CREATE TABLE uw_control.dbo.opened (who varchar(10) NOT NULL PRIMARY KEY, n int NOT NULL);
INSERT INTO uw_control.dbo.opened VALUES ('open', 0), ('delete', 0);
GO
CREATE DATABASE bak_undo_window;
ALTER DATABASE bak_undo_window SET RECOVERY SIMPLE;
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 13
	ALTER DATABASE bak_undo_window SET QUERY_STORE = OFF;
GO
USE bak_undo_window;
GO
CREATE TABLE dbo.big (id int PRIMARY KEY, v int NOT NULL, pad char(20) NOT NULL);
CREATE TABLE dbo.small_heap (id int NOT NULL, v int NOT NULL, pad varchar(400) NOT NULL);
CREATE TABLE dbo.small_tree (id int PRIMARY KEY, v int NOT NULL, pad varchar(400) NOT NULL);
CREATE TABLE dbo.emptied (id int PRIMARY KEY, v int NOT NULL, pad char(400) NOT NULL);
CREATE TABLE dbo.truncated (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.static (id int PRIMARY KEY, v int NOT NULL);
WITH n AS (SELECT TOP ($(UNDO_ROWS)) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
	FROM sys.all_columns a CROSS JOIN sys.all_columns b)
INSERT INTO dbo.big WITH (TABLOCK) (id, v, pad) SELECT i, 0, 'big' FROM n;
INSERT INTO dbo.small_heap SELECT id, 0, 'h' FROM dbo.big WHERE id <= 1000;
INSERT INTO dbo.small_tree SELECT id, 0, 't' FROM dbo.big WHERE id <= 1000;
INSERT INTO dbo.emptied SELECT id, 0, 'e' FROM dbo.big WHERE id <= 2000;
INSERT INTO dbo.truncated SELECT id, 0 FROM dbo.big WHERE id <= 100;
INSERT INTO dbo.static SELECT id, 0 FROM dbo.big WHERE id <= 100;
GO
-- Last, so its extents are the file's highest: 512 KiB, which the last pass copies again.
CREATE TABLE dbo.filler (id int PRIMARY KEY, n int NOT NULL, b varbinary(4000) NOT NULL);
WITH n AS (SELECT TOP (128) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.filler (id, n, b) SELECT i, 0, CRYPT_GEN_RANDOM(4000) FROM n;
GO
CHECKPOINT;
GO
