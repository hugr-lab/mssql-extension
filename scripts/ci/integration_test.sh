#!/bin/bash
# integration_test.sh - Full SQL Server integration test for Linux
#
# Usage: integration_test.sh <duckdb_cli> <extension_path> [unittest_binary]
#   duckdb_cli:      Path to DuckDB CLI executable
#   extension_path:  Path to the .duckdb_extension file
#   unittest_binary: Path to the SQLLogicTest runner (build/release/test/unittest).
#                    Optional for backwards compatibility; when omitted only the
#                    smoke test runs and the .test suite is SKIPPED with a warning.
#
# Prerequisites:
#   - SQL Server container running and healthy
#   - The test database seeded via docker/init/init.sql (creates TestDB + master.dbo.test).
#     Without it the .test files fail rather than skip — they expect that seed data.
#   - Environment variables set: MSSQL_TEST_HOST, MSSQL_TEST_PORT, MSSQL_TEST_USER, MSSQL_TEST_PASS, MSSQL_TEST_DB
#
# Exit codes:
#   0: All tests pass
#   1: Test failure

set -euo pipefail

DUCKDB_CLI="${1:-}"
EXTENSION_PATH="${2:-}"
UNITTEST_BIN="${3:-}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SQL_DIR="$(dirname "$SCRIPT_DIR")/sql"
REPO_ROOT="$(dirname "$(dirname "$SCRIPT_DIR")")"

# Default test environment (can be overridden by env vars)
export MSSQL_TEST_HOST="${MSSQL_TEST_HOST:-localhost}"
export MSSQL_TEST_PORT="${MSSQL_TEST_PORT:-1433}"
export MSSQL_TEST_USER="${MSSQL_TEST_USER:-sa}"
export MSSQL_TEST_PASS="${MSSQL_TEST_PASS:-TestPassword1}"
export MSSQL_TEST_DB="${MSSQL_TEST_DB:-master}"

# Connection strings the .test files gate on via `require-env`. These mirror the Makefile
# definitions verbatim — they used to exist ONLY in the Makefile, so CI never set them and every
# .test file silently skipped (issue #192). A `require-env` miss is a SKIP, not a failure, so
# getting these wrong makes the suite pass by doing nothing. Keep in sync with the Makefile.
# TrustServerCertificate on every default that reaches the CI SQL Server: it runs
# on its self-generated certificate, and since spec 074 the extension verifies the
# server certificate by default. The suite below runs through test_db.sh, which rebuilds every one for the
# run's own database (issue #578): a caller's value does not reach it and is only noted. The exports stay
# because scripts/ci/check_require_env.sh asks this file for each variable a .test file gates on.
# Spec 098, the strict lane: MSSQL_TEST_STRICT=1 makes every default below Encrypt=Strict and takes
# TrustServerCertificate out (strict always verifies; the two together are refused). The server is then
# one prepared by scripts/ci/strict_server.sh, and SSL_CERT_FILE names its CA. Every variable a .test
# file can take its connection from is covered, because on a server with Force Strict Encryption on a
# file that still connects the old way fails: nothing here may be left to connect TDS 7.x by default.
# Issue #578: test_db.sh points every connection variable at TestDB_<run>, rebuilt from the server's host, port,
# user, password and the lane's TLS options. A connection string handed in from outside is said, not checked
# (review of #768: the strict lane refused a non-strict one that test_db.sh would have replaced anyway).
for preset in MSSQL_TEST_DSN MSSQL_TESTDB_DSN MSSQL_TEST_URI MSSQL_TESTDB_URI MSSQL_TEST_SERVER \
    MSSQL_TEST_CONNECTION_STRING MSSQL_TEST_DSN_TLS; do
    if [[ -n "${!preset:-}" ]]; then
        echo "NOTE: $preset is set by the caller; test_db.sh replaces it with the run's own database (TestDB_<run>)." >&2
    fi
