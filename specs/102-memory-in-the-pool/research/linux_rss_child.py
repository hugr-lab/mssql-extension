import sys, duckdb
c = duckdb.connect(config={'allow_unsigned_extensions': 'true'})
c.execute("LOAD '/dl/mssql-extension-linux_amd64/mssql.duckdb_extension'")
for line in sys.stdin:
    line = line.strip()
    if line.startswith('.print'):
        print(line[7:], flush=True); continue
    try:
        r = c.execute(line).fetchall()
        print(r[-1] if r else '', flush=True)
    except Exception as e:
        print('ERR', str(e)[:160].replace('\n', ' '), flush=True)
