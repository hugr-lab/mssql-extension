# P0 measurement: each query alternately with mssql_join_filter_pushdown on and off, in one session.
q=""
for rep in 1 2 3 4 5; do
  for mode in true false; do
    for spec in "3keys|b3|p.k = b.k" "100sparse|b100s|p.k = b.k" "100dense|b100d|p.k = b.k" "5000dense|b5000d|p.k = b.k" "str_range|bstr|p.s < b.s"; do
      IFS='|' read -r label build cond <<< "$spec"
      q="$q
SET mssql_join_filter_pushdown = $mode;
SELECT 'Q $label $mode' AS tag;
SELECT count(*) AS n, sum(p.id) AS s FROM x6.dbo.x6_big p JOIN $build b ON $cond;"
    done
  done
done
run_case "bench" "" "$q"
