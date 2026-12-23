-- Spec 090 (row counts): rows an INSERT ... SELECT logs one by one and counts in a LOP_HOBT_DELTA too. An INSERT ...
-- SELECT that fills new pages (minimal logging's code path, though the recovery model is FULL) logs an INSERT_ROWS a
-- row, those after its first page with bit 0x80 of byte 60 set, and at its end a HOBT_DELTA of as many rows: they are
-- counted by it alone. generate.sh runs this (the tables, the full, the cases with a checkpoint), then
-- bulk_rows_t.sql in the background and bulk_rows_l1.sql, bulk_rows_l2.sql in order. Each table is loaded from src's
-- 1,000 rows:
--   ckpt_committed, ckpt_rolled_back   a checkpoint between the load and its transaction's end
--   open_ckpt      T's, open across br_log1 and committed in br_log2, a checkpoint after the load
--   open_plain     T's, no checkpoint after it
--   committed, has_rows (a row in it before), heap, deleted (rows deleted after the load)
--   by_row, by_page  committed, ROW- and PAGE-compressed; by_page_rolled_back
--   fwd_rolled_back, fwd_savepoint, fwd_deleted   200 rows of a heap, half of them forwarded before the full: deleted
--                  and rolled back, whole and to a savepoint; deleted and committed. fwd_made: forwarded, rolled back
--   rolled_back, savepoint (rolled back to one, then two rows), failed (the statement fails at its last row, its
--                  transaction commits a row)
-- Version 2 (the full, then br_log1) ends with T open. The full is compressed, the log backups too (the fixture is
-- committed). Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_bulk_rows') IS NOT NULL DROP DATABASE bak_bulk_rows;
GO
CREATE DATABASE bak_bulk_rows;
ALTER DATABASE bak_bulk_rows SET RECOVERY FULL;
GO
USE bak_bulk_rows;
GO
CREATE TABLE dbo.control (t_commit bit NOT NULL);
INSERT INTO dbo.control VALUES (0);
CREATE TABLE dbo.ready (t_ready bit NOT NULL);
INSERT INTO dbo.ready VALUES (0);
CREATE TABLE dbo.src (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.src SELECT TOP (1000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1 FROM sys.all_columns;
CREATE TABLE dbo.ckpt_committed (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.ckpt_rolled_back (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.open_ckpt (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.open_plain (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.committed (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.has_rows (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.has_rows VALUES (-1, 0);
CREATE TABLE dbo.heap (id bigint NOT NULL, v int NOT NULL);
CREATE TABLE dbo.deleted (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.rolled_back (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.savepoint (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.failed (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.by_row (id bigint NOT NULL PRIMARY KEY, v int NOT NULL) WITH (DATA_COMPRESSION = ROW);
CREATE TABLE dbo.by_page (id bigint NOT NULL PRIMARY KEY, v int NOT NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.by_page_rolled_back (id bigint NOT NULL PRIMARY KEY, v int NOT NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.fwd_rolled_back (id int NOT NULL, s varchar(900) NOT NULL);
CREATE TABLE dbo.fwd_savepoint (id int NOT NULL, s varchar(900) NOT NULL);
CREATE TABLE dbo.fwd_deleted (id int NOT NULL, s varchar(900) NOT NULL);
CREATE TABLE dbo.fwd_made (id int NOT NULL, s varchar(900) NOT NULL);
INSERT INTO dbo.fwd_rolled_back SELECT id, 'a' FROM dbo.src WHERE id <= 200;
INSERT INTO dbo.fwd_savepoint SELECT id, 'a' FROM dbo.src WHERE id <= 200;
INSERT INTO dbo.fwd_deleted SELECT id, 'a' FROM dbo.src WHERE id <= 200;
INSERT INTO dbo.fwd_made SELECT id, 'a' FROM dbo.src WHERE id <= 200;
UPDATE dbo.fwd_rolled_back SET s = REPLICATE('b', 800) WHERE id % 2 = 0;
UPDATE dbo.fwd_savepoint SET s = REPLICATE('b', 800) WHERE id % 2 = 0;
UPDATE dbo.fwd_deleted SET s = REPLICATE('b', 800) WHERE id % 2 = 0;
GO
CHECKPOINT;
GO
USE master;
GO
BACKUP DATABASE bak_bulk_rows TO DISK = '$(DIR)/br_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'br_full';
GO
-- No automatic checkpoint until br_log2 (bulk_rows_l2.sql turns it back on): its counts would hide how the rows are
-- counted from their records.
DBCC TRACEON (3505, -1) WITH NO_INFOMSGS;
GO
USE bak_bulk_rows;
GO
BEGIN TRANSACTION;
INSERT INTO dbo.ckpt_committed SELECT id, v FROM dbo.src;
CHECKPOINT;
COMMIT;
BEGIN TRANSACTION;
INSERT INTO dbo.ckpt_rolled_back SELECT id, v FROM dbo.src;
CHECKPOINT;
ROLLBACK;
GO
