# MSSQL Extension Testing Guide

This guide provides comprehensive instructions for testing the DuckDB MSSQL Extension.

## Table of Contents

1. [Prerequisites](#prerequisites)
2. [Test Environment Setup](#test-environment-setup)
3. [Running Tests](#running-tests)
4. [Test Structure](#test-structure)
5. [Writing New Tests](#writing-new-tests)
6. [Test Data Reference](#test-data-reference)
7. [Troubleshooting](#troubleshooting)
8. [Kerberos Tests (spec 042)](#kerberos-tests-spec-042)
9. [Version × Charset Matrix (local only)](#version--charset-matrix-local-only)
10. [CI/CD Integration](#cicd-integration)

---

## Prerequisites

### Required Software

- **Docker** and **Docker Compose** v2.24 or newer - For running SQL Server test container (the compose file marks `.env` optional with the long `env_file` form, which older Compose cannot parse)
- **CMake** (3.21+) - Build system
- **Ninja** - Build tool (recommended)
- **C++17 compiler** - GCC 9+, Clang 10+, or MSVC 2019+
- **vcpkg** - Automatically bootstrapped by the build system

### System Requirements

- 4GB+ RAM (SQL Server container requires ~2GB)
- 10GB+ disk space (for SQL Server image and build artifacts)

---

## Test Environment Setup

### 1. Start SQL Server Container

```bash
# Start SQL Server and initialize test database
make docker-up
```

This command:
- Pulls the SQL Server 2022 Docker image (if not present)
- Starts SQL Server on `localhost:1433`
- Waits for SQL Server to be healthy, and fails if it turns unhealthy or is not healthy within 120 s
- Runs `docker/init/init.sql` to create test database and data

No `.env` is needed: every variable has a default (`localhost:1433`, user `sa`,
password `TestPassword1`). To change one, copy the template and edit it; `make`
reads it and passes the values on to Docker Compose:

```bash
cp .env.example .env
```

The usual reason is the port. If another SQL Server on the machine already
publishes 1433, the tests connect to that one instead and fail with
`Login failed for user 'sa'`, which looks like a regression but is not. Set
`MSSQL_TEST_PORT` in `.env` to a free port.

### 2. Verify Container Status

```bash
make docker-status
```

Expected output:
```
SQL Server container status:
NAME        STATUS
mssql-dev   healthy

Testing connection...
Connection OK
```

### 3. Stop SQL Server Container

```bash
make docker-down
```

---

## Running Tests

### Quick Reference

| Command | Description |
|---------|-------------|
| `make test` | Run unit tests (no SQL Server required) |
| `make integration-test` | Run integration tests (requires SQL Server) |
| `make test-all` | Run all tests |

### Unit Tests

Unit tests do not require SQL Server and test isolated components:

```bash
make test
```

### Integration Tests

Integration tests require a running SQL Server instance:

```bash
# Ensure SQL Server is running
make docker-up

# Run integration tests
make integration-test
```

This runs two test suites:
1. `[integration]` - Tests in `test/sql/integration/` folder
2. `[sql]` - Tests with `# group: [sql]` tag (includes catalog tests)

### The strict lane (`Encrypt=Strict`, TDS 8.0)

CI's `integration-test-strict` job runs the SQL suite a second time with every connection strict (spec 098),
against a SQL Server 2025 with **Force Strict Encryption** on. That server closes every TDS 7.x connection
at its PRELOGIN, so a file that passes there has connected strict; nothing in a test checks it.

To run it locally, with docker or with Apple's `container` (the same subcommands; every line below goes
through the one variable, which `strict_server.sh` reads too):

```bash
export CONTAINER_CLI=docker      # or: export CONTAINER_CLI=container   (add --platform linux/amd64 to `run` on Apple silicon)
"$CONTAINER_CLI" run -d --name strict -e ACCEPT_EULA=Y -e MSSQL_SA_PASSWORD=TestPassword1 -p 14433:1433 \
    mcr.microsoft.com/mssql/server:2025-latest
# wait for the server to take a login, then: a CA-signed certificate; the CA and the server's own come out
scripts/ci/strict_server.sh certificate strict /tmp/strict-ca.pem /tmp/strict-server.pem
# seed BEFORE the next step (through stdin: it works the same on both runtimes)
"$CONTAINER_CLI" exec -i strict sh -c 'cat > /tmp/init.sql' < docker/init/init.sql
"$CONTAINER_CLI" exec strict /opt/mssql-tools18/bin/sqlcmd -S localhost -U sa -P TestPassword1 -C -i /tmp/init.sql
scripts/ci/strict_server.sh force strict                            # Force Strict Encryption on

SSL_CERT_FILE=/tmp/strict-ca.pem MSSQL_TEST_SERVER_CERT=/tmp/strict-server.pem \
MSSQL_TEST_STRICT=1 MSSQL_TEST_PORT=14433 MSSQL_TEST_SQLSERVER_2025=1 \
MSSQL_TEST_EXCLUDE_FILE=test/strict_lane_exclusions.txt \
    scripts/ci/integration_test.sh build/release/duckdb \
    build/release/extension/mssql/mssql.duckdb_extension build/release/test/unittest
```

- `MSSQL_TEST_STRICT=1` makes every connection variable the script exports `Encrypt=Strict` with no
  `TrustServerCertificate` (strict always verifies; `SSL_CERT_FILE` names the server's CA).
- **A new test that takes its connection from `MSSQL_TESTDB_DSN` / `MSSQL_TEST_DSN` runs on the lane with
  no change.** One that builds a connection of its own (another database, another login, a secret) writes
  its TLS options through the lane's three variables, never as `TrustServerCertificate` itself, and then
  runs on both lanes:

  ```text
  require-env MSSQL_TEST_TLS_ADO
  ATTACH 'Server={MSSQL_TEST_HOST},{MSSQL_TEST_PORT};Database=Other;User Id=...;Password=...;{MSSQL_TEST_TLS_ADO}' AS x (TYPE mssql);
  ATTACH 'mssql://...@{MSSQL_TEST_HOST}:{MSSQL_TEST_PORT}/Other?{MSSQL_TEST_TLS_URI}' AS y (TYPE mssql);
  CREATE SECRET s (TYPE mssql, host '{MSSQL_TEST_HOST}', {MSSQL_TEST_TLS_SECRET}, port {MSSQL_TEST_PORT}, ...);
  ```

  A file that spells `TrustServerCertificate` itself fails on the strict lane ("Connection closed by server
  … use Encrypt=Strict").
- `integration_test.sh` leaves `test/sql/ducklake` out, on every lane: it needs no server, and CI's build job
  runs it. Locally that is `make test-ducklake`, on a build made with `MSSQL_TEST_DUCKLAKE=1`.
- Each integration lane fails when fewer cases run than its `MSSQL_MIN_TEST_CASES` in `.github/workflows/ci.yml`,
  which is the count itself. A change that removes a test file, or makes one skip there, lowers it in the same
  commit; one that adds files may raise it.
- `test/strict_lane_exclusions.txt` names the files the lane does not run, each with its reason. Only a
  file whose subject is a TLS option the lane fixes belongs there. The file itself is the list; it is
  not repeated here, where it would go stale.
- SQL Server 2022 cannot be this server: it has no `network.forcestrict`, and on Linux it took no strict
  connection at all (`specs/098-tds8-strict-pq-tls/measured/E2-strict.md`).

### A database of its own for each run (issue #578)

Every run against a server goes through `scripts/ci/test_db.sh run <command>`. `make integration-test`,
`test-all`, `test-debug`, `counters-test` and CI's `integration_test.sh` all do. The script:

1. draws a run id, `MSSQL_TEST_RUN` (or takes the one given: `r` and 8 hex digits -- the drop matches
   `*_<run>`, so a short or common id would match databases no run made);
2. makes `TestDB_<run>` from `docker/init/init.sql` and `init-transaction-tests.sql` (about 3 s), through
   the extension itself, so any server will do, not only the docker one (of the scripts' master part, only
   the database's own CREATE: `master.dbo.test` is the container's, which no run reads);
3. points every DSN at it (`MSSQL_TEST_DSN`, `MSSQL_TESTDB_DSN`, the URIs, `MSSQL_TEST_DSN_TLS`,
   `MSSQL_TEST_DB`), each with the lane's TLS options (`MSSQL_TEST_TLS_ADO` / `_URI`: `Encrypt=Strict` on the
   strict lane, which seeds and drops through them too), and runs the command, `MSSQL_TEST_HOST` / `_PORT` /
   `_USER` / `_PASS` exported to it;
4. drops `TestDB_<run>` and every database and SQL login named `*_<run>` when the command ends, failed or not.

A fixture database, a login, an application name a test selects sessions by, or a global temp table
(`##…`) is named `<name>_{MSSQL_TEST_RUN}`, and a plan-cache query is limited to the run's database
(`DB_ID()`); such a file `require-env MSSQL_TEST_RUN`. Two runs against one server -- two sessions, two
worktrees -- no longer drop each other's tables and databases (`SET SINGLE_USER WITH ROLLBACK IMMEDIATE`),
whose failures moved from test to test. What stays server-wide: server configuration a test sets
(`clr_udt_raw_scan.test`'s `clr enabled`, opt-in) and `insert_returning_trigger.test`'s count of
`#mssql_returning_%` in tempdb, which a concurrent run's RETURNING can raise for a moment. A temp table a test
checks is found by `OBJECT_ID('tempdb..#name')`, its own session's, not by a name pattern over tempdb. A run that was
killed leaves its databases and logins; `scripts/ci/test_db.sh down <run>` drops them.

### Running Specific Tests

Run tests matching a pattern, through the run's own database. Run directly, the script reads the server's
`MSSQL_TEST_HOST` / `_PORT` / `_USER` / `_PASS` from the environment, else from `.env` as the Makefile does (parsed,
never sourced), else the defaults, and exports them, so a file that `require-env`s one runs rather than skips:

```bash
# Run only catalog tests
scripts/ci/test_db.sh run build/release/test/unittest "/path/to/mssql-extension/test/sql/catalog/*" --force-reload

# Run tests containing "basic" in name
scripts/ci/test_db.sh run build/release/test/unittest "*basic*" --force-reload

# Run a single test file
scripts/ci/test_db.sh run build/release/test/unittest "test/sql/integration/basic_queries.test" --force-reload
```

Run without it (`make test`, a bare `unittest`), a file works against the container's `TestDB` as before,
but the files that name anything after the run skip (no `MSSQL_TEST_RUN`; the Makefile exports it only when
set, since an empty value would satisfy `require-env`), and a concurrent run can drop what the others use.

### Environment Variables

Tests require these environment variables (automatically set by `make integration-test`):

| Variable | Default | Description |
|----------|---------|-------------|
| `MSSQL_TEST_HOST` | `localhost` | SQL Server hostname |
| `MSSQL_TEST_PORT` | `1433` | SQL Server port |
| `MSSQL_TEST_USER` | `sa` | SQL Server username |
| `MSSQL_TEST_PASS` | `TestPassword1` | SQL Server password |
| `MSSQL_TEST_DB` | `master` | Default database |
| `MSSQL_TEST_DSN` | (computed) | ADO.NET connection string for master |
| `MSSQL_TEST_URI` | (computed) | URI connection string for master |
| `MSSQL_TESTDB_DSN` | (computed) | ADO.NET connection string for TestDB |
| `MSSQL_TESTDB_URI` | (computed) | URI connection string for TestDB |
| `MSSQL_TEST_DSN_TLS` | (computed) | TLS URI string. Exported since 2026-08-14 — it was assigned but never exported before, so the four `tls_*.test` files skipped on every run |
| `MSSQL_TEST_TLS_ADO` | `TrustServerCertificate=yes` | Spec 098. The TLS options of a connection a test builds ITSELF, connection-string form: `...;{MSSQL_TEST_TLS_ADO}`. `Encrypt=Strict` on the strict lane. 13 files gate on these three: without them they SKIP, they do not fail |
| `MSSQL_TEST_SERVER_CERT` | unset | Spec 098. An absolute path to the test server's OWN certificate, for `ServerCertificate` (`attach_server_certificate_live.test`, which skips without it). Set on the strict lane, where `scripts/ci/strict_server.sh certificate <container> <ca_out> <server_out>` writes it |
| `MSSQL_TEST_TLS_URI` | `trustservercertificate=true` | The same for a URI: `...?{MSSQL_TEST_TLS_URI}`. `encrypt=strict` on the strict lane |
| `MSSQL_TEST_TLS_SECRET` | `trust_server_certificate true` | The same for a secret's parameter list. `encrypt 'strict'` on the strict lane |
| `MSSQL_TEST_RUN` | (drawn by `test_db.sh`) | The run's id: its database is `TestDB_<run>`, its fixture databases and logins `*_<run>`; `test_db.sh` points every DSN above at `TestDB_<run>` |

**Azure AD Test Environment Variables:**

Supplied by `make azure-test` from `.env`, which passes through only the ones
that are **non-empty** — an exported-but-empty variable satisfies `require-env`
and turns a clean skip into a live credential rejection.

| Variable | Description |
|----------|-------------|
| `AZURE_APP_ID` | Azure AD application (client) ID for service principal tests |
| `AZURE_DIRECTORY_ID` | Azure AD tenant (directory) ID |
| `AZURE_APP_SECRET` | Azure AD client secret for service principal tests |
| `AZURE_SQL_TEST_DSN` | Connection string to Azure SQL Database (for azure_lazy_loading.test) |
| `AZURE_SQL_DDL_OK` | Second, explicit gate on `azure_lazy_loading.test`, which CREATEs/ALTERs/DROPs tables in `dbo` on the database that DSN points at. Set it only when you are content for that to happen |
| `AZURE_SQL_DB_HOST` | Azure SQL server hostname (e.g., myserver.database.windows.net) |
| `AZURE_SQL_DB` | Azure SQL database name |
| `MSSQL_TEST_STUB_AZ` | Not from `.env`: `scripts/ci/azure_stub_cli_test.sh` sets it, the file where `test/azure/stub/az`, its stand-in for the Azure CLI, counts its calls (`azure_renew_token_cli.test`). `make azure-test` runs the script; it needs no Azure |
| `AZURE_WH_HOST` | Microsoft Fabric warehouse endpoint (`test/sql/fabric/`) |
| `AZURE_WH_NAME` | Fabric warehouse name |
| `AZURE_WH_TOKEN` | Bearer token for the Fabric warehouse (`az account get-access-token --resource https://database.windows.net/`) |

**Azure SDK Standard Environment Variables (Spec 032):**

These are the Azure SDK standard environment variable names, used by `credential_chain` with `'env'` provider:

| Variable | Description |
|----------|-------------|
| `AZURE_TENANT_ID` | Azure AD tenant ID (same as AZURE_DIRECTORY_ID) |
| `AZURE_CLIENT_ID` | Azure AD application (client) ID (same as AZURE_APP_ID) |
| `AZURE_CLIENT_SECRET` | Azure AD client secret (same as AZURE_APP_SECRET) |

**Pre-obtained Access Token (Spec 032):**

| Variable | Description |
|----------|-------------|
| `AZURE_ACCESS_TOKEN` | Pre-obtained Azure AD JWT token for `ACCESS_TOKEN` tests |

To obtain an access token manually:
```bash
az account get-access-token --resource https://database.windows.net/ --query accessToken -o tsv
```

**Debug Environment Variables:**

| Variable | Values | Description |
|----------|--------|-------------|
| `MSSQL_DEBUG` | `1`, `2`, `3` | TDS protocol debug level (1=basic, 3=trace) |
| `MSSQL_DML_DEBUG` | `1` | Enable DML operation debugging (INSERT/UPDATE/DELETE) |

**Metadata Settings (can be SET in test SQL):**

| Setting | Default | Description |
|---------|---------|-------------|
| `mssql_metadata_timeout` | 300 | Metadata query timeout in seconds (0 = no timeout) |
| `mssql_catalog_cache_ttl` | 0 | Metadata cache TTL in seconds (0 = manual refresh, -1 = read by every statement) |
| `mssql_catalog_cache_limit` | unset | What all attached catalogs' metadata may keep: `'10%'` of `memory_limit` or `'256MB'` |

To run tests manually with custom environment:

```bash
export MSSQL_TEST_HOST=localhost
export MSSQL_TEST_PORT=1433
export MSSQL_TEST_USER=sa
export MSSQL_TEST_PASS=TestPassword1
export MSSQL_TEST_DSN="Server=localhost,1433;Database=master;User Id=sa;Password=TestPassword1;TrustServerCertificate=yes"
export MSSQL_TESTDB_DSN="Server=localhost,1433;Database=TestDB;User Id=sa;Password=TestPassword1;TrustServerCertificate=yes"
# Spec 098: the files that build a connection of their own gate on these (a miss is a silent SKIP).
export MSSQL_TEST_TLS_ADO="TrustServerCertificate=yes"
export MSSQL_TEST_TLS_URI="trustservercertificate=true"
export MSSQL_TEST_TLS_SECRET="trust_server_certificate true"

build/release/test/unittest "[sql]" --force-reload
```

---

## Test Structure

### Directory Layout

```
test/
├── sql/
│   ├── attach/                     # ATTACH/DETACH tests
│   │   ├── attach_trust_cert.test  # TLS trust certificate tests
│   │   └── attach_validation.test  # Connection validation tests
│   ├── catalog/                    # Catalog integration tests
│   │   ├── catalog_parsing.test    # Schema/table/column discovery
│   │   ├── collation_filter.test   # Collation-aware filter pushdown
│   │   ├── data_types.test         # Data type handling tests
│   │   ├── datetimeoffset.test     # DATETIMEOFFSET type tests
│   │   ├── ddl_alter.test          # ALTER TABLE tests
│   │   ├── ddl_if_not_exists.test  # CREATE TABLE IF NOT EXISTS tests
│   │   ├── ddl_schema.test         # CREATE/DROP SCHEMA tests
│   │   ├── ddl_table.test          # CREATE/DROP TABLE tests
│   │   ├── filter_pushdown.test    # Filter pushdown tests
│   │   ├── incremental_ttl.test    # Incremental cache TTL expiration behavior
│   │   ├── lazy_loading.test       # Lazy loading and point invalidation tests
│   │   ├── catalog_filter.test    # Catalog filter (schema_filter/table_filter) tests
│   │   ├── catalog_filter_sources.test # Catalog filter configuration source tests
│   │   ├── order_pushdown.test    # ORDER BY/TOP N pushdown tests (experimental)
│   │   ├── first_touch_round_trips.test # a fresh table's metadata + PK in one batch, ATTACH one pool (spec 076)
│   │   ├── metadata_query_parameterized.test # names as sp_executesql parameters (spec 075)
│   │   ├── scan_parameterized_filters.test # pushed filter constants as parameters declared from the column (spec 076)
│   │   ├── preload_catalog.test   # mssql_preload_catalog() bulk preload tests
│   │   ├── read_only.test          # Read-only catalog tests
│   │   ├── select_queries.test     # SELECT query tests
│   │   ├── statistics.test         # Statistics provider tests
│   │   └── varchar_encoding.test   # VARCHAR/NVARCHAR encoding tests
│   ├── dml/                        # UPDATE and DELETE tests
│   │   ├── delete_bulk.test        # Bulk DELETE tests
│   │   ├── delete_composite_pk.test # DELETE with composite PK
│   │   ├── delete_scalar_pk.test   # DELETE with scalar PK
│   │   ├── update_bulk.test        # Bulk UPDATE tests
│   │   ├── update_composite_pk.test # UPDATE with composite PK
│   │   └── update_scalar_pk.test   # UPDATE with scalar PK
│   ├── insert/                     # INSERT tests
│   │   ├── insert_basic.test       # Basic INSERT tests
│   │   ├── insert_bulk.test        # Bulk INSERT tests
│   │   ├── insert_config.test      # INSERT configuration tests
│   │   ├── insert_errors.test      # INSERT error handling
│   │   ├── insert_returning.test   # INSERT with RETURNING clause
│   │   └── insert_types.test       # INSERT data type handling
│   ├── ctas/                       # CREATE TABLE AS SELECT tests
│   │   ├── ctas_auto_tablock.test  # Auto-TABLOCK for new tables
│   │   ├── ctas_basic.test         # Basic CTAS functionality
│   │   ├── ctas_bcp.test           # BCP mode (default) tests
│   │   ├── ctas_failure.test       # Error handling tests
│   │   ├── ctas_if_not_exists.test # CREATE TABLE IF NOT EXISTS
│   │   ├── ctas_insert_mode.test   # Legacy INSERT mode tests
│   │   ├── ctas_large.test         # Large dataset CTAS
│   │   ├── ctas_or_replace.test    # CREATE OR REPLACE tests
│   │   ├── ctas_transaction.test   # CTAS within transactions
│   │   └── ctas_types.test         # Data type mapping in CTAS
│   ├── integration/                # Core integration tests
│   │   ├── basic_queries.test      # Basic query functionality
│   │   ├── connection_pool.test    # Connection pool tests
│   │   ├── ddl_ansi_settings.test  # ANSI session settings for DDL
│   │   ├── diagnostic_functions.test # Diagnostic function tests
│   │   ├── filter_pushdown.test    # Integration filter pushdown
│   │   ├── large_data.test         # Large dataset handling
│   │   ├── max_types.test          # MAX type tests (VARCHAR(MAX), etc.)
│   │   ├── parallel_queries.test   # Concurrent query tests
│   │   ├── pool_limits.test        # Connection pool limit tests
│   │   ├── query_cancellation.test # Query cancellation tests
│   │   ├── tls_connection.test     # TLS connection tests
│   │   ├── tls_multipacket.test    # TLS multi-packet tests
│   │   ├── tls_parallel.test       # TLS parallel tests
│   │   └── tls_queries.test        # TLS query tests
│   ├── query/                      # Query-level tests
│   │   ├── basic_select.test
│   │   ├── cancellation.test
│   │   ├── error_handling.test
│   │   ├── info_messages.test
│   │   ├── mssql_params.test       # mssql_scan_params / mssql_exec_params (spec 075)
│   │   ├── mssql_scan_bind_describe.test # mssql_scan describes at bind, runs at init (spec 075)
│   │   ├── mssql_scan_describe_types.test # describe's types agree with the stream's (spec 075)
│   │   ├── mssql_scan_prepared.test # prepared := true via sp_prepare (spec 075)
│   │   ├── mssql_scan_unsafe.test   # mssql_scan_unsafe / _params_unsafe: shape given, checked at init (spec 081)
│   │   └── type_mapping.test
│   ├── rowid/                      # Rowid pseudo-column tests
│   │   ├── composite_pk_rowid.test # Composite PK rowid behavior
│   │   ├── no_pk_rowid.test        # Tables without PK
│   │   ├── rowid_filter_pushdown.test # Rowid in filters
│   │   ├── scalar_pk_rowid.test    # Scalar PK rowid behavior
│   │   └── view_rowid.test         # Views and rowid
│   ├── tds_connection/             # TDS protocol tests
│   │   ├── open_close.test
│   │   ├── ping.test
│   │   ├── pool_stats.test
│   │   └── settings.test
│   ├── transaction/                # Transaction management tests
│   │   ├── transaction_autocommit.test       # Autocommit mode behavior
│   │   ├── transaction_catalog_restriction.test # Catalog scans in transactions
│   │   ├── transaction_commit.test           # DML commit operations
│   │   ├── transaction_mssql_exec.test       # mssql_exec in transactions
│   │   ├── sink_reads_own_catalog.test       # COPY / INSERT reading the catalog they write to (spec 075)
│   │   ├── transaction_mssql_scan.test       # mssql_scan in transactions
│   │   └── transaction_rollback.test         # Rollback operations
│   ├── copy/                       # COPY TO MSSQL (BulkLoadBCP) tests
│   │   ├── copy_auto_tablock.test  # Auto-TABLOCK for new tables
│   │   ├── copy_basic.test         # Basic COPY with URL and catalog syntax
│   │   ├── copy_column_mapping.test # Name-based column mapping tests
│   │   ├── copy_connection_leak.test # Connection leak detection tests
│   │   ├── copy_empty_schema.test  # Empty schema syntax tests
│   │   ├── copy_errors.test        # Error handling (missing table, bad data)
│   │   ├── copy_existing_temp.test # Existing temp table COPY tests
│   │   ├── copy_large.test         # Large dataset COPY performance
│   │   ├── copy_overwrite.test     # REPLACE option (drop and recreate)
│   │   ├── copy_temp.test          # Session-scoped temp table COPY
│   │   ├── copy_transaction.test   # COPY within transactions
│   │   ├── copy_type_mismatch.test # Type mismatch handling tests
│   │   └── copy_types.test         # Data type handling in COPY
│   ├── xml/                         # XML data type tests
│   │   ├── xml_read.test           # XML SELECT, NULL, Unicode, large PLP, mixed columns
│   │   ├── xml_nbc.test            # XML with NBC (Null Bitmap Compression) row format
│   │   ├── xml_copy_bcp.test       # XML COPY TO via BCP protocol (BCP remaps XML to NVARCHAR(MAX))
│   │   └── xml_dml_error.test      # DML guard: INSERT/UPDATE reject XML with error
│   ├── azure/                      # Azure AD authentication tests (tag [azure])
│   │   ├── azure_access_token.test # ACCESS_TOKEN option tests (Spec 032)
│   │   ├── azure_auth_test_function.test # mssql_azure_auth_test() error paths (no credentials)
│   │   ├── azure_auth_test_function_with_credentials.test # ...against a real service principal
│   │   ├── azure_device_code.test  # Interactive/device-code config + azure_tenant_id override
│   │   ├── azure_env_provider.test # credential_chain 'env' provider tests (Spec 032)
│   │   ├── azure_lazy_loading.test # Lazy catalog loading (AZURE_SQL_TEST_DSN + AZURE_SQL_DDL_OK: destructive)
│   │   ├── azure_secret_validation.test # MSSQL secret validation (no credentials needed)
│   │   ├── azure_secret_validation_with_credentials.test # ...with a real azure secret
│   │   └── azure_service_principal.test # Service principal FEDAUTH: scan + catalog + pool
│   ├── fabric/                     # Microsoft Fabric warehouse tests (tag [fabric])
│   │   └── fabric_types.test       # Fabric type mapping (requires AZURE_WH_*)
│   ├── catalog_discovery.test      # Catalog discovery tests
│   ├── mssql_attach.test           # ATTACH/DETACH tests
│   ├── mssql_exec.test             # mssql_exec() function tests
│   ├── mssql_scan.test             # mssql_scan() function tests
│   ├── mssql_secret.test           # Secret management tests
│   ├── mssql_version.test          # Version info tests
│   ├── multipacket.test            # Multi-packet query tests
│   └── tls_secret.test             # TLS secret tests
└── cpp/                            # C++ unit tests
    ├── test_batch_builder.cpp      # INSERT batch building
    ├── test_ddl_translator.cpp     # DDL translation
    ├── test_insert_executor.cpp    # INSERT execution
    ├── test_multi_connection_transactions.cpp # Multi-connection transaction isolation
    ├── test_simple_query.cpp       # Basic query execution
    ├── test_statistics_provider.cpp # Statistics collection
    └── test_value_serializer.cpp   # Type serialization
```

### Test File Format

Tests use DuckDB's SQLLogicTest format:

```sql
# name: test/sql/example.test
# description: Example test file
# group: [sql]

require mssql

require-env MSSQL_TEST_DSN

# Setup
statement ok
ATTACH '{MSSQL_TEST_DSN}' AS testdb (TYPE mssql);

# Test with expected result
query II
SELECT 1 AS a, 2 AS b;
----
1	2

# Test with multiple rows
query IT
SELECT id, name FROM testdb.dbo.test ORDER BY id;
----
1	A
2	B
3	C

# Test for error
statement error
SELECT * FROM nonexistent_table;
----
does not exist

# Cleanup
statement ok
DETACH testdb;
```

### Linking a test to the issue it guards

A test that exists to keep a fixed bug fixed declares the issue in its header,
under `# group:`:

```sql
# name: test/sql/copy/copy_varchar_length.test
# description: BCP COPY into an existing VARCHAR(n) must accept n characters
# group: [copy]
# issue: 181
```

C++ tests use the same field in their banner comment, under the path line:

```cpp
// test/cpp/test_load_policy.cpp
// issue: 189
```

Several issues on one test is `# issue: 140, 141`. The field must sit in the
**header block** -- the run of comment lines at the very top, ending at the
first blank line. That block is often longer than it sounds: many `.test` files
continue straight into a prose preamble with a bare `#` instead of a blank
line, so the rule is about a simple, predictable boundary rather than a short
one. Put the field directly under `# group:`, where the back-fill puts it.

Query the index with `scripts/ci/issue_links.py`:

```bash
python3 scripts/ci/issue_links.py            # validate + summary (runs in CI)
python3 scripts/ci/issue_links.py --index    # every issue -> its tests
python3 scripts/ci/issue_links.py --issue 181
python3 scripts/ci/issue_links.py --backlog  # mentions an issue, declares none
```

**Why a declared field and not a grep for "issue #NNN".** A test may *mention*
an issue without guarding it, and the difference is the entire point. The
clearest case is `test/sql/query/legacy_lob_types.test`, a test for #197 whose
prose says of #224 "deliberately not pinned here". A grep-built index reports
#224 as covered when the file explicitly says it is not -- worse than no index,
because it answers "is this still covered?" with a confident wrong answer. A
declaration cannot be produced by accident; a prose mention can.

`--backlog` is reported but never enforced. Whether a mention should become a
declaration is a judgement about what the test actually pins, so the tool
surfaces the list and leaves the call to a person.

**Environment-variable substitution.** Write `{MSSQL_TEST_DSN}` (braces only).
The runner substitutes a variable only if the same file `require-env`s it; an
undeclared name comes through literally. The older `${VAR}` form still
substitutes but the DuckDB 2.0 sqllogictest runner prints a deprecation warning
for every occurrence — use the brace-only form in new tests.

### Query Result Type Codes

| Code | Type | Description |
|------|------|-------------|
| `I` | INTEGER | Any integer type |
| `T` | TEXT | VARCHAR, NVARCHAR, CHAR |
| `R` | REAL | FLOAT, DOUBLE, DECIMAL |
| `B` | BOOLEAN | BIT |
| `D` | DATE | DATE type |
| `!` | ANY | Any type (flexible) |

### Test Groups

> **The `# group:` header does not select anything.** For a file in a
> subdirectory of `test/sql`, sqllogictest derives the Catch tag from the
> **parent directory name** — `test/sql/azure/x.test` is `[azure]`,
> `test/sql/fabric/x.test` is `[fabric]` — and the `# group:` line is inert.
> All eight files at the *top* level of `test/sql` carry `# group: [mssql]`
> while `[sql]` is what actually selects them, and no directory is named
> `mssql`, so `"[mssql]"` matches nothing at all and exits 0. That mismatch is
> what let `make integration-test` report a passing suite while running 8 of
> 172 files (and, earlier, 0 of 172). `integration-test` now filters on the
> **path glob** `test/sql/*` (minus `~[azure] ~[fabric]`, which are the cloud
> lane and belong to `make azure-test`) for exactly this reason, with a case-count floor
> as a tripwire.
>
> Practical consequence: moving a file to another directory changes which job
> runs it, whatever its `# group:` header says. Keep the header consistent for
> readability, but never rely on it.

| Tag (= directory) | Description | Requires SQL Server |
|-------|-------------|---------------------|
| `[sql]` | General SQL tests (top level of `test/sql`) | Yes |
| `[integration]` | Integration tests | Yes |
| `[dml]` | DML operations (INSERT/UPDATE/DELETE) | Yes |
| `[transaction]` | Transaction management tests | Yes |
| `[copy]` | COPY TO MSSQL (BulkLoadBCP) tests | Yes |
| `[ctas]` | CREATE TABLE AS SELECT tests | Yes |
| `[xml]` | XML data type tests | Yes |
| `[azure]` | Azure AD authentication tests (`make azure-test`) | No (requires Azure credentials) |
| `[fabric]` | Microsoft Fabric warehouse tests (`make azure-test`) | No (requires a Fabric warehouse + token) |
| `[spatial]` | Writes checked against the spatial extension's GEOS (spec 093 T6). Runs in a build with spatial linked in: CI's build job, or locally `make MSSQL_TEST_SPATIAL=1` (a cold vcpkg cache builds GDAL / PROJ / GEOS first); elsewhere `require spatial` skips it | Yes |

---

## Writing New Tests

### 1. Choose the Right Location

- **Attach/detach tests** → `test/sql/attach/`
- **Catalog tests** → `test/sql/catalog/`
- **DML tests (UPDATE/DELETE)** → `test/sql/dml/`
- **INSERT tests** → `test/sql/insert/`
- **Integration tests** → `test/sql/integration/`
- **Query tests** → `test/sql/query/`
- **Rowid tests** → `test/sql/rowid/`
- **TDS protocol tests** → `test/sql/tds_connection/`
- **Transaction tests** → `test/sql/transaction/`
- **XML type tests** → `test/sql/xml/`

### 2. Create Test File

```sql
# name: test/sql/catalog/my_new_test.test
# description: Description of what this test covers
# group: [sql]

require mssql

require-env MSSQL_TESTDB_DSN

statement ok
ATTACH '{MSSQL_TESTDB_DSN}' AS mydb (TYPE mssql);

# Your tests here...

statement ok
DETACH mydb;
```

### 3. Use Unique Context Names

Each test file should use a unique database alias to avoid conflicts:

```sql
# Good - unique names
ATTACH '...' AS testdb_catalog (TYPE mssql);
ATTACH '...' AS testdb_select (TYPE mssql);
ATTACH '...' AS testdb_types (TYPE mssql);

# Bad - may conflict with other tests
ATTACH '...' AS testdb (TYPE mssql);
```

### 4. Test Naming Conventions

- Use descriptive test comments
- Group related tests with section headers
- Number tests for easy reference

```sql
# =============================================================================
# Schema Tests
# =============================================================================

# Test 1: Check dbo schema exists
query I
SELECT COUNT(*) > 0 FROM information_schema.schemata WHERE schema_name = 'dbo';
----
true

# Test 2: Check reserved word schema
query I
SELECT COUNT(*) > 0 FROM information_schema.schemata WHERE schema_name = 'SELECT';
----
true
```

### 5. Handle Special Characters

For tables/columns with special characters, use proper quoting:

```sql
# Reserved words - use double quotes in DuckDB
SELECT "COLUMN", "INDEX" FROM testdb."SELECT"."TABLE";

# Embedded quotes - double the quote character
SELECT "col""quote" FROM testdb."schema""quote"."table""quote";

# Spaces - use double quotes
SELECT "My Column" FROM testdb."My Schema"."My Table";
```

### 6. Writing DML Tests (INSERT/UPDATE/DELETE)

DML tests require careful setup and cleanup to ensure test isolation:

```sql
# name: test/sql/dml/my_update_test.test
# description: Test UPDATE operations
# group: [mssql]

require mssql

require-env MSSQL_TESTDB_DSN

# Use unique context name to avoid conflicts
statement ok
ATTACH '{MSSQL_TESTDB_DSN}' AS mssql_upd_mytest (TYPE mssql);

# Create test table with PRIMARY KEY (required for rowid-based UPDATE/DELETE)
# Use mssql_exec for CREATE TABLE with constraints
statement ok
DROP TABLE IF EXISTS mssql_upd_mytest.dbo.my_update_test;

statement ok
SELECT mssql_exec('mssql_upd_mytest', 'CREATE TABLE dbo.my_update_test (id INT PRIMARY KEY, name NVARCHAR(100), value DECIMAL(10,2))');

# IMPORTANT: Refresh cache after DDL via mssql_exec
statement ok
SELECT mssql_refresh_cache('mssql_upd_mytest');

# Insert test data
statement ok
INSERT INTO mssql_upd_mytest.dbo.my_update_test (id, name, value) VALUES (1, 'Test', 100.00);

# Test UPDATE
statement ok
UPDATE mssql_upd_mytest.dbo.my_update_test SET name = 'Updated' WHERE id = 1;

# Verify UPDATE worked
query IT
SELECT id, name FROM mssql_upd_mytest.dbo.my_update_test WHERE id = 1;
----
1	Updated

# Test DELETE
statement ok
DELETE FROM mssql_upd_mytest.dbo.my_update_test WHERE id = 1;

# Verify DELETE worked
query I
SELECT COUNT(*) FROM mssql_upd_mytest.dbo.my_update_test WHERE id = 1;
----
0

# Cleanup
statement ok
DROP TABLE mssql_upd_mytest.dbo.my_update_test;

statement ok
DETACH mssql_upd_mytest;
```

**DML Test Best Practices:**

1. **Always use unique context names** - Prefix with operation type (e.g., `mssql_upd_`, `mssql_del_`, `mssql_ins_`)
2. **Tables need PRIMARY KEY for UPDATE/DELETE** - rowid is derived from PK columns
3. **Call `mssql_refresh_cache()` after `mssql_exec()`** - Required for DuckDB to see DDL changes
4. **Clean up test data** - Delete or drop tables at the end of tests
5. **RETURNING clause** - Only supported for INSERT, not for UPDATE/DELETE

**DML Settings for Tests:**

```sql
# Configure batch size (default: 500)
SET mssql_dml_batch_size = 100;

# Configure max parameters per batch (default: 2000)
SET mssql_dml_max_parameters = 500;

```

### 7. Writing Transaction Tests

Transaction tests verify BEGIN/COMMIT/ROLLBACK behavior with the MSSQL extension:

```sql
# name: test/sql/transaction/my_transaction_test.test
# description: Test transaction behavior
# group: [transaction]

require mssql

require-env MSSQL_TESTDB_DSN

statement ok
ATTACH '{MSSQL_TESTDB_DSN}' AS txdb (TYPE mssql);

# Test COMMIT: changes persist
statement ok
BEGIN;

statement ok
INSERT INTO txdb.dbo.TxTestOrders (id, customer, amount, status)
VALUES (100, 'Test Customer', 50.00, 'pending');

statement ok
COMMIT;

query I
SELECT COUNT(id) FROM txdb.dbo.TxTestOrders WHERE id = 100;
----
1

# Test ROLLBACK: changes discarded
statement ok
BEGIN;

statement ok
DELETE FROM txdb.dbo.TxTestOrders WHERE id = 100;

statement ok
ROLLBACK;

query I
SELECT COUNT(id) FROM txdb.dbo.TxTestOrders WHERE id = 100;
----
1

# Cleanup
statement ok
DELETE FROM txdb.dbo.TxTestOrders WHERE id = 100;

statement ok
DETACH txdb;
```

**Transaction Test Best Practices:**

1. **Use dedicated transaction test tables** (TxTestOrders, TxTestProducts, TxTestCounter, TxTestLogs)
2. **Always clean up** rows inserted during tests to restore initial state
3. **Test both COMMIT and ROLLBACK** to verify atomicity
4. **Tables need PRIMARY KEY** for UPDATE/DELETE within transactions
5. **mssql_exec and mssql_scan work inside transactions** using the pinned connection

### 8. Writing COPY Tests

COPY tests verify bulk data transfer using the TDS BulkLoadBCP protocol:

```sql
# name: test/sql/copy/my_copy_test.test
# description: Test COPY TO MSSQL functionality
# group: [copy]

require mssql

require-env MSSQL_TESTDB_DSN

statement ok
ATTACH '{MSSQL_TESTDB_DSN}' AS copydb (TYPE mssql);

# Create local source data
statement ok
CREATE TABLE local_source AS SELECT i::BIGINT AS id, ('Item ' || i)::VARCHAR AS name FROM range(1, 101) t(i);

# Clean up target if exists
statement ok
DROP TABLE IF EXISTS copydb.dbo.copy_test_target;

# Test COPY with CREATE_TABLE option
statement ok
COPY local_source TO 'mssql://copydb/dbo/copy_test_target' (FORMAT 'bcp', CREATE_TABLE true);

# Verify data was transferred
query I
SELECT COUNT(*) FROM copydb.dbo.copy_test_target;
----
100

# Test REPLACE option (drop and recreate with new data)
statement ok
CREATE TABLE local_replace AS SELECT 1::BIGINT AS new_col;

statement ok
COPY local_replace TO 'mssql://copydb/dbo/copy_test_target' (FORMAT 'bcp', REPLACE true);

query I
SELECT COUNT(*) FROM copydb.dbo.copy_test_target;
----
1

# Cleanup
statement ok
DROP TABLE IF EXISTS copydb.dbo.copy_test_target;

statement ok
DROP TABLE local_source;

statement ok
DROP TABLE local_replace;

statement ok
DETACH copydb;
```

**COPY Test Best Practices:**

1. **Use unique context names** - Prefix with `copy` (e.g., `copydb`, `copytx`)
2. **Clean up target tables** - Use `DROP TABLE IF EXISTS` before and after tests
3. **Test both URL and catalog syntax**:
   - URL: `'mssql://catalog/schema/table'`
   - Catalog: `'catalog.schema.table'`
4. **Test temp tables within transactions** - Temp tables require transaction context:
   ```sql
   BEGIN;
   COPY data TO 'mssql://db/#temp_table' (FORMAT 'bcp', CREATE_TABLE true);
   SELECT * FROM mssql_scan('db', 'SELECT * FROM #temp_table');
   COMMIT;
   ```
5. **Use mssql_scan for in-transaction verification** - Catalog metadata queries use separate connections, so use `mssql_scan` to verify data within a transaction

**COPY Options:**

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CREATE_TABLE` | BOOLEAN | true | Auto-create table if not exists |
| `REPLACE` | BOOLEAN | false | Drop and recreate table |
| `FLUSH_ROWS` | BIGINT | 100000 | Rows before flush (bounded memory) |
| `TABLOCK` | BOOLEAN | true | Use TABLOCK for faster inserts |

**Note**: Use `REPLACE` instead of `OVERWRITE` - DuckDB intercepts `OVERWRITE` as a built-in file operation.

### 9. Writing CTAS Tests

CTAS (CREATE TABLE AS SELECT) tests verify creating SQL Server tables from DuckDB query results:

```sql
# name: test/sql/ctas/my_ctas_test.test
# description: Test CTAS functionality
# group: [mssql]

require mssql

require-env MSSQL_TESTDB_DSN

statement ok
ATTACH '{MSSQL_TESTDB_DSN}' AS mssql_ctas_mytest (TYPE mssql);

# Clean up target if exists
statement ok
DROP TABLE IF EXISTS mssql_ctas_mytest.dbo.my_ctas_table;

# Basic CTAS with BCP mode (default, faster)
statement ok
CREATE TABLE mssql_ctas_mytest.dbo.my_ctas_table AS
SELECT i AS id, 'row_' || i::VARCHAR AS name
FROM generate_series(1, 100) t(i);

# Verify data transferred
query I
SELECT COUNT(*) FROM mssql_ctas_mytest.dbo.my_ctas_table;
----
100

# Test legacy INSERT mode (disable BCP)
statement ok
SET mssql_ctas_use_bcp = false;

statement ok
DROP TABLE mssql_ctas_mytest.dbo.my_ctas_table;

statement ok
CREATE TABLE mssql_ctas_mytest.dbo.my_ctas_table AS
SELECT i AS id FROM generate_series(1, 50) t(i);

query I
SELECT COUNT(*) FROM mssql_ctas_mytest.dbo.my_ctas_table;
----
50

# Restore default
statement ok
SET mssql_ctas_use_bcp = true;

# Cleanup
statement ok
DROP TABLE mssql_ctas_mytest.dbo.my_ctas_table;

statement ok
DETACH mssql_ctas_mytest;
```

**CTAS Test Best Practices:**

1. **Use unique context names** - Prefix with `mssql_ctas_` (e.g., `mssql_ctas_basic`, `mssql_ctas_types`)
2. **Clean up tables** - Use `DROP TABLE IF EXISTS` before and after tests
3. **Test both BCP and INSERT modes** - BCP is default; test INSERT with `SET mssql_ctas_use_bcp = false`
4. **Test type mapping** - Verify DuckDB types map correctly to SQL Server
5. **Test edge cases** - Zero rows, large datasets, NULL values, various types

**CTAS Settings:**

| Setting | Type | Default | Description |
|---------|------|---------|-------------|
| `mssql_ctas_use_bcp` | BOOLEAN | true | Use BCP protocol (2-10x faster) |
| `mssql_ctas_text_type` | VARCHAR | NVARCHAR | Text column type |
| `mssql_ctas_drop_on_failure` | BOOLEAN | false | Drop table if data transfer fails |

**CTAS Test Scenarios:**

1. **Basic CTAS** - Create table from simple SELECT
2. **Type mapping** - All supported DuckDB types → SQL Server types
3. **Zero rows** - CTAS with empty result set
4. **Large datasets** - 100K+ rows to test BCP batching
5. **Expressions** - CTAS with computed columns
6. **Local source** - CTAS from local DuckDB table
7. **NULL values** - CTAS with nullable columns
8. **OR REPLACE** - DROP and recreate existing table
9. **Error handling** - Non-existent schema, existing table without OR REPLACE

### 10. Writing Column Mapping Tests (COPY TO)

When copying to existing tables with `CREATE_TABLE false`, the extension uses name-based column mapping:

```sql
# name: test/sql/copy/my_column_mapping_test.test
# description: Test column mapping for COPY TO existing tables
# group: [copy]

require mssql

require-env MSSQL_TESTDB_DSN

statement ok
ATTACH '{MSSQL_TESTDB_DSN}' AS db (TYPE mssql);

statement ok
BEGIN TRANSACTION;

# Create target table with specific columns
statement ok
SELECT mssql_exec('db', 'CREATE TABLE #test_mapping (id INT, name NVARCHAR(50), value FLOAT)');

# Create source with different column order
statement ok
CREATE TABLE source_reorder AS SELECT 3.5::DOUBLE AS value, 'Bob' AS name, 2 AS id;

# Copy with reordered columns - should map by name, not position
statement ok
COPY source_reorder TO 'mssql://db//#test_mapping' (FORMAT 'bcp', CREATE_TABLE false);

# Verify - values should be correctly mapped by name
query III
SELECT id, name, value FROM mssql_scan('db', 'SELECT * FROM #test_mapping ORDER BY id');
----
2	Bob	3.5

statement ok
ROLLBACK;

statement ok
DETACH db;
```

**Column Mapping Test Scenarios:**

1. **Exact column match** - Source and target have same columns in same order (backward compatibility)
2. **Subset of columns** - Source has fewer columns; missing target columns receive NULL
3. **Column reordering** - Source columns in different order; mapped by name
4. **Extra source columns** - Source has columns not in target; extra columns ignored
5. **Combined subset + reorder** - Source has fewer columns in different order
6. **Case-insensitive matching** - Source `id` matches target `ID`
7. **No matching columns** - Error expected when no source columns match target
8. **Multiple rows** - Verify mapping works correctly for multi-row inserts

**Column Mapping Best Practices:**

1. **Target columns allowing NULL**: Unmapped target columns must allow NULL values
2. **At least one match required**: COPY fails if no source columns match any target columns
3. **Use transactions for temp tables**: Temp table tests require transaction context
4. **Verify with mssql_scan**: Use `mssql_scan()` to query temp tables within transactions

### 11. Writing Azure AD Authentication Tests

Azure AD tests verify token acquisition without requiring SQL Server connectivity:

```sql
# name: test/sql/azure/my_azure_test.test
# description: Test Azure AD authentication
# group: [azure]

require mssql

# Skip if Azure credentials not configured
require-env AZURE_APP_ID

# Create Azure secret for service principal
statement ok
CREATE SECRET azure_sp (
    TYPE azure,
    provider 'service_principal',
    tenant_id '{AZURE_TENANT_ID}',
    client_id '{AZURE_APP_ID}',
    client_secret '{AZURE_CLIENT_SECRET}'
);

# Test token acquisition (no SQL Server connection needed)
query I
SELECT length(mssql_azure_auth_test('azure_sp')) > 100;
----
true

# Cleanup
statement ok
DROP SECRET azure_sp;
```

**Azure AD Test Best Practices:**

1. **Use `require-env AZURE_APP_ID`** - Tests are skipped when Azure credentials not configured
2. **Put every gate at the TOP of the file** - a `require` that fails aborts the file and marks it
   skipped *including the assertions above it*. If half a file needs credentials and half does not,
   split it in two (`*_with_credentials.test`). `scripts/ci/check_require_env.sh` enforces this.
3. **Test token acquisition only** - `mssql_azure_auth_test()` validates tokens without SQL Server
4. **Keep tests in `test/sql/azure/`** - the directory *is* the `[azure]` tag; see the note under
   [Test Groups](#test-groups) — the `# group:` header selects nothing
5. **Run them with `make release && make azure-test`** - it provisions the azure extension into the
   local extension repository (without which `require azure` is unsatisfiable and every file skips
   silently), passes only the non-empty `AZURE_*` variables, and fails if fewer than
   `AZURE_MIN_ASSERTIONS` ran. Build as a **separate invocation**: `release` is deliberately not a
   prerequisite of `azure-test`, because the `AZURE_*` values are exported for the whole invocation
   and would otherwise reach cmake/ninja/vcpkg

**Azure AD Authentication Methods:**

| Method | Secret Type | Required Fields |
|--------|-------------|-----------------|
| Service Principal | `azure` | `provider='service_principal'`, `tenant_id`, `client_id`, `client_secret` |
| Environment | `azure` | `provider='credential_chain'`, `chain='env'` (uses AZURE_TENANT_ID, AZURE_CLIENT_ID, AZURE_CLIENT_SECRET env vars) |
| Azure CLI | `azure` | `provider='credential_chain'`, `chain='cli'` |
| Interactive | `azure` | `provider='credential_chain'`, `chain='interactive'` — **not** `tenant_id`, see below |
| Manual Token | `mssql` or ATTACH | `ACCESS_TOKEN='<jwt>'` option (Spec 032) |

> **Tenant for interactive auth.** `TENANT_ID` is *not* accepted on
> `provider='credential_chain'` — current duckdb-azure answers
> `Binder Error: Unknown parameter 'tenant_id'`. This table advertised it until
> 2026-08-14. The tenant belongs on **our** side instead: `azure_tenant_id` on the
> MSSQL secret, or the `azure_tenant_id` ATTACH option, which overrides it.
> Without one of those, the device-code flow authenticates against the `/common/`
> endpoint, which is wrong for a single-tenant organization.
>
> ```sql
> CREATE SECRET db_secret (
>     TYPE mssql, HOST 'myserver.database.windows.net', DATABASE 'mydb',
>     AZURE_SECRET 'azure_interactive',
>     AZURE_TENANT_ID 'contoso.onmicrosoft.com'
> );
> ```

**Azure AD Test Scenarios:**

1. **Service principal auth** - Validate client credentials flow
2. **Azure CLI auth** - Validate `az account get-access-token` integration
3. **Interactive auth** - Validate device code flow (manual testing only)
4. **Token per catalog** - Verify a catalog's connections share its token, and that two catalogs share none
5. **Error handling** - Invalid credentials, expired tokens, missing secrets

See [AZURE.md](../AZURE.md) for complete Azure AD authentication documentation.

---

## Test Data Reference

### Databases

| Database | Description |
|----------|-------------|
| `master` | SQL Server system database |
| `TestDB` | Test database with comprehensive test data |

### Schemas in TestDB

| Schema | Description |
|--------|-------------|
| `dbo` | Default schema with most test tables |
| `test` | Additional test schema |
| `SELECT` | Schema with reserved word name |
| `My Schema` | Schema with space in name |
| `schema"quote` | Schema with quote in name |

### Tables in TestDB.dbo

| Table | Rows | Description |
|-------|------|-------------|
| `TestSimplePK` | 5 | Simple table with INT PK, NVARCHAR, DECIMAL |
| `TestCompositePK` | 7 | Table with composite primary key |
| `LargeTable` | 150,000 | Large dataset for performance testing |
| `AllDataTypes` | 6 | Table with all supported SQL Server types |
| `NullableTypes` | 5 | Table with nullable columns and NULL patterns |
| `SELECT` | 3 | Table with reserved word name |
| `Space Column Table` | 3 | Table with spaces in column names |
| `TxTestOrders` | 3 | Transaction test: INSERT/UPDATE/DELETE with orders |
| `TxTestProducts` | 5 | Transaction test: combined DML operations |
| `TxTestLogs` | 0 | Transaction test: mssql_exec logging (IDENTITY PK) |
| `TxTestCounter` | 2 | Transaction test: numeric UPDATE operations |
| `tx_test` | 3 | Multi-connection transaction isolation tests |
| `XmlTestTable` | 6 | XML type tests: simple, NULL, empty, Unicode, large PLP, mixed |

### Tables in Other Schemas

| Table | Description |
|-------|-------------|
| `test.test` | Simple test table with special column name |
| `SELECT.TABLE` | Table with reserved word schema and table names |
| `My Schema.My Table` | Table with spaces in schema/table/column names |
| `schema"quote.table"quote` | Table with quotes in names |

### Views in TestDB

| View | Description |
|------|-------------|
| `dbo.LargeTableView` | View over LargeTable with computed status column |
| `dbo.AllTypesView` | Subset of AllDataTypes columns |
| `SELECT.VIEW` | View with reserved word names |
| `dbo.SELECT VIEW` | View with space in name |

### Sample Data

**TestSimplePK:**
```
id | name           | value   | created_at
---|----------------|---------|------------
1  | First Record   | 100.50  | (datetime)
2  | Second Record  | 200.75  | (datetime)
3  | Third Record   | NULL    | (datetime)
4  | Fourth Record  | 400.00  | (datetime)
5  | Fifth Record   | 500.25  | (datetime)
```

**LargeTable formula:**
```sql
id = 1 to 150000
category = (id % 100) + 1  -- 1 to 100
name = 'Item_' + id
value = id * 1.5 + (id % 1000) / 100.0
created_date = '2024-01-01' + (id % 365) days
is_active = (id % 10 != 0)  -- 90% active
```

---

## Troubleshooting

### Common Issues

#### 1. "SQL Server is not running or not healthy"

```bash
# Check container status
docker ps -a | grep mssql

# View container logs
docker logs mssql-dev

# Restart container
make docker-down
make docker-up
```

#### 2. "Context already exists"

Tests are sharing state. Ensure each test file:
- Uses a unique database alias
- Properly detaches at the end

#### 3. "Expected vector of type INT8, but found vector of type UINT8"

This is a known issue with TINYINT type mapping. SQL Server TINYINT (0-255) maps to UINT8, but the type converter may expect INT8. Avoid querying tables with TINYINT columns through the catalog, or cast to INTEGER:

```sql
SELECT CAST(col_tinyint AS INTEGER) FROM table;
```

#### 4. Tests not being discovered

Ensure:
- Test file has `.test` extension
- Test file has correct `# group: [sql]` or `# group: [integration]` tag
- Test file is in `test/sql/` directory tree
- Run `cmake` to regenerate test registration

#### 5. Environment variable not found

```bash
# Check if variable is exported
echo $MSSQL_TESTDB_DSN

# Set manually if needed
export MSSQL_TESTDB_DSN="Server=localhost,1433;Database=TestDB;User Id=sa;Password=TestPassword1;TrustServerCertificate=yes"
# Spec 098: the files that build a connection of their own gate on these (a miss is a silent SKIP).
export MSSQL_TEST_TLS_ADO="TrustServerCertificate=yes"
export MSSQL_TEST_TLS_URI="trustservercertificate=true"
export MSSQL_TEST_TLS_SECRET="trust_server_certificate true"
```

#### 6. UPDATE/DELETE fails with "Table has no primary key"

UPDATE and DELETE operations require tables to have a PRIMARY KEY. The extension uses PK columns to generate a synthetic `rowid` for targeting specific rows:

```sql
-- Won't work - table without primary key
UPDATE testdb.dbo.table_without_pk SET col = 'value' WHERE id = 1;

-- Solution: Add primary key to the table or use mssql_exec for direct SQL
SELECT mssql_exec('testdb', 'UPDATE dbo.table_without_pk SET col = ''value'' WHERE id = 1');
```

#### 7. INSERT values going to wrong columns

This can happen if INSERT column order doesn't match table column order. The extension should preserve INSERT statement column order, but verify:

```sql
-- Explicit column order (recommended)
INSERT INTO testdb.dbo.table (col_b, col_a) VALUES ('b_val', 'a_val');

-- Verify the values are correct
SELECT col_a, col_b FROM testdb.dbo.table WHERE ...;
```

#### 8. DML changes not visible after mssql_exec

After using `mssql_exec()` for DDL operations (CREATE TABLE, ALTER TABLE, etc.), refresh the catalog cache:

```sql
-- Create table via mssql_exec
SELECT mssql_exec('testdb', 'CREATE TABLE dbo.new_table (id INT PRIMARY KEY)');

-- REQUIRED: Refresh cache to see the new table
SELECT mssql_refresh_cache('testdb');

-- Now you can use the table
INSERT INTO testdb.dbo.new_table (id) VALUES (1);
```

#### 9. RETURNING clause not working for UPDATE/DELETE

RETURNING is only supported for INSERT operations (implemented via SQL Server's `OUTPUT INSERTED`). UPDATE and DELETE do not support RETURNING:

```sql
-- Works - INSERT with RETURNING
INSERT INTO testdb.dbo.table (id, name) VALUES (1, 'test') RETURNING *;

-- Does NOT work - UPDATE with RETURNING
UPDATE testdb.dbo.table SET name = 'updated' WHERE id = 1 RETURNING *;
-- Error: RETURNING is not supported for UPDATE

-- Workaround: Query after UPDATE
UPDATE testdb.dbo.table SET name = 'updated' WHERE id = 1;
SELECT * FROM testdb.dbo.table WHERE id = 1;
```

### Debug Mode

Enable debug logging by setting environment variable:

```bash
export MSSQL_DEBUG=1  # Basic debug
export MSSQL_DEBUG=2  # Verbose debug
export MSSQL_DEBUG=3  # Trace level

# Then run tests
build/release/test/unittest "[sql]" --force-reload
```

### Running Tests with Verbose Output

```bash
# Show test progress
build/release/test/unittest "[sql]" --force-reload -d yes

# Show all output including passing tests
build/release/test/unittest "[sql]" --force-reload -s
```

---

## Kerberos Tests (spec 042)

Kerberos / Integrated Authentication tests run against a self-contained
docker-compose stack at `test/kerberos/` — no real Active Directory required.

### Quick start

```bash
cd test/kerberos
docker compose up -d --build         # multi-stage build, ~5 min first time
docker compose exec test-client /run-tests.sh
docker compose down -v               # -v clears the keytabs volume
```

The `/run-tests.sh` smoke driver:

1. `kinit testuser@EXAMPLE.COM` — acquires a TGT.
2. `klist` — shows the TGT.
3. ATTACH via `Trusted_Connection=yes` — pyodbc alias path.
4. ATTACH via explicit `authenticator=krb5` — go-mssqldb alias path.
5. `kdestroy` + ATTACH — negative case; expects the GSSAPI "no credentials" error.

### Stack components

| Service | Role |
|---|---|
| `kdc` | MIT Kerberos KDC, realm `EXAMPLE.COM`. Principals `testuser@EXAMPLE.COM` (password `testpass`) and `MSSQLSvc/sql.example.com:1433`. Exports the service keytab into the shared `keytabs` volume. |
| `sql` | Custom image extending `mcr.microsoft.com/mssql/server:2022-latest`. Pre-wires `mssql.conf` with the keytab path and runs `init.sql` once at startup (creates `TestDB`, `dbo.test`, and the `EXAMPLE.COM\testuser` login mapping). |
| `test-client` | Ubuntu + `krb5-user` + `libgssapi-krb5-2` + DuckDB CLI + the extension. Built via a **multi-stage Dockerfile** so the extension compiles inside Linux — works regardless of host OS. |

### SQLLogicTest files

Tagged `[kerberos]` and gated on `MSSQL_KERBEROS_TEST=1`:

```bash
# Inside the test-client container, after kinit:
MSSQL_KERBEROS_TEST=1 build/release/test/unittest "[kerberos]" --force-reload
```

| File | Validates |
|---|---|
| `test/sql/integrated_auth/parsing.test` | Parser surface — runs without the KDC stack (`[mssql]` group, no `[kerberos]` tag) |
| `test/sql/integrated_auth/krb5_basic.test` | End-to-end ATTACH via credential cache; both alias forms; URI form; mssql_scan raw query |

### Running interactively

For experimentation inside the test-client container:

```bash
docker compose exec test-client bash

# Inside the container:
kinit testuser@EXAMPLE.COM    # password: testpass
klist
duckdb --unsigned
> LOAD '/home/tester/mssql.duckdb_extension';
> ATTACH 'Server=sql.example.com,1433;Database=TestDB;Trusted_Connection=yes;Encrypt=yes;TrustServerCertificate=yes' AS k (TYPE mssql);
> SELECT * FROM k.dbo.test;
> DETACH k;
```

### Testing on WSL2 (Ubuntu under Windows)

Same as Linux — the docker stack works under WSL2 with Docker Desktop's WSL2
integration enabled. Two WSL2-specific gotchas:

1. **Clock skew after laptop sleep** — Kerberos rejects with `KRB5KRB_AP_ERR_SKEW`
   if drift exceeds 5 minutes. Install `chrony` or run `sudo hwclock -s`.
2. **No SSO with Windows logon** — WSL2's ccache is separate from Windows.
   `kinit` inside WSL2 even if Windows has a TGT.

See [Kerberos.md](../Kerberos.md#wsl2-ubuntu-under-windows) for the full WSL2 setup.

### Common Kerberos test failures

| Symptom | Cause | Fix |
|---|---|---|
| `TestDB' does not exist` on ATTACH | `init.sql` hasn't finished — healthcheck race | `docker compose ps` — wait for `sql` to be `healthy` (verifies TestDB exists, not just master) |
| `Server principal '...' not registered` | Keytab volume out of sync | `docker compose restart sql` to pick up freshly-exported keytab |
| `Clock skew too great` | Host clock drifted | Restart Docker Desktop or `docker compose down && docker compose up -d` |
| `Login failed for user 'EXAMPLE.COM\testuser'` | Kerberos succeeded but SQL Server login mapping missing | Re-run init.sql: `docker compose exec sql /opt/mssql-tools18/bin/sqlcmd -S localhost -U sa -P TestPassword1 -C -i /init/init.sql` |
| `extension is not a Linux ELF binary` at build time | Host-built `.duckdb_extension` accidentally COPY'd into the container | The Dockerfile is multi-stage on purpose — don't bypass the in-container build |
| Build OOM inside Docker (`cannot allocate memory`) | DuckDB compile needs ~4GB | The Dockerfile sets `CMAKE_BUILD_PARALLEL_LEVEL=2` to cap parallelism; if still failing, raise Docker Desktop's memory limit |

See `test/kerberos/README.md` for the full layout and additional troubleshooting.

---

## Version × Charset Matrix (local only)

`test/compat/mssql_version_matrix.sh` stands up one SQL Server container per
version and exercises **the extension** — `build/release/duckdb`, not `sqlcmd` —
against each.

**This is not part of `make test` or CI, deliberately.** It pulls roughly 8 GB
of images, and on Apple silicon four of the five run under amd64 emulation
(only `azure-sql-edge` publishes a native `linux/arm64`). Budget minutes per
version.

### When to run it

CI runs exactly one server version, so anything version-dependent is verified
against 2022 and nowhere else. Run this before merging a change that touches:

- **The LOGIN7 feature list or the login handshake.** A server that dislikes
  what the client advertises rejects the login with 18456 — indistinguishable
  from a wrong password. That has already shipped once: issue #225 found
  `UTF8_SUPPORT` carrying a data byte, which SQL Server 2022 tolerates and
  Azure SQL rejects.
- **The string decode path or collation handling.** UTF-8 collations and the
  `UTF8SUPPORT` feature both arrived in 2019; SQL Server 2017 has neither, and
  that branch is unreachable from the `.test` suite with a single-version
  container.
- **Anything that reads `sys.` catalog views**, whose shape moves between
  versions.

### Running it

**Needs bash 4 or newer.** macOS still ships bash **3.2** as `/bin/bash`, and it
cannot PARSE this script — it dies with `syntax error near unexpected token ';;'`
pointing at the last line of the file, before executing anything. Verified: bash
3.2 fails, bash 5 parses cleanly. A version guard inside the script would not
help, because the failure happens at parse time.

On macOS, either install a current bash (`brew install bash`, which puts it ahead
of `/bin/bash` in `PATH`) or run the script through a container:

```bash
docker run --rm -v "$PWD:/w" -v /var/run/docker.sock:/var/run/docker.sock \
  -w /w bash:5 bash test/compat/mssql_version_matrix.sh --versions 2022
```

```bash
make release                                    # the script exercises this build

# everything (2017, 2019, 2022, 2025, azure-sql-edge)
test/compat/mssql_version_matrix.sh

# a subset, on a chosen port, keeping the last container for hand-poking
test/compat/mssql_version_matrix.sh --versions 2017,2022 --port 14333 --keep

# machine-readable output, for diffing across runs
test/compat/mssql_version_matrix.sh --json /tmp/matrix.json
```

The default port is **14333, not 1433** — a development machine usually already
has something on the default port, and the script refuses to start if the port
is occupied.

### What it checks, per version

| check | why |
|---|---|
| Extension login succeeds | catches a version rejecting our LOGIN7 feature list |
| UTF-8 collation count | 0 on 2017, ~1553 on 2019+; drives what the rest can test |
| Round-trip, 4 storage shapes | `VARCHAR`+UTF-8 collation (raw bytes), `NVARCHAR` (UTF-16 batch decode), `VARCHAR`+DBCS collation and `VARCHAR`+CP1252 (both server-side `CAST`) |
| Wire bytes per row | ASCII / Cyrillic / CJK / astral, with `mssql_utf8_support` on and off |

The four width classes matter because the UTF-8 wire form is only smaller for
ASCII. At two bytes per character the two encodings tie, and for CJK UTF-8 is
larger than the UTF-16 it replaces.

The script degrades rather than failing when a server cannot support a check:
2017 reports `n/a` for the UTF-8 cases and says why. A genuine failure is
reported as `SEED_FAIL`, `LOGIN_FAIL`, `NO_SQLCMD`, `FAIL:` or `ERR:` and exits
non-zero — a "skip" and a "broken" must never look alike.

### Notes

- `sqlcmd` is not in a fixed place: 2017/2019 ship `/opt/mssql-tools/bin` and
  reject `-C`; 2022+ ship `/opt/mssql-tools18/bin` and require it; Azure SQL
  Edge ships none, so the script drives it from a `mssql-tools` sidecar sharing
  the container's network namespace. This is detected, not configured.
- Readiness polls the **service**, never the port. A published port can accept
  a TCP connection and still reset every byte, and SQL Server accepts
  connections before recovery finishes.

---

## User CLR Types (spec 093 T4)

`test/sql/types/clr_udt_raw_scan.test` reads two user CLR types: a raw `mssql_scan` as a `BLOB` of
their bytes, the catalog as their `ToString()` text. The types (`test/clr/TestTypes.cs`) are built into
an assembly by `test/clr/build.sh` in a .NET SDK container, which writes
`test/data/clr/mssql_test_udt.dll.hex`. The test deploys it with `CREATE ASSEMBLY … FROM 0x…`, trusted
by its SHA-512 (`sys.sp_add_trusted_assembly`). It turns the server's `clr enabled` on and needs
sysadmin, so it runs only with `MSSQL_TEST_CLR=1`:

```bash
test/clr/build.sh                               # once, or after TestTypes.cs changes
MSSQL_TEST_CLR=1 make integration-test          # or: MSSQL_TEST_CLR=1 build/release/test/unittest test/sql/types/clr_udt_raw_scan.test
```

SQL Server 2017 or later (`sp_add_trusted_assembly`). `clr enabled` is left on afterwards; everything
else the test creates is dropped.

## CI/CD Integration

### GitHub Actions Example

```yaml
name: Tests

on: [push, pull_request]

jobs:
  test:
    runs-on: ubuntu-latest

    services:
      sqlserver:
        image: mcr.microsoft.com/mssql/server:2022-latest
        env:
          ACCEPT_EULA: Y
          SA_PASSWORD: TestPassword1
        ports:
          - 1433:1433
        options: >-
          --health-cmd "/opt/mssql-tools18/bin/sqlcmd -S localhost -U sa -P TestPassword1 -C -Q 'SELECT 1'"
          --health-interval 10s
          --health-timeout 5s
          --health-retries 10

    steps:
      - uses: actions/checkout@v4
        with:
          submodules: recursive

      - name: Build
        run: make release

      - name: Initialize Test Database
        run: |
          docker exec sqlserver /opt/mssql-tools18/bin/sqlcmd \
            -S localhost -U sa -P TestPassword1 -C \
            -i /path/to/init.sql

      - name: Run Tests
        env:
          MSSQL_TEST_HOST: localhost
          MSSQL_TEST_PORT: 1433
          MSSQL_TEST_USER: sa
          MSSQL_TEST_PASS: TestPassword1
          MSSQL_TEST_DSN: "Server=localhost,1433;Database=master;User Id=sa;Password=TestPassword1;TrustServerCertificate=yes"
          MSSQL_TESTDB_DSN: "Server=localhost,1433;Database=TestDB;User Id=sa;Password=TestPassword1;TrustServerCertificate=yes"
        run: |
          build/release/test/unittest "[integration]" --force-reload
          build/release/test/unittest "[sql]" --force-reload
```

---

## Summary

1. **Setup**: `make docker-up` to start SQL Server
2. **Run all tests**: `make integration-test`
3. **Run specific tests**: Use `build/release/test/unittest` with filters
4. **Write new tests**: Follow SQLLogicTest format in `test/sql/` directory
5. **Cleanup**: `make docker-down` to stop SQL Server

For questions or issues, see the project's GitHub issues page.
