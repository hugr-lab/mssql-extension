-- Which case-insensitive collations make the catalog filters' pre-filter (LIKE / IN over the names) never narrower
-- than the client's case-insensitive ASCII regex? For every CI collation: every (name, pattern) pair where the regex
-- matches -- ASCII letters compared case-insensitively, '%' any run, '_' any one character -- must match under the
-- collation too, by LIKE and, for a pattern with no wildcard, by = (the IN form).
--
-- Issue #696: its verdicts are MSSQLCatalogFilter::CollationFoldsAsciiCase's list (ASCII_CASE_FOLDING_BASES,
-- src/catalog/mssql_catalog_filter.cpp): the base names -- a collation's name before its CI / CS / BIN / BIN2 flags
-- -- under which every CI collation passed. Run it on a new server version (any database; it uses temp tables):
--   sqlcmd -S host -U sa -C -d tempdb -W -s '|' -h -1 -i ascii_case_probe.sql
-- and add a new base only when all of its collations print `0|0`.
SET NOCOUNT ON;

CREATE TABLE #letters (c nchar(1) COLLATE Latin1_General_100_BIN2 NOT NULL);
DECLARE @i int = 0;
WHILE @i < 26 BEGIN
    INSERT #letters VALUES (NCHAR(97 + @i)), (NCHAR(65 + @i));
    SET @i += 1;
END;

-- (name, pattern) pairs the regex matches, case-insensitively
CREATE TABLE #pairs (n nvarchar(128) COLLATE Latin1_General_100_BIN2 NOT NULL,
                     p nvarchar(128) COLLATE Latin1_General_100_BIN2 NOT NULL, exact bit NOT NULL);

-- two letters: exact, and against x%, %y, x_, _y
INSERT #pairs (n, p, exact)
SELECT a.c + b.c, pa.c + pb.c, 1
FROM #letters a CROSS JOIN #letters b CROSS JOIN #letters pa CROSS JOIN #letters pb
WHERE UPPER(a.c) = UPPER(pa.c) AND UPPER(b.c) = UPPER(pb.c);
INSERT #pairs (n, p, exact)
SELECT a.c + b.c, pa.c + N'%', 0 FROM #letters a CROSS JOIN #letters b CROSS JOIN #letters pa WHERE UPPER(a.c) = UPPER(pa.c)
UNION ALL
SELECT a.c + b.c, N'%' + pb.c, 0 FROM #letters a CROSS JOIN #letters b CROSS JOIN #letters pb WHERE UPPER(b.c) = UPPER(pb.c)
UNION ALL
SELECT a.c + b.c, pa.c + N'_', 0 FROM #letters a CROSS JOIN #letters b CROSS JOIN #letters pa WHERE UPPER(a.c) = UPPER(pa.c)
UNION ALL
SELECT a.c + b.c, N'_' + pb.c, 0 FROM #letters a CROSS JOIN #letters b CROSS JOIN #letters pb WHERE UPPER(b.c) = UPPER(pb.c);

-- words with digraphs and the names a catalog has: every prefix, suffix and infix, as written, lower and upper
CREATE TABLE #words (w nvarchar(64) COLLATE Latin1_General_100_BIN2 NOT NULL);
INSERT #words VALUES (N'dbo'), (N'Sales'), (N'orders'), (N'Aalborg'), (N'Chata'), (N'Llama'), (N'Csak'), (N'Dzsem'),
    (N'Zsak'), (N'IJsselmeer'), (N'Iisalmi'), (N'Strasse'), (N'Aerial'), (N'Oeuvre'), (N'Thorn'), (N'Nyelv'),
    (N'Lyuk'), (N'Gyor'), (N'Tyuk'), (N'Njemacka'), (N'Ljubljana'), (N'Dzwon'), (N'Chrzaszcz'), (N'Rrota'),
    (N'Kwiat'), (N'Xylophone'), (N'Quiz'), (N'Whale'), (N'Yacht'), (N'Juice'), (N'Ijzer'), (N'Dzhem'), (N'Shch'),
    (N'abcdefghijklmnopqrstuvwxyz'), (N'fact2024'), (N'stg1'), (N'ppl'), (N'ddl'), (N'ssis'), (N'sysx');
