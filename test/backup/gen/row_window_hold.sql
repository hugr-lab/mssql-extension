-- Spec 090 PR 4b: run while generate.sh holds row_window's backup inside its last data pass: each table's changes
-- committed (row_window.sql lists them). Each is in the tail, after the tables' pages' copies. PR 4c: page_window's
-- too (page_window_hold.sql, WINDOW_COMPRESSION PAGE), with the PAGE cases at the end.
SET NOCOUNT ON;
SET XACT_ABORT ON;
SET LOCK_TIMEOUT 60000;
GO
USE bak_$(WINDOW);
GO
WITH n AS (SELECT TOP (100) 5000 + ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
SELECT CAST(i AS int) AS i INTO #n FROM n;
-- r_c: E26's workload.
UPDATE dbo.r_c SET a = a + 1 WHERE k = 101;
UPDATE dbo.r_c SET a = a + 1, s = CONCAT(s, '-x'), n = 7 WHERE k = 102;
UPDATE dbo.r_c SET n = NULL WHERE k = 103;
DELETE FROM dbo.r_c WHERE k % 97 = 5;
INSERT INTO dbo.r_c SELECT i, i, CONCAT('s', i % 997), i FROM #n;
DELETE FROM dbo.r_c WHERE k = 200;
INSERT INTO dbo.r_c VALUES (200, 2, 'again', NULL);
BEGIN TRANSACTION;
UPDATE dbo.r_c SET a = -a WHERE k IN (301, 302);
DELETE FROM dbo.r_c WHERE k = 303;
INSERT INTO dbo.r_c VALUES (90001, 1, 'rolled back', NULL);
ROLLBACK;
UPDATE dbo.r_c SET s = REPLICATE('w', 40) WHERE k BETWEEN 400 AND 600;
-- r_vk: the same on a varchar key.
UPDATE dbo.r_vk SET a = a + 1 WHERE k = 'key-0101';
UPDATE dbo.r_vk SET a = a + 1, s = CONCAT(s, '-x'), n = 7 WHERE k = 'key-0102';
UPDATE dbo.r_vk SET n = NULL WHERE k = 'key-0103';
DELETE FROM dbo.r_vk WHERE a % 97 = 5;
INSERT INTO dbo.r_vk SELECT CONCAT('key-', i), i, CONCAT('s', i % 997), i FROM #n;
DELETE FROM dbo.r_vk WHERE k = 'key-0200';
INSERT INTO dbo.r_vk VALUES ('key-0200', 2, 'again', NULL);
BEGIN TRANSACTION;
UPDATE dbo.r_vk SET a = -a WHERE k IN ('key-0301', 'key-0302');
DELETE FROM dbo.r_vk WHERE k = 'key-0303';
INSERT INTO dbo.r_vk VALUES ('key-rolled', 1, 'rolled back', NULL);
ROLLBACK;
-- r_u: rows of one key told apart by their uniquifiers.
INSERT INTO dbo.r_u SELECT 7, i, CONCAT('dup', i) FROM #n WHERE i <= 5010;
DELETE FROM dbo.r_u WHERE a IN (29, 30, 5003);
UPDATE dbo.r_u SET s = CONCAT(s, '-x') WHERE k = 7;
-- r_split: rows between its keys, splitting its pages.
INSERT INTO dbo.r_split SELECT CONCAT(N'ключ-', RIGHT(CONCAT('00000', (i - 5000) * 10 + 5), 5)), i, REPLICATE(N'ж', 380) FROM #n WHERE i <= 5040;
-- r_h: rows grown past their page (forwarded), one of them grown again and one shortened, deletes, inserts.
UPDATE dbo.r_h SET s = REPLICATE(CONCAT('g', id % 10), 1500) WHERE id % 50 = 1;
UPDATE dbo.r_h SET s = REPLICATE('G', 3900) WHERE id = 51;
UPDATE dbo.r_h SET s = 'short' WHERE id = 101;
DELETE FROM dbo.r_h WHERE id % 50 = 4;
INSERT INTO dbo.r_h SELECT i, REPLICATE('n', 60), NULL FROM #n;
-- The key tables: a non-key column updated, rows deleted (ghosted), rows inserted (i 5001 on), and on k_varchar and
-- k_char a row deleted and inserted again with its key.
UPDATE dbo.k_varchar SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_varchar WHERE v % 50 = 17;
INSERT INTO dbo.k_varchar SELECT CONCAT('key-', i), i, CONCAT('note ', i) FROM #n WHERE i <= 5006;
DELETE FROM dbo.k_varchar WHERE k = 'key-60';
INSERT INTO dbo.k_varchar VALUES ('key-60', 6060, 'again');
UPDATE dbo.k_char SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_char WHERE v % 50 = 17;
INSERT INTO dbo.k_char SELECT CONCAT('c', i), i FROM #n WHERE i <= 5006;
DELETE FROM dbo.k_char WHERE k = 'c60';
INSERT INTO dbo.k_char VALUES ('c60', 6060);
UPDATE dbo.k_nvarchar SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_nvarchar WHERE v % 50 = 17;
INSERT INTO dbo.k_nvarchar SELECT CONCAT(N'ключ-', i), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_varbinary SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_varbinary WHERE v % 50 = 17;
INSERT INTO dbo.k_varbinary SELECT CASE WHEN i % 5 = 0 THEN CONVERT(varbinary(16), CONCAT('vb', i)) + 0x00 ELSE CONVERT(varbinary(16), CONCAT('vb', i)) END, i FROM #n WHERE i <= 5006;
UPDATE dbo.k_hierarchyid SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_hierarchyid WHERE v % 50 = 17;
INSERT INTO dbo.k_hierarchyid SELECT CAST(CONCAT('/', i % 17, '/', i, '/') AS hierarchyid), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_uniquifier_var SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_uniquifier_var WHERE v % 50 = 17;
INSERT INTO dbo.k_uniquifier_var SELECT CASE WHEN i % 9 = 0 THEN NULL ELSE CONCAT('g', i % 13) END, i % 5, i FROM #n WHERE i <= 5006;
UPDATE dbo.k_nullable SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_nullable WHERE v % 50 = 17;
INSERT INTO dbo.k_nullable SELECT i * 3 - 400, i FROM #n WHERE i <= 5006;
UPDATE dbo.k_descending SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_descending WHERE v % 50 = 17;
INSERT INTO dbo.k_descending SELECT i % 6, i, i FROM #n WHERE i <= 5006;
UPDATE dbo.k_guid SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_guid WHERE v % 50 = 17;
INSERT INTO dbo.k_guid SELECT CAST(HASHBYTES('MD5', CONCAT('g', i)) AS uniqueidentifier), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_datetime2 SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_datetime2 WHERE v % 50 = 17;
INSERT INTO dbo.k_datetime2 SELECT DATEADD(NANOSECOND, (i % 97) * 100, DATEADD(SECOND, i * 7919, CAST('2001-01-01' AS datetime2(7)))), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_datetimeoffset SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_datetimeoffset WHERE v % 50 = 17;
INSERT INTO dbo.k_datetimeoffset SELECT TODATETIMEOFFSET(DATEADD(MINUTE, i * 37, CAST('1999-12-31 20:00' AS datetime2(7))), (i % 29 - 14) * 60), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_decimal SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_decimal WHERE v % 50 = 17;
INSERT INTO dbo.k_decimal SELECT (i - 150) * 12.3456, i FROM #n WHERE i <= 5006;
UPDATE dbo.k_money SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_money WHERE v % 50 = 17;
INSERT INTO dbo.k_money SELECT CAST((i - 150) * 1000.0001 AS money), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_float SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_float WHERE v % 50 = 17;
INSERT INTO dbo.k_float SELECT (i - 150) * 3141.59 * CASE WHEN i % 2 = 0 THEN 1e-5 ELSE 1e5 END, i FROM #n WHERE i <= 5006;
UPDATE dbo.k_datetime SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_datetime WHERE v % 50 = 17;
INSERT INTO dbo.k_datetime SELECT DATEADD(MILLISECOND, i * 3331, DATEADD(DAY, i * 101 - 20000, CAST('1900-01-01' AS datetime))), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_smalldatetime SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_smalldatetime WHERE v % 50 = 17;
INSERT INTO dbo.k_smalldatetime SELECT DATEADD(MINUTE, i * 17, DATEADD(DAY, i * 5, CAST('1950-01-01' AS smalldatetime))), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_date SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_date WHERE v % 50 = 17;
INSERT INTO dbo.k_date SELECT DATEADD(DAY, (i - 3000) * 1201, CAST('0001-01-01' AS date)), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_time SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_time WHERE v % 50 = 17;
INSERT INTO dbo.k_time SELECT DATEADD(NANOSECOND, i * 28700, DATEADD(SECOND, (i - 4000) * 27, CAST('00:00' AS time(7)))), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_binary SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_binary WHERE v % 50 = 17;
INSERT INTO dbo.k_binary SELECT CAST(i * 104729 AS binary(6)), i FROM #n WHERE i <= 5006;
UPDATE dbo.k_bits SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_bits WHERE v % 50 = 17;
INSERT INTO dbo.k_bits SELECT i % 2, i, (i / 2) % 2, i FROM #n WHERE i <= 5006;
UPDATE dbo.k_mixed SET v = v + 100000 WHERE v % 50 = 3;
DELETE FROM dbo.k_mixed WHERE v % 50 = 17;
INSERT INTO dbo.k_mixed SELECT i % 3, CONCAT(N'š', i % 7), DATEADD(MILLISECOND, i, CAST('2020-01-01' AS datetime2(3))),
	CAST(HASHBYTES('MD5', CONCAT('m', i)) AS uniqueidentifier), i FROM #n WHERE i <= 5006;
DROP TABLE #n;
GO
-- PAGE alone (spec 090 PR 4c): rows appended to r_c past its keys fill new pages, which the server compresses in the
-- tail (COMPRESSION_INFO Compress_Page); r_h's new rows land on pages with no CI, two of them grown past their page.
IF '$(WINDOW_COMPRESSION)' = 'PAGE'
BEGIN
	;WITH n AS (SELECT TOP (1500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
	INSERT INTO dbo.r_c SELECT CAST(100000 + i AS int), CAST(i AS int), CONCAT('pg', i % 7), CAST(i AS int) FROM n;
	;WITH n AS (SELECT TOP (400) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
	INSERT INTO dbo.r_h SELECT CAST(20000 + i AS int), REPLICATE('q', 50), CAST(i AS int) FROM n;
	UPDATE dbo.r_h SET s = REPLICATE('Q', 3000) WHERE id IN (20390, 20395);
END;
GO
