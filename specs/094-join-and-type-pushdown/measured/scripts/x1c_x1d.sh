#!/usr/bin/env bash
# Spec 094 X1c (how q travels; zero, denormal-scale and huge-component vectors; near-duplicate and
# near-parallel ones against D2's a-priori bounds; the widened conditions; NULL / NaN placement) and X1d
# (a float16 vector(n) column), on a throwaway SQL Server 2025 reached from DuckDB through TYPE mssql.
# Usage: x1c_x1d.sh <duckdb binary> <extension> <scratch dir> [<running SQL Server 2025 container>].
# With no fourth argument a throwaway container is made, its password generated here; with one, a database
# x094 of its own is made in that container (its sa password read from the container's environment, never
# printed) and dropped on exit. The password is kept in a 0600 file under the scratch dir, removed on exit.
# X094_ONLY_TRANSPORT=1 runs X1c-1 alone (how q travels and what each form costs).
set -euo pipefail
DUCKDB="$1"
EXT="$2"
SCRATCH="$3"
EXISTING="${4:-}"
HERE="$(cd "$(dirname "$0")" && pwd)"
IMAGE="$(awk '$1 == 2025 { print $2 }' "${HERE}/../../../../test/backup/gen/images.txt")"
umask 077
SECRET_SQL="${SCRATCH}/x094c_secret.sql"
id=""
created=""
if [ -n "${EXISTING}" ]; then
  CONTAINER="${EXISTING}"
  PORT="$(docker port "${CONTAINER}" 1433/tcp | head -1 | sed 's/.*://')"
  PW="$(docker inspect -f '{{range .Config.Env}}{{println .}}{{end}}' "${CONTAINER}" | sed -n 's/^MSSQL_SA_PASSWORD=//p')"
else
  CONTAINER=mssql-x094c-probe
  PORT=14395
  PW="Bk$(openssl rand -hex 16)!a1"
fi
export MSSQL_SA_PASSWORD="${PW}" SQLCMDPASSWORD="${PW}"
sql() { docker exec -e SQLCMDPASSWORD "${CONTAINER}" /opt/mssql-tools18/bin/sqlcmd -C -S localhost -U sa "$@"; }
cleanup() {
  # Only the database this run made: one that was there before is not touched.
  if [ -n "${EXISTING}" ] && [ -n "${created}" ]; then
    sql -Q "IF DB_ID('x094') IS NOT NULL BEGIN ALTER DATABASE x094 SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE x094; END" >/dev/null 2>&1 || true
  fi
  [ -n "${id}" ] && docker rm -f "${id}" >/dev/null 2>&1 || true
  rm -f "${SECRET_SQL}"
}
trap cleanup EXIT
printf "LOAD '%s';\nCREATE SECRET x094 (TYPE mssql, host '127.0.0.1', port %s, database 'x094', user 'sa', password '%s', trust_server_certificate true);\n" \
  "${EXT}" "${PORT}" "${PW}" >"${SECRET_SQL}"
if [ -z "${EXISTING}" ]; then
  id="$(docker create --name "${CONTAINER}" -p "127.0.0.1:${PORT}:1433" -e ACCEPT_EULA=Y -e MSSQL_SA_PASSWORD "${IMAGE}")"
  docker start "${id}" >/dev/null
fi
for _ in $(seq 1 90); do sql -Q "SELECT 1" >/dev/null 2>&1 && break; sleep 2; done
sql -b -Q "SELECT @@VERSION" | head -3
sql -b -Q "IF DB_ID('x094') IS NOT NULL THROW 50000, 'database x094 exists in this container; not touching it', 1; CREATE DATABASE x094"
created=1
sql -b -d x094 -Q "ALTER DATABASE SCOPED CONFIGURATION SET PREVIEW_FEATURES = ON"
# A marker of this run, so the plan-cache statistics below are this run's alone (no FREEPROCCACHE: the
# container may be shared).
RUN="x094c_$(openssl rand -hex 4)"
DB="${SCRATCH}/x094c.duckdb"
rm -f "${DB}"
# SQL on stdin, so dot commands work; the CLI at the pin prints a failing statement and goes on.
duck() {
  printf '.mode box\n.maxrows 2000\n.maxwidth 240\n%s\n' "$1" |
    "${DUCKDB}" -unsigned -no-agent -init "${SECRET_SQL}" "${DB}" 2>&1 | grep -v "^-- Loading" || true
}
# q as the JSON text with 9 significant digits (the statement path's form, exact for float32)
json9() { echo "(SELECT '[' || array_to_string(list_transform(v::FLOAT[], lambda e: printf('%.9g', e)), ',') || ']' FROM $1)"; }
# gamma_k = k u / (1 - k u), u = 2^-24 (D2's bounds)
gamma() { echo "(($1)::DOUBLE * pow(2, -24) / (1 - ($1)::DOUBLE * pow(2, -24)))"; }

