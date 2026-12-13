#!/usr/bin/env python3
"""Spec 094 X8 (measured/X8.md): a kNN over real embeddings, three ways, in one DuckDB session.

  writer -- the statement pushed whole (P1b): TOP (k) by VECTOR_DISTANCE, the server's order and values;
  topn   -- the catalog scan's TOP N (P1a, ATTACH order_pushdown true, remote_pushdown false): TOP (k) on the server,
            DuckDB's TopN above it;
  full   -- today's read with neither (remote_pushdown false): every vector to DuckDB, which computes and sorts.

DuckDB's own answer for the overlap is computed locally over the same FLOAT[1536] values (rows.parquet), exact.
Usage: bench.py <duckdb> <work dir> [queries timed (20)] [full-read queries timed (5)] [k (100)]
The server is MSSQL_TESTDB_DSN; the password never leaves the rendered 0600 files (removed after) or the output.
"""
import csv
import os
import re
import statistics
import subprocess
import sys
import tempfile

DUCKDB, WORK = sys.argv[1], sys.argv[2]
TIMED = int(sys.argv[3]) if len(sys.argv) > 3 else 20
FULL = int(sys.argv[4]) if len(sys.argv) > 4 else 5
K = int(sys.argv[5]) if len(sys.argv) > 5 else 100
DSN = os.environ['MSSQL_TESTDB_DSN']
# Every session within the owner's bound (16-32 GB): DuckDB's default, 80% of RAM, took the machine's memory.
MEMORY_LIMIT = os.environ.get('X8_MEMORY_LIMIT', '16GB')
MASK = re.compile(r'(Password=)[^;]*')


def run(sql, env_extra=None):
    """One DuckDB session over `sql`: stdout and stderr, the password masked."""
    fd, path = tempfile.mkstemp(suffix='.sql')
    try:
        with os.fdopen(fd, 'w') as f:
            f.write(f"SET memory_limit = '{MEMORY_LIMIT}';\n" + sql.replace('@DSN@', DSN))
        env = dict(os.environ)
        env.update(env_extra or {})
        with open(path) as f:
            p = subprocess.run([DUCKDB, '-no-agent'], stdin=f, capture_output=True, text=True, env=env)
        return MASK.sub(r'\1***', p.stdout), MASK.sub(r'\1***', p.stderr)
    finally:
        os.unlink(path)


def query_vectors():
    out, err = run(f".mode csv\n.headers off\nSELECT qid, v::VARCHAR FROM '{WORK}/queries.parquet' ORDER BY qid;\n")
    rows = list(csv.reader(out.splitlines()))
    if not rows:
        sys.exit('no queries: ' + err)
    return [(int(r[0]), r[1]) for r in rows]


def exact_answers(k):
    """DuckDB's top k per query, over the rows the server holds (ties broken by id)."""
    sql = f""".mode csv
.headers off
WITH pairs AS (SELECT q.qid, r.id, array_cosine_distance(r.v::FLOAT[1536], q.v::FLOAT[1536]) AS d
               FROM '{WORK}/queries.parquet' q, '{WORK}/rows.parquet' r)
SELECT qid, id FROM pairs QUALIFY row_number() OVER (PARTITION BY qid ORDER BY d, id) <= {k} ORDER BY qid, d, id;
"""
    out, err = run(sql)
    answers = {}
    for qid, rid in csv.reader(out.splitlines()):
        answers.setdefault(int(qid), []).append(int(rid))
    if not answers:
        sys.exit('no exact answers: ' + err)
    return answers


def knn(catalog, literal, k):
    return (f"SELECT id, array_cosine_distance(v, {literal}::FLOAT[1536]) AS d FROM {catalog}.dbo.x8_emb "
            f"ORDER BY d LIMIT {k};")


ATTACH = """ATTACH '@DSN@' AS x8 (TYPE mssql);
ATTACH '@DSN@' AS x8s (TYPE mssql, remote_pushdown false, order_pushdown true);
ATTACH '@DSN@' AS x8f (TYPE mssql, remote_pushdown false);
"""
FREE = ("SELECT mssql_exec('x8', 'DECLARE @h varbinary(64); DECLARE c CURSOR LOCAL FAST_FORWARD FOR SELECT cp.plan_handle "
        "FROM sys.dm_exec_cached_plans cp CROSS APPLY sys.dm_exec_sql_text(cp.plan_handle) t WHERE t.text LIKE "
        "''%x8[_]emb%'' AND t.text NOT LIKE ''%dm[_]exec%''; OPEN c; FETCH NEXT FROM c INTO @h; WHILE @@FETCH_STATUS = 0 "
        "BEGIN DBCC FREEPROCCACHE(@h) WITH NO_INFOMSGS; FETCH NEXT FROM c INTO @h; END; CLOSE c; DEALLOCATE c;') AS freed;\n")
