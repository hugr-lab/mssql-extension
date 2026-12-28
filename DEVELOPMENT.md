# MSSQL Extension Development Guide

This document covers building, testing, and contributing to the DuckDB MSSQL extension.

## Prerequisites

- CMake 3.21+
- Ninja build system
- C++17 compatible compiler (GCC 11+, Clang 14+, MSVC 2022+)
- Git
- Docker (for SQL Server test environment and Linux CI testing)
- vcpkg (for TLS support in loadable extension)

## Quick Start

```bash
# Clone with submodules
git clone --recurse-submodules <repository-url>
cd mssql-extension

# Build release version (static extension, no TLS)
make

# Build debug version
make debug

# Run unit tests
make test
```

## Build System

### Makefile Targets

| Target                   | Description                                       |
| ------------------------ | ------------------------------------------------- |
| `make` / `make release`  | Build optimized release version                   |
| `make debug`             | Build with debug symbols                          |
| `make clean`             | Remove all build artifacts                        |
| `make test`              | Run unit tests (no SQL Server required)           |
| `make integration-test`  | Run integration tests (requires SQL Server)       |
| `make test-all`          | Run all tests (unit + integration)                |
| `make test-debug`        | Run tests with debug build                        |
| `make test-simple-query` | Run C++ simple query test                         |
| `make docker-up`         | Start SQL Server test container                   |
| `make docker-down`       | Stop SQL Server test container                    |
| `make docker-status`     | Check SQL Server container status                 |
| `make vcpkg-setup`       | Bootstrap vcpkg (required for TLS support)        |
| `make joern-cpg`         | Build a Joern CPG of the parsing surface (`joern/README.md`) |
| `make joern-scan`        | Run the Joern query suite over that CPG           |
| `make joern-shell`       | Open the Joern REPL on that CPG                   |
| `make help`              | Show all available targets                        |

### Build Outputs

| Output | Path | Description |
| ------ | ---- | ----------- |
| DuckDB CLI | `build/release/duckdb` | DuckDB with extension statically linked |
| Static Extension | `build/release/extension/mssql/libmssql_extension.a` | For embedding |
| Loadable Extension | `build/release/extension/mssql/mssql.duckdb_extension` | Dynamic loading |

### TLS Support

The extension uses OpenSSL for TLS support. Both static and loadable builds include full TLS support:

| Build Type | TLS Support | Use Case |
| ---------- | ----------- | -------- |
| Static     | Yes (OpenSSL via vcpkg) | CLI development, embedded DuckDB |
| Loadable   | Yes (OpenSSL via vcpkg) | Production with encrypted connections |

OpenSSL is statically linked and symbol visibility is controlled to prevent conflicts with other libraries.

### Building with TLS

TLS support is automatically included when building with vcpkg:

```bash
# Bootstrap vcpkg (if not already installed)
git clone https://github.com/microsoft/vcpkg.git
./vcpkg/bootstrap-vcpkg.sh

# Build with vcpkg (using make)
make

# Or build manually with CMake
mkdir -p build/release && cd build/release
cmake -G "Ninja" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$(pwd)/../../vcpkg/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_MANIFEST_DIR="$(pwd)/../.." \
  -DDUCKDB_EXTENSION_CONFIGS="$(pwd)/../../extension_config.cmake" \
  ../../duckdb
cmake --build . --config Release
```

## Testing

### Local Development Environment

Start SQL Server for integration tests:

```bash
# Start SQL Server container
docker compose -f docker/docker-compose.yml up -d

# Wait for initialization
docker compose -f docker/docker-compose.yml logs -f sqlserver

# Stop when done
docker compose -f docker/docker-compose.yml down
```

Default credentials:
- Host: `localhost`
- Port: `1433`
- User: `sa`
- Password: `TestPassword1`

### Running Tests

```bash
# Unit tests (no SQL Server required)
make test

# Integration tests (requires SQL Server running)
make docker-up
make integration-test

# All tests
make test-all

# See docs/TESTING.md for comprehensive testing guide
```

### Manual Testing

```bash
# Load extension in DuckDB CLI (static build)
./build/release/duckdb

# Load extension dynamically (with TLS)
duckdb --unsigned -c "LOAD 'build/release/extension/mssql/mssql.duckdb_extension';"
```

## Static Analysis and Fuzzing

Two self-contained lanes, each documented in its own directory and neither wired
into per-PR CI except where noted:

- **`fuzz/`** — libFuzzer/AFL++ harnesses over the TDS parsers under ASan+UBSan,
  plus the ClusterFuzzLite regression gate that *does* run per PR. See
  [`fuzz/README.md`](fuzz/README.md).
- **`joern/`** — [Joern](https://joern.io) CPG queries over the same parsing
  surface: length arithmetic that can wrap or truncate, byte-buffer reads with no
  bounds guard, allocations sized by a declared length, credentials in log
  messages, and which parsing methods no fuzz harness can reach. Needs only
  `brew install joern` — it compiles nothing. See
  [`joern/README.md`](joern/README.md).

```bash
make joern-cpg && make joern-scan      # report in joern/out/report-tds.md
```

## Linux CI Build (Docker)

To test your changes against the exact CI environment (Ubuntu 22.04, GCC, DuckDB nightly):

### Build Docker Image

```bash
docker compose -f docker/docker-compose.linux-ci.yml build build
```

### Run Linux Build

```bash
docker compose -f docker/docker-compose.linux-ci.yml run --rm build
```

This will:
1. Fetch DuckDB v1.4.3 (stable release)
2. Auto-detect DuckDB API version
3. Build DuckDB CLI (static extension with TLS)
4. Build loadable extension with full TLS support
5. Build with GCC (same as GitHub Actions)

### Run Lint Check

```bash
docker compose -f docker/docker-compose.linux-ci.yml run --rm lint
```

### Run Integration Tests

```bash
# Start SQL Server first
docker compose -f docker/docker-compose.linux-ci.yml up -d sqlserver

# Wait for it to be healthy, then run tests
docker compose -f docker/docker-compose.linux-ci.yml run --rm test
```

### Clean Up

```bash
docker compose -f docker/docker-compose.linux-ci.yml down -v
```

### Build Targets

The Docker CI builds the following targets:

| Target | Description |
| ------ | ----------- |
| `duckdb` | DuckDB CLI with statically linked extension (with TLS) |
| `mssql_loadable_extension` | Loadable extension with full TLS support |

Both builds use OpenSSL for TLS support. Symbol visibility is controlled using version scripts (Linux) or exported_symbols_list (macOS) to prevent runtime conflicts when dynamically loaded.

## DuckDB API Compatibility

The extension supports both DuckDB stable (1.4.x) and nightly (main) APIs through automatic detection at CMake configure time:

| DuckDB Version | API | Detection |
| -------------- | --- | --------- |
| 1.4.x (stable) | `GetData` | Auto-detected |
| main (nightly) | `GetDataInternal` | Auto-detected |

CMake automatically detects which API to use by checking the DuckDB headers. No manual configuration is needed.

### How It Works

CMake detects the API version by checking for `GetDataInternal` in the DuckDB headers, then sets the appropriate compile definition. The compatibility is handled via `src/include/mssql_compat.hpp`:

```cpp
#ifdef MSSQL_DUCKDB_NIGHTLY
#define MSSQL_GETDATA_METHOD GetDataInternal
#else
#define MSSQL_GETDATA_METHOD GetData
#endif
```

## IDE Configuration

### VS Code

1. Open the project folder in VS Code
2. Install recommended extensions when prompted
3. Use `Cmd+Shift+B` (macOS) or `Ctrl+Shift+B` (Windows/Linux) to build
4. Use `F5` to debug with DuckDB shell

Recommended extensions:
- C/C++ (Microsoft)
- CMake Tools
- clangd (optional, for better IntelliSense)

### CLion

1. Open the project as a CMake project
2. Set CMake options: `-DCMAKE_BUILD_TYPE=Debug`
3. Select the `duckdb` target to run with the extension
4. Build and debug normally

## Code Style

- Use clang-format (version 14) for C++ formatting
- Run `find src -name '*.cpp' -o -name '*.hpp' | xargs clang-format -i` before committing
- The CI will reject PRs that don't pass lint

## Naming Conventions

### Files

| Pattern | Example | Usage |
|---------|---------|-------|
| `mssql_<component>.cpp` | `mssql_catalog.cpp` | Extension modules |
| `tds_<component>.cpp` | `tds_connection.cpp` | TDS protocol modules |
| `<encoding>_encoding.cpp` | `datetime_encoding.cpp` | Type encoding |
| `test_<component>.cpp` | `test_batch_builder.cpp` | C++ unit tests |
| `<feature>_<scenario>.test` | `update_scalar_pk.test` | SQL integration tests |

Headers mirror source layout under `src/include/`.

### C++ Naming

| Element | Convention | Example |
|---------|-----------|---------|
| Classes | PascalCase (see prefix rule below) | `MSSQLCatalog`, `ConnectionProvider` |
| Structs (data) | PascalCase + Info/Metadata/Config suffix | `ColumnInfo`, `PoolStatistics` |
| Methods | PascalCase (DuckDB style) | `GetConnection()`, `ExecuteBatch()` |
| Boolean methods | `Is*()` / `Has*()` | `IsAlive()`, `HasPinnedConnection()` |
| Member variables | `snake_case_` (trailing underscore) | `connection_pool_`, `schema_mutex_` |
| Local variables | `snake_case` | `row_count`, `schema_name` |
| Constants | `constexpr` UPPER_SNAKE_CASE | `TDS_VERSION_7_4`, `TDS_HEADER_SIZE` |
| Enums | `enum class` with PascalCase values | `ConnectionState::Idle` |
| Namespaces | `duckdb`, `duckdb::tds`, `duckdb::mssql` | — |

### Namespace Prefix Rule

Types and functions in the **common `duckdb` namespace** (e.g., `duckdb`, `duckdb::encoding`) **must** have the `MSSQL` or `Tds` prefix to avoid name collisions. Types in **extension-specific namespaces** (`duckdb::mssql`, `duckdb::tds`, `duckdb::tds::tls`) **must not** have a prefix — the namespace already provides scoping.

| Namespace | Prefix Required | Examples |
|-----------|----------------|---------|
| `duckdb` | Yes (`MSSQL`/`Tds`) | `MSSQLCatalog`, `MSSQLTransaction`, `TdsConnection` |
| `duckdb::mssql` | No | `ConnectionProvider`, `InsertConfig` |
| `duckdb::tds` | No | `Connection`, `Socket`, `PacketType` |
| `duckdb::tds::tls` | No | `TlsContext`, `TlsBio` |

### Test Naming

- SQL test groups: `[sql]`, `[mssql]`, `[integration]`, `[transaction]`, `[dml]`
- SQL test context names: unique per file, prefixed by operation (e.g., `txtest`, `mssql_upd_scalar`)
- Test tables: PascalCase (`TestSimplePK`, `TxTestOrders`)

## Project Structure

```
src/
├── include/           # Header files (mirrors src/ layout)
│   ├── catalog/       # DuckDB catalog integration
│   ├── connection/    # Connection pooling, settings
│   ├── dml/           # DML operations (INSERT, UPDATE, DELETE)
│   │   ├── insert/
│   │   ├── update/
│   │   └── delete/
│   ├── query/         # Query execution
│   ├── table_scan/    # Table scan and filter pushdown
│   └── tds/           # TDS protocol implementation
├── catalog/           # Catalog, schema, table entries, transactions
├── connection/        # Connection pooling, provider, settings
├── dml/               # DML operations
│   ├── insert/        # INSERT operators and batching
│   ├── update/        # UPDATE operators (rowid-based)
│   └── delete/        # DELETE operators (rowid-based)
├── query/             # Query execution and result streaming
├── table_scan/        # Table scan and filter encoding
└── tds/               # TDS protocol
    ├── encoding/      # Type encoding/decoding (datetime, decimal, GUID, UTF-16)
    └── tls/           # TLS implementation (OpenSSL)

test/
├── sql/
│   ├── attach/            # ATTACH/DETACH and validation tests
│   ├── catalog/           # Catalog integration (DDL, filters, types)
│   ├── dml/               # UPDATE and DELETE tests
│   ├── insert/            # INSERT tests
│   ├── integration/       # Core integration tests (pool, TLS, large data)
│   ├── query/             # Query-level tests
│   ├── rowid/             # Rowid pseudo-column tests
│   ├── tds_connection/    # TDS protocol tests
│   └── transaction/       # Transaction management tests
└── cpp/                   # C++ unit tests (no SQL Server required)

docs/                      # Architecture documentation
├── architecture.md        # System overview and component diagram
├── catalog-integration.md # Catalog, schema, table metadata
├── connection-management.md # Connection pool and provider
├── query-execution.md     # Query execution and DML pipelines
├── tds-protocol.md        # TDS protocol layer
├── transactions.md        # Transaction management
└── type-mapping.md        # SQL Server ↔ DuckDB type mapping

docker/
├── docker-compose.yml          # Local SQL Server for development
├── docker-compose.linux-ci.yml # Linux CI build environment
├── Dockerfile.build            # Ubuntu 22.04 build image
└── init/                       # SQL Server init scripts
```

## Contributing

1. Fork the repository
2. Create a feature branch
3. Make your changes
4. Run lint: `find src -name '*.cpp' -o -name '*.hpp' | xargs clang-format -i`
5. Test locally with Docker CI: `docker compose -f docker/docker-compose.linux-ci.yml run --rm build`
6. Push and create a PR

## Debugging

### Enable Debug Output

```bash
# TDS protocol debugging
export MSSQL_DEBUG=1
./build/debug/duckdb
```

### DML Debugging

```bash
# Debug DML operations (INSERT, UPDATE, DELETE)
export MSSQL_DML_DEBUG=1
./build/debug/duckdb

# This will output:
# - Generated SQL statements
# - Batch sizes and parameter counts
# - Execution timing
# - rowid values for UPDATE/DELETE targeting
```

### TLS Debugging

```bash
# Verbose TLS handshake
export MSSQL_DEBUG=1
# Then run queries with use_encrypt=true
```

### GDB/LLDB

```bash
# Debug build
make debug

# Run with debugger
lldb ./build/debug/duckdb
# or
gdb ./build/debug/duckdb
```

### DML Component Debugging Tips

When debugging DML operations:

1. **INSERT issues**: Check `src/dml/insert/mssql_insert_executor.cpp` - the batch builder and statement generator
2. **UPDATE/DELETE issues**: Check `src/dml/update/` or `src/dml/delete/` - ensure rowid column is properly positioned
3. **Value serialization**: Check `src/dml/insert/mssql_value_serializer.cpp` for type → T-SQL literal conversion
4. **Column ordering**: Ensure INSERT columns are in statement order, not table order (see `src/catalog/mssql_catalog.cpp`)

## Release Process

1. Update version in relevant files
2. Create PR with changes
3. Merge to main
4. CI builds and tests on all platforms
5. Tag release creates GitHub release with artifacts

## Download Metrics Automation (PR #156)

The README's badges, latest published version, and download-trend chart are
maintained by a bot — do not edit those regions by hand.

### How it works

`scripts/update_download_metrics.py` dogfoods DuckDB itself (`httpfs` +
`read_json`) to query the [Community Extensions download metrics](https://duckdb.org/community_extensions/download_metrics)
endpoints:

- `downloads-last-week.json` — rolling 7-day download count per extension
- `download-stats-weekly/{year}/{week}.json` — the same snapshot archived per
  ISO week (the time series; an unpublished current week 404s and is skipped)

It renders a self-contained SVG (no JS) and, when run without arguments, also
rewrites two managed regions in `README.md`:

| Region markers | Content |
|---|---|
| `<!-- METRICS-BADGES:START/END -->` | Badge row above the title (CI, DuckDB version, release, downloads/week, license, stars) |
| `<!-- METRICS-CHART:START/END -->` | Chart heading, the Pages-hosted chart image, link to the interactive page |

Anything outside the markers is never touched; the script is idempotent
(re-runs produce no diff).

**Neither region carries a number that goes stale.** The downloads figure is a
dynamic shields badge and the chart is an image fetched from Pages, so both stay
current without anyone committing anything. That is deliberate: `main` is a
protected branch, so a scheduled job *cannot* push to it — the weekly refresh
used to fail every Monday with `GH006: Protected branch update failed`.

Run the script by hand only when the badge row or the chart section itself
changes; the weekly workflow uses `--svg-only`, which writes the chart and
touches nothing else.

### Workflows

- `.github/workflows/pages.yml` — weekly cron (Mon 06:17 UTC), pushes to `main`
  touching `web/` or the metrics script, and `workflow_dispatch`. Installs the
  DuckDB CLI, renders the chart with `--svg-only`, and deploys `web/` plus that
  image to GitHub Pages: the interactive DuckDB-Wasm chart at
  <https://hugr-lab.github.io/mssql-extension/metrics/> and the static one at
  `/download-metrics.svg` (the README embeds the hugr-lab.com copy). The CLI download is **pinned
  by version and sha256** — when bumping, update `DUCKDB_VERSION` and
  `DUCKDB_SHA256` together in the same `env:` block. The workflow holds
  `contents: read`; nothing here can write to the repository.

### Running locally

```bash
# Needs a DuckDB CLI: $DUCKDB_BIN, ./build/release/duckdb, or PATH
python3 scripts/update_download_metrics.py

# Preview the interactive page
python3 -m http.server -d web 8765   # then open http://localhost:8765/
```
