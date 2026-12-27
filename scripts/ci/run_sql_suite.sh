#!/bin/bash
# run_sql_suite.sh - run the .test files this repository owns under one directory through the
# sqllogictest runner, and fail unless every one of them is registered and the run reports at
# least a floor of cases (issue #212).
#
# Usage: run_sql_suite.sh <unittest_binary> <suite_dir> <min_cases> <label>
#   unittest_binary: the runner (build/release/test/unittest, or the integration job's download)
#   suite_dir:       the files to run, relative to the repository's root (test/sql, test/sql/backup)
#   min_cases:       the floor on the cases the run must report
#   label:           what the summary lines call the run ("Integration Test", ...)
#
# Used by scripts/ci/integration_test.sh (the SQL Server lane) and by `make test-backup-strict-layout`
# (the backup suite under strict_layout, spec 097), so both select their files the one way below.
#
# Select the suite by NAME, not by a path-shaped glob.
#
# `test/sql/*` selected zero files in the integration lane for months while the job reported PASSED
# (issue #212), and `test/sql/backup/*` did the same in the build job's strict_layout step (review of
# #694: "No test cases matched", step green). The runner's test list is COMPILED IN at build time — a
# binary in an empty directory still lists all of them — so what the glob has to match is the name the
# BUILD registered, and that prefix is not the same in CI as it is locally. A glob is the wrong
# instrument for that: `*test/sql/*` "fixes" it by also selecting DuckDB's own suite (344 instead of
# 172), which would look like a much better fix than it is.
#
# So the list is built from the files this repository actually owns, matched against what the binary
# registered by SUFFIX, and passed with --input-file. Whatever prefix the build used, our files are
# found or the script says so.

set -euo pipefail

UNITTEST_BIN="${1:-}"
SUITE_DIR="${2:-}"
MIN_TEST_CASES="${3:-}"
LABEL="${4:-SQL suite}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(dirname "$(dirname "$SCRIPT_DIR")")"

if [[ -z "$UNITTEST_BIN" ]] || [[ -z "$SUITE_DIR" ]] || [[ -z "$MIN_TEST_CASES" ]]; then
    echo "Usage: $0 <unittest_binary> <suite_dir> <min_cases> [label]" >&2
    exit 1
fi
# A floor that is not a number would make both floor tests below fail as `[` errors, which `if` does not stop at:
# the suite would pass whatever ran (review of #699).
if [[ ! "$MIN_TEST_CASES" =~ ^[0-9]+$ ]]; then
    echo "ERROR: min_cases must be a whole number, not '$MIN_TEST_CASES'" >&2
    exit 1
fi
# The runner's path as given, from the caller's directory; the files are the repository's.
UNITTEST_DIR="$(cd "$(dirname "$UNITTEST_BIN")" && pwd)" || {
    echo "ERROR: no directory for the unittest binary: $UNITTEST_BIN" >&2
    exit 1
}
UNITTEST_BIN="$UNITTEST_DIR/$(basename "$UNITTEST_BIN")"
if [[ ! -x "$UNITTEST_BIN" ]]; then
    echo "ERROR: unittest binary not found or not executable: $UNITTEST_BIN" >&2
    exit 1
fi
cd "$REPO_ROOT"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# Catch exits --list-tests with the NUMBER of tests listed, so a nonzero rc is
# the success case. The real failure signal for "the binary cannot start"
# (missing shared libduckdb, wrong arch) is an EMPTY listing — and its stderr
# must be shown, not swallowed into "0 of N registered".
"$UNITTEST_BIN" --list-tests > "$WORK/all_tests.txt" 2> "$WORK/list_err.txt" || true
if [ ! -s "$WORK/all_tests.txt" ]; then
    echo "ERROR: $UNITTEST_BIN --list-tests produced nothing — the runner itself does not run:" >&2
    cat "$WORK/list_err.txt" >&2
    exit 1
