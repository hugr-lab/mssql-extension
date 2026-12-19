q="
SELECT * FROM mssql_scan('x6', 'SELECT
  CASE WHEN N''a'' + NCHAR(0xD800) + N''b'' = N''a'' + NCHAR(0xFFFD) + N''b'' COLLATE Latin1_General_100_CI_AS THEN 1 ELSE 0 END AS l100_ci,
  CASE WHEN N''a'' + NCHAR(0xD800) + N''b'' = N''a'' + NCHAR(0xFFFD) + N''b'' COLLATE Latin1_General_100_BIN2 THEN 1 ELSE 0 END AS l100_bin2,
  CASE WHEN N''a'' + NCHAR(0xD800) + N''b'' = N''a'' + NCHAR(0xFFFD) + N''b'' COLLATE SQL_Latin1_General_CP1_CI_AS THEN 1 ELSE 0 END AS sql_ci,
  CASE WHEN N''a'' + NCHAR(0xD800) + N''b'' = N''a'' + NCHAR(0xFFFD) + N''b'' COLLATE Latin1_General_100_CI_AS_SC THEN 1 ELSE 0 END AS l100_sc,
  CASE WHEN N''a'' + NCHAR(0xD800) + N''b'' = N''a'' + NCHAR(0xFFFD) + N''b'' COLLATE Latin1_General_CI_AS THEN 1 ELSE 0 END AS l_ci,
  CASE WHEN N''a'' + NCHAR(0xD800) + N''b'' = N''ab'' COLLATE Latin1_General_CI_AS THEN 1 ELSE 0 END AS l_ci_ignorable');
"
run_case "lone surrogate equality" "" "$q"