echo "##### X1c-1: how q travels (1536 dimensions, 2000 random rows)"
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
SELECT setseed(0.094);
CREATE TABLE vr AS SELECT i AS id,
  list_transform(range(1536), lambda k: (random() * 2 - 1)::FLOAT)::FLOAT[1536] AS v FROM range(2000) t(i);
CREATE TABLE q AS SELECT list_transform(range(1536), lambda k: (random() * 2 - 1)::FLOAT)::FLOAT[1536] AS v;
CREATE TABLE x.dbo.vr AS SELECT * FROM vr;
CREATE TABLE x.dbo.q AS SELECT * FROM q;
SELECT * FROM mssql_scan('x', 'SELECT name, TYPE_NAME(user_type_id) AS type, max_length FROM sys.columns WHERE object_id = OBJECT_ID(''dbo.vr'')');
-- the reference: q stored by the bulk wire, every float32 bit
CREATE TABLE ref AS SELECT * FROM mssql_scan('x', 'SELECT r.id,
  VECTOR_DISTANCE(''euclidean'', r.v, q.v) AS e, VECTOR_DISTANCE(''dot'', r.v, q.v) AS d,
  VECTOR_DISTANCE(''cosine'', r.v, q.v) AS c FROM dbo.vr r CROSS JOIN dbo.q q');
"
# A vector's bytes cannot travel as varbinary: the server refuses the conversion either way (529), from a
# literal, from a variable, and from a varbinary parameter of sp_executesql.
sql -d x094 -Q "SELECT CAST(CAST(0xA9010300000000000000803F0000004000004040 AS varbinary(max)) AS vector(3))" 2>&1 | grep -E "^Msg|conversion" || true
sql -d x094 -Q "SELECT CAST(CAST('[1,2,3]' AS vector(3)) AS varbinary(max))" 2>&1 | grep -E "^Msg|conversion" || true
sql -d x094 -Q "DECLARE @b varbinary(max) = 0xA9010300000000000000803F0000004000004040; SELECT CAST(@b AS vector(3))" 2>&1 | grep -E "^Msg|conversion" || true
sql -d x094 -Q "EXEC sp_executesql N'SELECT CAST(@b AS vector(3))', N'@b varbinary(max)', @b = 0xA9010300000000000000803F0000004000004040" 2>&1 | grep -E "^Msg|conversion" || true
run_form() {
  local name="$1" expr="$2" value="$3"
  echo "--- ${name}"
  duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
DROP TABLE IF EXISTS got;
SET VARIABLE qv = ${value};
SELECT typeof(getvariable('qv')) AS sent_as;
CREATE TABLE got AS SELECT * FROM mssql_scan_params('x', 'SELECT r.id,
  VECTOR_DISTANCE(''euclidean'', r.v, ${expr}) AS e, VECTOR_DISTANCE(''dot'', r.v, ${expr}) AS d,
  VECTOR_DISTANCE(''cosine'', r.v, ${expr}) AS c FROM dbo.vr r', {'q': getvariable('qv')});
SELECT '${name}' AS form, count(*) AS rows,
  count(*) FILTER (WHERE g.e = r.e AND g.d = r.d AND g.c = r.c) AS bit_equal_to_stored_q
FROM got g JOIN ref r USING (id);
"
}
run_form json_9_digits "CAST(@q AS vector(1536))" "$(json9 q)"
run_form json_duckdb_text "CAST(@q AS vector(1536))" "(SELECT v::VARCHAR FROM q)"

# The extension's own vector(n) parameter (spec 094 P1): VECTORTYPE on a session granted VECTORSUPPORT (x),
# the JSON text on one without it (xj); every distance against the stored q.
echo "--- vector(1536) parameter, VECTORTYPE (x) and JSON (xj)"
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
SET mssql_vector_support = false;
ATTACH '' AS xj (TYPE mssql, SECRET x094);
SET VARIABLE qv = (SELECT v FROM q);
SELECT 'vector_param_' || s AS form, count(*) AS rows,
  count(*) FILTER (WHERE g.e = r.e AND g.d = r.d AND g.c = r.c) AS bit_equal_to_stored_q
FROM (SELECT 'native' AS s, * FROM mssql_scan_params('x', 'SELECT r.id, VECTOR_DISTANCE(''euclidean'', r.v, @q) AS e,
        VECTOR_DISTANCE(''dot'', r.v, @q) AS d, VECTOR_DISTANCE(''cosine'', r.v, @q) AS c FROM dbo.vr r', {'q': getvariable('qv')})
      UNION ALL
      SELECT 'json', * FROM mssql_scan_params('xj', 'SELECT r.id, VECTOR_DISTANCE(''euclidean'', r.v, @q) AS e,
        VECTOR_DISTANCE(''dot'', r.v, @q) AS d, VECTOR_DISTANCE(''cosine'', r.v, @q) AS c FROM dbo.vr r', {'q': getvariable('qv')})) g
  JOIN ref r USING (id) GROUP BY s ORDER BY s;
"

echo "--- server CPU per call: 20 calls of each form (sys.dm_exec_query_stats)"
calls=""
for _ in $(seq 1 20); do
  calls+="SELECT count(*) FROM mssql_scan_params('x', 'SELECT TOP (10) r.id FROM dbo.vr r ORDER BY VECTOR_DISTANCE(''cosine'', r.v, @q) /*${RUN}_bin*/', {'q': getvariable('qv')});
SELECT count(*) FROM mssql_scan_params('xj', 'SELECT TOP (10) r.id FROM dbo.vr r ORDER BY VECTOR_DISTANCE(''cosine'', r.v, @q) /*${RUN}_json*/', {'q': getvariable('qv')});
"
done
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
SET mssql_vector_support = false;
ATTACH '' AS xj (TYPE mssql, SECRET x094);
SET VARIABLE qv = (SELECT v FROM q);
${calls}
" >/dev/null
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
SELECT * FROM mssql_scan('x', 'SELECT CASE WHEN t.text LIKE ''%${RUN}_bin%'' THEN ''vector'' ELSE ''json'' END AS form,
  s.execution_count AS calls, s.total_worker_time / s.execution_count AS worker_us_per_call,
  s.total_elapsed_time / s.execution_count AS elapsed_us_per_call, s.plan_generation_num AS plan_generation
FROM sys.dm_exec_query_stats s CROSS APPLY sys.dm_exec_sql_text(s.sql_handle) t
WHERE t.text LIKE ''%${RUN}[_]%'' AND t.text NOT LIKE ''%dm[_]exec[_]query[_]stats%''') ORDER BY form;
"

if [ -n "${X094_ONLY_TRANSPORT:-}" ]; then
  exit 0
fi

echo "##### X1c-2: zero, denormal-scale and huge-component vectors (4 dimensions), every metric, against DuckDB"
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
CREATE OR REPLACE TABLE edge AS SELECT * FROM (VALUES
  (1, 'normal', [0.5, -0.25, 1, 2]::FLOAT[4]),
  (2, 'zero', [0, 0, 0, 0]::FLOAT[4]),
  (3, 'denormal_1e-30', [1e-30, -2e-30, 3e-30, 1e-30]::FLOAT[4]),
  (4, 'subnormal_1e-40', [1e-40, 2e-40, -1e-40, 3e-40]::FLOAT[4]),
  (5, 'tiny_normal_1e-19', [1e-19, 2e-19, -1e-19, 3e-19]::FLOAT[4]),
  (6, 'huge_1e30', [1e30, -2e30, 3e30, 1e30]::FLOAT[4]),
  (7, 'max_3e38', [3e38, 3e38, -3e38, 3e38]::FLOAT[4]),
  (8, 'parallel_x1000', [500, -250, 1000, 2000]::FLOAT[4]),
  (9, 'opposite', [-0.5, 0.25, -1, -2]::FLOAT[4]),
  (10, 'null', NULL::FLOAT[4])) t(id, kind, v);
CREATE TABLE x.dbo.edge AS SELECT * FROM edge;
"
# Each row against each other row as q, metric by metric, in a TRY / CATCH so one error does not end the run.
sql -b -d x094 -Q "
CREATE TABLE dbo.edge_res (vid int, qid int, metric varchar(10), val float NULL, err nvarchar(400) NULL);
DECLARE @v int, @q int, @m varchar(10), @r float;
DECLARE c CURSOR LOCAL FAST_FORWARD FOR
  SELECT a.id, b.id, m.m FROM dbo.edge a CROSS JOIN dbo.edge b
    CROSS JOIN (VALUES ('euclidean'), ('dot'), ('cosine'), ('norm2')) m(m);
OPEN c;
FETCH NEXT FROM c INTO @v, @q, @m;
WHILE @@FETCH_STATUS = 0
BEGIN
  BEGIN TRY
    SET @r = NULL;
    IF @m = 'norm2'
      SELECT @r = VECTOR_NORM(a.v, 'norm2') FROM dbo.edge a WHERE a.id = @v;
    ELSE
      SELECT @r = VECTOR_DISTANCE(@m, a.v, b.v) FROM dbo.edge a, dbo.edge b WHERE a.id = @v AND b.id = @q;
    INSERT dbo.edge_res VALUES (@v, @q, @m, @r, NULL);
  END TRY
  BEGIN CATCH
    INSERT dbo.edge_res VALUES (@v, @q, @m, NULL, CONCAT(ERROR_NUMBER(), ': ', ERROR_MESSAGE()));
  END CATCH
  FETCH NEXT FROM c INTO @v, @q, @m;
END
"
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
CREATE OR REPLACE TABLE loc AS
  SELECT a.id AS vid, b.id AS qid, m.metric,
    CASE m.metric WHEN 'euclidean' THEN array_distance(a.v, b.v) WHEN 'dot' THEN array_negative_inner_product(a.v, b.v)
      WHEN 'cosine' THEN array_cosine_distance(a.v, b.v)
      ELSE sqrt(list_sum(list_transform(a.v::FLOAT[], lambda e: e::DOUBLE * e))) END AS val
  FROM edge a, edge b, (VALUES ('euclidean'), ('dot'), ('cosine'), ('norm2')) m(metric);
CREATE OR REPLACE TABLE srv AS SELECT * FROM x.dbo.edge_res;
-- every pair where the server and DuckDB do not give the same float32 value (NULL against NULL is equal)
SELECT ea.kind AS v, eb.kind AS q, l.metric, l.val AS duckdb, s.val AS server, s.err
FROM loc l JOIN srv s ON s.vid = l.vid AND s.qid = l.qid AND s.metric = l.metric
  JOIN edge ea ON ea.id = l.vid JOIN edge eb ON eb.id = l.qid
WHERE (l.metric <> 'norm2' OR l.qid = 1)
  AND NOT (l.val IS NOT DISTINCT FROM TRY_CAST(s.val AS FLOAT)::DOUBLE AND s.err IS NULL)
ORDER BY l.metric, l.vid, l.qid;
"

echo "##### X1c-3: near-duplicate and near-parallel vectors, the measured error against D2's a-priori bounds"
for n in 384 1536; do
  duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
SELECT setseed(0.0943);
CREATE OR REPLACE TABLE q${n} AS SELECT list_transform(range(${n}), lambda k: (random() * 2 - 1)::FLOAT)::FLOAT[${n}] AS v;
-- near-duplicates: q + eps * noise; near-parallel: c * q + c * eps * noise; and plain random rows
CREATE OR REPLACE TABLE near${n} AS
  SELECT row_number() OVER () AS id, kind, eps, c, v FROM (
    SELECT 'dup' AS kind, eps, 1.0 AS c,
      list_transform((SELECT v FROM q${n})::FLOAT[], lambda e: (e + eps * (random() * 2 - 1))::FLOAT)::FLOAT[${n}] AS v
      FROM (VALUES (1e-2), (1e-4), (1e-6), (1e-7), (0.0)) t(eps), range(40)
    UNION ALL
    SELECT 'par', eps, c,
      list_transform((SELECT v FROM q${n})::FLOAT[], lambda e: (c * e + c * eps * (random() * 2 - 1))::FLOAT)::FLOAT[${n}]
      FROM (VALUES (1e-4), (1e-6), (0.0)) t(eps), (VALUES (0.001), (0.5), (3.0), (1000.0), (-1.0)) cc(c), range(20)
    UNION ALL
    SELECT 'rand', NULL, NULL, list_transform(range(${n}), lambda k: (random() * 2 - 1)::FLOAT)::FLOAT[${n}]
      FROM range(200));
CREATE TABLE x.dbo.near${n} AS SELECT id, v FROM near${n};
CREATE TABLE x.dbo.q${n} AS SELECT * FROM q${n};
CREATE OR REPLACE TABLE srv AS SELECT * FROM mssql_scan('x', 'SELECT r.id,
  VECTOR_DISTANCE(''euclidean'', r.v, q.v) AS e, VECTOR_DISTANCE(''dot'', r.v, q.v) AS d,
  VECTOR_DISTANCE(''cosine'', r.v, q.v) AS c FROM dbo.near${n} r CROSS JOIN dbo.q${n} q');
CREATE OR REPLACE TABLE loc AS SELECT r.id, r.kind, r.eps, r.c AS scale,
  array_distance(r.v, q.v) AS e, array_negative_inner_product(r.v, q.v) AS d, array_cosine_distance(r.v, q.v) AS c,
  sqrt(list_sum(list_transform(r.v::FLOAT[], lambda e: e::DOUBLE * e))) AS nv,
  sqrt(list_sum(list_transform(q.v::FLOAT[], lambda e: e::DOUBLE * e))) AS nq
FROM near${n} r, q${n} q;
-- ratio = |server - duckdb| / bound; every ratio must be <= 1
SELECT ${n} AS dims, l.kind, count(*) AS rows,
  count(*) FILTER (WHERE s.e::FLOAT = l.e) AS e_equal,
  max(abs(s.e * s.e - l.e::DOUBLE * l.e) / (2 * $(gamma "${n} + 2") * (l.nv + l.nq) ^ 2)) AS e_sq_ratio,
  max(abs(s.d - l.d) / (2 * $(gamma "${n} + 1") * l.nv * l.nq)) AS d_ratio,
  max(abs(s.c - l.c) / (4 * $(gamma "${n} + 2"))) AS c_ratio,
  max(abs(s.c - l.c)) AS c_max_abs, min(l.c) AS c_min, max(l.c) AS c_max
FROM srv s JOIN loc l USING (id) GROUP BY l.kind ORDER BY l.kind;
-- the near-duplicates' euclidean distance near zero: the relative error, where a relative bound would fail
SELECT ${n} AS dims, eps, max(abs(s.e - l.e) / nullif(l.e, 0)) AS e_max_rel, min(l.e) AS e_min,
  count(*) FILTER (WHERE (s.e = 0) <> (l.e = 0)) AS zero_disagree
FROM srv s JOIN loc l USING (id) WHERE l.kind = 'dup' GROUP BY eps ORDER BY eps;
"
done

echo "##### X1c-4: conditions widened by D2's bounds (and the zero-vector rescue) against DuckDB's rows, 384 dimensions"
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
CREATE OR REPLACE TABLE z384 AS SELECT * FROM (VALUES
  (10001, [0 for k in range(384)]::FLOAT[384]),
  (10002, [1e-30 * (k % 3 - 1) for k in range(384)]::FLOAT[384]),
  (10003, [1e30 * (k % 3 - 1) for k in range(384)]::FLOAT[384]),
  (10004, NULL::FLOAT[384])) t(id, v);
INSERT INTO x.dbo.near384 SELECT * FROM z384;
CREATE OR REPLACE TABLE allv AS SELECT id, v FROM near384 UNION ALL SELECT * FROM z384;
CREATE OR REPLACE TABLE dist AS SELECT a.id, array_cosine_distance(a.v, q.v) AS c, array_distance(a.v, q.v) AS e,
  array_negative_inner_product(a.v, q.v) AS d FROM allv a, q384 q;
SELECT 'cosine<0.001' AS cond, count(*) FILTER (WHERE c < 0.001) AS duckdb_rows FROM dist
UNION ALL SELECT 'cosine<0.5', count(*) FILTER (WHERE c < 0.5) FROM dist
UNION ALL SELECT 'cosine>0.5', count(*) FILTER (WHERE c > 0.5) FROM dist
UNION ALL SELECT 'cosine>1.0', count(*) FILTER (WHERE c > 1.0) FROM dist
UNION ALL SELECT 'cosine>=1.5', count(*) FILTER (WHERE c >= 1.5) FROM dist
UNION ALL SELECT 'euclidean<0.01', count(*) FILTER (WHERE e < 0.01) FROM dist
UNION ALL SELECT 'euclidean<5', count(*) FILTER (WHERE e < 5.0) FROM dist
UNION ALL SELECT 'euclidean>5', count(*) FILTER (WHERE e > 5.0) FROM dist
UNION ALL SELECT 'dot<-50', count(*) FILTER (WHERE d < -50) FROM dist
UNION ALL SELECT 'dot>0', count(*) FILTER (WHERE d > 0) FROM dist;
-- the ids DuckDB keeps that the widened server condition must keep too
CREATE OR REPLACE TABLE x.dbo.duck_keep AS
  SELECT 'cosine>0.5' AS cond, id FROM dist WHERE c > 0.5 UNION ALL SELECT 'cosine>1.0', id FROM dist WHERE c > 1.0
  UNION ALL SELECT 'cosine>=1.5', id FROM dist WHERE c >= 1.5 UNION ALL SELECT 'euclidean>5', id FROM dist WHERE e > 5.0
  UNION ALL SELECT 'dot>0', id FROM dist WHERE d > 0 UNION ALL SELECT 'cosine<0.5', id FROM dist WHERE c < 0.5
  UNION ALL SELECT 'euclidean<5', id FROM dist WHERE e < 5.0 UNION ALL SELECT 'dot<-50', id FROM dist WHERE d < -50;
"
sql -d x094 -s '|' -W -Q "
DECLARE @g386 float = (386 * POWER(2e0, -24)) / (1 - 386 * POWER(2e0, -24));
DECLARE @g385 float = (385 * POWER(2e0, -24)) / (1 - 385 * POWER(2e0, -24));
DECLARE @nq float = (SELECT VECTOR_NORM(v, 'norm2') FROM dbo.q384);
CREATE TABLE #srv (cond varchar(20), id bigint);
BEGIN TRY
INSERT #srv SELECT 'cosine>0.5', r.id FROM dbo.near384 r, dbo.q384 q WHERE VECTOR_DISTANCE('cosine', r.v, q.v) > 0.5 - 4 * @g386 OR VECTOR_NORM(r.v, 'norminf') = 0;
END TRY BEGIN CATCH PRINT CONCAT('cosine>0.5: ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
BEGIN TRY
INSERT #srv SELECT 'cosine>1.0', r.id FROM dbo.near384 r, dbo.q384 q WHERE VECTOR_DISTANCE('cosine', r.v, q.v) > 1.0 - 4 * @g386 OR VECTOR_NORM(r.v, 'norminf') = 0;
END TRY BEGIN CATCH PRINT CONCAT('cosine>1.0: ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
BEGIN TRY
INSERT #srv SELECT 'cosine>=1.5', r.id FROM dbo.near384 r, dbo.q384 q WHERE VECTOR_DISTANCE('cosine', r.v, q.v) >= 1.5 - 4 * @g386 OR VECTOR_NORM(r.v, 'norminf') = 0;
END TRY BEGIN CATCH PRINT CONCAT('cosine>=1.5: ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
BEGIN TRY
INSERT #srv SELECT 'cosine<0.5', r.id FROM dbo.near384 r, dbo.q384 q WHERE VECTOR_DISTANCE('cosine', r.v, q.v) < 0.5 + 4 * @g386;
END TRY BEGIN CATCH PRINT CONCAT('cosine<0.5: ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
BEGIN TRY
INSERT #srv SELECT 'euclidean>5', r.id FROM dbo.near384 r, dbo.q384 q
  WHERE SQUARE(VECTOR_DISTANCE('euclidean', r.v, q.v)) > SQUARE(5.0) - 2 * @g386 * SQUARE(VECTOR_NORM(r.v, 'norm2') + @nq);
END TRY BEGIN CATCH PRINT CONCAT('euclidean>5: ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
BEGIN TRY
INSERT #srv SELECT 'euclidean<5', r.id FROM dbo.near384 r, dbo.q384 q
  WHERE SQUARE(VECTOR_DISTANCE('euclidean', r.v, q.v)) < SQUARE(5.0) + 2 * @g386 * SQUARE(VECTOR_NORM(r.v, 'norm2') + @nq);
END TRY BEGIN CATCH PRINT CONCAT('euclidean<5: ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
BEGIN TRY
INSERT #srv SELECT 'dot>0', r.id FROM dbo.near384 r, dbo.q384 q
  WHERE VECTOR_DISTANCE('dot', r.v, q.v) > 0 - 2 * @g385 * VECTOR_NORM(r.v, 'norm2') * @nq;
END TRY BEGIN CATCH PRINT CONCAT('dot>0: ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
BEGIN TRY
INSERT #srv SELECT 'dot<-50', r.id FROM dbo.near384 r, dbo.q384 q
  WHERE VECTOR_DISTANCE('dot', r.v, q.v) < -50 + 2 * @g385 * VECTOR_NORM(r.v, 'norm2') * @nq;
END TRY BEGIN CATCH PRINT CONCAT('dot<-50: ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
SELECT k.cond, COUNT(*) AS duckdb_rows, SUM(CASE WHEN s.id IS NULL THEN 1 ELSE 0 END) AS lost_by_server,
  STRING_AGG(CASE WHEN s.id IS NULL THEN CAST(k.id AS varchar(10)) END, ',') AS lost_ids,
  (SELECT COUNT(*) FROM #srv s2 WHERE s2.cond = k.cond) AS server_rows
FROM dbo.duck_keep k LEFT JOIN #srv s ON s.cond = k.cond AND s.id = k.id GROUP BY k.cond ORDER BY k.cond;
-- which function raises 8115 on the huge-component row (10003, components +-1e30, 384 dimensions)
DECLARE @f varchar(20), @r float;
DECLARE f CURSOR LOCAL FAST_FORWARD FOR SELECT f FROM (VALUES ('euclidean'), ('dot'), ('cosine'), ('norm2'), ('norm1'), ('norminf')) t(f);
OPEN f; FETCH NEXT FROM f INTO @f;
WHILE @@FETCH_STATUS = 0
BEGIN
  BEGIN TRY
    IF @f LIKE 'norm%' SELECT @r = VECTOR_NORM(r.v, @f) FROM dbo.near384 r WHERE r.id = 10003;
    ELSE SELECT @r = VECTOR_DISTANCE(@f, r.v, q.v) FROM dbo.near384 r, dbo.q384 q WHERE r.id = 10003;
    PRINT CONCAT('huge row, ', @f, ': ', CONVERT(varchar(40), @r, 3));
  END TRY BEGIN CATCH PRINT CONCAT('huge row, ', @f, ': ', ERROR_NUMBER(), ': ', ERROR_MESSAGE()); END CATCH
  FETCH NEXT FROM f INTO @f;
END
" 2>&1 || true

echo "##### X1c-5: NULL / NaN placement emulated under ORDER BY (cosine, q = the 'normal' row), against DuckDB"
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
SELECT 'duckdb ASC' AS how, string_agg(kind, ',' ORDER BY array_cosine_distance(e.v, q.v), e.id) AS kinds
  FROM edge e, (SELECT v FROM edge WHERE id = 1) q
UNION ALL SELECT 'duckdb DESC', string_agg(kind, ',' ORDER BY array_cosine_distance(e.v, q.v) DESC, e.id)
  FROM edge e, (SELECT v FROM edge WHERE id = 1) q
UNION ALL SELECT 'duckdb ASC NULLS FIRST', string_agg(kind, ',' ORDER BY array_cosine_distance(e.v, q.v) NULLS FIRST, e.id)
  FROM edge e, (SELECT v FROM edge WHERE id = 1) q;
SELECT * FROM mssql_scan('x', 'SELECT ''server ASC'' AS how, STRING_AGG(e.kind, '','') WITHIN GROUP (ORDER BY
    CASE WHEN e.v IS NULL THEN 1 ELSE 0 END, CASE WHEN VECTOR_NORM(e.v, ''norm2'') = 0 THEN 1 ELSE 0 END,
    VECTOR_DISTANCE(''cosine'', e.v, q.v), e.id) AS kinds FROM dbo.edge e CROSS JOIN (SELECT v FROM dbo.edge WHERE id = 1) q
  UNION ALL SELECT ''server DESC'', STRING_AGG(e.kind, '','') WITHIN GROUP (ORDER BY
    CASE WHEN e.v IS NULL THEN 1 ELSE 0 END, CASE WHEN VECTOR_NORM(e.v, ''norm2'') = 0 THEN 0 ELSE 1 END,
    VECTOR_DISTANCE(''cosine'', e.v, q.v) DESC, e.id) FROM dbo.edge e CROSS JOIN (SELECT v FROM dbo.edge WHERE id = 1) q');
"

echo "##### X1d: a float16 vector(n) column (384 dimensions, the 200 random rows)"
duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
SELECT mssql_exec('x', 'CREATE TABLE dbo.h384 (id bigint NOT NULL PRIMARY KEY, h vector(384, float16) NULL, v vector(384) NULL)');
SELECT mssql_invalidate_cache('x');
INSERT INTO x.dbo.h384 SELECT id, v, v FROM near384 WHERE kind = 'rand';
SELECT count(*) AS h_rows FROM x.dbo.h384;
"
run_h() {
  local name="$1" expr="$2" local_rhs="$3"
  echo "--- ${name}"
  duck "
ATTACH '' AS x (TYPE mssql, SECRET x094);
SET VARIABLE qjson = $(json9 q384);
DROP TABLE IF EXISTS got;
CREATE TABLE got AS SELECT * FROM mssql_scan_params('x', 'SELECT r.id,
  VECTOR_DISTANCE(''euclidean'', r.h, ${expr}) AS e, VECTOR_DISTANCE(''dot'', r.h, ${expr}) AS d,
  VECTOR_DISTANCE(''cosine'', r.h, ${expr}) AS c FROM dbo.h384 r', {'q': getvariable('qjson')});
-- DuckDB over the values read (each float16 exactly, as FLOAT) and the float32 q (or the float32 column)
CREATE OR REPLACE TABLE loc AS SELECT r.id, array_distance(r.h, ${local_rhs}) AS e,
  array_negative_inner_product(r.h, ${local_rhs}) AS d, array_cosine_distance(r.h, ${local_rhs}) AS c
FROM x.dbo.h384 r, q384 q;
SELECT '${name}' AS form, count(*) AS rows, count(*) FILTER (WHERE g.c::FLOAT = l.c) AS c_equal,
  count(*) FILTER (WHERE g.e::FLOAT = l.e) AS e_equal,
  max(abs(g.e - l.e) / l.e) AS e_max_rel, max(abs(g.d - l.d)) AS d_max_abs, max(abs(g.c - l.c)) AS c_max_abs
FROM got g JOIN loc l USING (id);
"
}
run_h float16_col_float32_q "CAST(@q AS vector(384))" "q.v"
run_h float16_col_float16_q "CAST(@q AS vector(384, float16))" "q.v"
run_h float16_col_float32_col "r.v" "r.v"
