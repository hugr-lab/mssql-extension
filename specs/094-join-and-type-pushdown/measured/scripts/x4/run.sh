#!/usr/bin/env bash
# Spec 094 X4 (measured/X4.md): runs one of this directory's generators against a SQL Server reached through
# MSSQL_TESTDB_DSN (the integration tests' variable; a throwaway database: the scripts create and drop dbo.x4*), in a
# DuckDB CLI that can LOAD spatial.
#   run.sh <duckdb> exact_methods.py | margin.py | degenerate_geography.py
#   run.sh <duckdb> cost.sql            (T-SQL: run it with sqlcmd instead; it prints each form's CPU and wall time)
set -euo pipefail
DUCKDB="$1"
HERE="$(cd "$(dirname "$0")" && pwd)"
: "${MSSQL_TESTDB_DSN:?set MSSQL_TESTDB_DSN}"
umask 077
TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT
python3 -I "${HERE}/$2" > "${TMP}/x4.sql.in"
python3 -I -c 'import os, sys; s = open(sys.argv[1]).read().replace("__DSN__", os.environ["MSSQL_TESTDB_DSN"]); open(sys.argv[2], "w").write(s)' \
  "${TMP}/x4.sql.in" "${TMP}/x4.sql"
"${DUCKDB}" -no-agent < "${TMP}/x4.sql" 2>&1 | sed -E 's/(Password=)[^;]*/\1***/g'
