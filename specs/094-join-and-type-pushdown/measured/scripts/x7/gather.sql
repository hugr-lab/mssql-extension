SET NOCOUNT ON;
DBCC FREEPROCCACHE WITH NO_INFOMSGS;
GO
EXEC sp_executesql N'SELECT [g] FROM [dbo].[x7_pts] WHERE [id] % 7 <> 100 OPTION (USE HINT(''ENABLE_PARALLEL_PLAN_PREFERENCE'')) /* parallel, no clr */';
GO
EXEC sp_executesql N'SELECT [id] FROM [dbo].[x7_pts] WHERE (CASE WHEN [g].STIsValid() = 0 THEN 1 WHEN [g].STY IS NOT NULL THEN CASE WHEN [g].STX >= @p0 AND [g].STX <= @p2 AND [g].STY >= @p1 AND [g].STY <= @p3 THEN 1 ELSE 0 END ELSE 0 END = 1) /* clr filter, int out */', N'@p0 float, @p1 float, @p2 float, @p3 float', @p0 = -1, @p1 = -1, @p2 = 1001, @p3 = 1001;
GO
SELECT LEFT(RIGHT(t.text, 32), 30) + ' cpu_ms=' + CAST(qs.total_worker_time / 1000 AS varchar) + ' elapsed_ms=' + CAST(qs.total_elapsed_time / 1000 AS varchar) + ' dop=' + CAST(qs.max_dop AS varchar) FROM sys.dm_exec_query_stats qs CROSS APPLY sys.dm_exec_sql_text(qs.sql_handle) t WHERE t.text LIKE '%x7[_]pts%' AND t.text NOT LIKE '%dm[_]exec%' ORDER BY t.text;
GO