STATS = ("SELECT CASE WHEN t LIKE '%AS real)%' THEN 'writer' WHEN t LIKE '%VECTOR_DISTANCE%' THEN 'topn' ELSE 'full' END AS "
         "mode, execution_count, total_worker_time / execution_count AS cpu_us, total_elapsed_time / execution_count AS "
         "elapsed_us, total_logical_reads / execution_count AS reads FROM mssql_scan('x8', 'SELECT CAST(t.text AS "
         "nvarchar(max)) AS t, qs.execution_count, qs.total_worker_time, qs.total_elapsed_time, qs.total_logical_reads "
         "FROM sys.dm_exec_query_stats qs CROSS APPLY sys.dm_exec_sql_text(qs.sql_handle) t WHERE t.text LIKE "
         "''%x8[_]emb%'' AND t.text NOT LIKE ''%dm[_]exec%'' AND t.text NOT LIKE ''%freeproccache%''') ORDER BY mode;\n")


def main():
    queries = query_vectors()
    exact = exact_answers(K)
    # One session, the three paths interleaved per query; each result set preceded by a marker row.
    sql = [".mode csv", ".headers off", ATTACH, FREE, ".timer on"]
    plan = []
    for i, (qid, literal) in enumerate(queries):
        modes = ['writer', 'topn'] + (['full'] if i < FULL else [])
        for mode in modes:
            catalog = {'writer': 'x8', 'topn': 'x8s', 'full': 'x8f'}[mode]
            sql.append(f"SELECT 'MARK {mode} {qid}';")
            sql.append(knn(catalog, literal, K))
            plan.append((mode, qid, i < TIMED))
    # The prepared form ($q): the writer has no form for it, so the scan path's TOP N takes it with the value bound.
    sql.append(f"PREPARE knn_q AS SELECT id, array_cosine_distance(v, $1::FLOAT[1536]) AS d FROM x8s.dbo.x8_emb "
               f"ORDER BY d LIMIT {K};")
    for i, (qid, literal) in enumerate(queries[:TIMED]):
        sql.append(f"SELECT 'MARK prepared {qid}';")
        sql.append(f"EXECUTE knn_q({literal}::FLOAT[1536]);")
        plan.append(('prepared', qid, True))
    sql.append(".timer off")
    sql.append(STATS)
    out, err = run("\n".join(sql) + "\n")
    # Parse: a MARK row, its timer line, then the kNN's rows and its timer line.
    results, times, current = {}, {}, None
    pending_mark_timer = False
    for line in out.splitlines():
        if line.startswith('MARK '):
            _, mode, qid = line.split()
            current = (mode, int(qid))
            results[current] = []
            pending_mark_timer = True
            continue
        m = re.match(r'Run Time \(s\): real ([0-9.]+)', line)
        if m:
            if pending_mark_timer:
                pending_mark_timer = False
            elif current:
                times[current] = float(m.group(1))
                current = None
            continue
        if current and re.match(r'^\d+,', line):
            results[current].append(int(line.split(',')[0]))
    stats = [l for l in out.splitlines() if re.match(r'^(writer|topn|full),', l)]
    print(f"queries: {len(queries)}, k = {K}; timed: {TIMED} (full read: {FULL})")
    for mode in ('writer', 'topn', 'full', 'prepared'):
        keys = [key for key in results if key[0] == mode]
        if not keys:
            continue
        overlap = {n: [len(set(results[key][:n]) & set(exact[key[1]][:n])) / n for key in keys] for n in (10, K)}
        timed = [times[key] for key in keys if key in times and (mode == 'full' or keys.index(key) < TIMED)]
        print(f"{mode:9s} n={len(keys):3d}  overlap@10: min {min(overlap[10]):.2f} mean {statistics.mean(overlap[10]):.4f}"
              f"  overlap@{K}: min {min(overlap[K]):.2f} mean {statistics.mean(overlap[K]):.4f}"
              f"  wall median {statistics.median(timed):.3f}s (n={len(timed)})")
    print("server, per execution (dm_exec_query_stats): mode,executions,cpu_us,elapsed_us,logical_reads")
    for line in stats:
        print("  " + line)
    if err.strip():
        print("stderr:", err.strip()[:2000])
    qid, literal = queries[0]
    wire_sql = ".mode csv\n.headers off\n" + ATTACH + "\n".join(
        knn(c, literal, K) for c in ('x8', 'x8s', 'x8f')) + "\n"
    _, wire_err = run(wire_sql, {'MSSQL_COUNTERS': '1'})
    print("wire (MSSQL_COUNTERS, one query each: writer, topn, full):")
    for line in wire_err.splitlines():
        if 'stream close' in line and ('rows=%d ' % K in line or 'rows=99900 ' in line):
            print("  " + line.strip())


if __name__ == '__main__':
    main()
