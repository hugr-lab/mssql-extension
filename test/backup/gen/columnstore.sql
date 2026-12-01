-- Spec 088: clustered columnstore tables (E5's format, E11's states), small enough to commit
-- (test/data/backup/columnstore, made by its generate.sh) and for the oracle lane. The rowgroup states a backup
-- usually holds -- COMPRESSED, OPEN, TOMBSTONE (the delta store a REORGANIZE compressed, kept until the tuple
-- mover's cleanup, so a regeneration that runs late may lose it: the tests then say so; no CLOSED, which needs
-- trace flag 634) --, a delete bitmap, a column dropped after compression (its sysrscols row kept, status 0x2, its
-- segments deleted by the server), a (max) column
-- (its blobs wrapped in the container even under COLUMNSTORE), COLUMNSTORE_ARCHIVE, a partitioned table with a
-- delta store in each partition. Rowgroups are compressed by REORGANIZE ... COMPRESS_ALL_ROW_GROUPS or REBUILD, so
-- a few thousand rows make them (a bulk load compresses only from 102,400). Every insert MAXDOP 1 (spec 088:
-- a parallel insert splits its rows between delta stores). GENERATE_SERIES: 2022 on (generate.sh skips it before).
-- Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_columnstore') IS NOT NULL DROP DATABASE bak_columnstore;
GO
CREATE DATABASE bak_columnstore;
GO
USE bak_columnstore;
GO
-- 1. Types, a compressed rowgroup, a TOMBSTONE, deletes, an open delta store, a dropped column.
CREATE TABLE dbo.cs_basic (
	id int NOT NULL,
	big bigint NULL,
	small smallint NULL,
	flag bit NULL,
	price decimal(12, 3) NULL,
	amount money NULL,
	ratio float NULL,
	d date NULL,
	ts datetime2(7) NULL,
	code char(4) NULL,
	name varchar(30) NULL,
	uname nvarchar(30) NULL,
	gone int NULL,
	note nvarchar(max) NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_basic
SELECT value, CAST(value AS bigint) * 1000003, CAST(value % 32000 AS smallint), CAST(value % 2 AS bit),
	CASE WHEN value % 10 = 0 THEN NULL ELSE CAST(value AS decimal(12, 3)) / 1000 END,
	CAST(value AS money) / 4, value * 0.25e0, DATEADD(day, value % 400, CAST('2025-01-01' AS date)),
	DATEADD(second, value, CAST('2025-06-01T12:00:00.1234567' AS datetime2(7))),
	CHAR(65 + value % 26) + 'x', 'name_' + CAST(value % 97 AS varchar(10)),
	CASE WHEN value % 3 = 0 THEN NULL ELSE N'имя_' + CAST(value % 89 AS nvarchar(10)) END,
	value % 7,
	CASE WHEN value % 500 = 0 THEN REPLICATE(N'длинное значение ', 600) ELSE N'n' + CAST(value AS nvarchar(10)) END
FROM GENERATE_SERIES(1, 3000)
OPTION (MAXDOP 1);
GO
-- The delta store compressed: a COMPRESSED rowgroup, the old delta store a TOMBSTONE until the cleanup.
ALTER INDEX cci ON dbo.cs_basic REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
-- Deletes of compressed rows (the delete bitmap), then rows left in a new, OPEN delta store.
DELETE FROM dbo.cs_basic WHERE id % 97 = 5;
INSERT INTO dbo.cs_basic (id, big, name, uname, note)
SELECT value, value, 'trickle', N'поток', N'open' FROM GENERATE_SERIES(10001, 10040) OPTION (MAXDOP 1);
DELETE FROM dbo.cs_basic WHERE id BETWEEN 10001 AND 10003;
GO
-- A column dropped after compression: its sysrscols row stays (status 0x2), its segments the server deletes.
ALTER TABLE dbo.cs_basic DROP COLUMN gone;
GO
-- 2. COLUMNSTORE_ARCHIVE: every segment and dictionary wrapped (the blob container, MS-XCA frames).
CREATE TABLE dbo.cs_arch (id int NOT NULL, v bigint NOT NULL, s varchar(30) NOT NULL, f float NULL,
	INDEX cci CLUSTERED COLUMNSTORE WITH (DATA_COMPRESSION = COLUMNSTORE_ARCHIVE));
INSERT INTO dbo.cs_arch
SELECT value, CAST(value AS bigint) * 7, 'arch_' + CAST(value % 41 AS varchar(10)), value * 0.5e0
FROM GENERATE_SERIES(1, 2500)
OPTION (MAXDOP 1);
GO
ALTER INDEX cci ON dbo.cs_arch REBUILD WITH (MAXDOP = 1, DATA_COMPRESSION = COLUMNSTORE_ARCHIVE);
GO
-- 3. Partitioned: each partition its own columnstore, delete-bitmap and delta-store rowsets.
CREATE PARTITION FUNCTION pf_cs (int) AS RANGE RIGHT FOR VALUES (1000);
CREATE PARTITION SCHEME ps_cs AS PARTITION pf_cs ALL TO ([PRIMARY]);
GO
CREATE TABLE dbo.cs_part (id int NOT NULL, s varchar(20) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE) ON ps_cs (id);
INSERT INTO dbo.cs_part SELECT value, 'p' + CAST(value % 23 AS varchar(10)) FROM GENERATE_SERIES(1, 2000)
OPTION (MAXDOP 1);
GO
ALTER INDEX cci ON dbo.cs_part REBUILD WITH (MAXDOP = 1);
GO
DELETE FROM dbo.cs_part WHERE id % 97 = 0;
INSERT INTO dbo.cs_part VALUES (5, 'trickle5'), (1500, 'trickle1500');
GO
CHECKPOINT;
GO
-- Compressed: committed under test/data/backup/columnstore, it stays small; columnstore_golden.sql lists the
-- server's rowgroups, segments and dictionaries right after it, nothing changed since.
BACKUP DATABASE bak_columnstore TO DISK = '$(DIR)/columnstore_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'columnstore_full';
GO
