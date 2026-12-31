---
title: A History of Backups
sidebar_label: History and points in time
sidebar_position: 4
---

# A History of Backups

A database backed up as a full a day and a differential an hour is a history of states, one an hour.
`history true` attaches every backup a glob or list names as one catalog, and DuckDB's `AT` reads any
state of it, as a DuckLake's snapshots are read:

```sql
ATTACH 's3://backups/sales/*.bak' AS b (TYPE mssql_backup, history true);
FROM b.snapshots();
SELECT count(*) FROM b.dbo.orders;                                         -- the latest state
SELECT count(*) FROM b.dbo.orders AT (VERSION => 42);
SELECT count(*) FROM b.dbo.orders AT (TIMESTAMP => TIMESTAMP '2026-11-17 15:30');
```

Each full backup is a version, and so is each differential over a full among the files, numbered from
1 in the order they finished (two in one second by their last LSN). So is each log backup reachable from
one of them: its base is the nearest full or differential that ends at or before it, and from there the
log backups run without a gap (each begins where the one before ends) up to it. Its state is the one
`RESTORE … WITH NORECOVERY` of its base and each log backup of its path, `WITH RECOVERY` at the last,
gives: the log of the path redone over the base's pages, one log across the files, and the transactions
open at its end undone (see [Reading a table as RESTORE gives it](consistency.md#reading-a-table-as-restore-gives-it)).
So it is read under recovery only -- an attached history's `recovery true`, or over files a scan's or a
listing's `recovery := true` --, and then the default version and `AT (TIMESTAMP => t)` reach it too (when
the latest cannot be read -- a log not read whole, a damaged backup --, the default is the newest version found that
can be, with a WARNING); without recovery it is listed and refused by name, and they keep to the full and differential
versions. A table recovery cannot make exact in it is refused by name, never read as its base's copy. A log backup taken under `BULK_LOGGED` carries
the pages its minimally logged operations wrote (`SELECT … INTO`, `INSERT … WITH (TABLOCK)`), which its log
has no record of: they are read from it, as a differential's pages are over its full. `AT (VERSION => n)` reads
the n-th -- a place among the versions of the files listed now, not a name to keep (to name a state
later keep its backups, as `snapshot_version` does: below); `AT (TIMESTAMP => t)` the last one finished
at or before `t`, or under recovery, with log backups, the state at `t` itself (below). Times are compared
with the backups' as `RESTORE HEADERONLY` gives them:
the server's local time, so a `TIMESTAMPTZ` is taken in the session's time zone, and the hour a clock is
set back in is ambiguous. Two versions can be read in one query. A version this catalog does not have is an error, also when the catalog is only on
the `search_path`. A version's catalog is built at its first read and kept while the history has the
version (a refresh that no longer finds its files lets it go, once no transaction reading it is open);
while the opened-file cache keeps it, the full a day's differentials lie over is indexed once for all of
them. A name with no schema (`b.orders`) is looked up in `dbo`, or, where the filters hid it, in the first schema
they kept when the backup was attached (`dbo` where they kept none), whatever `AT` names.

The file functions are the catalog's own too, as a DuckLake's: `b.snapshots()`, `b.refresh()`, and
`b.info()`, `b.schemas()`, `b.tables()`, `b.views()` (the views' T-SQL definitions) and `b.columns()`,
each taking `version :=` or `as_of :=` (`FROM b.tables(version := 3)`). They are
`mssql_backup_<name>('b', …)`, which reads the same. When the filters keep nothing they still answer,
with no rows.

`mssql_backup_snapshots('b')` -- or `b.snapshots()` -- lists the versions: `snapshot_id`,
`snapshot_time` (the finish), `backup_type` (`full`, `differential`, `log`), `is_copy_only`, `backup_start_date`, the
LSNs `first_lsn`, `last_lsn`, `checkpoint_lsn`, `database_backup_lsn` and `differential_base_lsn` (of the version's last
backup: a differential's own, a log version's log backup), the backup set GUIDs, `recovery_fork_id`, `family_guid`,
`history_break` (another lineage than the version before -- another
recovery fork or another family GUID: the database restored or recreated between them), `is_default`, `database_name` and the files (`full_files`,
`diff_files` -- a log version's base -- and `log_files`, the log backups from the base to it), and each one's backup
set in its files (`full_position`, `diff_position`, `log_positions`: see
[Files of several backup sets](reading.md#files-of-several-backup-sets)), and `part_files`, the backups that supply the data files
the version's own leaves out (NULL when it has them all). It takes
files too, with no `ATTACH`, reading each one's header only.

A tail-log backup is a version like any other log backup: the one taken `WITH NORECOVERY` before a restore, and one
taken `WITH NO_TRUNCATE` of a damaged database (`mssql_backup_info`'s `has_incomplete_metadata`), read as `RESTORE`
gives it. Across a restore's new recovery fork (`history_break`) every table reloads: the change functions list every
row of the newer state as an insert.

The `ATTACH` reads every file's header, one after another, and the default version's pages; nothing
else until a version is read. Left out with a WARNING in `duckdb_logs`: a log backup no base reaches
(one before every full among the files, or past a gap in the log backups with no full or differential
after the gap and before it; one across a restore's recovery fork point, and those after it until a full
or differential taken after the restore is among the files), a differential whose full is
not among the files, a striped backup missing a file, a copy of a file beside it (the same backup, read
once), a file, filegroup or partial backup after a full of the whole database, when no other backup supplies the files it
lacks (it is no state of the whole database; the WARNING names its files;
[before such a full](#backups-that-leave-data-files-out) it is a version), a file that is not a backup the reader reads (one still being written or copied in, appended
sets), and a backup of another database than the history's. A backup left out because files of it are
missing joins the history at the refresh that finds them, and so does an encrypted backup left out for
want of its key once a secret holds it, and a file read again once it is whole; a file removed between
the folder's listing and its read is simply not among the files. The history's database is its newest
full backup's (another name and family GUID is another database), and a refresh keeps it while backups
of it are among the files; a database recreated under its name is one history, with `history_break`
where it was. Only when no full backup of it can be read is the whole `ATTACH` refused. A file that changed since
the `ATTACH` is refused when its version is read, until the history is read again. New backups are
taken in on their own ([below](#new-backups-in-the-folder)) and at once by `CALL b.refresh()`
(`mssql_backup_refresh('b')`): the glob is expanded again and the headers
of the new or changed files read (a file whose server gives no ETag or modification time is read every
time), and the default version opened; a version already read keeps its catalog, a file moved or
rewritten makes its version a new one. A version named by number or time (or the default one, with no
`AT`) is resolved when a query is bound -- to its backups and their files -- and the query reads those to
its end, through the catalog or a file function on its name alike. A transaction keeps the versions its first
use of the catalog saw: a check or another connection's refresh meanwhile reaches the next transaction, its own
refresh its next query. `snapshot_version` / `snapshot_time` choose
a version by its backups, which it stays across a refresh (if its files are gone, the latest is read,
with a WARNING). A version's number is its place among the versions of the files listed now, so a
backup added that finished earlier than others (a full found for a differential left out, say) moves
the later ones, as do log backups among the files, which are versions in that order too; an importer
resuming by number would skip it, and one resuming by the files it applied, or by time with a look for
versions that arrived late, does not. The headers are read 64 files at a time.

| ATTACH option | Description |
|---|---|
| `history` | Every backup the path names, as the catalog's versions |
| `snapshot_version` | The version read without `AT` (the latest by default) |
| `snapshot_time` | The state read without `AT`: the one `AT (TIMESTAMP => t)` reads |
| `cache_ttl` | Seconds between checks of the folder for new backups; 0 never checks (only with `history`; unset, the setting `mssql_backup_cache_ttl`, 300) |

### New backups in the folder

Attach the folder once, and it stays up to date while backups are added to it and removed. The first query of a
transaction (a query outside one is a transaction of its own) lists the files again when the last check is older than
`cache_ttl` seconds. Nothing runs in the background, and between checks nothing is listed.

```sql
ATTACH '/backups/sales/*' AS b (TYPE mssql_backup, history true, recovery true, cache_ttl 60);
SELECT count(*) FROM b.dbo.orders;   -- the latest state, at most a minute behind the folder
```

- **A backup still being written or copied is not taken.** On a local disk or a mounted share a new or changed file is
  taken once nothing has modified it for 60 seconds, by its time or by the checks themselves (a file whose time is
  ahead of this machine's clock). While a backup is appended to a file, the sets that file held stay versions; those of
  a compressed file are read again once the backup is done, and refused until then. An
  object in a store is taken at once: S3 shows it when it is whole ([Azure](continuous-access.md#azure-blob-storage) may
  show it before). `ATTACH` and `CALL b.refresh()` take
  every file at once: call the refresh when the backup job is done and you do not want to wait. A copy that stalls for
  longer than that, or one that restores the file's old time before it is done, can still be met half-written: a file
  that does not read as a finished backup is left out with a WARNING and tried again at each check.
- **A file written over in place** (`WITH INIT`) takes its old backup's version with it: the start of every local file is
  read again at a check, so this is seen even when the file's size and time have not moved.
- **A gap in the log chain**, when a file is removed or arrives out of order, leaves the versions after it out with a
  WARNING. They come back with the missing file.
- **A backup that lists but does not read** (damaged, or copied with a hole) is a version refused when it is named. The
  newest version that reads becomes the one read without `AT`, with a WARNING, at the `ATTACH` too; the other new files are taken. The latest is
  tried again at later checks.
- **A version's number can change at a check.** It is the version's place among the files there now, so when a retention
  job deletes the oldest backup, or an older one arrives late, `AT (VERSION => 5)` names another backup in the next
  transaction. The check says so in a WARNING, with the old and the new numbers. `AT (TIMESTAMP => t)` does not depend on the
  numbers: it is the same state while the backups it is read from are there, and none finished between it and `t` arrives
  late. Or find a version's number by its `backup_set_guid` in `b.snapshots()` within the same transaction, or set
  `cache_ttl 0`.
- **A file removed** takes its versions away at the next check. A transaction still open keeps them listed, but reading
  one needs its file.
- **A folder that cannot be listed** (a share offline) keeps the versions listed before, with a WARNING;
  `CALL b.refresh()` reports the error.
- A WARNING, in `duckdb_logs`, is given when the problem is first met, and again only when what it says changes.
- One query makes the check; others running meanwhile read the versions listed before it.
- **In an object store** a check that finds nothing changed costs one listing (in S3 one request per 1000 objects): a file is
  opened again only when its size, ETag or time in the listing is another. A file left out, or read only in part, is
  opened at every check; so is every file where the store's listing has no ETag, or with
  `validate_external_file_cache` off.
- **A version nobody has read for `cache_ttl` seconds**, other than the one read without `AT`, lets go of its catalog at
  the next check that reads the folder, and builds it again when it is read. What DuckDB has cached of its files stays
  while `memory_limit` leaves room for it.

**A point in time.** Under recovery a history with log backups is read at any moment they cover:
`AT (TIMESTAMP => t)`, `as_of := t` and `snapshot_time` give the state `RESTORE … WITH STOPAT = 't'` gives,
between two backups as well as at one. A transaction that began before `t` and had not committed by it is
undone. `t` is rounded to 1/300 of a second, as `STOPAT`'s `datetime` is.

```sql
ATTACH 's3://backups/sales/*' AS b (TYPE mssql_backup, history true, recovery true);
-- the rows a statement deleted at 15:30:12
SELECT * FROM b.dbo.orders AT (TIMESTAMP => TIMESTAMP '2026-11-17 15:30:11')
EXCEPT SELECT * FROM b.dbo.orders;
```

- Where the files do not reach `t` (past the last log backup, or a log backup missing before it), the last
  version finished by `t` is read, with a WARNING. A `t` before the first backup is an error.
- Inside a log backup that holds bulk-logged changes no point can be read, as `RESTORE` refuses it; the error
  names the versions before and after.
- A version's `snapshot_time` is in whole seconds, so given as `t` it names a moment up to a second before that
  version: name the version itself with `AT (VERSION => n)`.
- The change functions take a time as the last full or differential version finished by it.

Without `history` the backup attached is a history of its own: a full is version 1; a full with its
`diff` is version 1, the full, and version 2, with the differential.

The file functions take `version :=` or `as_of :=`, over an attached name or over files (which reads
every file's header again on every call, so a long history is better attached):

```sql
SELECT table_name, row_count FROM mssql_backup_tables('b', version := 3);
SELECT count(*) FROM mssql_backup_scan('/backups/sales/*.bak', 'dbo', 'orders',
                                       as_of := TIMESTAMP '2026-11-17 15:30');
```

To keep a DuckLake in step with such a history, a snapshot per backup, see
[Backups into DuckLake](ducklake-import.md).

## A differential over its full

A differential backup holds only the pages that changed since its full backup, so it is read over
that full: `diff :=` names it.

```sql
SELECT count(*) FROM mssql_backup_scan('/backups/sales_full.bak', 'dbo', 'orders',
                                       diff := '/backups/sales_diff_1500.bak');
SELECT table_name, row_count FROM mssql_backup_tables('/backups/sales_full.bak',
                                                      diff := '/backups/sales_diff_1500.bak');
ATTACH '/backups/sales_full.bak' AS b (TYPE mssql_backup, diff '/backups/sales_diff_1500.bak');
```

For a differential taken while the database had no writes at all, from its start to its end, the
result is what `RESTORE`
of the full `WITH NORECOVERY`, then of the differential `WITH RECOVERY`, gives: rows changed, added and
deleted since the full, tables created, dropped and truncated, columns added and dropped. Taken under
writes, it is the data pages as the differential stored them: `RESTORE … WITH RECOVERY` also replays the
backup's log tail and rolls back what was uncommitted, and so does the reader
[when asked to](consistency.md#reading-a-table-as-restore-gives-it) (`recovery`); without it the two may
differ there, as for a full [taken under writes](consistency.md). A differential is cumulative since its
full, so a day of hourly differentials needs no chain: the state at 15:00 is the full plus the 15:00
differential alone. Every function takes `diff :=` but `mssql_backup_info`, which describes one backup.

It must be that full's differential: the full named is the one the differential names as its base,
and a copy-only full never is (with a full F, a copy-only C after it and a differential D, D goes over F:
`diff :=` beside C is refused, naming F's backup set). A differential over another backup set, of
another database, a full or a log given as `diff :=`, and a differential given as the path are refused,
each naming the files.

## Backups that leave data files out

A partial backup (`BACKUP DATABASE … READ_WRITE_FILEGROUPS`), a filegroup backup (`FILEGROUP = …`) and a file
backup (`FILE = …`) carry some of the database's data files. One that carries the primary data file, where the
catalog of the tables is, reads as a full does, for what it carries:

- a table whose rows are all in files left out is listed by `mssql_backup_tables` with `decodable` false and a
  `reason` naming the file and its filegroup, and reading it is an error with the same words;
- a partitioned table some of whose partitions are in such files gives the rows of the others, with a WARNING
  naming the partitions that are not here;
- of a filegroup of several files only some of which the backup has, the pages in those are read, with a WARNING
  for the pages in the others; `reason` says beforehand that it may be so;
- a value stored off row in a file left out (`TEXTIMAGE_ON` another filegroup) is NULL, its row read, with a
  WARNING; so is a FILESTREAM value whose container is left out;
- `rows_left_out` in `mssql_backup_tables` marks every such table; `fuzzy := 'error'` refuses it, and
  `fuzzy := 'ignore'` reads what the backup has without a WARNING;
- a nonclustered index there makes no difference: no scan reads one.

A partial differential reads over its partial backup (`diff :=`), and a partial backup, its differential and the log
backups after them are a history like any other. In a history, a read-only file a partial backup leaves out is read from another backup among the files that has it: a
full, a filegroup's, a partial one that names it, or a differential with its full. It must be the same file, read-only
since the same point; a file made read-write and read-only again since is not
taken from an older backup, and a differential counts only with the backup its changes to that file are since. After the
database was restored and changed again, the backups of before and after the restore share only the files that were
read-only since before the point it was restored to, and only when a backup among the files was taken after that
restore, since it is the one that records it. Give the
backups of the read-only filegroups beside the partial ones and every version is the whole database:

```sql
ATTACH 's3://backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);
SELECT snapshot_id, backup_type, full_files, part_files FROM sales.snapshots();
```

`part_files` lists the backups a version's files are read from beside its own. A supplier that arrives later joins at the
next refresh. After a full backup of the whole database, a partial one with a file nothing supplies is left out of the
history with a WARNING.

Between two states of a history that lacks files the change functions compare what both carry: a table in a read-only filegroup left out by both is not listed as
changed, and a changed row's value stored there is NULL in its images. A table that is in part in files left out is
compared for the partitions both carry, with a WARNING; one of a filegroup carried in part may be refused by name.
A row that an UPDATE of its partitioning column moved between a partition one of the backups leaves out and one both carry
cannot be told from a deleted or an inserted one, and is listed so: the WARNING says it, under `fuzzy := 'ignore'` too, and
`mssql_backup_changed_tables` gives such a table the `status` `unknown` (under `recovery := true`) and the `reason`.
`mssql_backup_apply` skips a table with `rows_left_out`, naming it, and keeps the rows the lake has.

A file or filegroup backup that is not `COPY_ONLY` becomes the base of its files' later changes, so a differential of
the whole database after it lies over several backups: its full and each of those. Give them all as a history;
`part_files` lists the others. While one of them is missing the differential is left out with a WARNING that names the
file whose base it is.

Files or filegroups backed up one by one (`FILEGROUP = …` in turn, a night each) are brought to one point by the log
backups, as `RESTORE` brings them. Give them and the log backups as a history: where no full or differential backup of
the whole database reaches a log backup without a hole, its version reads the primary data file from its newest backup
and every other file from the newest of its own that ends by that version's end, a file's differential over its base
included, and applies the log to each from where its backup ended. `part_files` lists them:

```sql
SELECT snapshot_id, full_files, part_files, log_files FROM mssql_backup_snapshots('/backups/sales/*');
```

The log backups must run without a hole from the one that holds the end of the oldest of these backups. A file whose
backups the log does not reach is left out, its tables named as above and a WARNING naming its backup, the first version
without it and where the log breaks; a later backup of it, or the missing log backup, joins at the next refresh. Beside a full backup of the whole database such a version is not made at all: the
log backup is left out with a WARNING. A file outside PRIMARY added since the oldest of the backups needs none of its
own: the log has all of it. The primary data file's backup by itself is a version with only its own files. A point in
time (`snapshot_time`, `as_of`) takes the backups that end by it. The change functions want `start_version` for a
version whose full is a backup of the primary data file alone and is no version itself.
