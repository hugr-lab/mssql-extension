-- xml_compression's changes after its full, then a differential: a compressed value changed, one row deleted, one added;
-- xc_off compressed again, its values as they are.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_xml_compression;
GO
UPDATE dbo.xc_key SET x.modify('insert <new/> as last into (/r)[1]') WHERE id = 6;
UPDATE dbo.xc_key SET what = 'xml as it was' WHERE id = 8;
DELETE FROM dbo.xc_key WHERE id = 7;
INSERT INTO dbo.xc_key SELECT 20, 'added', x FROM dbo.src WHERE id = 10;
ALTER TABLE dbo.xc_off REBUILD WITH (XML_COMPRESSION = ON);
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_xml_compression TO DISK = '$(DIR)/xml_compression_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL,
	NAME = 'xml_compression_diff';
GO
