#!/usr/bin/env bash
#
# test_db.sh - a database of its own for one run of the SQL Server tests (issue #578).
#
# Usage:
#   test_db.sh run <command> [args...]   create TestDB_<run>, run the command with the run's DSNs, drop
#                                        the run's databases whatever the command did
#   test_db.sh down <run>                drop a run's databases left behind (TestDB_<run>, *_<run>)
#
# Why: the tests ran against ONE TestDB per server, and most of them create tables under fixed names;
# several also create fixture databases under fixed names and drop any that exist first
# (SET SINGLE_USER WITH ROLLBACK IMMEDIATE). Two runs against one server -- two sessions, two worktrees,
# a local run beside a CI job on a shared instance -- dropped each other's tables and databases, and the
# failures moved from test to test. A run now has its own database, TestDB_<run>, seeded from the same
# scripts the container's TestDB is (docker/init/init.sql, init-transaction-tests.sql), and names its
# fixture databases <name>_<run> (`{MSSQL_TEST_RUN}` in the .test files): nothing of one run is another's.
#
# Environment (read):
#   MSSQL_TEST_HOST / _PORT / _USER / _PASS   the server, as the Makefile and integration_test.sh export them; else the
#                                             repository's .env (parsed as make reads it); else the defaults
#   MSSQL_TEST_TLS_ADO / _URI, MSSQL_TEST_STRICT   the lane's TLS options (spec 098): every connection the script
#                                             makes or hands on takes them (default TrustServerCertificate)
#   MSSQL_TEST_RUN                            the run's id, r + 8 hex digits (part of database and login names,
#                                             and the drop matches *_<run>: a shorter or common id such as `dev`
#                                             would match databases nobody made for a run); a fresh one when unset
#   MSSQL_TEST_DUCKDB                         the DuckDB CLI that seeds and drops (default build/release/duckdb,
#                                             which links the extension in)
#   MSSQL_TEST_EXTENSION                      an extension file the CLI loads first (CI's downloaded build)
# Environment (set for the command):
#   MSSQL_TEST_RUN, MSSQL_TEST_DB (TestDB_<run>), and every DSN the .test files read --
#   MSSQL_TEST_DSN, MSSQL_TESTDB_DSN, MSSQL_TEST_URI, MSSQL_TESTDB_URI, MSSQL_TEST_DSN_TLS,
#   MSSQL_TEST_SERVER, MSSQL_TEST_CONNECTION_STRING -- all naming TestDB_<run>, the master-DSN tests too
#   (they create tables of their own, in master, under fixed names).
#
# The password never reaches a command line: the CLI reads its statements from a pipe.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(dirname "$(dirname "$SCRIPT_DIR")")"

# The server's four settings: what the environment exports (make and integration_test.sh export them), else the
# repository's .env as the Makefile reads it (`-include .env`: KEY=VALUE lines, spaces around `=` trimmed, no quotes
# stripped), else the defaults -- and exported, so the command sees what the wrapper seeded with. A direct run from a
# shell exporting none of them read neither .env nor passed them on: every file that `require-env`s one skipped while
# the run reported success (review of #768). .env is parsed, never sourced: nothing in it runs.
read_env_file() {
	local file="$REPO_ROOT/.env" line key value
	[ -f "$file" ] || return 0
	while IFS= read -r line || [ -n "$line" ]; do
		line="${line%$'\r'}"
		case "$line" in
		MSSQL_TEST_HOST*=* | MSSQL_TEST_PORT*=* | MSSQL_TEST_USER*=* | MSSQL_TEST_PASS*=*) ;;
		*) continue ;;
		esac
		key="${line%%=*}"
		key="${key%"${key##*[![:space:]]}"}"
		case "$key" in
		MSSQL_TEST_HOST | MSSQL_TEST_PORT | MSSQL_TEST_USER | MSSQL_TEST_PASS) ;;
		*) continue ;;
		esac
		value="${line#*=}"
		value="${value#"${value%%[![:space:]]*}"}"
		value="${value%"${value##*[![:space:]]}"}"
		if [ -z "${!key+set}" ]; then
			printf -v "$key" '%s' "$value"
		fi
	done <"$file"
}
read_env_file
: "${MSSQL_TEST_HOST:=localhost}"
: "${MSSQL_TEST_PORT:=1433}"
: "${MSSQL_TEST_USER:=sa}"
: "${MSSQL_TEST_PASS:=TestPassword1}"
export MSSQL_TEST_HOST MSSQL_TEST_PORT MSSQL_TEST_USER MSSQL_TEST_PASS
DUCKDB_CLI="${MSSQL_TEST_DUCKDB:-$REPO_ROOT/build/release/duckdb}"

