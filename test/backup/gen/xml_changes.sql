-- Spec 086 PR 4: the xml fixture's second stage (generate.sh runs it after xml.sql and the golden catalog of
-- xml_full): documents replaced, changed in place again, set to NULL and back, rows inserted and deleted, then a
-- differential over the full (xml_diff, paired as xml_over).
SET NOCOUNT ON;
-- The xml methods (.modify()) need it, and sqlcmd sets it off.
SET QUOTED_IDENTIFIER ON;
GO
USE bak_xml;
GO
-- 5. Changes in every table.
UPDATE dbo.x_corpus SET x = '<replaced/>' WHERE id IN (1, 15, 1301);
UPDATE dbo.x_corpus SET x = NULL WHERE id = 11;
UPDATE dbo.x_corpus SET x = '<was_null/>' WHERE id = 36;
UPDATE dbo.x_rows SET x.modify('replace value of (/row/v/text())[1] with "changed"') WHERE id % 50 = 0;
DELETE FROM dbo.x_rows WHERE id BETWEEN 700 AND 760;
INSERT INTO dbo.x_rows VALUES (5001, '<new a="1"/>'), (5002, '<new/>');
UPDATE dbo.x_mod SET x.modify('insert <e/> as first into (/a)[1]') WHERE id = 1;
UPDATE dbo.x_typed SET x.modify('declare default element namespace "urn:t"; replace value of (/r/f)[1] with xs:double(7.5)') WHERE id = 5;
UPDATE dbo.x_added SET xn = '<set/>' WHERE id % 30 = 0;
UPDATE dbo.x_page SET x = '<page changed="1"/>' WHERE id % 97 = 0;
UPDATE dbo.x_big SET x.modify('insert <tail/> as last into (/big)[1]') WHERE id = 1;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_xml TO DISK = '$(DIR)/xml_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'xml_diff';
GO
