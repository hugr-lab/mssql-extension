---
title: How a Backup Is Read
sidebar_label: Speed
sidebar_position: 10
---

# How a Backup Is Read

What is read from the file and when, and the settings that change it.

## How fast a table is read

A table of 100 GB in an `MS_XPRESS` backup takes about 35 seconds to scan on 16 threads, when the disk or the network can
deliver the file that fast. Measured on an Apple M4 Max with files in the operating system's memory, five tables of
7.3 GB together, every column read. GB are the table's pages in SQL Server, not the size of the backup file:

| GB/s, by threads | 1 | 4 | 8 | 16 |
|---|---|---|---|---|
| No compression | 0.9 | 3.4 | 6.4 | 8.4 |
| `MS_XPRESS` | 0.3 | 1.1 | 2.0 | 2.9 |
| `ZSTD` | 0.6 | 2.1 | 3.9 | 5.3 |

The kind of table matters as much. On 16 threads, rows of numbers and dates are read at 2.7 GB/s from `MS_XPRESS`, large
values stored off row at 4.2, and a clustered columnstore, whose pages are compressed already, at 1.7 GB/s, 30 million rows in
0.4 s. Runs differ by 15 to 20%.

From object storage the network sets the pace. A compressed backup is about half the size, so most tables are read faster from
it over the same link; a clustered columnstore, compressed already, is not. A small query costs several requests one after
another: with 20 ms each way to the bucket, attaching a full takes under a second, and the first query of a table of a million
rows 0.9 to 1.4 seconds, 1.8 with large values stored off row, 2.9 for a clustered columnstore. Asked again in the same
session, it takes 0.1 s, a columnstore 0.3, from DuckDB's file cache.

### Along a chain of log backups

A full of 77 MB, then log backups that each change 1% of two tables. Seconds, local files; the other rows do not
count the attach:

| Log backups after the full | 1 | 4 | 16 | 64 | 64, a differential after every 16 |
|---|---|---|---|---|---|
| Attach | 0.03 | 0.06 | 0.18 | 0.65 | 0.15 |
| The last version of a table that never changed | 0.02 | 0.02 | 0.02 | 0.02 | 0.02 |
| The last version of a table changed at every step | 0.07 | 0.08 | 0.14 | 0.22 | 0.15 |
| The last step's row changes | 0.09 | 0.17 | 0.33 | 0.65 | 0.32 |
| The row changes from the first version to the last, one call | 0.09 | 0.11 | 0.22 | 0.47 | 0.43 |
| Every step's changes, one call for each | 0.2 | 0.8 | 5 | 39 | 21 |

