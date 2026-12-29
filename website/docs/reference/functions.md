---
title: Functions
sidebar_position: 2
---

# Function Reference

### mssql_version()

Returns the extension version string (e.g. `0.2.3`).

**Signature:** `mssql_version() -> VARCHAR`

```sql
SELECT mssql_version();
-- Returns: '0.2.3'
```

### mssql_scan()

Stream SELECT query results from SQL Server. Supports multi-statement batches where only one statement returns a result set.

**Signature:** `mssql_scan(context VARCHAR, query VARCHAR) -> TABLE(...)`

```sql
-- Simple query
SELECT * FROM mssql_scan('sqlserver', 'SELECT TOP 10 * FROM sys.tables');

-- Multi-statement batch with temp table
FROM mssql_scan('sqlserver', 'SELECT * INTO #t FROM dbo.src; SELECT * FROM #t');
```

The return schema is dynamic based on the query result columns. Multi-statement batches support intermediate DML/DDL statements that don't return results, but only one result-producing statement is allowed per call.

The shape is learned without running the statement: bind asks SQL Server to describe it (`sp_describe_first_result_set`), and the query runs when the scan starts. The answer is remembered per statement text, so a text run again binds with no round trip (a shape changed behind the catalog — `mssql_exec` DDL, another client — fails that statement once with *"the statement's result shape changed since it was cached … Run the statement again"*; `mssql_invalidate_cache()` drops the remembered shapes). So a `DESCRIBE` or `EXPLAIN` of a batch that inserts before it selects inserts nothing, and a query with a side effect runs exactly once. A statement the server cannot describe — a batch that reads a `#temp` table it creates, a stored procedure — is run at bind instead, as every statement was before 0.3.0.

Inside a transaction the rows are read in full when the scan starts, so the transaction's single connection is free for the next scan or for a `COPY` / `INSERT` in the same statement.

**`prepared := true`** compiles the statement once (`sp_prepare`) and executes it by handle; the default path describes at bind and compiles again at execution, which SQL Server's plan cache makes cheap unless it will not keep the plan (`optimize for ad hoc workloads`, a large batch):

```sql
FROM mssql_scan('sqlserver', 'SELECT id, name FROM dbo.users WHERE id > 100', prepared := true);
```

### mssql_scan_params()

`mssql_scan` with parameters. The STRUCT's keys become `@name` variables, declared from the DuckDB types and passed through `sp_executesql` as an RPC call with typed values, so SQL Server keeps one compiled plan for the statement and reuses it for every call, from every session.

**Signature:** `mssql_scan_params(context VARCHAR, statement VARCHAR, params STRUCT [, declarations VARCHAR] [, prepared := false]) -> TABLE(...)`

```sql
FROM mssql_scan_params('sqlserver',
    'SELECT id, name FROM dbo.users WHERE id > @id AND created > @since',
    {'id': 42, 'since': TIMESTAMP '2024-01-02 00:00:00'});

-- Your own declarations when the derived ones are not the column's type
FROM mssql_scan_params('sqlserver',
    'SELECT * FROM dbo.events WHERE at = @ts AND code = @c',
    {'ts': TIMESTAMP '2024-01-02 03:04:05', 'c': 'AB'},
    '@ts datetime, @c varchar(8)');
```

