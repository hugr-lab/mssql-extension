"""Spec 102: what a Linux process keeps after a statement ran three times (its anonymous memory, /proc/<pid>/status).

  python3 /w/linux_rss.py loadable|static [part of a case's name ...]

In a container with Python and a stock duckdb 2.0.1 (`loadable`, through linux_rss_child.py). Mounts: /w this directory, /dl
the CI artifacts mssql-extension-linux_amd64 and duckdb-cli-linux_amd64 (`static`: the extension linked in), /bak two backups
of a large dbo.events, load_full.bak and load_xpress.bak (compressed). Environment: DSN102 the connection string of a
throwaway database, PW102 its password (masked in the output), TAGN a name for the tables written, and
MALLOC_MMAP_THRESHOLD_=65536 for "malloc returned". The database's tables, all by SELECT ... INTO:
  dbo.n    1,000,000 rows: id int, b bigint, f float, d datetime2, v varchar(36)
  dbo.v    10,000 rows: id int, s varchar(max) of 18,000 characters
  dbo.one  one row: id int, s varchar(max) of 100,000,000 characters
  dbo.g    40,000 rows: id int, g geometry (a point's STBuffer(1)), x xml, q sql_variant
  1,500 tables of 26 columns for "preload and list tables"
"""
import os, re, subprocess, sys, threading, time
kind = sys.argv[1]; only = sys.argv[2:]; dsn = os.environ['DSN102']
pw = os.environ.get('PW102', '')
TAG = os.environ.get('TAGN', kind)
def rss(p):
    for l in open(f'/proc/{p}/status'):
        if l.startswith('RssAnon'): return int(l.split()[1]) / 1024
A = f"ATTACH '{dsn}' AS s (TYPE mssql);"
MEM = "SELECT 'counted ' || coalesce(string_agg(tag || ' ' || round(memory_usage_bytes/1e6,1), ', '), '0') FROM duckdb_memory() WHERE memory_usage_bytes > 50000;"
u = ' UNION ALL '.join(['SELECT sum(length(s)) l FROM s.dbo.v'] * 6)
C = {
 'scan varchar(max) x6': (A, f"SELECT sum(l) FROM ({u});"),
 'scan narrow x6': (A, "SELECT sum(l) FROM (" + ' UNION ALL '.join(['SELECT sum(length(v) + id % 3) l FROM s.dbo.n'] * 6) + ");"),
 'one value 100 MB': (A, "SELECT length(s) FROM s.dbo.one;"),
 'geometry, xml, variant': (A, "SELECT count(g), max(length(x::varchar)), max(q::varchar) FROM s.dbo.g;"),
 'BCP insert 190 MB': (A + f"CREATE TABLE s.dbo.b_{TAG} (id int, s varchar);", f"INSERT INTO s.dbo.b_{TAG} SELECT range::int, repeat(md5(range::varchar), 600) FROM range(10000);"),
 'VALUES insert': (A + "SET mssql_insert_use_bcp=false;" + f"CREATE TABLE s.dbo.q_{TAG} (id int, s varchar);", f"INSERT INTO s.dbo.q_{TAG} SELECT range::int, repeat(md5(range::varchar), 100) FROM range(6000);"),
 'preload and list tables': (A, "SELECT mssql_preload_catalog('s'); SELECT count(*) FROM duckdb_columns() WHERE database_name='s';"),
 'control: same rows, DuckDB': ("", "SELECT max(length(s)), max(s) > 'a' FROM (SELECT range::int, repeat(md5(range::varchar), 600) s FROM range(10000));"),
 'backup scan 376 MB': ("", "SELECT count(*), sum(hash(e)) FROM mssql_backup_scan('/bak/load_full.bak','dbo','events') e;"),
 'backup scan compressed': ("", "SELECT count(*), sum(hash(e)) FROM mssql_backup_scan('/bak/load_xpress.bak','dbo','events') e;"),
}
def run(name, setup, q):
    cmd = ['python3', '/w/linux_rss_child.py'] if kind == 'loadable' else ['/dl/duckdb-cli-linux_amd64/duckdb', '-unsigned', '-noheader', '-list']
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    peak = [0]; stop = []
    def sample():
        while not stop:
            try: peak[0] = max(peak[0], rss(p.pid) or 0)
            except Exception: return
            time.sleep(0.005)
    def do(sql):
        for s in [x.strip() for x in sql.split(';') if x.strip()] if ';' not in dsn or 'ATTACH' not in sql else re.split(r';(?=[A-Z]|$)(?![^\']*\' AS s)', sql):
            if s.strip(): p.stdin.write(s.strip() + ';\n')
        p.stdin.write('.print DONE\n'); p.stdin.flush(); out = []
        while True:
            l = p.stdout.readline()
            if not l or l.strip() == 'DONE': return out
            out.append(l.strip())
    out = do("SET memory_limit='1GB'; SET threads=4; SELECT 1;") + do(setup)
    time.sleep(.3); base = rss(p.pid)
    threading.Thread(target=sample, daemon=True).start()
    t = time.time(); r1 = do(q); held1 = rss(p.pid); p1 = peak[0]
    r2 = do(q); r3 = do(q); t = time.time() - t; time.sleep(3)
    held3 = rss(p.pid); m = do(MEM); stop.append(1)
    err = [x for x in out + r1 + r2 + r3 if 'rror' in x or 'ERR' in x]
    msg = f"{TAG:10} {name:24} base {base:6.0f} | peak {p1:6.0f} / {peak[0]:6.0f} | held after 1: {held1:6.0f}, after 3: {held3:6.0f} | {''.join(m)} | {t:.0f}s {err[:1] if err else r3[-1:]}"
    if pw: msg = msg.replace(pw, '***')
    print(re.sub(r'(?i)(password|pwd)=[^;\' ]*', r'\1=***', msg)[:330], flush=True)
    p.stdin.close(); p.wait()
for n, (s, q) in C.items():
    if not only or any(o in n for o in only): run(n, s, q)
