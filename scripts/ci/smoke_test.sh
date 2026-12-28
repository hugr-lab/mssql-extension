#!/usr/bin/env bash
#
# Load the built extension file into the DuckDB its users have: the released CLI of the version the duckdb submodule
# is pinned to. No SQL Server.
#
# Usage: smoke_test.sh <platform> <mssql.duckdb_extension>
#   platform: linux_amd64, linux_arm64, osx_arm64, windows_amd64, as DuckDB names it
#   SMOKE_DUCKDB_CLI: a DuckDB CLI to use instead of downloading one
#
# Not the CLI of our own build: that one has mssql linked in, so LOAD finds it loaded and never opens the file. This
# script did so until 2026-12-27, and passed whatever the file was. A CLI that knows mssql before LOAD is refused.
#
# A pin that is no release has no released CLI, and its build loads into no other: a warning, exit 0. The file is
# still loaded by test/cpp/test_loadable_allocator.cpp (make test-cpp-run) on Linux and macOS.

set -euo pipefail

if [ $# -ne 2 ]; then
    echo "Usage: $0 <platform> <mssql.duckdb_extension>" >&2
    exit 1
fi
platform="$1"
extension="$2"
if [ ! -f "$extension" ]; then
    echo "ERROR: no extension file at $extension" >&2
    exit 1
fi

# Absolute: the released macOS CLI is a hardened program, which opens no library by a relative path. pwd -W: Git Bash's,
# a path Windows knows.
extension="$(cd "$(dirname "$extension")" && { pwd -W 2>/dev/null || pwd; })/$(basename "$extension")"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cli="${SMOKE_DUCKDB_CLI:-}"
if [ -z "$cli" ]; then
    # --remote: the smoke jobs check out without the submodule. Exit 3 (GitHub not reachable) ends the script here.
    tag="$(scripts/ci/duckdb_release_tag.sh --remote)"
    if [ -z "$tag" ]; then
        echo "::warning::the duckdb pin is not a release: no released DuckDB to load the extension into"
        exit 0
    fi
    url="https://github.com/duckdb/duckdb/releases/download/${tag}/duckdb-cli-${platform/_/-}.tar.gz"
    echo "Downloading $url"
    curl -fsSL --retry 3 -o "$work/cli.tar.gz" "$url"
    mkdir "$work/cli"
    tar -xzf "$work/cli.tar.gz" -C "$work/cli"
    cli="$(find "$work/cli" -type f \( -name duckdb -o -name duckdb.exe \) | head -n 1)"
fi
if [ -z "$cli" ] || [ ! -x "$cli" ]; then
    echo "ERROR: no DuckDB CLI to run (${cli:-none in the archive})" >&2
    exit 1
fi

# One statement list, its rows without header. HOME (USERPROFILE on Windows): no extension installed on this machine is
# found, no .duckdbrc read.
mkdir "$work/home"
home="$(cd "$work/home" && { pwd -W 2>/dev/null || pwd; })"
run() {
    HOME="$work/home" USERPROFILE="$home" "$cli" -unsigned -noheader -list -c "$1" | tr -d '\r'
}

echo "DuckDB: $(run "SELECT library_version FROM pragma_version()")"
echo "Extension: $extension"

known="$(run "SELECT count(*) FROM duckdb_functions() WHERE function_name = 'mssql_version'")"
if [ "$known" != 0 ]; then
    echo "ERROR: this DuckDB has mssql before LOAD ($known): it would not open the file" >&2
    exit 1
fi

want="$(tr -d '\r' < CMakeLists.txt | sed -n 's/^set(MSSQL_EXTENSION_VERSION "\(.*\)")$/\1/p')"
got="$(run "LOAD '$extension'; SELECT mssql_version()")" || {
    echo "ERROR: LOAD or mssql_version() failed (DuckDB's error is above)" >&2
    exit 1
}
if [ -z "$want" ] || [ "$got" != "$want" ]; then
    echo "ERROR: mssql_version() is '$got', CMakeLists.txt says '$want'" >&2
    exit 1
fi

# Some of its code run too, over a committed backup.
tables="$(run "LOAD '$extension'; SELECT count(*) > 0 FROM mssql_backup_tables('test/data/backup/json/json_full.bak')")"
if [ "$tables" != true ]; then
    echo "ERROR: mssql_backup_tables read no table of the sample: '$tables'" >&2
    exit 1
fi
echo "Smoke test passed: mssql $got loaded"