die() {
	echo "test_db.sh: $*" >&2
	exit 1
}

RUN_ID_SHAPE='^r[0-9a-f]{8}$'

# What a CLI's output says, with the password taken out in both its forms (as given, and doubled quotes in a
# SQL literal), whatever characters it holds.
masked() {
	local text="$1" q="'"
	local quoted="${MSSQL_TEST_PASS//$q/$q$q}"
	text="${text//"$quoted"/***}"
	text="${text//"$MSSQL_TEST_PASS"/***}"
	printf '%s\n' "$text"
}

# The lane's TLS options (spec 098), as integration_test.sh and the Makefile export them: TrustServerCertificate on
# the normal lane, Encrypt=Strict on the strict one, whose server closes any other connection at its PRELOGIN. The
# run's DSNs, its seed and its drop all take them.
TLS_ADO="${MSSQL_TEST_TLS_ADO:-TrustServerCertificate=yes}"
TLS_URI="${MSSQL_TEST_TLS_URI:-trustservercertificate=true}"
if [ "${MSSQL_TEST_STRICT:-}" = 1 ]; then
	TLS_URI_EXPLICIT="$TLS_URI"	# MSSQL_TEST_DSN_TLS: strict already encrypts
else
	TLS_URI_EXPLICIT="encrypt=true&$TLS_URI"
fi

dsn() {	 # the ADO.NET form the Makefile and integration_test.sh build, for database $1
	echo "Server=${MSSQL_TEST_HOST},${MSSQL_TEST_PORT};Database=$1;User Id=${MSSQL_TEST_USER};Password=${MSSQL_TEST_PASS};${TLS_ADO}"
}

# A string as a SQL literal: single quotes doubled.
sql_literal() {
	printf "'%s'" "$(printf '%s' "$1" | sed "s/'/''/g")"
}

# Statements on stdin, through the CLI: -bail stops at the first error, which then fails this script.
duckdb_run() {
	local load=""
	if [[ -n "${MSSQL_TEST_EXTENSION:-}" ]]; then
		load="LOAD $(sql_literal "$MSSQL_TEST_EXTENSION");"
	fi
	{
		echo "$load"
		# No deadline: a batch of the seed (a fixture's rows) on a busy server took past the 30 s default.
		echo "SET mssql_query_timeout = 0;"
		cat
	} | "$DUCKDB_CLI" -unsigned -bail -no-agent -csv -noheader 2>&1
}

# The seed for database $1: the init scripts with TestDB renamed (a whole word only), cut into their GO
# batches, each sent by mssql_exec -- of master's part only the batch that creates the new database, told by
# its text with the comments taken out (a comment that names TestDB made the master.dbo.test DROP look like the
# database's; master.dbo.test is the container's, no run reads it, and two seeds at once would drop it under
# each other), through a catalog of master; the rest through one of the new database (a `USE` would hold
# for one pooled session only, so the USE lines are dropped and the catalog chooses the database). The new
# database's DSN reaches awk through the environment: on its command line (-v) the password would show in a
# process listing, and -v unescapes backslashes.
seed_statements() {
	local db="$1"
	echo "ATTACH $(sql_literal "$(dsn master)") AS seed_master (TYPE mssql, catalog false);"
	perl -pe "s/\\bTestDB\\b/$db/g" "$REPO_ROOT/docker/init/init.sql" "$REPO_ROOT/docker/init/init-transaction-tests.sql" |
		SEED_DB="$db" SEED_DSN_DB="$(dsn "$db" | sed "s/'/''/g")" awk '
			function flush() {
				if (batch ~ /[^[:space:]]/ && (target == "seed_db" || (code ~ /CREATE[[:space:]]+DATABASE/ && index(code, db) > 0))) {
					if (target == "seed_db" && !attached) {
						print "ATTACH '\''" ENVIRON["SEED_DSN_DB"] "'\'' AS seed_db (TYPE mssql, catalog false);"
						attached = 1
					}
					gsub(/'\''/, "'\'''\''", batch)
					print "SELECT mssql_exec('\''" target "'\'', '\''" batch "'\'');"
				}
				batch = ""
				code = ""
			}
			BEGIN { db = ENVIRON["SEED_DB"]; target = "seed_master"; batch = ""; code = ""; attached = 0 }
			/^[[:space:]]*GO[[:space:]]*$/ { flush(); next }
			/^[[:space:]]*USE[[:space:]]+/ {
				flush()
				target = ($0 ~ ("USE[[:space:]]+\\[?" db "\\]?[[:space:]]*;?")) ? "seed_db" : "seed_master"
				next
			}
			{
				batch = batch $0 "\n"
				line = $0
				sub(/--.*/, "", line)	# what the batch does, not what its comments say
				code = code line "\n"
			}
			END { flush() }
		'
}

