-- Spec 090 PR 4a: the undo_keys fixture's transaction (undo_keys.sql), run in the background by generate.sh. On every
-- table: a non-key column updated (a modify, its key element in the log), rows deleted (ghosted), rows inserted (the
-- keys of i above 1000), and on five a key updated (a delete and an insert); a row deleted and inserted again with the
-- same key on k_varchar and k_char, and in another case on k_ci_variant; 60 rows inserted between
-- k_nvarchar_split's keys, which splits its full pages. Then it waits -- open -- until undo_keys_backup.sql has set
-- dbo.control.backups_done, and rolls back.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_undo_keys;
WITH n AS (SELECT TOP (6) 1000 + ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
SELECT i INTO #n FROM n;
BEGIN TRANSACTION undo_keys;
UPDATE dbo.k_varchar SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_varchar WHERE v % 50 = 13;
INSERT INTO dbo.k_varchar SELECT CONCAT('key-', i), i, CONCAT('note ', i) FROM #n;
UPDATE dbo.k_varchar SET k = CONCAT(k, '-moved') WHERE v % 100 = 21;
-- A row deleted and inserted again with its key's bytes: the insert takes its ghost's slot (marked), and undo turns it
-- back into that ghost, which the delete's undo then finds.
DELETE FROM dbo.k_varchar WHERE k = 'key-40';
INSERT INTO dbo.k_varchar VALUES ('key-40', 4040, 'again');
WITH n AS (SELECT TOP (60) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.k_nvarchar_split SELECT CONCAT(N'ключ-', RIGHT(CONCAT('00000', i * 10 + 5), 5)), 500 + i, REPLICATE(N'ж', 400) FROM n;
UPDATE dbo.k_nvarchar_split SET v = v + 100000 WHERE v % 10 = 3;
DELETE FROM dbo.k_nvarchar_split WHERE v % 10 = 7;
UPDATE dbo.k_char SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_char WHERE v % 50 = 13;
INSERT INTO dbo.k_char SELECT CONCAT('c', i), i FROM #n;
UPDATE dbo.k_char SET k = CONCAT('m', v) WHERE v % 100 = 21;
DELETE FROM dbo.k_char WHERE k = 'c40';
INSERT INTO dbo.k_char VALUES ('c40', 4040);
DELETE FROM dbo.k_ci_variant WHERE k = 'ci-40';
INSERT INTO dbo.k_ci_variant VALUES ('CI-40', 4040);
UPDATE dbo.k_varbinary SET v = v + 100000 WHERE v % 50 IN (5, 7);
DELETE FROM dbo.k_varbinary WHERE v % 50 IN (13, 15);
INSERT INTO dbo.k_varbinary SELECT CASE WHEN i % 5 = 0 THEN CONVERT(varbinary(16), CONCAT('vb', i)) + 0x00 ELSE CONVERT(varbinary(16), CONCAT('vb', i)) END, i FROM #n;
UPDATE dbo.k_hierarchyid SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_hierarchyid WHERE v % 50 = 13;
INSERT INTO dbo.k_hierarchyid SELECT CAST(CONCAT('/', i % 17, '/', i, '/') AS hierarchyid), i FROM #n;
UPDATE dbo.k_uniquifier SET v = v + 100000 WHERE v % 50 = 7 OR v = 22;
DELETE FROM dbo.k_uniquifier WHERE v % 50 = 13 OR v = 21;
INSERT INTO dbo.k_uniquifier SELECT 5, i FROM #n WHERE i <= 1003;
INSERT INTO dbo.k_uniquifier SELECT i / 4, i FROM #n;
UPDATE dbo.k_uniquifier_var SET v = v + 100000 WHERE v % 50 = 7 OR v % 50 = 9;
DELETE FROM dbo.k_uniquifier_var WHERE v % 50 = 13 OR v % 50 = 18;
INSERT INTO dbo.k_uniquifier_var SELECT CASE WHEN i % 9 = 0 THEN NULL ELSE CONCAT('g', i % 13) END, i % 5, i FROM #n;
INSERT INTO dbo.k_uniquifier_var SELECT NULL, i % 5, i + 10 FROM #n;
UPDATE dbo.k_nullable SET v = v + 100000 WHERE v % 50 = 7 OR k IS NULL;
DELETE FROM dbo.k_nullable WHERE v % 50 = 13;
INSERT INTO dbo.k_nullable SELECT i * 3 - 400, i FROM #n;
UPDATE dbo.k_descending SET v = v + 100000 WHERE v % 50 = 7 OR b IS NULL;
DELETE FROM dbo.k_descending WHERE v % 50 = 13;
INSERT INTO dbo.k_descending SELECT i % 6, i, i FROM #n;
UPDATE dbo.k_descending SET b = b + 1000 WHERE v % 100 = 21;
UPDATE dbo.k_guid SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_guid WHERE v % 50 = 13;
INSERT INTO dbo.k_guid SELECT CAST(HASHBYTES('MD5', CONCAT('g', i)) AS uniqueidentifier), i FROM #n;
UPDATE dbo.k_guid SET k = CAST(HASHBYTES('MD5', CONCAT('moved', v)) AS uniqueidentifier) WHERE v % 100 = 21;
UPDATE dbo.k_datetime2 SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_datetime2 WHERE v % 50 = 13;
INSERT INTO dbo.k_datetime2 SELECT DATEADD(NANOSECOND, (i % 97) * 100, DATEADD(SECOND, i * 7919, CAST('2001-01-01' AS datetime2(7)))), i FROM #n;
UPDATE dbo.k_datetimeoffset SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_datetimeoffset WHERE v % 50 = 13;
INSERT INTO dbo.k_datetimeoffset SELECT TODATETIMEOFFSET(DATEADD(MINUTE, i * 37, CAST('1999-12-31 20:00' AS datetime2(7))), (i % 29 - 14) * 60), i FROM #n;
UPDATE dbo.k_decimal SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_decimal WHERE v % 50 = 13;
INSERT INTO dbo.k_decimal SELECT (i - 150) * 12.3456, i FROM #n;
UPDATE dbo.k_decimal SET k = k + 0.0001 WHERE v % 100 = 21;
UPDATE dbo.k_money SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_money WHERE v % 50 = 13;
INSERT INTO dbo.k_money SELECT CAST((i - 150) * 1000.0001 AS money), i FROM #n;
UPDATE dbo.k_float SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_float WHERE v % 50 = 13;
INSERT INTO dbo.k_float SELECT (i - 150) * 3141.59 * CASE WHEN i % 2 = 0 THEN 1e-5 ELSE 1e5 END, i FROM #n;
UPDATE dbo.k_datetime SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_datetime WHERE v % 50 = 13;
INSERT INTO dbo.k_datetime SELECT DATEADD(MILLISECOND, i * 3331, DATEADD(DAY, i * 101 - 20000, CAST('1900-01-01' AS datetime))), i FROM #n;
UPDATE dbo.k_smalldatetime SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_smalldatetime WHERE v % 50 = 13;
INSERT INTO dbo.k_smalldatetime SELECT DATEADD(MINUTE, i * 17, DATEADD(DAY, i * 5, CAST('1950-01-01' AS smalldatetime))), i FROM #n;
UPDATE dbo.k_date SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_date WHERE v % 50 = 13;
INSERT INTO dbo.k_date SELECT DATEADD(DAY, i * 1201, CAST('0001-01-01' AS date)), i FROM #n;
UPDATE dbo.k_time SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_time WHERE v % 50 = 13;
INSERT INTO dbo.k_time SELECT DATEADD(NANOSECOND, i * 28700, DATEADD(SECOND, i * 271, CAST('00:00' AS time(7)))), i FROM #n;
UPDATE dbo.k_binary SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_binary WHERE v % 50 = 13;
INSERT INTO dbo.k_binary SELECT CAST(i * 104729 AS binary(6)), i FROM #n;
UPDATE dbo.k_bits SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_bits WHERE v % 50 = 13;
INSERT INTO dbo.k_bits SELECT i % 2, i, (i / 2) % 2, i FROM #n;
UPDATE dbo.k_mixed SET v = v + 100000 WHERE v % 50 = 7;
DELETE FROM dbo.k_mixed WHERE v % 50 = 13;
INSERT INTO dbo.k_mixed SELECT i % 3, CONCAT(N'š', i % 7), DATEADD(MILLISECOND, i, CAST('2020-01-01' AS datetime2(3))),
	CAST(HASHBYTES('MD5', CONCAT('m', i)) AS uniqueidentifier), i FROM #n;
INSERT INTO dbo.progress VALUES (1);
WHILE (SELECT backups_done FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
ROLLBACK;
GO
