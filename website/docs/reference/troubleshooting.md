---
title: Troubleshooting & Limitations
sidebar_position: 3
---

# Troubleshooting

### Connection Refused

```text
Error: Failed to connect to SQL Server: Connection refused
```

**Solutions:**

- Verify SQL Server hostname and port are correct
- Check firewall allows TCP connections on port 1433
- Ensure SQL Server is configured for TCP/IP connections (SQL Server Configuration Manager)
- Test connectivity: `telnet hostname 1433`

### Login Failed

```text
Error: Login failed for user 'username'
```

**Solutions:**

- Verify username and password are correct
- Ensure SQL Server authentication mode is enabled (not Windows-only)
- Check user has access to the specified database
- Verify user account is not locked or disabled

### TLS Required

```text
Error: Server requires encryption but TLS is not available
```

**Solutions:**

- Enable encryption in connection: `use_encrypt true` or `Encrypt=yes`
- Ensure extension was built with OpenSSL (default for vcpkg builds)

### Certificate Verification Failed

```text
TLS handshake failed: certificate verification failed for localhost: self-signed certificate. Set TrustServerCertificate=yes to accept this server's certificate without verification, or HostNameInCertificate=<name> if the certificate is valid but issued for a different name
```

The server's certificate could not be verified (spec 074): the chain does not
lead to a root in the platform trust store (`self-signed certificate`, `unable
to get local issuer certificate`), or its subject is not the host you connected
to (`hostname mismatch`).

**Solutions:**

- A self-signed certificate you know (docker, an on-prem instance with none
  installed): add `TrustServerCertificate=yes` / `trust_server_certificate true`
- The certificate is valid but you connect through a tunnel, an IP or an alias:
  add `HostNameInCertificate=<the name in the certificate>`
- `unable to get local issuer certificate` on a minimal Linux image: install
  `ca-certificates` (the extension finds its bundle file in the usual places of
  Debian, Ubuntu, Azure Linux, the RHEL family, openSUSE and Alpine), or point
  `SSL_CERT_FILE` at a bundle; a private CA goes into the platform store or
  `SSL_CERT_FILE`
- On Windows, `unable to get issuer certificate`, `unable to get local issuer
  certificate` or a `self-signed certificate` error for a root you did install:
  look which store it is in. In `Intermediate Certification Authorities` it is not a
  root; move it to `Trusted Root Certification Authorities` and restart the process,
  or, to go on as before, `SET GLOBAL mssql_windows_roots_only = false` before `ATTACH`
- The same errors, on Windows or macOS, for a root that is in the right place: the
  platform may distrust it. Look in `Untrusted Certificates` and at the root's
  enabled purposes, or in Keychain Access
- `certificate rejected`: Windows or macOS distrusts a certificate of the chain, or,
  on macOS, trusts it for another host name only. Look in the `Untrusted Certificates`
  store or in Keychain Access, change it there if it is wrong, and restart the process

### TLS Handshake Failed

```text
Error: TLS handshake failed
```

**Solutions:**

- Verify server certificate is valid
- Check TLS version compatibility (TLS 1.2+ required)
- Set `MSSQL_DEBUG=1` for detailed TLS debugging output
- Verify server hostname matches certificate

### `Encrypt=Strict` fails before the handshake

```text
TLS handshake failed: the server did not answer a TLS handshake (...). Either the server is older than SQL Server 2022 and has no TDS 8.0 ..., or something on the network path dropped the handshake
TLS handshake failed: the server closed the connection before a TLS handshake. Under Encrypt=Strict that means one of two things. ...
```

`Encrypt=Strict` starts TLS before any TDS byte, which only SQL Server 2022 and later understand, and only
with a certificate configured on the server.

- SQL Server 2017 / 2019: use `Encrypt=true`. They have no TDS 8.0.
- No answer from a 2022 or later server: something between you and it (a firewall, a proxy that expects
  TDS) dropped the TLS hello. Do not give up strict for that; fix the path.
