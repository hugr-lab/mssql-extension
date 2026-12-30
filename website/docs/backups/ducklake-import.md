---
title: Backups into DuckLake
sidebar_position: 7
---

# Backups into DuckLake

`mssql_backup_apply` keeps a [DuckLake](https://ducklake.select) in step with a SQL Server database from its backup
files alone: no SQL Server instance, no `RESTORE`, no load on the source. Each backup -- a full, a differential or a log
backup -- becomes a snapshot of the lake, and that snapshot holds the rows `RESTORE` gives at that backup.

```sql
INSTALL ducklake;
LOAD ducklake;

ATTACH 's3://backups/sales/*' AS bk (TYPE mssql_backup, history true, recovery true);
ATTACH 'ducklake:sales.ducklake' AS lake (DATA_PATH 's3://lake/sales/');

SELECT version, backup_type, backup_finish_date, snapshot_id, tables_changed, rows_inserted, rows_updated, rows_deleted
FROM mssql_backup_apply('bk', 'lake');
```

| version | backup_type | backup_finish_date | snapshot_id | tables_changed | rows_inserted | rows_updated | rows_deleted |
|---:|---|---|---:|---:|---:|---:|---:|
| 1 | full | 2026-12-22 10:31:29 | 3 | 2 | 0 | 0 | 0 |
| 2 | log | 2026-12-22 10:31:31 | 4 | 1 | 0 | 0 | 20 |
| 3 | log | 2026-12-22 10:31:32 | 5 | 1 | 5 | 1 | 5 |

The first call loads the tables, each in a snapshot of its own before the first version's; the `rows_*` columns do not
count those rows. Run the same call again after new backups arrive, on a schedule for example: it reads the folder anew,
applies the versions after the last one applied, and returns one row for each. With nothing new it returns no row. A
backup that arrives after a newer one was applied gets no snapshot; the newer one has its changes already.

```mermaid
flowchart LR
  F[".bak / .trn files"] --> H["ATTACH … history true, recovery true"]
  H --> A["mssql_backup_apply"]
  A --> L["DuckLake: a snapshot per backup"]
  A --> R["__mssql_backup: what was applied"]
```

## What it needs

- **The source** is a [history of backups](history.md) attached with `history true` and
  `recovery true`. The second makes every version read
  [as `RESTORE` gives it](consistency.md#reading-a-table-as-restore-gives-it); without it the call is refused. Encrypted and
  TDE backups need their key in a secret, as for any other read ([Encrypted and TDE backups](encryption.md)).
- **The target** is an attached DuckLake, writable, of DuckLake's format 1.1 or later. One of format 1.0 is refused: attach
  it with `AUTOMATIC_MIGRATION true`, which upgrades it for good. No other catalog type is accepted.
- **No open transaction**: each version is committed in a transaction of its own, so the call is refused between `BEGIN`
  and `COMMIT`.

Only the changes between two versions are read and written where the backups tell them, so a step costs what changed,
not what the database holds. Keep the files of the version the lake holds -- its full backup, and the differential and
log backups over it -- until a newer full backup that is not `COPY_ONLY` is applied (differentials are never based on a
copy-only one); older files can be removed. If that version is no longer
among the files, or the database was restored to an earlier point, the next version is compared with the lake row by row
and only the differences are written.

## Which versions and which tables

| Parameter | Default | Description |
|---|---|---|
| `step` | `'each'` | `'each'` applies every version after the last one applied, `'latest'` only the newest, an `INTERVAL` a version that finished at least that long after the last one applied |
| `until` | | Stop at this backup set (its GUID) or at the last version finished by this `TIMESTAMP` |
| `schemas`, `tables` | all user tables | Patterns: `schemas := 'sales'`, `tables := ['dbo.*', 'sales.orders']`. Fixed at the first call |
| `initial_load` | `'per_table'` | A new table is loaded in a commit of its own before its version's; `'atomic'` loads it in the version's commit |
| `parent_schema` | the lake's root | Import into schemas under this one: see [below](#several-databases-in-one-lake) |
| `schema_only` | `false` | Make the lake's tables and load nothing: see [below](#setting-up-the-tables-before-the-first-load) |
| `repair` | | Apply nothing, put these tables back to the version they hold: see [below](#a-table-another-writer-changed) |
| `dry_run` | `false` | Return the statements instead of running them, as `mssql_backup_apply_plan('bk', 'lake')` does |

## What a table looks like in the lake

A lake table has its source's schema, name and column names. The types are those the backup is
[read as](../reading/types.md), but for what DuckLake does not store as it is:

- a `vector` is a `LIST`;
- a `geography` is a `GEOMETRY` without its CRS, which the registry keeps;
- a computed column that is not `PERSISTED` is not there: a backup holds no value of it. A warning names it; compute it in
  a view over the lake table;
- a `json` column is a `VARIANT`, or its text as `VARCHAR` when its documents hold more than 1000 distinct keys at the
  time the column is made in the lake. `json_type := 'varchar'` makes every one text.

A table with a primary key or another unique key is followed by it. A table with none gets a column `_mssql_rid`, the
place of the row in the source file, and is followed by that.

The lake table is sorted by the clustered key and partitioned after the source's partition function where that fits.
`sorting := MAP {'dbo.orders': 'customer_id'}` and `partitioning := MAP {'dbo.orders': 'month(created)'}` set another
layout, in DuckLake's own syntax.

### Setting up the tables before the first load

`schema_only := true` makes the lake's tables from the backup and loads nothing. Set them up with DuckLake's own
statements, then apply:

```sql
FROM mssql_backup_apply('bk', 'lake', schema_only := true);

ALTER TABLE lake.dbo.orders SET PARTITIONED BY (year(created), month(created));
ALTER TABLE lake.dbo.orders SET SORTED BY (customer_id);
CALL lake.set_option('parquet_compression', 'zstd', schema => 'dbo', table_name => 'orders');

FROM mssql_backup_apply('bk', 'lake');
```

Until a version is applied, `mssql_backup_import_status` shows such a table with the status `empty`. Called again,
`schema_only` makes the tables that are still missing, and gives those still empty the `modes`, `retain`, `keep_history`,
`sorting` and `partitioning` of the new call. A new `sorting` or `partitioning` alone is set in place. Any other of these
makes the empty table again, with its partitions, sort and table options but without its comments and
`skip_stats_columns`. A layout you set in the lake wins over the call's: a warning says so. A mode
or a history for a table already loaded is refused there: give it to a call that applies a version. The first load may be of a later version than the one the tables
were made for: they are brought to its columns first.

Names in `modes`, `retain`, `keep_history`, `sorting` and `partitioning` are those of the version a call applies. A table
given a history by `schema_only` and renamed at the source afterwards keeps it under the new name. With no `schema_only`,
a first call that starts at the later version (`step := 'latest'`) must be given the new name.

A table or view you made yourself under a name the import needs is refused before anything is loaded: only the import
knows which columns it must have. Rename or drop it, let `schema_only` make the table, and set that one up.

### What you can change in the lake

You can change these before the first load or at any time after it:

| Change in the lake | What the next call does |
|---|---|
| Partitions, sort, table options (compression, file and row group size, inlining) | Keeps them |
| Comments, column defaults, encryption | Keeps them |
| Tables and views of your own, in any schema, under names the source does not use | Leaves them alone |
| Compaction, flushing inlined data, expiring snapshots | Goes on as before |
| Rows inserted, updated or deleted in an applied table | Stops and names the table |
| A column of an applied table added, dropped, renamed, given another type or `NOT NULL` | Stops and names the table |
| An applied table renamed or dropped | Stops and names the table |

New partitions apply to rows written from then on, as in any DuckLake. Changes at the source affect your settings so:

- **A column is renamed:** partitions and sort follow it.
- **The column a table is partitioned or sorted by is dropped,** or gets a type DuckLake cannot change it to: that setting
  is reset, a warning names the table, and the import goes on.
- **A table moves to another schema:** it is made again there with its partitions, sort and table options. Its comments and
  the option `skip_stats_columns` are not carried over.

**Schema changes are made in place.** A column renamed, added, dropped or changed at the source is changed so in the lake
table, and a renamed table is renamed. Earlier snapshots keep the schema they had. An added column comes last, so
`SELECT *` can order columns otherwise than the source does.

## Several databases in one lake

`parent_schema` puts everything one import writes under a schema of the lake, so the lake can hold the backups of several
databases beside tables of your own:

```sql
FROM mssql_backup_apply('crm_bk', 'lake', parent_schema := 'crm');
FROM mssql_backup_apply('erp_bk', 'lake', parent_schema := 'erp');

SELECT count(*) FROM lake.crm.dbo.orders;
```

The source's `dbo.orders` is `lake.crm.dbo.orders`. Each parent is an import of its own, with its own progress, modes and
histories, and follows one database. Give the same `parent_schema` to every call about that import,
`mssql_backup_import_status`, `mssql_backup_compare`, `mssql_backup_lake_snapshot` and `mssql_backup_cleanup_old_files`
among them. A call that leaves it out means the import at the lake's root; if there is none yet `mssql_backup_apply`
starts one, with a warning that the lake holds others.

DuckLake's own functions take the schema as a path: `CALL lake.set_option('parquet_compression', 'zstd', schema =>
'crm.dbo', table_name => 'orders')`.

`duckdb_tables()` shows only the last part of a schema's name, `dbo` for both. Its `schema_oid` tells them apart:

```sql
SELECT s.parent_schema, t.schema_name, t.table_name
FROM duckdb_tables() t
JOIN duckdb_schemas() s ON s.oid = t.schema_oid AND s.database_name = t.database_name
WHERE t.database_name = 'lake';
```

## Reading the lake as of a backup

Each version is a snapshot, so DuckLake's time travel reads the database as it was.
`mssql_backup_lake_snapshot('lake', t)` finds the snapshot of the newest version that had finished by `t`:

```sql
SET VARIABLE at_noon = (SELECT snapshot_id FROM mssql_backup_lake_snapshot('lake', TIMESTAMP '2026-12-22 12:00:00'));

SELECT count(*) FROM lake.dbo.orders AT (VERSION => getvariable('at_noon'));
```

Take the snapshot from this function, not from a commit's time: a version is committed when it was applied, which can be
long after the backup finished. Finish times are the source server's local time, as in every backup.

## Keeping deleted rows

By default a lake table mirrors its source: a row deleted there is deleted in the lake's next snapshot. For a source that
purges old rows, a table can keep them instead:

```sql
FROM mssql_backup_apply('bk', 'lake',
    modes  := MAP {'dbo.audit_log': 'accumulate'},
    retain := MAP {'dbo.orders': {'column': 'created_at', 'older_than': INTERVAL 1 YEAR}});
```

| Mode | A row deleted at the source |
|---|---|
| `mirror` (default) | is deleted |
| `accumulate` | stays |
| `retain` | stays if its date was older than `older_than` when the backup finished (a purge), else, or with no date (`NULL`), is deleted |

A table that keeps rows has a column `_mssql_deleted_at`: `NULL` in a live row, the finish time of the backup that no
longer had it in a kept one.

```sql
SELECT * FROM lake.dbo.orders WHERE _mssql_deleted_at IS NULL;   -- what the source has
SELECT * FROM lake.dbo.orders;                                   -- and what it had
```

- The rows a `TRUNCATE` or a `SWITCH OUT` removed are kept in both modes, whatever their age, and so are those missing
  when a table is compared as a whole (after a rebuild or a restore).
- `retain` compares a `datetimeoffset` in UTC, but the backup's finish time is the source server's local time, so the age
  is off by the server's UTC offset.
- A column dropped at the source stays, with the values the kept rows had. When the source uses its name again the new
  column is `<name>__v2`.
- A table dropped at the source keeps its lake table, every row marked as deleted.
- A key deleted and used again between two versions reads as an update, so its older row is not kept.
  In a table with no key, any new row stored in the place of a deleted one does the same, so many deleted rows can be
  lost. [`keep_history`](#every-change-of-a-table) keeps them, and the values an update replaced: use it as well where
  that matters.

`modes`, `retain` and `keep_history` take names of tables (`schema.table`, in any case) or patterns of them:

```sql
FROM mssql_backup_apply('bk', 'lake',
    modes := MAP {'dbo.*': 'accumulate', 'dbo.log_*': 'mirror', 'dbo.log_audit': 'accumulate'},
    keep_history := ['sales.*']);
```

A table's own name goes before a pattern, and a pattern with more letters before one with fewer. Of two with as many, the
one that keeps more is taken, and of two `retain` rules the one that sorts first (`dbo.*a` before `dbo.a*`). In a table
name that holds `*`, `?` or `[` itself, put a backslash before that character: `'dbo.t\[1]'`. `sorting` and `partitioning`
take names only, and refuse a pattern; a name that fits no table is passed over there.

The settings are remembered, so later calls need not repeat them, and a table made at the source later takes its
pattern's. In `modes`, `retain` and `keep_history` a name or a pattern that fits no table is refused, so a typing mistake
does not pass unseen. A new setting takes effect with the next version applied: a call with nothing to apply refuses it.

With `retain` given by a pattern, a table that has no such date column keeps every row, and a warning names it. A pattern
none of whose tables has it at a version applied is refused.

:::warning
Setting a table back to `mirror` deletes its kept rows and the columns only they had, and drops the lake table of a table
already gone at the source. Only older snapshots still have them, until they are expired.
:::

A table never keeps less because of a rename: going back to a mode that keeps less takes a call that gives the table's
current name that mode.

## Every change of a table

`keep_history` writes every row change of a table to a second lake table beside it, `<table>__history`:

```sql
FROM mssql_backup_apply('bk', 'lake', keep_history := ['dbo.orders']);

SELECT _mssql_time, _mssql_op, _mssql_cause, order_id, status
FROM lake.dbo.orders__history WHERE order_id = 4711 ORDER BY _mssql_lsn;
```

| Column | Description |
|---|---|
| `_mssql_op` | `insert`, `delete`, or `update_preimage` and `update_postimage`: an update's old and new row |
| `_mssql_cause` | `NULL` for an ordinary change; otherwise what removed or changed the rows, below |
| `_mssql_backup_set`, `_mssql_lsn`, `_mssql_time` | The backup the change came with: its backup set, last LSN and finish time |
| the table's columns | The row |

| `_mssql_cause` | Meaning |
|---|---|
| `truncate`, `switch_out` | The rows went with a `TRUNCATE` or a `SWITCH OUT` |
| `drop` | The table was dropped at the source |
| `reload` | The table was compared as a whole: it was rebuilt, got another key, or the database was restored |
| `as_read`, `as_read_healed` | See [below](#tables-that-cannot-be-recovered) |

The rows a table is first loaded with are not logged. The history starts at the version that turned it on:
`history_since` in `mssql_backup_import_status`. The list given replaces the one before it; `keep_history := []` turns
every history off and leaves the tables there. Changes made and undone between two versions applied are in no backup's
state, so are not in the history either.

### A table as of a time, from its history

Time travel needs the snapshot. Once `ducklake_expire_snapshots` has removed it, the history still gives the table as it
was: take the live rows, put back what was removed after the time, and take away what was added after it. The time must
not be before the table's `history_since` (in `mssql_backup_import_status`): the changes before it are not in the
history, and the query would return wrong rows without an error.

```sql
SET VARIABLE t = TIMESTAMP '2026-12-22 10:31:31';

(
    SELECT order_id, status FROM lake.dbo.orders
    UNION ALL
    SELECT order_id, status FROM lake.dbo.orders__history
    WHERE _mssql_op IN ('delete', 'update_preimage') AND _mssql_time > getvariable('t')
)
EXCEPT ALL
SELECT order_id, status FROM lake.dbo.orders__history
WHERE _mssql_op IN ('insert', 'update_postimage') AND _mssql_time > getvariable('t');
```

`UNION ALL` and `EXCEPT ALL` matter: a table with no key can hold equal rows. Things to adjust:

- **A table that keeps deleted rows**: read its live rows only, `FROM lake.dbo.orders WHERE _mssql_deleted_at IS NULL`.
- **A column that changed its type** since `t`: if the history has a column `<name>__v1`, the older values are there, in
  their old type, and `<name>` is `NULL` in those rows. Read both in the two history parts, `coalesce(status, status__v1::VARCHAR) AS status`,
  with the type the table has now.
- **A column added since `t`** did not exist then: leave it out. One dropped since is in no live row, so it cannot be put
  together this way. Where the snapshot is still there, `AT (VERSION => …)` has it.
- **A table dropped at the source** since `t`: a mirrored one has no lake table any more, so leave out the first `SELECT`.
  Its last rows are in the history, as `delete` with the cause `drop`.

## Tables that cannot be recovered

A backup taken under writes is recovered from the log it carries. Should a table's part of that log be something the
reader cannot follow, `unrecoverable` decides:

| `unrecoverable` | What happens |
|---|---|
| `'skip'` (default) | The table stays at the version it holds, named in `tables_skipped`, and catches up at the first version that recovers it |
| `'as_read'` | The table is taken as the backup copied it, with a warning: changes that never committed may show, others may be missing. The first version that recovers it puts it right. After a log backup it stays behind as under `'skip'` |
| `'strict'` | The call stops before that version |

What was taken as read stays marked: `tables_as_read` and `tables_healed` in the call's result and in
`lake.__mssql_backup.imports` name the tables of each version, and a history has the causes `as_read` and
`as_read_healed`. Rows with these two causes can also be the source's own changes of that step: the two are not told
apart.

## Checking and running it

`mssql_backup_import_status('lake')` lists the tables the lake follows: whether each is live, its mode and key, its
partitions and sort, the version it holds, and why it is behind if it is.

```sql
SELECT table_name, status, mode, key_columns, lagging, reason, history_since
FROM mssql_backup_import_status('lake');
```

- **Several calls at once are safe.** No version is applied twice: the later call sees the other's commit and goes on
  from there. A step that loses to another writer, or to the lake's own maintenance (files merged, inlined rows
  flushed), is tried again, `conflict_retries := 3` times by default.
- **A call cut short loses nothing committed.** The next one goes on from the last version applied.
- **A backup that arrives late is not applied afterwards.** Once a newer version is in the lake, one older than it gets
  no snapshot of its own: its changes came with the newer one. Where every version matters, copy the files in the order
  they were made.
- **The applied tables belong to `mssql_backup_apply`.** Rows or columns another writer changed in them stop the next
  call, which names the table. [`repair`](#a-table-another-writer-changed) puts it back; `foreign_writes := 'ignore'`
  goes on and leaves it as it is. Tables of your own in the same lake are not touched, and neither compaction nor
  inlined-data flushes count as a change.
- **The registry** is the schema `__mssql_backup` of the lake: the versions applied (`imports`), the tables and their
  columns with their SQL Server types, and the views' T-SQL definitions, which the lake cannot run. Do not change it: a
  lake that lost it is refused rather than loaded again.
- **Old snapshots** are removed with DuckLake's own functions. `mssql_backup_apply` expires none.

### How long an import takes

A new lake loaded from a full of 77 MB and log backups that each change about 6,500 rows, on 8 threads with a
`memory_limit` of 4 GB, local files:

| Log backups after the full | 1 | 4 | 16 | 64 | 64, a differential after every 16 |
|---|---|---|---|---|---|
| Every version, a snapshot each | 1.4 s | 3.4 s | 14 s | 84 s | 55 s |
| The newest version alone (`step := 'latest'`) | 1.0 s | 1.0 s | 1.3 s | 2.3 s | 1.3 s |

A call that finds nothing new takes 0.3 s. So apply the backups as they arrive, and where the versions between do not matter,
or a long chain has piled up, take the newest alone.

### Small files and old snapshots

Every version writes new files for the rows it changed, and DuckLake deletes none of the old ones by itself. After 64 log
backups the lake above held 326 files. Merge them from time to time. Once a full backup has been applied is a good moment, as it
comes round regularly and starts a new chain:

```sql
CALL ducklake_flush_inlined_data('lake');
CALL ducklake_expire_snapshots('lake', older_than => now() - INTERVAL 30 DAY);
CALL ducklake_rewrite_data_files('lake', delete_threshold => 0.05);
CALL ducklake_merge_adjacent_files('lake');
CALL ducklake_cleanup_old_files('lake', older_than => now() - INTERVAL 1 DAY);
```

:::warning
An expired snapshot is gone: the lake can no longer be read as of that backup. A [history](#every-change-of-a-table) kept with
`keep_history` stays, and so do rows kept by [`accumulate` and `retain`](#keeping-deleted-rows).
:::

The files merged are deleted only once the snapshots that read them have expired, so merging without expiring frees nothing.
Run after every 16 log backups, with all older snapshots expired, it left 128 files of 85 MB in all, and took about a second
each time.

**Leave DuckLake's inlining as it is.** By default a change of up to 10 rows is kept in the lake's catalog and not in a file of
its own. Compared over the 64 log backups:

| `DATA_INLINING_ROW_LIMIT` | Import | Files on disk | Catalog |
|---|---|---|---|
| 10, the default | 80 s | 326 | 7.6 MB |
| 0, off | 80 s | 4,506 | 6.0 MB |
| 10,000 | 84 s | 4 | 33 MB, and a scan of the changed table took twice as long until the rows were flushed |

Large changes go to files by default already, and the default spares a file for each handful of deleted rows. Turn it off where
the lake has thousands of tables or keeps its catalog in PostgreSQL: DuckLake makes a table in the catalog for the inlined
rows of every table, an empty one too. Do it before the first load: a table loaded before keeps the one it has:

```sql
ATTACH 'ducklake:sales.ducklake' AS lake (DATA_PATH 'lake_files/', DATA_INLINING_ROW_LIMIT 0);
```

`CALL lake.set_option('data_inlining_row_limit', 10, schema => 'dbo', table_name => 'settings')` sets it for one table, and
without `table_name` for a schema. The narrower setting wins.

### Comparing the lake with the backup

`mssql_backup_compare` tells whether the lake's tables are what the backup has, and changes nothing:

```sql
FROM mssql_backup_compare('bk', 'lake') WHERE status <> 'equal';
FROM mssql_backup_compare('bk', 'lake', tables := ['dbo.orders', 'sales.*']);
```

Each table is compared at the version it holds, with one row in the result:

| `status` | |
|---|---|
| `equal` | the same rows |
| `differs` | `rows_missing` are the backup's and not in the lake, `rows_changed` have other values, `rows_extra` are only in the lake: the rows `repair` would add, update and delete |
| `gone` | the lake table was dropped or renamed; `rows_missing` is all the backup has, or `NULL` with the `reason` it could not be read |
| `columns_differ` | its columns are not the ones the import made; `reason` names them |
| `not_compared` | `reason` says why: the files of the version it holds are not attached, for one |
| `not_followed` | the source has the table and the lake does not: it could not be imported, for the `reason` given |

- Every table is read whole, from the backup and from the lake. Give `tables` to compare fewer. A table the source dropped
  is listed only when you name it, and not while the source has another table of that name.
- Tables that are `not_followed` can be told only while the files of the newest version the lake holds are attached.
- Rows kept in `_mssql_deleted_at`, the values of columns the source dropped, the `__history` tables, and a table's sort,
  partitions and options are not compared: no backup has them.
- In a table without a key a row with the same values but another `_mssql_rid` counts as changed too, as `repair` sets it.
- It reads what is committed, not the changes of your own open transaction. The lake may be attached read-only.
- `equal` is about the rows. If another writer changed a table and changed it back, the next `mssql_backup_apply` still
  stops at it.

### A table another writer changed

Each version moves only the rows the source changed, so a row deleted by hand in the lake stays missing until the source
changes it. `repair` compares tables with the backup and writes what differs:

```sql
FROM mssql_backup_apply('bk', 'lake', repair := ['dbo.orders']);
FROM mssql_backup_apply('bk', 'lake', repair := 'sales.*');      -- a pattern; '*' is every table
```

It applies no version. The tables are put back to the version they hold, all in one snapshot. The result is one row;
its `tables_repaired` has the rows added, updated and deleted per table, and `tables_skipped` the tables a pattern named
that cannot be compared, with the reason. When there is nothing to repair or to skip there is no row and no snapshot.
`dry_run := true` returns the statements.

- Each table named is read whole, from the backup and from the lake. The backup files of the version it holds must still
  be there.
- A row the backup does not have is deleted, in `accumulate` and `retain` too: it was never the source's.
- Rows kept in `_mssql_deleted_at` are left alone, as no backup has them. The same goes for the values of columns the
  source has dropped: a row put back has `NULL` there. A row someone marked as deleted by hand is added again, and the
  marked one stays.
- The table's `__history` is not written: it tells the source's changes. What a repair did is in the lake's snapshot.
- A table that was dropped is made and loaded again, with the sort and partitions the import recorded. The deleted rows it
  kept are lost, and so are its other table options; a warning says so about the rows.
- A table someone dropped and made again with the same columns is compared as it is. In `accumulate` and `retain` the
  deleted rows it kept went with the drop; a warning says so.
- A `mirror` table with other columns than the import gave it is made again too. In `accumulate` and `retain` that is
  refused: a new table would lose the rows it keeps. Put its columns back first.
- That refusal stops the whole call, for a pattern such as `'*'` too, and nothing is repaired. So does a dropped table
  whose name another table or a view has taken: rename or drop that one first.
- If other tables, a `__history` or the registry were changed as well, the call is refused and names them: repair those
  tables in the same call, or accept the changes with `foreign_writes := 'ignore'`.

Only `refresh`, `conflict_retries`, `foreign_writes`, `parent_schema` and `dry_run` can be given with it.

### Deleting backup files the lake no longer needs

`mssql_backup_cleanup_old_files` deletes the backup files `mssql_backup_apply` is done with. It works as DuckLake's
`ducklake_cleanup_old_files` does for the lake's own files. Look first, then delete:

```sql
FROM mssql_backup_cleanup_old_files('lake', older_than := now() - INTERVAL 30 DAY, dry_run := true);
CALL mssql_backup_cleanup_old_files('lake', older_than := now() - INTERVAL 30 DAY);
```

`older_than` goes by the time the backup finished, on its server's clock, compared in your session's time zone.
`cleanup_all := true` takes files of any age. Give one of the two.

A file is deleted only when the lake can go on without it. The lake needs:

- the last full backup, not a copy-only one, before the version it holds, and every backup after that one;
- a log backup that reaches past that full backup's beginning;
- the full backup of every differential among these;
- the files the version it holds is read from;
- the backups that supply the files another among these leaves out: a partial backup's (`READ_WRITE_FILEGROUPS`)
  read-only ones, and those of file and filegroup backups taken at different times, with the log backups they need. A
  partial backup does not count as the last full one: the full backup before it stays until the next whole one. A
  filegroup's backup that is no version by itself is never deleted. The primary file's, or a log backup, that is none
  goes when no version read from it is needed.

A database that has only copy-only full backups, and no partial ones, counts from the last of them. Where one ordinary
full backup was followed by copy-only ones, everything from the ordinary one on stays until the next ordinary one. Once
the lake holds a version from after a `RESTORE` of the source, every file stays until it has passed an ordinary full
backup taken since.

A table that is behind counts with the version it holds, and so does every import of the same lake, whatever its
`parent_schema`. The files of a striped backup go together, and a file of several backups goes only when none of them is
needed. `mssql_backup_import_status` names, for each table, the `oldest_file_needed`; `NULL` where the version is read
from a filegroup's backup that is no version by itself: the lake does not record when that one was taken, and it may be
older than all the others.

Before a file is deleted it is read again. One that holds a backup the lake has not applied (written over the old one, or
appended to it), or that cannot be read, is kept, with a warning. So is a file of several backups when one of them is no
version by itself. A file the lake never applied is not looked at.

All the files are read before the first is deleted. Do not run it while a backup is being written over one of them: a new
backup that lands in between is deleted with the file.

A file that cannot be deleted does not hold back the others: it is named in a warning, and only when none could be
deleted does the call fail.

The files are looked for under the paths the backups were attached with. Relative ones are taken from the current working
directory, so run it where the backups were attached: in a directory with copies of the same backups under the same names,
the copies are deleted. Files read over `https://` can be listed, not deleted.

A `WHERE` or a `LIMIT` on the call narrows the list you see, not what is deleted. Use `older_than`,
and `dry_run := true` to look first: whether `LIMIT 0` or `WHERE false` runs the call depends on DuckDB's optimizer.

The call is refused inside a transaction, as a `ROLLBACK` brings no file back; with `dry_run := true` it is not.

:::warning
Apply the backups first, then clean up, above all after a `RESTORE` of the source database: the next differential can need
an older full backup again, and the lake knows that only once it has applied that differential. A `RESTORE` none of whose
later backups could be applied, because one of them is missing, is not known to the lake either: delete nothing until it is.

The function knows this lake only. Another lake that reads the same backups, or a `RESTORE` you may need to make, is
yours to think of: these can need files that this lake does not.
:::

A computed column that is not `PERSISTED` is not in the lake: a backup holds no value of it.

Graph tables' `$node_id`, `$from_id` and `$to_id` are applied as text. Renaming or moving a node table changes that text at
the source but no row, so the lake keeps the old text until the table is loaded again.
