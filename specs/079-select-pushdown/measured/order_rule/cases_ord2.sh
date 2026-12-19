# Top-level statements (RemoteExecute's own node) over rows with no case duplicates (id 2 'B' left out): the order is
# DuckDB's (byte order: 'Z' before 'a'), the server's would be a, b, c, é, Z.
q="
SELECT 'T1' AS tag;
SELECT name, count(*) AS n FROM x6.dbo.x6_ord WHERE id <> 2 GROUP BY name ORDER BY name;
SELECT 'T2' AS tag;
SELECT name, count(*) AS n FROM x6.dbo.x6_ord WHERE id <> 2 GROUP BY name ORDER BY name DESC LIMIT 2;
SELECT 'T3' AS tag;
SELECT name, count(*) AS n FROM x6.dbo.x6_ord WHERE id <> 2 GROUP BY name ORDER BY 1 LIMIT 2 OFFSET 1;
SELECT 'T4' AS tag;
SELECT DISTINCT name FROM x6.dbo.x6_ord WHERE id <> 2 ORDER BY name;
SELECT 'T5' AS tag;
SELECT t.name, max(t.k) AS mk FROM x6.dbo.x6_ord t WHERE id <> 2 GROUP BY t.name ORDER BY t.name NULLS FIRST;
SELECT 'T6 explain' AS tag;
EXPLAIN SELECT name, count(*) AS n FROM x6.dbo.x6_ord WHERE id <> 2 GROUP BY name ORDER BY name LIMIT 2;
"
run_case "top level" "" "$q"
