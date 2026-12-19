MAXF="CAST(CAST(CAST(s AS nvarchar(max)) COLLATE Latin1_General_100_BIN2_UTF8 AS varchar(max)) AS varbinary(max))"
SIZED="CAST(CAST(CAST(s AS nvarchar(20)) COLLATE Latin1_General_100_BIN2_UTF8 AS varchar(60)) AS varbinary(60))"
NOMID="CAST(CAST(s COLLATE Latin1_General_100_BIN2_UTF8 AS varchar(60)) AS varbinary(60))"
q=""
for rep in 1 2 3; do
  for spec in "max_5pct|$MAXF <= 0x30313030303030" "sized_5pct|$SIZED <= 0x30313030303030" "nomid_5pct|$NOMID <= 0x30313030303030" "max_all|$MAXF <= 0x39393939393939" "sized_all|$SIZED <= 0x39393939393939"; do
    IFS='|' read -r label cond <<< "$spec"
    q="$q
SELECT 'Q $label true' AS tag;
SELECT count(*) AS n, sum(id) AS s FROM mssql_scan('x6', 'SELECT s, id FROM dbo.x6_big WHERE $cond');"
  done
done
q="$q
SELECT * FROM mssql_scan('x6', 'SELECT qs.execution_count AS runs, qs.total_worker_time / qs.execution_count / 1000 AS worker_ms, qs.total_elapsed_time / qs.execution_count / 1000 AS elapsed_ms, qs.last_dop AS dop, qs.total_rows / qs.execution_count AS rows_out, LEFT(CAST(t.text AS nvarchar(4000)), 140) AS q FROM sys.dm_exec_query_stats qs CROSS APPLY sys.dm_exec_sql_text(qs.sql_handle) t WHERE t.text LIKE N''%x6[_]big%'' AND t.text NOT LIKE N''%dm_exec%''');"
run_case "cast" "SELECT mssql_exec('x6', 'ALTER DATABASE SCOPED CONFIGURATION CLEAR PROCEDURE_CACHE');" "$q"
