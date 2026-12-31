# Makefile for DuckDB MSSQL Extension
# Compatible with DuckDB Community Extensions CI

PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Extension configuration
EXT_NAME=mssql
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# vcpkg integration
VCPKG_DIR := $(PROJ_DIR)vcpkg
VCPKG_TOOLCHAIN := $(VCPKG_DIR)/scripts/buildsystems/vcpkg.cmake

# Pass vcpkg toolchain to all builds (if vcpkg exists)
ifneq ($(wildcard $(VCPKG_TOOLCHAIN)),)
    EXT_FLAGS := -DCMAKE_TOOLCHAIN_FILE="$(VCPKG_TOOLCHAIN)" -DVCPKG_MANIFEST_DIR="$(PROJ_DIR)"
endif

# Spec 093 T6: `make MSSQL_TEST_SPATIAL=1` links the spatial extension in for test/sql/spatial (extension_config.cmake),
# its GDAL / PROJ / GEOS through the vcpkg manifest merged with ours (extension-ci-tools: a configuration step writes
# build/extension_configuration/vcpkg.json, each build's later -DVCPKG_MANIFEST_DIR; delete that directory when
# switching). Opt-in: the distribution pipeline (community) runs this Makefile and extension_config.cmake on every
# platform, and builds no spatial. Passed either way: CMake would keep an earlier ON in its cache.
ifeq ($(MSSQL_TEST_SPATIAL),1)
    EXT_FLAGS += -DMSSQL_TEST_SPATIAL=ON
    USE_MERGED_VCPKG_MANIFEST := 1
else
    EXT_FLAGS += -DMSSQL_TEST_SPATIAL=OFF
endif

# Spec 089 PR 2: `make MSSQL_TEST_DUCKLAKE=1` links DuckLake in for test/sql/ducklake (extension_config.cmake), its
# roaring (deletion vectors) through the merged vcpkg manifest as spatial's dependencies come. Opt-in for the same
# reason as spatial. Passed either way: CMake would keep an earlier ON in its cache.
ifeq ($(MSSQL_TEST_DUCKLAKE),1)
    EXT_FLAGS += -DMSSQL_TEST_DUCKLAKE=ON
    USE_MERGED_VCPKG_MANIFEST := 1
else
    EXT_FLAGS += -DMSSQL_TEST_DUCKLAKE=OFF
endif

# Build a DuckDB release pin AS that release. DuckDB 2.0's CMake labels every
# build v<X.Y>.0-dev<N> unless told otherwise, the release tag's commit
# included. A -dev build looks for extensions under its source id, where DuckDB
# publishes nothing for a release (INSTALL azure fails), and our loadable then
# carries a label no released DuckDB accepts. extension-ci-tools passes this
# variable to cmake. Local tags only: after a bump onto a new tag run
# `git -C duckdb fetch --tags`. CI exports the value from checkout_duckdb.sh,
# and a value from the environment or the command line wins.
ifeq ($(origin OVERRIDE_GIT_DESCRIBE),undefined)
    OVERRIDE_GIT_DESCRIBE := $(shell cd "$(PROJ_DIR)" && scripts/ci/duckdb_release_tag.sh 2>/dev/null)
endif

# Include DuckDB extension CI tools (provides: set_duckdb_version, release, debug, test, etc.)
include extension-ci-tools/makefiles/duckdb_extension.Makefile

#
# Custom targets (preserved from original Makefile)
#

.PHONY: azure-test code-pages-generate code-pages-tables code-pages-check-wire test-code-page test-code-page-portable bench-code-page bench-backup-xpress bench-code-page-tiers bench-code-page-column test-cpp test-cpp-run test-transaction-pin test-dml-vehicle test-backup-computed-key test-dead-connection test-rowid-debug vcpkg-setup docker-up docker-down docker-status integration-test test-all test-debug test-simple-query test-multi-instance-pool-isolation test-issue-96-attach-loop test-spec047-us1 test-result-stream-registry-isolation test-spec047-us3 test-concurrent-reads bench-build test-column-staging test-skip-form-equivalence test-row-reader-values test-row-stager test-row-stager-framing test-index-kind test-load-policy test-dml-capabilities counters-test joern-cpg joern-scan joern-shell fuzz-encode-replay fuzz-backup-replay test-backup-golden test-backup-strict-layout test-backup-read-ahead test-ducklake backup-oracle-build check-credential-logging leak-check help

# Bootstrap vcpkg if not present.
# Spec 052 PR #127 CI fix: check for the toolchain file specifically, not just
# the directory — a partially-populated `vcpkg/` (the bare directory without
# the bootstrap-shipped scripts) would otherwise pass the guard, and `make
# debug` would then run without -DCMAKE_TOOLCHAIN_FILE and fail in
# find_package(simdutf).
#
# The original trigger was a GitHub Actions cache restore creating an empty
# `vcpkg/` parent while restoring `vcpkg/installed/`. No workflow caches that
# path any more (the vcpkg binary cache lives in `vcpkg_bincache/`), so that
# specific route is gone — but the file check is strictly more robust than a
# directory check, so it stays.
vcpkg-setup:
	@if [ ! -f "$(VCPKG_TOOLCHAIN)" ]; then \
		echo "Bootstrapping vcpkg..."; \
		if [ ! -d "$(VCPKG_DIR)/.git" ]; then \
			rm -rf $(VCPKG_DIR); \
			git clone https://github.com/microsoft/vcpkg.git $(VCPKG_DIR); \
		fi; \
		baseline=$$(grep -o '"builtin-baseline": *"[a-f0-9]*"' $(PROJ_DIR)vcpkg.json | grep -oE '[a-f0-9]{40}'); \
		git -C $(VCPKG_DIR) checkout "$$baseline"; \
		$(VCPKG_DIR)/bootstrap-vcpkg.sh; \
	fi

# Docker targets for SQL Server test container
DOCKER_COMPOSE := docker/docker-compose.yml

docker-up:
	@echo "Starting SQL Server test container..."
	docker compose -f $(DOCKER_COMPOSE) up -d sqlserver
	@echo "Waiting for SQL Server to be healthy..."
	@# The health field, not a grep of the status line: "(unhealthy)" contains
	@# "healthy", so a server whose health check kept failing was reported ready.
	@timeout=120; while [ $$timeout -gt 0 ]; do \
		health=$$(docker compose -f $(DOCKER_COMPOSE) ps --format '{{.Health}}' sqlserver 2>/dev/null); \
		if [ "$$health" = "healthy" ]; then \
			echo "SQL Server is ready!"; \
			break; \
		fi; \
		if [ "$$health" = "unhealthy" ]; then \
			echo "SQL Server is unhealthy: docker compose -f $(DOCKER_COMPOSE) logs sqlserver" >&2; \
			exit 1; \
		fi; \
		echo "Waiting... ($$timeout seconds remaining)"; \
		sleep 5; \
		timeout=$$((timeout - 5)); \
	done; \
	if [ $$timeout -le 0 ]; then \
		echo "SQL Server did not become healthy in 120 s: docker compose -f $(DOCKER_COMPOSE) logs sqlserver" >&2; \
		exit 1; \
	fi
	@echo "Running init scripts..."
	docker compose -f $(DOCKER_COMPOSE) up sqlserver-init
	@echo "SQL Server is ready for testing!"

docker-down:
	@echo "Stopping SQL Server test container..."
	docker compose -f $(DOCKER_COMPOSE) down

docker-status:
	@echo "SQL Server container status:"
	@docker compose -f $(DOCKER_COMPOSE) ps sqlserver 2>/dev/null || echo "Container not running"
	@echo ""
	@echo "Testing connection..."
	@docker exec mssql-dev /opt/mssql-tools18/bin/sqlcmd -S localhost -U $(MSSQL_TEST_USER) -P '$(MSSQL_TEST_PASS)' -C -Q "SELECT 'Connection OK' AS status" 2>/dev/null || echo "Connection failed - is the container running?"

# Load environment from .env file if it exists
-include .env

# Default test environment variables (can be overridden by .env or command line)
MSSQL_TEST_HOST ?= localhost
MSSQL_TEST_PORT ?= 1433
MSSQL_TEST_USER ?= sa
MSSQL_TEST_PASS ?= TestPassword1
MSSQL_TEST_DB ?= master

# Derived connection strings (computed from base variables)
# TrustServerCertificate=yes on every DSN that reaches the docker server: it runs on
# its self-generated certificate, and since spec 074 the extension verifies the
# server certificate by default, as sqlcmd 18 does (which is why the compose
# healthcheck passes -C). The test for the default itself overrides this key.
MSSQL_TEST_DSN = Server=$(MSSQL_TEST_HOST),$(MSSQL_TEST_PORT);Database=$(MSSQL_TEST_DB);User Id=$(MSSQL_TEST_USER);Password=$(MSSQL_TEST_PASS);TrustServerCertificate=yes
MSSQL_TEST_URI = mssql://$(MSSQL_TEST_USER):$(MSSQL_TEST_PASS)@$(MSSQL_TEST_HOST):$(MSSQL_TEST_PORT)/$(MSSQL_TEST_DB)?trustservercertificate=true
MSSQL_TEST_DSN_TLS = mssql://$(MSSQL_TEST_USER):$(MSSQL_TEST_PASS)@$(MSSQL_TEST_HOST):$(MSSQL_TEST_PORT)/$(MSSQL_TEST_DB)?encrypt=true&trustservercertificate=true
# Spec 098: the TLS options of a connection a .test file builds ITSELF (from MSSQL_TEST_HOST and its
# neighbours: another database, another login, a secret), one spelling per form. A file writes
# `...;{MSSQL_TEST_TLS_ADO}`, `...&{MSSQL_TEST_TLS_URI}` or `{MSSQL_TEST_TLS_SECRET},` where it used to
# write TrustServerCertificate itself, so the strict lane (scripts/ci/integration_test.sh under
# MSSQL_TEST_STRICT=1) can make those connections Encrypt=Strict too.
MSSQL_TEST_TLS_ADO = TrustServerCertificate=yes
MSSQL_TEST_TLS_URI = trustservercertificate=true
MSSQL_TEST_TLS_SECRET = trust_server_certificate true
# TestDB connection strings for catalog tests
MSSQL_TESTDB_DSN = Server=$(MSSQL_TEST_HOST),$(MSSQL_TEST_PORT);Database=TestDB;User Id=$(MSSQL_TEST_USER);Password=$(MSSQL_TEST_PASS);TrustServerCertificate=yes
MSSQL_TESTDB_URI = mssql://$(MSSQL_TEST_USER):$(MSSQL_TEST_PASS)@$(MSSQL_TEST_HOST):$(MSSQL_TEST_PORT)/TestDB?trustservercertificate=true
# Four COPY tests gate on MSSQL_TEST_SERVER, which nothing has ever set — not
# this Makefile and not CI — so copy_connection_leak, copy_type_mismatch,
# copy_empty_schema and copy_existing_temp have been skipping silently since they
# were written. Same shape as issue #192, one env var lower down.
MSSQL_TEST_SERVER = $(MSSQL_TESTDB_DSN)
# And the same again: MSSQL_TEST_CONNECTION_STRING gates copy_auto_tablock,
# ctas_auto_tablock, ctas_if_not_exists and ddl_if_not_exists, and nothing has
# ever set it either. Two of those cover auto-TABLOCK — the behaviour spec 057
# rewrote — so the tests for that change had never executed once.
MSSQL_TEST_CONNECTION_STRING = $(MSSQL_TESTDB_DSN)

# Floor on the number of sqllogictest cases `integration-test` must actually run.
# Not a target to grow — a tripwire. The suite has been reported green while
# running 0 files (a tag that matched nothing) and while running 8 of 172 (the
# wrong filter), both exiting 0. Lower it deliberately, in the commit that
# removes files, or not at all.
MSSQL_MIN_TEST_CASES ?= 150

# Export all test environment variables for subprocesses
export MSSQL_TEST_HOST
export MSSQL_TEST_PORT
export MSSQL_TEST_USER
export MSSQL_TEST_PASS
export MSSQL_TEST_DB
export MSSQL_TEST_DSN
export MSSQL_TEST_URI
export MSSQL_TESTDB_DSN
export MSSQL_TESTDB_URI
export MSSQL_TEST_SERVER
export MSSQL_TEST_CONNECTION_STRING
# MSSQL_TEST_DSN_TLS was assigned above but deliberately NOT exported, so the
# four TLS files (tls_connection, tls_queries, tls_parallel, tls_multipacket)
# skipped on every run — and scripts/ci/check_require_env.sh accepted the bare
# assignment as proof they did not. SQL Server 2022 has TLS on by default with a
# self-signed certificate (see the header of tls_connection.test), which is the
# server `make docker-up` starts, so there is nothing left to opt into.
export MSSQL_TEST_DSN_TLS
export MSSQL_TEST_TLS_ADO
export MSSQL_TEST_TLS_URI
export MSSQL_TEST_TLS_SECRET
# Issue #578: a run's id, part of its database's name (TestDB_<run>) and of the fixture databases and
# logins its tests create (`{MSSQL_TEST_RUN}`), so two runs against one server never share one.
# scripts/ci/test_db.sh makes the database, points every DSN above at it, and drops it after the run;
# the targets that run the suite against a server go through it. Unset, test_db.sh draws one.
# Exported only when set: an empty value satisfies `require-env`, and the files would name their databases
# `i331t_`, one name for every run outside test_db.sh (review of the change).
ifneq ($(strip $(MSSQL_TEST_RUN)),)
export MSSQL_TEST_RUN
endif

