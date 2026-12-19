#!/usr/bin/env bash
# Spec 094 X8 (measured/X8.md): a kNN over real embeddings against a SQL Server 2025 reached through MSSQL_TESTDB_DSN
# (the integration tests' variable; a throwaway server: the scripts create and drop dbo.x8_emb).
#   run.sh <duckdb> setup <data dir> <work dir>   load the table; the held-out queries and the rows into <work dir>
#   run.sh <duckdb> bench <work dir> [timed] [full] [k]
#   run.sh <duckdb> cleanup
# The data: Qdrant/dbpedia-entities-openai3-text-embedding-3-large-1536-100K (Hugging Face), its three parquet files.
# Rendered SQL holding the DSN lives in 0600 files, removed after; any password in the output is masked.
set -uo pipefail
DUCKDB="$1"
MODE="$2"
HERE="$(cd "$(dirname "$0")" && pwd)"
: "${MSSQL_TESTDB_DSN:?set MSSQL_TESTDB_DSN}"
umask 077
TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT
mask() { sed -E 's/(Password=)[^;]*/\1***/g'; }
case "${MODE}" in
setup)
  python3 -I - "${HERE}/setup.sql.in" "${MSSQL_TESTDB_DSN}" "$3" "$4" "${TMP}/setup.sql" <<'PY'
import sys
src, dsn, data, work, out = sys.argv[1:6]
s = open(src).read().replace('@DSN@', dsn).replace('@DATA@', data).replace('@WORK@', work)
open(out, 'w').write(s)
PY
  "${DUCKDB}" -no-agent < "${TMP}/setup.sql" 2>&1 | mask
  ;;
bench)
  shift 2
  python3 -I "${HERE}/bench.py" "${DUCKDB}" "$@"
  ;;
cleanup)
  printf ".mode list\nATTACH '%s' AS x8 (TYPE mssql);\nSELECT mssql_exec('x8', 'DROP TABLE IF EXISTS dbo.x8_emb');\n" \
    "${MSSQL_TESTDB_DSN}" > "${TMP}/cleanup.sql"
  "${DUCKDB}" -no-agent < "${TMP}/cleanup.sql" 2>&1 | mask
  ;;
esac
