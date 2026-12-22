-- The xml_compression fixture (table_kinds PR 3, owner 2026-12-21): xml columns under XML_COMPRESSION = ON (2022 on), the
-- values of dbo.src -- NULL, empty, ones too small to gain, repeats, hashes, 160 KB and more, Unicode -- in a heap, a
-- keyed table with a compressed primary XML index, a ROW and a PAGE table, a table compressed when it holds rows, one
-- compressed and put back, one of two partitions compressed. Synthetic values only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
CREATE DATABASE bak_xml_compression;
GO
ALTER DATABASE bak_xml_compression SET RECOVERY SIMPLE;
GO
USE bak_xml_compression;
GO
CREATE TABLE dbo.src (id int NOT NULL PRIMARY KEY, what varchar(30) NOT NULL, x xml NULL);
INSERT INTO dbo.src VALUES (1, 'null', NULL), (2, 'empty', N''), (3, 'tiny', N'<a/>'), (4, 'small', N'<r a="1"><b>text</b></r>'), (5, 'text only', N'just text'),
 (6, 'repeats', N'<r>' + REPLICATE(CAST(N'<item code="A1">same same</item>' AS nvarchar(max)), 20) + N'</r>'),
 (7, 'in row big', N'<r>' + REPLICATE(CAST(N'<item code="A1">same same</item>' AS nvarchar(max)), 120) + N'</r>'),
 (8, 'off row', N'<r>' + REPLICATE(CAST(N'<item code="A1">same same</item>' AS nvarchar(max)), 5000) + N'</r>');
INSERT INTO dbo.src SELECT 9, 'random', (SELECT CONVERT(varchar(64), HASHBYTES('SHA2_256', CAST(n AS varchar(10))), 2) AS h
	FROM (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_columns) t FOR XML RAW, ROOT('r'), TYPE);
INSERT INTO dbo.src SELECT 10, 'long', (SELECT n AS [@id], CONCAT('name ', n % 97) AS name, n * 0.25 AS price, DATEADD(minute, n, '2026-01-01') AS at
	FROM (SELECT TOP (4000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_columns a CROSS JOIN sys.all_columns b) t
	FOR XML PATH('o'), ROOT('r'), TYPE);
INSERT INTO dbo.src VALUES (11, 'unicode', N'<r é="ü">Привет 🙂 ' + REPLICATE(N'слово ', 50) + N'</r>');
INSERT INTO dbo.src SELECT 12, 'incompressible', CAST(N'<r>' + STRING_AGG(CAST(NCHAR(256 + CAST(CAST(HASHBYTES('MD5', CAST(n AS varchar(10))) AS binary(3)) AS int) % 54000) AS nvarchar(max)), N'')
	WITHIN GROUP (ORDER BY n) + N'</r>' AS xml) FROM (SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_columns a CROSS JOIN sys.all_columns b) t;
INSERT INTO dbo.src SELECT 13, 'in part', CAST(REPLACE(CAST(x AS nvarchar(max)), N'</r>', REPLICATE(CAST(N'<item code="A1">same same</item>' AS nvarchar(max)), 2000) + N'</r>') AS xml)
	FROM dbo.src WHERE id = 12;
GO
CREATE TABLE dbo.xc_heap (id int NOT NULL, what varchar(30) NOT NULL, x xml NULL) WITH (XML_COMPRESSION = ON);
CREATE TABLE dbo.xc_key (id int NOT NULL PRIMARY KEY WITH (XML_COMPRESSION = ON), what varchar(30) NOT NULL, x xml NULL);
CREATE TABLE dbo.xc_row (id int NOT NULL PRIMARY KEY WITH (XML_COMPRESSION = ON, DATA_COMPRESSION = ROW), what varchar(30) NOT NULL, x xml NULL);
CREATE TABLE dbo.xc_page (id int NOT NULL PRIMARY KEY WITH (XML_COMPRESSION = ON, DATA_COMPRESSION = PAGE), what varchar(30) NOT NULL, x xml NULL);
CREATE TABLE dbo.xc_after (id int NOT NULL PRIMARY KEY, what varchar(30) NOT NULL, x xml NULL);
CREATE TABLE dbo.xc_off (id int NOT NULL PRIMARY KEY WITH (XML_COMPRESSION = ON), what varchar(30) NOT NULL, x xml NULL);
INSERT INTO dbo.xc_heap SELECT * FROM dbo.src; INSERT INTO dbo.xc_key SELECT * FROM dbo.src; INSERT INTO dbo.xc_row SELECT * FROM dbo.src;
INSERT INTO dbo.xc_page SELECT * FROM dbo.src; INSERT INTO dbo.xc_after SELECT * FROM dbo.src; INSERT INTO dbo.xc_off SELECT * FROM dbo.src;
ALTER TABLE dbo.xc_after REBUILD WITH (XML_COMPRESSION = ON);
ALTER TABLE dbo.xc_off REBUILD WITH (XML_COMPRESSION = OFF);
EXEC sp_tableoption 'dbo.xc_heap', 'large value types out of row', 0;
GO
CREATE PRIMARY XML INDEX px ON dbo.xc_key (x) WITH (XML_COMPRESSION = ON);
CREATE TABLE dbo.xc_part (id int NOT NULL, x xml NULL);
GO
CREATE PARTITION FUNCTION pf (int) AS RANGE RIGHT FOR VALUES (6);
CREATE PARTITION SCHEME ps AS PARTITION pf ALL TO ([PRIMARY]);
GO
DROP TABLE dbo.xc_part;
CREATE TABLE dbo.xc_part (id int NOT NULL, x xml NULL) ON ps (id) WITH (XML_COMPRESSION = ON ON PARTITIONS (2));
INSERT INTO dbo.xc_part SELECT id, x FROM dbo.src;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_xml_compression TO DISK = '$(DIR)/xml_compression_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'xml_compression_full';
GO