# Integration tests - requires SQL Server running.
# Local Docker lane only: nothing here talks to a cloud database. test/sql/azure
# and test/sql/fabric are excluded by tag below, so that holds whatever the
# environment contains — not merely while the AZURE_* credentials happen to be
# unset. `make azure-test` is the lane that runs them.
integration-test: release
	@echo "Running integration tests..."
	@echo "NOTE: SQL Server must be running (use 'make docker-up' first)"
	@echo ""
	@echo "Test environment:"
	@echo "  MSSQL_TEST_HOST=$(MSSQL_TEST_HOST)"
	@echo "  MSSQL_TEST_PORT=$(MSSQL_TEST_PORT)"
	@echo "  MSSQL_TEST_USER=$(MSSQL_TEST_USER)"
	@echo "  MSSQL_TEST_DB=$(MSSQL_TEST_DB)"
	@# No DSN here: these lines land in logs and transcripts, and a DSN carries the password (the URI
	@# form as user:password@). The database is the run's own, TestDB_<run>, made by test_db.sh.
	@echo "  database: TestDB_<run>, made and dropped by scripts/ci/test_db.sh"
	@echo ""
	@if [ "$$(docker compose -f $(DOCKER_COMPOSE) ps --format '{{.Health}}' sqlserver 2>/dev/null)" != "healthy" ]; then \
		echo "WARNING: SQL Server container not detected. Run 'make docker-up' first."; \
	fi
	@# The path glob, not the group tags. `[integration]` and `[sql]` match only
	@# the 8 files at the TOP level of test/sql — the 164 in subdirectories are
	@# tagged `[mssql]`, and `"[mssql]"` matches NOTHING: sqllogictest registers a
	@# subdirectory file under its path, so the tag never becomes a Catch tag. It
	@# exits 0 having run zero tests, which is why nobody noticed.
	@#
	@# So every `.test` file written since the suite grew subdirectories has been
	@# invisible to this target and to CI. Third instance of the same class on this
	@# branch, and the widest: MSSQL_TEST_SERVER hid 4 files,
	@# MSSQL_TEST_CONNECTION_STRING hides 4 more, this hid 164.
	@# ...and the exit code alone would not have caught any of it. A filter that
	@# matches nothing is indistinguishable from a suite that passed, so the count
	@# is asserted, not the status (spec 063 D7).
	@# `~[azure]` / `~[fabric]` exclude the cloud lane BY CONSTRUCTION, not by
	@# hoping the credentials are unset. azure_lazy_loading.test CREATEs and
	@# DROPs tables in `dbo` on whatever AZURE_SQL_TEST_DSN points at, and the
	@# AZURE_* variables are process-wide exports (GNU Make 3.81 has no
	@# target-specific export), so a developer with real values in .env would
	@# otherwise get live DDL against their Azure database out of this target.
	@# Verified: 178 registered files -> 167 with the exclusions, none of them
	@# under test/sql/azure or test/sql/fabric. `make azure-test` runs those.
	@# The CI integration lane builds its own selection with `find` rather than
	@# going through this target, so scripts/ci/integration_test.sh carries the
	@# same exclusion — otherwise the claim would hold for these two targets only.
	@set -o pipefail; scripts/ci/test_db.sh run build/release/test/unittest "test/sql/*" "~[azure]" "~[fabric]" --force-reload 2>&1 | tee /tmp/mssql_integration.out
	@cases=$$(grep -oE '[0-9]+ test cases?' /tmp/mssql_integration.out | tail -1 | grep -oE '^[0-9]+'); \
	if [ -z "$$cases" ]; then \
		echo "integration-test: could not read a case count from the output — the suite did not report" >&2; exit 1; \
	fi; \
	if [ "$$cases" -lt $(MSSQL_MIN_TEST_CASES) ]; then \
		echo "integration-test: only $$cases cases ran, expected at least $(MSSQL_MIN_TEST_CASES)." >&2; \
		echo "  A filter that matches nothing exits 0. If files were deliberately removed," >&2; \
		echo "  lower MSSQL_MIN_TEST_CASES in the Makefile in the same commit." >&2; \
		exit 1; \
	fi; \
	echo "integration-test: $$cases cases ran (floor $(MSSQL_MIN_TEST_CASES))"

#===----------------------------------------------------------------------===#
# Azure / Fabric lane
#
# Kept out of integration-test on purpose: those files talk to a cloud database
# with real credentials, and azure_lazy_loading.test CREATEs and DROPs tables in
# `dbo` while it runs. integration-test describes itself as the local Docker
# lane, so it must not reach them — the extra AZURE_SQL_DDL_OK gate on that file
# is what keeps a developer who exported AZURE_SQL_TEST_DSN (as docs/TESTING.md
# tells them to) from getting silent DDL against their Azure database out of a
# target whose banner says "SQL Server must be running".
#
# `require azure` is the other half. The runner can only satisfy it by
# INSTALLing from LOCAL_EXTENSION_REPO with --autoloading, and nothing ever
# provisioned it that way, so every file in the group skipped and the run exited
# 0 — which is how two lines of never-executed WIP survived in the group for
# months. The isolated HOME matters too: an azure extension already installed in
# ~/.duckdb from another origin makes the runner's INSTALL fail on the origin
# conflict, which also surfaces as a silent skip.
#
# Only NON-EMPTY variables are exported. Exporting an empty AZURE_APP_ID would
# satisfy `require-env` and turn a skip into a live OAuth2 rejection — which is
# exactly what .env.example's placeholder values used to do.
#
# They go through make's own `export`, not a hand-quoted `env VAR='$(VAR)'`
# splice. Splicing puts the value through the shell: a single quote anywhere in
# AZURE_APP_SECRET (Azure client secrets are arbitrary printable ASCII) or in a
# DSN password ends the quoting early, and the remainder of the secret is
# executed as shell words. `export` passes values verbatim with no shell
# parsing, which is why every MSSQL_* variable already uses it.
#
# Exporting is process-wide rather than per-target — GNU Make 3.81, which is
# what macOS ships, has no target-specific `export` — so containment cannot
# rely on these staying unset elsewhere. It doesn't: integration-test and
# counters-test exclude [azure] and [fabric] by tag, so the cloud files are out
# of the local lane by construction whatever the environment holds.
#===----------------------------------------------------------------------===#
AZURE_EXT_REPO ?= $(CURDIR)/build/release/repository
AZURE_TEST_HOME ?= $(CURDIR)/build/release/azure-test-home
# Floor, same tripwire as MSSQL_MIN_TEST_CASES: a group where every file skips
# still reports "N test cases ... PASSED" and exits 0. Assertions cannot be
# faked that way. The first real run of this group was 168 assertions.
AZURE_MIN_ASSERTIONS ?= 100

AZURE_ENV_VARS := AZURE_APP_ID AZURE_DIRECTORY_ID AZURE_APP_SECRET \
                  AZURE_SQL_DB_HOST AZURE_SQL_DB \
                  AZURE_TENANT_ID AZURE_CLIENT_ID AZURE_CLIENT_SECRET \
                  AZURE_ACCESS_TOKEN AZURE_SQL_TEST_DSN AZURE_SQL_DDL_OK \
                  AZURE_WH_HOST AZURE_WH_NAME AZURE_WH_TOKEN
# Gated on the goal, because `export` at makefile scope applies to EVERY recipe
# in the invocation, not just this one. Ungated, a populated .env would put
# AZURE_APP_SECRET, AZURE_CLIENT_SECRET, AZURE_ACCESS_TOKEN and the DSN password
# into the environment of `make release` (cmake, ninja, vcpkg -- which writes
# build logs), `make docker-up` (the docker CLI), and everything else. The
# tag-based exclusion below contains the test-SELECTION risk; it does nothing
# about secrets in unrelated child processes.
#
# The gate is per-INVOCATION, not per-recipe, so it only helps if nothing else
# is built in the same command line. `azure-test: release` defeated it
# completely: `make azure-test` on an unbuilt tree satisfies the gate and then
# runs cmake/ninja/vcpkg inside it, which is the one invocation the gate exists
# for. So `release` is NOT a prerequisite -- build separately
# (`make release && make azure-test`) and the recipe's own guard says so when
# the build is missing.
ifneq ($(filter azure-test,$(MAKECMDGOALS)),)
# Strip ONE layer of surrounding quotes first. `-include .env` reads the file
# with make's syntax, not the shell's: for the shell `VAR='x'` means x, for
# make it means 'x' -- quotes included. The MSSQL_* convention is unquoted
# values so the docker lane never saw this, but dotenv habit is to quote, and
# every quoted AZURE_* value then reaches ${VAR} substitution in the .test
# files as 'value', splitting the SQL string it lands in:
#   Parser Error: syntax error at or near "hugr"
#   ATTACH 'Server='hugr-lab-dev-sql...';...'
unquote = $(patsubst "%",%,$(patsubst '%',%,$(1)))
$(foreach v,$(AZURE_ENV_VARS),$(if $($(v)),$(eval $(v) := $(call unquote,$($(v))))))
$(foreach v,$(AZURE_ENV_VARS),$(if $($(v)),$(eval export $(v))))
endif

azure-test:
	@echo "Running Azure / Fabric tests..."
	@echo "NOTE: needs real Azure credentials in .env (see .env.example), a built"
	@echo "      tree ('make release'), and the azure extension installed locally"
	@echo "      for THIS build: ./build/release/duckdb -c 'INSTALL azure;'"
	@echo "Variables supplied: $(foreach v,$(AZURE_ENV_VARS),$(if $($(v)),$(v)))"
	@echo ""
# The version directory is the release tag only for a RELEASE build.
# GetVersionDirectoryName() returns DuckDB::SourceID() -- a commit hash, never
# 'v'-prefixed -- for anything carrying '-dev', which is every build unless
# OVERRIDE_GIT_DESCRIBE names a release (set above when the pin is a release
# tag that `git -C duckdb tag` can see).
#
# So ASK THE BINARY rather than globbing. `ls */*/ | head -1` takes the
# lexicographically first of however many directories exist, and
# build/release/repository is never cleaned between builds -- after a submodule
# bump it holds the old and the new, and the stale one can win. The failure was
# loud but named a version this binary does not use, which reads as "install
# azure" rather than "stale repository directory".
#
# (Make comment, NOT tab-@#-in-a-continuation: a comment line spliced into the
# 'set -e; \' continuation reaches the shell with its '@#' intact and its
# backticks LIVE -- `*/*/` executed as command substitution and the recipe
# died with '@#: command not found' before running a single test.)
	@set -e; \
	if [ ! -x build/release/duckdb ]; then \
		echo "azure-test: build/release/duckdb missing - run 'make release' first." >&2; \
		exit 1; \
	fi; \
	lib_ver=$$(build/release/duckdb -noheader -list -c "SELECT library_version FROM pragma_version();"); \
	src_id=$$(build/release/duckdb -noheader -list -c "SELECT source_id FROM pragma_version();"); \
	case "$$lib_ver" in \
		*-dev*) ver="$$src_id" ;; \
		*)      ver="$$lib_ver" ;; \
	esac; \
	plat=$$(build/release/duckdb -noheader -list -c "PRAGMA platform;"); \
	echo "azure-test: extension directory for this build: $$ver/$$plat"; \
	repo_dir="$(AZURE_EXT_REPO)/$$ver/$$plat"; \
	if [ ! -d "$$repo_dir" ]; then \
		echo "azure-test: no local extension repository at $$repo_dir." >&2; \
		echo "  Run 'make release' first." >&2; exit 1; \
	fi; \
	src="$$HOME/.duckdb/extensions/$$ver/$$plat/azure.duckdb_extension"; \
	if [ ! -f "$$src" ]; then \
		echo "azure-test: $$src not found." >&2; \
		echo "  Install the azure extension for this DuckDB version first:" >&2; \
		echo "    ./build/release/duckdb -c \"INSTALL azure;\"" >&2; \
		exit 1; \
	fi; \
	cp "$$src" "$$repo_dir"; \
	rm -rf "$(AZURE_TEST_HOME)"; mkdir -p "$(AZURE_TEST_HOME)"; \
	if [ -n "$$AZURE_SQL_TEST_DSN" ]; then \
		for i in 1 2 3 4 5 6; do \
			if build/release/duckdb -c "ATTACH '$$AZURE_SQL_TEST_DSN' AS wake (TYPE mssql); SELECT 1;" >/dev/null 2>&1; then \
				echo "azure-test: database awake (attempt $$i)"; break; \
			fi; \
			echo "azure-test: waking the serverless database (attempt $$i; 40613 while it resumes is expected)..."; \
			sleep 20; \
		done; \
	fi; \
	set -o pipefail; \
	env HOME="$(AZURE_TEST_HOME)" LOCAL_EXTENSION_REPO="$(AZURE_EXT_REPO)" \
		IDENTITY_ENDPOINT=http://localhost:9/msi/token IDENTITY_HEADER=any \
		build/release/test/unittest test/sql/azure/azure_identity_hosts_applied.test \
		--autoloading available --force-reload 2>&1 | tee /tmp/mssql_azure_app.out || exit 1; \
	grep -q '(4 assertions' /tmp/mssql_azure_app.out || \
		{ echo "azure-test: azure_identity_hosts_applied.test did not run" >&2; exit 1; }; \
	env HOME="$(AZURE_TEST_HOME)" LOCAL_EXTENSION_REPO="$(AZURE_EXT_REPO)" \
		scripts/ci/azure_stub_cli_test.sh build/release/test/unittest --autoloading available --force-reload || exit 1; \
	env HOME="$(AZURE_TEST_HOME)" LOCAL_EXTENSION_REPO="$(AZURE_EXT_REPO)" \
		build/release/test/unittest "[azure],[fabric]" --autoloading available --force-reload \
		2>&1 | tee /tmp/mssql_azure.out
	@asserts=$$(grep -oE '[0-9]+ assertions?' /tmp/mssql_azure.out | tail -1 | grep -oE '^[0-9]+'); \
	if [ -z "$$asserts" ]; then \
		echo "azure-test: could not read an assertion count — the suite did not report" >&2; exit 1; \
	fi; \
	if [ "$$asserts" -lt $(AZURE_MIN_ASSERTIONS) ]; then \
		echo "azure-test: only $$asserts assertions ran, expected at least $(AZURE_MIN_ASSERTIONS)." >&2; \
		echo "  A group where every file skips still exits 0. Check that 'require azure'" >&2; \
		echo "  resolved and that the AZURE_* variables above are actually set." >&2; \
		exit 1; \
	fi; \
	echo "azure-test: $$asserts assertions ran (floor $(AZURE_MIN_ASSERTIONS))"

# Run the SQL suite with the performance counters ON (spec 057 step 0b).
#
# Separate from integration-test on purpose. The counters are a code path of
# their own — issue #233 was a crash that ONLY happened with them enabled, on a
# column chunk the stager published as CONSTANT — and a suite that never turns
# them on cannot catch that class again. Kept out of the default run because the
# counters write a summary per stream to stderr, which is noise for everything
# that is not measuring.
counters-test: release
	@echo "Running SQL suite with MSSQL_COUNTERS=1..."
	@echo "NOTE: SQL Server must be running (use 'make docker-up' first)"
	@echo ""
	MSSQL_COUNTERS=1 scripts/ci/test_db.sh run build/release/test/unittest "test/sql/*" "~[azure]" "~[fabric]" --force-reload

# Run all tests (unit + integration)
test-all: release
	@echo "Running all tests..."
	@echo ""
	@echo "Test environment:"
	@echo "  MSSQL_TEST_HOST=$(MSSQL_TEST_HOST)"
	@echo "  MSSQL_TEST_PORT=$(MSSQL_TEST_PORT)"
	@echo "  database: TestDB_<run>, made and dropped by scripts/ci/test_db.sh"
	@echo ""
	scripts/ci/test_db.sh run build/release/test/unittest "*mssql*" --force-reload

# Debug test run
test-debug: debug
	@echo "Running tests (debug build)..."
	MSSQL_TEST_DUCKDB=build/debug/duckdb scripts/ci/test_db.sh run build/debug/test/unittest "*mssql*" --force-reload

# C++ test sources (TDS layer + query layer - minimal, no DuckDB dependencies)
# Build and run the C++ simple query test (needs SQL Server). Linked against the extension's
# static library like test-transaction-pin: its hand-kept source list went stale (a TLS stub
# file that no longer exists) and the target stopped building.
test-simple-query: $(PIN_TEST_BUILD)
	@echo "Building C++ simple query test..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) -I src/include $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_simple_query.cpp \
	    $(PIN_TEST_LIBS) \
	    -o build/test/test_simple_query
	@echo ""
	@echo "Running test..."
	@echo "Test environment:"
	@echo "  MSSQL_TEST_HOST=$(MSSQL_TEST_HOST)"
	@echo "  MSSQL_TEST_PORT=$(MSSQL_TEST_PORT)"
	@echo "  MSSQL_TEST_USER=$(MSSQL_TEST_USER)"
	@echo "  MSSQL_TEST_DB=$(MSSQL_TEST_DB)"
	@echo ""
	$(PIN_TEST_RPATH) build/test/test_simple_query

