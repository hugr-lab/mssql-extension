q=""
for rep in 1 2 3; do
  for spec in "plain|SELECT count(*) AS n, sum(CAST(k AS bigint)) AS s FROM (SELECT id, k FROM dbo.x6_big) d" "offset0_k|SELECT count(*) AS n, sum(CAST(k AS bigint)) AS s FROM (SELECT id, k FROM dbo.x6_big ORDER BY k OFFSET 0 ROWS) d" "offset0_id|SELECT count(*) AS n, sum(CAST(k AS bigint)) AS s FROM (SELECT id, k FROM dbo.x6_big ORDER BY id OFFSET 0 ROWS) d" "top_order_k|SELECT id, k FROM dbo.x6_big ORDER BY k" "top_plain|SELECT id, k FROM dbo.x6_big"; do
    IFS='|' read -r label sql <<< "$spec"
    q="$q
SELECT 'Q $label true' AS tag;
SELECT count(*) AS n FROM mssql_scan('x6', '$sql');"
  done
done
q="$q
SELECT * FROM mssql_scan('x6', 'SELECT qs.execution_count AS runs, qs.total_worker_time / qs.execution_count / 1000 AS worker_ms, qs.total_elapsed_time / qs.execution_count / 1000 AS elapsed_ms, qs.last_dop AS dop, CASE WHEN CAST(p.query_plan AS nvarchar(max)) LIKE N''%PhysicalOp=\"Sort\"%'' THEN 1 ELSE 0 END AS has_sort, LEFT(CAST(t.text AS nvarchar(4000)), 110) AS q FROM sys.dm_exec_query_stats qs CROSS APPLY sys.dm_exec_sql_text(qs.sql_handle) t CROSS APPLY sys.dm_exec_query_plan(qs.plan_handle) p WHERE t.text LIKE N''%x6[_]big%'' AND t.text NOT LIKE N''%dm_exec%''');"
run_case "offset0" "SELECT mssql_exec('x6', 'ALTER DATABASE SCOPED CONFIGURATION CLEAR PROCEDURE_CACHE');" "$q"
