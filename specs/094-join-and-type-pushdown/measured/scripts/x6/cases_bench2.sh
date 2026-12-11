q="CREATE TABLE bstr_all AS SELECT '9999999' AS s;"
for rep in 1 2 3; do
  for mode in true false; do
    for spec in "str_all|bstr_all|p.s < b.s" "str_5pct|bstr|p.s < b.s"; do
      IFS='|' read -r label build cond <<< "$spec"
      q="$q
SET mssql_join_filter_pushdown = $mode;
SELECT 'Q $label $mode' AS tag;
SELECT count(*) AS n, sum(p.id) AS s FROM x6.dbo.x6_big p JOIN $build b ON $cond;"
    done
  done
done
q="$q
SELECT * FROM mssql_scan('x6', 'SELECT qs.execution_count AS runs, qs.total_worker_time / qs.execution_count / 1000 AS worker_ms, qs.total_elapsed_time / qs.execution_count / 1000 AS elapsed_ms, qs.last_dop AS dop, qs.total_rows / qs.execution_count AS rows_out, LEFT(CAST(t.text AS nvarchar(4000)), 60) AS q FROM sys.dm_exec_query_stats qs CROSS APPLY sys.dm_exec_sql_text(qs.sql_handle) t WHERE t.text LIKE N''%x6[_]big%'' AND t.text NOT LIKE N''%dm_exec%''');"
run_case "bench2" "SELECT mssql_exec('x6', 'ALTER DATABASE SCOPED CONFIGURATION CLEAR PROCEDURE_CACHE');" "$q"