fi
# test/sql/azure and test/sql/fabric are the CLOUD lane and are never selected here, for
# the same reason `make integration-test` excludes them by tag: the integration job talks to
# a local SQL Server container, while azure_lazy_loading.test CREATEs, ALTERs and
# DROPs tables in `dbo` on whatever AZURE_SQL_TEST_DSN points at. They skip today
# only because that job sets no AZURE_* variables -- which is the "happens to be
# unset" containment, not containment. Adding those secrets there later would run
# live DDL against a cloud database from the integration job. `make azure-test`
# and the azure-test workflow job own these files.
#
# Filtering the OWNED list (not just the selection) keeps the
# every-file-must-be-registered invariant below intact: both counts come from
# this one file.
find "$SUITE_DIR" -name '*.test' \
    | grep -v -e '^test/sql/azure/' -e '^test/sql/fabric/' \
    | sort > "$WORK/our_files.txt" || true

# A directory another CI step runs whole (MSSQL_TEST_EXCLUDE_DIR, set by integration_test.sh): taken out before the
# counting and printed. One with no file under the suite fails the run, as a stale list does below.
if [[ -n "${MSSQL_TEST_EXCLUDE_DIR:-}" ]]; then
    awk -v dir="${MSSQL_TEST_EXCLUDE_DIR%/}/" 'index($0, dir) != 1' "$WORK/our_files.txt" > "$WORK/kept.txt"
    left_out=$(($(wc -l < "$WORK/our_files.txt") - $(wc -l < "$WORK/kept.txt")))
    if [ "$left_out" -eq 0 ]; then
        echo "=== MSSQL_TEST_EXCLUDE_DIR has no .test file under $SUITE_DIR: $MSSQL_TEST_EXCLUDE_DIR ===" >&2
        exit 1
    fi
    mv "$WORK/kept.txt" "$WORK/our_files.txt"
    echo "Excluded, run by a step of its own: $MSSQL_TEST_EXCLUDE_DIR ($left_out files)"
fi

# Spec 098, the strict lane: files a lane cannot run, named with their reason in a list
# (MSSQL_TEST_EXCLUDE_FILE: one path a line, then whitespace and the reason; # starts a comment). They are
# taken out here, before the counting, and each is printed, so what a lane does not run is in its log.
# A listed path that is not a file under the suite fails the run: a stale list hides nothing.
excluded=0
if [[ -n "${MSSQL_TEST_EXCLUDE_FILE:-}" ]]; then
    if [[ ! -f "$MSSQL_TEST_EXCLUDE_FILE" ]]; then
        echo "ERROR: MSSQL_TEST_EXCLUDE_FILE is not a file: $MSSQL_TEST_EXCLUDE_FILE" >&2
        exit 1
    fi
    # One awk for the filtering: `grep -v` exits 1 when a list holds only comments, which under
    # `set -e -o pipefail` ended the run with no message. A list with no entries excludes nothing.
    awk '!/^[[:space:]]*(#|$)/' "$MSSQL_TEST_EXCLUDE_FILE" > "$WORK/excluded_lines.txt"
    awk '{print $1}' "$WORK/excluded_lines.txt" | sort -u > "$WORK/excluded.txt"
    stale=$(comm -23 "$WORK/excluded.txt" "$WORK/our_files.txt")
    if [[ -n "$stale" ]]; then
        echo "=== $MSSQL_TEST_EXCLUDE_FILE names files that are not under $SUITE_DIR ===" >&2
        echo "$stale" | sed 's/^/      /' >&2
        exit 1
    fi
    comm -23 "$WORK/our_files.txt" "$WORK/excluded.txt" > "$WORK/kept.txt"
    excluded=$(grep -c . "$WORK/excluded.txt" || true)
    mv "$WORK/kept.txt" "$WORK/our_files.txt"
    echo "Excluded by $MSSQL_TEST_EXCLUDE_FILE ($excluded files):"
    sed 's/^/  /' "$WORK/excluded_lines.txt"
