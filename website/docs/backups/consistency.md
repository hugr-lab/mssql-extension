---
title: Backups Taken under Writes
sidebar_label: Backups under writes
sidebar_position: 5
---

# Backups Taken under Writes

A backup of a database that was being written holds each page as it was when the backup copied it,
written by transactions finished or not, and the log from its checkpoint to its end (its *tail*). `RESTORE … WITH RECOVERY`
replays that log: it redoes what was committed after the pages were copied and undoes what was still
open. By default this reader does not replay it: it reads the tail and says, table by table, where its rows
can differ from the restored database's (`recovery := true` replays it: [below](#reading-a-table-as-restore-gives-it)):

- `dirty`: a transaction still open at the backup's end changed the table, and the copies of its
  pages hold a change without its undo (`RESTORE` undoes it). A rollback still under way at the end has
  undone part of its changes: a table whose copies hold every change with its undo, or neither, is not `dirty`;
- `stale`: a committed transaction changed the table after its pages were copied, or on a page the
  backup does not hold (`RESTORE` redoes it); or a rolled-back one changed a page before its copy and
  undid it after (`RESTORE` redoes the undo). A rolled-back transaction whose changes and undo are all
  before a page's copy, or all after it, leaves the copy as `RESTORE` has it;
- `stale+dirty`: both; `consistent`: neither.

```sql
SELECT table_name, fuzzy_status, open_transactions, stale_transactions
FROM mssql_backup_tables('/backups/busy.bak') WHERE fuzzy_status IS DISTINCT FROM 'consistent';
```

`mssql_backup_info` says it for the whole database: `consistent` when no transaction was open at the
end and none committed or rolled back after the checkpoint. A table the status does not name is read as the
restored database holds it in its rows' changes; one it names may differ in the rows those transactions
changed. (The query above keeps a NULL status: the tail could not be read, so nothing is known.)

The status counts the log's row changes -- inserts, deletes and updates of rows, a rollback's undo
included --, a bulk load logged as page images (`INSERT … WITH (TABLOCK)` into a heap) and extents freed
from a table (a small table's `TRUNCATE TABLE`), each also when a transaction rolled back after the copy
undid it (a bulk load's pages freed, a `TRUNCATE`'s extents given back: the table reads `stale` when its copies
hold the load and not that), or is still open (a `TRUNCATE` the
`RESTORE` undoes: the table reads `dirty`). Extents the server frees when it takes emptied pages out of an
index are not counted: no row goes with them. An index rebuilt while the backup ran frees its old
extents as a `TRUNCATE` does, and those are counted, so its table reads `stale` though its rows are the ones `RESTORE` gives. What the
log records otherwise is not counted yet: a large table's `TRUNCATE` (its extents freed later, in the
background), a partition switch and other DDL leave the tables they touched `consistent` (for now),
though `RESTORE` would give them as those left them. A log whose blocks do not follow one another is not
read, as one that ends short of the backup's end.