done
MSSQL_TEST_STRICT="${MSSQL_TEST_STRICT:-}"
if [[ "$MSSQL_TEST_STRICT" == "1" ]]; then
    if [[ -z "${SSL_CERT_FILE:-}" ]] || [[ ! -f "$SSL_CERT_FILE" ]]; then
        echo "ERROR: MSSQL_TEST_STRICT=1 needs SSL_CERT_FILE, the strict server's CA (strict_server.sh)" >&2
        exit 1
    fi
    # A connection string handed in from outside cannot make a file connect TDS 7.x here (review of #729):
    # test_db.sh replaces it with the run's own, which takes this lane's Encrypt=Strict (above).
    DSN_TLS=";Encrypt=Strict"
    URI_TLS="?encrypt=strict"
    URI_TLS_EXPLICIT="?encrypt=strict"
    TLS_ADO="Encrypt=Strict"
    TLS_URI="encrypt=strict"
    TLS_SECRET="encrypt 'strict'"
elif [[ -n "$MSSQL_TEST_STRICT" ]]; then
    echo "ERROR: MSSQL_TEST_STRICT must be 1 or unset, not '$MSSQL_TEST_STRICT'" >&2
    exit 1
else
    DSN_TLS=";TrustServerCertificate=yes"
    URI_TLS="?trustservercertificate=true"
    URI_TLS_EXPLICIT="?encrypt=true&trustservercertificate=true"
    TLS_ADO="TrustServerCertificate=yes"
    TLS_URI="trustservercertificate=true"
    TLS_SECRET="trust_server_certificate true"
fi
# The TLS options of a connection a .test file builds itself, one spelling per form (see the Makefile's
# copy of these three). They follow the lane and take no caller's value: a file that used them to
# connect another way than the lane's would defeat the strict lane's proof.
# The lane's own switch, for the files that assert what only this lane has (require-env MSSQL_TEST_STRICT 1).
export MSSQL_TEST_STRICT
export MSSQL_TEST_TLS_ADO="$TLS_ADO"
export MSSQL_TEST_TLS_URI="$TLS_URI"
export MSSQL_TEST_TLS_SECRET="$TLS_SECRET"
export MSSQL_TEST_DSN="${MSSQL_TEST_DSN:-Server=${MSSQL_TEST_HOST},${MSSQL_TEST_PORT};Database=${MSSQL_TEST_DB};User Id=${MSSQL_TEST_USER};Password=${MSSQL_TEST_PASS}${DSN_TLS}}"
export MSSQL_TEST_URI="${MSSQL_TEST_URI:-mssql://${MSSQL_TEST_USER}:${MSSQL_TEST_PASS}@${MSSQL_TEST_HOST}:${MSSQL_TEST_PORT}/${MSSQL_TEST_DB}${URI_TLS}}"
export MSSQL_TESTDB_DSN="${MSSQL_TESTDB_DSN:-Server=${MSSQL_TEST_HOST},${MSSQL_TEST_PORT};Database=TestDB;User Id=${MSSQL_TEST_USER};Password=${MSSQL_TEST_PASS}${DSN_TLS}}"
export MSSQL_TESTDB_URI="${MSSQL_TESTDB_URI:-mssql://${MSSQL_TEST_USER}:${MSSQL_TEST_PASS}@${MSSQL_TEST_HOST}:${MSSQL_TEST_PORT}/TestDB${URI_TLS}}"
export MSSQL_TEST_SERVER="${MSSQL_TEST_SERVER:-$MSSQL_TEST_DSN}"
export MSSQL_TEST_CONNECTION_STRING="${MSSQL_TEST_CONNECTION_STRING:-$MSSQL_TEST_DSN}"
# Issue #278. The Makefile exports this; THIS lane did not, so the four TLS files
# (tls_connection, tls_queries, tls_parallel, tls_multipacket) skipped on every
# CI run while the job reported PASSED — 163 cases here against 167 locally, a
# difference nothing was watching. The 2022 service container this job starts has
# TLS on by default with a self-signed certificate (see tls_connection.test), so
# there is nothing to opt into. check_require_env.sh now requires the export in
# both lanes, and will fail if this line is removed.
export MSSQL_TEST_DSN_TLS="${MSSQL_TEST_DSN_TLS:-mssql://${MSSQL_TEST_USER}:${MSSQL_TEST_PASS}@${MSSQL_TEST_HOST}:${MSSQL_TEST_PORT}/${MSSQL_TEST_DB}${URI_TLS_EXPLICIT}}"
# Issue #578: the suite runs in a database of its own, TestDB_<run>, which test_db.sh makes from
# docker/init and drops afterwards; it points every DSN above at it. The run's id also names the
# fixture databases and logins the tests create. A caller-supplied id wins (two lanes on one server).
export MSSQL_TEST_RUN="${MSSQL_TEST_RUN:-r$(od -An -N4 -tx4 /dev/urandom | tr -d ' \n')}"

