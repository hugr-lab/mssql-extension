# The ORDER BY rule on 2M rows: x6 (remote pushdown, the rule) against x6off (the scan path, what these statements
# took before: every row to the client), interleaved in one session.
q=""
for rep in 1 2 3 4 5; do
  for mode in true false; do
    cat=x6; [ "$mode" = false ] && cat=x6off
    for spec in "derived_int|SELECT count(*) AS n, sum(k) AS s FROM (SELECT id, k FROM CAT.dbo.x6_big ORDER BY k) d" "group_string|SELECT pad, count(*) AS n FROM CAT.dbo.x6_big GROUP BY pad ORDER BY pad" "top_string|SELECT s, count(*) AS n FROM CAT.dbo.x6_big WHERE k % 1000 = 0 GROUP BY s ORDER BY s DESC LIMIT 5"; do
      IFS='|' read -r label sql <<< "$spec"
      q="$q
SELECT 'Q $label $mode' AS tag;
${sql//CAT/$cat};"
    done
  done
done
run_case "bench order rule" "" "$q"
