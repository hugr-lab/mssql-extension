-- Spec 090 PR 2 (D10): a backup whose tail holds DDL, made by generate.sh as tail_window's is: the backup written into
-- a FIFO it reads, held inside its last data pass (the first on 2017), where ddl_window_hold.sql commits a change of
-- each kind and rolls a set back; ddl_window_open.sql's transaction, begun right after it (an open DDL holds metadata
-- locks the hold's DDL would wait for), makes its own and stays open past LastLSN (a RESTORE undoes it). Each table and
-- what a RESTORE gives:
--   renamed            sp_rename'd to renamed2                     col_renamed   its column w renamed w2
--   added_null         ADD c int NULL (ten rows given a value)     added_default ADD d int NOT NULL DEFAULT 7
--   dropped_col        DROP COLUMN w                               altered       ALTER COLUMN v int -> varchar(30)
--   created            CREATE TABLE and 100 rows                   dropped       DROP TABLE (gone)
--   heap_to_cix        a heap given a clustered index              cix_to_heap   its clustered primary key dropped
--   big_trunc          TRUNCATE of a table past 128 extents (a deferred drop): the lane's only (the committed fixture is
--                      made without it, DDL_WINDOW_DEFERRED=0: 20 MB with it)
--   part / stage_in / part_out   a partition switched in (stage_in -> part 2) and out (part 3 -> part_out), then the
--                      function split at 300 (a new partition, its sysrowsets / sysallocunits rows inserted in the
--                      tail) and rows inserted into it
--   root_split         a clustered table of one page grown past it: its root split (the leaf becomes two leaves and
--                      an interior root; review of #724)
--   rb_dropped, rb_altered, rb_added   DROP / ALTER COLUMN / ADD COLUMN rolled back: as before
--   rb_renamed, rb_created (none before)   sp_rename / CREATE TABLE rolled back: as before
--   op.open_added, op.open_trunc, op.open_renamed, op.open_created, op.open_dropped   the open transaction's ADD COLUMN,
--                      TRUNCATE, sp_rename, CREATE and DROP TABLE: as before
--   page_altered       PAGE-compressed (its rows not redone: a guarded unit), a column added and no row changed: its
--                      pages exact as copied, recovered in its final schema (spec 090 PR 4, KeepsFromRecovery)
--   page_renamed       PAGE-compressed, sp_rename'd to page_renamed2, no row changed: recovered, as page_altered
--   page_rows_altered  PAGE-compressed, a row inserted and a column added: not covered, its schema changed in the
--                      tail, so unrecoverable (review of PR 2; of #767: kept once page_altered was recovered)
--   page_rows_renamed  PAGE-compressed, a row inserted and sp_rename'd to page_rows_renamed2: not covered, found in
--                      the copy by its object id and read as copied
--   static             never changed
-- The signals between generate.sh and the sessions are in database dw_control, not backed up. Synthetic rows only
-- (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_ddl_window') IS NOT NULL DROP DATABASE bak_ddl_window;
IF DB_ID('dw_control') IS NOT NULL DROP DATABASE dw_control;
GO
CREATE DATABASE dw_control;
GO
CREATE TABLE dw_control.dbo.phase (n int NOT NULL);
INSERT INTO dw_control.dbo.phase VALUES (0);
CREATE TABLE dw_control.dbo.opened (n int NOT NULL);
INSERT INTO dw_control.dbo.opened VALUES (0);
GO
-- A small log, wrapped before the fixture's work, as tail_window's (its tail read from VLFs used before).
CREATE DATABASE bak_ddl_window ON (NAME = bak_ddl_window, FILENAME = '/var/opt/mssql/data/bak_ddl_window.mdf')
	LOG ON (NAME = bak_ddl_window_log, FILENAME = '/var/opt/mssql/data/bak_ddl_window_log.ldf', SIZE = 1MB,
	FILEGROWTH = 1MB);
ALTER DATABASE bak_ddl_window SET RECOVERY FULL;
ALTER DATABASE bak_ddl_window SET QUERY_STORE = OFF;
GO
USE bak_ddl_window;
GO
BACKUP DATABASE bak_ddl_window TO DISK = '$(DIR)/ddl_window_chain.bak' WITH FORMAT, INIT;
CREATE TABLE dbo.churn (id int IDENTITY PRIMARY KEY, pad char(400) NOT NULL);
DECLARE @round int = 0;
WHILE @round < 12
BEGIN
	INSERT INTO dbo.churn (pad) SELECT TOP (250) 'x' FROM sys.all_objects;
	DELETE FROM dbo.churn;
	BACKUP LOG bak_ddl_window TO DISK = '$(DIR)/ddl_window_chain.trn' WITH FORMAT, INIT;
	SET @round += 1;
END;
DROP TABLE dbo.churn;
GO
CREATE TABLE dbo.src (id int PRIMARY KEY, v int NOT NULL, pad char(100) NOT NULL);
EXEC (N'CREATE SCHEMA op');
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.src (id, v, pad) SELECT i, i % 97, CONCAT('src ', i) FROM n;
CREATE TABLE dbo.renamed (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.col_renamed (id int PRIMARY KEY, v int NOT NULL, w int NOT NULL);
CREATE TABLE dbo.added_null (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.added_default (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.dropped_col (id int PRIMARY KEY, v int NOT NULL, w char(20) NOT NULL);
CREATE TABLE dbo.altered (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.dropped (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.heap_to_cix (id int NOT NULL, v int NOT NULL);
CREATE TABLE dbo.cix_to_heap (id int NOT NULL, v int NOT NULL, CONSTRAINT pk_cix_to_heap PRIMARY KEY CLUSTERED (id));
CREATE TABLE dbo.rb_dropped (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.rb_altered (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.rb_added (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE op.open_added (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE op.open_trunc (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.rb_renamed (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE op.open_renamed (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE op.open_dropped (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.static (id int PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.page_altered (id int PRIMARY KEY, v int NOT NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.page_renamed (id int PRIMARY KEY, v int NOT NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.page_rows_altered (id int PRIMARY KEY, v int NOT NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.page_rows_renamed (id int PRIMARY KEY, v int NOT NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.root_split (id int PRIMARY KEY, pad char(200) NOT NULL);
INSERT INTO dbo.renamed SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.col_renamed SELECT id, v, id FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.added_null SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.added_default SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.dropped_col SELECT id, v, CONCAT('w', id) FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.altered SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.dropped SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.heap_to_cix SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.cix_to_heap SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.rb_dropped SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.rb_altered SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.rb_added SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO op.open_added SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO op.open_trunc SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.rb_renamed SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO op.open_renamed SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO op.open_dropped SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.static SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.page_altered SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.page_renamed SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.page_rows_altered SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.page_rows_renamed SELECT id, v FROM dbo.src WHERE id <= 100;
INSERT INTO dbo.root_split SELECT id, CONCAT('root ', id) FROM dbo.src WHERE id <= 30;	-- one page
GO
-- Past 128 extents (8 MB): its TRUNCATE drops the rowset in the background (a deferred drop). The lane's only: the
-- committed fixture is made with DDL_WINDOW_DEFERRED=0, the sqlcmd variable DDL_DEFERRED 0 (review of #738).
IF '$(DDL_DEFERRED)' <> '0'
BEGIN
	CREATE TABLE dbo.big_trunc (id int PRIMARY KEY, pad char(7000) NOT NULL);
	WITH n AS (SELECT TOP (1600) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
	INSERT INTO dbo.big_trunc (id, pad) SELECT i, CONCAT('big ', i) FROM n;
END
GO
-- A partitioned table, a partition switched in from stage_in and one switched out to part_out.
CREATE PARTITION FUNCTION dw_pf (int) AS RANGE RIGHT FOR VALUES (100, 200);
CREATE PARTITION SCHEME dw_ps AS PARTITION dw_pf ALL TO ([PRIMARY]);
CREATE TABLE dbo.part (id int NOT NULL, v int NOT NULL, CONSTRAINT pk_part PRIMARY KEY (id)) ON dw_ps (id);
CREATE TABLE dbo.stage_in (id int NOT NULL, v int NOT NULL, CONSTRAINT pk_stage_in PRIMARY KEY (id),
	CONSTRAINT ck_stage_in CHECK (id >= 100 AND id < 200));
CREATE TABLE dbo.part_out (id int NOT NULL, v int NOT NULL, CONSTRAINT pk_part_out PRIMARY KEY (id),
	CONSTRAINT ck_part_out CHECK (id >= 200));
INSERT INTO dbo.part SELECT id, v FROM dbo.src WHERE id < 100 OR id BETWEEN 200 AND 299;
INSERT INTO dbo.stage_in SELECT id, v FROM dbo.src WHERE id BETWEEN 100 AND 199;
GO
-- Last, so its extents are the file's highest: the second pass copies them again (tail_window's filler).
CREATE TABLE dbo.filler (id int PRIMARY KEY, n int NOT NULL, b varbinary(4000) NOT NULL);
WITH n AS (SELECT TOP (128) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.filler (id, n, b) SELECT i, 0, CRYPT_GEN_RANDOM(4000) FROM n;
GO
CHECKPOINT;
GO
