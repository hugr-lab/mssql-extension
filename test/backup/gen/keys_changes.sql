-- Spec 089 PR 1b: keys.sql's key changes, then a differential over keys_full (keys_over): the events
-- mssql_backup_schema_changes reports as table_key_changed, and the changes that are none.
SET NOCOUNT ON;
-- A filtered index, an xml index and a spatial index want it (sqlcmd's default is OFF).
SET QUOTED_IDENTIFIER ON;
GO
USE bak_keys;
GO
-- 3. The key changes.
ALTER TABLE dbo.c_add_pk ADD CONSTRAINT pk_c_add_pk PRIMARY KEY NONCLUSTERED (id);
ALTER TABLE dbo.c_drop_pk DROP CONSTRAINT pk_c_drop_pk;
DROP INDEX cx_c_repick ON dbo.c_repick;
-- A column a unique index keys cannot change its nullability under it: the index made again.
DROP INDEX ux_c_not_null ON dbo.c_not_null;
ALTER TABLE dbo.c_not_null ALTER COLUMN id int NOT NULL;
CREATE UNIQUE INDEX ux_c_not_null ON dbo.c_not_null (id);
ALTER INDEX ux_c_disable ON dbo.c_disable DISABLE;
-- No key change.
EXEC sp_rename 'dbo.c_rename.id', 'rid', 'COLUMN';
EXEC sp_rename 'dbo.c_rename.pk_c_rename', 'pk_c_rename_2', 'INDEX';
CREATE NONCLUSTERED INDEX ix_c_quiet ON dbo.c_quiet (v);
-- D4 alone picks another key in the newer state (an event without keys :=); the key given by keys := is kept. The index on a made
-- again under a higher id: made before the old one is dropped (dropped first, the old id is reused: measured).
CREATE UNIQUE INDEX ux_c_sticky_a2 ON dbo.c_sticky (a);
DROP INDEX ux_c_sticky_a ON dbo.c_sticky;
CREATE UNIQUE CLUSTERED INDEX cx_c_cluster ON dbo.c_cluster (a);
DROP INDEX ux_c_given_a ON dbo.c_given;
GO
INSERT INTO dbo.c_add_pk VALUES (21, 21);
INSERT INTO dbo.c_quiet VALUES (21, 21);
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_keys TO DISK = '$(DIR)/keys_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'keys_diff';
GO