if [[ -z "$DUCKDB_CLI" ]] || [[ -z "$EXTENSION_PATH" ]]; then
    echo "ERROR: Both arguments required" >&2
    echo "Usage: $0 <duckdb_cli> <extension_path>" >&2
    exit 1
fi

if [[ ! -x "$DUCKDB_CLI" ]]; then
    echo "ERROR: DuckDB CLI not found or not executable: $DUCKDB_CLI" >&2
    exit 1
fi

if [[ ! -f "$EXTENSION_PATH" ]]; then
    echo "ERROR: Extension file not found: $EXTENSION_PATH" >&2
    exit 1
fi

if [[ ! -f "$SQL_DIR/smoke_test.sql" ]]; then
    echo "ERROR: Smoke test SQL not found: $SQL_DIR/smoke_test.sql" >&2
    exit 1
fi

echo "=== SQL Server Integration Test ==="
echo "DuckDB CLI: $DUCKDB_CLI"
echo "Extension: $EXTENSION_PATH"
echo ""
echo "Test Environment:"
echo "  MSSQL_TEST_HOST: $MSSQL_TEST_HOST"
echo "  MSSQL_TEST_PORT: $MSSQL_TEST_PORT"
echo "  MSSQL_TEST_USER: $MSSQL_TEST_USER"
echo "  MSSQL_TEST_DB: $MSSQL_TEST_DB"
echo ""

# Check if SQL Server is reachable (basic TCP check)
echo "Checking SQL Server connectivity..."
# Use nc (netcat) for portable TCP check across Linux and macOS
if command -v nc &>/dev/null; then
    if ! nc -z "$MSSQL_TEST_HOST" "$MSSQL_TEST_PORT" 2>/dev/null; then
        echo "ERROR: Cannot connect to SQL Server at $MSSQL_TEST_HOST:$MSSQL_TEST_PORT" >&2
        echo "Make sure SQL Server is running and the port is accessible." >&2
        exit 1
    fi
else
    # Fallback to bash /dev/tcp (Linux only)
    if ! timeout 5 bash -c "echo > /dev/tcp/$MSSQL_TEST_HOST/$MSSQL_TEST_PORT" 2>/dev/null; then
        echo "ERROR: Cannot connect to SQL Server at $MSSQL_TEST_HOST:$MSSQL_TEST_PORT" >&2
        echo "Make sure SQL Server is running and the port is accessible." >&2
        exit 1
    fi
fi
echo "SQL Server is reachable."
echo ""

# Create a temporary SQL file that loads the extension first
TEMP_SQL=$(mktemp)
trap 'rm -f "$TEMP_SQL" "$TEMP_SQL.seed"' EXIT

cat > "$TEMP_SQL" << EOF
-- Load extension first
LOAD '$EXTENSION_PATH';

EOF

# Append the smoke test SQL
cat "$SQL_DIR/smoke_test.sql" >> "$TEMP_SQL"

echo "Running integration tests..."
echo ""

if [[ "$MSSQL_TEST_STRICT" == "1" ]]; then
    # smoke_test.sql builds its secret with trust_server_certificate true, which Encrypt=Strict refuses and
    # the strict server would close anyway. The seed check below is this lane's first connection.
    echo "=== Smoke test not run on the strict lane (its secret trusts the certificate) ==="