- SQL Server 2022 or later: configure a certificate (`network.tlscert` / `network.tlskey` on Linux, a
  certificate in the computer's store on Windows). With only the certificate the server generates at
  startup it closes strict connections and logs error 17821.
- A certificate error under strict names `SSL_CERT_FILE`, `HostNameInCertificate` and `ServerCertificate`
  as the ways out. `TrustServerCertificate=yes` is refused beside `Encrypt=Strict`.

See [Strict encryption](../connection/index.md#strict-encryption-tds-80).

### The server accepts only strict connections

```text
Failed to receive PRELOGIN response: Connection closed by server. If the server accepts only strict connections (TDS 8.0), use Encrypt=Strict
```

The server has Force Strict Encryption on and closes every TDS 7.x connection. Add `Encrypt=Strict`
(`encrypt 'strict'` in a secret); the client must then trust the server's certificate.

### `TlsKeyExchange` refuses the connection

```text
TLS handshake failed under TlsKeyExchange=pq: the server closed the connection before a TLS handshake. The server agreed to no post-quantum key exchange (allowed: ..., TLS 1.3 at least). ...
```

The server shares none of the key exchange groups the option allows. For `pq` its TLS library must have
ML-KEM: OpenSSL 3.5 or later under SQL Server on Linux, the ML-KEM groups enabled in Schannel on Windows.

- Try once without `TlsKeyExchange`. If that connects, the option was the cause. If it fails too, there is
  another problem first (see the strict section above, or a certificate error): fix that one, then try
  again with the option. The server may still lack the groups.
- `SELECT tls_version, tls_key_exchange FROM mssql_pool_stats('db')` on a connection without the option
  shows what the server agrees on.
- Under `Encrypt=Strict` without the option, a connection that stays classical against a server that has
  ML-KEM may be the client machine's OpenSSL configuration: RHEL 9's default crypto-policy offers no ML-KEM
  group. `TlsKeyExchange=pq` offers them whatever the policy says.

See [Post-quantum key exchange](../connection/index.md#post-quantum-key-exchange).

### The server's certificate is not the one in `ServerCertificate`

```text
TLS handshake failed: the server's certificate is not the one in ServerCertificate (/path/server.pem): the server presented SHA-256 ..., the file holds SHA-256 .... If the server's certificate was replaced, put the new one in the file and ATTACH again ...
```

- The certificate was replaced on the server: put the new one in the file, then `DETACH` and `ATTACH`
  again. The file is read once, at `ATTACH`.
- Compare the fingerprints with `openssl x509 -in server.pem -noout -fingerprint -sha256` (less the colons).
- If the server has no certificate configured, it makes a new one at every restart: configure one, then pin it.
- `ServerCertificate must be an absolute path` and `holds N PEM blocks`: the option takes an absolute
  path to a file with the server's own certificate alone (no CA, no chain, no private key).

See [Pinning the server's certificate](../connection/index.md#pinning-the-servers-certificate).

### A connection string that worked is refused after upgrading

These are refused when the options are read, before anything is dialled. Each used to connect, in a way
that was not what it said:

| Message begins | Cause and fix |
|---|---|
| `Encrypt must be true, false or strict` | Any other `Encrypt` word (`on`, `off`, an empty value, a typo such as `Strct`) used to be read as `true`. Write `true`, `false` or `strict` (also `yes` / `no`, `1` / `0`, `mandatory`). |
| `Encrypt=Optional is not supported` | The Microsoft drivers' `Optional` still encrypts the login; this extension's `false` sends no TLS at all. Choose `false`, `true` or `strict`. |
| `Encrypt=Strict always verifies the server's certificate and cannot be combined with TrustServerCertificate=true` | Remove `TrustServerCertificate`. For a certificate issued for another name use `HostNameInCertificate`; for a private CA name it in `SSL_CERT_FILE`; for a certificate with no CA pin it with `ServerCertificate`. |
| `TlsKeyExchange=pq needs Encrypt=Strict` | SQL Server answers `Encrypt=true` (TDS 7.4) with TLS 1.2, which has no post-quantum key exchange. Add `Encrypt=Strict`, or drop the option. |

See [TLS/SSL Configuration](../connection/index.md#tlsssl-configuration).

### Type Conversion Error

```text
Error: Unsupported SQL Server type 'UDT' (0xF0) for column 'col_name'
```

**Solutions:**

- Check the [Type Mapping](../reading/types.md) section for supported types
- Cast unsupported columns to supported types in your query
- Exclude unsupported columns from SELECT

### DuckDB UI: "Expected field id 65535 but got 103"

```text
Error: Expected field id 65535 but got 103 (offset=50)
```

Raised by the DuckDB UI extension (`CALL start_ui_server()`) — and only
there — when a result contains a column read from an attached table whose
type is `MSSQL_VARCHAR(n)` / `MSSQL_NVARCHAR(n)`. The UI serializes the
result's column types for the browser, and its reader does not know the
`extension_info` block (field 103) that DuckDB writes for an extension type
with modifiers; the CLI, Python and JDBC clients never serialize result
types, so the same query runs there. Tracked as
[issue #297](https://github.com/hugr-lab/mssql-extension/issues/297).

**Solutions:**

- Report plain `VARCHAR` for attached string columns, then drop the entries
  the catalog has already loaded with the native type:

  ```sql
  SET mssql_catalog_native_types = false;
  SELECT mssql_invalidate_cache('mydb');
  ```

  Or for one catalog only, at ATTACH:
  `ATTACH '…' AS mydb (TYPE mssql, native_types false)`.

  The cost is what the setting's name says: `DESCRIBE` shows `VARCHAR`
  instead of the declared length and collation, and a CTAS or COPY back to
  SQL Server no longer inherits them
  ([Catalog-Reported String Types](../reading/types.md#catalog-reported-string-types)).
- Per query, `CAST(col AS VARCHAR)` yields a plain `VARCHAR` as well.

### "Invalid column name" / "Invalid object name" after a change on the server

```
SQL Server error [207, severity 16]: Invalid column name 'FieldName'. (table db.dbo.MyTable: its columns
changed on the server since they were loaded; its cached metadata is dropped now, run the statement again)
```

The catalog keeps a table's columns from its first read until it is invalidated (`mssql_catalog_cache_ttl` is 0 by default), and a long-lived DuckDB process -- the DuckDB UI, a server -- keeps them for days. When another client drops or renames a column, or the table, the next read of it fails once, as above, and the table's cached entry is dropped: run the statement again.

A view that names a column dropped from its table no longer compiles on the server; reloading its columns would not help, so its error says *"fix the view there, then mssql_invalidate_cache(…)"*.

A statement sent to the server whole (an aggregate, a join, an `ORDER BY` …, [remote pushdown](../reading/queries.md)) can read several tables, and it fails until the catalog is invalidated. To pick up changes made outside DuckDB:

```sql
SELECT mssql_invalidate_cache('db', 'dbo', 'MyTable');  -- one table
SELECT mssql_invalidate_cache('db');                    -- the whole catalog
SET mssql_catalog_cache_ttl = 3600;                     -- or: reload metadata older than an hour
SET mssql_catalog_cache_ttl = -1;                       -- or: read it for every statement
```

### "the metadata of the attached catalogs … does not fit memory_limit"

The columns of every table read from an attached catalog are kept for later statements and count within DuckDB's `memory_limit`: about 26 KB for a table of 26 columns. A listing of a database with thousands of tables (`duckdb_columns()`, a UI's schema tree) can need hundreds of megabytes. Let the catalogs keep less, or keep the tables you do not use out of the catalog:

```sql
SET mssql_catalog_cache_limit = '10%';   -- drop the least recently used tables past a tenth of memory_limit
SELECT mssql_invalidate_cache('db');     -- drop what is kept now
ATTACH '...' AS db (TYPE mssql, schema_filter '^sales$');
```

A listing is held whole until its query ends, so it has to fit `memory_limit` even with a cache limit set.

### Slow Query Performance

**Solutions:**

- Verify filter pushdown is working (check query plan)
- Reduce result set size with LIMIT or WHERE clauses
- Increase connection pool size for concurrent queries
- Check network latency to SQL Server
- Consider using `mssql_scan()` for complex queries with explicit SQL


## Limitations

### Unsupported Features

- **UPDATE / DELETE … RETURNING on Fabric Warehouse and Azure Synapse**: refused by name; both lack the `OUTPUT … INTO` the rows are read back through. On SQL Server and Azure SQL they work. See [DML](../writing/dml.md).
- **UPDATE / DELETE on a table with no usable key**, when the statement cannot go to the server whole: such a table is keyed by every column, which needs the server to select the same rows as DuckDB, and is refused by name when it cannot (a WHERE that runs in DuckDB, a volatile function, `UPDATE … FROM`). A primary key or a unique index lifts it. See [DML](../writing/dml.md).
- **A SET of a key column** goes only when the UPDATE goes to the server whole (`mssql_dml_pushdown`); the row paths select rows by that key.
- **MERGE INTO an MSSQL table runs on the server or is refused**: more WHEN clauses than T-SQL takes, `ERROR`, an INSERT naming the identity column, `RETURNING`, a subquery, an expression over the target T-SQL cannot write (a string function, unary minus), and any MERGE with DuckDB's optimizer off are refused by name. `SET x = DEFAULT` writes NULL. A source value compared with a temporal column of the target is rounded to that column's precision first, as the server compares. See [MERGE INTO](../writing/dml.md#merge-into).
- **UPDATE / DELETE / MERGE on Azure Synapse**: refused; its keys are NOT ENFORCED and its MERGE is in preview.
- **Keytab / raw Kerberos credentials on macOS**: macOS's `GSS.framework` lacks MIT extensions for `gss_acquire_cred_from` keytab and raw-password paths. macOS supports credential-cache mode only (via `kinit`); keytab and raw-credentials modes are Linux-only. See [Kerberos.md](../connection/kerberos.md) for the WSL2 / Docker testing path.
- **Multiple result sets**: Only one result-producing statement per `mssql_scan()` batch is allowed
- **Stored Procedures with Output Parameters**: Use `mssql_scan()` for stored procedures
- **rowid for views and tables without a usable key**: `rowid` is the primary key, else a usable unique index (not filtered, not disabled, NOT NULL columns that a literal matches); a view or a table with neither has no `rowid`

### VARCHAR Encoding

A `CHAR` or `VARCHAR` column under a code-page collation (e.g. `Latin1_General_CI_AS`) holds bytes in that code page, while DuckDB `VARCHAR` is UTF-8. How it reaches DuckDB depends on the page:

| Column, read through the catalog | Sent as | Converted by |
|---|---|---|
| `CHAR`, `VARCHAR`, `VARCHAR(MAX)` on a single-byte page (1250-1258, 874, 437, 850) | itself: one byte a character | the client |
| The same on a double-byte page (932, 936, 949, 950) | `NVARCHAR(n)`, `NCHAR(n)`, or `NVARCHAR(MAX)` past 4000 | the server |
| `TEXT`, any page | `NVARCHAR(MAX)` | the server |
| A collation with a UTF-8 code page (`..._UTF8`) | itself | nothing: it is UTF-8 |

The client reads a byte exactly as the server's `CAST` would: the tables come from a SQL Server, and include the bytes a code page leaves undefined. A `CHAR(n)` arrives without its padding either way.

**Settings:**

| Setting | Type | Default | Description |
|---------|------|---------|-------------|
| `mssql_client_transcode` | BOOLEAN | true | Read code-page text as bytes and convert it on the client; read at ATTACH. `false` makes the server convert every column, and leaves a raw `mssql_scan` with the column's bytes (below) |
| `mssql_convert_varchar_max` | BOOLEAN | true | Convert a declared `VARCHAR(MAX)` on the server, where the server converts. `false` on a double-byte page drops that cast, and the client converts the column. No effect on a single-byte page, read as itself either way |

`ATTACH ... (TYPE mssql, client_transcode false)` sets it for one catalog.

### When code-page bytes reach you unconverted

A raw `mssql_scan()` returns correct UTF-8 for every code page, and a catalog read for every column. Two cases hand a `CHAR` / `VARCHAR` / `TEXT` column's bytes over as they are:

- **`client_transcode` is off** for the catalog (`mssql_client_transcode = false`, or the ATTACH option), on a raw `mssql_scan()`, or on a catalog read of a declared `VARCHAR(MAX)` with `mssql_convert_varchar_max = false`;
- **the collation is newer than this build's tables**, on a raw `mssql_scan()`.

**Symptom.** A string looks right in the output but behaves as if it were truncated:

```sql
SELECT upper(name) FROM mssql_scan('db', 'SELECT name FROM dbo.t');
-- 'naïve' comes back as 'NA'
```

**Cause.** `ï` in CP1252 is the single byte `0xEF`, which UTF-8 reads as the start of a three-byte sequence, so `upper()` consumes the two bytes after it. DuckDB `VARCHAR` is UTF-8 by contract, and these values are not validated on the way in: that would cost every scan a second pass over bytes it has already copied.

Both cases log one `WARNING` per column per query into `duckdb_logs` (`mssql_warn_non_utf8_collation` turns it off).

**Fix.** Attach with `client_transcode true`, the default. Or `CAST` in the query, to `NVARCHAR(MAX)` and not `NVARCHAR(n)`: SQL Server does not raise on a narrowing character `CAST`, so a fixed width silently truncates:

```sql
SELECT * FROM mssql_scan('db',
    'SELECT id, CAST(name AS NVARCHAR(MAX)) AS name FROM dbo.customers');
```

**To get the stored bytes on purpose,** `CAST(name AS VARBINARY(MAX))` in the T-SQL, on any setting.

### A warning that a column "is in the catalog under collation"

The column's collation changed on the server after the catalog loaded it. The values are read correctly, by the collation the server sent, but `DESCRIBE` shows the old one. Run `mssql_invalidate_cache()`. For a view, `sp_refreshview` first: its `sys.columns` row stays old until then.

### Unicode Transcoding (simdutf)

DuckDB strings are UTF-8 internally; the TDS wire protocol carries character data as UTF-16LE. Every NVARCHAR / NCHAR / NTEXT / XML value the extension reads from SQL Server is decoded from UTF-16LE to UTF-8 before being handed to DuckDB, and every string the extension sends back (LOGIN7 fields, INSERT/UPDATE parameters, T-SQL identifiers in BCP metadata, etc.) is encoded the other direction. On a SELECT that returns millions of rows, that's a lot of bytes — and the codec sits squarely in the hot path.

The extension uses [**simdutf**](https://github.com/simdutf/simdutf) for that conversion. simdutf is a SIMD-accelerated Unicode validation and transcoding library by Daniel Lemire and contributors; on modern x86_64 (AVX-512 / AVX2 / SSE) and ARM64 (NEON / SVE) cores it typically transcodes UTF-8 ↔ UTF-16 at 2–5 GB/s, an order of magnitude faster than the hand-rolled byte-at-a-time loops it replaced. The library is dual-licensed MIT / Apache-2.0; the extension links it statically under the MIT terms.

**Where simdutf is called** (`src/tds/encoding/utf16.cpp`):

| Direction | simdutf entry points | Used by |
|-----------|----------------------|---------|
| UTF-8 → UTF-16LE (encode) | `simdutf::validate_utf8`, `simdutf::utf16_length_from_utf8`, `simdutf::convert_valid_utf8_to_utf16le` | LOGIN7 client/host/app/server/library/language/database/SSPI fields; T-SQL batches built by INSERT/UPDATE/DELETE; BCP column metadata; identifier quoting |
| UTF-16LE → UTF-8 (decode) | `simdutf::validate_utf16le`, `simdutf::utf8_length_from_utf16le`, `simdutf::convert_valid_utf16le_to_utf8` | NVARCHAR / NCHAR / NTEXT / SQL_VARIANT-string / XML column results; ENVCHANGE token payloads; ERROR/INFO token messages |

The codec validates the input first and replaces each ill-formed sequence with U+FFFD, keeping everything around it, when the input is malformed — so well-formed UTF-8/UTF-16 (the overwhelming majority of real traffic) hits the SIMD fast path every time. There is a microbenchmark (`make bench-utf16`) and an end-to-end before/after benchmark (`test/bench/bench_codec_e2e.sh`) recorded in `bench_results.md`.

**Dependency surface:** simdutf is pulled in statically via `vcpkg.json` (`"simdutf"` dependency, version resolved from the `builtin-baseline` pin). Release binaries embed it; downstream builds that don't use vcpkg need to provide `simdutfConfig.cmake` some other way (e.g., the `test/kerberos/test-client` Docker image builds it from upstream at a pinned tag).

### Known Issues

- Catalog scans read a user CLR type through a cast to `NVARCHAR(MAX)` (its `ToString()` text); `sql_variant`, `hierarchyid`, `geometry` and `geography` are decoded on the client (see [Reading / Types](../reading/types.md)). A raw `mssql_scan()` reads a user CLR type as a `BLOB` of its bytes
- **A serverless Azure SQL database that is resuming** answers a login with error 40613 ("not available yet ... retry shortly") until it is up, typically 20 to 60 s. The extension tries the login again, as it does for 40197, 40143, 40501, 49918 and 42109 (a Synapse / Fabric pool warming up; not 42108, a paused pool, which nothing resumes while the login waits) ([#481](https://github.com/hugr-lab/mssql-extension/issues/481)): the pause starts at 1 s and doubles to 10 s, within `mssql_connection_timeout` (for the ATTACH, `mssql_attach_validation_timeout` when set), each attempt an INFO line in `duckdb_logs`, and Ctrl-C ends it. An extra parallel bulk-load writer makes one attempt; the connections `min_connections` opens at ATTACH retry but cannot be interrupted. The 30 s default can be short for a resume: raise the timeout (`SET mssql_connection_timeout = 90`) if the ATTACH still fails with `tried N time(s)`.
- Under `client_transcode false`, raw `mssql_scan()` returns non-Unicode `CHAR`/`VARCHAR`/`TEXT` bytes in the column's code page without transcoding them; see [When code-page bytes reach you unconverted](#when-code-page-bytes-reach-you-unconverted)
- The DuckDB UI cannot render a result with an `MSSQL_VARCHAR(n)` / `MSSQL_NVARCHAR(n)` column (`Expected field id 65535 but got 103`) — set `mssql_catalog_native_types = false` and invalidate the cache. See [DuckDB UI](#duckdb-ui-expected-field-id-65535-but-got-103)
- XML columns in INSERT/UPDATE are limited to 4096 bytes per value — use COPY TO with BCP protocol for larger documents
- Very large DECIMAL values may lose precision at extreme scales
- Connection pool statistics reset when all connections close
- Microsoft Fabric Warehouse has no `nvarchar` type at all, and no `datetimeoffset` — so a `TIMESTAMP WITH TIME ZONE` column cannot be created there. `varchar(max)` is supported. See [AZURE.md](../connection/azure.md#microsoft-fabric)
- A `#temp` table cannot be a BCP target on Microsoft Fabric: the load fails inside Fabric with an I/O error against a parquet file. Load into a permanent table

