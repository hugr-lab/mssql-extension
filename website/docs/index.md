---
title: Overview
sidebar_position: 1
slug: /
---

# DuckDB MSSQL Extension

[![GitHub stars](https://img.shields.io/github/stars/hugr-lab/mssql-extension?style=social)](https://github.com/hugr-lab/mssql-extension)
[![GitHub release](https://img.shields.io/github/v/release/hugr-lab/mssql-extension)](https://github.com/hugr-lab/mssql-extension/releases)
[![DuckDB Community Extension](https://img.shields.io/badge/DuckDB-community%20extension-fff100)](https://duckdb.org/community_extensions/extensions/mssql.html)
[![License](https://img.shields.io/github/license/hugr-lab/mssql-extension)](https://github.com/hugr-lab/mssql-extension/blob/main/LICENSE)


Connect DuckDB to Microsoft SQL Server, Azure SQL and Microsoft Fabric over a
**native implementation of its protocol** (TDS 7.4 and 8.0) — no ODBC, no JDBC, no
FreeTDS. Attach a database and it becomes a DuckDB catalog: whole queries run on
the server where they can, results stream back, large loads go through the bulk
load protocol, and there is full DML and transactions. Or attach its **backup files**,
and query them with no SQL Server at all.

```sql
INSTALL mssql FROM community;
LOAD mssql;

ATTACH 'Server=localhost;Database=AdventureWorks;User Id=sa;Password=...;TrustServerCertificate=yes' AS mssql (TYPE mssql);
SELECT * FROM mssql.dbo.SalesOrderHeader LIMIT 10;

-- a backup, with no server
ATTACH '/backups/sales_full.bak' AS bk (TYPE mssql_backup);
SELECT * FROM bk.dbo.orders LIMIT 10;
```

→ **[Getting Started](./getting-started.md)** · **[SQL Server Backups](./backups/index.md)** · **[Settings Reference](./reference/settings.md)** · **[Download metrics](https://hugr-lab.github.io/mssql-extension/metrics/)**

## Community Extension Downloads

[![Weekly downloads of the mssql DuckDB community extension](/download-metrics.svg)](https://duckdb.org/community_extensions/download_metrics)

📊 **[Interactive chart](https://hugr-lab.github.io/mssql-extension/metrics/)** — queried live in your browser with DuckDB-Wasm. Regenerated weekly; counts are a Cloudflare estimate of `INSTALL mssql FROM community` events across DuckDB versions and platforms.

## Features

### SQL Server backups, without SQL Server

- [Read `.bak` and `.trn` files](./backups/index.md) as a read-only catalog, from a disk, S3, Azure Blob Storage or HTTPS: full and partial backups, and differentials and logs together with their full; striped, compressed, [encrypted](./backups/encryption.md) and of TDE databases, with rowstore, columnstore and memory-optimized tables
- [A folder of backups as a history](./backups/history.md): `AT (VERSION => …)` and `AT (TIMESTAMP => …)` read a past state, with `recovery true` as `RESTORE` gives it, and [new backups are taken in by themselves](./backups/continuous-access.md)
- [What changed between two backups](./backups/changes.md): a table's rows and the schema
- [A DuckLake kept in step with a database](./backups/ducklake-import.md) from its backups, a snapshot each

### SQL Server, Azure SQL and Microsoft Fabric

- Native TDS protocol implementation (no external dependencies)
- Stream query results directly into DuckDB without buffering
- Full DuckDB catalog integration with three-part naming and lazy metadata loading
- Row identity (`rowid`) for tables with a primary key or a usable unique index
- Connection pooling with configurable limits and automatic session reset
- TLS with the server certificate verified by default; `Encrypt`, `TrustServerCertificate` and `HostNameInCertificate` follow the Microsoft drivers, with the differences [listed here](connection/index.md#tlsssl-configuration) (`Encrypt=false` sends no TLS at all; `Encrypt=Optional` and `TrustServerCertificate=true` beside `Encrypt=Strict` are refused)
- TDS 8.0 strict encryption (`Encrypt=Strict`), certificate pinning (`ServerCertificate`) and a post-quantum key exchange policy (`TlsKeyExchange=pq`)
- Full DML support: INSERT, UPDATE and DELETE, with RETURNING, and [MERGE INTO](./writing/dml.md#merge-into)
- [Types](./reading/types.md): SQL Server 2025's `vector` as `FLOAT[n]` and `json` as `JSON`, `sql_variant` as `VARIANT`, `geometry` / `geography` as `GEOMETRY`, `hierarchyid` as text
- CREATE TABLE AS SELECT (CTAS) with streaming and type mapping
- High-performance COPY TO via TDS BulkLoadBCP protocol
- Transaction support: BEGIN/COMMIT/ROLLBACK with connection pinning
- Multi-statement SQL batches via `mssql_scan()` (e.g., temp table workflows)
- DuckDB secret management for secure credential storage
- [Azure AD authentication](./connection/azure.md) (service principal, managed identity, workload identity, CLI, interactive device code flow)
- [Kerberos / Windows SSPI integrated authentication](./connection/kerberos.md) — POSIX (`kinit` / keytab / raw credentials) and Windows (current logon session via `secur32.dll`)
- Custom `Application Name` propagated to SQL Server `APP_NAME()` / `sys.dm_exec_sessions.program_name`
- ATTACH-time credential validation (opt-out via `lazy_validation true`)
- **Remote pushdown** (on by default): joins, aggregates, window functions, subqueries and CTEs over one attached database run on SQL Server as one statement — see [Remote Pushdown](reading/queries.md#remote-pushdown-whole-statements)
- **Experimental**: ORDER BY pushdown to SQL Server (opt-in via `mssql_order_pushdown` setting)


## Platform Support

| Platform | Status | Notes |
|----------|--------|-------|
| macOS ARM64 | Primary development | Active development and testing |
| Linux x86_64 | CI-validated | Automated builds and tests in CI |
| Linux ARM64 | CI-validated | Automated builds and tests in CI |
| Windows x64 | CI-validated | Automated builds and tests in CI |

The macOS binaries attached to [GitHub releases](https://github.com/hugr-lab/mssql-extension/releases) need **macOS 15 (Sequoia) or later**. `INSTALL mssql FROM community` installs the build DuckDB's community repository makes for your DuckDB version and platform.


## Releases and plans

What each version brought is in its [release notes](https://github.com/hugr-lab/mssql-extension/releases) and in the
[changelog](https://github.com/hugr-lab/mssql-extension/blob/main/CHANGELOG.md). Plans and requests are
[issues on GitHub](https://github.com/hugr-lab/mssql-extension/issues): say there what you miss.

## Support MSSQL Extension

MSSQL Extension is an open-source DuckDB extension maintained in spare time.

If it helps you or your organization, consider sponsoring its development through GitHub Sponsors.

Your support helps fund maintenance, bug fixes, testing, and new features.


