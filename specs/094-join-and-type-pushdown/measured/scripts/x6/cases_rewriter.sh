q="
SET mssql_remote_pushdown = true;
SELECT count(*) AS n, sum(p.id) AS s FROM x6.dbo.x6_big p JOIN (SELECT k FROM x6.dbo.x6_k WHERE k2 = 3) c ON p.k = c.k;
SELECT count(*) AS n, sum(p.id) AS s FROM local_k_copy p JOIN (SELECT k FROM local_k_copy WHERE k2 = 3) c ON p.k = c.k;
"
run_case "rewriter: orders JOIN (customers WHERE ...)" "CREATE TABLE local_k_copy AS SELECT * FROM x6.dbo.x6_k;" "$q"
