-- Spec 090 PR 4b: row_window.sql's open transaction (PR 4c: page_window's too, through page_window_open.sql), run by
-- generate.sh in the background once row_window_hold.sql has
-- run: on every table updates, deletes, inserts and key updates; rows between r_split's keys (its pages split); rows of
-- r_h grown past their page (forwarded). Held open past the backup's end (phase 3), then rolled back: a RESTORE undoes
-- all of it.
SET NOCOUNT ON;
SET XACT_ABORT ON;
GO
USE bak_$(WINDOW);
GO
WITH n AS (SELECT TOP (40) 1000 + ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
SELECT CAST(i AS int) AS i INTO #n FROM n;
BEGIN TRANSACTION rw_open;
UPDATE dbo.r_c SET a = a + 100000 WHERE k % 50 = 11;
UPDATE dbo.r_c SET s = CONCAT(s, '-open'), n = NULL WHERE k % 50 = 12;
DELETE FROM dbo.r_c WHERE k % 50 = 13;
INSERT INTO dbo.r_c SELECT 7000 + i, i, CONCAT('o', i), NULL FROM #n;
UPDATE dbo.r_c SET k = k + 100000 WHERE k % 100 = 21;
DELETE FROM dbo.r_c WHERE k = 250;
INSERT INTO dbo.r_c VALUES (250, 25, 'open again', 1);
UPDATE dbo.r_vk SET a = a + 100000 WHERE a % 50 = 11;
DELETE FROM dbo.r_vk WHERE a % 50 = 13;
INSERT INTO dbo.r_vk SELECT CONCAT('open-', i), i, CONCAT('o', i), NULL FROM #n;
UPDATE dbo.r_vk SET k = CONCAT(k, '-m') WHERE a % 100 = 21;
DELETE FROM dbo.r_vk WHERE k = 'key-0250';
INSERT INTO dbo.r_vk VALUES ('key-0250', 25, 'open again', 1);
INSERT INTO dbo.r_u SELECT 9, i, CONCAT('open', i) FROM #n WHERE i <= 1008;
DELETE FROM dbo.r_u WHERE a IN (37, 38, 1002);
UPDATE dbo.r_u SET s = CONCAT(s, '-o') WHERE k IN (9, 11);
INSERT INTO dbo.r_split SELECT CONCAT(N'ключ-', RIGHT(CONCAT('00000', (i - 1000) * 10 + 7), 5)), i, REPLICATE(N'щ', 380) FROM #n;
UPDATE dbo.r_split SET v = v + 100000 WHERE v % 10 = 3;
DELETE FROM dbo.r_split WHERE v % 10 = 9;
UPDATE dbo.r_h SET s = REPLICATE(CONCAT('o', id % 10), 1500) WHERE id % 50 = 2;
UPDATE dbo.r_h SET s = REPLICATE('O', 3000) WHERE id = 1;
DELETE FROM dbo.r_h WHERE id % 50 = 3;
INSERT INTO dbo.r_h SELECT 7000 + i, REPLICATE('p', 60), NULL FROM #n;
-- The key tables (undo_keys_open.sql's statements): a non-key column updated, rows deleted, rows inserted (i 1001 on),
-- and on several a key updated.
UPDATE dbo.k_varchar SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_varchar WHERE v % 50 = 13;
INSERT INTO dbo.k_varchar SELECT CONCAT('key-', i), i, CONCAT('note ', i) FROM #n WHERE i <= 1006;
UPDATE dbo.k_varchar SET k = CONCAT(k, '-moved') WHERE v % 100 = 21;
DELETE FROM dbo.k_varchar WHERE k = 'key-40';
INSERT INTO dbo.k_varchar VALUES ('key-40', 4040, 'again');
UPDATE dbo.k_char SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_char WHERE v % 50 = 13;
INSERT INTO dbo.k_char SELECT CONCAT('c', i), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_char SET k = CONCAT('m', v) WHERE v % 100 = 21;
DELETE FROM dbo.k_char WHERE k = 'c40';
INSERT INTO dbo.k_char VALUES ('c40', 4040);
UPDATE dbo.k_nvarchar SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_nvarchar WHERE v % 50 = 13;
INSERT INTO dbo.k_nvarchar SELECT CONCAT(N'ключ-', i), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_nvarchar SET k = CONCAT(k, N'-м') WHERE v % 100 = 21;
UPDATE dbo.k_varbinary SET v = v + 200000 WHERE v % 50 IN (5, 7);
DELETE FROM dbo.k_varbinary WHERE v % 50 IN (13, 15);
INSERT INTO dbo.k_varbinary SELECT CASE WHEN i % 5 = 0 THEN CONVERT(varbinary(16), CONCAT('vb', i)) + 0x00 ELSE CONVERT(varbinary(16), CONCAT('vb', i)) END, i FROM #n WHERE i <= 1006;
UPDATE dbo.k_hierarchyid SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_hierarchyid WHERE v % 50 = 13;
INSERT INTO dbo.k_hierarchyid SELECT CAST(CONCAT('/', i % 17, '/', i, '/') AS hierarchyid), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_uniquifier_var SET v = v + 200000 WHERE v % 50 = 7 OR v % 50 = 9;
DELETE FROM dbo.k_uniquifier_var WHERE v % 50 = 13 OR v % 50 = 18;
INSERT INTO dbo.k_uniquifier_var SELECT CASE WHEN i % 9 = 0 THEN NULL ELSE CONCAT('g', i % 13) END, i % 5, i FROM #n WHERE i <= 1006;
INSERT INTO dbo.k_uniquifier_var SELECT NULL, i % 5, i + 10 FROM #n WHERE i <= 1006;
UPDATE dbo.k_nullable SET v = v + 200000 WHERE v % 50 = 7 OR k IS NULL;
DELETE FROM dbo.k_nullable WHERE v % 50 = 13;
INSERT INTO dbo.k_nullable SELECT i * 3 - 400, i FROM #n WHERE i <= 1006;
UPDATE dbo.k_descending SET v = v + 200000 WHERE v % 50 = 7 OR b IS NULL;
DELETE FROM dbo.k_descending WHERE v % 50 = 13;
INSERT INTO dbo.k_descending SELECT i % 6, i, i FROM #n WHERE i <= 1006;
UPDATE dbo.k_descending SET b = b + 1000 WHERE v % 100 = 21;
UPDATE dbo.k_guid SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_guid WHERE v % 50 = 13;
INSERT INTO dbo.k_guid SELECT CAST(HASHBYTES('MD5', CONCAT('g', i)) AS uniqueidentifier), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_guid SET k = CAST(HASHBYTES('MD5', CONCAT('moved', v)) AS uniqueidentifier) WHERE v % 100 = 21;
UPDATE dbo.k_datetime2 SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_datetime2 WHERE v % 50 = 13;
INSERT INTO dbo.k_datetime2 SELECT DATEADD(NANOSECOND, (i % 97) * 100, DATEADD(SECOND, i * 7919, CAST('2001-01-01' AS datetime2(7)))), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_datetimeoffset SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_datetimeoffset WHERE v % 50 = 13;
INSERT INTO dbo.k_datetimeoffset SELECT TODATETIMEOFFSET(DATEADD(MINUTE, i * 37, CAST('1999-12-31 20:00' AS datetime2(7))), (i % 29 - 14) * 60), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_decimal SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_decimal WHERE v % 50 = 13;
INSERT INTO dbo.k_decimal SELECT (i - 150) * 12.3456, i FROM #n WHERE i <= 1006;
UPDATE dbo.k_decimal SET k = k + 0.0001 WHERE v % 100 = 21;
UPDATE dbo.k_money SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_money WHERE v % 50 = 13;
INSERT INTO dbo.k_money SELECT CAST((i - 150) * 1000.0001 AS money), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_float SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_float WHERE v % 50 = 13;
INSERT INTO dbo.k_float SELECT (i - 150) * 3141.59 * CASE WHEN i % 2 = 0 THEN 1e-5 ELSE 1e5 END, i FROM #n WHERE i <= 1006;
UPDATE dbo.k_datetime SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_datetime WHERE v % 50 = 13;
INSERT INTO dbo.k_datetime SELECT DATEADD(MILLISECOND, i * 3331, DATEADD(DAY, i * 101 - 20000, CAST('1900-01-01' AS datetime))), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_smalldatetime SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_smalldatetime WHERE v % 50 = 13;
INSERT INTO dbo.k_smalldatetime SELECT DATEADD(MINUTE, i * 17, DATEADD(DAY, i * 5, CAST('1950-01-01' AS smalldatetime))), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_date SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_date WHERE v % 50 = 13;
INSERT INTO dbo.k_date SELECT DATEADD(DAY, i * 1201, CAST('0001-01-01' AS date)), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_time SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_time WHERE v % 50 = 13;
INSERT INTO dbo.k_time SELECT DATEADD(NANOSECOND, i * 28700, DATEADD(SECOND, i * 271, CAST('00:00' AS time(7)))), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_binary SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_binary WHERE v % 50 = 13;
INSERT INTO dbo.k_binary SELECT CAST(i * 104729 AS binary(6)), i FROM #n WHERE i <= 1006;
UPDATE dbo.k_bits SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_bits WHERE v % 50 = 13;
INSERT INTO dbo.k_bits SELECT i % 2, i, (i / 2) % 2, i FROM #n WHERE i <= 1006;
UPDATE dbo.k_mixed SET v = v + 200000 WHERE v % 50 = 7;
DELETE FROM dbo.k_mixed WHERE v % 50 = 13;
INSERT INTO dbo.k_mixed SELECT i % 3, CONCAT(N'š', i % 7), DATEADD(MILLISECOND, i, CAST('2020-01-01' AS datetime2(3))),
	CAST(HASHBYTES('MD5', CONCAT('m', i)) AS uniqueidentifier), i FROM #n WHERE i <= 1006;
-- PAGE alone (spec 090 PR 4c): a row of a heap page with no CI grown inside the transaction, and rows appended to r_c
-- filling a page the server compresses while the transaction is open (a COMPRESSION_INFO belongs to none: its CI stays,
-- the rows are undone).
IF '$(WINDOW_COMPRESSION)' = 'PAGE'
BEGIN
	UPDATE dbo.r_h SET s = REPLICATE('O', 2500) WHERE id = 20380;
	;WITH n AS (SELECT TOP (600) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
	INSERT INTO dbo.r_c SELECT CAST(300000 + i AS int), CAST(i AS int), CONCAT('po', i % 5), NULL FROM n;
END;
UPDATE $(WINDOW)_control.dbo.opened SET n = 1;
WHILE (SELECT n FROM $(WINDOW)_control.dbo.phase) < 3
	WAITFOR DELAY '00:00:00.200';
ROLLBACK TRANSACTION rw_open;
EXEC sys.sp_flush_log;
UPDATE $(WINDOW)_control.dbo.opened SET n = 2;
GO
