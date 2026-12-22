-- Spec 088 task 8 (the review of #705): clustered columnstore cases columnstore.sql does not hold, in a database of
-- their own, so that fixture's ids and pages stay as its tests know them. Each CCI beside its rows as a heap
-- (*_rows, SELECT INTO after its last change): what the reader's rows must equal. Then columnstore_more_changes.sql
-- changes both and takes a differential (A5).
--   A2: columns added after compression -- nullable, NOT NULL with a default, a string one with a default, a (max)
--       one --, then rows given every column (measured on 2022: the server writes the old rowgroup a segment of each
--       added column, its default or its NULLs).
--   A4: a nonclustered primary key and a second B-tree index beside the columnstore; compressed rows deleted and
--       updated (how such a CCI records its deletes).
--   B5: incompressible varbinary(max) values past 64 KB (a CCI's blob container, its frames stored raw or not), a few
--       repeated and each row its own (measured on 2022: both keep a dictionary, encoding 3, and a value past 8,000
--       bytes is an entry of its own row's, not shared -- 273 entries for 3 distinct values -- so the rows are few:
--       the fixture is committed).
--   Long values in a delta store: a (max) value its row has no room for is a pointer in the row and a blob container in
--       the columnstore's own LOB unit, beside values that fit, in an OPEN rowgroup after a COMPRESSED one.
-- Every insert MAXDOP 1, as columnstore.sql's. Synthetic rows only (T4); the random bytes are CRYPT_GEN_RANDOM's.
-- GENERATE_SERIES is 2022's: below it generate.sh runs this through before_2022.py.
SET NOCOUNT ON;
DBCC TRACEON (634, -1) WITH NO_INFOMSGS;	-- the tuple mover held, as columnstore.sql holds it
GO
IF DB_ID('bak_cs_more') IS NOT NULL DROP DATABASE bak_cs_more;
GO
CREATE DATABASE bak_cs_more;
GO
USE bak_cs_more;
GO
-- A2.
CREATE TABLE dbo.cs_addcol (id int NOT NULL, v int NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_addcol SELECT value, value * 3 FROM GENERATE_SERIES(1, 3000) OPTION (MAXDOP 1);
ALTER INDEX cci ON dbo.cs_addcol REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
ALTER TABLE dbo.cs_addcol ADD n int NULL;
ALTER TABLE dbo.cs_addcol ADD d int NOT NULL CONSTRAINT df_cs_addcol_d DEFAULT 42;
ALTER TABLE dbo.cs_addcol ADD s varchar(20) NOT NULL CONSTRAINT df_cs_addcol_s DEFAULT 'x';
ALTER TABLE dbo.cs_addcol ADD u nvarchar(max) NULL;
GO
INSERT INTO dbo.cs_addcol (id, v, n, d, s, u)
SELECT value, value, value, value, 'new', N'u' + CAST(value AS nvarchar(10)) FROM GENERATE_SERIES(5001, 5040)
OPTION (MAXDOP 1);
GO
-- A4.
CREATE TABLE dbo.cs_pk (id int NOT NULL CONSTRAINT pk_cs_pk PRIMARY KEY NONCLUSTERED, k int NOT NULL,
	v varchar(20) NULL, INDEX cci CLUSTERED COLUMNSTORE, INDEX ix_cs_pk_k NONCLUSTERED (k));
INSERT INTO dbo.cs_pk SELECT value, value % 50, 'v' + CAST(value AS varchar(10)) FROM GENERATE_SERIES(1, 3000)
OPTION (MAXDOP 1);
ALTER INDEX cci ON dbo.cs_pk REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
DELETE FROM dbo.cs_pk WHERE id % 61 = 7;
UPDATE dbo.cs_pk SET v = 'upd' WHERE id % 53 = 3;
GO
-- B5: three values of 80,000 random bytes over 12 rows, and 8 rows of 70,000 each their own.
CREATE TABLE dbo.cs_rand_few (id int NOT NULL, b varbinary(max) NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.cs_rand_each (id int NOT NULL, b varbinary(max) NULL, INDEX cci CLUSTERED COLUMNSTORE);
GO
DECLARE @values TABLE (k int NOT NULL, b varbinary(max) NOT NULL);
DECLARE @k int = 0, @v varbinary(max), @i int;
WHILE @k < 3
BEGIN
	SET @v = 0x;
	SET @i = 0;
	WHILE @i < 10
	BEGIN
		SET @v = @v + CRYPT_GEN_RANDOM(8000);
		SET @i += 1;
	END;
	INSERT INTO @values VALUES (@k, @v);
	SET @k += 1;
END;
INSERT INTO dbo.cs_rand_few
SELECT s.value, CASE WHEN s.value % 11 = 0 THEN NULL ELSE v.b END
FROM GENERATE_SERIES(1, 12) s JOIN @values v ON v.k = s.value % 3
OPTION (MAXDOP 1);
GO
DECLARE @r int = 1, @v varbinary(max), @i int;
WHILE @r <= 8
BEGIN
	SET @v = 0x;
	SET @i = 0;
	WHILE @i < 10
	BEGIN
		SET @v = @v + CRYPT_GEN_RANDOM(7000);
		SET @i += 1;
	END;
	INSERT INTO dbo.cs_rand_each VALUES (@r, CASE WHEN @r = 5 THEN NULL ELSE @v END);
	SET @r += 1;
END;
GO
ALTER INDEX cci ON dbo.cs_rand_few REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER INDEX cci ON dbo.cs_rand_each REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
CREATE TABLE dbo.cs_long (id int NOT NULL, v int NOT NULL, s varchar(max) NULL, n nvarchar(max) NULL,
	b varbinary(max) NULL, INDEX cci CLUSTERED COLUMNSTORE);
INSERT INTO dbo.cs_long SELECT value, 0, REPLICATE(CAST('c' AS varchar(max)), value * 40), N'short', 0x01
FROM GENERATE_SERIES(1, 300) OPTION (MAXDOP 1);
ALTER INDEX cci ON dbo.cs_long REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
-- The random bytes past a container's 64 KB frame, once; the rest compressible.
DECLARE @l TABLE (id int IDENTITY(1001, 1), len int NOT NULL);
INSERT INTO @l VALUES (0), (1), (100), (4000), (7900), (7990), (8000), (8001), (9000), (20000), (65536), (70000), (1200000);
DECLARE @r varbinary(max) = 0x, @i int = 0;
WHILE @i < 9
BEGIN
	SET @r = @r + CRYPT_GEN_RANDOM(8000);
	SET @i += 1;
END;
INSERT INTO dbo.cs_long
SELECT id, len, REPLICATE(CAST(CAST(id AS varchar(10)) + '.' AS varchar(max)), len / 5) + REPLICATE('x', len % 5),
	CASE WHEN len <= 70000 THEN REPLICATE(CAST(NCHAR(0x3042 + id % 50) AS nvarchar(max)), len / 2) END,
	CASE WHEN len = 70000 THEN CAST(LEFT(@r, 70000) AS varbinary(max)) WHEN len <= 9000 THEN CAST(LEFT(@r, len) AS varbinary(max)) END
FROM @l OPTION (MAXDOP 1);
INSERT INTO dbo.cs_long VALUES (2001, 0, NULL, NULL, NULL);
GO
SELECT * INTO dbo.cs_long_rows FROM dbo.cs_long;
SELECT * INTO dbo.cs_addcol_rows FROM dbo.cs_addcol;
SELECT * INTO dbo.cs_pk_rows FROM dbo.cs_pk;
SELECT * INTO dbo.cs_rand_few_rows FROM dbo.cs_rand_few;
SELECT * INTO dbo.cs_rand_each_rows FROM dbo.cs_rand_each;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_cs_more TO DISK = '$(DIR)/columnstore_more_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'columnstore_more_full';
GO
