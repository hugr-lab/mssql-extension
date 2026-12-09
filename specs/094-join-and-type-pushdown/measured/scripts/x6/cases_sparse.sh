q="
SET mssql_join_filter_pushdown = true;
SELECT count(*) AS n, sum(p.id) AS s FROM x6.dbo.x6_big p JOIN b100s b ON p.k = b.k;
SET mssql_join_filter_pushdown = false;
SELECT count(*) AS n, sum(p.id) AS s FROM x6.dbo.x6_big p JOIN b100s b ON p.k = b.k;
SET mssql_join_filter_pushdown = true;
SELECT count(*) AS n, sum(p.id) AS s FROM x6.dbo.x6_big p JOIN b100s b ON p.k = b.k;
SET mssql_join_filter_pushdown = false;
SELECT count(*) AS n, sum(p.id) AS s FROM x6.dbo.x6_big p JOIN b100s b ON p.k = b.k;
SELECT * FROM mssql_scan('x6', 'SELECT qs.execution_count AS runs, qs.total_worker_time / qs.execution_count / 1000 AS worker_ms, qs.total_elapsed_time / qs.execution_count / 1000 AS elapsed_ms, qs.last_dop AS dop, qs.total_rows / qs.execution_count AS rows_out, LEFT(CAST(t.text AS nvarchar(4000)), 120) AS q FROM sys.dm_exec_query_stats qs CROSS APPLY sys.dm_exec_sql_text(qs.sql_handle) t WHERE t.text LIKE N''%x6[_]big%'' AND t.text NOT LIKE N''%dm_exec%''');
"
run_case "sparse stats" "SELECT mssql_exec('x6', 'ALTER DATABASE SCOPED CONFIGURATION CLEAR PROCEDURE_CACHE');" "$q"
