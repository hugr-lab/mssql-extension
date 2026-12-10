-- Spec 090 PR 2: run while generate.sh holds ddl_window's backup inside its last data pass: DDL of each kind
-- committed, a set rolled back. Each change is in the tail, after the catalog pages' copies.
SET NOCOUNT ON;
SET XACT_ABORT ON;
-- A lock the open transaction holds would wait past the backup (it ends only after it): failed after a minute.
SET LOCK_TIMEOUT 60000;
GO
USE bak_ddl_window;
GO
EXEC sp_rename 'dbo.renamed', 'renamed2';
EXEC sp_rename 'dbo.page_renamed', 'page_renamed2';
ALTER TABLE dbo.page_altered ADD c int NULL;
-- A guarded unit the tail changes, then the table's description (review of #767).
INSERT INTO dbo.page_rows_altered SELECT id, v FROM dbo.src WHERE id = 101;
ALTER TABLE dbo.page_rows_altered ADD c int NULL;
INSERT INTO dbo.page_rows_renamed SELECT id, v FROM dbo.src WHERE id = 101;
EXEC sp_rename 'dbo.page_rows_renamed', 'page_rows_renamed2';
EXEC sp_rename 'dbo.col_renamed.w', 'w2', 'COLUMN';
ALTER TABLE dbo.added_null ADD c int NULL;
GO
UPDATE dbo.added_null SET c = id WHERE id <= 10;
ALTER TABLE dbo.added_default ADD d int NOT NULL CONSTRAINT df_added_default_d DEFAULT 7;
ALTER TABLE dbo.dropped_col DROP COLUMN w;
ALTER TABLE dbo.altered ALTER COLUMN v varchar(30) NOT NULL;
CREATE TABLE dbo.created (id int PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.created SELECT id, v FROM dbo.src WHERE id <= 100;
DROP TABLE dbo.dropped;
CREATE CLUSTERED INDEX cix_heap_to_cix ON dbo.heap_to_cix (id);
ALTER TABLE dbo.cix_to_heap DROP CONSTRAINT pk_cix_to_heap;
IF OBJECT_ID(N'dbo.big_trunc') IS NOT NULL TRUNCATE TABLE dbo.big_trunc;  -- the lane's only (DDL_DEFERRED)
ALTER TABLE dbo.stage_in SWITCH TO dbo.part PARTITION 2;
ALTER TABLE dbo.part SWITCH PARTITION 3 TO dbo.part_out;
GO
-- A new partition: the function split at the right end, rows inserted into it.
ALTER PARTITION SCHEME dw_ps NEXT USED [PRIMARY];
ALTER PARTITION FUNCTION dw_pf() SPLIT RANGE (300);
INSERT INTO dbo.part SELECT id, v FROM dbo.src WHERE id BETWEEN 300 AND 349;
-- A root split: the one-page clustered table grown past its page.
INSERT INTO dbo.root_split SELECT id, CONCAT('root ', id) FROM dbo.src WHERE id BETWEEN 31 AND 130;
GO
BEGIN TRANSACTION dw_rollback;
DROP TABLE dbo.rb_dropped;
ALTER TABLE dbo.rb_altered ALTER COLUMN v bigint NOT NULL;
ALTER TABLE dbo.rb_added ADD c int NULL;
EXEC sp_rename 'dbo.rb_renamed', 'rb_renamed2';
CREATE TABLE dbo.rb_created (id int PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.rb_created SELECT id, v FROM dbo.src WHERE id <= 100;
ROLLBACK TRANSACTION dw_rollback;
-- A ROLLBACK does not harden the log: its undo would stay past LastLSN (tail_window_open.sql).
EXEC sys.sp_flush_log;
GO