What a function that reads a table's rows does with one that is not consistent is its `fuzzy :=`
parameter, else the `fuzzy` option of `ATTACH … (TYPE mssql_backup)`, else the `mssql_backup_fuzzy`
setting. `mssql_backup_scan` and an attached backup's tables take it; so do
`mssql_backup_table_changes` / `_insertions` / `_deletions` (each of the two states' tables is checked
against its own backup's tail; under `recovery` there is nothing to check: both states are what RESTORE gives)
and `mssql_backup_catalog` (the base table it reads):

| `fuzzy` | |
|---|---|
| `'warn'` (default) | read it; one WARNING in `duckdb_logs` naming the table and its status |
| `'error'` | refuse it by name -- what an importer that wants only exact rows asks for |
| `'ignore'` | read it, saying nothing |

The status is the one that held on every table of the measurements it was designed from (E3: a flag
from the log tail, not the pages' LSNs, which miss a page copied before it changed), and the oracle
lane checks it against `RESTORE` on every version: every table that differs from the restored one is
flagged, and no table equal to it is. When the tail cannot be read, the listings give NULL for the
status with a WARNING, and a scan with `fuzzy := 'error'` is refused.

The tail is read when a statement first needs it, and once per backup while the backup stays open --
kept by the opened-file cache (`mssql_backup_cache`) or by an `ATTACH`: at the first row of
`mssql_backup_tables` (whatever its columns), for `mssql_backup_info`'s four columns above when they are
selected, or as a scan starts -- not for `DESCRIBE`, `EXPLAIN` or a question about the headers alone.
A scan's WARNING is logged once each time the statement runs. The summary of the tail counts against
`memory_limit` as it is read. A tail that cannot be read is not read again while the backup stays open:
the next statement is given the same reason (unless the file changed under the read).

A page the database took into use while the backup ran has no copy in the data the backup carries: its
content is only in the backup's log tail, which a scan replays only under `recovery := true`. Its table is never
`consistent`. Its other pages are read as for any table that is not -- what was committed when the
backup began is in them -- and the page is passed over: with a WARNING naming it under `'warn'`,
silently under `'ignore'`; `'error'` refuses the table by name. A value stored off row (a `varchar(max)`
past the row, say) on such a page is read as NULL and its row read, with a WARNING of its own under
`'warn'`. `RESTORE` holds its rows and values, and so does a scan with `recovery := true`.
`mssql_backup_catalog` passes such a page over in the same way. The change listing does not, whatever
`fuzzy` says: a row moved onto a page it skipped would read as deleted, so it refuses the table and
names the page.

### Reading a table as RESTORE gives it

`recovery := true` (or the `recovery` option of `ATTACH … (TYPE mssql_backup)`) reads a full backup's tables as
`RESTORE … WITH RECOVERY` gives them: the backup's own log tail is redone over its page copies -- every change made
after a page was copied, by transactions committed, rolled back or still open -- and then the transactions still open
at the backup's end are undone. A bulk load logged as page images, pages taken into use or freed while the backup ran,
a rollback's undo and an open transaction's rows are all given as `RESTORE` gives them. A recovered table has no
fuzzy status to act on: `fuzzy :=` applies only to a table recovery cannot make exact.

```sql
SELECT count(*) FROM mssql_backup_scan('/backups/busy.bak', 'dbo', 'orders', recovery := true, fuzzy := 'error');

ATTACH '/backups/busy.bak' AS busy (TYPE mssql_backup, recovery true);
SELECT count(*) FROM busy.dbo.orders;
```

The oracle lane compares every recovered table with a `RESTORE` of the same backup, row for row and with each heap
row's `_mssql_rid` equal to its `%%physloc%%`: backups taken while three sessions committed, one transaction stayed
open (a savepoint's changes rolled back inside it) and rows were bulk loaded, rolled back, truncated and rebuilt. A
log tail that was not read whole -- one with no record at its checkpoint, or ending short of the backup's end -- is
not recovered: the scan is refused, naming it.

DDL made while the backup ran is recovered too: the catalog is recovered first, so every table is read in the schema
`RESTORE` gives it -- a table created by a transaction the tail commits is there, one dropped is not, a renamed one has
its new name, an `ALTER TABLE` its new columns (a `DESCRIBE` shows them), a `TRUNCATE`, an index rebuilt or a partition
switched as they are at the backup's end; a DDL left open or rolled back is undone. The tail is then read at bind, once
per opened backup. The listings (`mssql_backup_tables`, `_columns`, `_views`, `_schemas`) take `recovery :=` too and
list that catalog (`fuzzy_status` is then `recovered` or `unrecoverable` for a table recovery covers, `unrecoverable`
for one it does not cover wherever the scan says so, below, and `unknown` for a recovered table of a database under
accelerated database recovery whose aborted transactions, or their row versions, could not all be read), and
`mssql_backup_schema_changes(path, recovery := true)` lists what the tail's committed DDL changed -- the backup's copy
against what `RESTORE` gives:

```sql
SELECT change_type, schema_name, name, column_name, sql_type, old_sql_type
FROM mssql_backup_schema_changes('/backups/busy.bak', recovery := true) WHERE NOT is_ms_shipped;
```

Over an attached backup's name (`bk.schema_changes()`, `bk.tables()`, `mssql_backup_scan('bk', …)`) every function
takes the ATTACH's `recovery` unless its own `recovery :=` says otherwise.

A table recovery cannot make exact is *unrecoverable*, with the reason, and the other tables are recovered; under
`fuzzy := 'error'` a scan of it is refused by name, under `'warn'` it is read as the backup copied it -- in the schema
the copy holds -- with a WARNING. That is a table:

- whose catalog rows recovery cannot make exact (a catalog table's record it cannot apply, a layout it does not read);
- that recovery does not cover (below) and whose schema the tail changed -- an `ALTER`, a `REBUILD` (an XML index's
  nodes rebuilt), a `TRUNCATE` that gave it new storage -- or that the tail made: as copied it is not what `RESTORE`
  gives;
- that recovery does not cover, in a log version: its pages as copied are its base's, of another time;
- whose storage the recovered catalog lists none of (a catalog table recovery could not make exact beside a new one);
- where a transaction still open at the backup's end deleted a row whose ghost is gone -- or was taken by a row of
  the same key in another case or with trailing spaces --, and the clustered key has a string or `sql_variant` column:
  undo puts such a row back in the index's order, and a collation's order is not reproduced. Every other key form is
  undone by its key -- variable-length, a non-unique index's uniquifier, nullable, descending, bit, and every fixed
  type in the server's order;
- whose tail holds what recovery cannot apply or undo exactly: an operation of unknown effect on its rows, a page
  split under way at the backup's end, a record that does not fit its page, a changed page the backup holds no copy
  of, a copied record that does not read, a PFS record outside its page's interval, or a change by a transaction with
  no `BEGIN` in the tail and no end.

Under `fuzzy := 'ignore'` an unrecoverable table is read as copied with no WARNING: `'ignore'` asks not to be told.

`ATTACH … (TYPE mssql_backup, recovery true)` recovers the tail at the ATTACH, so a backup whose tail cannot be
recovered at all (a differential, a log backup, a log that does not read) is refused there, with why; attached without
`recovery` it is read as copied.

A database with accelerated database recovery (ADR, SQL Server 2019 and later) leaves the rows of aborted transactions
on its pages, and finds the row before them in its version store. Recovery, the log versions of a history and the change
functions read such a database as `RESTORE` gives it, whatever the order of committed and aborted transactions over a
table, also where ADR was turned on or off between two backups of the chain.

`row_count` is the catalog's count there, and that one is not always right: a rollback leaves it wrong until the
server's version cleaner has run, and in a heap the cleaner itself can leave it wrong for good (measured on 2022: 1,364
for 2,000 rows, `sys.partitions.rows` the same). A table with rows of aborted transactions on its pages has `row_count`
NULL, an indexed view's too; a clustered columnstore's rows are counted instead. One of more than 64 pages (0.5 MB)
loaded or rebuilt shortly before the backup (a log version's: the data backup it starts from) can be NULL without having
any, when a transaction whose rows were left so was aborted: until the version cleaner has passed, which it had within a
minute on 2022 and 2025 (20 tables just loaded: all NULL in a backup taken at once, none a minute later).
`SELECT count(*)` is exact.

A table recovery does not cover -- an internal table (an XML index's nodes, Query Store's), a clustered columnstore whose delete bitmap the tail changed -- is read as the
backup copied it, in the copy's schema (an attached backup's entry describes it so), which is exact when the tail did
not change it: its status above decides, as without `recovery`, and a refusal under `fuzzy := 'error'` says why it was
not recovered. The catalog's own tables are recovered first. One recovery cannot make exact is read as copied when it
is one of those that say how a table is stored (the tables its changes touch are then unrecoverable, as above); any
other refuses the whole recovery with why, where the final catalog reads it, rather than mix its copied rows into the
catalog.

A differential (`diff :=`, or a history's version that is one) is recovered as `RESTORE` of the pair gives it -- the
full `WITH NORECOVERY`, the differential `WITH RECOVERY` --: the differential's own tail over the pages the pair
holds, the transactions open at its end undone (the full's tail needs no redo: every page it changed is the
differential's copy). A log backup holds no pages and is not recovered. The tail is read once per backup while the backup stays open (the opened-file cache or an
`ATTACH`), and what is kept of it is where to read again, not copies of what the backup holds: the catalog is recovered
first, at the first statement that binds under `recovery` or at the `ATTACH`, then each table alone, from its own log
records, when a statement first binds it -- a table nobody reads is never recovered. An `ATTACH … (recovery true)`
recovers at once only the tables whose schema the tail changed (to describe them as they are read); a listing under
`recovery` (`mssql_backup_tables`, `bk.tables()`) recovers every table it lists, to say each one's status. What recovery holds
counts against `memory_limit`.
Under an `ATTACH … (recovery true)` the scans, the listings (`bk.tables()` and its `fuzzy_status`), `bk.schema_changes()`
and the row change listing (`bk.table_changes()`, [Row changes](changes.md#row-changes)) read the recovered catalog
and pages; the log listing reads the backup's copies.

### The log a backup carries

The tail's transactions and records can be read too, with no server, as `fn_dump_dblog` lists them --
a data backup's tail, or a log backup's whole log:

```sql
-- each transaction: its name, its state at the backup's end, the tables it changed and its effect on them
SELECT transaction_id, name, status, after_checkpoint, tables
FROM mssql_backup_transactions('/backups/busy.bak');

-- each record, its contents a VARIANT: an inserted or deleted row's columns, a modified row's bytes
SELECT lsn, operation, table_name, contents
FROM mssql_backup_transaction_records('/backups/busy.bak') WHERE transaction_status = 'open';
```

`mssql_backup_transactions` has one row per transaction: `transaction_id` (as `fn_dblog` prints it),
`name` (`user_transaction`, `UPDATE`, a name given to `BEGIN TRANSACTION`), `status` (`open`,
`committed`, `rolled back`, or `no begin`: in a data backup's tail the system's work, in a log backup also
a transaction begun in an earlier log), `begin_lsn`, `end_lsn`, `records`,
`row_operations`, `after_checkpoint` (a row changed after the backup's checkpoint, or extents set after it by a
transaction that changed rows), and `tables`, each
with its `schema_name`, `table_name`, `index_id`, `allocation_unit` and its `effect` (`dirty`, `stale`,
or NULL when the page copies are what `RESTORE` gives). `tables` is worked out only when it is selected: the
log is read again for it. The pages a transaction changed are in `mssql_backup_transaction_records`, one row per
record.

`mssql_backup_transaction_records` has one row per record: `lsn`, `previous_lsn` (the transaction's
record before it), `operation` and `context` (`fn_dblog`'s names, `LOP_INSERT_ROWS`, `LCX_CLUSTERED`),
`transaction_id`, `transaction_status`, `page`, `slot`, `allocation_unit`, `schema_name`, `table_name`,
`index_id`, and `contents`:

| operation | `contents` |
|---|---|
| `LOP_INSERT_ROWS` | `{rows: [...]}`: the rows inserted (a page split moves many in one record), each a struct of the table's columns as `mssql_backup_scan` reads them -- but a `geometry` / `geography` value as its ISO WKB (a `BLOB`, the curves included: the records have no WARNING to say a NULL) |
| `LOP_DELETE_ROWS` | `{row: {...}}`: the row deleted, as it was (NULL when the record logs none) |
| `LOP_MODIFY_ROW` | `{offset, size, before, after}`: the bytes changed in the row |
| `LOP_MODIFY_COLUMNS` | `{ranges: [{offset, before, after}, ...]}` |
| `LOP_BEGIN_XACT` | `{name}` |
| others | `{elements: [...]}`: the record's contents as bytes |

A row is given as bytes, with `undecoded` saying why, when it is not a base table's row (an index's, a
LOB fragment), its values are stored off row (their pages are the backup's, not the record's moment),
or it is ROW- or PAGE-compressed (for now). The names of tables need the backup's catalog: a log backup's
records, and a differential's given without its full, name allocation units only. Both are on an
attached backup as `b.transactions()` and `b.transaction_records()`, with `version :=` / `as_of :=`.
A transaction's state is known only at the log's end, so a listing that selects `transaction_status`
reads the whole log before its first row; one that does not (and does not `SELECT *`) streams from the
start, and `contents` is decoded only when selected.
The oracle lane compares every record with `fn_dump_dblog` over the same files on SQL Server 2017-2025.

Over object storage the log is read ahead of its parsing: two waves of up to 128 MiB each (a sixteenth of
`memory_limit` at most), the next fetched while this one is parsed and held in DuckDB's external file cache until
the reads pass it, whatever the log's length; a striped backup's files share those two waves, each a
part of them (at least a 2 MiB piece each). It needs a remote file whose reads that cache keeps (on by default);
with the cache off, DuckDB's `threads` at 1, or a scan's `max_threads := 1`, the log is read one chunk at a time. Measured on a 531 MB log
backup behind 100 ms each way: its transactions listed in 4.8 s, 31.6 s before.
The waves stay pinned while a consumer of `mssql_backup_transaction_records` is slow between its chunks: up to an
eighth of `memory_limit` (under a limit below about 100 MiB, a few waves of 2 MiB), counted by DuckDB's buffer
manager, beside the 4 MiB chunk the listing reserves itself.
