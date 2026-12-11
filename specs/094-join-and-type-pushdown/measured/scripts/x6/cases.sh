# X6 cases, round 2: the filters DuckDB builds (EXPLAIN ANALYZE), and more forms of A1.
cmp_q() { # probe-table local-table build-table condition [extra where]
  echo "SELECT 'mssql' AS src, count(*) AS n, list(p.id ORDER BY p.id) AS ids FROM x6.dbo.$1 p JOIN $3 b ON $4 ${5:-} UNION ALL SELECT 'local', count(*), list(p.id ORDER BY p.id) FROM $2 p JOIN $3 b ON $4 ${5:-};"
}
ex_q() { echo "EXPLAIN ANALYZE SELECT count(*) FROM x6.dbo.$1 p JOIN $2 b ON $3 ${4:-};"; }
run_case "A1b range join, CI varchar, p.s <= b" "" "$(cmp_q x6_str local_str bs 'p.s <= b.s')"
run_case "A1c range join, CI varchar, p.s > b" "" "$(cmp_q x6_str local_str bs 'p.s > b.s')"
run_case "A1d range join, CI varchar, BETWEEN two build rows" "" "$(cmp_q x6_str local_str "(SELECT 'B' AS lo, 'b' AS hi)" 'p.s BETWEEN b.lo AND b.hi')"
run_case "A1e range join, two build rows (no min == max)" "" "$(cmp_q x6_str local_str "(SELECT * FROM (VALUES ('b'), ('c')) t(s))" 'p.s < b.s')"
run_case "EX B1 explain" "" "$(ex_q x6_k bk_sparse 'p.k = b.k' 'WHERE p.k > 100')"
run_case "EX C1 explain dense 3" "" "$(ex_q x6_k bk_dense3 'p.k = b.k')"
run_case "EX C3 explain dense 3, no estimate" "SET mssql_enable_statistics = false;" "$(ex_q x6_k bk_dense3 'p.k = b.k')"
run_case "EX C4 explain dense two-key" "" "$(ex_q x6_k bk_two 'p.k = b.k AND p.k2 = b.k2')"
run_case "EX A1 explain range join" "" "$(ex_q x6_str bs 'p.s < b.s')"
