-- Spec 100: how SQL Server converts every BMP code point into a code page (nvarchar -> varchar), per collation:
-- exact (round-trips), best fit (another character), '?' (0x3F, the code point not '?'), and the double-byte ones
-- among the exact. Run on any database of SQL Server 2017 or later (STRING_AGG; the UTF-8 probe at the end only from
-- 2019): sqlcmd -y 0 -i conversion_classes.sql. Measured on SQL Server 2022 (16.0.4305.5), 2026-12-10; the results
-- are the spec's table.
SET NOCOUNT ON;
IF OBJECT_ID('tempdb..#cp') IS NOT NULL DROP TABLE #cp;
SELECT TOP (65536) CAST(ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) - 1 AS int) AS cp INTO #cp
FROM sys.all_columns a CROSS JOIN sys.all_columns b;
DELETE FROM #cp WHERE cp BETWEEN 55296 AND 57343;  -- surrogates
DECLARE @c TABLE (collation sysname, code_page int);
INSERT INTO @c VALUES
 ('SQL_Latin1_General_CP1_CI_AS', 1252), ('Latin1_General_100_CI_AS', 1252), ('SQL_Latin1_General_CP437_CI_AS', 437),
 ('SQL_Latin1_General_CP850_CI_AS', 850), ('Czech_100_CI_AS', 1250), ('Cyrillic_General_100_CI_AS', 1251),
 ('Greek_100_CI_AS', 1253), ('Turkish_100_CI_AS', 1254), ('Hebrew_100_CI_AS', 1255), ('Arabic_100_CI_AS', 1256),
 ('Estonian_100_CI_AS', 1257), ('Vietnamese_100_CI_AS', 1258), ('Thai_100_CI_AS', 874), ('Japanese_XJIS_140_CI_AS', 932),
 ('Chinese_PRC_90_CI_AS', 936), ('Korean_100_CI_AS', 949), ('Chinese_Taiwan_Stroke_90_CI_AS', 950);
DECLARE @r TABLE (collation sysname, code_page int, exact int, question int, best_fit int, multi_byte int, ex nvarchar(200));
DECLARE @name sysname, @page int, @sql nvarchar(max);
DECLARE k CURSOR LOCAL FAST_FORWARD FOR SELECT collation, code_page FROM @c;
OPEN k; FETCH NEXT FROM k INTO @name, @page;
WHILE @@FETCH_STATUS = 0
BEGIN
	SET @sql = N'
	WITH t AS (SELECT cp, CONVERT(varbinary(8), CONVERT(varchar(8), NCHAR(cp) COLLATE ' + @name + N')) AS b,
		CONVERT(varbinary(8), CONVERT(nvarchar(4), CONVERT(varchar(8), NCHAR(cp) COLLATE ' + @name + N'))) AS back
		FROM #cp)
	SELECT @e = SUM(CASE WHEN back = CONVERT(varbinary(8), NCHAR(cp)) THEN 1 ELSE 0 END),
		@q = SUM(CASE WHEN back <> CONVERT(varbinary(8), NCHAR(cp)) AND b = 0x3F THEN 1 ELSE 0 END),
		@f = SUM(CASE WHEN back <> CONVERT(varbinary(8), NCHAR(cp)) AND b <> 0x3F THEN 1 ELSE 0 END),
		@m = SUM(CASE WHEN back = CONVERT(varbinary(8), NCHAR(cp)) AND DATALENGTH(b) > 1 THEN 1 ELSE 0 END),
		@x = (SELECT STRING_AGG(CONCAT(''U+'', FORMAT(cp, ''X4''), ''->'', CONVERT(varchar(20), b, 1)), '' '')
				WITHIN GROUP (ORDER BY cp)
			FROM (SELECT TOP (4) cp, b FROM t WHERE back <> CONVERT(varbinary(8), NCHAR(cp)) AND b <> 0x3F ORDER BY cp) f)
	FROM t;';
	DECLARE @e int, @q int, @f int, @m int, @x nvarchar(200);
	EXEC sp_executesql @sql, N'@e int OUTPUT, @q int OUTPUT, @f int OUTPUT, @m int OUTPUT, @x nvarchar(200) OUTPUT',
		@e OUTPUT, @q OUTPUT, @f OUTPUT, @m OUTPUT, @x OUTPUT;
	INSERT INTO @r VALUES (@name, @page, @e, @q, @f, @m, @x);
	FETCH NEXT FROM k INTO @name, @page;
END;
SELECT CONCAT(collation, '|', code_page, '|', exact, '|', question, '|', best_fit, '|', multi_byte, '|', ISNULL(ex, '')) FROM @r;
-- a supplementary character (two UTF-16 units: U+1F600) into code pages, and into UTF-8 from SQL Server 2019 (a batch
-- naming a UTF-8 collation does not compile before it, so that part is behind the version)
DECLARE @sup nvarchar(2) = CONVERT(nvarchar(2), 0x3DD800DE), @utf8 varchar(20) = '';
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 15
	EXEC sp_executesql N'SET @u = CONVERT(varchar(20), CONVERT(varbinary(8), CONVERT(varchar(8),
		@s COLLATE Latin1_General_100_CI_AS_SC_UTF8)), 1);', N'@s nvarchar(2), @u varchar(20) OUTPUT', @sup, @utf8 OUTPUT;
SELECT CONCAT('supplementary|', CONVERT(varchar(20), CONVERT(varbinary(8), CONVERT(varchar(8), @sup COLLATE Latin1_General_100_CI_AS)), 1), '|',
	CONVERT(varchar(20), CONVERT(varbinary(8), CONVERT(varchar(8), @sup COLLATE Japanese_XJIS_140_CI_AS)), 1), '|',
	@utf8);
