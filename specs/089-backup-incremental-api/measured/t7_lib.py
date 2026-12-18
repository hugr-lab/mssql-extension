"""Spec 089 task 7: helpers. Each check makes a fresh lake under $T7_WORK (else a temporary directory) (DuckDB metadata file, local data path)."""
import os, shutil, tempfile
import duckdb

WORK = os.environ.get("T7_WORK") or tempfile.mkdtemp(prefix="t7_ducklake_")


def fresh(name, inline=None, encrypted=False, con=None):
    d = os.path.join(WORK, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(os.path.join(d, "data"))
    con = con or duckdb.connect()
    con.execute("SET memory_limit='16GB'")
    con.execute("LOAD ducklake")
    opts = [f"DATA_PATH '{d}/data/'"]
    if inline is not None:
        opts.append(f"DATA_INLINING_ROW_LIMIT {inline}")
    if encrypted:
        opts.append("ENCRYPTED")
    con.execute(f"ATTACH 'ducklake:{d}/meta.ducklake' AS lake ({', '.join(opts)})")
    return con, d


def q(con, sql):
    return con.execute(sql).fetchall()


def section(title):
    print("\n=== " + title)


def attempt(label, fn):
    try:
        r = fn()
        print(f"  [ok]   {label}" + (f": {r}" if r is not None else ""))
        return True
    except Exception as e:
        msg = str(e).splitlines()[0][:220]
        print(f"  [fail] {label}: {type(e).__name__}: {msg}")
        return False