elif "$DUCKDB_CLI" --unsigned < "$TEMP_SQL"; then
    echo ""
    echo "=== Smoke test PASSED ==="
else
    echo ""
    echo "=== Smoke test FAILED ==="
    exit 1
fi

# ---------------------------------------------------------------------------
# SQLLogicTest suite (test/sql/**/*.test)
#
# The smoke test above only proves the extension loads and can talk to the
# server. The real coverage is the .test files, which need the `unittest`
# runner — the DuckDB CLI cannot execute them.
# ---------------------------------------------------------------------------
echo ""
echo "=== SQLLogicTest suite ==="

if [[ -z "$UNITTEST_BIN" ]]; then
    echo "WARNING: no unittest binary passed - SKIPPING the .test suite." >&2
    echo "         Pass it as the 3rd argument to run test/sql/**/*.test." >&2
    echo "=== Integration Test PASSED (smoke only) ==="
    exit 0
fi

if [[ ! -x "$UNITTEST_BIN" ]]; then
    echo "ERROR: unittest binary not found or not executable: $UNITTEST_BIN" >&2
    exit 1
fi

echo "Runner: $UNITTEST_BIN"
echo "  Server:   ${MSSQL_TEST_HOST},${MSSQL_TEST_PORT} as ${MSSQL_TEST_USER}"
echo "  TLS:      ${MSSQL_TEST_TLS_ADO}"
echo "  Database: TestDB_${MSSQL_TEST_RUN}, made from docker/init by test_db.sh and dropped after the run (issue #578)"
echo ""

# The suite reads no container TestDB any more: test_db.sh seeds the run's own database from docker/init and
# checks that seed itself (issue #578). The check that stood here passed the DSN, password included, on the
# CLI's command line.

cd "$REPO_ROOT"

# The runner reports `require-env` misses as skips, never failures, so a missing variable would
# quietly reduce the suite to a no-op. The skip list is printed at the end of its output; the
# expected skips are the optional environments (Kerberos, Windows SSPI, named instance).
# Azure/Fabric are not among them -- those files are not selected at all (run_sql_suite.sh).
#
# The suite is selected by NAME and its count asserted by scripts/ci/run_sql_suite.sh, which
# `make test-backup-strict-layout` uses too (issue #212: a path glob selected zero files here for
# months while the job reported PASSED).
# Raised from 150 with the TLS fix (issue #278): the suite runs ~169 files, and a
# floor of 150 could not see the four TLS files going missing — 163 sailed
# through. This catches a selection that loses a handful, not just one that loses
# everything. Keep it just under the real count; lower it deliberately, with a
# reason, if files are genuinely removed.
# MSSQL_TEST_SUITE_DIR narrows the suite to one directory: the SQL Server 2025 job (ci.yml's
# integration-test-2025) runs test/sql/types_2025 alone, whose files need the 2025 types and skip
# elsewhere (require-env MSSQL_TEST_SQLSERVER_2025); it sets MSSQL_MIN_TEST_CASES to their count.
#
# test/sql/ducklake needs no server, and the build job this lane waits for runs all of it (make test-ducklake, in
# ci.yml): here it only repeated that, for 18 to 26 minutes of a lane's 26 to 37 (2026-12-27).
suite_dir="${MSSQL_TEST_SUITE_DIR:-test/sql}"
if [[ "$suite_dir" == test/sql ]]; then
    export MSSQL_TEST_EXCLUDE_DIR=test/sql/ducklake
fi
# Not `exec`: that replaces this shell, and its EXIT trap (the temporary SQL files) never ran (review of #729).
MSSQL_TEST_DUCKDB="$DUCKDB_CLI" MSSQL_TEST_EXTENSION="$EXTENSION_PATH" "$SCRIPT_DIR/test_db.sh" run \
    "$SCRIPT_DIR/run_sql_suite.sh" "$UNITTEST_BIN" "$suite_dir" \
    "${MSSQL_MIN_TEST_CASES:-165}" "Integration Test"
exit $?