Derived declarations: `BOOLEAN` → `bit`, `TINYINT`/`SMALLINT` → `smallint`, `UTINYINT` → `tinyint`, `INTEGER` → `int`, `BIGINT` → `bigint`, `HUGEINT` → `decimal(38,0)`, `FLOAT` → `real`, `DOUBLE` → `float`, `DECIMAL(p,s)` → `decimal(p,s)`, `DATE` → `date`, `TIME` → `time(6)`, `TIMESTAMP` → `datetime2(6)` (`_S`/`_MS`/`_NS` → `datetime2(0/3/7)`), `TIMESTAMP WITH TIME ZONE` → `datetimeoffset(6)`, `BLOB` → `varbinary(max)`, `UUID` → `uniqueidentifier`, `VARCHAR` → `nvarchar(4000)` (or `nvarchar(max)` past 4000 bytes), `MSSQL_VARCHAR(n)` / `MSSQL_NVARCHAR(n)` → `varchar(n)` / `nvarchar(n)`, `FLOAT[n]` → `vector(n)` (SQL Server 2025). A bare `NULL` has no type — cast it (`NULL::INTEGER`); a LIST, STRUCT or other array value cannot travel as a scalar parameter (a `DOUBLE[n]` is refused with `::FLOAT[n]` named); a key must be a T-SQL identifier (letters, digits, `_`).

A `vector(n)` parameter keeps every float32 bit: it travels as the vector's bytes when the server granted the vector wire form at login (`mssql_vector_support`), and as its text otherwise, which the server converts exactly. A `vector(n, float16)` declaration gets the text, which the server rounds to float16:

```sql
FROM mssql_scan_params('sqlserver',
    'SELECT TOP (5) id FROM dbo.docs ORDER BY VECTOR_DISTANCE(''cosine'', embedding, @q)',
    {'q': [0.12, -0.5, 0.33]::FLOAT[3]});
```

### mssql_scan_unsafe() / mssql_scan_params_unsafe()

`mssql_scan` / `mssql_scan_params` with the result's shape **given** instead of described. Bind returns the shape you pass and asks the server nothing — no connection, no `sp_describe_first_result_set` — so it binds inside a transaction, on a pool of one connection, and for a batch the server cannot describe (one that reads a `#temp` table it creates) exactly like any other statement. When the statement runs, its rows are checked against the shape; a stream that does not fit fails the statement, naming it. "Unsafe" means you vouch for the shape.

**Signatures:**
`mssql_scan_unsafe(context VARCHAR, query VARCHAR, columns := {'name': 'TYPE', ...}) -> TABLE(...)`
`mssql_scan_params_unsafe(context VARCHAR, statement VARCHAR, params STRUCT [, declarations VARCHAR], columns := {'name': 'TYPE', ...}) -> TABLE(...)`

```sql
FROM mssql_scan_unsafe('sqlserver', 'SELECT id, name FROM dbo.users',
    columns := {'id': 'INTEGER', 'name': 'VARCHAR'});

FROM mssql_scan_params_unsafe('sqlserver',
    'SELECT COUNT_BIG(*) AS n FROM dbo.users WHERE created > @since',
    {'since': TIMESTAMP '2024-01-02 00:00:00'},
    columns := {'n': 'BIGINT'});
```

`columns` is a STRUCT, as `read_csv` takes it: the field names are the result's column names, in order; each value is a type name. Declare each column as the catalog reads its SQL Server type. The check is strict on the kind of each column and nothing is converted; a string column's length and collation are not checked (any string type reads any string):

| SQL Server | declare |
|---|---|
| `bit` | `BOOLEAN` |
| `tinyint` / `smallint` / `int` / `bigint` | `UTINYINT` / `SMALLINT` / `INTEGER` / `BIGINT` (`COUNT(*)` is `int`, `COUNT_BIG(*)` is `bigint`) |
| `real` / `float` | `FLOAT` / `DOUBLE` |
| `decimal(p,s)` / `numeric(p,s)` | `DECIMAL(p,s)`, the same precision and scale |
| `money` / `smallmoney` | `DECIMAL(19,4)` / `DECIMAL(10,4)` |
| `char` / `varchar` / `nchar` / `nvarchar` / `text` / `ntext` / `xml` | `VARCHAR`, or `MSSQL_VARCHAR(n)` / `MSSQL_NVARCHAR(n)` |
| `binary` / `varbinary` / `image` / `rowversion` | `BLOB` |
| `date` / `time` | `DATE` / `TIME` |
| `datetime` / `smalldatetime` | `TIMESTAMP` |
| `datetime2(n)` | any TIMESTAMP variant; the one of its scale keeps full precision (`TIMESTAMP_NS` for `datetime2(7)`) |
| `datetimeoffset` | `TIMESTAMP WITH TIME ZONE` |
| `uniqueidentifier` | `UUID` |
| `geometry` / `geography` | `GEOMETRY` / `GEOMETRY('OGC:CRS84')`, the column bare (decoded on the client); `BLOB` under the catalog's `geometry_as 'wkb'` / `'native'`; or `GEOMETRY` for a varbinary of WKB: `SELECT shape.STAsBinary() AS shape …` |
| `sql_variant` | `VARIANT`, each value of its base type |
| `hierarchyid` | `VARCHAR`, its `ToString()` text, decoded on the client |
| a user CLR type | `BLOB`, its bytes; for its text, `CAST(c AS nvarchar(max))` or `c.ToString()` in the T-SQL |

