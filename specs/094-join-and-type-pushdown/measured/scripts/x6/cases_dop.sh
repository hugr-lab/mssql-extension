q=""
for rep in 1 2 3; do
  for spec in "none|SELECT k, id FROM dbo.x6_big" "wide|SELECT k, id FROM dbo.x6_big WHERE k >= 1 AND k <= 1979704" "wide_dop1|SELECT k, id FROM dbo.x6_big WHERE k >= 1 AND k <= 1979704 OPTION (MAXDOP 1)" "narrow|SELECT k, id FROM dbo.x6_big WHERE k >= 1000000 AND k <= 1000099" "narrow_dop1|SELECT k, id FROM dbo.x6_big WHERE k >= 1000000 AND k <= 1000099 OPTION (MAXDOP 1)"; do
    IFS='|' read -r label sql <<< "$spec"
    q="$q
SELECT 'Q $label true' AS tag;
SELECT count(*) AS n, sum(id) AS s FROM mssql_scan('x6', '$sql');"
  done
done
run_case "dop" "" "$q"