# Spec 043: LOGIN7 non-ASCII fix + simdutf wrapper unit tests
# Pure in-memory test — does NOT need SQL Server or TLS. Uses the simdutf
# library already built into the debug/release tree by vcpkg.
LOGIN7_TEST_SOURCES := \
    src/tds/tds_packet.cpp \
    src/tds/tds_protocol.cpp \
    src/tds/tds_types.cpp \
    src/tds/encoding/utf16.cpp

LOGIN7_TEST_VCPKG_INSTALLED := build/debug/vcpkg_installed
LOGIN7_TEST_VCPKG_TRIPLET := $(shell ls $(LOGIN7_TEST_VCPKG_INSTALLED) 2>/dev/null | head -n 1)
LOGIN7_TEST_FLAGS := -std=c++17 -pthread -Wno-deprecated-declarations -DMSSQL_BENCH_BUILD
LOGIN7_TEST_INCLUDES := -I src/include -I duckdb/src/include -I duckdb/third_party/fmt/include \
    -I $(LOGIN7_TEST_VCPKG_INSTALLED)/$(LOGIN7_TEST_VCPKG_TRIPLET)/include
LOGIN7_TEST_LIBS := -L $(LOGIN7_TEST_VCPKG_INSTALLED)/$(LOGIN7_TEST_VCPKG_TRIPLET)/debug/lib -lsimdutf

