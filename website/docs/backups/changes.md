---
title: Changes between Two States
sidebar_label: Changes between states
sidebar_position: 6
---

# Changes between Two States

`mssql_backup_schema_changes` gives what changed in the schema from one state of a history to another,
as an importer applies it before the rows -- compared by object id and column id, so a rename is a
rename. Every table is compared, the system and internal ones of schema `sys` too: each row carries the
object's `type` (`U` a user table, `S` a system base table, `IT` an internal one, `V` a view) and
`is_ms_shipped`, and an importer that mirrors only the user's objects keeps `WHERE NOT is_ms_shipped`.
Across a history break every table is a reload, the hundred-odd of schema `sys` with them:

```sql
FROM b.schema_changes(start_version := 41, end_version := 42);
FROM mssql_backup_schema_changes('b', start_version := TIMESTAMP '2026-11-17 14:00');
FROM mssql_backup_schema_changes('/backups/sales_full.bak', diff := '/backups/sales_diff.bak');
```

| `change_type` | When |
|---|---|
| `table_created`, `table_dropped`, `table_renamed` | as they say |
| `table_truncated` | `TRUNCATE` (the partition's pages all freed: its allocation starts anew, or not at all; a `DELETE` of every row or a shrink is no truncation), with the `partitions` concerned |
| `partition_switched_out` | a partition's rows moved to another table that the newer state still has (a sliding window's `SWITCH OUT`), by its old partition number |
| `table_reload` | the table is to be read whole: recreated under a new object id, a partition switched in from another table where it held rows or pages (its pages are not rewritten, so they cannot be told apart by their LSNs; the empty partition a `SWITCH OUT` trades back to the table it empties is none: rows put in it since are on pages written since), a clustered columnstore rebuilt (its rows' keys hold their rowset, which a `REBUILD` replaces; `partitions` then names the rebuilt partitions by the newer state's numbers where it can tell them, NULL where it cannot), a table made a clustered columnstore or no longer one, or the database restored or recreated between the two states (`reason` says which) |
| `column_added`, `column_dropped`, `column_renamed`, `column_type_changed`, `column_nullability_changed` | with the old and new name, type and nullability; the type of a column under Always Encrypted ends in ` ENCRYPTED` (`int ENCRYPTED`), so that turning it on or off is a type change |
| `table_key_changed` | the key an import matches the table's rows by (`mssql_backup_indexes`' `is_row_key`, spec 089 D4) is on other columns in the newer state, or one of its columns has another type (the values an import holds may no longer match). `keys := MAP {object_id: [column ids]}` (the older state's object ids) gives the key an importer already matches a table by: that key is kept while a usable unique index of the newer state is on exactly its columns, though another index would be picked first there (a unique index made again, one added, a unique clustered index added beside the primary key), and the event comes only when it is no longer a key -- the newer state's pick is then the new key; an empty list (a table matched by `_mssql_rid`) has the event while the newer state has a key. `key_columns` and `old_key_columns` list the key's columns in key order, each its `column_id`, `name` and `duckdb_name` (the name the scan reads it under) -- an empty list for a table with none, NULL for every other event and for a state whose index rows a copy taken under writes holds twice (its key not judged) -- and `reason` says which index each key is. A key re-created on the same columns, or a key column renamed, is none. A table reloaded (`table_reload`) re-picks its key anyway: one recreated under a new object id, or across a history break, has no key event |
| `view_created`, `view_dropped`, `view_renamed`, `view_definition_changed`, `view_indexed`, `view_unindexed` | with the old and new T-SQL, which the lake keeps though it cannot run it |

The rows come in the order an importer applies them: the tables' reloads and drops, then each kept
table's rename, truncation, switch, columns (renames, drops, additions, type and nullability changes) and
key change, then the tables created, then the views. `start_version` / `end_version` take a version's number or a
time; with neither, the default version against its full alone. One state gives no rows, not an error,
so an importer can ask on every backup. An index rebuild, a partition `MERGE` or `SPLIT` and a switch to
a table since dropped are no event: their pages are written anew, or their rows are gone, and the row
changes see them. A clustered columnstore's rebuild is the exception: its rows have no pages, they are
keyed by their rowgroup in their rowset, so a `REBUILD` (of the index or of a partition) gives every row
of the partitions it rebuilt a new key -- a `table_reload`. It is read from the rowsets: rows that left
rowsets no table keeps and arrived in rowsets no table had. When they left and arrived under the same
partition numbers, `partitions` names them (the newer state's numbers); when the numbers differ -- a
`REBUILD` in the window of a `MERGE` or `SPLIT` that renumbered its partition, the index made anew on
another scheme, a switch out beside a switch in -- `partitions` is NULL, the whole table. A partition
switched out to a table since dropped and loaded again reads as a rebuild of it. Either way `partitions`
is advisory: `mssql_backup_table_changes` reads any reload's newer state whole. A table made a clustered
columnstore, or one no longer (with rows or without), is a `table_reload` of the whole table: every key
changes form. A columnstore's internal rowsets (delta stores, the delete bitmap) are the table's own: a
`REBUILD` gives no event of an internal table. `partitions` is NULL for every event that names none.
Partitions are matched by their data (rowset), not their number, which a `MERGE` or `SPLIT` moves. A table recreated under a new object id is a reload with no column events: compare its
columns to know whether the lake's table still fits. Not events: a column's collation, identity,
computed definition or sparseness alone.

### Which tables changed

`mssql_backup_changed_tables` lists the tables that may have changed between the same two states, one row each, so an
importer reads the row changes of those alone rather than of every table of a database:

```sql
FROM b.changed_tables(start_version := 41, end_version := 42, recovery := true) WHERE NOT is_ms_shipped;
```

Each row is the table (`object_id`, `schema_name`, `name`, `type`, `is_ms_shipped`), `row_changes` (some page of it
was written between the two states, or allocated or freed), `schema_events` (its `schema_changes` events),
`est_pages` (about how many pages it differs by: a reload's both states'; NULL, with why in `reason`, when its pages
could not be listed) and, under `recovery := true`, `status` and
`reason`: whether recovery makes it exact in each state it is read in (`recovered`, `unrecoverable`,
`not_recovered`, or `unknown` when rows of aborted transactions may be read, or when changes may be in a data file
one of the backups leaves out), and why. The `reason` of a file left out is given without `recovery` too. A table with neither row changes nor events is not listed. No row is decoded: the pages
both states list are read for their headers only -- a differential's own when it lies over the older state's full --
and a page that one state lists and the other does not counts too; under recovery so does a table the newer state's
log tail holds records of, and one the older state's does when its recovery may have rewritten pages a later copy
keeps otherwise (a transaction open at its end, or a differential over its full). `est_pages` counts those pages
too. A memory-optimized table's changes are in no page: its `est_pages` is NULL. Under `recovery := true` the list is a superset of the tables whose rows differ between the two states as
`RESTORE ... WITH RECOVERY` gives them. A page written with no row changed (one a shrink
moved, one an open transaction changed) lists its table; `table_changes` then finds nothing in it.

### Row changes

`mssql_backup_table_changes` gives a table's rows that changed between the same two states, as
DuckLake's `table_changes` names them; `mssql_backup_table_insertions` / `_deletions` the rows an
importer inserts (inserts and the updates' new rows) and deletes (deletes and the updates' old rows):

```sql
FROM b.table_changes('dbo', 'orders', start_version := 41, end_version := 42);
FROM mssql_backup_table_deletions('b', 'dbo', 'orders', start_version := TIMESTAMP '2026-11-17 14:00');
```

Each row is `change_type` (`insert`, `delete`, `update_preimage`, `update_postimage`), then the
table's columns in the newer state's schema (a column the older state did not have is NULL in its rows,
one it dropped is gone), then `_mssql_rid`: the row's key, a clustered table's key or a heap row's place;
then `_mssql_old_rid` and `_mssql_cause` (below). A heap row forwarded to another page keeps its
`_mssql_rid` (its place before it moved); a heap row a shrink or a rebuild moved has a new place, so it
reads as a delete and an insert, as does a row deleted and inserted again. A clustered table's rows keep
theirs wherever they move.

### A clustered columnstore's row changes

A table with a clustered columnstore index changes differently from a rowstore one: a compressed rowgroup's rows never
change -- a deleted row is an entry of the partition's delete bitmap, an updated one such an entry and a new row in a
delta store --, and the tuple mover (or a `REORGANIZE`) moves a delta store's rows into a new compressed rowgroup and
merges rowgroups into new ones. So its row changes are read from what changed: the delete bitmaps' entries, the
rowgroups that appeared or went (or became `TOMBSTONE`), and the delta stores' rows, compared as a rowstore's. A row of
a compressed rowgroup has `_mssql_rid` `0x02` ‖ its rowset, rowgroup and tuple, a delta store's row `0x03` ‖ its
rowset, rowgroup and hidden key, as the scan gives them.

The rows the tuple mover or a `REORGANIZE` moved are paired. A table with a usable unique B-tree key (the key
`mssql_backup_indexes` marks `is_row_key`, the same in both states) pairs its rows by that key, always: a row that
only moved is no change, a row deleted and inserted with other values an update. A table with none pairs them under
`rid_moves := true` by their values -- each a move whose `_mssql_old_rid` names its delta-store row --, else they are
deletes and inserts. The values are compared as DuckDB holds them, the older state's cast to the newer state's
types, whatever stores them. A `REBUILD` is a `table_reload`, a `TRUNCATE` (its rowgroups numbered again from 0)
and a `SWITCH OUT` give their partition's rows with `_mssql_cause`, as a rowstore's.

Both states' delete bitmaps are read whole for it, their entries sorted through DuckDB's sort (spilled to
`temp_directory` past `memory_limit` / `operator_memory_limit`), and each changed rowgroup is read a vector at a time,
twice when its rows are paired (for their digests, then for the rows); nothing of a table is held in memory.

`rid_moves := true` pairs the changed rows by their values first, then by `_mssql_rid`, so a row that only
moved -- a heap `REBUILD`, a shrink, a `SPLIT` moving a partition's rows -- is one change, not a delete and an
insert: an `update_preimage` at its older place and an `update_postimage` at its newer, whose
`_mssql_old_rid` names the older (NULL on every other row). That is what a table with no key is matched by.
The values are compared whatever holds them: in row or off row, compressed or not. A row both moved and
changed is still a delete and an insert, and identical rows pair any with any (the same rows). A row deleted
while another is updated to its values pairs as a move of the deleted one, and the other's old values are
the delete. It costs more than the pairing by place: every changed row's values are decoded, its values
stored off row read whole, and the rows kept by their values' digests before they are paired, in partitions
and sorts DuckDB writes to its `temp_directory` past `memory_limit` (or `operator_memory_limit`), so a table
of many identical rows rebuilt is paired without holding a value's rows. The values are compared as their type stores
them, so rows whose column was widened (`int` to `bigint`) and then moved by a `REBUILD` in the same step pair as
deletes and inserts. A table keyed by a unique clustered
index pays nothing for it: equal values there are one key, so no row moves to another, and its listing is the one
without `rid_moves`:

```sql
FROM b.table_changes('dbo', 'events_heap', start_version := 41, end_version := 42, rid_moves := true);
```

A partition a `TRUNCATE` emptied, or a `SWITCH OUT` took to another table (the rule `schema_changes` reports
`table_truncated` and `partition_switched_out` by), is read whole: every row it had is a `delete` whose
`_mssql_cause` is `truncate` or `switch_out`, every row a truncated one has since an `insert`, and none of
them is paired with another row, though a reload may take the pages the `TRUNCATE` freed. A partition
switched out to a table since dropped is plain deletes. One case the catalog cannot tell: a small table
truncated and loaded again whose reload takes back the very page it started on (its first page, its rowset
and its row count all as before) reads as rows deleted and inserted in place -- no `table_truncated`, the
rows paired by place. Whether a reload takes that page is the server's allocation; on the SQL Server 2025 test
backups it did. This holds unless the history holds the log backups between the two
states: the `TRUNCATE` is then read from the log, and the partition is read whole as any other truncated one.
Every listing between two versions (`schema_changes`, `changed_tables`, `table_changes`) reads those logs for
this: one pass over their bytes, local or remote, each backup's log once while it stays in the cache -- what was
found is kept with it, and so is a log that could not be read whole, with a warning in DuckDB's log (a TDE
database's log is read under its key, and without the secret for it the listing is refused). A log file of the
history that the storage then does not deliver -- gone, refused, a network error -- fails the listing, as a read
of the backups' pages does, rather than the listing going on without its `TRUNCATE`s. A `DESCRIBE` reads none. A
`TRUNCATE` of a table past 128 extents gives it new allocation units, which tell it without the log.

Under `recovery := true` (else an attached backup's `recovery` option) both states are read as
`RESTORE … WITH RECOVERY` leaves them ([Reading a table as RESTORE gives it](consistency.md#reading-a-table-as-restore-gives-it)): a transaction open at
either backup's end is undone there, so neither its uncommitted rows nor the rows a backup copied before a
change are listed, only what changed between the two restored databases. A transaction open at the older
state and committed by the newer one is listed: the pages compared are those written since the older state's
**watermark**, the lower of its LastLSN and the start of the oldest transaction its recovery undid, not since
its checkpoint. A table that recovery cannot make exact in a state it is read in is refused by name, with the
reason; `recovery := false` compares its copies as they are.

```sql
FROM mssql_backup_table_changes('b', 'dbo', 'orders', start_version := 41, end_version := 42, recovery := true);
```

Only what may have changed is read: the newer state's pages written since the older state's backup
began (their LSN not below its FirstLSN or CheckpointLSN, whichever is lower) -- a differential's own pages,
when it lies over the older state's full; every page's header otherwise (two fulls, or a full after a
differential) -- each with its older version; and the older state's pages the table no longer has. On a page the two versions share, a record whose bytes lie unchanged at the
same place is the same row, unchanged, and is passed over; the others are paired by `_mssql_rid` and
compared as stored -- or by their values when the two states lay their records out differently (a `REBUILD`
that drops a dropped column's bytes, `ROW` or `PAGE` compression, an `ALTER COLUMN`'s rewrite), so a rebuilt
table's rows are not listed as updates of the same values; and always for a change-tracked table, whose
tracking column an `UPDATE` rewrites even when it sets a value to itself. A value stored off row changed in place rewrites only its LOB pages, not its row's
page (measured on SQL Server 2022): when a table's LOB pages changed, its rows' value trees are walked
(their leaves not read) and a row whose tree touches a changed page has its two versions' values
compared by their digests. A created table, or one to reload (see `schema_changes`), gives all its rows as
inserts. A column whose type changed takes the older rows' values through DuckDB's cast, not the
server's conversion; a value the cast refuses is NULL, with a `WARNING` in `duckdb_logs`.

The pages are read on DuckDB's threads, a unit of pages at a time per task, as a scan cuts them, and
each unit's changes are returned as it is done. A row that moved to another page (a page split, a
shrink, an index rebuild moves every row) cannot be paired on its page: it is kept by its place and
digests -- about a hundred bytes and its key, not the row -- in partitions by `_mssql_rid` that DuckDB
writes to its `temp_directory` past `memory_limit`, as its own hash join does, and paired one partition
at a time when every unit is done. A chunk's decoding is reserved against half of `memory_limit`, as
the scan's is.

The digests are XXH64 with the length by default: an accidental collision is out of reach, but bytes chosen to collide (by someone who writes to the source database and wants a change to
go unseen) are not. `SET mssql_backup_change_hash = 'sha256'` makes them SHA-256, a few per cent slower
on DuckDB's threads (about 15 % on one).