CREATE TABLE #n (k int NOT NULL);
INSERT #n SELECT TOP (64) ROW_NUMBER() OVER (ORDER BY (SELECT 1)) FROM sys.all_objects;
INSERT #pairs (n, p, exact)
SELECT v.name, v.pat, v.exact
FROM #words w
CROSS APPLY (VALUES (w.w), (LOWER(w.w)), (UPPER(w.w))) AS nv(name)
CROSS JOIN #n s CROSS JOIN #n e
CROSS APPLY (SELECT SUBSTRING(w.w, s.k, e.k) AS piece) x
CROSS APPLY (VALUES (x.piece), (LOWER(x.piece)), (UPPER(x.piece))) AS pv(piece)
CROSS APPLY (VALUES
    (nv.name, CASE WHEN s.k = 1 AND e.k >= LEN(w.w) THEN pv.piece END, 1),
    (nv.name, CASE WHEN s.k = 1 THEN pv.piece + N'%' END, 0),
    (nv.name, CASE WHEN s.k + e.k - 1 >= LEN(w.w) THEN N'%' + pv.piece END, 0),
    (nv.name, N'%' + pv.piece + N'%', 0),
    (nv.name, CASE WHEN s.k = 1 AND e.k < LEN(w.w) THEN pv.piece + REPLICATE(N'_', LEN(w.w) - e.k) END, 0)
) AS v(name, pat, exact)
WHERE s.k <= LEN(w.w) AND e.k <= LEN(w.w) - s.k + 1 AND v.pat IS NOT NULL;

-- the regex's answer, checked: every pair must match case-insensitively under BIN2 with both sides upper-cased
DELETE FROM #pairs WHERE NOT (UPPER(n) LIKE UPPER(p));
DECLARE @pairs int = (SELECT COUNT(*) FROM #pairs);
CREATE CLUSTERED INDEX cx ON #pairs (exact);

CREATE TABLE #result (collation sysname NOT NULL, like_misses int NOT NULL, eq_misses int NOT NULL,
                      example nvarchar(300) NULL);
DECLARE @c sysname, @sql nvarchar(max);
DECLARE cur CURSOR LOCAL FAST_FORWARD FOR
    SELECT name FROM sys.fn_helpcollations()
    WHERE (name LIKE N'%[_]CI[_]%' OR name LIKE N'%[_]CI') ORDER BY name;
OPEN cur;
FETCH NEXT FROM cur INTO @c;
WHILE @@FETCH_STATUS = 0 BEGIN
    SET @sql = N'INSERT #result SELECT @c,
        SUM(CASE WHEN NOT (n COLLATE ' + @c + N' LIKE p COLLATE ' + @c + N') THEN 1 ELSE 0 END),
        SUM(CASE WHEN exact = 1 AND NOT (n COLLATE ' + @c + N' = p COLLATE ' + @c + N') THEN 1 ELSE 0 END),
        MIN(CASE WHEN NOT (n COLLATE ' + @c + N' LIKE p COLLATE ' + @c + N')
                   OR (exact = 1 AND NOT (n COLLATE ' + @c + N' = p COLLATE ' + @c + N'))
                 THEN n + N'' vs '' + p END)
        FROM #pairs';
    EXEC sp_executesql @sql, N'@c sysname', @c;
    FETCH NEXT FROM cur INTO @c;
END;
CLOSE cur; DEALLOCATE cur;

SELECT 'pairs' AS what, @pairs AS n;
SELECT 'collations' AS what, COUNT(*) AS n, SUM(CASE WHEN like_misses + eq_misses = 0 THEN 1 ELSE 0 END) AS passing FROM #result;
-- every collation, its verdict: the caller groups them
SELECT collation, like_misses, eq_misses, example FROM #result ORDER BY collation;
