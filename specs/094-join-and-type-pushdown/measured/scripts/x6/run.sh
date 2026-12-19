#!/usr/bin/env bash
# Spec 094 X6 and P0 (measured/X6.md): DuckDB with the built extension against a SQL Server reached through
# MSSQL_TESTDB_DSN (the integration tests' variable; a throwaway server: the scripts create and drop dbo.x6_*).
#   run.sh <duckdb> setup <setup template>             e.g. setup.sql.in, setup_p0.sql.in, bench_setup.sql.in
#   run.sh <duckdb> cases <case template> <cases file>  e.g. case_p0.sql.in cases_p0.sh; bench.sql.in cases_bench.sh
#   run.sh <duckdb> cleanup
# Each case's SQL is rendered into a 0600 file, removed after the run; any password in the output is masked.
set -uo pipefail
DUCKDB="$1"
MODE="$2"
HERE="$(cd "$(dirname "$0")" && pwd)"
: "${MSSQL_TESTDB_DSN:?set MSSQL_TESTDB_DSN}"
umask 077
TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT
mask() { sed -E 's/(Password=)[^;]*/\1***/g'; }
render() { # template name settings query out
  python3 - "$1" "$MSSQL_TESTDB_DSN" "$2" "$3" "$4" "$5" <<'PY'
import sys
src, dsn, name, settings, query, out = sys.argv[1:7]
s = open(src).read().replace('@DSN@', dsn).replace('@NAME@', name).replace('@SETTINGS@', settings).replace('@QUERY@', query)
open(out, 'w').write(s)
PY
}
run_case() { # name settings query
  local f="${TMP}/case.sql"
  render "${HERE}/${CASE_TEMPLATE}" "$1" "$2" "$3" "$f"
  echo "================ $1"
  "${DUCKDB}" -no-agent < "$f" 2>&1 | mask | grep -vE "^(clear|setup|inv|case_name|sep|sent)$|^true$|^Count$"
}
case "${MODE}" in
setup)
  render "${HERE}/$3" "" "" "" "${TMP}/setup.sql"
  "${DUCKDB}" -no-agent < "${TMP}/setup.sql" 2>&1 | mask
  ;;
cases)
  CASE_TEMPLATE="$3"
  # shellcheck source=/dev/null
  source "${HERE}/$4"
  ;;
cleanup)
  printf ".mode list\nATTACH '%s' AS x6 (TYPE mssql);\nSELECT mssql_exec('x6', 'DROP TABLE IF EXISTS dbo.x6_str, dbo.x6_uid, dbo.x6_k, dbo.x6_nv, dbo.x6_ch, dbo.x6_cp, dbo.x6_bin, dbo.x6_dt, dbo.x6_big;');\n" "${MSSQL_TESTDB_DSN}" > "${TMP}/cleanup.sql"
  "${DUCKDB}" -no-agent < "${TMP}/cleanup.sql" 2>&1 | mask
  ;;
esac