# Drop TestDB_<run>, every database named <something>_<run> and every SQL login named so (the tests' logins
# are server-wide too): this run's, and only this run's.
drop_run() {
	local run="$1"
	[[ "$run" =~ $RUN_ID_SHAPE ]] || die "a run id is r and 8 hex digits, not '$run'"
	local sql="DECLARE @n sysname, @sql nvarchar(max);
DECLARE c CURSOR LOCAL FAST_FORWARD FOR
    SELECT name FROM sys.databases WHERE name = N'TestDB_${run}' OR name LIKE N'%[_]${run}';
OPEN c;
FETCH NEXT FROM c INTO @n;
WHILE @@FETCH_STATUS = 0
BEGIN
    SET @sql = N'ALTER DATABASE ' + QUOTENAME(@n) + N' SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE ' + QUOTENAME(@n) + N';';
    EXEC (@sql);
    FETCH NEXT FROM c INTO @n;
END;
CLOSE c;
DEALLOCATE c;
DECLARE l CURSOR LOCAL FAST_FORWARD FOR
    SELECT name FROM sys.server_principals WHERE type = 'S' AND name LIKE N'%[_]${run}';
OPEN l;
FETCH NEXT FROM l INTO @n;
WHILE @@FETCH_STATUS = 0
BEGIN
    SET @sql = N'DROP LOGIN ' + QUOTENAME(@n) + N';';
    EXEC (@sql);
    FETCH NEXT FROM l INTO @n;
END;
CLOSE l;
DEALLOCATE l;"
	{
		echo "ATTACH $(sql_literal "$(dsn master)") AS drop_master (TYPE mssql, catalog false);"
		echo "SELECT mssql_exec('drop_master', $(sql_literal "$sql"));"
	} | duckdb_run >/dev/null
}

cmd="${1:-}"
case "$cmd" in
down)
	[[ $# -eq 2 ]] || die "usage: test_db.sh down <run>"
	drop_run "$2"
	echo "test_db.sh: dropped the databases of run $2"
	;;
run)
	shift
	[[ $# -ge 1 ]] || die "usage: test_db.sh run <command> [args...]"
	[[ -x "$DUCKDB_CLI" ]] || die "no DuckDB CLI at $DUCKDB_CLI (MSSQL_TEST_DUCKDB)"
	run="${MSSQL_TEST_RUN:-r$(od -An -N4 -tx4 /dev/urandom | tr -d ' \n')}"
	[[ "$run" =~ $RUN_ID_SHAPE ]] || die "MSSQL_TEST_RUN is r and 8 hex digits (part of the names the run drops), not '$run'"
	db="TestDB_${run}"
	trap 'drop_run "$run" || echo "test_db.sh: could not drop the databases of run $run; test_db.sh down $run" >&2' EXIT
	if ! out="$(seed_statements "$db" | duckdb_run)"; then
		masked "$out" | tail -20 >&2
		die "seeding $db failed"
	fi
	# The seed checked by what the tests read first, as integration_test.sh checks the container's TestDB.
	if ! printf "ATTACH %s AS seed_check (TYPE mssql);\nSELECT count(*) FROM seed_check.dbo.TestSimplePK;\n" \
		"$(sql_literal "$(dsn "$db")")" | duckdb_run >/dev/null; then
		die "$db is not seeded (no dbo.TestSimplePK)"
	fi
	export MSSQL_TEST_RUN="$run" MSSQL_TEST_DB="$db"
	MSSQL_TEST_DSN="$(dsn "$db")"
	export MSSQL_TEST_DSN
	export MSSQL_TESTDB_DSN="$MSSQL_TEST_DSN"
	export MSSQL_TEST_SERVER="$MSSQL_TEST_DSN" MSSQL_TEST_CONNECTION_STRING="$MSSQL_TEST_DSN"
	export MSSQL_TEST_URI="mssql://${MSSQL_TEST_USER}:${MSSQL_TEST_PASS}@${MSSQL_TEST_HOST}:${MSSQL_TEST_PORT}/${db}?${TLS_URI}"
	export MSSQL_TESTDB_URI="$MSSQL_TEST_URI"
	export MSSQL_TEST_DSN_TLS="mssql://${MSSQL_TEST_USER}:${MSSQL_TEST_PASS}@${MSSQL_TEST_HOST}:${MSSQL_TEST_PORT}/${db}?${TLS_URI_EXPLICIT}"
	echo "test_db.sh: run $run on $db (dropped at the end)"
	set +e
	"$@"
	rc=$?
	set -e
	exit "$rc"
	;;
*)
	die "usage: test_db.sh run <command> [args...] | test_db.sh down <run>"
	;;
esac
