-- Spec 086 PR 4: xml in a backup -- the stored MS-BINXML form read by the backup reader as TYPE mssql reads the
-- column (the server's text, CAST(x AS nvarchar(max))). Untyped documents and fragments of every node kind,
-- escapes, namespaces, whitespace, Unicode; lengths across the size-prefix widths; nesting to the limit; typed xml
-- under a schema collection (its atomic values stored typed, rendered in their canonical form); every storage form
-- (in row, off row, ROW, PAGE, sparse); values changed in place (.modify()); then xml_changes.sql's changes and a
-- differential (xml_over). Every version (xml is 2005's). Synthetic values only (T4).
SET NOCOUNT ON;
-- The xml methods (.modify()) need it, and sqlcmd sets it off.
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_xml') IS NOT NULL DROP DATABASE bak_xml;
GO
CREATE DATABASE bak_xml;
GO
USE bak_xml;
GO
-- 1. The untyped corpus: one document or fragment a row.
CREATE TABLE dbo.x_corpus (id int PRIMARY KEY, x xml NULL);
INSERT INTO dbo.x_corpus VALUES
	(1, '<a/>'), (2, '<a></a>'), (3, '<a>text</a>'), (4, '<a b="1" c="two"/>'),
	(5, '<a><b/><c>t</c><b/></a>'), (6, '<a>mixed <b>bold</b> tail</a>'),
	-- Escapes in text and in attributes, characters the server writes as references.
	(7, '<a>&lt;&gt;&amp;&quot;&apos;</a>'), (8, '<a v="&lt;&gt;&amp;&quot;&apos;"/>'),
	(9, '<a v="tab&#x9;nl&#xA;cr&#xD;"/>'), (10, '<a>line1&#xD;&#xA;line2&#xD;</a>'),
	(11, '<a>]]&gt; and ]]&gt;x</a>'), (12, '<a v=''single "inner"''/>'),
	-- CDATA (kept as text), comments, processing instructions, the declaration (dropped).
	(13, '<a><![CDATA[<raw> & stuff]]></a>'), (14, '<a><!-- a comment --><b/><!----></a>'),
	(15, '<?pi target data?><a/>'), (16, '<a><?pi2?><?pi3  spaced  data ?></a>'),
	(17, '<?xml version="1.0"?><a/>'), (18, '<!-- top --><a/><!-- after -->'),
	-- Namespaces: prefixed, default, undeclared, redeclared, on attributes, the xml prefix.
	(19, '<p:a xmlns:p="urn:p"><p:b/></p:a>'), (20, '<a xmlns="urn:d"><b/></a>'),
	(21, '<a xmlns="urn:d"><b xmlns=""/></a>'), (22, '<a xmlns:p="urn:p" xmlns:q="urn:q" p:x="1" q:y="2"/>'),
	(23, '<a xmlns:p="urn:p"><b xmlns:p="urn:other"><p:c/></b><p:d/></a>'),
	(24, '<a xmlns:p="urn:p" xmlns:unused="urn:u"><p:b xmlns:p="urn:p"/></a>'),
	(25, '<a xml:lang="en" xml:space="preserve">  spaced  </a>'),
	-- Whitespace: insignificant text dropped, kept under xml:space.
	(26, '<a>  <b/>  </a>'), (27, '<a xml:space="preserve">  <b/>  </a>'), (28, '<a> lead and trail </a>'),
	-- Unicode in text, names, attribute values; non-BMP.
	(29, N'<a>é日本語😀Ω</a>'), (30, N'<日本 属性="値😀">テキスト</日本>'), (31, N'<a v="é"/>'),
	-- Fragments (CONTENT): text alone, several roots, text around elements, empty.
	(32, 'text only'), (33, '<a/><b/>text'), (34, 'before<a/>after'), (35, ''), (36, NULL),
	(37, '<a>&#x20AC;&#169;&#xA0;</a>'), (38, '<a b="" c=" "/>'), (39, '<a><b><c><d/></c></b></a>');
-- A declaration naming an encoding, in a varchar value (in the nvarchar list above it could not switch to it).
INSERT INTO dbo.x_corpus VALUES (40, CAST('<?xml version="1.0" encoding="utf-8" standalone="yes"?><a>declared</a>' AS varchar(200)));
-- Text across the size-prefix widths, around each edge, in an element and in an attribute.
INSERT INTO dbo.x_corpus SELECT 100 + v.n, CONCAT('<a>', REPLICATE(CAST('s' AS varchar(max)), v.n), '</a>')
FROM (VALUES (0), (1), (126), (127), (128), (129), (16382), (16383), (16384), (16385), (70000)) v(n);
INSERT INTO dbo.x_corpus SELECT 120 + v.n, CONCAT('<a v="', REPLICATE(CAST('s' AS varchar(max)), v.n), '"/>')
FROM (VALUES (1), (127), (128), (16384)) v(n);
-- Long names, many attributes, many distinct names (the name table).
INSERT INTO dbo.x_corpus SELECT 200 + v.n, CONCAT('<', REPLICATE(CAST('n' AS varchar(max)), v.n), '/>')
FROM (VALUES (1), (127), (128), (1000)) v(n);
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.x_corpus SELECT 1300, CONCAT('<a ', STRING_AGG(CONCAT('at', i, '="', i, '"'), ' '), '/>') FROM n;
WITH n AS (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.x_corpus SELECT 1301, CONCAT('<r>', STRING_AGG(CAST(CONCAT('<e', i, '>', i, '</e', i, '>') AS varchar(max)), ''), '</r>') FROM n;
-- Nesting to the limit: 128 levels, the text node one of them (127 elements around a text; 128 empty ones).
INSERT INTO dbo.x_corpus SELECT 300 + v.n, CONCAT(REPLICATE(CAST('<e>' AS varchar(max)), v.n), 'x', REPLICATE(CAST('</e>' AS varchar(max)), v.n))
FROM (VALUES (1), (32), (64), (126), (127)) v(n);
INSERT INTO dbo.x_corpus SELECT 428, CONCAT(REPLICATE(CAST('<e>' AS varchar(max)), 127), '<f/>', REPLICATE(CAST('</e>' AS varchar(max)), 127));
-- Documents FOR XML makes (typed by the server, not parsed from text).
INSERT INTO dbo.x_corpus SELECT 400, (SELECT TOP (50) name, object_id, type_desc FROM sys.all_objects ORDER BY object_id FOR XML PATH('o'), ROOT('objs'), TYPE);
INSERT INTO dbo.x_corpus SELECT 401, (SELECT 1 AS [@a], 'x' AS [b], NULL AS [c], CAST(1.5 AS decimal(5, 2)) AS [d], CAST('2024-01-02T03:04:05.123' AS datetime2(3)) AS [e] FOR XML PATH('r'), TYPE);
INSERT INTO dbo.x_corpus SELECT 402, (SELECT 0x0102FF AS bin, CAST(1e300 AS float) AS f, N'é' AS s FOR XML RAW, BINARY BASE64, TYPE);
GO
-- 2. Typed xml: a schema collection, its atomic values stored typed.
CREATE XML SCHEMA COLLECTION dbo.xsc AS N'<xs:schema xmlns:xs="http://www.w3.org/2001/XMLSchema"
	targetNamespace="urn:t" xmlns="urn:t" elementFormDefault="qualified">
	<xs:simpleType name="ints"><xs:list itemType="xs:int"/></xs:simpleType>
	<xs:simpleType name="color"><xs:restriction base="xs:string"><xs:enumeration value="red"/><xs:enumeration value="green"/></xs:restriction></xs:simpleType>
	<xs:element name="r"><xs:complexType><xs:sequence>
		<xs:element name="i" type="xs:int" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="l" type="xs:long" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="ub" type="xs:unsignedByte" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="ul" type="xs:unsignedLong" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="n" type="xs:integer" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="d" type="xs:decimal" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="f" type="xs:double" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="fl" type="xs:float" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="b" type="xs:boolean" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="dt" type="xs:dateTime" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="da" type="xs:date" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="t" type="xs:time" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="du" type="xs:duration" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="b64" type="xs:base64Binary" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="hex" type="xs:hexBinary" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="s" type="xs:string" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="tok" type="xs:token" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="uri" type="xs:anyURI" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="q" type="xs:QName" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="li" type="ints" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="c" type="color" minOccurs="0" maxOccurs="unbounded"/>
		<xs:element name="any" minOccurs="0" maxOccurs="unbounded"><xs:complexType mixed="true"><xs:sequence>
			<xs:any processContents="skip" minOccurs="0" maxOccurs="unbounded"/></xs:sequence></xs:complexType></xs:element>
	</xs:sequence>
	<xs:attribute name="ai" type="xs:int"/><xs:attribute name="ad" type="xs:dateTime"/><xs:attribute name="ab" type="xs:boolean"/>
	<xs:attribute name="af" type="xs:double"/><xs:attribute name="as" type="xs:string"/>
	</xs:complexType></xs:element>
</xs:schema>';
GO
CREATE TABLE dbo.x_typed (id int PRIMARY KEY, x xml(CONTENT dbo.xsc) NULL);
CREATE TABLE dbo.x_typed_doc (id int PRIMARY KEY, x xml(DOCUMENT dbo.xsc) NOT NULL);
INSERT INTO dbo.x_typed VALUES
	(1, '<r xmlns="urn:t"><i>0</i><i>-2147483648</i><i>2147483647</i><i>+007</i></r>'),
	(2, '<r xmlns="urn:t"><l>-9223372036854775808</l><l>9223372036854775807</l><ub>0</ub><ub>255</ub><ul>18446744073709551615</ul></r>'),
	(3, '<r xmlns="urn:t"><n>1234567890123456789012345678</n><n>-0</n></r>'),
	(4, '<r xmlns="urn:t"><d>0</d><d>1.50</d><d>-0.0001</d><d>1234567890123456789.123456789</d><d>+.5</d><d>100</d></r>'),
	(5, '<r xmlns="urn:t"><f>0</f><f>-0</f><f>1</f><f>1.5</f><f>1E300</f><f>-1.5E-300</f><f>INF</f><f>-INF</f><f>0.1</f><f>123456789012</f></r>'),
	(6, '<r xmlns="urn:t"><fl>0.1</fl><fl>3.4028235E38</fl><fl>1.1754944E-38</fl><fl>-INF</fl></r>'),
	(7, '<r xmlns="urn:t"><b>true</b><b>false</b><b>1</b><b>0</b></r>'),
	(8, '<r xmlns="urn:t"><dt>2024-01-02T03:04:05Z</dt><dt>2024-01-02T03:04:05.1234567+05:30</dt><dt>0001-01-01T00:00:00Z</dt><dt>9999-12-31T23:59:59.9999999Z</dt><dt>2024-06-30T12:00:00-08:00</dt></r>'),
	(9, '<r xmlns="urn:t"><da>2024-01-02Z</da><da>2024-01-02+01:00</da><t>03:04:05Z</t><t>23:59:59.9999999-02:00</t></r>'),
	(10, '<r xmlns="urn:t"><du>P1Y2M3DT4H5M6.7S</du><du>-PT0S</du><du>P0D</du></r>'),
	(11, '<r xmlns="urn:t"><b64>AQL/</b64><b64></b64><hex>01ff</hex><hex>ABCDEF</hex></r>'),
	(12, '<r xmlns="urn:t"><s>  spaced  text  </s><s></s><tok>  a   b  </tok><uri>http://example.com/a b</uri></r>'),
	(13, '<r xmlns="urn:t" xmlns:p="urn:p"><q>p:local</q><li>1 2   3</li><li></li><c>red</c></r>'),
	(14, '<r xmlns="urn:t" ai="42" ad="2024-01-02T03:04:05Z" ab="1" af="1.25E2" as="a &amp; b"/>'),
	(15, '<r xmlns="urn:t"><any>mixed <x a="1">inner</x> text</any></r>'),
	(16, '<r xmlns="urn:t"/><r xmlns="urn:t"><i>1</i></r>'),
	(17, NULL),
	-- The renderings of a double and a float at their switch points (1e-6, 1e6) and precision; dates without a zone
	-- (the forms without an offset); a date and a time carried across midnight by their offset.
	(18, '<r xmlns="urn:t"><f>0.3333333333333333</f><f>0.6666666666666666</f><f>1000000</f><f>999999.5</f><f>0.000001</f><f>0.0000001</f><f>0.000001234</f><f>123456789.123456789</f><f>1E15</f><f>1E16</f><f>9007199254740993</f><f>1.7976931348623157E308</f><f>2.2250738585072014E-308</f><f>12345.678901234567</f><f>-2.5E-10</f></r>'),
	(19, '<r xmlns="urn:t"><fl>0.33333334</fl><fl>16777217</fl><fl>0.000001</fl><fl>1000000</fl><fl>123.456</fl><fl>1.5E-7</fl><fl>-3.25E10</fl></r>'),
	(20, '<r xmlns="urn:t"><dt>2024-01-02T03:04:05</dt><dt>2024-01-02T03:04:05.5</dt><da>2024-01-02</da><t>03:04:05.25</t></r>'),
	(21, '<r xmlns="urn:t"><dt>2024-01-02T23:30:00-02:00</dt><dt>2024-01-01T00:30:00+14:00</dt><da>2024-12-31-05:00</da><da>2024-01-01+14:00</da><t>23:30:00+05:00</t><t>00:15:00-14:00</t></r>'),
	-- The type's significant digits between 1e-6 and 1e-4, where a decimal form of fixed digits would lose them.
	(23, '<r xmlns="urn:t"><f>1.23456789012345E-5</f><f>0.0000333333333333333</f><f>9.87654321E-5</f><f>0.00012345678901234567</f><f>0.000099999999999999999</f><fl>1.234567E-5</fl><fl>3.333333E-5</fl><fl>0.0001234567</fl><fl>9.999999E-5</fl></r>'),
	(22, '<r xmlns="urn:t" ad="2024-02-29T12:00:00" af="-0.0" ai="-7"><i>-1</i><l>0</l><ub>7</ub><ul>0</ul><n>-12345678901234567890</n><d>-1234567890.0987654321</d></r>');
INSERT INTO dbo.x_typed_doc VALUES (1, '<r xmlns="urn:t"><i>1</i><s>doc</s></r>'),
	(2, '<r xmlns="urn:t" ai="-1"><f>2.5</f><dt>2024-01-02T00:00:00Z</dt></r>');
GO
-- 3. Storage forms: many rows over many pages in row; off row (large value types out of row); documents past a
-- page; ROW and PAGE compressed rows (the LOB pointers in CD records); a sparse xml column.
CREATE TABLE dbo.x_rows (id int PRIMARY KEY, x xml NOT NULL);
WITH n AS (SELECT TOP (3000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.x_rows SELECT i, CONCAT('<row id="', i, '"><v>', i * 7, '</v><s>', REPLICATE('x', i % 50), '</s></row>') FROM n;
CREATE TABLE dbo.x_out (id int PRIMARY KEY, x xml NULL);
EXEC sp_tableoption 'dbo.x_out', 'large value types out of row', 1;
INSERT INTO dbo.x_out SELECT id, x FROM dbo.x_corpus WHERE id < 40 OR id IN (111, 1301);
CREATE TABLE dbo.x_big (id int PRIMARY KEY, x xml NOT NULL);
WITH n AS (SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.x_big SELECT 1, CONCAT('<big>', STRING_AGG(CAST(CONCAT('<i n="', i, '">', N'значение ', i, '</i>') AS nvarchar(max)), ''), '</big>') FROM n;
INSERT INTO dbo.x_big SELECT 2, CONCAT('<t>', REPLICATE(CAST(N'é' AS nvarchar(max)), 300000), '</t>');
CREATE TABLE dbo.x_row (id int PRIMARY KEY, v int NOT NULL, x xml NULL) WITH (DATA_COMPRESSION = ROW);
INSERT INTO dbo.x_row SELECT id, id, x FROM dbo.x_corpus;
CREATE TABLE dbo.x_page (id int PRIMARY KEY, v int NOT NULL, x xml NULL) WITH (DATA_COMPRESSION = PAGE);
INSERT INTO dbo.x_page SELECT id, id % 3, x FROM dbo.x_rows;
CREATE TABLE dbo.x_sparse (id int PRIMARY KEY, v int NULL, x xml SPARSE NULL);
INSERT INTO dbo.x_sparse VALUES (1, 1, '<s/>'), (2, NULL, NULL), (3, 3, '<s a="1">text</s>');
GO
-- 4. Values changed in place: .modify() inserting, replacing and deleting nodes; a column added later.
CREATE TABLE dbo.x_mod (id int PRIMARY KEY, x xml NOT NULL);
INSERT INTO dbo.x_mod VALUES (1, '<a><b>1</b><c/></a>'), (2, '<a><b>1</b><c/></a>'), (3, '<a><b>1</b><c/></a>'),
	(4, '<a><b>1</b><c/></a>'), (5, '<a v="1"/>');
UPDATE dbo.x_mod SET x.modify('insert <d>new</d> as last into (/a)[1]') WHERE id = 1;
UPDATE dbo.x_mod SET x.modify('replace value of (/a/b/text())[1] with "changed"') WHERE id = 2;
UPDATE dbo.x_mod SET x.modify('delete /a/c') WHERE id = 3;
UPDATE dbo.x_mod SET x.modify('insert attribute z {"added"} into (/a)[1]') WHERE id = 4;
UPDATE dbo.x_mod SET x.modify('replace value of (/a/@v)[1] with "2"') WHERE id = 5;
UPDATE dbo.x_typed SET x.modify('declare default element namespace "urn:t"; replace value of (/r/i)[1] with xs:int(99)') WHERE id = 1;
CREATE TABLE dbo.x_added (id int PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.x_added SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1 FROM sys.all_objects;
ALTER TABLE dbo.x_added ADD xn xml NULL;
INSERT INTO dbo.x_added (id, v, xn) VALUES (1000, 2, '<after/>');
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_xml TO DISK = '$(DIR)/xml_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'xml_full';
GO
-- 5 is xml_changes.sql's, which generate.sh runs after the golden catalog of xml_full.
