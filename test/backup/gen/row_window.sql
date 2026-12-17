-- Spec 090 PR 4b: a backup whose tail changes ROW-compressed tables, made by generate.sh as columnstore_window's is: the
-- backup written into a FIFO it reads, held inside its last data pass (the first on 2017), where row_window_hold.sql
-- commits its changes; row_window_open.sql's transaction, begun right after it, makes its own and stays open past
-- LastLSN (a RESTORE undoes it). Then row_window_after, a full taken once that transaction rolled back, nothing changed
-- since: what the RESTORE of row_window_full gives, row for row (the SQL test's reference). Each table is ROW-compressed
-- (its in-row records CD records, E22) and what its tail holds:
--   r_c        clustered on int (E26's r_c): one- and three-column updates, one to NULL, ghosting deletes, inserts, a
--              row deleted and inserted again with its key (into its ghost's slot), a rolled-back transaction, rows
--              grown (page splits)
--   r_vk       clustered on varchar(20): the same, but the splits
--   r_u        a non-unique clustered index (a uniquifier, a column of its key elements): duplicates inserted, deleted
--              and updated
--   r_split    clustered on nvarchar(60), wide rows: inserts between its keys split its pages, in the hold and in the
--              open transaction (a split's moves undo looks a row up through)
--   r_h        a heap: rows grown past their page (forwarded: a CD record of type 4, the row a stub of type 2), a
--              forwarded row grown again and shortened, deletes, inserts
--   k_*        undo_keys.sql's tables of every key form: the hold's committed changes and the open transaction's on each
-- Spec 090 PR 4c: page_window.sql runs this script with WINDOW page_window and WINDOW_COMPRESSION PAGE (its tables
-- PAGE-compressed, the same names): the same tail on PAGE pages -- a split's moves into a page with a CI logged in PAGE
-- form (byte 61 0x10) after a Copy_CompressionInfo, updates as MODIFY_COLUMNS 0x20 --, and under PAGE alone: rows
-- appended to r_c, filling pages the server compresses in the tail (COMPRESSION_INFO Compress_Page), in the hold and
-- inside the open transaction; r_h's new rows on pages with no CI (DML leaves a heap's new pages uncompressed) grown
-- past their page (the review of #771's first point: a MODIFY_ROW on such a page).
-- WINDOW and WINDOW_COMPRESSION come from generate.sh (row_window, ROW) or page_window.sql's :setvar.
-- No GENERATE_SERIES (2022's) and no UTF-8 collation: every version runs it as written. The signals between generate.sh
-- and the sessions are in database $(WINDOW)_control, not backed up. Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_$(WINDOW)') IS NOT NULL DROP DATABASE bak_$(WINDOW);
IF DB_ID('$(WINDOW)_control') IS NOT NULL DROP DATABASE $(WINDOW)_control;
GO
CREATE DATABASE $(WINDOW)_control;
GO
CREATE TABLE $(WINDOW)_control.dbo.phase (n int NOT NULL);
INSERT INTO $(WINDOW)_control.dbo.phase VALUES (0);
CREATE TABLE $(WINDOW)_control.dbo.opened (n int NOT NULL);
INSERT INTO $(WINDOW)_control.dbo.opened VALUES (0);
GO
CREATE DATABASE bak_$(WINDOW);
ALTER DATABASE bak_$(WINDOW) SET RECOVERY FULL;
ALTER DATABASE bak_$(WINDOW) SET QUERY_STORE = OFF;
GO
USE bak_$(WINDOW);
GO
-- FULL from its first full backup on.
BACKUP DATABASE bak_$(WINDOW) TO DISK = '$(DIR)/$(WINDOW)_chain.bak' WITH FORMAT, INIT;
GO
CREATE TABLE dbo.r_c (k int NOT NULL PRIMARY KEY, a int NOT NULL, s varchar(60) NOT NULL, n int NULL);
CREATE TABLE dbo.r_vk (k varchar(20) NOT NULL PRIMARY KEY, a int NOT NULL, s varchar(60) NOT NULL, n int NULL);
CREATE TABLE dbo.r_u (k int NOT NULL, a int NOT NULL, s varchar(20) NOT NULL);
CREATE CLUSTERED INDEX cx_r_u ON dbo.r_u (k);
CREATE TABLE dbo.r_split (k nvarchar(60) NOT NULL PRIMARY KEY, v int NOT NULL, pad nvarchar(400) NOT NULL);
CREATE TABLE dbo.r_h (id int NOT NULL, s varchar(4000) NOT NULL, n int NULL);
-- undo_keys.sql's tables of every key form.
CREATE TABLE dbo.k_varchar (k varchar(40) NOT NULL PRIMARY KEY, v int NOT NULL, note varchar(60) NOT NULL);
CREATE TABLE dbo.k_char (k char(12) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_nvarchar (k nvarchar(40) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_varbinary (k varbinary(16) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_hierarchyid (k hierarchyid NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_uniquifier_var (s varchar(10) NULL, n int NOT NULL, v int NOT NULL);
CREATE CLUSTERED INDEX cx_k_uniquifier_var ON dbo.k_uniquifier_var (s, n);
CREATE TABLE dbo.k_nullable (k int NULL, v int NOT NULL);
CREATE UNIQUE CLUSTERED INDEX cx_k_nullable ON dbo.k_nullable (k);
CREATE TABLE dbo.k_descending (a int NOT NULL, b int NULL, v int NOT NULL);
CREATE UNIQUE CLUSTERED INDEX cx_k_descending ON dbo.k_descending (a ASC, b DESC);
CREATE TABLE dbo.k_guid (k uniqueidentifier NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_datetime2 (k datetime2(7) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_datetimeoffset (k datetimeoffset(7) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_decimal (k decimal(18, 4) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_money (k money NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_float (k float NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_datetime (k datetime NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_smalldatetime (k smalldatetime NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_date (k date NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_time (k time(7) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_binary (k binary(6) NOT NULL PRIMARY KEY, v int NOT NULL);
CREATE TABLE dbo.k_bits (b1 bit NOT NULL, i int NOT NULL, b2 bit NOT NULL, v int NOT NULL,
	CONSTRAINT pk_k_bits PRIMARY KEY CLUSTERED (b1, i, b2));
CREATE TABLE dbo.k_mixed (t tinyint NOT NULL, s nvarchar(20) NOT NULL, d datetime2(3) NOT NULL, g uniqueidentifier NOT NULL,
	v int NOT NULL, CONSTRAINT pk_k_mixed PRIMARY KEY CLUSTERED (t, s DESC, d, g));
GO
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
SELECT CAST(i AS int) AS i INTO #n FROM n;
INSERT INTO dbo.r_c SELECT i, i, CONCAT('s', i % 997), CASE WHEN i % 11 = 0 THEN NULL ELSE i * 3 END FROM #n WHERE i <= 2000;
INSERT INTO dbo.r_vk SELECT CONCAT('key-', RIGHT(CONCAT('0000', i), 4)), i, CONCAT('s', i % 997), CASE WHEN i % 11 = 0 THEN NULL ELSE i END
	FROM #n WHERE i <= 2000;
INSERT INTO dbo.r_u SELECT i / 4, i, CONCAT('u', i) FROM #n WHERE i <= 2000;
INSERT INTO dbo.r_split SELECT CONCAT(N'ключ-', RIGHT(CONCAT('00000', i * 10), 5)), i, REPLICATE(CONCAT(N'п', i % 10), 190) FROM #n WHERE i <= 150;
INSERT INTO dbo.r_h SELECT i, REPLICATE(CONCAT('h', i % 10), 40), i FROM #n;
-- 300 rows a key table (undo_keys.sql's functions of i; the hold's new rows i 2001 on, the open transaction's 1001 on).
INSERT INTO dbo.k_varchar SELECT CONCAT('key-', i), i, CONCAT('note ', i) FROM #n WHERE i <= 300;
INSERT INTO dbo.k_char SELECT CONCAT('c', i), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_nvarchar SELECT CONCAT(N'ключ-', i), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_varbinary SELECT CASE WHEN i % 5 = 0 THEN CONVERT(varbinary(16), CONCAT('vb', i)) + 0x00 ELSE CONVERT(varbinary(16), CONCAT('vb', i)) END, i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_hierarchyid SELECT CAST(CONCAT('/', i % 17, '/', i, '/') AS hierarchyid), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_uniquifier_var SELECT CASE WHEN i % 9 = 0 THEN NULL ELSE CONCAT('g', i % 13) END, i % 5, i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_nullable SELECT CASE WHEN i = 1 THEN NULL ELSE i * 3 - 400 END, i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_descending SELECT i % 6, CASE WHEN i <= 6 THEN NULL ELSE i END, i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_guid SELECT CAST(HASHBYTES('MD5', CONCAT('g', i)) AS uniqueidentifier), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_datetime2 SELECT DATEADD(NANOSECOND, (i % 97) * 100, DATEADD(SECOND, i * 7919, CAST('2001-01-01' AS datetime2(7)))), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_datetimeoffset SELECT TODATETIMEOFFSET(DATEADD(MINUTE, i * 37, CAST('1999-12-31 20:00' AS datetime2(7))), (i % 29 - 14) * 60), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_decimal SELECT (i - 150) * 12.3456, i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_money SELECT CAST((i - 150) * 1000.0001 AS money), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_float SELECT (i - 150) * 3141.59 * CASE WHEN i % 2 = 0 THEN 1e-5 ELSE 1e5 END, i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_datetime SELECT DATEADD(MILLISECOND, i * 3331, DATEADD(DAY, i * 101 - 20000, CAST('1900-01-01' AS datetime))), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_smalldatetime SELECT DATEADD(MINUTE, i * 17, DATEADD(DAY, i * 5, CAST('1950-01-01' AS smalldatetime))), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_date SELECT DATEADD(DAY, i * 1201, CAST('0001-01-01' AS date)), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_time SELECT DATEADD(NANOSECOND, i * 28700, DATEADD(SECOND, i * 271, CAST('00:00' AS time(7)))), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_binary SELECT CAST(i * 104729 AS binary(6)), i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_bits SELECT i % 2, i, (i / 2) % 2, i FROM #n WHERE i <= 300;
INSERT INTO dbo.k_mixed SELECT i % 3, CONCAT(N'š', i % 7), DATEADD(MILLISECOND, i, CAST('2020-01-01' AS datetime2(3))),
	CAST(HASHBYTES('MD5', CONCAT('m', i)) AS uniqueidentifier), i FROM #n WHERE i <= 300;
DROP TABLE #n;
GO
-- Every table compressed ($(WINDOW_COMPRESSION)): its records rewritten as CD records; under PAGE each page given a CI
-- (an anchor and a dictionary), the heap's too (a heap is page-compressed by a rebuild alone, E26's follow-up).
DECLARE @t sysname;
DECLARE tables CURSOR LOCAL FAST_FORWARD FOR SELECT name FROM sys.tables WHERE schema_id = 1 ORDER BY name;
OPEN tables;
FETCH NEXT FROM tables INTO @t;
WHILE @@FETCH_STATUS = 0
BEGIN
	EXEC (N'ALTER TABLE dbo.' + @t + N' REBUILD WITH (DATA_COMPRESSION = $(WINDOW_COMPRESSION))');
	FETCH NEXT FROM tables INTO @t;
END;
CLOSE tables;
DEALLOCATE tables;
GO
-- Last, so its extents are the file's highest: the second pass copies them again (tail_window's filler).
CREATE TABLE dbo.filler (id int PRIMARY KEY, n int NOT NULL, b varbinary(4000) NOT NULL);
WITH n AS (SELECT TOP (128) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.filler (id, n, b) SELECT i, 0, CRYPT_GEN_RANDOM(4000) FROM n;
GO
CHECKPOINT;
GO