A type no SQL Server column is read as (`TINYINT`, a LIST, a STRUCT) is refused at bind. Casting each column in the T-SQL to the type you declare keeps the shape from drifting when a table changes. `EXPLAIN` shows `Shape: given (columns :=)`. The remote-pushdown rewriter uses these two for every pushed statement whose column types it knows.

### mssql_exec()

Execute a SQL statement and return affected row count. Use this for SQL Server-specific DDL or statements that don't return results.

**Signature:** `mssql_exec(context VARCHAR, sql VARCHAR) -> BIGINT`

```sql
-- Execute DDL
SELECT mssql_exec('sqlserver', 'CREATE TABLE dbo.my_table (id INT PRIMARY KEY)');

-- Execute DML
SELECT mssql_exec('sqlserver', 'UPDATE dbo.users SET status = 1 WHERE id = 5');
-- Returns: number of affected rows
```

It runs once per row of the query it is called in: `SELECT mssql_exec(...) FROM range(3)` runs the statement three times. It runs only when its result is used. DuckDB drops a column nothing reads, so `SELECT count(*) FROM (SELECT mssql_exec(...) FROM t)` runs nothing. Select the call itself, or sum its result.

### mssql_exec_params()

`mssql_exec` with parameters — the same contract as `mssql_scan_params`. One round trip per row; the statement compiles once on the server and the plan serves every row and every session.

**Signature:** `mssql_exec_params(context VARCHAR, statement VARCHAR, params STRUCT [, declarations VARCHAR]) -> BIGINT`

```sql
-- One statement, many rows, one plan
SELECT mssql_exec_params('sqlserver',
    'UPDATE dbo.users SET status = @s WHERE id = @id',
    {'s': new_status, 'id': user_id})
FROM pending_changes;
```

### mssql_dml() (internal)

The function a pushed `UPDATE` / `DELETE` / `INSERT … SELECT` runs through (spec 080): the remote-pushdown rewriter replaces such a statement with `SELECT * FROM mssql_dml(...)`. It is the rewriter's target, not an API: its arguments carry no compatibility promise, and for a statement of your own `mssql_exec()` is the function to use.

**Signature:** `mssql_dml(context VARCHAR, statement VARCHAR [, params STRUCT [, declarations VARCHAR]], kind := 'update' | 'delete' | 'insert', target_schema := VARCHAR, target_table := VARCHAR [, identity_insert := BOOLEAN]) -> TABLE(Count BIGINT)`

It behaves as the native DML it stands for:

- It runs the statement once, when the query executes. `EXPLAIN`, `DESCRIBE` and `PREPARE` run nothing, and each `EXECUTE` of a prepared statement runs it once.
- It runs to the end even when the client never reads the result, as a native `UPDATE` does.
- In autocommit the statement is atomic. Inside a transaction it runs on the transaction's connection and is undone by `ROLLBACK`.
- A read-only catalog or database refuses it, and so does a transaction that already wrote to another attached database.
- `Count` is the server's row count. An `AFTER` trigger's own counts do not replace it.

