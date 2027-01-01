---
title: SQL Server Backups
sidebar_label: Overview
sidebar_position: 1
---

# SQL Server Backups

The extension reads SQL Server backup files itself, with no SQL Server instance: no `RESTORE`, no
server to connect to. The file is read only through DuckDB's file system, so with the httpfs
extension (and its secrets) an `s3://` or `https://` path is read the way a local one is, and with the
azure extension an `az://` path in [Azure Blob Storage](continuous-access.md#azure-blob-storage). A glob
needs a file system that can list files: a local path, `s3://` or `az://`, not `https://`.

`mssql_backup_info` describes a backup: what `RESTORE HEADERONLY`, `RESTORE LABELONLY` and
`RESTORE FILELISTONLY` report. `mssql_backup_tables` and `mssql_backup_views` list what a full
backup's database holds: its tables, their columns and types, and its views
([Tables and views](reading.md#tables-and-views)). `mssql_backup_scan` reads a table's rows ([Rows](reading.md#rows)), and
`ATTACH … (TYPE mssql_backup)` makes the backup a read-only catalog ([below](#attaching-a-backup)).

```sql
SELECT backup_type, database_name, software_version, compatibility_level,
       collation_name, recovery_model, backup_size, compressed_size
FROM mssql_backup_info('/backups/sales_full.bak');
```

| backup_type | database_name | software_version | compatibility_level | collation_name | recovery_model | backup_size | compressed_size |
|---|---|---|---|---|---|---|---|
| full | sales | 17.0.4075 | 170 | SQL_Latin1_General_CP1_CI_AS | FULL | 4415488 | 589489 |

## Where to go from here

| You want to | Page |
|---|---|
| Query a database from its backups all the time, new ones included | [Continuous access](continuous-access.md) |
| List and read tables, types, large values | [Tables and rows](reading.md) |
| Read a past state, over differentials, log backups, partial backups | [History and points in time](history.md) |
| Read a busy database's backup exactly as `RESTORE` gives it | [Backups under writes](consistency.md) |
| Know what changed between two backups | [Changes between states](changes.md) |
| Keep a DuckLake in step with the database | [Backups into DuckLake](ducklake-import.md) |
| Read encrypted and TDE backups, with the key in a file or a KMS | [Encryption and keys](encryption.md) |
| Copy an example for a task | [Recipes](recipes.md) |
| Know what is read from the file, and tune it | [Speed](performance.md) |
| Know which backups are refused | [Limits](limits.md) |

## Quick start

```sql
INSTALL mssql FROM community; LOAD mssql;

ATTACH '/backups/sales_full.bak' AS bk (TYPE mssql_backup);
SHOW ALL TABLES;
SELECT count(*) FROM bk.dbo.orders;
```

A folder of full, differential and log backups is attached the same way, with its past states:

```sql
ATTACH '/backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);
SELECT count(*) FROM sales.dbo.orders AT (TIMESTAMP => TIMESTAMP '2026-11-17 15:30');
```

## What it reads

- **Full, differential and log backups** (`.bak`, `.trn`), copy-only or not.
- **Compressed backups**, `MS_XPRESS` (the default `WITH COMPRESSION`), `ZSTD` (SQL Server 2025) and `QAT_DEFLATE`
  (on Windows, 2022 and later; checked on 2022's, made without a QAT device).
- **Any `BLOCKSIZE`**, from 512 bytes, which a server uses by itself on a disk of 512-byte sectors, to 64 KB: a `BACKUP … TO URL` (Azure Blob, S3) uses 64 KB blocks, a disk
  backup the disk's sector size. `MAXTRANSFERSIZE`, `BUFFERCOUNT` and `MIRROR TO` copies
  read alike.
- **Striped backups** (`BACKUP … TO DISK = 'a.bak', DISK = 'b.bak'`): pass every file of the set,
  as a list or a glob, in any order. Their log too -- a full's or a differential's tail, a log backup's whole log --,
  which SQL Server splits between the files in 64 KB units: it is put back from all of them, for restore mode, the
  fuzzy status and the log functions alike.
- **Files holding several backup sets** (`BACKUP … WITH NOINIT`, the default for a file that exists, as maintenance
  plans write them), plain, compressed or striped: each set by its position, RESTORE's `FILE = n`
  ([Files of several backup sets](reading.md#files-of-several-backup-sets)).
- **Encrypted backups** (`BACKUP … WITH ENCRYPTION`, AES 128 / 192 / 256 and `TRIPLE_DES_3KEY`) and
  **backups of a TDE database**, compressed or not, with the certificate's key given as a secret: see
  [Encrypted and TDE backups](encryption.md).

```sql
-- A backup striped over two files
SELECT backup_type, family_count, compression_algorithm
FROM mssql_backup_info(['/backups/sales_1.bak', '/backups/sales_2.bak']);

-- The same with a glob
SELECT * FROM mssql_backup_info('/backups/sales_*.bak');

-- The database's files, one row each
SELECT f.logical_name, f.type, f.filegroup_name, f.size_bytes
FROM (SELECT unnest(files) AS f FROM mssql_backup_info('/backups/sales_full.bak'));
```

The reader is compared, field by field, with what `RESTORE HEADERONLY` / `LABELONLY` /
`FILELISTONLY` print: on synthetic backups made by SQL Server 2025, on every change, and, when the
project's oracle lane runs (it needs the repository's storage credentials, so not for a pull request
from a fork), on each version's backups made by SQL Server 2017, 2019, 2022 and 2025. Each version
makes what it can: ZSTD compression on 2025 only, `MS_XPRESS` named from 2022 and plain
`WITH COMPRESSION` (the same algorithm) before.

## Attaching a backup

A full backup can be attached as a read-only catalog, its schemas and every table DuckDB entries -- the
user tables, and in schema `sys` the system and internal ones ([System and internal tables](reading.md#system-and-internal-tables)):

```sql
ATTACH '/backups/sales_full.bak' AS bk (TYPE mssql_backup);
SHOW ALL TABLES;
SELECT count(*) FROM bk.dbo.orders;
SELECT o.id, c.name FROM bk.sales.orders o JOIN bk.sales.customers c ON c.id = o.customer_id;
```

A table reads as `mssql_backup_scan` reads it -- the same columns and types, the virtual
`_mssql_page`, `_mssql_rid`, `_mssql_page_lsn` and `_mssql_lob` included -- and `dbo` is the default
schema (`bk.orders`, `USE bk`). Views are not entries: their definitions are T-SQL, which DuckDB does
not run (`mssql_backup_views` lists them). Without `history`, a log or differential backup is refused
at `ATTACH` (a differential goes beside its full, `diff`).

It is always read-only, whatever the options say: `CREATE`, `INSERT`, `UPDATE`, `DELETE`, `ALTER`,
`DROP` and `COPY … FROM` are refused.

| ATTACH option | Description |
|---|---|
| `schema_filter` | A regex: only the schemas it matches (case-insensitive, a partial match: `^sales$` for one) |
| `table_filter` | A regex: only the tables and views it matches |
| `schema_exclude` | A regex: the schemas it matches are left out |
| `table_exclude` | A regex: the tables and views it matches are left out |
| `diff` | A differential backup to read over the attached full ([A differential over its full](history.md#a-differential-over-its-full)) |
| `history`, `snapshot_version`, `snapshot_time` | A history of backups ([A history of backups](history.md)) |
| `fuzzy` | What a scan of its tables -- and the change listing or `mssql_backup_catalog` over its name -- does with one that is not consistent: `'warn'`, `'error'` or `'ignore'` ([A backup taken under writes](consistency.md)); unset, the `mssql_backup_fuzzy` setting |
| `recovery` | Its tables read as `RESTORE … WITH RECOVERY` gives them, in the schema it gives them ([Reading a table as RESTORE gives it](consistency.md#reading-a-table-as-restore-gives-it)); every function over its name too (`mssql_backup_scan`, the listings, `schema_changes`, `table_changes`), unless the call's `recovery :=` says otherwise. A boolean (or a string that casts to one). Default false |
| `geometry_as` | What its `geometry` / `geography` columns are read as: `'geometry'` (the default), `'wkb'` or `'native'`, as `TYPE mssql`'s option ([Rows](reading.md#rows)); a call's `geometry_as :=` wins over it |
| `json_as` | What its `json` columns (SQL Server 2025) are read as: `'json'` (the default, the server's text) or `'variant'` ([Rows](reading.md#rows)); a call's `json_as :=` wins over it |
| `strict_layout` | Find a compressed or encrypted backup's blocks by walking its chain rather than by resync ([Finding blocks in a compressed backup](performance.md#finding-blocks-in-a-compressed-backup)); unset, the `mssql_backup_strict_layout` setting at ATTACH. A call naming the attached backup cannot ask for the other layout, and one attached under the setting's false is refused once the setting is true |
| `datetime2_7_as` | What its `datetime2(7)` columns are read as: `'timestamp_ns'` or `'timestamp'`, as `TYPE mssql`'s option ([Rows](reading.md#rows)); unset, the `mssql_datetime2_7_as` setting at ATTACH; a call's `datetime2_7_as :=` wins over it |
| `sweep` | Read the backup's compressed data whole as parallel ranges when it is opened, every block placed: for reading every table ([Reading every table](performance.md#reading-every-table)); unset, the `mssql_backup_sweep` setting at ATTACH, for every version of a history |

The filters work as `TYPE mssql`'s. An object is kept when it passes the filter -- it matches it, or
no filter is given -- and does not match the exclusion, so an exclusion alone keeps everything else:

```sql
ATTACH '/backups/sales_full.bak' AS sales (TYPE mssql_backup, schema_filter '^sales$',
                                           table_exclude '^(audit_log|staging_.*)$');
```

The `ATTACH` still reads the backup's headers, page index and system tables whole; what the filters
keep small is the catalog built from them -- the tables' and views' descriptions and the entries --,
which on a database of many objects is most of the `ATTACH`'s time and memory. Any other option is
refused by name.

The `ATTACH` opens the backup and builds its catalog once (`ATTACH OR REPLACE` does it again); a
table's pages are listed at its first scan and kept for the next.

Names are the backup's, quoted in DuckDB where they need it: `bk."my schema"."q]t'x"`, `"v'"`,
`"r.x"`. A case-sensitive database may hold columns whose names differ only in case (`Id`, `ID`,
`id`), which no DuckDB table can (its names are case-insensitive, quoted or not): they are read as
`Id`, `ID_1`, `id_2` -- the first suffix no column of the table is named, so a real column keeps its
own -- by the catalog and `mssql_backup_scan` alike. `mssql_backup_columns` gives that name as
`duckdb_name` beside the backup's `column_name`. Tables and schemas that differ only in case are
entries of their own, found by the exact name.

The file functions take the attached name in place of a path:

```sql
SELECT * FROM mssql_backup_scan('bk', 'dbo', 'orders', max_threads := 2);
SELECT table_name, row_count FROM mssql_backup_tables('bk');
```

Every statement opens the files again and checks each one against what the `ATTACH` opened: a file
whose size or modification time changed since is refused (`DETACH` it and `ATTACH` it again).

## Prepared statements

`mssql_backup_info` reads the file when the statement binds, and a prepared statement keeps what
its `PREPARE` read (`mssql_backup_tables`, `mssql_backup_views`, `mssql_backup_catalog` and
`mssql_backup_scan` read it on every execution). `reread := true` reads the file again on every `EXECUTE`, for a file that is overwritten
between runs (a nightly backup to the same path):

```sql
PREPARE latest AS SELECT backup_finish_date FROM mssql_backup_info('/backups/nightly.bak', reread := true);
EXECUTE latest;
```
