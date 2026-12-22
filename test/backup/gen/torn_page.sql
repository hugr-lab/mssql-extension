-- The torn_page fixture: a database under PAGE_VERIFY TORN_PAGE_DETECTION. The server writes two bits of its own over the
-- end of every 512-byte sector but the first of a page and keeps what stood there in the page's header; its backup, a
-- compressed one too, carries the page like that. torn_before's pages were written under CHECKSUM, before the option was
-- switched, and some of them again after. Every table's bytes are a hash of its id, so any bit changed shows.
-- Synthetic rows only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_torn') IS NOT NULL DROP DATABASE bak_torn;
GO
CREATE DATABASE bak_torn;
GO
ALTER DATABASE bak_torn SET RECOVERY FULL;
ALTER DATABASE bak_torn SET PAGE_VERIFY CHECKSUM;
GO
USE bak_torn;
GO
CREATE TABLE dbo.torn_before (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, b binary(32) NOT NULL);
CREATE TABLE dbo.torn_key (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, b binary(32) NOT NULL);
CREATE TABLE dbo.torn_heap (id int NOT NULL, v bigint NOT NULL, b binary(32) NOT NULL);
CREATE TABLE dbo.torn_page (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, b binary(32) NOT NULL) WITH (DATA_COMPRESSION = PAGE);
CREATE TABLE dbo.torn_cs (id int NOT NULL, v bigint NOT NULL, b binary(32) NOT NULL, INDEX cci CLUSTERED COLUMNSTORE);
CREATE TABLE dbo.torn_lob (id int NOT NULL PRIMARY KEY, s varchar(max) NOT NULL);
SELECT TOP 3000 CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS id INTO #n FROM sys.all_columns a CROSS JOIN sys.all_columns b;
INSERT dbo.torn_before SELECT id, CONVERT(bigint, id) * 1000003, HASHBYTES('SHA2_256', CONVERT(varchar(12), id)) FROM #n;
CHECKPOINT;
ALTER DATABASE bak_torn SET PAGE_VERIFY TORN_PAGE_DETECTION;
INSERT dbo.torn_key SELECT * FROM dbo.torn_before;
INSERT dbo.torn_heap SELECT * FROM dbo.torn_before;
INSERT dbo.torn_page SELECT * FROM dbo.torn_before;
INSERT dbo.torn_cs SELECT * FROM dbo.torn_before;
INSERT dbo.torn_lob SELECT id, REPLICATE(CONVERT(varchar(max), CONVERT(varchar(12), id) + '.'), 6000) FROM #n WHERE id <= 40;
ALTER INDEX cci ON dbo.torn_cs REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
UPDATE dbo.torn_before SET v = -v WHERE id <= 500;
CHECKPOINT;
GO
BACKUP DATABASE bak_torn TO DISK = '$(DIR)/torn_plain.bak' WITH FORMAT, INIT, NO_COMPRESSION, COPY_ONLY, NAME = 'torn_plain';
BACKUP DATABASE bak_torn TO DISK = '$(DIR)/torn_full.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'torn_full';
GO
