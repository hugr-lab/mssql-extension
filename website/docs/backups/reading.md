---
title: Tables and Rows of a Backup
sidebar_label: Tables and rows
sidebar_position: 3
---

# Tables and Rows of a Backup

What a backup's database holds, and the functions that read it: the catalog, the rows, the columns
of `mssql_backup_info`, and a file that holds several backups.

## Tables and views

`mssql_backup_tables(path)` lists every table of a full backup, one row each, read from the
database's own catalog inside the file -- the user tables and those SQL Server makes for itself (`type`
below); every one is read; `mssql_backup_views(path)` its views with their T-SQL
definitions. A log backup holds no data pages and is refused by itself, and so is a differential: each is
read over its full backup, as a state of [a history](history.md).

```sql
SELECT schema_name, table_name, shape, row_count, decodable, reason
FROM mssql_backup_tables('/backups/sales_full.bak') WHERE type = 'U';

-- One table's columns: the SQL Server type and the DuckDB type the extension reads it as
SELECT c.name, c.sql_type, c.duckdb_type, c.collation, c.is_nullable
FROM (SELECT unnest(columns) AS c FROM mssql_backup_tables('/backups/sales_full.bak')
      WHERE schema_name = 'sales' AND table_name = 'orders');

SELECT schema_name, view_name, definition FROM mssql_backup_views('/backups/sales_full.bak');
```

`mssql_backup_tables` columns:

| column | type | meaning |
|---|---|---|
| `schema_name`, `table_name`, `object_id` | `VARCHAR`, `VARCHAR`, `INTEGER` | |
| `type` | `VARCHAR` | as `sys.objects` says: `U` a user table, `S` a system base table (the catalog's own, `sys.sysschobjs` ...), `IT` an internal table (Query Store's, a queue's messages, change tracking ...) |
| `is_ms_shipped` | `BOOLEAN` | made by SQL Server: every `S` and `IT` table, and a `U` table a feature creates |
| `parent_object_id` | `INTEGER` | an internal table's parent (a queue, the table of an XML index), else NULL |
| `shape` | `VARCHAR` | `heap`, `clustered` or `columnstore` |
| `compression` | `VARCHAR` | `none`, `row`, `page`, `columnstore`, `columnstore_archive` (`level n` for a level the reader does not name); `mixed` when partitions differ |
| `partition_count`, `row_count` | `INTEGER`, `BIGINT` | the row count the catalog keeps (`sys.partitions.rows`); NULL when a partition's count is negative (an upgraded database can hold one until `DBCC UPDATEUSAGE`), or when rows of aborted transactions may be on its pages (accelerated database recovery). For a clustered columnstore it is its rowgroups' rows: the compressed rowgroups' less the rows their delete bitmaps delete, and the open and closed delta stores' (not the tombstones a REORGANIZE leaves until the tuple mover drops them, which `sys.partitions.rows` counts on SQL Server 2022) |
| `created`, `modified` | `TIMESTAMP` | `sys.tables.create_date` / `modify_date` |
| `decodable`, `reason` | `BOOLEAN`, `VARCHAR` | whether `mssql_backup_scan` reads the table, and why not (ROW and PAGE compression and clustered columnstores are read) |
| `fuzzy_status`, `open_transactions`, `stale_transactions` | `VARCHAR`, `INTEGER`, `INTEGER` | `consistent`, `stale`, `dirty` or `stale+dirty` (see [A backup taken under writes](consistency.md)); the transactions whose open changes the table's page copies hold, and those whose finished changes they lack. Under `recovery := true`: `recovered`, `unrecoverable` or `unknown` (see [Reading a table as RESTORE gives it](consistency.md#reading-a-table-as-restore-gives-it)), `0`, `0` |
| `raw_status` | `VARCHAR` | the table's status before recovery -- `fuzzy_status` without it --, so a recovered table still says whether the backup's log tail changed it after its copy |
| `columns` | `LIST(STRUCT(…))` | `column_id`, `name`, `sql_type` (as T-SQL declares it, e.g. `nvarchar(40)`), `type_schema` (the schema of the column's type: `sys` for a system type, the one an alias or CLR type was created in), `system_type_id`, `max_length`, `precision`, `scale`, `collation`, `code_page`, `is_nullable`, `is_identity`, `is_computed`, `is_sparse`, `duckdb_type` (the type the scan returns: the one `TYPE mssql` reads the column as, with `mssql_catalog_native_types` off -- a plain `VARCHAR` for a string --, a `FLOAT[n]` for a `vector(n)`, or for now `BLOB`, its stored bytes, for `xml`, which a later release converts, and for a user CLR type), `decodable` (false only for a column not among the scan's: a computed one not persisted, a sparse table's column set, `COLUMN_SET FOR ALL_SPARSE_COLUMNS`, whose sparse columns are read one by one, and a graph table's internal columns, read when they are named), `reason` (why a column is not converted or not readable) |
| `allocation_units` | `LIST(STRUCT(…))` | the table's allocation units: `au_id`, `type` (`IN_ROW_DATA`, `LOB_DATA`, `ROW_OVERFLOW_DATA`), `rowset_id`, `index_id`, `partition_number`, `compression`, `filegroup_id`, `first_page`, `root_page`, `first_iam_page`, `live_pages` (NULL for now) |
| `partitioning` | `STRUCT(…)` | for a partitioned table (NULL on a filegroup): `function_name`, `scheme_name`, `column_name`, `column_id`, `parameter_type`, `range_right`, `boundaries` (a list of `VARIANT`s in the parameter's type, in boundary order; a NULL boundary is a NULL element), `destinations` (the filegroup of each partition), `next_used`, and `reason` when the reader cannot give it exactly (the boundaries are then NULL, never a partial list; the destinations and `next_used` are still given when only a boundary's value could not be read). The table's rows are read either way |
| `partitions` | `LIST(STRUCT(…))` | every partition: `partition_number`, `rows`, `compression`, `filegroup`, and a clustered columnstore's `rowgroups` (each `rowgroup_id`, `state` -- `invisible`, `open`, `closed`, `compressed`, `tombstone` --, `rows`, and `delta_store`, an open, closed or tombstone rowgroup's delta store rowset); empty for any other table |

