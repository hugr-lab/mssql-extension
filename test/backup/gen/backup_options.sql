-- The options of BACKUP that may change the file's layout, one at a time against a baseline (review of the
-- BLOCKSIZE finding, 2026-11-29: a BACKUP TO URL writes 64 KB blocks, and the container reader assumed 4 KB).
-- Every set is COPY_ONLY but the base full and the differential over it, so the differential's base is
-- known. A BACKUP the server refuses is recorded in opt_control.dbo.refused (its number and message), not
-- an error of the script: what the server accepts is the question.
--   opt_bs<n>_x         compressed, BLOCKSIZE = n for every size the server takes (512 .. 65536)
--   opt_bs<n>_plain     neither compressed nor encrypted, at 512 and 65536
--   opt_bs24576_x       a size that is not a power of two (refused, expected)
--   opt_mts<n>_x/_plain MAXTRANSFERSIZE = 64 KB / 4 MB
--   opt_buf2_x          BUFFERCOUNT = 2
--   opt_names_x         MEDIANAME / MEDIADESCRIPTION / NAME / DESCRIPTION, long and non-ASCII
--   opt_nochecksum_x    NO_CHECKSUM
--   opt_stripe64k_x     three families at BLOCKSIZE = 65536
--   opt_mirror_x        MIRROR TO (two copies of one media set)
--   opt_diff64k_x       a differential at BLOCKSIZE = 65536 over opt_base
--   opt_log64k_x        a log backup at BLOCKSIZE = 65536
--   opt_zstd_<level>    ZSTD at LEVEL = LOW / MEDIUM / HIGH, and at BLOCKSIZE = 65536 (2025)
SET NOCOUNT ON;
GO
IF DB_ID('bak_options') IS NOT NULL DROP DATABASE bak_options;
IF DB_ID('opt_control') IS NOT NULL DROP DATABASE opt_control;
GO
CREATE DATABASE opt_control;
GO
CREATE TABLE opt_control.dbo.refused (set_name sysname NOT NULL, number int NOT NULL, message nvarchar(2048) NOT NULL);
GO
CREATE DATABASE bak_options;
ALTER DATABASE bak_options SET RECOVERY FULL;
GO
USE bak_options;
GO
-- A heap, a clustered table and values stored off row: a few MB, so a 64 KB layout has many blocks.
CREATE TABLE dbo.heap (id int NOT NULL, v varchar(200) NOT NULL, n numeric(18, 4) NOT NULL);
CREATE TABLE dbo.keyed (id int NOT NULL PRIMARY KEY, v nvarchar(100) NOT NULL, d datetime2 NOT NULL);
CREATE TABLE dbo.lobs (id int NOT NULL PRIMARY KEY, b varchar(max) NOT NULL);
GO
WITH n AS (SELECT TOP (40000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.heap SELECT i, REPLICATE(CONCAT('h', i % 97), 10), i * 1.25 FROM n;
WITH n AS (SELECT TOP (40000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.keyed SELECT i, CONCAT(N'k ', i, N' ÄÖ €'), DATEADD(second, i, '2026-01-01') FROM n;
WITH n AS (SELECT TOP (200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.lobs SELECT i, REPLICATE(CONVERT(varchar(max), CONCAT('lob', i, '-')), 3000) FROM n;
GO
CREATE PROCEDURE dbo.opt_backup @set sysname, @with nvarchar(max), @kind nvarchar(20) = N'DATABASE',
	@to nvarchar(max) = NULL AS
BEGIN
	DECLARE @sql nvarchar(max) = N'BACKUP ' + @kind + N' bak_options TO '
		+ COALESCE(@to, N'DISK = ''$(DIR)/' + @set + N'.bak''') + N' WITH FORMAT, INIT, ' + @with
		+ N', NAME = ''' + @set + N'''';
	BEGIN TRY
		EXEC (@sql);
	END TRY
	BEGIN CATCH
		INSERT INTO opt_control.dbo.refused VALUES (@set, ERROR_NUMBER(), ERROR_MESSAGE());
	END CATCH
END
GO
DECLARE @major int = CAST(SERVERPROPERTY('ProductMajorVersion') AS int);
DECLARE @x nvarchar(100) = CASE WHEN @major >= 16 THEN N'COMPRESSION (ALGORITHM = MS_XPRESS)' ELSE N'COMPRESSION' END;
EXEC dbo.opt_backup N'opt_base', @x;
DECLARE @bs TABLE (n int);
INSERT INTO @bs VALUES (512), (1024), (2048), (4096), (8192), (16384), (32768), (65536), (24576);
DECLARE @n int, @set sysname, @with nvarchar(max);
DECLARE c CURSOR LOCAL FAST_FORWARD FOR SELECT n FROM @bs;
OPEN c;
FETCH NEXT FROM c INTO @n;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @set = CONCAT(N'opt_bs', @n, N'_x');
	SET @with = CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', BLOCKSIZE = ', @n);
	EXEC dbo.opt_backup @set, @with;
	FETCH NEXT FROM c INTO @n;
END
CLOSE c;
DEALLOCATE c;
EXEC dbo.opt_backup N'opt_bs512_plain', N'COPY_ONLY, CHECKSUM, NO_COMPRESSION, BLOCKSIZE = 512';
EXEC dbo.opt_backup N'opt_bs65536_plain', N'COPY_ONLY, CHECKSUM, NO_COMPRESSION, BLOCKSIZE = 65536';
SET @with = CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', MAXTRANSFERSIZE = 65536');
EXEC dbo.opt_backup N'opt_mts64k_x', @with;
SET @with = CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', MAXTRANSFERSIZE = 4194304');
EXEC dbo.opt_backup N'opt_mts4m_x', @with;
EXEC dbo.opt_backup N'opt_mts4m_plain', N'COPY_ONLY, CHECKSUM, NO_COMPRESSION, MAXTRANSFERSIZE = 4194304';
SET @with = CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', BUFFERCOUNT = 2');
EXEC dbo.opt_backup N'opt_buf2_x', @with;
SET @with = CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', MEDIANAME = N''Ménage à trois — 媒体 ', REPLICATE(N'm', 100),
	N''', MEDIADESCRIPTION = N''Beschreibung äöü ', REPLICATE(N'd', 200), N''', DESCRIPTION = N''Sätze ',
	REPLICATE(N's', 200), N'''');
EXEC dbo.opt_backup N'opt_names_x', @with;
SET @with = CONCAT(N'COPY_ONLY, NO_CHECKSUM, ', @x);
EXEC dbo.opt_backup N'opt_nochecksum_x', @with;
SET @with = CONCAT(N'COPY_ONLY, CHECKSUM, ', @x, N', BLOCKSIZE = 65536');
EXEC dbo.opt_backup N'opt_stripe64k_x', @with, N'DATABASE',
	N'DISK = ''$(DIR)/opt_stripe64k_x_1.bak'', DISK = ''$(DIR)/opt_stripe64k_x_2.bak'', DISK = ''$(DIR)/opt_stripe64k_x_3.bak''';
SET @with = CONCAT(N'COPY_ONLY, CHECKSUM, ', @x);
EXEC dbo.opt_backup N'opt_mirror_x', @with, N'DATABASE',
	N'DISK = ''$(DIR)/opt_mirror_x.bak'' MIRROR TO DISK = ''$(DIR)/opt_mirror_x_copy.bak''';
GO
-- Changes, then the differential (over opt_base) and a log backup, each in 64 KB blocks.
UPDATE bak_options.dbo.keyed SET v = CONCAT(v, N' changed') WHERE id % 10 = 0;
INSERT INTO bak_options.dbo.heap SELECT id + 100000, v, n FROM bak_options.dbo.heap WHERE id <= 5000;
GO
DECLARE @major int = CAST(SERVERPROPERTY('ProductMajorVersion') AS int);
DECLARE @x nvarchar(100) = CASE WHEN @major >= 16 THEN N'COMPRESSION (ALGORITHM = MS_XPRESS)' ELSE N'COMPRESSION' END;
DECLARE @with nvarchar(max) = CONCAT(N'DIFFERENTIAL, CHECKSUM, ', @x, N', BLOCKSIZE = 65536');
EXEC bak_options.dbo.opt_backup N'opt_diff64k_x', @with;
SET @with = CONCAT(N'CHECKSUM, ', @x, N', BLOCKSIZE = 65536');
EXEC bak_options.dbo.opt_backup N'opt_log64k_x', @with, N'LOG', N'DISK = ''$(DIR)/opt_log64k_x.trn''';
IF @major >= 17
BEGIN
	EXEC bak_options.dbo.opt_backup N'opt_zstd_low', N'COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = ZSTD, LEVEL = LOW)';
	EXEC bak_options.dbo.opt_backup N'opt_zstd_medium', N'COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = ZSTD, LEVEL = MEDIUM)';
	EXEC bak_options.dbo.opt_backup N'opt_zstd_high', N'COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = ZSTD, LEVEL = HIGH)';
	EXEC bak_options.dbo.opt_backup N'opt_zstd_bs65536',
		N'COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = ZSTD), BLOCKSIZE = 65536';
END
GO
SELECT set_name, number, message FROM opt_control.dbo.refused ORDER BY set_name;
GO