### mssql_pool_stats()

Get connection pool statistics.

**Signature:** `mssql_pool_stats(context? VARCHAR) -> TABLE(...)`

```sql
SELECT * FROM mssql_pool_stats('sqlserver');
```

**Return columns:**

| Column                  | Type   | Description                        |
| ----------------------- | ------ | ---------------------------------- |
| `db`                    | VARCHAR | Attached database context name     |
| `total_connections`     | BIGINT | Idle + active + logins in flight; never above the limit |
| `idle_connections`      | BIGINT | Available connections              |
| `active_connections`    | BIGINT | Currently in use                   |
| `connections_created`   | BIGINT | Lifetime connections created       |
| `connections_closed`    | BIGINT | Lifetime connections closed        |
| `acquire_count`         | BIGINT | Times connections acquired         |
| `acquire_timeout_count` | BIGINT | Times acquisition timed out        |
| `pinned_count`          | BIGINT | Connections pinned to transactions (per-pool atomic; spec 047 T005) |
| `creation_failures`     | BIGINT | Times the pool tried to open a connection and could not (issue #302) |
| `last_create_error`     | VARCHAR | What the last failed attempt said; cleared by a creation success, never by a reuse |
| `last_create_error_age_ms` | BIGINT | How long ago that error was recorded; NULL when there is none. A pool at its limit recovers by reuse, so the error can outlive the failure — the age is how you tell |
| `tls_version`           | VARCHAR | TLS version the pool's most recent login negotiated (`TLSv1.2`, `TLSv1.3`); NULL under `Encrypt=false` and before the first login. These three columns are one sample, the last login recorded: a connection opened earlier keeps what it negotiated then. To require a key exchange of every connection, use `TlsKeyExchange` |
| `tls_cipher`            | VARCHAR | Its cipher suite (OpenSSL's name); NULL as above |
| `tls_key_exchange`      | VARCHAR | Its key exchange group (`x25519`, `X25519MLKEM768`; empty when the key exchange used none); NULL as above. A post-quantum group (`…MLKEM…`) is possible only under `Encrypt=Strict`, see [Post-quantum key exchange](../connection/index.md#post-quantum-key-exchange) |

```sql
-- Is this catalog's traffic TLS 1.3, and on a post-quantum key exchange?
SELECT db, tls_version, tls_cipher, tls_key_exchange FROM mssql_pool_stats('db');
```

### mssql_refresh_cache()

Manually refresh the metadata cache for an attached MSSQL catalog. This forces a reload of schema, table, and column information from SQL Server without requiring detach/reattach.

**Signature:** `mssql_refresh_cache(catalog_name VARCHAR) -> BOOLEAN`

```sql
-- Refresh metadata cache for attached catalog
SELECT mssql_refresh_cache('sqlserver');
-- Returns: true (cache successfully refreshed)
```

**Error conditions:**

- Empty or NULL catalog name throws an error
- Non-existent catalog throws an error
- Catalog that is not an MSSQL type throws an error

### mssql_invalidate_cache()

Lazily invalidate the metadata cache at a chosen granularity, without an eager reload (reload happens on next access). Unlike `mssql_refresh_cache()`, this is point-scoped, so it can drop a single table or schema while keeping the rest of a large preloaded cache intact.

**Signature:** `mssql_invalidate_cache(catalog_name VARCHAR [, schema VARCHAR [, table VARCHAR]]) -> BOOLEAN`

```sql
-- Whole catalog (lazy; equivalent to what mssql_exec() DDL triggers automatically)
SELECT mssql_invalidate_cache('sqlserver');

-- One schema
SELECT mssql_invalidate_cache('sqlserver', 'dbo');

-- One table — re-fetches this table's columns + re-checks its existence,
-- keeping every other table's cached column metadata
SELECT mssql_invalidate_cache('sqlserver', 'dbo', 'orders');
```

Use this after changing schema out of band (e.g. via `mssql_exec()` with `mssql_exec_invalidate_cache = false`, or from another client) instead of paying for a full `mssql_refresh_cache()` reload.

### mssql_preload_catalog()

Bulk-load all metadata (schemas, tables, columns) for an attached MSSQL catalog in a single operation. This is useful for large databases where you want to avoid per-table metadata queries during subsequent queries.

**Signature:** `mssql_preload_catalog(catalog_name VARCHAR [, schema_name VARCHAR]) -> VARCHAR`

```sql
-- Preload all schemas
SELECT mssql_preload_catalog('sqlserver');
-- Returns: 'Preloaded 5 schemas, 120 tables, 890 columns'

-- Preload a specific schema only
SELECT mssql_preload_catalog('sqlserver', 'dbo');
-- Returns: 'Preloaded schema 'dbo': 80 tables, 650 columns'
```

The function loads metadata per-schema to avoid SQL Server tempdb sort spills on large databases. Statistics (approximate row counts) are also pre-populated to avoid per-table DMV queries.

### mssql_backup_info()

Describe the backup set in a SQL Server backup file, read from the file alone — no SQL Server, no
ATTACH. Reports what `RESTORE HEADERONLY` / `LABELONLY` / `FILELISTONLY` report. The path is one
file, a glob or a list: every file (stripe) of one media set. See [Backup Files](../backups/index.md)
for what it reads, what it refuses and every column.

**Signature:** `mssql_backup_info(path VARCHAR | VARCHAR[], position := 1, reread := false) -> TABLE(...)`

```sql
SELECT backup_type, database_name, first_lsn, last_lsn
FROM mssql_backup_info('/backups/sales_full.bak');

-- A striped backup: every file of the set
SELECT * FROM mssql_backup_info(['/backups/s1.bak', '/backups/s2.bak']);
```

`position` is the backup set on the media, RESTORE's `FILE = n`: a file written with `NOINIT` holds several (see
[Files of several backup sets](../backups/reading.md#files-of-several-backup-sets)); every backup function takes it,
and `diff_position` beside `diff`. `backup_sets` says how many the files hold (NULL when not known: the file's last block lists none and a set may follow those read); with no `position` given, a file of
several gives a WARNING. `reread := true` makes a prepared statement read the file again on every
`EXECUTE`.

### mssql_backup_tables() / mssql_backup_views()

List every table (`type`: `U` user, `S` system base, `IT` internal), and the views with their definitions,
of the database in a SQL Server full backup, read from the file alone. See [Backup Files](../backups/reading.md#tables-and-views) for
every column.

**Signature:** `mssql_backup_tables(path VARCHAR | VARCHAR[]) -> TABLE(...)`,
`mssql_backup_views(path VARCHAR | VARCHAR[]) -> TABLE(...)`

```sql
SELECT schema_name, table_name, row_count FROM mssql_backup_tables('/backups/sales_full.bak') WHERE type = 'U';
SELECT view_name, definition FROM mssql_backup_views('/backups/sales_full.bak');
```

### mssql_backup_schemas()

The schemas of the database in a SQL Server full backup, as `sys.schemas` lists them, with the user
tables and views in each. See [Backup Files](../backups/reading.md#tables-and-views).

**Signature:** `mssql_backup_schemas(path VARCHAR | VARCHAR[]) -> TABLE(schema_id INTEGER, schema_name VARCHAR, table_count INTEGER, view_count INTEGER)`

```sql
SELECT schema_name, table_count FROM mssql_backup_schemas('/backups/sales_full.bak');
```

### mssql_backup_columns()

Every column of every table in a SQL Server full backup (those of schema `sys` included), one row each, with its state at a
glance (`converted`, `stored_bytes`, `not_stored`) and why;
optionally one schema's or one table's. See [Backup Files](../backups/reading.md#tables-and-views).

**Signature:** `mssql_backup_columns(path VARCHAR | VARCHAR[] [, schema VARCHAR [, table VARCHAR]]) -> TABLE(schema_name VARCHAR, table_name VARCHAR, column_id INTEGER, column_name VARCHAR, sql_type VARCHAR, system_type VARCHAR, duckdb_type VARCHAR, state VARCHAR, reason VARCHAR)`

```sql
SELECT column_name, sql_type, system_type, state FROM mssql_backup_columns('/backups/sales_full.bak', 'sales', 'orders');
```

### mssql_backup_indexes()

Every index of every table in a SQL Server backup (a heap's row included), one row each, as `sys.indexes` and
`sys.index_columns` give them: type, flags, key and included columns; `is_row_key` marks the key an import matches
the table's rows by (spec 089 D4) and `row_key_reason` says why a unique index cannot be it. Optionally one
schema's or one table's; `version :=` / `as_of :=` over a history, `recovery := true` for the final catalog's
(the reliable form: without it the copy's system tables, which a backup taken while indexes were being changed can
hold stale).
Attached, the same listing is `bk.indexes()`. See [Backup Files](../backups/reading.md#tables-and-views).

**Signature:** `mssql_backup_indexes(path VARCHAR | VARCHAR[] [, schema VARCHAR [, table VARCHAR]]) -> TABLE(schema_name VARCHAR, table_name VARCHAR, object_id INTEGER, index_id INTEGER, index_name VARCHAR, type VARCHAR, is_unique BOOLEAN, is_primary_key BOOLEAN, is_unique_constraint BOOLEAN, has_filter BOOLEAN, is_disabled BOOLEAN, is_hypothetical BOOLEAN, key_columns STRUCT(column_id INTEGER, name VARCHAR, duckdb_name VARCHAR, is_descending BOOLEAN)[], included_columns STRUCT(column_id INTEGER, name VARCHAR, duckdb_name VARCHAR)[], is_row_key BOOLEAN, row_key_reason VARCHAR)`

```sql
SELECT table_name, index_name, key_columns FROM mssql_backup_indexes('/backups/sales_full.bak') WHERE is_row_key;
```

### mssql_backup_catalog()

A table of schema `sys` of the database in a SQL Server full backup -- a system base table or an internal
one -- read as `mssql_backup_scan(path, 'sys', base_table)` reads it, with the same parameters and virtual
columns. A table of another schema, MS-shipped or not (`cdc.*`), is read with `mssql_backup_scan(path,
schema, table)`. Attached, the same table is `bk.sys.<table>`. See
[Backup Files](../backups/reading.md#system-and-internal-tables).

**Signature:** `mssql_backup_catalog(path VARCHAR | VARCHAR[], base_table VARCHAR) -> TABLE(...)`

```sql
SELECT id, name, type FROM mssql_backup_catalog('/backups/sales_full.bak', 'sysschobjs');
SELECT query_sql_text FROM mssql_backup_catalog('/backups/sales_full.bak', 'plan_persist_query_text');
```

### mssql_backup_scan()

A table's rows from a SQL Server full backup (a user table, or one of schema `sys`), with no SQL Server, typed as `TYPE mssql` reads
them, values stored off row included; virtual columns `_mssql_page`, `_mssql_rid`, `_mssql_page_lsn`
and `_mssql_lob`. See
[Backup Files](../backups/reading.md#rows).

**Signature:** `mssql_backup_scan(path VARCHAR | VARCHAR[], schema VARCHAR, table VARCHAR [, max_threads := BIGINT, max_memory := VARCHAR, diff := VARCHAR | VARCHAR[], fuzzy := VARCHAR, geometry_as := VARCHAR, datetime2_7_as := VARCHAR, json_as := VARCHAR]) -> TABLE(...)`

```sql
SELECT * FROM mssql_backup_scan('/backups/sales_full.bak', 'sales', 'orders');
SELECT _mssql_page, _mssql_rid, order_id FROM mssql_backup_scan('/backups/sales_full.bak', 'sales', 'orders');
```

### mssql_backup_apply()

Apply a history of backups to an attached DuckLake, a lake snapshot per backup; one row per version applied. See
[Backups into DuckLake](../backups/ducklake-import.md).

**Signature:** `mssql_backup_apply(source VARCHAR, target VARCHAR [, parent_schema := VARCHAR, step := VARCHAR | INTERVAL, until := VARCHAR | TIMESTAMP, tables := VARCHAR | VARCHAR[], schemas := VARCHAR | VARCHAR[], initial_load := VARCHAR, schema_only := BOOLEAN, unrecoverable := VARCHAR, json_type := VARCHAR, sorting := MAP, partitioning := MAP, modes := MAP, retain := MAP, keep_history := VARCHAR | VARCHAR[], repair := VARCHAR | VARCHAR[], refresh := BOOLEAN, conflict_retries := BIGINT, foreign_writes := VARCHAR, dry_run := BOOLEAN]) -> TABLE(version BIGINT, backup_set_guid UUID, backup_type VARCHAR, backup_finish_date TIMESTAMP, transition VARCHAR, applied_from UUID, versions_skipped BIGINT, snapshot_id BIGINT, tables_changed BIGINT, rows_inserted BIGINT, rows_updated BIGINT, rows_deleted BIGINT, tables_skipped STRUCT(table_name VARCHAR, reason VARCHAR)[], tables_as_read STRUCT(table_name VARCHAR, reason VARCHAR)[], tables_healed VARCHAR[], tables_repaired STRUCT(table_name VARCHAR, rows_added BIGINT, rows_updated BIGINT, rows_deleted BIGINT)[], foreign_snapshots BIGINT[], retries INTEGER, duration INTERVAL)`

```sql
ATTACH '/backups/sales/*' AS bk (TYPE mssql_backup, history true, recovery true);
ATTACH 'ducklake:sales.ducklake' AS lake;
FROM mssql_backup_apply('bk', 'lake');
```

`rows_*` count the changes read from the backups; the rows of a first load, and of a table compared as a whole, are not
in them. `schema_only := true` makes the lake's tables and loads none: one row, its `transition` `schema_only`, or no row
when the lake has them all ([more](../backups/ducklake-import.md#setting-up-the-tables-before-the-first-load)).
`repair := ['dbo.orders']` applies no version and puts tables another writer changed back to the version they hold: one
row, its `transition` `repair`, or none when nothing differs
([more](../backups/ducklake-import.md#a-table-another-writer-changed)).
`parent_schema := 'crm'` imports into schemas under `lake.crm`
([more](../backups/ducklake-import.md#several-databases-in-one-lake)).
`refresh := false` applies the versions the source has listed already, without a refresh (the source's own check, its
`cache_ttl`, still takes new backups in when it is due).

### mssql_backup_apply_plan()

The statements `mssql_backup_apply` would run, in order. Runs none of them. It takes the same arguments but `refresh` and
`dry_run`, and, like `dry_run := true`, makes no refresh: refresh the source first to see new backups
that its own check (`cache_ttl`) has not taken in yet.

```sql
CALL mssql_backup_refresh('bk');
SELECT version, statement FROM mssql_backup_apply_plan('bk', 'lake');
```

### mssql_backup_import_status()

The source tables a DuckLake follows, one row each: `status` (`live`; `empty`: made by `schema_only`, no version loaded
yet; `dropped`; `inactive`: gone at the source, its lake table kept), `mode`, `key_columns`, `applied_backup_set`,
`lagging` and `reason`, `as_read`, `sorting` and `partitioning` as the lake has them now, whoever set them, and
`history_table` with `history_since`, and `oldest_file_needed`, the oldest backup file needed to go on from the version the
table holds (`NULL` where that is not known).

```sql
FROM mssql_backup_import_status('lake');
```

`parent_schema := 'crm'` shows the import made under that schema; `lake_schema` is then the path, `crm.dbo`. A schema's name
is quoted there where SQL needs it (`"My schema"`), so it can be given to DuckLake's functions as it is.

### mssql_backup_lake_snapshot()

The lake snapshot of the newest version applied that had finished by a time, for DuckLake's `AT (VERSION => …)`:
`snapshot_id` (`NULL` once the snapshot was expired), `backup_set_guid`, `backup_type`, `backup_finish_date`. No row when
none had finished by then.

```sql
SELECT snapshot_id FROM mssql_backup_lake_snapshot('lake', TIMESTAMP '2026-12-22 12:00:00');
```

An import made under a `parent_schema` is asked for with the same `parent_schema := 'crm'`.

### mssql_backup_compare()

How the tables of a DuckLake import differ from the backup, each at the version it holds. Nothing is written.
[What each status means](../backups/ducklake-import.md#comparing-the-lake-with-the-backup).

**Signature:** `mssql_backup_compare(source VARCHAR, lake VARCHAR [, tables := VARCHAR | VARCHAR[], parent_schema := VARCHAR]) -> TABLE`

One row per table: `object_id`, `schema_name`, `table_name`, `lake_schema`, `lake_table`, `version`, `backup_set_guid`,
`status` (`equal`, `differs`, `gone`, `columns_differ`, `not_compared`, `not_followed`), `rows_missing`, `rows_changed`,
`rows_extra`, `rows_in_backup`, `rows_in_lake`, `reason`.

```sql
FROM mssql_backup_compare('bk', 'lake') WHERE status <> 'equal';
FROM mssql_backup_compare('bk', 'lake', tables := ['dbo.orders', 'sales.*']);
```

### mssql_backup_cleanup_old_files()

Delete the backup files `mssql_backup_apply` is done with: those no import of the lake needs to go on. One row per file:
`path` and `backup_finish_date`, the newest backup's in it.
[Which files are needed](../backups/ducklake-import.md#deleting-backup-files-the-lake-no-longer-needs).

**Signature:** `mssql_backup_cleanup_old_files(lake VARCHAR, older_than := TIMESTAMPTZ | cleanup_all := BOOLEAN [, dry_run := BOOLEAN, parent_schema := VARCHAR]) -> TABLE(path VARCHAR, backup_finish_date TIMESTAMP)`

```sql
FROM mssql_backup_cleanup_old_files('lake', older_than := now() - INTERVAL 30 DAY, dry_run := true);
CALL mssql_backup_cleanup_old_files('lake', older_than := now() - INTERVAL 30 DAY);
```

`dry_run := true` lists the files and deletes none. Without it every file listed is deleted, whatever `WHERE` or `LIMIT`
the query has, and the call is refused inside a transaction. The lake may be attached read-only.

### Authentication Test Functions

Connectivity diagnostics that exercise the auth path without a full query.
Details on the auth pages: [Azure AD](../connection/azure.md), [Kerberos / SSPI](../connection/kerberos.md).

| Function | Description |
|---|---|
| `mssql_azure_auth_test(secret [, tenant])` | Test Azure AD token acquisition |
| `mssql_azure_renew_token(context)` | Renew an attached catalog's Azure AD token now (an `interactive` catalog signs in again); returns `step`, `oid`, `tenant`, `expires_at` |
| `mssql_kerberos_auth_test(host [, port])` | POSIX Kerberos: returns OK + SPN / principal / token size, or the verbatim GSSAPI error |
| `mssql_kerberos_auth_test_secret(secret_name)` | Same, reading keytab / SPN override from an MSSQL secret |
| `mssql_winsspi_auth_test(host [, port])` | Windows SSPI peer; `mssql_winsspi_auth_test_spn(spn)` takes an explicit SPN |