Reading one state stays cheap however long the chain is, and so does one call over the whole range: ask for that when you want
to know what differs between two versions. It gives each row's difference once, not the values it had on the way. For those,
make a call for each step; their total time grows faster than the chain does, and differentials in between shorten it.
[How long an import takes](ducklake-import.md#how-long-an-import-takes) follows from it.

## Finding blocks in a compressed backup

A compressed or encrypted backup (`WITH COMPRESSION`, `WITH ENCRYPTION`, a TDE database's compressed backup) is a
chain of blocks, each header followed by its payload, so the place of a block is known only from the one before it.
By default a table's blocks are found by **resync**: a probe at any offset of the file takes the fourth of four
block headers that follow one another, and a search over the probes finds the block holding an extent. The open
reads the head of the file and the blocks of the catalog, and a scan reads the blocks of its own table. On object
storage that is most of the gain: a table of 1M rows of a 150 MB backup (MS_XPRESS) scanned over R2 in 6.4 s and
26 MB instead of 40 s and the whole file, its open 1.1 s against 1.2 s; an encrypted backup stored uncompressed
scans in 17.5 s and 76 MB instead of 176 s and 694 MB, its open 2.3 s against 1.6 s (its catalog past the head of
the file costs one more request). Medians of 3. On a local disk the walk can be the faster: a large table's scan of
the same MS_XPRESS backup takes 1.0 s by resync against 0.2 s by the walk, which decodes each block once.

`strict_layout` walks the chain from its start or from an entry of its seek index instead, so a table deep in the
file reads every byte before it. Both read the same rows. Under `strict_layout` every page read through such a
container is also checked against its checksum, where its header says it has one (`PAGE_VERIFY CHECKSUM`, the
default; the GAM and DCM pages the open ranks a pass by are read before it and are not): a page that does not verify
is not read, as a TDE page that does not decrypt is not -- its rows, or a value stored off row on it (NULL), with one
WARNING a scan and the table's other pages read; `fuzzy := 'error'` refuses the read instead, naming the page. A page
of the catalog the open needs fails the open, named. The check costs nothing measurable (a 10M-row table: 0.208 s
against 0.209 s). An importer that must not lose rows sets `fuzzy := 'error'` with it: by default a damaged page's rows
are passed over with the WARNING. The checksum is the page's own (an XOR of its words), so it does not catch every
damage of a compressed block: a flipped literal that matches copy twice into the same alignment cancels out (1 of 80
single-bit flips of a sample, review of #702). A plain backup's pages are read as the
default reads them: they are the server's own copy, and `strict_layout` changes nothing else for such a backup. Where
it is set:

- Over files, a call's `strict_layout :=` wins, then the setting `mssql_backup_strict_layout`.
- An attached backup's layout is fixed at its `ATTACH`, for every version of a history and every refresh: its
  `strict_layout` option, else the setting at that moment. A call naming the attached backup with the other value
  is refused by name. A backup attached while the setting was false is refused by name once the setting is true
  (`DETACH` it and `ATTACH` it again), so a session that turns strict on is never read by resync behind its back;
  one whose `ATTACH` said `strict_layout false` keeps its own choice, and one attached strict stays strict.

The reason it exists: a block of a compressed backup that does not compress is stored as it is, and the row data
of the database is in it verbatim. Someone who can write rows into the source database -- one large value that does
not compress is enough -- could plant a chain of fake block headers there. A fake compressed block takes a few
bytes, and what it decompresses to is a whole group of pages of the writer's choosing. A probe that lands inside
that value takes the plant for real blocks, and nothing read after it tells: a forged page carries the page id and
the allocation unit the reader looks for, and a page checksum is the forger's to compute. Such a page can stand in
for another table's pages, or for the system tables' (the catalog) where they lie past the head of the file, which
the open reads from its first block. A forged block found once is kept with the opened backup
([below](#opening-a-backup-once)), so whether a later query meets it depends on what earlier searches found. This
is a known risk of the default, accepted for the speed it buys. The walk never takes a planted header: it reaches a
block only from the one before it. Encrypted blocks hold ciphertext that no row can forge, but the walk applies to
them alike. An importer that does not trust the rows of the backup it reads sets `strict_layout`, for the session
before its `ATTACH` and its calls, or per call:

```sql
-- the session: every call, and every ATTACH, after it
SET mssql_backup_strict_layout = true;
-- one call
SELECT count(*) FROM mssql_backup_scan('s3://backups/sales_full.bak', 'dbo', 'orders', strict_layout := true);
-- one attached backup
ATTACH 's3://backups/sales_full.bak' AS sales (TYPE mssql_backup, strict_layout true);
```

### Reading every table

A probe finds a block cheaply when a query wants a few tables. A reader of every table -- an import -- wants most of
the file, and thousands of probes, each a request over object storage, cost more than reading the file once.
**Sweeping** reads the data of a compressed backup whole, as ranges of 8 MiB fetched side by side, and places every
block on the way, so no table needs a probe after it. (An encrypted backup's too; one stored without compression, in
one file, has its blocks placed by arithmetic and needs none.)

A backup is swept:

- when a call opens it under `SET mssql_backup_sweep = true` and the opened-file cache keeps it
  ([below](#opening-a-backup-once)): a backup opened anew by each call would be read whole by each;
- when it is attached with `sweep true` (unset, the setting at `ATTACH`, for every version of a history);
- by itself, when what its readers want covers half of the file's 2 MiB blocks (DuckDB's external file cache reads
  a remote file in blocks of that size, `external_file_cache_remote_max_block_size`). At the open, that is the
  catalog's pages: a database whose catalog grew with its data has its catalog spread over the whole file. Between
  statements, it is what the statements before have read. At a scan, it is the table's own extents (its values
  stored off row only where the query reads them): a table that holds half of a full backup's data or more
  (counted by its extents, in a backup of one file) has the backup swept once the scan comes back for more than its
  first units (a `LIMIT` or an `EXISTS` is done before), where the file's compressed data fits a quarter of
  `memory_limit`, so the scan finds the rest in DuckDB's file cache while it decodes what it has. The sweep runs in the
  background: a scan that ends early stops it at the next 128 MiB. Not a columnstore's scan, a restored model's or a
  differential's. Sweeping then reads the rest. The bytes read stay within twice what was wanted, and the parallel ranges are
  faster than the probes.

The automatic sweep needs a remote file whose reads DuckDB keeps (its external file cache, on by default, and a file
with an ETag or a modification time), and more than one thread. It is not tried where the file's groups outnumber
what a search keeps (1/64 of `memory_limit`), and a striped set's family counts every table wanted as its own, so it
is swept sooner. The setting and the option sweep a local file too, but not a remote file whose reads DuckDB does not
keep (its external file cache off, or a file it does not cache, such as one with neither an ETag nor a modification
time under the default validation): its data would be read whole and nothing kept. DuckDB's log says so once, as a
WARNING (with logging on: turned on later, the next query says it). A backup the opened-file cache lets go (under a tight `memory_limit`) is swept again by the next
call that opens it, from DuckDB's file cache while that still holds the file. A sweep holds at most an eighth of `memory_limit`
at a time. One that fails is not tried again, and a query does not wait for another's. Under `strict_layout` the
chain is walked from its start and nothing is swept. A plain backup's pages are found by arithmetic and need no
sweep.

Measured with a synthetic database of 20,000 tables (a 328 MB MS_XPRESS backup) in object storage behind 20 and
100 ms each way. The four sizes of table:

| share of tables | size | where they lie |
|---|---|---|
| 80% | one page | mixed extents |
| 15% | up to six pages | mixed extents |
| 4% | 1,000–10,000 rows | |
| 1% | 10,000–70,000 rows | |

| | 20 ms | 100 ms |
|---|---|---|
| Open, tables created between loads (the catalog spread over the file) | 5.8 → 2.1 s | 20.9 → 4.7 s |
| Open, the same with `sweep` | 1.8 s | 2.6 s |
| Every table read, the catalog at the head (one query per table) | 11.6 → 7.2 s | 37.4 → 19.9 s |
| The same with `sweep`: the open, then every table | 1.8 + 2.0 s | 2.7 + 2.1 s |

Each import read the file once (0.96–1.0× its bytes). Over R2 from a desk, a link bound by its bandwidth, the open
of the spread catalog took 58 s instead of 77, and an import with `sweep` 61 s instead of 78. A table of 10 million
rows that is nearly the whole of a 140 MB MS_XPRESS backup, scanned by itself: 3.55 → 2.02 s behind 100 ms each
way, 1.49 → 1.22 s behind 20 ms, 1.00 → 0.93 s behind none; a `LIMIT 10` of it reads as before. An importer sets the option:

```sql
ATTACH 's3://backups/sales_full.bak' AS sales (TYPE mssql_backup, sweep true);
```

## Opening a backup once

A backup is opened once per DuckDB instance: what a call read to open it -- the headers, where
each page lies, which pages are live, the catalog's base tables -- is kept for the next call on the
same files, so a query per table of a large backup (an import, say) pays the open once. The files
themselves are opened again by every call, which checks that each one is the same: a file whose size
or modification time (an ETag on object storage) changed is opened anew, and so is a local file
replaced by another one (a new inode). What is not caught: a backup rewritten in place at the same size
whose modification time then reads as before -- set back with `touch -r`, or within a coarse clock (2 s on
FAT, 1 s over HTTP without an ETag). It is taken for the cached one, and its pages are looked for where
the old one had them. Turn the cache off for such files. What is kept
is evicted under memory pressure, like DuckDB's other caches, and another DuckDB instance in the
same process keeps its own. `SET mssql_backup_cache = false` opens the backup anew on every call. A backup
opened under both layouts ([above](#finding-blocks-in-a-compressed-backup)) is kept once for each.

Opening the files again costs a request on object storage: DuckDB's `httpfs` asks for a file's size and ETag (an HTTP
`HEAD`) whenever a statement opens it -- DuckDB's file cache asks so even when it holds every block of the file, under
its default `validate_external_file_cache = 'validate_all'`. A statement opens the remote files it needs side by
side, each once: a version and its path's backups, both versions of a change listing and the log backups between them,
in one round trip. (A history named by its files, not attached, is listed first, and its listing opens every file once
more.) An importer that runs a statement per table still pays that round trip per table: `mssql_backup_table_changes` over a chain of log backups took about 0.3 s a call at 100 ms each way (1.05 s
while the files were opened one after another), 46 ms a table at 20 ms.

For backups written once, the check can be turned off for them alone, with DuckDB's own per-file option -- the one
its readers take per file, `read_parquet([{'filename': …, 'validate_external_file_cache': false}])`:

```sql
-- one call
SELECT * FROM mssql_backup_table_changes('s3://bucket/db/*.[bt][ar][kn]', 'dbo', 'orders',
    start_version := 3, end_version := 4, validate_external_file_cache := false);

-- every statement that reads an attached backup (its versions, its tables, the functions called by its name)
ATTACH 's3://bucket/db/*.[bt][ar][kn]' AS src
    (TYPE mssql_backup, history true, validate_external_file_cache false);
```

A file whose blocks DuckDB's file cache holds is then read with no request at all: over that chain, attached with the
option, `table_changes` took 1 ms a call (median) and sent no request -- 260 calls in 2 s instead of 77 s. A call by
an attached name follows its ATTACH's option unless it names its own (`validate_external_file_cache := true` checks
the files whatever the ATTACH said); `mssql_backup_refresh` and `mssql_backup_apply` follow the ATTACH's, and an
attached history's versions are listed as its ATTACH or refresh read them, whatever `mssql_backup_snapshots` is
given. Every function that reads backups takes it, `mssql_backup_snapshots` over files too.

Turn it off only for files that are never replaced: a file replaced in place under the same name is then read, until
DuckDB's cache lets its blocks go, as a mix of both -- the blocks the cache holds are the old file's, the ones it
fetches the new file's: wrong rows, or a page that does not read. A refresh does not see such a file changed either.
A file deleted (a retention policy) fails where a block of it the cache does not hold is read, with the storage's
error, not where it is opened. The session's settings do the same for every file
`httpfs` reads: `SET enable_http_metadata_cache = true` (with it, a file replaced in place fails against the old ETag
rather than mixing) and `SET validate_external_file_cache = 'no_validation'` (the mix).