`mssql_backup_schemas(path)` lists the database's schemas as `sys.schemas` does (the system schemas
and the roles' included): `schema_id`, `schema_name`, and the `table_count` and `view_count` of the
tables (every one `mssql_backup_tables` lists: `sys` counts its system and internal tables) and user views
in each.

`mssql_backup_columns(path [, schema [, table]])` lists every column of every table (those of schema
`sys` included), one row each, with its state at a glance: `schema_name`, `table_name`, `column_id`, `column_name`,
`sql_type` (as declared: an alias type by its own name, e.g. AdventureWorks' `Name`), `type_schema` (its schema, `dbo` for that `Name`; `sys` for a system type), `system_type`
(the type underneath, declared: `nvarchar(50)`; NULL for a user-defined CLR type), `duckdb_type` (the
type the scan returns a column it reads as; the declared type's otherwise), `state` and `reason`.
The states:

| state | meaning |
|---|---|
| `converted` | read as `duckdb_type` |
| `stored_bytes` | read as its stored bytes (`BLOB`): a `vector` declared as no vector is (its reason says how), and a user CLR type, opaque by design, and a column under Always Encrypted: its ciphertext, whatever type `sql_type` says it is declared as (the keys are the client's; no backup holds them) |
| `not_stored` | a computed column that is not persisted, or a column set: it has no stored value (a column set's sparse columns are read one by one) |

A value stored off row -- `text` / `ntext` / `image`, a MAX type's long value, a value pushed off a
row past 8,060 bytes -- is read like one in row, so it has no state of its own. The `schema` and
`table` arguments are matched as stored (a name that is not there lists nothing). A column's state is its own: a table that `mssql_backup_tables` says is not read keeps its columns' states and says so in each
`reason`, so a query for what will not be read asks for both:

```sql
SELECT table_name, column_name, state, reason
FROM mssql_backup_columns('/backups/sales_full.bak') WHERE state <> 'converted' OR reason IS NOT NULL;
```

`mssql_backup_indexes(path [, schema [, table]])` lists every index of every table, one row each, as
`sys.indexes` and `sys.index_columns` give them (a heap's row included): `schema_name`, `table_name`,
`object_id`, `index_id`, `index_name`, `type` (`heap`, `clustered`, `nonclustered`, `xml`, `spatial`,
`clustered columnstore`, `nonclustered columnstore`, `nonclustered hash`), `is_unique`, `is_primary_key`,
`is_unique_constraint`, `has_filter`, `is_disabled`, `is_hypothetical`, `key_columns` (each its `column_id`,
`name`, `duckdb_name` -- the name the scan reads it under -- and `is_descending`, in key order) and
`included_columns` (a columnstore's columns among them, as the server lists them). `is_row_key` marks the index whose key identifies the table's rows in an import (spec 089 D4): a unique
clustered index, else the primary key, else the unique index the rowid choice of `TYPE mssql` orders first
-- never a filtered, disabled or hypothetical one, nor one with a key column not stored (a computed column that is
not persisted), nullable, or of a type read rounded (`time(7)`, `datetimeoffset(7)`, `datetime2(7)`) or unlike the
server compares it (`sql_variant`, `hierarchyid`, a CLR type); `row_key_reason` says why a unique index is not
it. A copy taken under writes can hold a table's index rows twice (a page split while it was read): that table's
first rows are listed and its key not picked, with the reason. A table with no such index has
no row key: an import matches its rows by `_mssql_rid`. `is_row_key` is the key an import built at this version
picks; one built at an earlier version can keep its own key while it is still a usable key (`keys :=` of
`table_key_changed` in [Changes between states](changes.md)). Under `recovery := true` the indexes are the final catalog's (an index made or dropped in the backup's
log tail). Without it they are the copy's `sysidxstats` and `sysiscols`, which a backup taken while indexes were
being changed can hold stale -- `mssql_backup_tables` reports their `fuzzy_status` --, so `recovery := true` is
the reliable form. Over a history, `version :=` / `as_of :=` pick the state, and `b.indexes()` is the attached
catalog's own:

```sql
SELECT table_name, index_name, key_columns
FROM b.indexes() WHERE is_row_key;
```

A filter on `schema_name`, `table_name` or `view_name` -- `=` a name, `IN` a list, or an `OR` of
those -- makes the listings (and `mssql_backup_columns`) describe only the objects it names: on a
database of thousands of tables, `WHERE table_name = 'orders'` reads the system tables but builds
one table's columns, layout and partitioning. The rows are the same either way, but for one bound: a
call reads at most 1 GiB of views' definitions stored off row, so a narrowed call can give a
definition that the whole listing, past that bound, gives as NULL with its reason. `EXPLAIN` shows
what a call describes (`Describes`).

`mssql_backup_views` columns: `schema_name`, `view_name`, `object_id`, `definition` (the T-SQL text
as stored; NULL for a view created `WITH ENCRYPTION`, which the reader does not de-obfuscate),
`is_encrypted`, `created`, `modified`, `reason`: why a definition could not be read, NULL
otherwise; and `is_indexed`: true for an indexed view (one with a unique clustered index, which
stores its rows), with its `shape`, `compression`, `row_count`, and `decodable` / `scan_reason`
(whether `mssql_backup_scan` reads them, and why not) -- all NULL for a view that stores no rows
(`row_count` also when the count is unknown).

The oracle lane compares both with the server's own catalog of the same database (`sys.tables`,
`sys.columns`, `sys.sql_modules`): per table its id, shape, partitions, rows and dates, per column
its name, type, length, precision, scale, collation and flags, per view its definition (length and
SHA-256), on backups made by SQL Server 2017 to 2025; and `mssql_backup_indexes` with `sys.indexes` and
`sys.index_columns`, per index its name, type, flags, key and included columns.

### System and internal tables

Every table of the database is read, not only the user tables: the system base tables (the catalog's own:
`sysschobjs`, `syscolpars`, `sysobjvalues`, `sysowners`, ...), the internal tables SQL Server keeps for a
feature (Query Store's `plan_persist_*`, a Service Broker queue's `queue_messages_*`, change tracking's
`syscommittab`, ...). They are in schema `sys`, and read as any table: by the scan,
with its types and virtual columns, whatever their shape or storage (a heap, a non-unique key, a ROW- or
PAGE-compressed one). Attached, they are catalog entries:

```sql
ATTACH '/backups/sales_full.bak' AS bk (TYPE mssql_backup);
SELECT id, name, type FROM bk.sys.sysschobjs WHERE type = 'U';
SELECT query_sql_text FROM bk.sys.plan_persist_query_text;
```

Over a path, `mssql_backup_catalog(path, base_table)` is `mssql_backup_scan(path, 'sys', base_table)`:

```sql
SELECT _mssql_page, id, name, type FROM mssql_backup_catalog('/backups/sales_full.bak', 'sysschobjs');
SELECT schema_name, table_name, type, row_count FROM mssql_backup_tables('/backups/sales_full.bak') WHERE type <> 'U';
```

A table is read whole: `sysobjvalues` holds module source and `sysowners` contained users' password
hashes. Whoever holds the backup can read all of it anyway; protecting a backup is encryption's job. The
resource database's tables (`sys.trace_xe_event_map`, ...) are listed by the database but stored in
`mssqlsystemresource`, which a database's backup does not hold: they are not listed.

The tables a feature adds to a database are read as the server holds them. Change tracking's side table is
`sys.change_tracking_<object id>`, a row per change with its operation and the row's key; a change-tracked
table reads with its own columns. Change data capture's tables are user tables of schema `cdc`
(`cdc.<capture instance>_CT` with its `__$` columns, `cdc.lsn_time_mapping`, ...). A ledger table reads
with its `GENERATED ALWAYS` ledger columns, and an updatable one's history table holds the rows it replaced.
A Service Broker queue's unreceived messages are `sys.queue_messages_<object id>`, each body a `BLOB`.

## Rows

`mssql_backup_scan(path, schema, table)` reads a table's rows from a full backup -- any table, those of
schema `sys` included --, typed as
`TYPE mssql` reads them over a connection (`mssql_catalog_native_types` off: a plain `VARCHAR` for a
string). Every collation is converted, the double-byte code pages (Japanese, Chinese, Korean)
included. `geometry`, `geography` and `hierarchyid` are decoded by the same code `TYPE mssql` uses:
`geometry` as `GEOMETRY`, `geography` as `GEOMETRY('OGC:CRS84')` (longitude first), Z / M kept,
`hierarchyid` as its `ToString()` text (`/1/2/`). A curve or FullGlobe, which a `GEOMETRY` cannot hold,
is NULL with one WARNING per column; `geometry_as := 'wkb'` (ISO WKB, the curves included) or
`'native'` (the stored bytes), on the call or as an ATTACH option, reads them, as `TYPE mssql`'s ATTACH
option does. A value whose stored bytes cannot be read as its type (a damaged page) is NULL with one
WARNING per column too, its row read; `mssql_backup_transaction_records` keeps such a row image as its
bytes. A `sql_variant` is a `VARIANT`, each value in its own base type, as `TYPE mssql` reads it (a
string under a collation with no code page here, its bytes, with one WARNING per column). A `datetime2(7)`
is a `TIMESTAMP_NS`, as `TYPE mssql` reads it by default: a value outside 1677–2262 (a temporal table's
period end, 9999-12-31, say) is NULL with one WARNING per column, its row read; `datetime2_7_as :=
'timestamp'`, on the call, as an ATTACH option or as the `mssql_datetime2_7_as` setting, reads the column
as a `TIMESTAMP` over 0001–9999, the 100 ns digit truncated. A `vector(n)` of SQL Server 2025, float32 or float16, is read as a
`FLOAT[n]`, as `TYPE mssql` reads it; a value that is no vector of the declared shape is NULL with one
WARNING per column, its row read. A SQL Server 2025 `json` column is
decoded from the binary form it is stored in: a `JSON` holding the server's own text (what
`CAST(j AS nvarchar(max))` gives, as `TYPE mssql` reads the column), or under `json_as := 'variant'` (on
the call or as an ATTACH option) a `VARIANT` -- the one DuckDB's `CAST(text AS JSON)::VARIANT` gives, an
integer `UBIGINT` / `BIGINT`, any other number `DOUBLE`, its keys sorted (the document is rendered as text first, to
check it, then built from the stored form); a value
that is no json document is NULL with one WARNING per column. An `xml` column, typed or not, is rendered from
the binary XML it is stored in to the text the server gives for `CAST(x AS nvarchar(max))`, a `VARCHAR` as
`TYPE mssql` reads it: `<a/>` for an empty element, the server's escapes, a typed value in its canonical form
(`1.5`, `1.0E300`, `2024-01-02T03:04:05Z`); a value in a form the reader has not seen measured is NULL with
one WARNING per column. A user CLR type is returned as its stored bytes, a `BLOB`, and so is a column under
Always Encrypted, whose stored bytes are its ciphertext (what the server returns to a client without the keys); no column is refused for
its type. Sparse columns are read like the others, from the row's sparse vector. A column the scan
cannot read -- a computed column that is not persisted, or a column set (neither has a stored value; a
column set's sparse columns are read one by one) -- is left out of `SELECT *`; a query that names it is
refused, with the reason (`mssql_backup_tables.columns`).

A value compressed by `XML_COMPRESSION = ON` (SQL Server 2022 on) reads the same. Turning the option on or off
rebuilds the table and rewrites the values it compresses, and `mssql_backup_table_changes` compares an `xml`
value as it is stored: a keyed table lists those rows as updates whose values are equal, a heap lists its rows
deleted and inserted, as any `REBUILD` of one, and `rid_moves` does not pair the ones whose `xml` was compressed.

Values stored off row are read like the others: `text` / `ntext` / `image`, a `varchar(max)` /
`nvarchar(max)` / `varbinary(max)` / `xml` value too long for its row, and a value a row past 8,060
bytes pushed off (row-overflow), up to 2^31 − 1 bytes a value. Each is assembled from the pieces
SQL Server stored it in and checked as it is: every piece holds at least the bytes the value's tree
says it does, lies in the partition's own LOB or row-overflow pages, and is used once. A value is
reserved before it is read, within half of `max_memory` (below); one of a mebibyte or more is copied
or decoded straight into its result.
Over object storage a value of three of DuckDB's cache blocks or more (6 MiB by default) has its pieces
fetched side by side before it is assembled -- a page's `varchar(max)` / `nvarchar(max)` / `varbinary(max)`
values together; a `text`, `ntext` or `image` value alone -- a window at a time (up to
128 MiB, each thread's a share of a sixteenth of `memory_limit`), its tree read a level a round;
a clustered columnstore's segments and dictionaries too. Not under `max_threads := 1`, DuckDB's `threads` at 1, for a
local file, for a file whose reads DuckDB's file cache does not keep, or for a compressed or encrypted backup under
`strict_layout` (its chain is walked from its start). Under `max_threads := 1` or `threads` at 1 a backup in object
storage is read one request at a time: a read DuckDB would fetch as several of its cache blocks side by side is
fetched a block at a time.

An indexed view is read the same way: `mssql_backup_scan(path, schema, view)` returns the rows its
unique clustered index stores (`_mssql_rid` its clustered key), the rows `SELECT … WITH (NOEXPAND)`
returns on the server. A view without one stores no rows and is refused by name. Its columns are
the scan's (`DESCRIBE`); `mssql_backup_columns` lists the tables'.

The scan runs on DuckDB's threads (`threads`); `max_threads := n` uses fewer for one call (a value
above `threads` is clamped to it, with a warning in `duckdb_logs`). `max_memory := '2GB'` bounds
the memory one call reserves for decoding to half of it (default `memory_limit`, which it cannot
exceed): tasks wait for each other's memory, and a table whose rows cannot be decoded within it is
refused by name. Rows come in page order, which DuckDB keeps where insertion order is preserved.

```sql
SELECT * FROM mssql_backup_scan('/backups/sales_full.bak', 'sales', 'orders');

-- On two threads at most
SELECT count(*) FROM mssql_backup_scan('/backups/sales_full.bak', 'sales', 'orders', max_threads := 2);

-- Import into DuckDB
CREATE TABLE orders AS SELECT * FROM mssql_backup_scan('/backups/sales_full.bak', 'sales', 'orders');
```

A graph table (`AS NODE` / `AS EDGE`, SQL Server 2017 on) has the columns its `SELECT *` has on the server:
`$node_id_…`, or `$edge_id_…`, `$from_id_…` and `$to_id_…`, and its own. The `$` ones are stored nowhere; they are
computed from the row's internal columns as the server computes them, a JSON text of the table's schema and name
as the backup's catalog has them (`{"type":"node","schema":"dbo","table":"person","id":0}`), NULL for an end
whose table was dropped. The internal columns (`graph_id_…`, `from_obj_id_…`, `from_id_…`, `to_obj_id_…`,
`to_id_…`) are left out of `SELECT *`, and read when a query names them, which SQL Server refuses. A node
table renamed, moved to another schema or dropped between two backups changes the text of the ids that name it
and no row: `mssql_backup_table_changes` lists nothing for it, so a copy kept from the changes holds the old
text.

Four virtual columns, which `SELECT *` leaves out:

| column | type | meaning |
|---|---|---|
| `_mssql_page` | `VARCHAR` | the row's page: `'01'`, then its file and page number in hex (14 characters) |
| `_mssql_rid` | `BLOB` | the row's identity: a heap row's original place (its `%%physloc%%`, after a byte `0x00`), a clustered row's key (after `0x01`), stable across index rebuilds |
| `_mssql_page_lsn` | `DECIMAL(25,0)` | the LSN of the page's last change, in `RESTORE HEADERONLY`'s numeric form |
| `_mssql_lob` | `BLOB` | the row's values stored off row and the pages that hold them -- every one of the row's, whichever columns are selected -- in a format of the reader's own (versioned by its first byte), for a later differential backup's import; NULL for a row with none (a `text` / `ntext` / `image` value updated to NULL keeps its place off row, so its row has a map). It maps a value's tree as the row points to it: a value read as NULL because a page of it became live while the backup ran (see [A backup taken under writes](consistency.md)) keeps its entry when only its data, not its tree, is on that page |

A ROW- or PAGE-compressed table, or partition, is read like an uncompressed one: the same values, the
same `_mssql_rid`; a PAGE page's values are rebuilt from its anchor record and dictionary, so a row reads
alike on any page, and its changes between two backups (`mssql_backup_table_changes`) are compared by
value, not by its compressed bytes -- a table rebuilt whole is no change. A table with a clustered columnstore index
is read too (its compressed rowgroups column by column, its delta stores as rowstore, its delete bitmaps applied;
its row changes are listed too, [A clustered columnstore's row changes](changes.md#a-clustered-columnstores-row-changes)), within `max_memory`: a rowgroup's segment of more than
64 KiB is read a window at a time, a smaller one whole, and a dictionary its rowgroups share is decoded once.
Each chunk reserves what the task's reader holds; between the scan's calls the reader keeps it, at most what its last
chunk reserved, unreserved. Under `fuzzy := 'warn'` a segment's page that is pending in the backup's copy gives the
rowgroup's rows before it and passes over the rest of the rowgroup. Refused by name: a column the scan
cannot read, when it is named (above); a
value stored off row that cannot fit in half of `max_memory` even with nothing else of the scan
held, or in DuckDB's memory (named by its row's `_mssql_rid`, its page and slot, and its columns and
sizes), or whose stored pieces do not form its tree. A backup taken under writes is read as its data pages hold it, which may differ
from what `RESTORE` makes of it by replaying the log tail: each table says whether it does ([Backups under writes](consistency.md)).

A query's filters skip a clustered columnstore's compressed rowgroups that cannot hold a row they pass: a filter on one
column -- a comparison, a range, `IN` -- against each rowgroup's segment's minimum and maximum, for the numeric, date
and time columns (not strings; `IS NULL` skips none). The filters are still applied to every row read, so the rows are the
same; the rowgroups skipped are not read nor decoded (`duckdb_logs` says how many, at the INFO level).

The oracle lane restores every fixture backup of SQL Server 2017 to 2025 and compares each table's
rows with `mssql_backup_scan`'s, both ways, through `TYPE mssql`.

## Columns

`mssql_backup_info` returns one row: the backup set the files hold.

| column | type | meaning |
|---|---|---|
| `position` | `INTEGER` | the backup set's position on the media (RESTORE's `FILE = n`) |
| `backup_sets` | `INTEGER` | how many backup sets the files hold (`BACKUP … WITH NOINIT` appends them; RESTORE HEADERONLY lists each); NULL when not known: the file's last block lists no filemarks and a set may follow those read |
| `backup_type` | `VARCHAR` | `full`, `differential` or `log`; `file` / `file differential` for a file or filegroup backup (HEADERONLY's types 4 / 6), `partial` / `partial differential` for one of `READ_WRITE_FILEGROUPS` (7 / 8) |
| `is_copy_only` | `BOOLEAN` | `BACKUP … WITH COPY_ONLY` |
| `backup_set_guid` | `UUID` | the backup set's GUID |
| `first_lsn`, `last_lsn`, `checkpoint_lsn`, `database_backup_lsn` | `DECIMAL(25,0)` | as `RESTORE HEADERONLY` prints them |
| `differential_base_lsn`, `differential_base_guid` | `DECIMAL(25,0)`, `UUID` | a differential's base; NULL for any other backup |
| `database_name`, `server_name` | `VARCHAR` | |
| `database_version`, `compatibility_level`, `collation_name` | `INTEGER`, `INTEGER`, `VARCHAR` | the database's, when it was backed up |
| `family_guid`, `recovery_fork_id`, `first_recovery_fork_id`, `fork_point_lsn`, `binding_id` | `UUID`, `UUID`, `UUID`, `DECIMAL(25,0)`, `UUID` | the database's identity and recovery fork; `fork_point_lsn` is set only for a log backup that spans a fork point (then `first_recovery_fork_id` is the parent fork), as in `RESTORE HEADERONLY` |
| `backup_name`, `description`, `user_name`, `machine_name`, `software_version` | `VARCHAR` | `software_version` is the server's, e.g. `17.0.4075` (only `17.0` when the backup does not record the build) |
| `database_creation_date`, `backup_start_date`, `backup_finish_date` | `TIMESTAMP` | the server's local time, as `RESTORE HEADERONLY` prints them |
| `media_set_guid`, `family_count`, `family_sequence_number` | `UUID`, `INTEGER`, `INTEGER` | the media set; `family_sequence_number` only when one file is given |
| `compressed`, `compression_algorithm` | `BOOLEAN`, `VARCHAR` | `MS_XPRESS`, `ZSTD` or `QAT_DEFLATE`; NULL for an uncompressed backup |
| `encrypted`, `encryptor_thumbprint` | `BOOLEAN`, `BLOB` | `BACKUP … WITH ENCRYPTION`, and the SHA-1 thumbprint of the certificate it was encrypted by (HEADERONLY's EncryptorThumbprint) |
| `key_algorithm` | `VARCHAR` | the backup's key: `aes_128`, `aes_192`, `aes_256` or `triple_des_3key` (HEADERONLY's KeyAlgorithm); NULL without the key, which alone tells it |
| `tde`, `tde_thumbprint` | `BOOLEAN`, `BLOB` | a backup of a TDE database, and the thumbprint of the certificate its database encryption key is wrapped by |
| `has_backup_checksums` | `BOOLEAN` | `BACKUP … WITH CHECKSUM` |
| `is_damaged`, `has_incomplete_metadata` | `BOOLEAN` | HEADERONLY's `IsDamaged` (a backup taken `WITH CONTINUE_AFTER_ERROR` of a damaged database) and `HasIncompleteMetaData` (a tail-log backup `WITH NO_TRUNCATE` of a database whose data file is gone): said, not refused -- such a tail-log backup is a version of a history and reads as `RESTORE` gives it |
| `backup_size`, `compressed_size` | `BIGINT` | `BackupSize` / `CompressedBackupSize`; equal for an uncompressed backup; `compressed_size` NULL when the backup does not record it |
| `page_count` | `BIGINT` | NULL for now |
| `log_tail_bytes` | `BIGINT` | the bytes of log the backup carries |
| `consistent`, `open_transactions`, `committed_after_checkpoint`, `rolled_back_after_checkpoint` | `BOOLEAN`, `INTEGER`, `INTEGER`, `INTEGER` | from the backup's log tail (see [A backup taken under writes](consistency.md)): no transaction open at the backup's end and none committed or rolled back after its checkpoint; the transactions open, and those committed / rolled back with a row change after the checkpoint (or extents set after it by a transaction that changed rows: a rolled-back `TRUNCATE` gives its extents back so) (a rolled-back one makes `consistent` false: whether a page copy holds what it undid is the tables' `fuzzy_status`). NULL for a log backup, and with a WARNING when the tail cannot be read whole |
| `recovery_model` | `VARCHAR` | `FULL`, `BULK_LOGGED` or `SIMPLE` |
| `files` | `LIST(STRUCT(…))` | the database's files: `logical_name`, `physical_name`, `type` (`data` / `log`), `file_id`, `filegroup_id`, `filegroup_name`, `size_bytes`, `max_size_bytes`, `create_lsn`, `unique_id`, `backup_size_bytes` (NULL for now), `is_present` (FILELISTONLY's IsPresent: the file is in this backup), `tde_thumbprint` (FILELISTONLY's TDEThumbprint: a TDE database's data files) |

### Memory-optimized tables

A memory-optimized table (In-Memory OLTP) reads as `RESTORE` gives it, from a full, a differential or, in a history, a
log backup's version: the checkpoint files the data backup carries, then every transaction its log and the logs after it
commit, with `recovery := true` or without. Its row changes are listed between any two versions as any table's are.
`mssql_backup_tables` marks it `is_memory_optimized`, its `row_count` NULL (the database's catalog holds none). A
`SCHEMA_ONLY` table has no rows, as after a `RESTORE`.

The memory-optimized tables of a SQL Server 2014 backup are not read yet: `mssql_backup_tables` says `decodable` false
with the reason, and the other tables are read.

## FILESTREAM columns and FileTables

A `varbinary(max) FILESTREAM` column, a FileTable's `file_stream` among them, reads as a `BLOB` of the file's bytes: the
backup carries the files, and each row says which is its own. A file a differential or a log backup does not carry is
read from the backup under it. A value whose file none of them carries, or one longer than 2 GB, is NULL with a WARNING;
`fuzzy := 'error'` refuses the table instead. Leave the column out of the query when its values are not needed: a scan
then does not read their files (a change listing reads those of the changed rows all the same). Opening a backup lists its files, so one of millions of files opens slowly over a network.

The change functions tell such a value by its file's name: an `UPDATE` writes a file of another name. A FileTable's file
changed through the share keeps its name, and is told by the row's other columns alone (its size and times).

Checked on backups of SQL Server 2022; other versions were not checked.

## Files of several backup sets

`BACKUP … WITH NOINIT` appends a backup set to a file that exists: a full, its differentials and log backups, even
another database's, one after another in one file. Each set is read by its position, `RESTORE`'s `FILE = n`:
`position :=` on every function that takes backup files, and `diff_position :=` for the differential's files beside
`diff :=` (the same file or others). `ATTACH … (TYPE mssql_backup)` takes `position` and `diff_position` as options.
The sets are found from the filemark list in the file's last block, so a set deep in a large file is reached with
no walk through the ones before it; a file of hundreds of sets (a log backup appended every few minutes) reads one
more block per 250 sets. `position :=` does not go beside an attached backup's name: its ATTACH says which sets.

```sql
-- What the file holds: RESTORE HEADERONLY lists the sets; here, one at a time
SELECT position, backup_type, backup_name, last_lsn
FROM mssql_backup_info('/backups/sales.bak', position := 2);

-- The full at position 1 with the differential at position 2 of the same file
SELECT count(*)
FROM mssql_backup_scan('/backups/sales.bak', 'dbo', 'orders',
                       diff := '/backups/sales.bak', diff_position := 2);

ATTACH '/backups/sales.bak' AS sales_pair
  (TYPE mssql_backup, diff '/backups/sales.bak', diff_position 2);
```

A history (`mssql_backup_snapshots`, `ATTACH … (history true)`, `version :=`) takes every set of every file as a
backup of its own and pairs fulls, differentials and log backups itself; `mssql_backup_snapshots` lists each
version's positions beside its files (`full_position`, `diff_position`, `log_positions`). A set of another database
in the same file is left out of the history with a WARNING that names it by its path and position, and so is a set
that does not read; the file's other sets are read. That takes the filemark list a finished file ends with: in a file
that has none (cut short, or a set still being appended), a set whose blocks do not read hides the sets after it, and
those are read once a refresh finds the file whole. A refresh of a file appended to reads its new sets: a set read
before is kept when the file still holds it where it was, checked by its backup set GUID. It is not opened again, so
damage done to its headers since is not seen: a fresh ATTACH, which opens every set, can list fewer versions than a
refreshed one.
`position :=` does not go beside `version :=`: a history picks the sets.

With no `position :=`, a file of several sets reads its first, as `RESTORE` reads `FILE = 1`, and a WARNING says how
many the file holds, once per query; naming `position := 1` says that set is the one meant. `mssql_backup_info`'s
`backup_sets` gives the count; it is NULL when the count is not known: the file's last block lists no filemarks (cut
short, or a set still being appended) and a set may follow those read. The error for a `position` past them names
how many were read.

SQL Server keeps a file's sets alike: it refuses to append a compressed set to uncompressed media or the reverse,
and any set to an encrypted media set.
