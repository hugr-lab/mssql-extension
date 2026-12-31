#!/usr/bin/env bash
# Runs test/sql/azure/azure_renew_token_cli.test with test/azure/stub/az as the Azure CLI, and by itself: in the other
# azure tests a stub would answer for the real one. A skip is a failure here (issue #212).
#   scripts/ci/azure_stub_cli_test.sh <unittest> [runner options...]
set -euo pipefail
runner="$1"
shift
here="$(cd "$(dirname "$0")/../.." && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
: >"${work}/calls"
PATH="${here}/test/azure/stub:${PATH}" MSSQL_TEST_STUB_AZ="${work}/calls" \
	"${runner}" test/sql/azure/azure_renew_token_cli.test "$@" 2>&1 | tee "${work}/out"
grep -q 'All tests passed' "${work}/out" && grep -q '(12 assertions' "${work}/out" ||
	{ echo "azure_renew_token_cli.test did not run whole" >&2; exit 1; }
