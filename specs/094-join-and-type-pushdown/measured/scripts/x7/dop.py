"""X7: the envelope form over 1M points, a small and a whole-table box, at the default DOP and under MAXDOP 1 / 2 / 4,
rows to the client. `python3 dop.py > dop.sql`, then sqlcmd -d <the test database> -i dop.sql; the last result set is
sys.dm_exec_query_stats per statement."""
form = ("SELECT [g] FROM [dbo].[x7_pts] WHERE (CASE WHEN [g].STIsValid() = 0 THEN 1 WHEN [g].STY IS NOT NULL THEN CASE "
        "WHEN [g].STX >= @p0 AND [g].STX <= @p2 AND [g].STY >= @p1 AND [g].STY <= @p3 THEN 1 ELSE 0 END WHEN (SELECT CASE "
        "WHEN ([__mssql_env].[e].STPointN(1).STX <= @p2 OR [__mssql_env].[e].STPointN(3).STX <= @p2) AND "
        "([__mssql_env].[e].STPointN(1).STX >= @p0 OR [__mssql_env].[e].STPointN(3).STX >= @p0) AND "
        "([__mssql_env].[e].STPointN(1).STY <= @p3 OR [__mssql_env].[e].STPointN(3).STY <= @p3) AND "
        "([__mssql_env].[e].STPointN(1).STY >= @p1 OR [__mssql_env].[e].STPointN(3).STY >= @p1) THEN 1 ELSE 0 END "
        "FROM (SELECT [g].STEnvelope() AS [e]) AS [__mssql_env]) = 1 THEN 1 ELSE 0 END = 1)")
out = ["SET NOCOUNT ON;", "DBCC FREEPROCCACHE WITH NO_INFOMSGS;", "GO"]
for box, (a, b, c, d) in (("small", (100, 100, 200, 200)), ("whole", (-1, -1, 1001, 1001))):
    for dop in ("", " OPTION (MAXDOP 1)", " OPTION (MAXDOP 2)", " OPTION (MAXDOP 4)"):
        tag = f"/* {box}{dop or ' default'} */"
        out.append(f"EXEC sp_executesql N'{form}{dop} {tag}', N'@p0 float, @p1 float, @p2 float, @p3 float', @p0 = {a}, @p1 = {b}, @p2 = {c}, @p3 = {d};")
        out.append("GO")
out.append("SELECT LEFT(RIGHT(t.text, 32), 30) + ' cpu_ms=' + CAST(qs.total_worker_time / 1000 AS varchar) + ' elapsed_ms=' + CAST(qs.total_elapsed_time / 1000 AS varchar) + ' dop=' + CAST(qs.max_dop AS varchar) FROM sys.dm_exec_query_stats qs CROSS APPLY sys.dm_exec_sql_text(qs.sql_handle) t WHERE t.text LIKE '%x7[_]pts%' AND t.text NOT LIKE '%dm[_]exec%' ORDER BY t.text;")
out.append("GO")
print("\n".join(out))
