<!-- METRICS-BADGES:START -->

[![CI](https://github.com/hugr-lab/mssql-extension/actions/workflows/ci.yml/badge.svg)](https://github.com/hugr-lab/mssql-extension/actions/workflows/ci.yml)
[![DuckDB](https://img.shields.io/static/v1?label=duckdb&message=v2.0&color=blue)](https://github.com/duckdb/duckdb/releases)
[![Latest release](https://img.shields.io/github/v/release/hugr-lab/mssql-extension?label=release&color=blue)](https://github.com/hugr-lab/mssql-extension/releases/latest)
[![Community downloads per week](https://img.shields.io/badge/dynamic/json?url=https%3A%2F%2Fcommunity-extensions.duckdb.org%2Fdownloads-last-week.json&query=%24.mssql&label=downloads%2Fweek&color=brightgreen)](https://duckdb.org/community_extensions/download_metrics)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![GitHub stars](https://img.shields.io/github/stars/hugr-lab/mssql-extension?style=flat&color=informational)](https://github.com/hugr-lab/mssql-extension/stargazers)

<!-- METRICS-BADGES:END -->

# DuckDB MSSQL Extension

A DuckDB extension for connecting to Microsoft SQL Server databases using native TDS protocol - no ODBC, JDBC, or external drivers required.

<!-- METRICS-CHART:START -->

### 📈 Community Extension Downloads

[![Weekly downloads of the mssql DuckDB community extension](https://hugr-lab.com/docs/mssql-extension/download-metrics.svg)](https://duckdb.org/community_extensions/download_metrics)

📊 **[Interactive chart](https://hugr-lab.github.io/mssql-extension/metrics/)** — queried live in your browser with DuckDB-Wasm.

> Regenerated weekly and served from GitHub Pages, so it stays current without a commit. Counts are a Cloudflare estimate of `INSTALL mssql FROM community` events, aggregated across DuckDB versions and platforms. Source: [DuckDB Community Extensions download metrics](https://duckdb.org/community_extensions/download_metrics).

<!-- METRICS-CHART:END -->

> **Experimental**: This extension is under active development. APIs and behavior may change between releases. We welcome contributions, bug reports, and testing feedback!


## Documentation

**Full documentation lives at [hugr-lab.com/docs/mssql-extension](https://hugr-lab.com/docs/mssql-extension/)** —
connections and authentication (SQL, Azure AD / Entra ID, Kerberos, Windows SSPI),
catalog integration, query pushdown, bulk loading over BCP, DML, transactions,
the complete settings reference, and performance tuning.

Quick pointers:

| | |
|---|---|
| [Getting Started](https://hugr-lab.com/docs/mssql-extension/getting-started/) | install, ATTACH, first queries |
| [Connections & Auth](https://hugr-lab.com/docs/mssql-extension/connection/) | connection strings, secrets, Azure AD, Kerberos |
| [Writing Data](https://hugr-lab.com/docs/mssql-extension/writing/copy/) | COPY (bulk load), CTAS, INSERT/UPDATE/DELETE |
| [Backup Files](https://hugr-lab.com/docs/mssql-extension/next/backups/) | query `.bak` and `.trn` files without SQL Server |
| [Continuous access to backups](https://hugr-lab.com/docs/mssql-extension/next/backups/continuous-access/) | a folder of full, differential and log backups as a live catalog |
| [Backups into DuckLake](https://hugr-lab.com/docs/mssql-extension/next/backups/ducklake-import/) | keep a DuckLake in step with a database from its backups |
| [Settings Reference](https://hugr-lab.com/docs/mssql-extension/reference/settings/) | every `mssql_*` setting with defaults |
| [Troubleshooting](https://hugr-lab.com/docs/mssql-extension/reference/troubleshooting/) | common errors and limitations |
| [Articles](https://hugr-lab.com/docs/mssql-extension/articles/) | Medium deep dives on design and performance |

Contributor docs stay in the repository: [DATAMODEL.md](DATAMODEL.md) (layered
architecture), [docs/](docs/) (internals), [docs/TESTING.md](docs/TESTING.md),
[CLAUDE.md](CLAUDE.md) (development guidelines).

## Features

- Native TDS protocol implementation (no external dependencies)
- Stream query results directly into DuckDB without buffering
- Full DuckDB catalog integration with three-part naming and lazy metadata loading
- **Filter pushdown**: `WHERE` clauses are translated to T-SQL and evaluated by SQL Server, including mapped functions (`year`, `lower`, `LIKE` patterns, arithmetic). Anything the translator declines is applied locally instead — with the string-comparison caveat below
- **Code-page text arrives as UTF-8, converted on the client**: a single-byte code page travels as one byte a character and costs the server no conversion, a raw `mssql_scan` is correct on every code page ([types](https://hugr-lab.com/docs/mssql-extension/next/reading/types/))
- **Remote pushdown** (on by default): a SELECT over one attached database with a join, an aggregate, `DISTINCT`, `ORDER BY` or `LIMIT` — joins, aggregates, `GROUP BY` / `HAVING`, window functions and `QUALIFY`, subqueries, CTEs, `ORDER BY` / `LIMIT` — runs on SQL Server as one T-SQL statement, so only its result crosses the wire; `EXPLAIN` shows the T-SQL. What has no exact T-SQL form stays in DuckDB. **String `GROUP BY` / `DISTINCT` / join keys then follow the column's collation** — see the note below
- **SQL Server 2025 `vector(n)` as `FLOAT[n]`**, read from its bytes (VECTORSUPPORT) and written on every path, COPY and CTAS included ([types](https://hugr-lab.com/docs/mssql-extension/next/reading/types/))
- Row-count estimates reported to the DuckDB optimizer, so join order around an MSSQL scan is planned rather than guessed
- Row identity (`rowid`) for tables with a primary key or a usable unique index, which is what `UPDATE`/`DELETE` target rows by
- Connection pooling with configurable limits and automatic session reset
- TLS with the server certificate verified by default; `Encrypt`, `TrustServerCertificate` and `HostNameInCertificate` follow the Microsoft drivers, with three refusals where the drivers would connect: `Encrypt=Optional`, an unknown `Encrypt` word, and `TrustServerCertificate=true` beside `Encrypt=Strict`. One difference goes the other way: `Encrypt=false` means no TLS at all, the login included, where the drivers' `false` still encrypts the login
- TDS 8.0 strict encryption (`Encrypt=Strict`, SQL Server 2022+), pinning the server's certificate (`ServerCertificate`), and a post-quantum key exchange policy (`TlsKeyExchange=pq`, which needs a server whose TLS library has ML-KEM; no SQL Server image ships one yet); `mssql_pool_stats()` shows what each connection negotiated ([TLS](https://hugr-lab.com/docs/mssql-extension/next/connection/#tlsssl-configuration))
- Full DML support: INSERT (with RETURNING), UPDATE, DELETE — every statement atomic; an INSERT above 1000 rows loads through the BCP protocol
- CREATE TABLE AS SELECT (CTAS) with streaming and type mapping
- High-performance COPY TO via TDS BulkLoadBCP protocol
- Transaction support: BEGIN/COMMIT/ROLLBACK with connection pinning
- Multi-statement SQL batches via `mssql_scan()` (e.g., temp table workflows)
- DuckDB secret management for secure credential storage
- [Azure AD authentication](AZURE.md) (service principal, managed identity of a VM, CLI, interactive device code flow)
- [Kerberos / Windows SSPI integrated authentication](Kerberos.md) — POSIX (`kinit` / keytab / raw credentials) and Windows (current logon session via `secur32.dll`)
- Custom `Application Name` propagated to SQL Server `APP_NAME()` / `sys.dm_exec_sessions.program_name`
- ATTACH-time credential validation (opt-out via `lazy_validation true`)
- **SQL Server backup files without SQL Server**: `mssql_backup_info('/backups/db.bak')` reports what `RESTORE HEADERONLY` / `LABELONLY` / `FILELISTONLY` do, read from the file alone through DuckDB's file system (local, `s3://`, `https://`) — full, differential and log backups, compressed (`MS_XPRESS`, `ZSTD`) and striped, encrypted (`WITH ENCRYPTION`) and of TDE databases (the certificate's key given as an `mssql_backup_key` secret); compared with `RESTORE`'s own answers on SQL Server 2025 samples in CI, and on each version's backups from 2017 to 2025 when the oracle lane runs (encrypted and TDE backups: measured on 2019, 2022 and 2025, not yet in the lane). `mssql_backup_tables` / `mssql_backup_views` list a full backup's tables (columns, types) and views, `mssql_backup_catalog` its system base tables as stored, and `mssql_backup_scan` reads a table's rows — values stored off row (`text` / `ntext` / `image`, long MAX values, row-overflow) included — in parallel, compared with `RESTORE` table by table; a backup taken under writes says which tables differ from a `RESTORE` (`fuzzy_status`), and `mssql_backup_transactions` / `mssql_backup_transaction_records` read the log it carries ([backup files](https://hugr-lab.com/docs/mssql-extension/next/backups/))
- **Experimental**: ORDER BY pushdown to SQL Server (opt-in via `mssql_order_pushdown` setting)

> **A note on string comparisons.** A pushed predicate is evaluated by SQL
> Server, so it follows the **column's collation**, not DuckDB's byte
> comparison: on a case-insensitive collation `WHERE name = 'abc'` matches
> `'ABC'` — the same answer SSMS gives. With remote pushdown (on by default)
> the same holds for **`GROUP BY`, `DISTINCT`, `count(DISTINCT …)`, join keys,
> `PARTITION BY` and a nested `UNION`'s deduplication**, which used to run in DuckDB:
> on `SQL_Latin1_General_CP1_CI_AS`, SQL Server's installation default, `'a'`
> and `'A'` are one group. `SET mssql_remote_pushdown = false;` (for the
> session), or the ATTACH option `remote_pushdown false`, keeps DuckDB's
> equality for those. The predicate rule applies to
> `UPDATE` and `DELETE` too, where it changes which rows are *modified*. It
> also means a predicate that pushes and the same predicate evaluated locally can disagree
> on a case-insensitive column ([#272](https://github.com/hugr-lab/mssql-extension/issues/272)).
> See [Remote Pushdown](https://hugr-lab.com/docs/mssql-extension/reading/queries/#remote-pushdown-whole-statements)
> and [String comparisons and collation](https://hugr-lab.com/docs/mssql-extension/writing/dml/#collation).


## Quick Start

### Prerequisites

- DuckDB 2.0 (DuckDB 1.5.x: the extension's 0.2.x releases; DuckDB 1.4.x: 0.1.17)
- SQL Server 2019 or later accessible on network (tested in CI on 2022 and 2025). Older versions back to SQL Server
  2012 speak the same protocol (TDS 7.4) and may work, but they are not tested or supported; SQL Server 2012 to 2016
  are past the end of Microsoft's support as well.

### Step 1: Install Extension

```sql
INSTALL mssql FROM community;
LOAD mssql;
```

Release candidates come from Hugr Lab's own repository: [how to install one](https://hugr-lab.com/docs/mssql-extension/next/getting-started/#release-candidates).

### Step 2: Connect to SQL Server

#### Option A: Using a Secret (Recommended)

```sql
CREATE SECRET my_sqlserver (
    TYPE mssql,
    host 'localhost',
    port 1433,
    database 'master',
    user 'sa',
    password 'YourPassword123',
    trust_server_certificate true  -- a self-signed certificate (the docker image); drop it for a trusted one
);

ATTACH '' AS sqlserver (TYPE mssql, SECRET my_sqlserver);
```

#### Option B: Using Connection String

```sql
ATTACH 'Server=localhost,1433;Database=master;User Id=sa;Password=YourPassword123;TrustServerCertificate=yes'
    AS sqlserver (TYPE mssql);
```

### Step 3: Query Data

```sql
-- List schemas
SELECT schema_name FROM duckdb_schemas() WHERE database_name = 'sqlserver';

-- List tables in dbo schema
SELECT table_name FROM duckdb_tables() WHERE database_name = 'sqlserver' AND schema_name = 'dbo';

-- Query a table
FROM sqlserver.dbo.my_table LIMIT 10;
```

### Step 4: Disconnect

```sql
DETACH sqlserver;
DROP SECRET my_sqlserver;
```


## Support MSSQL Extension

MSSQL Extension is an open-source DuckDB extension maintained in spare time.

If it helps you or your organization, consider sponsoring its development through GitHub Sponsors.

Your support helps fund maintenance, bug fixes, testing, and new features.


## Contributing

Issues and pull requests are welcome. Build and test instructions:
[Development](https://hugr-lab.com/docs/mssql-extension/development/) ·
[docs/TESTING.md](docs/TESTING.md).

## Third-Party Licenses

The hugr-lab/mssql-extension release binaries statically link the
following third-party components:

- **OpenSSL** (TLS / cryptography), licensed under the Apache
  License, Version 2.0. © The OpenSSL Project Authors and
  contributors. Version pinned via `vcpkg.json`.
  License text: [LICENSES/openssl-LICENSE.txt](LICENSES/openssl-LICENSE.txt)
- The **simdutf** library (Unicode transcoding via SIMD), used
  under the MIT License option of its dual Apache-2.0/MIT
  licensing. © Daniel Lemire and simdutf contributors.
  License text: [LICENSES/simdutf-LICENSE-MIT.txt](LICENSES/simdutf-LICENSE-MIT.txt)
- **Zstandard (zstd)** (decompressing `ZSTD`-compressed SQL Server
  backups), used under the BSD License option of its dual BSD/GPLv2
  licensing. © Meta Platforms, Inc. and affiliates. Version pinned via
  `vcpkg.json`.
  License text: [LICENSES/zstd-LICENSE-BSD.txt](LICENSES/zstd-LICENSE-BSD.txt)
- The **libdeflate** library (decompressing `QAT_DEFLATE`-compressed
  SQL Server backups), used under the MIT License. © Eric Biggers and
  contributors. Version pinned via `vcpkg.json`.
  License text: [LICENSES/libdeflate-LICENSE-MIT.txt](LICENSES/libdeflate-LICENSE-MIT.txt)

## License

This project is licensed under the MIT License. See the [LICENSE](LICENSE) file for details.
