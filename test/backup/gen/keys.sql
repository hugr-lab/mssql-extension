-- Spec 089 PR 1b: a table's indexes as sys.indexes and sys.index_columns list them, and the key spec 089 D4 picks
-- to match its rows by in an import -- every index form beside the keys (f_*), and the tables keys_changes.sql
-- changes the key of (c_*), then a differential (keys_over). Run by default, so the oracle lane compares
-- mssql_backup_indexes with the server's catalog on every version (catalog_golden.sql's indexes.txt, through
-- compare_catalog.py); 2025's committed under test/data/backup/keys (made by its generate.sh). Compressed: small.
-- Synthetic values only (T4).
SET NOCOUNT ON;
-- A filtered index, an xml index and a spatial index want it (sqlcmd's default is OFF).
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_keys') IS NOT NULL DROP DATABASE bak_keys;
GO
CREATE DATABASE bak_keys;
GO
USE bak_keys;
GO
-- 1. The index forms, and D4's pick for each table.
-- (b) a primary key on a heap.
CREATE TABLE dbo.f_heap_pk (id int NOT NULL CONSTRAINT pk_f_heap_pk PRIMARY KEY NONCLUSTERED, v int NULL);
-- (a) a unique clustered index, one key column descending, over a nonclustered primary key: the clustered one.
CREATE TABLE dbo.f_clustered_over_pk (a int NOT NULL, b int NOT NULL,
	c int NOT NULL CONSTRAINT pk_f_clustered_over_pk PRIMARY KEY NONCLUSTERED, v int NULL);
CREATE UNIQUE CLUSTERED INDEX cx_f_clustered_over_pk ON dbo.f_clustered_over_pk (a, b DESC);
-- (b) a unique nonclustered index with an included column over a clustered index that is not unique.
CREATE TABLE dbo.f_unique_over_nonunique (id int NOT NULL, k int NOT NULL, v int NULL, w varchar(20) NULL);
CREATE CLUSTERED INDEX cx_f_unique_over_nonunique ON dbo.f_unique_over_nonunique (k);
CREATE UNIQUE NONCLUSTERED INDEX ux_f_unique_over_nonunique ON dbo.f_unique_over_nonunique (id) INCLUDE (w, v);
-- (b) a unique constraint on a heap.
CREATE TABLE dbo.f_constraint (id int NOT NULL, code char(4) NOT NULL CONSTRAINT uq_f_constraint UNIQUE, v int NULL);
-- Keyless: a filtered unique index, a unique index on a nullable column, a disabled one.
CREATE TABLE dbo.f_filtered (id int NOT NULL, v int NULL);
CREATE UNIQUE INDEX ux_f_filtered ON dbo.f_filtered (id) WHERE v IS NOT NULL;
CREATE TABLE dbo.f_nullable (id int NULL, v int NULL);
CREATE UNIQUE INDEX ux_f_nullable ON dbo.f_nullable (id);
CREATE TABLE dbo.f_disabled (id int NOT NULL, v int NULL);
CREATE UNIQUE INDEX ux_f_disabled ON dbo.f_disabled (id);
ALTER INDEX ux_f_disabled ON dbo.f_disabled DISABLE;
-- (b) two unique indexes: the one on the identity column alone, as the TYPE mssql path's rowid choice orders them.
CREATE TABLE dbo.f_identity (id int IDENTITY NOT NULL, a int NOT NULL, b int NOT NULL, v int NULL);
CREATE UNIQUE INDEX ux_f_identity_ab ON dbo.f_identity (a, b);
CREATE UNIQUE INDEX ux_f_identity_id ON dbo.f_identity (id);
-- Keyless: a unique index on a computed column that is not persisted (stored only in the index: the reader reads
-- no value of it). (b) one on a persisted computed column, which the table stores.
CREATE TABLE dbo.f_computed (a int NOT NULL, b AS ISNULL(a * 2, 0), v int NULL);
CREATE UNIQUE INDEX ux_f_computed ON dbo.f_computed (b);
CREATE TABLE dbo.f_persisted (a int NOT NULL, b AS ISNULL(a * 3, 0) PERSISTED, v int NULL);
CREATE UNIQUE INDEX ux_f_persisted ON dbo.f_persisted (b);
-- Keyless: a primary key of a type read unlike the server compares it.
CREATE TABLE dbo.f_variant (k sql_variant NOT NULL CONSTRAINT pk_f_variant PRIMARY KEY, v int NULL);
-- (b) a unique B-tree index on a clustered columnstore.
CREATE TABLE dbo.f_cci (id int NOT NULL, v int NULL, INDEX cci_f_cci CLUSTERED COLUMNSTORE);
CREATE UNIQUE NONCLUSTERED INDEX ux_f_cci ON dbo.f_cci (id);
-- A nonclustered columnstore, an xml index, a spatial index and a hypothetical index beside a primary key.
CREATE TABLE dbo.f_ncci (id int NOT NULL CONSTRAINT pk_f_ncci PRIMARY KEY, v int NULL);
CREATE NONCLUSTERED COLUMNSTORE INDEX ncci_f_ncci ON dbo.f_ncci (id, v);
CREATE TABLE dbo.f_xml (id int NOT NULL CONSTRAINT pk_f_xml PRIMARY KEY CLUSTERED, x xml NULL);
CREATE PRIMARY XML INDEX px_f_xml ON dbo.f_xml (x);
CREATE TABLE dbo.f_spatial (id int NOT NULL CONSTRAINT pk_f_spatial PRIMARY KEY CLUSTERED, g geometry NULL);
CREATE SPATIAL INDEX sx_f_spatial ON dbo.f_spatial (g) WITH (BOUNDING_BOX = (0, 0, 100, 100));
CREATE TABLE dbo.f_hypothetical (id int NOT NULL CONSTRAINT pk_f_hypothetical PRIMARY KEY, v int NULL);
CREATE NONCLUSTERED INDEX hx_f_hypothetical ON dbo.f_hypothetical (v) WITH STATISTICS_ONLY = -1;
GO
-- 2. The tables keys_changes.sql changes the key of.
-- Keyless; the changes add a primary key.
CREATE TABLE dbo.c_add_pk (id int NOT NULL, v int NULL);
-- A primary key; the changes drop it.
CREATE TABLE dbo.c_drop_pk (id int NOT NULL CONSTRAINT pk_c_drop_pk PRIMARY KEY NONCLUSTERED, v int NULL);
-- (a) a unique clustered index over a nonclustered primary key; the changes drop it: the primary key's (b).
CREATE TABLE dbo.c_repick (a int NOT NULL, c int NOT NULL CONSTRAINT pk_c_repick PRIMARY KEY NONCLUSTERED, v int NULL);
CREATE UNIQUE CLUSTERED INDEX cx_c_repick ON dbo.c_repick (a);
-- Keyless (a unique index on a nullable column); the changes make the column NOT NULL.
CREATE TABLE dbo.c_not_null (id int NULL, v int NULL);
CREATE UNIQUE INDEX ux_c_not_null ON dbo.c_not_null (id);
-- A unique index; the changes disable it.
CREATE TABLE dbo.c_disable (id int NOT NULL, v int NULL);
CREATE UNIQUE INDEX ux_c_disable ON dbo.c_disable (id);
-- No key change: the changes rename the key column and its index, and add a nonclustered index to another.
CREATE TABLE dbo.c_rename (id int NOT NULL CONSTRAINT pk_c_rename PRIMARY KEY, v int NULL);
CREATE TABLE dbo.c_quiet (id int NOT NULL CONSTRAINT pk_c_quiet PRIMARY KEY, v int NULL);
-- The key an importer holds (review of #816): kept, given by keys :=, while a usable index is on exactly its columns;
-- without keys :=, each state's D4 pick.
-- Two unique indexes on a heap, keyed by ux_c_sticky_a (the lower id); the changes make it again under a higher id
-- (ux_c_sticky_a2), so D4 alone picks ux_c_sticky_b then.
CREATE TABLE dbo.c_sticky (a int NOT NULL, b int NOT NULL, v int NULL);
CREATE UNIQUE INDEX ux_c_sticky_a ON dbo.c_sticky (a);
CREATE UNIQUE INDEX ux_c_sticky_b ON dbo.c_sticky (b);
-- A nonclustered primary key; the changes add a unique clustered index, D4's (a) alone.
CREATE TABLE dbo.c_cluster (id int NOT NULL CONSTRAINT pk_c_cluster PRIMARY KEY NONCLUSTERED, a int NOT NULL, v int NULL);
-- Keyed by ux_c_given_b (the lower id); the changes drop ux_c_given_a: no event for that key, one for a key on a
-- the importer gives (keys :=).
CREATE TABLE dbo.c_given (a int NOT NULL, b int NOT NULL, v int NULL);
CREATE UNIQUE INDEX ux_c_given_b ON dbo.c_given (b);
CREATE UNIQUE INDEX ux_c_given_a ON dbo.c_given (a);
GO
-- A few rows in each.
DECLARE @i int = 1;
WHILE @i <= 20
BEGIN
	INSERT INTO dbo.f_heap_pk VALUES (@i, @i);
	INSERT INTO dbo.f_clustered_over_pk VALUES (@i % 5, @i, @i, @i);
	INSERT INTO dbo.f_unique_over_nonunique VALUES (@i, @i % 3, @i, CONCAT('w', @i));
	INSERT INTO dbo.f_constraint VALUES (@i, RIGHT(CONCAT('000', @i), 4), @i);
	INSERT INTO dbo.f_filtered VALUES (@i, CASE WHEN @i % 2 = 0 THEN @i END);
	INSERT INTO dbo.f_nullable VALUES (CASE WHEN @i > 1 THEN @i END, @i);
	INSERT INTO dbo.f_disabled VALUES (@i, @i);
	INSERT INTO dbo.f_identity (a, b, v) VALUES (@i % 4, @i, @i);
	INSERT INTO dbo.f_computed (a, v) VALUES (@i, @i);
	INSERT INTO dbo.f_persisted (a, v) VALUES (@i, @i);
	INSERT INTO dbo.f_variant VALUES (CASE WHEN @i % 2 = 0 THEN CAST(@i AS sql_variant) ELSE CAST(CONCAT('k', @i) AS sql_variant) END, @i);
	INSERT INTO dbo.f_cci VALUES (@i, @i);
	INSERT INTO dbo.f_ncci VALUES (@i, @i);
	INSERT INTO dbo.f_xml VALUES (@i, CONCAT('<r n="', @i, '"/>'));
	INSERT INTO dbo.f_spatial VALUES (@i, geometry::Point(@i, @i, 0));
	INSERT INTO dbo.f_hypothetical VALUES (@i, @i);
	INSERT INTO dbo.c_add_pk VALUES (@i, @i);
	INSERT INTO dbo.c_drop_pk VALUES (@i, @i);
	INSERT INTO dbo.c_repick VALUES (@i, @i + 100, @i);
	INSERT INTO dbo.c_not_null VALUES (@i, @i);
	INSERT INTO dbo.c_disable VALUES (@i, @i);
	INSERT INTO dbo.c_rename VALUES (@i, @i);
	INSERT INTO dbo.c_quiet VALUES (@i, @i);
	INSERT INTO dbo.c_sticky VALUES (@i, @i + 100, @i);
	INSERT INTO dbo.c_cluster VALUES (@i, @i + 100, @i);
	INSERT INTO dbo.c_given VALUES (@i, @i + 100, @i);
	SET @i += 1;
END;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_keys TO DISK = '$(DIR)/keys_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'keys_full';
GO
-- 3 is keys_changes.sql's, which generate.sh runs after the golden catalog of keys_full.