test-login7-encoding: debug
	@echo "Building LOGIN7 + simdutf wrapper unit test..."
	@mkdir -p build/test
	@if [ -z "$(LOGIN7_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(LOGIN7_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(LOGIN7_TEST_FLAGS) $(LOGIN7_TEST_INCLUDES) \
	    test/cpp/test_login7_encoding.cpp \
	    $(LOGIN7_TEST_SOURCES) \
	    $(LOGIN7_TEST_LIBS) \
	    -o build/test/test_login7_encoding
	@echo ""
	@echo "Running LOGIN7 + simdutf unit test..."
	build/test/test_login7_encoding

# LOGIN7 response parser tests (issue #164 State byte + #183 length clamps +
# fuzz-found FEDAUTHINFO/ENVCHANGE OOB fixes). Same TDS-only source set as
# test-login7-encoding; mirrors what .github/workflows/ci.yml compiles.
test-login-error-state: debug
	@echo "Building LOGIN7 response-parser unit test..."
	@mkdir -p build/test
	@if [ -z "$(LOGIN7_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(LOGIN7_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(LOGIN7_TEST_FLAGS) $(LOGIN7_TEST_INCLUDES) \
	    test/cpp/test_login_error_state.cpp \
	    $(LOGIN7_TEST_SOURCES) \
	    $(LOGIN7_TEST_LIBS) \
	    -o build/test/test_login_error_state
	@echo ""
	@echo "Running LOGIN7 response-parser unit test..."
	build/test/test_login_error_state

# Spec 068: login-time routing (ENVCHANGE 20) hop driver. Drives a REAL
# TdsConnection against a loopback fake TDS server -- no SQL Server, no Azure,
# and no libduckdb: tds_connection.cpp reaches nothing outside the TDS layer,
# so the link set is the LOGIN7 one plus the socket + TLS TUs and OpenSSL.
# (The TLS TUs come in via tds_socket.hpp; the test itself runs use_encrypt=false.)
# Spec 074: tds_tls_impl.cpp loads the platform trust store, which on macOS is the
# keychain (Security + CoreFoundation frameworks); Linux needs nothing beyond OpenSSL.
ifeq ($(shell uname -s),Darwin)
TLS_TEST_PLATFORM_LIBS := -framework CoreFoundation -framework Security
else
TLS_TEST_PLATFORM_LIBS :=
endif

ROUTING_TEST_SOURCES := \
    src/tds/tds_connection.cpp \
    src/tds/tds_socket.cpp \
    src/tds/tls/tds_tls_context.cpp \
    src/tds/tls/tds_tls_impl.cpp \
    src/tds/tls/tls_ca_bundle.cpp \
    src/tds/tls/tls_platform_trust.cpp \
    $(LOGIN7_TEST_SOURCES)

test-login-routing-hops: debug
	@echo "Building login routing hop-driver unit test (spec 068)..."
	@mkdir -p build/test
	@if [ -z "$(LOGIN7_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(LOGIN7_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(LOGIN7_TEST_FLAGS) $(LOGIN7_TEST_INCLUDES) \
	    test/cpp/test_login_routing_hops.cpp \
	    $(ROUTING_TEST_SOURCES) \
	    $(LOGIN7_TEST_LIBS) -lssl -lcrypto $(TLS_TEST_PLATFORM_LIBS) \
	    -o build/test/test_login_routing_hops
	@echo ""
	@echo "Running login routing hop-driver unit test..."
	build/test/test_login_routing_hops

# Spec 058 D1-alt: the fast skip walk must consume exactly what the legacy
# per-value walk consumes, for every TDS type. Two switches in one file with
# nothing holding them together — a width edited in ResolveSkipForm but not in
# SkipValue misframes every row after that column and no other test notices.
# TDS-only: no libduckdb.
test-skip-form-equivalence: debug
	@echo "Building SkipForm equivalence unit test (spec 058 D1-alt)..."
	@mkdir -p build/test
	@if [ -z "$(LOGIN7_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(LOGIN7_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(LOGIN7_TEST_FLAGS) $(LOGIN7_TEST_INCLUDES) \
	    test/cpp/test_skip_form_equivalence.cpp \
	    src/tds/tds_row_reader.cpp src/tds/tds_column_metadata.cpp \
	    src/tds/tds_types.cpp src/tds/tds_token_parser.cpp src/tds/encoding/utf16.cpp \
	    $(LOGIN7_TEST_LIBS) \
	    -o build/test/test_skip_form_equivalence
	@echo ""
	build/test/test_skip_form_equivalence

# RowReader's per-value readers (review of #648): ReadValue / ReadValueNBC read a value in the bytes
# the skip walks skip it in, for every TDS type, and the two row forms differ only where they should
# (a 1-byte length of 0, a ROW's GUID). TDS-only: no libduckdb.
test-row-reader-values: debug
	@echo "Building RowReader value-reader unit test (review of #648)..."
	@mkdir -p build/test
	@if [ -z "$(LOGIN7_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(LOGIN7_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(LOGIN7_TEST_FLAGS) $(LOGIN7_TEST_INCLUDES) \
	    test/cpp/test_row_reader_values.cpp \
	    src/tds/tds_row_reader.cpp src/tds/tds_column_metadata.cpp \
	    src/tds/tds_types.cpp src/tds/tds_token_parser.cpp src/tds/encoding/utf16.cpp \
	    $(LOGIN7_TEST_LIBS) \
	    -o build/test/test_row_reader_values
	@echo ""
	build/test/test_row_reader_values

# Spec 053 (#161): lazy GSSAPI/krb5 runtime loader unit test.
# Pure in-memory — does NOT need SQL Server or a KDC. On Linux it links only
# libdl (NOT libgssapi/libkrb5), demonstrating the no-link property: the shim
# resolves gss_*/krb5_* at runtime via dlopen. Headers come from pkg-config.
# On macOS the GSS system framework is linked (the macOS path uses direct
# symbol addresses).
GSSRT_TEST_FLAGS := -std=c++17 -pthread -Wno-deprecated-declarations -DMSSQL_ENABLE_KRB5=1
GSSRT_TEST_INCLUDES := -I src/include
GSSRT_TEST_UNAME := $(shell uname -s)
ifeq ($(GSSRT_TEST_UNAME),Darwin)
GSSRT_TEST_PLATFORM_LIBS := -framework GSS
else
GSSRT_TEST_INCLUDES += $(shell pkg-config --cflags krb5-gssapi krb5 2>/dev/null)
GSSRT_TEST_PLATFORM_LIBS := -ldl
endif

test-gssapi-runtime:
	@echo "Building GSSAPI runtime loader unit test (spec 053)..."
	@mkdir -p build/test
	$(CXX) $(GSSRT_TEST_FLAGS) $(GSSRT_TEST_INCLUDES) \
	    test/cpp/test_gssapi_runtime.cpp \
	    src/tds/auth/gssapi_runtime.cpp \
	    $(GSSRT_TEST_PLATFORM_LIBS) \
	    -o build/test/test_gssapi_runtime
	@echo ""
	@echo "Running gssapi_runtime unit test..."
	build/test/test_gssapi_runtime

# Spec 049 (#85): MSSQLIndexKind / sys.indexes.type mapping unit test.
# Pure in-memory — no SQL Server, no vcpkg, and nothing to link: the mapper is
# in a self-contained header, so -I src/include is the whole dependency.
# This is what keeps the catalog's index_kind honest until the write path
# consumes it (PR #223 review).
INDEX_KIND_TEST_FLAGS := -std=c++17 -pthread -Wno-deprecated-declarations
INDEX_KIND_TEST_INCLUDES := -I src/include

test-index-kind:
	@echo "Building MSSQLIndexKind unit test (spec 049, #85)..."
	@mkdir -p build/test
	$(CXX) $(INDEX_KIND_TEST_FLAGS) $(INDEX_KIND_TEST_INCLUDES) \
	    test/cpp/test_index_kind.cpp \
	    -o build/test/test_index_kind
	@echo ""
	@echo "Running MSSQLIndexKind unit test..."
	build/test/test_index_kind

# Spec 077 W1: ChooseRowIdKey — which index becomes a table's rowid, and why
# each one that does not was rejected. Header-only, no server, no linking.
test-rowid-key-choice:
	@echo "Building ChooseRowIdKey unit test (spec 077 W1)..."
	@mkdir -p build/test
	$(CXX) $(INDEX_KIND_TEST_FLAGS) $(INDEX_KIND_TEST_INCLUDES) \
	    test/cpp/test_rowid_key_choice.cpp \
	    -o build/test/test_rowid_key_choice
	@echo ""
	@echo "Running ChooseRowIdKey unit test..."
	build/test/test_rowid_key_choice

# Spec 080 D0: DmlCapabilities::Resolve -- the DML forms each platform takes and
# when rung 3 may use IS NOT DISTINCT FROM. Header-only, no server, no linking.
test-dml-capabilities:
	@echo "Building DmlCapabilities unit test (spec 080 D0)..."
	@mkdir -p build/test
	$(CXX) $(INDEX_KIND_TEST_FLAGS) $(INDEX_KIND_TEST_INCLUDES) \
	    test/cpp/test_dml_capabilities.cpp \
	    -o build/test/test_dml_capabilities
	@echo ""
	@echo "Running DmlCapabilities unit test..."
	build/test/test_dml_capabilities

# Spec 077 W2: the IDENTITY_INSERT bracket text and the explained server
# refusals (1088 / 8106 / 8107). Header-only, no server, no linking.
test-identity-insert:
	@echo "Building IDENTITY_INSERT unit test (spec 077 W2)..."
	@mkdir -p build/test
	$(CXX) $(INDEX_KIND_TEST_FLAGS) $(INDEX_KIND_TEST_INCLUDES) \
	    test/cpp/test_identity_insert.cpp \
	    -o build/test/test_identity_insert
	@echo ""
	@echo "Running IDENTITY_INSERT unit test..."
	build/test/test_identity_insert

# Spec 063 D1: MSSQLResolveLoadPolicy — who supplies a bulk-load writer's
# connection, and how many writers there may be.
#
# Pure in-memory, nothing to link: copy/load_policy.hpp is a self-contained
# header of plain types for exactly this reason. Every case it decides is one
# where being wrong is SILENT (a writer handed the pinned connection, a second
# writer whose rows do not roll back, a second writer against a session-scoped
# `#temp` target), so an end-to-end test would see a load that succeeded.
LOAD_POLICY_TEST_FLAGS := -std=c++17 -pthread -Wno-deprecated-declarations
LOAD_POLICY_TEST_INCLUDES := -I src/include

test-load-policy:
	@echo "Building load-policy unit test (spec 063 D1)..."
	@mkdir -p build/test
	$(CXX) $(LOAD_POLICY_TEST_FLAGS) $(LOAD_POLICY_TEST_INCLUDES) \
	    test/cpp/test_load_policy.cpp \
	    -o build/test/test_load_policy
	@echo ""
	@echo "Running load-policy unit test..."
	build/test/test_load_policy

# ---------------------------------------------------------------------------
# Standalone C++ unit tests (no Catch, no SQL Server, own main()).
#
# These files existed in test/cpp/ for a long time WITHOUT being built by
# anything — not CMake, not this Makefile, not CI. Nothing compiled them, so
# nothing noticed when the code moved underneath: four expectations were stale
# (HUGEINT and INTERVAL "unsupported" since spec 045 made them DECIMAL(38,0) and
# NVARCHAR(50); TIMESTAMP as DATETIME2(7); an identifier-quoting case with one
# bracket too many), and one described output the code no longer produced. A
# test nobody runs is documentation that looks like a guarantee.
#
# They link against the built extension archive, so `make` (release) first.
# ---------------------------------------------------------------------------
STANDALONE_TEST_SOURCES := \
    test/cpp/test_host_allocator.cpp \
    test/cpp/test_loadable_allocator.cpp \
    test/cpp/test_counted_bytes.cpp \
    test/cpp/test_ddl_translator.cpp \
    test/cpp/test_ctas_type_mapping.cpp \
    test/cpp/test_login_retry.cpp \
    test/cpp/codec/test_type_converter_fallback.cpp \
    test/cpp/backup/test_backup_allocation.cpp \
    test/cpp/backup/test_backup_apply_partitions.cpp \
    test/cpp/backup/test_backup_apply_steps.cpp \
    test/cpp/backup/test_backup_boot.cpp \
    test/cpp/backup/test_backup_bytes.cpp \
    test/cpp/backup/test_backup_cache.cpp \
    test/cpp/backup/test_backup_discovery.cpp \
    test/cpp/backup/test_backup_unit_pages.cpp \
    test/cpp/backup/test_backup_catalog_model.cpp \
    test/cpp/backup/test_backup_columnstore.cpp \
    test/cpp/backup/test_backup_cs_segment.cpp \
    test/cpp/backup/test_backup_cs_values.cpp \
    test/cpp/backup/test_backup_cs_dictionary.cpp \
    test/cpp/backup/test_backup_cs_strings.cpp \
    test/cpp/backup/test_backup_cs_vld.cpp \
    test/cpp/backup/test_backup_cs_rows.cpp \
    test/cpp/backup/test_backup_cd.cpp \
    test/cpp/backup/test_backup_page_ci.cpp \
    test/cpp/backup/test_backup_cd_writer.cpp \
    test/cpp/backup/test_backup_checkpoint.cpp \
    test/cpp/backup/test_backup_in_memory.cpp \
    test/cpp/backup/test_backup_container.cpp \
    test/cpp/backup/test_backup_extent_reads.cpp \
    test/cpp/backup/test_backup_crypto.cpp \
    test/cpp/backup/test_backup_graph.cpp \
    test/cpp/backup/test_backup_hash.cpp \
    test/cpp/backup/test_backup_history.cpp \
    test/cpp/backup/test_backup_iam.cpp \
    test/cpp/backup/test_backup_schema_changes.cpp \
    test/cpp/backup/test_backup_lob.cpp \
    test/cpp/backup/test_backup_lob_map.cpp \
    test/cpp/backup/test_backup_log_tail.cpp \
    test/cpp/backup/test_backup_log_version.cpp \
    test/cpp/backup/test_backup_info.cpp \
    test/cpp/backup/test_backup_mtf.cpp \
    test/cpp/backup/test_backup_open_pass.cpp \
    test/cpp/backup/test_backup_warm_gate.cpp \
    test/cpp/backup/test_backup_page_index.cpp \
    test/cpp/backup/test_backup_pages.cpp \
    test/cpp/backup/test_backup_pass_search.cpp \
    test/cpp/backup/test_backup_sweep.cpp \
    test/cpp/backup/test_backup_ranges.cpp \
    test/cpp/backup/test_backup_record.cpp \
    test/cpp/backup/test_backup_recovery.cpp \
    test/cpp/backup/test_backup_recovery_rule.cpp \
    test/cpp/backup/test_backup_step_touch.cpp \
    test/cpp/backup/test_backup_page_spill.cpp \
    test/cpp/backup/test_backup_record_stager.cpp \
    test/cpp/backup/test_backup_reservation.cpp \
    test/cpp/backup/test_backup_rows.cpp \
    test/cpp/backup/test_backup_source.cpp \
    test/cpp/backup/test_backup_system_tables.cpp \
    test/cpp/backup/test_backup_versions.cpp \
    test/cpp/backup/test_backup_xpress.cpp \
    test/cpp/backup/test_backup_xpress_diff.cpp \
    test/cpp/backup/test_backup_zero_copy.cpp \
    test/cpp/backup/test_backup_zstd.cpp \
    test/cpp/backup/test_backup_deflate.cpp \
    test/cpp/test_catalog_filter.cpp \
    test/cpp/test_filter_encoder.cpp \
    test/cpp/test_statistics_provider.cpp \
    test/cpp/test_connection_error_translation.cpp \
    test/cpp/test_connection_string.cpp \
    test/cpp/test_spn_host_resolution.cpp \
    test/cpp/test_named_instance_host.cpp \
    test/cpp/test_insert_bulk_sql.cpp \
    test/cpp/test_bcp_response.cpp \
    test/cpp/test_utf16_ill_formed.cpp \
    test/cpp/test_identifier_utf8.cpp \
    test/cpp/test_bcp_column_metadata.cpp \
    test/cpp/test_vector_encodings.cpp \
    test/cpp/test_write_column_ops.cpp \
    test/cpp/test_collation_metadata.cpp \
    test/cpp/test_tls_verification.cpp \
    test/cpp/test_tls_ca_bundle.cpp \
    test/cpp/test_tls_platform_trust.cpp \
    test/cpp/test_tds_socket.cpp \
    test/cpp/test_attention_drain.cpp \
    test/cpp/test_encryption_decision.cpp \
    test/cpp/test_value_serializer.cpp \
    test/cpp/test_batch_builder.cpp \
    test/cpp/test_insert_executor.cpp \
    test/cpp/test_jwt_parser.cpp \
    test/cpp/test_azure_command_runner.cpp \
    test/cpp/test_azure_arc.cpp \
    test/cpp/test_token_sources.cpp \
    test/cpp/test_azure_http.cpp \
    test/cpp/test_managed_identity.cpp \
    test/cpp/test_catalog_token.cpp \
    test/cpp/test_fedauth_encoding.cpp \
    test/cpp/test_bcp_row_encoder.cpp \
    test/cpp/test_incremental_cache.cpp \
    test/cpp/test_pool_creation_failure.cpp \
    test/cpp/test_ddl_detect.cpp \
    test/cpp/test_pool_prewarm.cpp \
    test/cpp/test_result_stream_drain.cpp \
    test/cpp/test_pool_acquire_limit.cpp \
    test/cpp/test_token_parser_tokens.cpp \
    test/cpp/test_token_parser_memory.cpp \
    test/cpp/test_pooled_memory.cpp \
    test/cpp/test_spilling_rows.cpp \
    test/cpp/test_udt_variant_wire.cpp \
    test/cpp/test_column_metadata.cpp \
    test/cpp/test_value_widths.cpp \
    test/cpp/test_column_names.cpp \
    test/cpp/test_sql_params.cpp \
    test/cpp/test_vector_distance.cpp \
    test/cpp/test_sql_writer.cpp \
    test/cpp/test_merge_shape.cpp \
    test/cpp/test_year_range.cpp \
    test/cpp/test_decimal_arithmetic.cpp \
    test/cpp/test_query_hints.cpp \
    test/cpp/test_describe_cache.cpp \
    test/cpp/test_plp_reserve.cpp \
    test/cpp/test_function_fallibility.cpp \
    test/cpp/codec/test_binary_codec.cpp \
    test/cpp/codec/test_boolean_codec.cpp \
    test/cpp/codec/test_datetime_codec.cpp \
    test/cpp/codec/test_decimal_codec.cpp \
    test/cpp/codec/test_float_codec.cpp \
    test/cpp/codec/test_integer_codec.cpp \
    test/cpp/codec/test_money_codec.cpp \
    test/cpp/codec/test_string_codec.cpp \
    test/cpp/codec/test_uuid_codec.cpp \
    test/cpp/codec/test_code_page.cpp \
    test/cpp/codec/test_variant_envelope.cpp \
    test/cpp/codec/test_ssclrt.cpp \
    test/cpp/codec/test_ssclrt_write.cpp \
    test/cpp/codec/test_spatial_validate.cpp \
    test/cpp/codec/test_hierarchyid.cpp \
    test/cpp/codec/test_vector_codec.cpp \
    test/cpp/codec/test_json_binary.cpp \
    test/cpp/codec/test_binxml.cpp \
    test/cpp/codec/test_vector_scatter.cpp \
    test/cpp/codec/test_variant_write.cpp

STANDALONE_TEST_FLAGS := -std=c++17 -pthread -Wno-deprecated-declarations
STANDALONE_TEST_INCLUDES := -I src/include -I duckdb/src/include -I duckdb/third_party/fmt/include
STANDALONE_TEST_VCPKG_LIB := $(firstword $(wildcard build/release/vcpkg_installed/*/lib))
# The vcpkg include dir is for test_tls_verification.cpp (spec 074), whose
# in-process server is written against OpenSSL directly, and for the backup tests' zstd (spec 085;
# DuckDB's own zstd.h is not on this path). Appended here, after
# the lib dir it is derived from, because both are simply-expanded.
STANDALONE_TEST_INCLUDES += -I $(STANDALONE_TEST_VCPKG_LIB)/../include
STANDALONE_TEST_UNAME := $(shell uname -s)
# GNU ld resolves archives in ONE pass and in order, so libmssql_extension.a is
# scanned before libduckdb_static.a's generated_extension_loader.o pulls in a
# reference to MssqlExtension's vtable — and the link dies with "undefined
# reference to `vtable for duckdb::MssqlExtension'". macOS's ld64 is iterative by
# default, which is why this target passed locally for its whole life and failed
# the first time CI ran it on Linux (PR #283). ci.yml's hand-written
# test_vector_encodings step already documented and worked around exactly this;
# the Makefile did not, because nothing ran it on Linux.
ifeq ($(STANDALONE_TEST_UNAME),Darwin)
STANDALONE_TEST_PLATFORM_LIBS := -framework GSS -framework CoreFoundation -framework Security
STANDALONE_TEST_GROUP_START :=
STANDALONE_TEST_GROUP_END :=
else
STANDALONE_TEST_PLATFORM_LIBS := -lgssapi_krb5 -ldl -lrt
STANDALONE_TEST_GROUP_START := -Wl,--start-group
STANDALONE_TEST_GROUP_END := -Wl,--end-group
endif

# `test-cpp` builds first; `test-cpp-run` assumes the archives already exist, so
# CI can run the SAME list after its own cmake build without triggering a
# rebuild. STANDALONE_TEST_SOURCES is then the single source of truth for what
# gets run, locally and in CI (job 1217) — the CI job used to hand-enumerate a
# subset, so tests added here did not gate a PR.
test-cpp: release test-cpp-run

# Each test is one compile and one static link against libduckdb_static, and they were built and run one
# after another: 7.5 minutes of CI's build job for about 90 of them. They are independent, so they go
# STANDALONE_TEST_JOBS at a time (the machine's cores, at most 8: a link holds the archive in memory);
# each leaves its outcome in build/test/<name>.status and the results are reported in the list's order.
# A test with no status (its shell was killed) counts as failed. STANDALONE_TEST_JOBS=1 is the old order.
STANDALONE_TEST_JOBS ?= $(shell n=$$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4); [ "$$n" -gt 8 ] && n=8; echo $$n)

# The tests load what they use themselves (LoadStaticExtension<MssqlExtension>), so they link no other extension's
# archive and not the generated loader, which registers every extension the build links statically (DuckDB 2.0's
# registry, in libduckdb_static, needs neither). With the spatial extension in the build (MSSQL_TEST_SPATIAL=ON,
# ci.yml's build job) GNU ld took a member of spatial's archive for a symbol it happens to define, and its PROJ /
# SQLite references were then unresolved -- spatial is an SQL test's business, never a C++ one's.
test-cpp-run:
	@echo "Building standalone C++ unit tests..."
	@mkdir -p build/test
	@if [ ! -f build/release/extension/mssql/libmssql_extension.a ]; then \
		echo "ERROR: build/release/extension/mssql/libmssql_extension.a missing; run 'make' first." >&2; \
		exit 1; \
	fi
	@if [ ! -f build/release/extension/mssql/mssql.duckdb_extension ]; then \
		echo "ERROR: build/release/extension/mssql/mssql.duckdb_extension missing (test_loadable_allocator loads it); run 'make' first." >&2; \
		exit 1; \
	fi
	@libs="build/release/extension/mssql/libmssql_extension.a build/release/src/libduckdb_static.a \
	      $$(find build/release/third_party -name '*.a' 2>/dev/null | tr '\n' ' ') \
	      build/release/src/libduckdb_static.a \
	      $(STANDALONE_TEST_VCPKG_LIB)/libssl.a $(STANDALONE_TEST_VCPKG_LIB)/libcrypto.a $(STANDALONE_TEST_VCPKG_LIB)/libsimdutf.a $(STANDALONE_TEST_VCPKG_LIB)/libzstd.a $(STANDALONE_TEST_VCPKG_LIB)/libdeflate.a"; \
	export libs; \
	for f in $(STANDALONE_TEST_SOURCES); do rm -f build/test/$$(basename $$f .cpp).status; done; \
	printf '%s\n' $(STANDALONE_TEST_SOURCES) | xargs -P $(STANDALONE_TEST_JOBS) -n 1 sh -c ' \
		f=$$1; n=$$(basename $$f .cpp); \
		if ! $(CXX) $(STANDALONE_TEST_FLAGS) $(STANDALONE_TEST_INCLUDES) $$f \
		    $(STANDALONE_TEST_GROUP_START) $$libs $(STANDALONE_TEST_GROUP_END) $(STANDALONE_TEST_PLATFORM_LIBS) \
		    -o build/test/$$n 2>build/test/$$n.log; then echo build >build/test/$$n.status; \
		elif build/test/$$n >build/test/$$n.out 2>&1; then echo pass >build/test/$$n.status; \
		else echo fail >build/test/$$n.status; fi' sh; \
	fail=0; \
	for f in $(STANDALONE_TEST_SOURCES); do \
		n=$$(basename $$f .cpp); \
		case "$$(cat build/test/$$n.status 2>/dev/null)" in \
			pass) echo "  PASS $$n";; \
			build) echo "  BUILD FAIL $$n:"; tail -20 build/test/$$n.log; fail=1;; \
			*) echo "  FAIL $$n"; tail -5 build/test/$$n.out 2>/dev/null; fail=1;; \
		esac; \
	done; \
	exit $$fail

# Spec 045: SQL Server Browser parser unit tests (Phase 0).
# Pure unit test — no SQL Server, no vcpkg, no DuckDB linkage required.
# Compiles the resolver TU together with the test driver as a standalone
# binary. Phase 1 will extend the same target with a loopback UDP listener
# test (still no external network).
INSTANCE_RESOLVER_TEST_SOURCES := src/connection/instance_resolver.cpp
INSTANCE_RESOLVER_TEST_FLAGS := -std=c++17 -pthread -Wno-deprecated-declarations
INSTANCE_RESOLVER_TEST_INCLUDES := -I src/include

test-instance-resolver:
	@echo "Building SQL Browser parser unit test (spec 045, Phase 0)..."
	@mkdir -p build/test
	$(CXX) $(INSTANCE_RESOLVER_TEST_FLAGS) $(INSTANCE_RESOLVER_TEST_INCLUDES) \
	    test/cpp/test_instance_resolver.cpp \
	    $(INSTANCE_RESOLVER_TEST_SOURCES) \
	    -o build/test/test_instance_resolver
	@echo ""
	@echo "Running SQL Browser parser unit test..."
	build/test/test_instance_resolver

# TDS token-parser security regression (ASan + UBSan). Reproduces the ERROR/INFO
# under-declared-length heap-buffer-overflow found by fuzzing (fuzz/fuzz_tds_tokens);
# crashes under ASan on a regression. No SQL Server; uses vcpkg simdutf like login7.
TOKEN_SEC_TEST_SOURCES := \
    src/tds/tds_token_parser.cpp \
    src/tds/tds_row_reader.cpp \
    src/tds/tds_column_metadata.cpp \
    src/tds/tds_types.cpp \
    src/tds/encoding/utf16.cpp
TOKEN_SEC_TEST_FLAGS := -std=c++17 -g -O1 -pthread -Wno-deprecated-declarations \
    -fsanitize=address,undefined -fno-sanitize-recover=all
TOKEN_SEC_TEST_INCLUDES := -I src/include -I duckdb/src/include -I duckdb/third_party/fmt/include \
    -I $(LOGIN7_TEST_VCPKG_INSTALLED)/$(LOGIN7_TEST_VCPKG_TRIPLET)/include
TOKEN_SEC_TEST_LIBS := -L $(LOGIN7_TEST_VCPKG_INSTALLED)/$(LOGIN7_TEST_VCPKG_TRIPLET)/debug/lib -lsimdutf

test-token-parser-security: debug
	@echo "Building TDS token-parser security regression (ASan+UBSan)..."
	@mkdir -p build/test
	@if [ -z "$(LOGIN7_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(LOGIN7_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(TOKEN_SEC_TEST_FLAGS) $(TOKEN_SEC_TEST_INCLUDES) \
	    test/cpp/test_token_parser_security.cpp \
	    $(TOKEN_SEC_TEST_SOURCES) \
	    $(TOKEN_SEC_TEST_LIBS) \
	    -o build/test/test_token_parser_security
	@echo ""
	@echo "Running TDS token-parser security regression..."
	build/test/test_token_parser_security

# Spec 054 D2: benchmark build — release build with TPC-H (dbgen) enabled for
# the e2e materialization benches (test/bench/bench_tpch_e2e.sh).
# tpch must NOT go into extension_config.cmake (that file ships to community
# builds); test/bench/bench_extension_config.cmake carries it and is prepended
# here via the ci-tools EXTRA_EXTENSION_CONFIGS hook.
# NOTE: a later plain `make`/`make release` reconfigures WITHOUT tpch (cmake
# drops it on re-run) — re-run `make bench-build` before benchmarking.
bench-build:
	EXTRA_EXTENSION_CONFIGS='$(PROJ_DIR)test/bench/bench_extension_config.cmake' $(MAKE) release

# Spec 044: codec microbenchmark — the fast path vs the replacing fallback.
# Manual target; NOT part of `make test` or any CI workflow.
# Requires `make debug` first to populate build/debug/vcpkg_installed.
BENCH_UTF16_VCPKG_INSTALLED := build/release/vcpkg_installed
BENCH_UTF16_VCPKG_TRIPLET := $(shell ls $(BENCH_UTF16_VCPKG_INSTALLED) 2>/dev/null | head -n 1)
BENCH_UTF16_SOURCES := src/tds/encoding/utf16.cpp
BENCH_UTF16_FLAGS := -std=c++17 -O3 -pthread -Wno-deprecated-declarations -DMSSQL_BENCH_BUILD
BENCH_UTF16_INCLUDES := -I src/include -I duckdb/src/include -I duckdb/third_party/fmt/include \
    -I $(BENCH_UTF16_VCPKG_INSTALLED)/$(BENCH_UTF16_VCPKG_TRIPLET)/include
# Link against the RELEASE simdutf (optimized SIMD path). The debug build
# of simdutf disables intrinsics and is dramatically slower; using it for
# a perf benchmark would be misleading.
BENCH_UTF16_LIBS := -L $(BENCH_UTF16_VCPKG_INSTALLED)/$(BENCH_UTF16_VCPKG_TRIPLET)/lib -lsimdutf

bench-utf16: release
	@echo "Building UTF-16 codec microbenchmark (spec 044)..."
	@mkdir -p build/test
	@if [ -z "$(BENCH_UTF16_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(BENCH_UTF16_VCPKG_INSTALLED) has no triplet subdir; run 'make release' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(BENCH_UTF16_FLAGS) $(BENCH_UTF16_INCLUDES) \
	    test/cpp/bench_utf16.cpp \
	    $(BENCH_UTF16_SOURCES) \
	    $(BENCH_UTF16_LIBS) \
	    -o build/test/bench_utf16
	@echo ""
	@echo "Running UTF-16 codec microbenchmark..."
	build/test/bench_utf16

# Spec 091: SQL Server code pages. The tables are the server's own answers, generated once
# and committed (tools/code_pages/data/ -> src/codec/code_page/code_page_tables.cpp):
#   make code-pages-generate       ask the test server again (needs `make docker-up`)
#   make code-pages-tables         re-emit the C++ from the committed data
#   make code-pages-check-wire     every collation's wire key against the test server
#   make test-code-page            the kernel against the data; no server, no DuckDB, no
#                                  simdutf: the platform's SIMD form (NEON / SSE2)
#   make test-code-page-portable   the same, built with the 8-byte SWAR form
#   make bench-code-page           the kernel against today's UTF-16 path; manual, not in CI
#   make bench-code-page-tiers     the single-byte kernel's time per tier (ns per 32 bytes)
# Both tests compile -std=c++17, the standard the extension builds at (DuckDB requires it), and run in CI's
# cpp-unit-tests job on Linux and macOS.
CODE_PAGE_SOURCES := src/codec/code_page/code_page.cpp src/codec/code_page/code_page_avx2.cpp \
    src/codec/code_page/code_page_avx512.cpp \
    src/codec/code_page/code_page_tables.cpp
CODE_PAGE_TEST_FLAGS := -std=c++17 -O2 -Wall -Wextra -I src/include

# The DSN reaches generate.py through the environment (MSSQL_TEST_DSN is exported above),
# never through argv, where it would show in `ps`.
code-pages-generate: release
	@python3 tools/code_pages/generate.py
	@python3 tools/code_pages/emit_tables.py

code-pages-tables:
	@python3 tools/code_pages/emit_tables.py

# Spec 092 D1: every collation's wire key against a live server (needs `make docker-up`).
code-pages-check-wire: release
	@python3 tools/code_pages/check_wire_keys.py

test-code-page:
	@mkdir -p build/test
	$(CXX) $(CODE_PAGE_TEST_FLAGS) test/cpp/codec/test_code_page.cpp $(CODE_PAGE_SOURCES) \
	    -o build/test/test_code_page
	build/test/test_code_page

test-code-page-portable:
	@mkdir -p build/test
	$(CXX) $(CODE_PAGE_TEST_FLAGS) -DMSSQL_CODE_PAGE_PORTABLE test/cpp/codec/test_code_page.cpp $(CODE_PAGE_SOURCES) \
	    -o build/test/test_code_page_portable
	build/test/test_code_page_portable

bench-code-page-tiers:
	@mkdir -p build/test
	$(CXX) -std=c++17 -O3 -DNDEBUG -I src/include test/cpp/bench_code_page_tiers.cpp $(CODE_PAGE_SOURCES) \
	    -o build/test/bench_code_page_tiers
	build/test/bench_code_page_tiers

bench-code-page: release
	@mkdir -p build/test
	$(CXX) $(BENCH_UTF16_FLAGS) -DNDEBUG $(BENCH_UTF16_INCLUDES) test/cpp/bench_code_page.cpp $(CODE_PAGE_SOURCES) \
	    $(BENCH_UTF16_LIBS) -o build/test/bench_code_page
	build/test/bench_code_page

# The backup reader's speed by operation, table kind, container form, version and depth of a chain
# (test/backup/bench/README.md). The backups are made once, on a throwaway SQL Server, and kept in BENCH_BACKUP_DIR.
# BENCH_ARGS goes to speed_bench.py: --suite depth, --only 'attach', --against old.json, --duckdb (another build first).
# bench-backup-remote reads them over an S3 server behind a delay each way (BENCH_DELAYS: 0, 20, 100 ms); it needs
# httpfs: make backup-oracle-build. Each run writes a JSON of its own there. Neither is run by CI, nor builds: they
# measure the build there is.
.PHONY: bench-backup bench-backup-remote
BENCH_BACKUP_DIR ?= $(HOME)/.cache/mssql-backup-speed
BENCH_DUCKDB ?= build/release/duckdb
BENCH_DELAYS ?= 20
BENCH_ARGS ?=
# --suite scale reads backups of its own (15.5 GB), made when it is first asked for; --suite encrypted those and 31 GB more.
BENCH_SUITE = $(subst =, ,$(BENCH_ARGS))
BENCH_SETS = $(if $(findstring --suite encrypted,$(BENCH_SUITE)),scale encrypted,$(if $(findstring --suite scale,$(BENCH_SUITE)),scale,full))
BENCH_MAKE_SETS = for s in $(BENCH_SETS); do [ -e "$(BENCH_BACKUP_DIR)/$$s" ] || \
	    test/backup/bench/speed.sh "$(BENCH_BACKUP_DIR)" $$([ $$s = full ] || echo $$s) || exit 1; done
bench-backup:
	@$(BENCH_MAKE_SETS)
	python3 -I test/backup/bench/speed_bench.py --root "$(BENCH_BACKUP_DIR)" $(BENCH_ARGS) --duckdb "$(BENCH_DUCKDB)" \
	    --out "$(BENCH_BACKUP_DIR)/local_$$(date +%Y%m%d_%H%M%S).json"

bench-backup-remote:
	@$(BENCH_MAKE_SETS)
	DUCKDB="$(BENCH_DUCKDB)" DELAYS="$(BENCH_DELAYS)" test/backup/bench/speed_remote.sh "$(BENCH_BACKUP_DIR)" $(BENCH_ARGS)

# Spec 085 PR 2e: the MS_XPRESS decoder over every compressed block of the given containers --
# compared with PR 1's decoder (test/cpp/backup/xpress_reference.hpp) block by block, then timed
# (MB/s of output, best of PASSES). DuckDB-free. Manual target, not in CI:
#   make bench-backup-xpress FILES="test/data/backup/full_xpress.bak /tmp/bench/xpress.bak"
BENCH_XPRESS_FILES ?= $(if $(FILES),$(FILES),test/data/backup/full_xpress.bak)
bench-backup-xpress:
	@mkdir -p build/test
	$(CXX) -std=c++17 -O3 -DNDEBUG -I src/include -I test/cpp/backup test/cpp/backup/bench_backup_xpress.cpp \
	    src/backup/backup_xpress.cpp -o build/test/bench_backup_xpress
	build/test/bench_backup_xpress $(BENCH_XPRESS_FILES)

# Spec 091 / 092 D12: one column of a 2048-row chunk, staging to finished vector: today's
# NVARCHAR path (the production codec::string::DecodeChunkFromStaging) against
# code_page::DecodeColumn and DecodeValues + a string_t loop. Manual target, not in CI.
# Links the release libduckdb like bench-materialize (defined below); needs a release build.
bench-code-page-column:
	@mkdir -p build/test
	@if [ -z "$(BENCH_UTF16_VCPKG_TRIPLET)" ] || ! ls build/release/src/libduckdb* >/dev/null 2>&1; then \
		echo "ERROR: no release build found; run 'make release' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(BENCH_MAT_FLAGS) -DNDEBUG $(BENCH_UTF16_INCLUDES) test/cpp/bench_code_page_column.cpp \
	    $(BENCH_MAT_SOURCES) src/codec/staging/column_staging.cpp \
	    $(BENCH_UTF16_LIBS) -L build/release/src -lduckdb -o build/test/bench_code_page_column
	DYLD_LIBRARY_PATH=build/release/src LD_LIBRARY_PATH=build/release/src build/test/bench_code_page_column

# Spec 054 D1: materialization microbenchmark (string decode / fixed decode /
# bcp encode groups). Manual target; NOT part of `make test` or CI.
# Links the RELEASE libduckdb (Vector/DataChunk symbols) + release simdutf,
# compiles the codec sources at -O3 so the timed body matches shipped code.
BENCH_MAT_FLAGS := -std=c++17 -O3 -pthread -Wno-deprecated-declarations -DMSSQL_BENCH_BUILD
BENCH_MAT_SOURCES := $(wildcard src/codec/*.cpp) $(wildcard src/codec/code_page/*.cpp) \
    src/tds/encoding/bcp_row_encoder.cpp \
    src/tds/encoding/utf16.cpp \
    src/tds/encoding/datetime_encoding.cpp \
    src/tds/encoding/decimal_encoding.cpp \
    src/tds/encoding/guid_encoding.cpp

# VARIANT writer microbenchmark (review of #628): EncodeToBcp per value over VARIANT vectors of one type each.
# VARIANT_WRITE_SRC picks the variant_write.cpp it is built against (default the tree's), BENCH_VW_OUT the binary,
# so two versions are compared by test/cpp/bench_variant_write_ab.sh (interleaved, the order alternating). The
# explicit object wins over the archive's copy at link time. Linked against the RELEASE vcpkg libraries (the debug
# simdutf would skew the string types), like bench-materialize; needs an existing release build.
VARIANT_WRITE_SRC ?= src/codec/variant/variant_write.cpp
BENCH_VW_OUT ?= build/test/bench_variant_write
BENCH_VW_VCPKG_LIB := $(BENCH_UTF16_VCPKG_INSTALLED)/$(BENCH_UTF16_VCPKG_TRIPLET)/lib
BENCH_VW_PLATFORM := -Wl,-rpath,$(CURDIR)/build/release/src
ifeq ($(shell uname -s),Darwin)
BENCH_VW_PLATFORM += -framework GSS -framework Security -framework CoreFoundation
endif
# Spec 093 T6: the spatial write's client cost on the bulk wire, geometry against varbinary(max), no server.
bench-spatial-write:
	@mkdir -p build/test
	$(CXX) -std=c++17 -O3 -DNDEBUG -pthread -Wno-deprecated-declarations $(BENCH_UTF16_INCLUDES) \
	    test/cpp/bench_spatial_write.cpp \
	    build/release/extension/mssql/libmssql_extension.a \
	    $(BENCH_VW_VCPKG_LIB)/libssl.a $(BENCH_VW_VCPKG_LIB)/libcrypto.a $(BENCH_VW_VCPKG_LIB)/libsimdutf.a \
	    $(BENCH_VW_VCPKG_LIB)/libzstd.a $(BENCH_VW_VCPKG_LIB)/libdeflate.a \
	    -L build/release/src -lduckdb -ldl $(BENCH_VW_PLATFORM) \
	    -o build/test/bench_spatial_write

bench-variant-write:
	@mkdir -p build/test
	@if [ -z "$(BENCH_UTF16_VCPKG_TRIPLET)" ] || ! ls build/release/src/libduckdb* >/dev/null 2>&1; then \
		echo "ERROR: no release build found; run 'make release' first." >&2; \
		exit 1; \
	fi
	$(CXX) -std=c++17 -O3 -DNDEBUG -pthread -Wno-deprecated-declarations $(BENCH_UTF16_INCLUDES) \
	    test/cpp/bench_variant_write.cpp $(VARIANT_WRITE_SRC) \
	    build/release/extension/mssql/libmssql_extension.a \
	    $(BENCH_VW_VCPKG_LIB)/libssl.a $(BENCH_VW_VCPKG_LIB)/libcrypto.a $(BENCH_VW_VCPKG_LIB)/libsimdutf.a \
	    $(BENCH_VW_VCPKG_LIB)/libzstd.a $(BENCH_VW_VCPKG_LIB)/libdeflate.a \
	    -L build/release/src -lduckdb -ldl $(BENCH_VW_PLATFORM) \
	    -o $(BENCH_VW_OUT)

# Deliberately NOT dependent on `release`: re-running the release configure
# here would drop tpch from a `make bench-build` tree (the two targets share
# build/release). Requires an existing release build (either flavor).
bench-materialize:
	@echo "Building materialization microbenchmark (spec 054)..."
	@mkdir -p build/test
	@if [ -z "$(BENCH_UTF16_VCPKG_TRIPLET)" ] || ! ls build/release/src/libduckdb* >/dev/null 2>&1; then \
		echo "ERROR: no release build found; run 'make release' or 'make bench-build' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(BENCH_MAT_FLAGS) $(BENCH_UTF16_INCLUDES) \
	    test/cpp/bench_materialize.cpp \
	    $(BENCH_MAT_SOURCES) \
	    $(BENCH_UTF16_LIBS) \
	    -L build/release/src -lduckdb \
	    -o build/test/bench_materialize
	@echo ""
	@echo "Running materialization microbenchmark..."
	DYLD_LIBRARY_PATH=build/release/src LD_LIBRARY_PATH=build/release/src build/test/bench_materialize


# Spec 055 D3: column staging structures + arena ownership/watermark tests.
# Pure in-memory — no SQL Server, no conversion. Links libduckdb for idx_t /
# duckdb::vector and the exception types only.
CODEC_STAGING_TEST_FLAGS := -std=c++17 -O1 -pthread -Wno-deprecated-declarations
test-column-staging: release
	@echo "Building codec::staging unit test (spec 055 D3)..."
	@mkdir -p build/test
	$(CXX) $(CODEC_STAGING_TEST_FLAGS) -I src/include -I duckdb/src/include -I duckdb/third_party/fmt/include \
	    test/cpp/codec/test_column_staging.cpp \
	    src/codec/staging/column_staging.cpp \
	    src/codec/staging/column_ops.cpp \
	    src/tds/encoding/type_converter.cpp \
	    src/tds/tds_column_metadata.cpp \
	    -L build/release/src -lduckdb \
	    -o build/test/test_column_staging
	@echo ""
	DYLD_LIBRARY_PATH=build/release/src LD_LIBRARY_PATH=build/release/src build/test/test_column_staging

# Staged-read-path C++ tests (specs 055 / 059).
#
# Both targets go through test/cpp/codec/run_staging_test.sh so the source list
# lives in exactly ONE place, shared with the CI job — a second copy is exactly
# the drift the framing test exists to catch. The vcpkg prefix is passed in
# rather than derived inside the script: make and CI each already know their own
# triplet.
#
# test-row-stager         (spec 059 D1b) — the ROW / NBCROW walks over synthetic
#                         rows, decoded and checked value by value.
# test-row-stager-framing (spec 055 T5)  — the same walks pinned against
#                         RowReader::SkipRow, which is what makes their absence
#                         of per-value bounds checks safe.
#
# ASan hangs at process init on Darwin 25.5, so on a macOS dev box the sanitized
# binary cannot run at all and SANITIZE=0 is passed there. That keeps the
# assertions; CI runs both legs sanitized (its macOS runner is older and fine),
# so the heap-over-read half is covered there.
STAGING_TEST_SANITIZE := $(shell [ "$$(uname)" = "Darwin" ] && echo 0 || echo 1)

test-row-stager: release
	@if [ -z "$(BENCH_UTF16_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(BENCH_UTF16_VCPKG_INSTALLED) has no triplet subdir; run 'make release' first." >&2; \
		exit 1; \
	fi
	SANITIZE=$(STAGING_TEST_SANITIZE) test/cpp/codec/run_staging_test.sh \
	    $(BENCH_UTF16_VCPKG_INSTALLED)/$(BENCH_UTF16_VCPKG_TRIPLET) \
	    test/cpp/codec/test_row_stager.cpp build/release

test-row-stager-framing: release
	@if [ -z "$(BENCH_UTF16_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(BENCH_UTF16_VCPKG_INSTALLED) has no triplet subdir; run 'make release' first." >&2; \
		exit 1; \
	fi
	SANITIZE=$(STAGING_TEST_SANITIZE) test/cpp/codec/run_staging_test.sh \
	    $(BENCH_UTF16_VCPKG_INSTALLED)/$(BENCH_UTF16_VCPKG_TRIPLET) \
	    test/cpp/codec/test_row_stager_framing.cpp build/release

# Spec 045: per-type-family codec unit tests
# Pattern target: `make test-codec-<family>` builds and runs
# test/cpp/codec/test_<family>_codec.cpp linked against src/codec/*.cpp.
# Supported family names: boolean integer float decimal money string binary
# datetime uuid. Plus `make test-literal-format` for the shared dispatcher.
#
# All codec tests need DuckDB headers (LogicalType / Value / Vector) so they
# follow the spec-043 LOGIN7 test pattern (CXX direct compile + vcpkg lib
# linkage). Each test links in ALL codec sources (so cross-family forwards
# like HUGEINT→Decimal in the Integer module resolve) plus the encoding
# helpers (utf16, datetime_encoding, decimal_encoding, guid_encoding).
#
# Files are populated as families migrate (Phase 2+). The targets exist
# from Phase 1 but will print an explanatory error if the test or family
# sources are missing.
CODEC_TEST_VCPKG_INSTALLED := build/debug/vcpkg_installed
CODEC_TEST_VCPKG_TRIPLET := $(shell ls $(CODEC_TEST_VCPKG_INSTALLED) 2>/dev/null | head -n 1)
CODEC_TEST_FLAGS := -std=c++17 -pthread -Wno-deprecated-declarations
CODEC_TEST_INCLUDES := -I src/include -I duckdb/src/include -I duckdb/third_party/fmt/include \
    -I $(CODEC_TEST_VCPKG_INSTALLED)/$(CODEC_TEST_VCPKG_TRIPLET)/include
# Link against built libduckdb.dylib (built by `make debug`) for Value/Vector/hugeint
# symbols. Tests run with DYLD_LIBRARY_PATH set so the loader can find it.
CODEC_TEST_LIBS := -L $(CODEC_TEST_VCPKG_INSTALLED)/$(CODEC_TEST_VCPKG_TRIPLET)/debug/lib -lsimdutf \
    -L build/debug/src -lduckdb
CODEC_TEST_RPATH := DYLD_LIBRARY_PATH=build/debug/src LD_LIBRARY_PATH=build/debug/src
CODEC_TEST_ENCODING_SOURCES := \
    src/tds/encoding/utf16.cpp \
    src/tds/encoding/datetime_encoding.cpp \
    src/tds/encoding/decimal_encoding.cpp \
    src/tds/encoding/guid_encoding.cpp \
    src/tds/encoding/bcp_row_encoder.cpp
# bcp_row_encoder.cpp is required: integer/decimal EncodeToBcp call
# BCPRowEncoder::EncodeDecimal, which is defined there (not in a codec source).
# Without it `make test-codec-integer` / `test-codec-decimal` fail to link.
# CODEC_TEST_FAMILY_SOURCES is appended by Phase 2 (T011) and each family
# migration phase as $(wildcard src/codec/*.cpp) once stub files exist.
CODEC_TEST_FAMILY_SOURCES := $(wildcard src/codec/*.cpp) $(wildcard src/codec/code_page/*.cpp)

test-codec-%: debug
	@echo "Building codec unit test for family: $*"
	@mkdir -p build/test
	@if [ -z "$(CODEC_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(CODEC_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	@if [ ! -f test/cpp/codec/test_$*_codec.cpp ]; then \
		echo "ERROR: test/cpp/codec/test_$*_codec.cpp does not exist yet (Phase 1 scaffolding;" >&2; \
		echo "       the test file is written when the $* family migrates in Phase 3 or later)." >&2; \
		exit 1; \
	fi
	$(CXX) $(CODEC_TEST_FLAGS) $(CODEC_TEST_INCLUDES) \
	    test/cpp/codec/test_$*_codec.cpp \
	    $(CODEC_TEST_FAMILY_SOURCES) \
	    $(CODEC_TEST_ENCODING_SOURCES) \
	    $(CODEC_TEST_LIBS) \
	    -o build/test/test_$*_codec
	@echo ""
	@echo "Running codec unit test for $*..."
	$(CODEC_TEST_RPATH) build/test/test_$*_codec

# TypeConverter VARCHAR-fallback test (issue #89 regression — spec 045 Phase 6 sub-phase 3).
# Exercises the "catalog says VARCHAR but TDS returns non-string" path that views with
# CAST/CONVERT can trigger.
test-type-converter-fallback: debug
	@echo "Building TypeConverter VARCHAR-fallback test..."
	@mkdir -p build/test
	@if [ -z "$(CODEC_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(CODEC_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	$(CXX) $(CODEC_TEST_FLAGS) $(CODEC_TEST_INCLUDES) \
	    test/cpp/codec/test_type_converter_fallback.cpp \
	    src/tds/encoding/type_converter.cpp \
	    $(CODEC_TEST_FAMILY_SOURCES) \
	    $(CODEC_TEST_ENCODING_SOURCES) \
	    $(CODEC_TEST_LIBS) \
	    -o build/test/test_type_converter_fallback
	@echo ""
	@echo "Running TypeConverter VARCHAR-fallback test..."
	$(CODEC_TEST_RPATH) build/test/test_type_converter_fallback

# Shared literal_format dispatcher test (covers LiteralContext divergence cases)
test-literal-format: debug
	@echo "Building shared literal_format test..."
	@mkdir -p build/test
	@if [ -z "$(CODEC_TEST_VCPKG_TRIPLET)" ]; then \
		echo "ERROR: $(CODEC_TEST_VCPKG_INSTALLED) has no triplet subdir; run 'make debug' first." >&2; \
		exit 1; \
	fi
	@if [ ! -f test/cpp/test_literal_format.cpp ]; then \
		echo "ERROR: test/cpp/test_literal_format.cpp does not exist yet (Phase 1 scaffolding;" >&2; \
		echo "       written when US2 lands in Phase 4)." >&2; \
		exit 1; \
	fi
	$(CXX) $(CODEC_TEST_FLAGS) $(CODEC_TEST_INCLUDES) \
	    test/cpp/test_literal_format.cpp \
	    $(CODEC_TEST_FAMILY_SOURCES) \
	    $(CODEC_TEST_ENCODING_SOURCES) \
	    $(CODEC_TEST_LIBS) \
	    -o build/test/test_literal_format
	@echo ""
	@echo "Running shared literal_format test..."
	$(CODEC_TEST_RPATH) build/test/test_literal_format

# Spec 047 — US1 acceptance tests. Two C++ standalone binaries that link
# the debug DuckDB shared library and exercise the extension's catalog +
# pool ownership via real ATTACH / mssql_scan calls.
#
# Each binary auto-skips when MSSQL_TEST_PASS is unset (env-var gate per
# the same pattern as test_multi_connection_transactions.cpp).
#
# Targets:
#   test-multi-instance-pool-isolation  — Scenarios 1/2/3 (SC-001/002/003)
#   test-issue-96-attach-loop           — Scenario 4   (SC-009, closes #96)
#   test-spec047-us1                    — meta target: builds + runs both
SPEC047_TEST_FLAGS := -std=c++17 -pthread -Wno-deprecated-declarations
SPEC047_TEST_INCLUDES := -I duckdb/src/include -I duckdb/third_party/fmt/include
SPEC047_TEST_LIBS := -L build/debug/src -lduckdb

# On Linux, libduckdb.so is ASan/UBSan-instrumented (DuckDB CMake default for
# Debug) but our test binaries are NOT compiled with -fsanitize=* (these
# Makefile rules keep the test build platform-agnostic). glibc loader
# requires libasan come FIRST in the initial library list — otherwise:
#   ==NNN==ASan runtime does not come first in initial library list;
#   you should either link runtime to your application or manually
#   preload it with LD_PRELOAD
# Set LD_PRELOAD only on the run prefix (NOT a make-wide env var — that
# would propagate into any cmake/vcpkg sub-invocation triggered by a
# `make test-…: debug` dependency, and break vcpkg's compiler-detection
# probe). macOS dyld handles ASan-via-linked-lib transparently, so no
# preload needed there.
ifeq ($(shell uname),Linux)
SANITIZER_PRELOAD := LD_PRELOAD=$(shell gcc -print-file-name=libasan.so):$(shell gcc -print-file-name=libubsan.so)
else
SANITIZER_PRELOAD :=
endif
SPEC047_TEST_RPATH := $(SANITIZER_PRELOAD) DYLD_LIBRARY_PATH=build/debug/src LD_LIBRARY_PATH=build/debug/src

# Issue #356: ConnectionProvider::GetConnection under contention — the logical
# regression guard for the pinned-connection race. Links the extension's static
# library so the test calls the provider directly (eight callers released from a
# barrier into one transaction's lazy pin) instead of hoping DuckDB schedules a
# source and a sink at the right moment. PIN_TEST_BUILD=release is the local
# choice on macOS, where a debug (ASan) build deadlocks at process start; CI
# runs it against the debug tree the concurrency job already builds, linked with
# the sanitizer runtime so the instrumented archive resolves.
PIN_TEST_BUILD ?= debug
# What a stress test builds before it links: the tree, unless SKIP_TEST_BUILD is set. CI's concurrency job builds the
# tree once, in a step of its own, and runs each test with it set: a `make debug` per test step re-ran the configure,
# after which ninja relinked the five loadable extensions on Linux every time (measured on main's run 48760295473:
# 2.9 of each step's 3.3 minutes, the test itself seconds), so a runner twice as slow took the job past its two
# hours (#768's run 48661685645). Unset, a test still builds what it needs, as before.
TEST_BUILD_PREREQ = $(if $(SKIP_TEST_BUILD),,$(PIN_TEST_BUILD))
DEBUG_BUILD_PREREQ = $(if $(SKIP_TEST_BUILD),,debug)
# Recursively expanded (`=`, not `:=`) on purpose: the triplet is read off
# build/<type>/vcpkg_installed with `ls`, and that directory exists only after
# the `$(PIN_TEST_BUILD)` prerequisite has built the tree. A `:=` ran the `ls`
# when make parsed this file — on a fresh clone or after `make clean` it came
# back empty, the tree was built, and the link then looked for
# `…/vcpkg_installed//debug/lib/libssl.a`; the next run succeeded, so it
# looked random (#359 review). With `=` the `ls` runs when the recipe expands.
PIN_TEST_VCPKG = build/$(PIN_TEST_BUILD)/vcpkg_installed
# The triplet directory, NOT the `vcpkg` bookkeeping directory vcpkg creates
# beside it: on Linux `vcpkg` sorts before `x64-linux`, so a bare `ls | head`
# picks it and the link fails with "cannot find …/vcpkg/debug/lib/libssl.a".
# (On macOS `arm64-osx` happens to sort first, which is why it worked there.)
PIN_TEST_TRIPLET = $(shell ls $(PIN_TEST_VCPKG) 2>/dev/null | grep -v '^vcpkg$$' | head -n 1)
ifeq ($(PIN_TEST_BUILD),debug)
PIN_TEST_VCPKG_LIB = $(PIN_TEST_VCPKG)/$(PIN_TEST_TRIPLET)/debug/lib
else
PIN_TEST_VCPKG_LIB = $(PIN_TEST_VCPKG)/$(PIN_TEST_TRIPLET)/lib
endif
PIN_TEST_LIBS = build/$(PIN_TEST_BUILD)/extension/mssql/libmssql_extension.a \
    $(PIN_TEST_VCPKG_LIB)/libssl.a $(PIN_TEST_VCPKG_LIB)/libcrypto.a $(PIN_TEST_VCPKG_LIB)/libsimdutf.a $(PIN_TEST_VCPKG_LIB)/libzstd.a $(PIN_TEST_VCPKG_LIB)/libdeflate.a \
    -L build/$(PIN_TEST_BUILD)/src -lduckdb -ldl -pthread
ifeq ($(shell uname -s),Darwin)
PIN_TEST_LIBS += -framework GSS -framework Security -framework CoreFoundation \
    -Wl,-rpath,$(CURDIR)/build/$(PIN_TEST_BUILD)/src
else ifeq ($(PIN_TEST_BUILD),debug)
PIN_TEST_LIBS += -fsanitize=address -fsanitize=undefined
endif
# These binaries link the extension statically beside a libduckdb that already holds it,
# so every external global exists twice by construction (spec 091's code-page tables, once
# the read path uses them), and ASan aborts on the first with odr-violation. The loadable
# extension is not built this way. Appended, because CI sets ASAN_OPTIONS for the job.
PIN_TEST_RPATH := DYLD_LIBRARY_PATH=build/$(PIN_TEST_BUILD)/src LD_LIBRARY_PATH=build/$(PIN_TEST_BUILD)/src \
    ASAN_OPTIONS="$$ASAN_OPTIONS:detect_odr_violation=0"

test-transaction-pin: $(TEST_BUILD_PREREQ)
	@echo "Building issue #356 transaction-pin contention test..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) -I src/include $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_transaction_pin.cpp \
	    $(PIN_TEST_LIBS) \
	    -o build/test/test_transaction_pin
	@echo ""
	@echo "Running issue #356 transaction-pin contention test..."
	$(PIN_TEST_RPATH) build/test/test_transaction_pin

# Spec 080 PR 3b: a pushed DML's vehicle (mssql_dml) is consumed as the native
# DML it replaces -- submitted, dropped, completed (DuckDB #26880 left every
# result to its consumer) -- and issue #451's rollback of a dropped write. Built
# like the transaction-pin test (the extension linked statically);
# sqllogictest cannot submit without reading.
test-dml-vehicle: $(TEST_BUILD_PREREQ)
	@echo "Building the mssql_dml vehicle test (spec 080)..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) -I src/include $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_dml_vehicle.cpp \
	    $(PIN_TEST_LIBS) \
	    -o build/test/test_dml_vehicle
	@echo ""
	@echo "Running the mssql_dml vehicle test..."
	$(PIN_TEST_RPATH) build/test/test_dml_vehicle

# Spec 087 D11-D13: a backup read through a key its secret's storage computes (duckdb-ext-common's
# secret_compute): a test provider registered for a test storage (testsvc). No SQL Server. Built like the
# vehicle test.
test-backup-computed-key: $(TEST_BUILD_PREREQ)
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) -I src/include -I duckdb-ext-common/contracts $(SPEC047_TEST_INCLUDES) \
	    test/cpp/backup/test_backup_computed_key.cpp \
	    $(PIN_TEST_LIBS) \
	    -o build/test/test_backup_computed_key
	$(PIN_TEST_RPATH) build/test/test_backup_computed_key

# Issue #456: a pushed DML whose connection dies mid-statement fails within
# seconds instead of spinning. The catalog is attached through a loopback TCP
# proxy the test cuts while the server waits -- TLS and plain TCP. Built like the
# vehicle test.
test-dead-connection: $(TEST_BUILD_PREREQ)
	@echo "Building the dead-connection test (issue #456)..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) -I src/include $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_dead_connection.cpp \
	    $(PIN_TEST_LIBS) \
	    -o build/test/test_dead_connection
	@echo ""
	@echo "Running the dead-connection test..."
	$(PIN_TEST_RPATH) build/test/test_dead_connection

# Review of #539: a metadata load retrying on another session's lock (1222) at
# mssql_metadata_timeout = 0 ends when the statement is interrupted. Built like the
# dead-connection test; needs SQL Server.
test-metadata-interrupt: $(TEST_BUILD_PREREQ)
	@echo "Building the metadata interrupt test (review of #539)..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) -I src/include $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_metadata_interrupt.cpp \
	    $(PIN_TEST_LIBS) \
	    -o build/test/test_metadata_interrupt
	@echo ""
	@echo "Running the metadata interrupt test..."
	$(PIN_TEST_RPATH) build/test/test_metadata_interrupt

# Issue #369: the rowid files that create their own tables, run through the
# sqllogictest driver of the DEBUG tree — the one build in which the scan's
# typed copy of a projected key column into the rowid slot asserts
# (MSSQL_VARCHAR(n) against VARCHAR); a release build copies the same bytes
# and says nothing. Issue #415 joins them for the same class of assertion: a
# scan's or an INSERT's types against the cached entry's after a SET. Explicit files, not the directory: the concurrency job's
# TestDB is created empty, and the other rowid files read init.sql's tables.
# MSSQL_TESTDB_DSN is the exported one above, as for every other target.
ROWID_DEBUG_TESTS := test/sql/rowid/rowid_native_types.test test/sql/rowid/rowid_unique_index.test \
    test/sql/rowid/rowid_key_types.test test/sql/catalog/bulk_load_keys.test \
    test/sql/catalog/native_types_setting_change.test

test-rowid-debug: $(DEBUG_BUILD_PREREQ)
	@echo "Running the self-contained rowid tests against the debug build (issue #369)..."
	@for t in $(ROWID_DEBUG_TESTS); do \
	    echo "  $$t"; \
	    build/debug/test/unittest "$$t" || exit 1; \
	done

test-multi-instance-pool-isolation: debug
	@echo "Building spec 047 multi-instance pool isolation test (T023)..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_multi_instance_pool_isolation.cpp \
	    $(SPEC047_TEST_LIBS) \
	    -o build/test/test_multi_instance_pool_isolation
	@echo ""
	@echo "Running spec 047 multi-instance pool isolation test..."
	$(SPEC047_TEST_RPATH) build/test/test_multi_instance_pool_isolation

test-issue-96-attach-loop: debug
	@echo "Building spec 047 issue #96 ATTACH-loop regression test (T024)..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_issue_96_attach_loop.cpp \
	    $(SPEC047_TEST_LIBS) \
	    -o build/test/test_issue_96_attach_loop
	@echo ""
	@echo "Running spec 047 issue #96 ATTACH-loop regression test..."
	$(SPEC047_TEST_RPATH) build/test/test_issue_96_attach_loop

test-spec047-us1: test-multi-instance-pool-isolation test-issue-96-attach-loop
	@echo ""
	@echo "All spec 047 US1 acceptance tests PASSED (SC-001, SC-002, SC-003, SC-009)"

test-result-stream-registry-isolation: debug
	@echo "Building spec 047 result-stream registry isolation test (T040)..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_result_stream_registry_isolation.cpp \
	    $(SPEC047_TEST_LIBS) \
	    -o build/test/test_result_stream_registry_isolation
	@echo ""
	@echo "Running spec 047 result-stream registry isolation test..."
	$(SPEC047_TEST_RPATH) build/test/test_result_stream_registry_isolation

test-spec047-us3: test-result-stream-registry-isolation
	@echo ""
	@echo "Spec 047 US3 acceptance test PASSED (SC-006)"

# Concurrent reads stress test (dbt threads>=2 scenario reproduction).
# Mixed mssql_scan + catalog-bound SELECT across N threads sharing a single
# ATTACH; also scenario with N concurrent ATTACHes (different aliases).
test-concurrent-reads: $(DEBUG_BUILD_PREREQ)
	@echo "Building concurrent-reads stress test..."
	@mkdir -p build/test
	$(CXX) $(SPEC047_TEST_FLAGS) $(SPEC047_TEST_INCLUDES) \
	    test/cpp/test_concurrent_reads.cpp \
	    $(SPEC047_TEST_LIBS) \
	    -o build/test/test_concurrent_reads
	@echo ""
	@echo "Running concurrent-reads stress test..."
	$(SPEC047_TEST_RPATH) build/test/test_concurrent_reads

# Joern static analysis (see joern/README.md).
#
# Joern builds a Code Property Graph with Eclipse CDT and compiles nothing, so
# these targets need neither a build nor vcpkg -- only `brew install joern`.
# They are the structural complement to fuzz/: the fuzzers prove one input
# crashes one parser, the query suite finds the places that look like it.
#
# Deliberately NOT wired into CI: a 1.6 GB tool producing hints does not belong
# in a per-PR gate (ClusterFuzzLite already runs there). The workflow is to keep
# a report from a known-good tree and diff a new one against it.
#
# JOERN_SCOPE=tds (default) is the untrusted-input surface; JOERN_SCOPE=all is
# every file under src/ (needed for the credential-to-log query q6).
JOERN_SCOPE ?= tds

joern-cpg:
	$(PROJ_DIR)joern/build.sh $(JOERN_SCOPE)

joern-scan:
	$(PROJ_DIR)joern/scan.sh $(JOERN_SCOPE) $(JOERN_QUERY)

joern-shell:
	$(PROJ_DIR)joern/shell.sh $(JOERN_SCOPE)

# The harnesses that link libduckdb, in REPLAY mode, over their stored corpora: the BCP/PLP write path (bcp_encode), the
# staged read path (row_stager) and INSERT ... RETURNING's (returning_parser). Seconds, and no fuzzing engine needed --
# which is what makes them runnable here at all (Apple's toolchain ships no libFuzzer runtime) and on any CI box that
# has already built DuckDB.
#
# Their oracles beyond the sanitizers are in fuzz/README.md. This is a REGRESSION run over what a campaign already
# found; discovery is the workflow "Fuzz row_stager (manual)". Needs a built libduckdb, so it depends on `release`.
#
# FUZZ_REPLAY_SANITIZE=0 drops ASan/UBSan, for a host whose ASan cannot start a
# process at all (the same escape hatch STAGING_TEST_SANITIZE carries above).
FUZZ_REPLAY_SANITIZE ?= 1
FUZZ_DUCKDB_LIB := build/release/src

FUZZ_DUCKDB_TARGETS := bcp_encode row_stager returning_parser

fuzz-encode-replay: release
	REPLAY=1 SANITIZE=$(FUZZ_REPLAY_SANITIZE) \
	    MSSQL_DUCKDB_INC=duckdb/src/include \
	    MSSQL_DUCKDB_LIB=$(FUZZ_DUCKDB_LIB) \
	    TARGETS="$(FUZZ_DUCKDB_TARGETS)" $(PROJ_DIR)fuzz/build.sh
	@for t in $(FUZZ_DUCKDB_TARGETS); do \
	    dirs=$(PROJ_DIR)fuzz/corpus/$$t; \
	    [ $$t = row_stager ] && dirs="$$dirs $(PROJ_DIR)fuzz/corpus/tds_tokens"; \
	    echo "Replaying fuzz_$$t..."; \
	    DYLD_LIBRARY_PATH=$(FUZZ_DUCKDB_LIB) LD_LIBRARY_PATH=$(FUZZ_DUCKDB_LIB) \
	        $(PROJ_DIR)fuzz/out/fuzz_$$t $$dirs || exit 1; \
	done
# The backup reader's harnesses (spec 085 task 10) replayed over their stored corpora: DuckDB-free,
# so no release build is needed. Discovery is fuzz/run.sh's; this is the regression run, and the
# Linux leak-check lane replays the same corpora under ASan + LSan. The corpora are synthetic
# (fuzz/gen_backup_seeds.cc): no backup of a server whose data is not ours (spec 085 T4).
# OpenSSL for the backup harnesses (spec 087): a release build's vcpkg install when there is one, else
# fuzz/build.sh asks pkg-config.
FUZZ_OPENSSL_PREFIX ?= $(patsubst %/lib/libcrypto.a,%,$(firstword $(wildcard $(PROJ_DIR)build/release/vcpkg_installed/*/lib/libcrypto.a)))
fuzz-backup-replay:
	REPLAY=1 SANITIZE=$(FUZZ_REPLAY_SANITIZE) OPENSSL_PREFIX="$(FUZZ_OPENSSL_PREFIX)" TARGETS="backup_mtf backup_container backup_xpress backup_deflate backup_page backup_catalog backup_record backup_lob backup_cd backup_log backup_recovery backup_page_ci backup_versions backup_pvk backup_keyblob backup_enc_chain backup_cs_segment backup_cs_dictionary backup_cs_vld backup_cs_container backup_in_memory variant_envelope vector hierarchyid ssclrt ssclrt_write json_binary binxml" \
	    $(PROJ_DIR)fuzz/build.sh
	@for t in backup_mtf backup_container backup_xpress backup_deflate backup_page backup_catalog backup_record backup_lob backup_cd backup_log backup_recovery backup_page_ci backup_versions backup_pvk backup_keyblob backup_enc_chain backup_cs_segment backup_cs_dictionary backup_cs_vld backup_cs_container backup_in_memory variant_envelope vector hierarchyid ssclrt ssclrt_write json_binary binxml; do \
	    $(PROJ_DIR)fuzz/out/fuzz_$$t $(PROJ_DIR)fuzz/corpus/$$t || exit 1; \
	done
# Spec 097 task 3: the backup SQL tests with strict_layout the default (the chain walked), as CI runs them beside
# the default run (resync). Selected by name through scripts/ci/run_sql_suite.sh, as the integration lane selects its
# suite: the runner's names are compiled in with the build's prefix, so a path glob matched nothing in CI and the step
# passed having run no test (issue #212; review of #694). Every file of test/sql/backup must be registered and run.
# The lane differs from the default run by one environment variable only: it is checked to take effect first (review
# of #699), or a renamed variable would make the lane a second default run, green.
test-backup-strict-layout:
	@test "$$(MSSQL_TEST_BACKUP_STRICT_LAYOUT=1 build/release/duckdb -unsigned -csv -noheader \
		-c "SELECT current_setting('mssql_backup_strict_layout')")" = "true" || \
		{ echo "MSSQL_TEST_BACKUP_STRICT_LAYOUT=1 did not make mssql_backup_strict_layout's default true" >&2; exit 1; }
	MSSQL_TEST_BACKUP_STRICT_LAYOUT=1 scripts/ci/run_sql_suite.sh build/release/test/unittest test/sql/backup \
		$(words $(wildcard test/sql/backup/*.test)) "Backup SQL tests under strict_layout"

# Spec 097 task 4 part 2: the backup SQL tests through the scan's read-ahead (ScanReadAhead), which runs for a remote
# file only: MSSQL_TEST_BACKUP_READ_AHEAD=1 counts a local file too. As the strict lane, the variable is checked to take
# effect first -- a scan under it schedules read-ahead jobs (DuckDB's AsyncTaskSchedule log, READ_AHEAD) -- or a
# renamed variable would make the lane a second default run, green. So are the pages the change functions and a table's
# recovery read ahead (spec 090 C3, review of #884): each logs the first window it
# fetched extents in, the recovery by page its first bucket's.
READ_AHEAD_SAID = build/release/duckdb -unsigned -csv -noheader -c "SET threads = 4; SET logging_storage = 'memory'; \
	CALL enable_logging(level := 'debug'); $(1); \
	SELECT count(*) FILTER (message LIKE '$(2)') > 0 $(if $(3),AND count(*) FILTER (message LIKE '$(3)') > 0) \
	FROM duckdb_logs WHERE type <> 'QueryLog';" | tail -1
READ_AHEAD_CHANGES = SELECT count(*) FROM mssql_backup_table_changes('test/data/backup/chain/chain_c*.[bt][ar][kn]', \
	'dbo', 'h_rebuild', start_version := 1, end_version := 16, recovery := true)
READ_AHEAD_REDO = SELECT count(*) FROM mssql_backup_scan('test/data/backup/chain/chain_c*.[bt][ar][kn]', 'dbo', 'lob_t', \
	version := 3, recovery := true)
test-backup-read-ahead:
	@test "$$(MSSQL_TEST_BACKUP_READ_AHEAD=1 build/release/duckdb -unsigned -csv -noheader -c "SET threads = 4; \
		SET logging_storage = 'memory'; CALL enable_logging(level := 'debug'); \
		SELECT count(*) FROM mssql_backup_scan('test/data/backup/full_xpress.bak', 'dbo', 'events'); \
		SELECT count(*) > 0 FROM duckdb_logs WHERE type = 'AsyncTaskSchedule' AND message LIKE '%READ_AHEAD%';" \
		| tail -1)" = "true" || \
		{ echo "MSSQL_TEST_BACKUP_READ_AHEAD=1 did not make a scan of a local file read ahead" >&2; exit 1; }
	@test "$$(MSSQL_TEST_BACKUP_READ_AHEAD=1 $(call READ_AHEAD_SAID,$(READ_AHEAD_CHANGES),%: pages read ahead%))" = "true" || \
		{ echo "MSSQL_TEST_BACKUP_READ_AHEAD=1 did not make mssql_backup_table_changes read pages ahead" >&2; exit 1; }
	@test "$$(MSSQL_TEST_BACKUP_READ_AHEAD=1 $(call READ_AHEAD_SAID,$(READ_AHEAD_REDO),%its pages read ahead%))" = "true" || \
		{ echo "MSSQL_TEST_BACKUP_READ_AHEAD=1 did not make a table's recovery read its pages ahead" >&2; exit 1; }
	@test "$$(MSSQL_TEST_BACKUP_BY_PAGE=1 MSSQL_TEST_BACKUP_READ_AHEAD=1 \
		$(call READ_AHEAD_SAID,$(READ_AHEAD_REDO),%its pages read ahead%,%recovered by page%))" = "true" || \
		{ echo "a table's recovery by page did not read its pages ahead" >&2; exit 1; }
	MSSQL_TEST_BACKUP_READ_AHEAD=1 scripts/ci/run_sql_suite.sh build/release/test/unittest test/sql/backup \
		$(words $(wildcard test/sql/backup/*.test)) "Backup SQL tests through the read-ahead"

# Spec 090 D11 step 1.5b: the backup SQL tests with every table's recovery by page (MSSQL_TEST_BACKUP_BY_PAGE=1), the
# path a table takes only when its changed pages' states pass an eighth of memory_limit -- the committed samples'
# tables never do. As the lanes above, the variable is checked to take effect first (a recovered scan logs that its
# table was recovered by page), or a renamed variable would make the lane a second default run, green.
test-backup-by-page:
	@test "$$(MSSQL_TEST_BACKUP_BY_PAGE=1 build/release/duckdb -unsigned -csv -noheader -c "SET logging_storage = 'memory'; \
		CALL enable_logging(level := 'debug'); \
		SELECT count(*) FROM mssql_backup_scan('test/data/backup/tail_window/tail_window_full.bak', 'dbo', 'stale_update', \
			recovery := true); \
		SELECT count(*) > 0 FROM duckdb_logs WHERE message LIKE '%recovered by page%';" | tail -1)" = "true" || \
		{ echo "MSSQL_TEST_BACKUP_BY_PAGE=1 did not recover a table by page" >&2; exit 1; }
	MSSQL_TEST_BACKUP_BY_PAGE=1 scripts/ci/run_sql_suite.sh build/release/test/unittest test/sql/backup \
		$(words $(wildcard test/sql/backup/*.test)) "Backup SQL tests with every table recovered by page"

# Spec 090 PR 4c: the backup SQL tests with every CD record the scan reads written back -- put in ROW form against its
# page's compression information, encoded back by the PAGE encoder recovery renders pages with -- and compared with the
# server's bytes (MSSQL_TEST_BACKUP_CD_ROUNDTRIP=1). The committed fixtures' ROW and PAGE tables; the oracle lane does the
# same on every version's. Checked to take effect first, as the lanes above (the scan logs the switch at its init).
test-backup-cd-roundtrip:
	@test "$$(MSSQL_TEST_BACKUP_CD_ROUNDTRIP=1 build/release/duckdb -unsigned -csv -noheader -c "SET logging_storage = 'memory'; \
		CALL enable_logging(level := 'debug'); \
		SELECT count(*) FROM mssql_backup_scan('test/data/backup/xml/xml_full.bak', 'dbo', 'x_page'); \
		SELECT count(*) > 0 FROM duckdb_logs WHERE message LIKE '%MSSQL_TEST_BACKUP_CD_ROUNDTRIP%';" | tail -1)" = "true" || \
		{ echo "MSSQL_TEST_BACKUP_CD_ROUNDTRIP=1 did not reach the scan" >&2; exit 1; }
	MSSQL_TEST_BACKUP_CD_ROUNDTRIP=1 scripts/ci/run_sql_suite.sh build/release/test/unittest test/sql/backup \
		$(words $(wildcard test/sql/backup/*.test)) "Backup SQL tests with every CD record written back"

# Spec 089 task 7: what the applier assumes of DuckLake (test/sql/ducklake), at the DuckLake the duckdb submodule pins.
# Needs a build with DuckLake linked in (`make MSSQL_TEST_DUCKLAKE=1`, ci.yml's build job), and the extensions the files
# require beside it, checked first: without one, every file's `require` would skip it, and the run would count its
# files as passed. Selected by name and counted through scripts/ci/run_sql_suite.sh, as the lanes above.
test-ducklake:
	@test "$$(build/release/duckdb -csv -noheader -c "SELECT count(*) FROM duckdb_extensions() \
		WHERE extension_name IN ('ducklake', 'mssql', 'parquet', 'icu', 'json') \
		AND install_mode = 'STATICALLY_LINKED';" | tail -1)" = "5" || \
		{ echo "build/release lacks DuckLake (build with MSSQL_TEST_DUCKLAKE=1), or one of mssql, parquet, icu, json" >&2; exit 1; }
	scripts/ci/run_sql_suite.sh build/release/test/unittest test/sql/ducklake \
		$(words $(wildcard test/sql/ducklake/*.test)) "DuckLake SQL tests"

# Spec 089 task 13: mssql_backup_apply killed (SIGKILL) and run again, 24 times over the committed chain, the lake
# compared with one applied undisturbed (test/backup/apply_kill.py). The build test-ducklake needs; about half a minute.
.PHONY: test-ducklake-kill
test-ducklake-kill:
	python3 -I test/backup/apply_kill.py --duckdb build/release/duckdb --source 'test/data/backup/chain/chain_c*.[bt][ar][kn]' \
		--late 'test/data/backup/chain_fulls/cf_*.[bt][ar][kn]' --late-names cf_full1.bak,cf_log1.trn,cf_log2.trn

# Spec 085 acceptance 2 over the committed samples: mssql_backup_info against the golden RESTORE
# HEADERONLY / LABELONLY / FILELISTONLY beside them, field by field (test/backup/compare_info.py).
# Any release build; ci.yml's build job runs it on every pull request, and the oracle lane runs the
# same script over each version's backups in R2. The samples are SQL Server 2025's (major 17).
test-backup-golden:
	@if [ ! -x build/release/duckdb ]; then echo "test-backup-golden: run 'make' first." >&2; exit 1; fi
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --expect-major 17 $(PROJ_DIR)test/data/backup
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/switch_in
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 60 $(PROJ_DIR)test/data/backup/columnstore
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/lob_changes
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/open_tail
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/history_break
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/lake_identity
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/bulk_logged
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/boot_change
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/added_files
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/added_reused
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/added_mem
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/grown_file
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/chain_fulls
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/chain_shapes
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/chain_damaged
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/versioned_chain
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/iam_moves
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 300 $(PROJ_DIR)test/data/backup/in_memory
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/in_memory_alter
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 60 $(PROJ_DIR)test/data/backup/in_memory_cci
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 600 $(PROJ_DIR)test/data/backup/in_memory_chain
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/init_over
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 250 $(PROJ_DIR)test/data/backup/diff_base
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/adr
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 60 $(PROJ_DIR)test/data/backup/adr_versions
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/adr_on
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/adr_moved_twice
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/adr_columnstore
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/adr_columnstore_log
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/adr_forget
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/adr_counts
	python3 -I $(PROJ_DIR)test/backup/compare_catalog.py --duckdb build/release/duckdb --min-fields 1000 $(PROJ_DIR)test/data/backup/adr
	python3 -I $(PROJ_DIR)test/backup/compare_catalog.py --duckdb build/release/duckdb --min-fields 1000 $(PROJ_DIR)test/data/backup/adr_columnstore
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/always_encrypted
	python3 -I $(PROJ_DIR)test/backup/compare_catalog.py --duckdb build/release/duckdb --min-fields 1500 $(PROJ_DIR)test/data/backup/always_encrypted
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/torn_page
	python3 -I $(PROJ_DIR)test/backup/compare_catalog.py --duckdb build/release/duckdb --min-fields 600 $(PROJ_DIR)test/data/backup/torn_page
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 500 $(PROJ_DIR)test/data/backup/partial
	python3 -I $(PROJ_DIR)test/backup/compare_catalog.py --duckdb build/release/duckdb --min-fields 500 $(PROJ_DIR)test/data/backup/partial
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 300 $(PROJ_DIR)test/data/backup/partial_parts
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 200 $(PROJ_DIR)test/data/backup/partial_fork
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 300 $(PROJ_DIR)test/data/backup/file_diff
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 300 $(PROJ_DIR)test/data/backup/file_logs
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 60 $(PROJ_DIR)test/data/backup/clr
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 60 $(PROJ_DIR)test/data/backup/clr_types
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 60 $(PROJ_DIR)test/data/backup/tail_window
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 60 $(PROJ_DIR)test/data/backup/ddl_window
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 60 $(PROJ_DIR)test/data/backup/undo_window
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/variant
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/sparse
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/datetime2
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/vector
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 --keys $(PROJ_DIR)test/data/backup/encryption
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 --keys $(PROJ_DIR)test/data/backup/qat
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 --keys $(PROJ_DIR)test/data/backup/encryption/blocksize
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/json
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/xml
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/filestream
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/blocksize
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 --keys $(PROJ_DIR)test/data/backup/blocksize_512
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/chain
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/sets
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 40 $(PROJ_DIR)test/data/backup/keys
	python3 -I $(PROJ_DIR)test/backup/compare_catalog.py --duckdb build/release/duckdb --min-fields 1000 $(PROJ_DIR)test/data/backup/keys
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/moves
	python3 -I $(PROJ_DIR)test/backup/compare_catalog.py --duckdb build/release/duckdb --min-fields 1000 $(PROJ_DIR)test/data/backup/moves
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 $(PROJ_DIR)test/data/backup/stripe_tail
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 --keys $(PROJ_DIR)test/data/backup/stripe_log
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 100 --keys $(PROJ_DIR)test/data/backup/tde_tail
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 200 --keys $(PROJ_DIR)test/data/backup/in_memory_tde
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 25 --keys $(PROJ_DIR)test/data/backup/torn_page_tde
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 50 --keys $(PROJ_DIR)test/data/backup/tde_regenerate
	python3 -I $(PROJ_DIR)test/backup/compare_info.py --duckdb build/release/duckdb --min-fields 200 --keys $(PROJ_DIR)test/data/backup/tde_2017
# Spec 085 PR 2a: the release build the backup oracle lane tests with -- httpfs linked in
# statically (test/backup/httpfs_extension_config.cmake, at the duckdb pin's own httpfs commit), so
# the lane reads its backups from R2 through s3://. Like bench-build, a later plain `make`
# reconfigures without it. DuckLake too (MSSQL_TEST_DUCKLAKE), for compare_apply.py (spec 089 task 13).
# httpfs's curl and DuckLake's roaring come from vcpkg, their manifests merged with ours
# (scripts/ci/merged_vcpkg_manifest.sh), so nothing in it links the system's libcurl or OpenSSL.
backup-oracle-build:
	$(PROJ_DIR)scripts/ci/merged_vcpkg_manifest.sh $(PROJ_DIR)build/backup-oracle-vcpkg \
	    '$(PROJ_DIR)test/backup/httpfs_extension_config.cmake;$(PROJ_DIR)extension_config.cmake' -DMSSQL_TEST_DUCKLAKE=ON
	EXTRA_EXTENSION_CONFIGS='$(PROJ_DIR)test/backup/httpfs_extension_config.cmake' $(MAKE) release \
	    EXT_FLAGS='-DCMAKE_TOOLCHAIN_FILE="$(VCPKG_TOOLCHAIN)" -DVCPKG_MANIFEST_DIR="$(PROJ_DIR)build/backup-oracle-vcpkg" -DMSSQL_TEST_DUCKLAKE=ON'
# LeakSanitizer over the DuckDB-free fuzz harnesses' stored corpora
# (scripts/ci/leak_check.sh). LSan ships inside ASan and is ON BY DEFAULT on
# Linux; the one lane that would run it passes detect_leaks=0, because libduckdb
# is uninstrumented and its static initialisers hold allocations for process
# lifetime. Five of the seven harnesses link NO libduckdb, so there LSan is
# clean by construction and needs no suppression file.
#
# A corpus REPLAY checks cumulatively at exit, which is a different question
# from libFuzzer's per-input leak check.
#
# Linux only -- Apple's toolchain ships no LSan (measured: "detect_leaks is not
# supported on this platform"), so this SKIPS on macOS rather than passing
# vacuously. The script prints the container command to run it there.
#
# Note the corpus it replays is whatever is on disk: the repo tracks a handful
# of seeds per harness, while a machine that has run a campaign may hold
# hundreds. The script prints the per-harness input count so a local run and a
# CI run are never confused for the same coverage.
leak-check:
	$(PROJ_DIR)scripts/ci/leak_check.sh

# The credential-in-log gate (scripts/ci/check_credential_logging.py): no
# credential VALUE may reach a log line, an exception message or a format call.
# The structural form of Joern's q6, as a gate that needs no Joern and no CPG --
# because credential disclosure is a regression class (issue #492), not a
# discovery class. Self-tests the detector first, since a silently-broken gate
# is worse than none.
#
# Scope, stated plainly: logs, exceptions and format calls. NOT a function's
# return value, which is what #492 itself was -- mssql_azure_auth_test returned
# a string holding the token's last three characters. Catching that class in a
# grep gate would flag every getter, so it stays a review question.
check-credential-logging:
	$(PROJ_DIR)scripts/ci/check_credential_logging.py --self-test
	$(PROJ_DIR)scripts/ci/check_credential_logging.py --root src

# Show help
help:
	@echo "DuckDB MSSQL Extension Build System"
	@echo ""
	@echo "Standard CI targets (from extension-ci-tools):"
	@echo "  make release              - Build release version"
	@echo "  make debug                - Build debug version"
	@echo "  make test                 - Run unit tests"
	@echo "  make set_duckdb_version   - Set DuckDB version (use DUCKDB_GIT_VERSION=v1.x.x)"
	@echo ""
	@echo "Custom targets:"
	@echo "  make vcpkg-setup          - Bootstrap vcpkg (required for TLS support)"
	@echo "  make integration-test     - Run integration tests (requires SQL Server)"
	@echo "  make azure-test           - Run Azure/Fabric tests (build first; needs cloud creds + azure ext)"
	@echo "  make counters-test        - Run the SQL suite with MSSQL_COUNTERS=1 (exercises the counter path)"
	@echo "  make joern-cpg            - Build a Joern CPG of the TDS parsing surface (JOERN_SCOPE=all for src/)"
	@echo "  make joern-scan           - Run the Joern query suite (JOERN_QUERY=q3 for one query)"
	@echo "  make joern-shell          - Open the Joern REPL on the CPG"
	@echo "  make fuzz-encode-replay   - Replay the corpora of the fuzz harnesses that link DuckDB (fuzz/README.md)"
	@echo "  make fuzz-backup-replay   - Replay the backup reader's corpora (mtf, container, xpress, page, catalog)"
	@echo "  make test-backup-golden   - mssql_backup_info against the samples' golden RESTORE output"
	@echo "  make bench-backup         - Speed of the backup reader (bench-backup-remote: over S3 behind a delay)"
	@echo "  make backup-oracle-build  - Release build with httpfs and DuckLake linked in, for the backup oracle lane"
	@echo "  make leak-check           - LeakSanitizer over the DuckDB-free fuzz corpora (Linux only)"
	@echo "  make check-credential-logging - Gate: no credential value reaches a log, exception or format call"
	@echo "  make test-all             - Run all tests"
	@echo "  make test-debug           - Run tests with debug build"
	@echo "  make test-simple-query    - Run C++ simple query test"
	@echo "  make docker-up            - Start SQL Server test container"
	@echo "  make docker-down          - Stop SQL Server test container"
	@echo "  make docker-status        - Check SQL Server container status"
	@echo "  make help                 - Show this help"
	@echo ""
	@echo "Examples:"
	@echo "  make vcpkg-setup && make release"
	@echo "  DUCKDB_GIT_VERSION=v1.4.3 make set_duckdb_version"
	@echo "  make docker-up && make integration-test"
	@echo ""
	@echo "Extension will be built at:"
	@echo "  build/release/extension/mssql/mssql.duckdb_extension"