fi
: > "$WORK/selected.txt"
# Each file by its own name, not a substring of another's: the runner lists ours by their absolute path, and a
# build that also registers DuckDB's suite lists files of the same relative path (test/sql/attach/... in both;
# review of #699). Ours first, else the exact relative name.
while read -r f; do
    awk -F'\t' -v ours="$REPO_ROOT/$f" -v rel="$f" '
        $1 == ours { print $1; found = 1; exit }
        $1 == rel && first == "" { first = $1 }
        END { if (!found && first != "") print first }' "$WORK/all_tests.txt" >> "$WORK/selected.txt"
done < "$WORK/our_files.txt"

owned=$(grep -c . "$WORK/our_files.txt" || true)
selected=$(grep -c . "$WORK/selected.txt" || true)
distinct=$(sort -u "$WORK/selected.txt" | grep -c . || true)
if [ "$distinct" -ne "$selected" ]; then
    echo "=== two .test files under $SUITE_DIR selected one registered test ===" >&2
    exit 1
fi
echo "Suite $SUITE_DIR: $owned .test files in the repo, $selected registered in the runner"

# An empty selection never runs: `-f` with an empty file filters nothing, so the runner would run DuckDB's
# whole suite, and a floor of 0 would let it pass (review of the #694 fixes).
if [ "$selected" -eq 0 ]; then
    echo "" >&2
    echo "=== no .test file selected under $SUITE_DIR ($owned in the repo) ===" >&2
    exit 1
fi

# EVERY file this repository owns must be registered — not merely "enough of
# them". A floor alone would pass with 160 of 172 registered, and the 12 missing
# would be exactly as invisible as the 172 were before #212. Adding a .test file
# needs no change here (the list is computed by `find` on every run); a file that
# the BUILD failed to pick up is what this catches.
if [ "$selected" -ne "$owned" ]; then
    echo "" >&2
    echo "=== $selected of $owned .test files are registered in $UNITTEST_BIN ===" >&2
    echo "    Files the runner does not know about, so they would not run:" >&2
    while read -r f; do
        grep -qF "$f" "$WORK/all_tests.txt" || echo "      $f" >&2
    done < "$WORK/our_files.txt"
    echo "    A few names the runner DOES know, for comparison:" >&2
    head -4 "$WORK/all_tests.txt" | sed 's/^/      /' >&2
    exit 1
fi

# And a floor besides, for the case where the repo itself has lost its tests.
if [ "$owned" -lt "$MIN_TEST_CASES" ]; then
    echo "" >&2
    echo "=== the repo has only $owned .test files under $SUITE_DIR, expected at least $MIN_TEST_CASES ===" >&2
    echo "    If files were deliberately removed, lower the floor in the" >&2
    echo "    same commit. Otherwise the checkout is not what it should be." >&2
    exit 1
fi

status=0
"$UNITTEST_BIN" -f "$WORK/selected.txt" 2>&1 | tee "$WORK/run.out" || status=$?

cases=$(grep -oE '[0-9]+ test cases?' "$WORK/run.out" | tail -1 | grep -oE '^[0-9]+' || true)
if [ -z "$cases" ]; then
    cases=0
fi

if [ "$status" -ne 0 ]; then
    echo ""
    echo "=== $LABEL FAILED ($cases cases ran) ==="
    exit 1
fi

if [ "$cases" -lt "$MIN_TEST_CASES" ]; then
    echo ""
    echo "=== $LABEL ran $cases cases, expected at least $MIN_TEST_CASES ===" >&2
    echo "    The runner exited 0 having selected (almost) nothing — see issue #212." >&2
    echo "    A green job here means the suite RAN, not merely that it did not fail." >&2
    exit 1
fi

echo ""
echo "=== $LABEL PASSED ($cases cases) ==="
exit 0
