-- Spec 088 task 8's leftover: the version matrix's gated cells, in a database of their own. generate.sh runs it from
-- 2022 on and skips it below 2022, so it is copied to the server as it is and never rewritten (before_2022.py):
--   2022 on: an ordered clustered columnstore (CREATE CLUSTERED COLUMNSTORE INDEX ... ORDER, a 2022 feature): rows
--            inserted out of order, the index built over them ORDER (k), which the server sorts in part (MAXDOP 1);
--   2025:    json and vector columns in a clustered columnstore (E5b: 2025 only): json documents and NULLs, float32
--            and float16 vectors and NULLs, compressed. The json rows go in 100 a statement: 3,000 in one INSERT
--            ... SELECT made 2025's server (the pinned image, under emulation on an arm64 host) end in an access
--            violation, 100 do not (measured 2026-12-17; vectors in one statement do not). Then a few documents
--            left in a delta store, up to 100,000 bytes: past 8,000 in the columnstore's LOB unit.
-- No twins: the oracle lane compares each table with the RESTOREd database's (compare_rows.sh's QUIET_GATED /
-- QUIET_2025, columnstore_gated_full). The tuple mover held (trace flag 634), as columnstore.sql's. Synthetic rows only
-- (T4).
SET NOCOUNT ON;
DBCC TRACEON (634, -1) WITH NO_INFOMSGS;	-- the tuple mover held, as columnstore.sql holds it
GO
IF DB_ID('bak_cs_gated') IS NOT NULL DROP DATABASE bak_cs_gated;
GO
CREATE DATABASE bak_cs_gated;
GO
USE bak_cs_gated;
GO
-- Ordered CCI (2022 on): keys out of order, NULL-able columns beside them; one compressed rowgroup.
CREATE TABLE dbo.cs_ordered (id int NOT NULL, k int NOT NULL, d date NOT NULL, s varchar(20) NULL, m decimal(12, 2) NULL);
INSERT INTO dbo.cs_ordered
SELECT value, (value * 7919) % 150001, DATEADD(day, value % 3650, CAST('2000-01-01' AS date)),
	CASE WHEN value % 11 = 0 THEN NULL ELSE 's' + CAST(value % 97 AS varchar(10)) END,
	CASE WHEN value % 13 = 0 THEN NULL ELSE CAST(value AS decimal(12, 2)) / 7 END
FROM GENERATE_SERIES(1, 150000) OPTION (MAXDOP 1);
GO
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_ordered ORDER (k) WITH (MAXDOP = 1);
GO
-- Rows deleted and updated after the build: the delete bitmap and a delta store beside the ordered segments.
DELETE FROM dbo.cs_ordered WHERE id % 1000 = 7;
UPDATE dbo.cs_ordered SET s = 'updated' WHERE id % 1000 = 9;
GO
-- json and vector in a CCI (2025). Dynamic, so that 2022 compiles the batch: it has neither type. float16 vectors are
-- a preview feature, turned on in a batch of its own before the one that names them (in the same batch: Msg 195).
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 17
	EXEC (N'ALTER DATABASE SCOPED CONFIGURATION SET PREVIEW_FEATURES = ON;');
GO
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 17
BEGIN
	EXEC (N'
CREATE TABLE dbo.cs_json (id int NOT NULL, j json NULL, INDEX cci CLUSTERED COLUMNSTORE);
DECLARE @b int = 0;
WHILE @b < 30
BEGIN
	INSERT INTO dbo.cs_json
	SELECT @b * 100 + value, CASE WHEN value % 10 = 0 THEN NULL
		ELSE CAST(N''{"id":'' + CAST(@b * 100 + value AS nvarchar(10)) + N'',"name":"n''
			+ CAST(value % 50 AS nvarchar(10)) + N''","tags":["a","b"],"nested":{"x":''
			+ CAST(value * 3 AS nvarchar(10)) + N''}}'' AS json) END
	FROM GENERATE_SERIES(1, 100) OPTION (MAXDOP 1);
	SET @b += 1;
END;
ALTER INDEX cci ON dbo.cs_json REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
INSERT INTO dbo.cs_json
SELECT 100000 + value, CAST(N''{"id":'' + CAST(value AS nvarchar(10)) + N'',"long":"''
	+ REPLICATE(CAST(N''q'' AS nvarchar(max)), value) + N''"}'' AS json)
FROM (VALUES (1), (7000), (8100), (20000), (100000)) v(value) OPTION (MAXDOP 1);
CREATE TABLE dbo.cs_vector (id int NOT NULL, v vector(3) NULL, h vector(4, float16) NULL,
	INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_vector
SELECT value,
	CASE WHEN value % 9 = 0 THEN NULL ELSE CAST(N''['' + CAST(value AS nvarchar(10)) + N'', -0.5, ''
		+ CAST(value % 17 AS nvarchar(10)) + N''.25]'' AS vector(3)) END,
	CASE WHEN value % 7 = 0 THEN NULL ELSE CAST(N''[1, '' + CAST(value % 31 AS nvarchar(10)) + N'', 0.5, -2]''
		AS vector(4, float16)) END
FROM GENERATE_SERIES(1, 3000) OPTION (MAXDOP 1);
ALTER INDEX cci ON dbo.cs_vector REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
');
END
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_cs_gated TO DISK = '$(DIR)/columnstore_gated_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'columnstore_gated_full';
GO
DBCC TRACEOFF (634, -1) WITH NO_INFOMSGS;	-- after the backup, as columnstore.sql's: no tuple mover during its copy
GO
