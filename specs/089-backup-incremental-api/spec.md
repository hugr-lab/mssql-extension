# Spec 089: a backup chain into a lake -- the change feed and its applier

Status: **revised**, 2026-12-17 (owner, DQ-53). Not started. Replaces the draft of 2026-11-05 (the
lake-mode reader and the Parquet export), which DQ-52 had already cut down; that draft is in git history
(the parent of this revision) and § From the 2026-11-05 draft says what became of each part. Depends on
085, 088 and 090 (restore mode built; chain mode planned there). Markers and source abbreviations as in
085 (DuckLake as `DL/`, DuckDB as `DD/`); the owner's decisions as DQ-nn
([decisions.md](../085-backup-reader-core/decisions.md)). Reviewed on #802 (oluies, 2026-12-17): its twelve
findings are folded in, each marked "review of #802"; so are those of its second and third reviews (2026-12-18),
marked "second review of #802" and "third review of #802".

## Summary

A SQL Server database is mirrored into a DuckLake from its backup files alone: a full, then its
differentials and log backups, then the next full, and so on. Each applied file becomes one lake snapshot
holding what `RESTORE … WITH RECOVERY` gives at that file's end. So the lake lags the source by one backup
interval, and with log backups every 15 minutes it is a mirror at 15-minute steps. The lake follows the
source's schema changes, and a table can keep rows the source purges.

The work splits in two:

- **The change feed (the reader).** Between any two versions of an attached backup history, the reader
  gives the schema changes, then each table's row changes. That is DQ-47 / DQ-48 / DQ-52, mostly built
  (085 PR 4c, 090 restore mode). This spec adds what the feed still lacks for an importer: changes over
  recovered states, clustered columnstore tables, a list of the tables that changed, each table's keys,
  and rows that only moved.
- **The applier (new).** `CALL mssql_backup_apply('src', 'lake')` applies the feed to an attached
  DuckLake, one DuckLake transaction per source version, through DuckDB's own SQL (DDL, `DELETE`,
  `MERGE`). It keeps its registry in the lake and handles per-table modes (`mirror`, `accumulate`,
  `retain`, DQ-49), a history log of row versions, the initial load, reloads and retries.

The applier lives in this extension (owner, 2026-12-17, DQ-53): almost everything it decides depends on
the backup reader's model. It talks to the target only through DuckDB's catalog and SQL. DuckLake is the
first target; Iceberg (Unity Catalog, OneLake) comes in a later version (§ Later versions).

## The operating model

What DQ-47, DQ-48, DQ-49 and DQ-52 decided, and this spec builds on:

- **The chain is kept** (DQ-52). Every file from the last full to the last log backup stays available.
  The importer reads P's state from the files, never from the lake (E25 §3).
- **A version per file** (DQ-48, extended to log backups by 090's chain mode). `ATTACH '<glob>' AS src
  (TYPE mssql_backup, history true, recovery true)` orders the files into versions;
  `mssql_backup_refresh('src')` takes in new ones.
- **A change is between two versions, any two** (DQ-47): `mssql_backup_schema_changes(src,
  start_version, end_version)`, then `mssql_backup_table_changes(src, schema, table, start_version,
  end_version)`. A skipped version costs nothing and loses only rows that lived and died inside the step.
  So **the target's cadence is its own**: every log backup, hourly, or one step to catch up after an
  outage.
- **One lake snapshot per applied version**: DDL first, then the rows, then the registry, in one DuckLake
  transaction (files-as-base § The lake).
- **Per-table modes** (DQ-49): `mirror` (the default), `accumulate` (deletes not applied), `retain`
  (deletes older than a threshold not applied). A delete not applied leaves the row archived, out of
  every later match (D3). TRUNCATE and SWITCH OUT are events, not reloads.
- **No dirt in the lake** (R§4): the source is read under `recovery`. A table recovery cannot cover
  follows the `unrecoverable` policy (owner, 2026-11-28: `skip` by default, `as_read`, `strict`).

## What exists (main, d26675d2, 2026-12-17)

| piece | state |
|---|---|
| history ATTACH, `mssql_backup_refresh`, `mssql_backup_snapshots`, `AT (VERSION / TIMESTAMP)` | built (085 PR 4c-2); versions are fulls and differentials. **Log backups are left out with a WARNING** (`LogHistorySkipped`, `backup_opened.cpp`). `snapshots` has the checkpoint LSN, the backup set and fork GUIDs, but no first / last LSN or family GUID |
| `mssql_backup_schema_changes(start, end)`: table / column / view events, `table_reload`, `table_truncated`, `partition_switched_out` | built (085 PR 4c-3, 088 acceptance 8); `recovery :=` since 090 PR 2 |
| `mssql_backup_table_changes` / `_insertions` / `_deletions(start, end)` | built (085 PR 4c-3): pages written since the older state's checkpoint (`old_checkpoint`), rows paired by `_mssql_rid` (`LoneRows` pairs a row that left its page by its rid). A heap row whose rid changed (a REBUILD, a shrink) is a delete and an insert (DQ-47). **No `recovery :=`**: it compares the copies as they are. **A clustered columnstore is refused by name** ("whose row changes are not listed yet (spec 088 D7)") |
| restore mode: a full, a full + its differential, DDL in the tail, ROW / PAGE, delta stores, the tuple mover | built (090 PR 1–4c); `recovery` off by default until 090 is done |
| log backups | read as records only (`mssql_backup_transactions` / `mssql_backup_transaction_records`); **chain mode** (redo across log backups, versions per `.trn`) is 090's, not started |
| an importer | none. mssql-ducklake 022–024 (PR #56) and 025 (PR #57) were written for the lake-as-base model (deletes by `_mssql_page`, mirrors, allocation images, pending pages) and are superseded by DQ-52 and this spec |

## What other specs plan (not repeated here)

- **090 chain mode** (DQ-52, files-as-base § What changes): log backups as versions, their bulk-logged
  extents as a page store, redo of every page kind (catalog, page images, allocation), the base selection
  and the continuity check, the history holding log versions, W on every recovered state. Then `recovery`
  on by default. Under way since 2026-12-18; its plan goes into spec 090, and its P → Q over redo comes
  after this spec's PR 1a. This spec needs from it one more thing, stated in D2: within one call of the
  applier, a version's recovered state is built once, not once per table.
- **090's remaining guards**: ADR, RCSI and snapshot isolation (version tags), after the release. Until
  then a database with them on is recovered as any other, its version tags unmeasured (090, said in the
  user docs): no table is reported `unrecoverable` for them, so the applier's policy does not catch
  them (§ Risks).
- **087 E10**: the log tail under TDE (refused today).
- **Partial / file / filegroup backups**: after 088 (owner, 2026-11-19); a history leaves them out.
- **DQ-50**: modules (procedures, functions, triggers) and their events in `schema_changes`, with #210.

## Decisions

- **D1 — the reader gives a change feed; the applier owns the lake.** The reader never names a lake
  object (the old D1, kept). Its outputs are the functions of § The change feed. The applier writes only
  through DuckDB SQL against an attached catalog, so a target is a catalog type with a profile (D9).

- **D2 — the change feed is exact, recovered, and cached per step.** `table_changes` gets
  `recovery :=` (else the source ATTACH's option) and compares two **recovered** states. Within one base
  that is 090 restore mode on both sides; over log backups it is 090's chain mode, whose copy-on-write
  redo gives P and Q at once (files-as-base § The import). The pages compared are those written past
  **W(P)**, the lower of P's LastLSN and the first LSN of the oldest transaction open at P
  (files-as-base, E25 §4), not P's checkpoint as today (`old_checkpoint`): a transaction undone in P
  that commits later leaves its pages at LSNs below P's end. A transaction open at P whose BEGIN the
  tail does not hold lowers W to the tail's start, `min(FirstLSN, CheckpointLSN)`. LastLSN is the next
  record's LSN, so a page is compared when its LSN is W or more (PR 1a). W is a field of the recovered
  version (`RecoveredBackup::watermark`), set here for fulls and differentials (task 1) and by 090's
  chain mode for log versions. A recovered version is built once per apply step and shared by the
  step's calls: `changed_tables`, `schema_changes` and every table's `table_changes`. A table that lags
  behind the step moves from its own P (D8), recovered once per step too. The calls go through 090's
  `OpenedBackup::Recovered` and `RecoveredTableOf`:
  - the catalog stage is kept in the opened backup's cache under its estimate (085 D9; 090 D9's spill);
  - a table's recovered pages are kept only while a statement holds them (090 D11 step 1.5b). So the
    step holds a table's `RecoveredTable` while that table's own calls run, and `RecoveredTableOf`
    finds the held one (`live_tables_`). The step holds one table at a time, released before the
    next, so a large step does not keep every changed table's pages at once (task 1; agreed with
    090's chain mode, whose copy-on-write P and Q hand out the same type).

  A table read as it is (`as_read`, below) compares the pages past P's `min(FirstLSN,
  CheckpointLSN)`, as files-as-base keeps for copies read without recovery. A table unrecoverable in
  either state is named in `changed_tables` (`status`, `reason`), and the applier's policy decides. Under `strict` the step is refused. Under `as_read` the table is applied from the
  copies as they are, and the registry marks its lake state `as_read`. A diff between a recovered state
  and one as read is not a change set, so both crossings compare by key (D7): the first `as_read` step
  compares Q as read with the lake's recovered P, and the first step whose Q is recoverable compares
  recovered Q with the lake's dirt, which heals it. In between it is compared with Q as read too, not
  moved by the feed without recovery as first designed (PR 2d as built, part 3). Only Q is judged for such a
  table (review of #802).

- **D3 — the applier's step is two statements per changed table, over a change set classified by
  key.** The step's net change set is read once into a temporary table and classified (DQ-49, review
  of #575):
  - **A table with a key** (D4 (a), (b)): the feed's pairing is set aside. Its removed rows (deletes and
    `update_preimage`s) and added rows (inserts and `update_postimage`s) are matched by D4's key: a key
    on both sides is an **update** (a row deleted and inserted again, D3's limit below; a heap row the
    server moved), a key removed only a **delete**, judged by the mode, a key added only an **insert**.
    So an update whose key changed is a delete of the old key and an insert of the new one. The feed
    pairs by rid, and in a heap a slot freed by a delete and filled by an insert in the same step pairs
    the two rows as an update: kept as one, `accumulate` would overwrite the deleted row. Hence a real
    `UPDATE … SET pk = …` leaves its old-key version archived in `accumulate` / `retain` (`__history`
    logs both rows, D10), and a swap or a chain of keys inside one step comes out right in every mode
    (review of #802).
  - **A keyless table** (D4 (c)): the feed's pairs, under `rid_moves` (asked for on keyless tables
    only), are the updates: a pair at one rid updates the lake row at that rid, a **move**
    (`_mssql_old_rid` set, the values equal) the lake row at its old rid. A lone row is a delete,
    judged by the mode, or an insert.
  - **An update whose values are all equal** (every row of a keyed heap a REBUILD or a shrink moved,
    removed and added again under its key) is dropped from the set: no statement touches its row, and
    `__history` does not log it. A keyless move stays, for its new rid, and is not logged either (D10).
  - **A TRUNCATE or a SWITCH OUT** (`table_truncated`, `partition_switched_out`) is applied first, as
    DQ-49 says. The rows it removed come from the feed, which marks each with its cause, `truncate` or
    `switch_out` (`_mssql_cause`, § The change feed), by the rule the two events use: a rowset the table
    kept whose pages a TRUNCATE dropped, of the whole table or of some partitions (`WITH (PARTITIONS …)`;
    the signal is the rowset's allocation, its IAM chain or its first page another, `Truncated` in
    `backup_schema_changes.cpp`), and one another table holds in Q. The feed lists **every** row P had in
    such a rowset as removed, whether or not Q lists the same page ids again: a reload in the same step
    often gets the freed pages back, and a row of P on such a page must not pair, by rid or by key, with
    the reload's row that took its place. Q's rows in a truncated rowset are listed as added, none paired
    (third review of #802). Rowsets, not partition numbers: `table_truncated` numbers partitions in Q
    and `partition_switched_out` in P, and a SPLIT or MERGE renumbers them. The marked rows are matched
    to the live rows by key, or by `_mssql_rid` in a keyless table. The partition function is never
    evaluated in the lake: DuckDB compares a string by its bytes, not under the column's collation, and
    NULLs (in the leftmost partition, or with a NULL boundary under RANGE RIGHT), RANGE LEFT against
    RIGHT and a SPLIT or MERGE in the same step would pick other rows, which `mirror` deletes for good
    (second review of #802). Those rows are deleted in `mirror` and archived otherwise, logged once with
    their cause (D10), and taken out of the set's removed side. Q's rows there are then inserts, so a
    table truncated and loaded again with the same keys keeps its purged rows in `accumulate` /
    `retain`. Two cases the feed does not tell apart:
    - a row an update moved out of a partition before the partition was switched out in the same step
      is marked with that partition's rows, so `accumulate` / `retain` archive its old version under the
      switch, and its new version is an insert;
    - a partition switched out to a table dropped in the same step (a sliding window's staging table)
      raises no event: its rowset is no table's in Q, as a rebuilt or merged one's is not, so its rows
      are plain deletes, archived with no cause, and a reload of their keys in the step is D3's limit.

    `mirror` ends right in both.

  Then:
  1. the deletes, by the mode: `DELETE FROM lake.t WHERE <key> IN (…)` for those it applies, and
     `UPDATE lake.t SET _mssql_deleted_at = <Q's finish time> WHERE <key> IN (…)` for those it keeps;
  2. `MERGE INTO lake.t USING <updates and inserts> ON <key> WHEN MATCHED THEN UPDATE … WHEN NOT MATCHED
     THEN INSERT …`.

  An update stays an update, so DuckLake keeps the row's `rowid` (row lineage) and its own
  `table_changes` reports it as one (DQ-49). A keyless table (D4 (c)) matches on `_mssql_rid`, a move on
  its `_mssql_old_rid`, and the `MERGE` sets the new rid. So a move is an update, never a delete, and an
  `accumulate` table gets no duplicate.

  **Archived rows take no part in any match** (review of #802). An `accumulate` / `retain` table
  carries `_mssql_deleted_at TIMESTAMP`, a column for users, unlike DQ-02's opaque ones: NULL in a live
  row, else the finish time of the backup whose step kept a delete the source made. Every match of the
  applier (both statements, D4's key check, D7) is restricted to `_mssql_deleted_at IS NULL`. Without
  it, a key the source purged and later used again, or a heap slot it freed and later filled, would
  match the archived row, and the `MERGE` would overwrite it. The source's current rows are `WHERE
  _mssql_deleted_at IS NULL`. This refines DQ-49, which replaced "the lake's row of that key" in every
  mode and did not consider a purged key used again. A `mirror` table has no such column: a mode change
  to `accumulate` / `retain` adds it. One to `mirror` deletes the archived rows (`WHERE _mssql_deleted_at
  IS NOT NULL`, logged as no change: the source changed nothing) and drops the column; the live rows
  already equal the source, so no comparison is needed (review of #802).

  **A limit of `accumulate` / `retain`: a row deleted and replaced inside one step reads as an
  update**, and is overwritten instead of archived. Without the log records nothing tells the two apart:
  - in a table with a key, a key deleted and inserted again in one step (a purge, then a reload of the
    same ids before the next backup) is on both sides, so an update (second review of #802);
  - in a keyless table, a heap slot freed by a delete and filled by an insert pairs the two rows by rid.
    A row that moved (a REBUILD, a shrink, even onto a page freed in the same step) is paired by its
    values first (`rid_moves`, § The change feed), so moves do not cause it; a row both moved and
    changed in one step is a delete and an insert, which archives its old version.

  `keep_history` keeps the overwritten row as the update's preimage (D10). `accumulate` / `retain` on a
  table not in `keep_history` gives a WARNING when configured, naming this and the ways out:
  `keep_history`, and for a keyless table a unique key at the source. (Over log backups the records would
  tell a delete and an insert from a modification; using them is not planned.)

  The value pairing has a tie of its own, which archives the wrong row rather than none: a row deleted
  while another is updated to its values archives the other's old values (§ The change feed).
  `keep_history` logs the same delete, so there only "as of" is right, as multisets.

  The converse comes from comparison rules. SQL Server compares a string key ignoring trailing spaces,
  and under an insensitive collation case, accents, kana type or width too, and a binary key with the
  shorter value padded by zero bytes (`0x01 = 0x0100`); the lake matches bytes. So a key updated only in
  those (`'abc'` → `'ABC'` under a CI collation, `'abc'` → `'abc '`, `0x01` → `0x0100`) is a delete of
  the old form and an insert of the new one: `mirror` ends right, `accumulate` / `retain` archive the
  old form, which the source never deleted, and `__history` logs a delete and an insert (second review
  of #802).

- **D4 — rows are matched by key, never by page.** The lake has no `_mssql_page` and no `_mssql_lob`
  (DQ-52's open point 1, decided here). Per table, the first that applies:
  - (a) the clustered index, when it is unique;
  - (b) else the primary key, or a unique index or constraint that is not filtered or disabled;
  - in both, only when every key column is stored (a computed column that is not persisted has no value the
    reader reads: PR 1b), NOT NULL (a unique index admits one NULL key, which
    `MERGE … ON t.k = s.k` never matches) and its DuckDB type holds its values one to one. The rule is
    the `TYPE mssql` path's `IsRoundTripExactForKey` (spec 077 W1, `catalog/mssql_rowid_key_choice.hpp`)
    over the reader's types: a `time(7)` or `datetimeoffset(7)` key, or a `datetime2(7)` key read as
    `TIMESTAMP`, truncates, and two source keys would collapse into one lake key. One case more than
    that rule: a `datetime2(7)` key read as `TIMESTAMP_NS` is not exact either, since a value outside
    1677–2262 reads NULL (093 D8) and a NULL key never matches (review of #802);
  - (c) none of these: a keyless table. The lake table carries `_mssql_rid BLOB` (DQ-02's
    serialisation: a clustered table's is `0x01 ‖` its stored key, so a clustered key that fails the
    rule above still matches exactly), and the feed reports a row whose rid changed as an update
    linked to its old rid (`rid_moves := true`, § The change feed; D3). A heap REBUILD moves every
    row and a shrink the rows on its relocated pages, and the lake updates each of them once, with a WARNING naming the table. A
    clustered columnstore with no usable unique B-tree key is keyless too: the tuple mover renumbers its
    rows (088 D3), so a compressed delta store's rows are moves.

  The key is kept (review of #816, owner 2026-12-19: kept by the reader, from the key the applier gives): a
  table keeps the key it is matched by while the newer state has a usable candidate on exactly its column
  ids, though (a), (b) or the rowid order would rank another first there -- a unique index made again under another index id, one added on an
  identity column, a unique clustered index added beside the primary key change nothing, and cost no D7
  compare. The feed judges the key the applier gives (`keys :=`, from the registry: the lake's key can be
  older than P, keyed before it and kept since). A table it does not give is compared by each state's own pick,
  so a caller that follows the events holds each state's pick and never misses a key's loss (a key kept from
  P's pick alone would: kept into Q where (a) picks another, then dropped at R, with no event between Q and R).
  A lake built anew at Q picks Q's key, one carried forward may keep an older one that is still a key -- both
  identify the same rows.

  A key change at the source (`table_key_changed`, § The change feed: the key on other columns in Q -- the
  key given no longer a key there --, or a key column of another type, whose values the lake's need not equal) re-picks the key -- Q's pick, the event's
  `key_columns` --, and that step
  applies the table by D7's comparison, whatever the old and new kinds; so does every `table_reload`, which
  has no key event of its own (PR 1b): the feed pairs by rid, and the
  lake's rows were matched by the old key. D7 matches by the new key only when the table's live rows
  hold it unique and with no NULL, which one query checks first (archived rows take no part, D3; a key
  column added in the step is NULL in them); else it matches by values (review of #802).

- **D5 — DDL follows DQ-49's rules, with DuckLake's real limits.** All of it runs in the step's
  transaction, before the rows, in DQ-49's order: renames (through a temporary name for a swap), drops
  (`mirror` only), adds, type changes. At the pin a type change is accepted when DuckDB's widest type of
  the two is the new type (`TypePromotionIsAllowed` over `DefaultTryGetMaxLogicalTypeUnchecked`,
  `DL/storage/ducklake_table_entry.cpp:956-967` at `dcf71031`, `:1008-1019` at `08089b16`, the same
  rule). That is wider than DQ-49 assumed ("integer widening and float32 to float64 only"). Task 7
  measured it, on rows in Parquet and inlined, older snapshots keeping the old type
  ([measured/T7-ducklake.md](measured/T7-ducklake.md)):
  - **accepted:**
    - an integer to a wider integer, to a wide enough decimal, or to a float;
    - a decimal whose integer digits and scale both do not shrink (past 18 digits too), or a decimal to
      a float;
    - `real` to `float`, and `bit` to an integer;
    - `date` to `datetime2` or `datetimeoffset`;
    - `datetime2(0-6)` to `datetime2(7)` or `datetimeoffset`;
  - **refused:**
    - a decimal change that loses integer digits (`decimal(10,2)` to `(10,4)` or `(11,4)`);
    - a change to or from a string or binary;
    - a narrowing;
    - `datetime2(7)` to a lower scale or to `datetimeoffset`.

  **A change into `datetimeoffset` is rewritten anyway.** DuckLake casts the old rows to `TIMESTAMPTZ`
  when they are read, in the reader's `TimeZone`: one row read as three instants under UTC, New York
  and Tokyo. SQL Server gives them the offset +00:00, so the rewrite's `UPDATE` casts them as UTC.
  Which other SQL Server changes the rule covers is measured in task 10. The rest are rewritten as
  DQ-49 says (rename to `c__old`, add, `UPDATE` with a cast, drop). In an `accumulate` / `retain`
  table, a cast that does not hold for every kept row puts the new values in `<name>__v2`. Lake columns
  are all nullable (DQ-23); SQL Server's nullability, default, identity and computed text go to the
  registry. A table renamed in the lake by hand keeps its name (DQ-27). A table dropped at the source is
  dropped in a `mirror` table (older snapshots keep it) and marked inactive otherwise.

- **D6 — the lake's types are the reader's, through the DuckLake profile.** The reader's map (085 D6,
  093), less what DuckLake cannot hold:
  - `vector` → `LIST(FLOAT)`: DuckLake has no ARRAY (`DL/common/ducklake_types.cpp:19-52,74-80`);
  - strings without a collation (DuckLake refuses collated VARCHAR, `:181-184`), the collation and code
    page kept in the registry;
  - no alias types but JSON (`:158-164`) -- and a json column is not a JSON in the lake all the same (owner,
    2026-12-21, PR 2b): a VARIANT by default where the target holds one, DuckLake among them (Parquet prunes rowgroups
    by a VARIANT's statistics), a VARCHAR -- its text -- with `json_type := 'varchar'`, and for a target that holds
    none. Not the source's `json_as` (which says how the backup is read); recorded in `config` (json_type), kept by a
    call that does not give it, and a call that gives another makes the tables with json columns again (their lake
    columns' types differ). The text becomes a VARIANT as DuckDB's JSON -> VARIANT cast reads it, as the reader's
    `json_as 'variant'` does (a source attached so is kept as it is): a document DuckDB cannot read, a lone surrogate's
    escape SQL Server keeps, is NULL. As a JSON it was written into Parquet and left the file unreadable. Measured in
    Parquet (review of #851, not inlined): DuckLake refuses a UINT64 of 2^63 or more (the cast's for a JSON integer in
    [2^63, 2^64)); and DuckDB 2.0.1's Parquet writer shreds every distinct key of a VARIANT into a column of its own
    (`analyze_variant.cpp`: every object field of the analysed rows a STRUCT field, a TODO on choosing which; its
    `variant_minimum_shredding_size` is the storage's, not Parquet's, and DuckLake offers no switch), some 0.3 MB a
    distinct key in the file -- 1000 keys 357 MB, a 10,000-key object past 4 GB, 1000 rows of 10 keys each their own 3.7
    GB, the row group's size no help. So (owner, 2026-12-21), with VARIANT the default: a json column whose documents hold
    more than 1000 distinct keys when its table is made (`ProbeJsonColumns`, one pass over the column at its load) is a
    VARCHAR, the reason in `columns.note`, and stays one (`KeepJsonDecisions`); a document of more than 1000 distinct
    keys is kept as its text inside a VARIANT column, and an integer of 2^63 or more is a `DECIMAL(20,0)`, exact
    (`mssql_backup_lake_variant`, oluies); a write that still runs out of memory names `json_type := 'varchar'`. A step writes its changes only, so a column of keys that are data
    (ids, dates) grows its keys a step at a time. A sql_variant column's values are retagged in Parquet as D6 says.

  The source ATTACH's `datetime2_7_as`, `geometry_as` and `json_as` options decide the rest, as for any
  reader of the backup. Task 7 measured two more limits
  ([measured/T7-ducklake.md](measured/T7-ducklake.md)):
  - **GEOMETRY loses its CRS.** DuckLake stores the type as `geometry`
    (`DL/common/ducklake_types.cpp:202-203` at `08089b16`). So a `geography` column
    (`GEOMETRY('OGC:CRS84')`) reads back as `GEOMETRY`, and `ST_CRS` returns NULL. The CRS goes to the
    registry with the column, as a collation does, and the docs say so.
  - **VARIANT holds what Parquet's VARIANT holds.** Measured on a column of mixed tags, as a sql_variant
    column is, inlined and in Parquet: DuckLake refuses the whole write if one value is tagged
    `TIMESTAMP_SEC`, `TIMESTAMP_MILIS`, `TIME_NANOS` or `TIMESTAMP_NANOS_TZ`, or is a `UINT64` of 2^63
    or more. (A column of `TIMESTAMP_NANOS_TZ` alone is accepted, but a sql_variant column is never
    one tag.) These tags come from:
    - the reader, for a sql_variant's `datetime2(0)`, `datetime2(1-3)`, `time(7)` and
      `datetimeoffset(7)` (`codec/variant/variant_envelope.cpp`, `EncodeInstant` / `EncodeTime`);
    - `json_as := 'variant'`, for a JSON integer that is not negative (`codec/json/json_codec.cpp`,
      `EmitDecimal`).

    The profile retags them:
    - the two timestamps as `TIMESTAMP_MICROS`, which is exact;
    - `TIME_NANOS` and `TIMESTAMP_NANOS_TZ` as `TIME_MICROS` and `TIMESTAMP_MICROS_TZ`, dropping the
      100 ns digit as the columns of those types are read;
    - a `UINT64` of 2^63 or more as `DECIMAL(20,0)`, which is exact.

    Once the rows are in Parquet, written there or flushed, DuckLake changes three tags but no value.
    A `UINT8` (a sql_variant's `tinyint`, `variant_envelope.cpp:591-593`) comes back as an `INT16`, and a
    `UINT64` as an `INT64`. A decimal keeps its scale but not its precision, which Parquet's VARIANT does
    not carry: `decimal(9,2)` 3.25 comes back as `DECIMAL(3,2)`, `money` as `DECIMAL(38,4)`. Inlined
    rows keep their tags until flushed. So the oracle lane compares a VARIANT by its value, not by its
    tag. The reader's other tags, and JSON values, round-trip. A type the reader keeps as its stored
  bytes is a BLOB column (owner: no refusals by type).

- **D7 — reloads and breaks compare by key.** A `table_reload` (a new object id under the name, a SWITCH
  IN, a columnstore REBUILD), a `history_break` (another recovery fork: a restore), a lost P (its files
  gone), a key change (D4), and a table's steps into and out of `as_read` (D2) all go the same way. The
  applier compares Q's rows with the lake table's live rows by key: `MERGE` from Q, updating only the
  rows whose values differ (`WHEN MATCHED AND … IS DISTINCT FROM …`, still one UPDATE action), and in
  `mirror` a `DELETE` of the keys Q lacks. A keyless table, or one whose live rows do not hold its new
  key (D4), is matched by its
  values, with `rid_moves`' pairing between the lake's live rows and Q's: a matched row takes Q's
  `_mssql_rid` where it has one, Q's unmatched rows are inserted, and the lake's unmatched ones are
  deleted in `mirror`. An `accumulate` / `retain` table never loses rows here (DQ-49): its unmatched
  live rows are archived (D3).

- **D8 — every table moves from its own applied version.** The registry records each table's
  `applied_version` (by backup set, never by version number: those are renumbered, DQ-48). A step from P
  to Q asks the feed for each table from its own P. So a table skipped as `unrecoverable` catches up at
  the next step its recovery covers, or at the next full, and one applied `as_read` heals there by D7
  (D2). The step's snapshot is still one per source version. This is also what a target without
  multi-table commits needs (§ Later versions).

  So one step can need several Ps: its own, and for each lagging table the version it was last applied
  at (second review of #802). Each is a recovered version as the step's P is, built once per step and
  shared by the tables that move from it (D2):
  - a full or a differential: restore mode of its files (a differential with its full);
  - a log version in Q's base: chain mode, which keeps that P's version of each page its redo writes up
    to Q (090 D12's C3). Whether one redo pass keeps several Ps is chain mode's choice;
  - a log version before a newer full: recovered as its own version, and Q's pages compared with it
    past W(P) by their LSNs, as between two fulls (files-as-base).

  The lagging tables are applied grouped by their P, so a P's recovered pages are held only while its
  tables' calls run, as D2 holds the step's. A P whose files are gone is D7's lost P: the table is
  compared by key.

- **D9 — targets are profiles; DuckLake first.** The applier checks the target catalog's type. In this
  spec: `ducklake`, including one whose metadata lives in SQL Server through mssql-ducklake. Any other
  type is refused by name until its profile exists. A profile fixes:
  - the types (D6);
  - the commit metadata (DuckLake: `ducklake_set_commit_message(…, extra_info := <files-as-base JSON>)`);
  - the table options at creation;
  - the transaction rule (DuckLake: one per step).

- **D10 — modes are per table, plus an optional history log (in v1, owner 2026-12-17).** The modes
  are DQ-49's, with D3's archived rows. New: `keep_history` (a list of tables) also writes every row
  change to an append-only `<table>__history` in the same lake schema:

  | column | meaning |
  |---|---|
  | `_mssql_op` | `insert` / `update_preimage` / `update_postimage` / `delete` (DQ-47's names) |
  | `_mssql_cause` | NULL, or the event behind a change: `truncate` / `switch_out` as the feed marks the rows (§ The change feed), `reload` for a table the step compares by D7 (a `table_reload`, a history break), `drop` for the rows of a table gone at the source (PR 2d part 2) |
  | `_mssql_backup_set`, `_mssql_lsn`, `_mssql_time` | Q's backup set, LastLSN and finish time |
  | the table's columns | the new values for `insert` / `update_postimage`, the old ones for `update_preimage` / `delete` |

  It logs the source's changes as D3 classified them, whatever the mode. So it keeps a purged row
  without judging whether a delete was a purge, and an update logs both rows, so the version it
  replaced is kept too (review of #802). A move and an update whose values are all equal change no
  value and are not logged (D3), so a REBUILD adds nothing; `_mssql_rid` is not a history column. A
  TRUNCATE or a SWITCH OUT logs the live rows it removed, once, with its cause (D3).

  No baseline is written, at the initial load or when `keep_history` is turned on later: every version
  a row had since then is in the table or in its history. "As of" a time T is computed backwards from
  the live rows, as multisets: `(live UNION ALL the update_preimage and delete rows after T) EXCEPT ALL
  (the insert and update_postimage rows after T)`, over the lake columns no DDL since T dropped or
  rewrote. A column a `mirror` table dropped, one a type change rewrote, and one whose older rows SQL
  Server backfilled (DQ-49) hold other values in the live rows than in the history, so an "as of"
  before that DDL leaves them out. A keyless table needs no row identity for it, and it reaches back to
  the step that turned `keep_history` on. Documented views give "as of" and "every row
  ever". The history's schema only grows (DQ-49's `accumulate` rules), and snapshot expiry never
  touches it. Only rows that lived and died inside one step are lost, so a table with `accumulate`,
  `retain` or `keep_history` under a step coarser than every version gets a WARNING at configuration.

- **D11 — the initial load goes through the target's own writer.** For a table at its first version:
  - `CREATE TABLE lake.s.t (…)`, with the profile's types and the proposed layout (D12);
  - then `INSERT INTO lake.s.t SELECT … FROM src.s.t AT (VERSION => n)`. `AT` takes a version number
    or a time (`ResolveVersion`), so the applier first maps Q's backup set to its number through
    `mssql_backup_snapshots`, in the same statement's plan.

  DuckLake writes the Parquet itself, in parallel within the statement. There is no export of our own
  (the old PR 2): measured in task 13, a 7 GB database loads in 1.7 times a plain `COPY` of its
  rows, and the rest, where broken down, is D12's sort, `_mssql_rid` and DuckDB's waiting, not the writer ([measured/T13-initial-load.md](measured/T13-initial-load.md); § Later versions).
  `initial_load` decides how a table not yet in the lake is loaded: at the first point, and later when
  a pattern newly matches it. A table the source created inside the step (`table_created`) is part of
  that version's change and loads in the step's transaction either way. `'atomic'` loads in the step's
  one transaction. `'per_table'`, the default (owner, 2026-12-17), commits each table on its own before
  the step's transaction: the step's backup set has role `loading` in `imports` until every table it
  loads is in, each table's `applied_backup_set` is set by its own commit, and a run after a failure
  resumes by table (D13; review of #802). It is the one exception to one snapshot per version: the
  point is reached over several snapshots, and the registry names the one that completes it.

- **D12 — layout is proposed once, at creation; DuckLake's afterwards** (DQ-10). The partition proposal
  from SQL Server's partition function is mssql-ducklake 022 D5's (PR #56 at `7a1b80a`, carried over
  whole): the finest `epoch_*` / identity transform that keeps every inner partition in one value,
  coarsened below a quarter of the target file size. DuckLake computes the values. Sort: the clustered
  rowstore key when every key column orders in DuckDB as on disk (DQ-25 (a)); since deletes are now by
  key, that order also prunes them. Overrides `partitioning := MAP {…}` / `sorting := MAP {…}` win
  (`bucket` allowed with a warning, DQ-26). Later changes are DuckLake's own ALTERs, and the applier
  writes under whatever spec the table has.

- **D13 — one applier at a time, idempotent, outside the caller's transaction.** The applier runs each
  step on a side `Connection` of the same database instance, in its own transaction, because one CALL
  applies many versions, each as its own snapshot, and a step's statements depend on what the source
  says at that step. A PRAGMA's expansion is fixed before its first statement runs (022 D1 put BEGIN …
  COMMIT inside it for one file). So `mssql_backup_apply` inside an explicit transaction
  is refused by name. Retries:
  - A step whose backup set is in the registry with a completed role (`snapshot`, `base_only`,
    `skipped`) is passed over, so a retry after a commit that succeeded unseen is a no-op. One with role
    `loading` resumes, passing over the tables already at it (D11).
  - Two concurrent appliers conflict at COMMIT, and the loser re-reads the registry. That rests on one
    invariant: every commit of the applier, even a step that changes no table, UPDATEs the registry's
    one `head` row (in `config`: the last applied backup set and a commit counter). DuckLake lets two
    transactions that only insert into one table both commit, but a delete from a table conflicts with
    another's insert into it, and an UPDATE is both (`CheckForConflicts`,
    `DL/storage/ducklake_transaction_state.cpp:228-371` at `08089b16`; review of #802). Task 7
    measured it with rows in Parquet and inlined: two steps that each update `head` conflict, even
    when neither changes a table. The loser's error says `Transaction conflict`.
  - A DuckLake conflict is retried up to `conflict_retries` (default 3), and so is a read of inlined rows whose table a
    flush beside the step has dropped, once the table's layout changed (task 13: "Failed to read inlined data from
    DuckLake"). Measured, a step conflicts
    with:
    - a concurrent `merge_adjacent_files` that rewrote a file the step deletes from;
    - a flush of the inlined data of a table it deletes inlined rows from. The registry's `config`
      is such a table while its `head` row is inlined, since every step updates that row;
    - a partition or comment `ALTER` of a table it inserts into.

    It does not conflict with a compaction of files it only inserts beside, nor with a table rename.
  - Users' writes to imported tables are refused by default (DQ-08). They are detected from DuckLake's
    snapshot log since the last step (`ducklake_snapshots()`' `changes`,
    `DL/functions/ducklake_snapshots.cpp:95-136` at `08089b16`). A foreign write is another author's
    snapshot that does one of these to a registered table:
    - inserts into it or deletes from it (`tables_inserted_into`, `tables_deleted_from`,
      `inlined_insert`, `inlined_delete`), with rows that `ducklake_table_changes` over that snapshot
      lists;
    - drops it (`tables_dropped`);
    - alters its columns from what the applier wrote: names, types or nullability. A user's SET NOT
      NULL would fail the applier's NULLs (DQ-23).

    Task 7 showed why the row check is needed: a flush of inlined data also lists `tables_deleted_from`
    (it writes inlined deletions out to delete files), and `ducklake_table_changes` over it is empty. Every
    `ALTER`, a partition, sort or comment change included, is `tables_altered`, so the columns are
    compared with the registry. Allowed, because they change no row:
    - a partition, sort or comment change;
    - a rename (DQ-27, logged as `tables_created`);
    - an option change, which makes no snapshot;
    - a compaction (`merge_adjacent`, `rewrite_delete`, `flushed_inlined`).

    (DQ-08; review of #802.) `foreign_writes := 'ignore'` accepts and records the rest.

## The change feed (reader side)

Built today, kept: `mssql_backup_snapshots`, `mssql_backup_refresh`, `mssql_backup_schema_changes`,
`mssql_backup_table_changes` / `_insertions` / `_deletions`, `AT (VERSION / TIMESTAMP)`. Added here:

- **`mssql_backup_snapshots` gains `first_lsn`, `last_lsn`, `database_backup_lsn`,
  `differential_base_lsn` and `family_guid`**, which the registry records per version (today they are
  only in `mssql_backup_info`).
- **`recovery :=` on `mssql_backup_table_changes` / `_insertions` / `_deletions`** (D2): both states
  recovered. Under it, a table one recovery could not cover is an error naming the table and the reason.
  The applier learns of it from `changed_tables` first.
- **`mssql_backup_changed_tables(name | path, start_version, end_version [, recovery])`**: one row per
  table that may have changed between the two states: a superset, never missing one.

  | column | meaning |
  |---|---|
  | `object_id`, `schema_name`, `name`, `type` | the table |
  | `row_changes` | BOOLEAN: its rows may have changed. Some page of it was written past W(P), or a LOB page under it (DQ-47's off-row rule); under `recovery`, also when a unit of it has records in either state's tail, since P's own recovery rewrites pages too (PR 1a) |
  | `schema_events` | LIST: its `schema_changes` events |
  | `est_pages` | the pages to compare; NULL, with the reason, when an IAM chain cannot be read |
  | `status`, `reason` | the recovery's verdict on either side (D2) |

  The changed pages come from what the feed already knows: the differential's own pages, the pages
  090's redo wrote, or the page LSNs of a full against a full. So the applier calls `table_changes` only
  for these tables, not for every table of a 10,000-table database. A table with neither row changes nor
  events is not listed.
- **`mssql_backup_indexes(name | path [, schema, table])`** and `bk.indexes()`: `sys.indexes` with
  `sys.index_columns`, for D4's key pick:
  - the index: `index_id`, `index_name`, `type` (heap / clustered / nonclustered / xml / spatial /
    clustered columnstore / nonclustered columnstore);
  - its flags: `is_unique`, `is_primary_key`, `is_unique_constraint`, `has_filter`, `is_disabled`,
    `is_hypothetical`;
  - `key_columns` (column id, name, descending), `included_columns` (column id, name);
  - D4's pick: `is_row_key`, and `row_key_reason` for a unique index that cannot be the key. The reader
    picks the key, so the applier and `table_key_changed` share one rule (PR 1b, `PickRowKey`).

  Read from `sysidxstats` and `sysiscols` with the bits `sys.indexes` and `sys.index_columns` read
  (their definitions). Not with the catalog model, which every scan builds, but when asked for
  (`ReadIndexCatalog`, PR 1b): the model reads `sysiscols` only for a partitioning column
  (`backup_catalog_model.cpp`). The attached catalog shows the same through `bk.indexes()`, as
  `bk.snapshots()` does (owner: the catalog is the primary interface).
- **`schema_changes` events `table_key_changed`**: the table's key is on other columns in Q, or one of its
  columns changed type: the key `keys :=` gives (`MAP {object_id: [column ids]}`, the applier's) kept while a
  usable candidate of Q is on exactly its columns (D4's kept key, review of #816), else each state's pick; with the old and new key
  columns (PR 1b: `key_columns` / `old_key_columns`, each `column_id`, `name`, `duckdb_name`, compared as sets
  of column ids, so a renamed key column or a key re-created on the same columns is none; `changed_tables`
  takes `keys :=` too and lists it among a table's events).
- **`rid_moves := true`** on `table_changes`: the changed rows are paired by their values first, then
  the rest by `_mssql_rid`. So a row that moved (a heap row a REBUILD or a shrink moved, even onto a page
  another row left in the same step; a CCI tuple the tuple mover renumbered) is one move, not an update
  of the row that held its new rid before (review of #802). This is new: `LoneRows` pairs by rid alone
  (`PairPartition`). A partitioning of the changed rows, lone or paired by rid, by a digest of their
  values (`mssql_backup_change_hash`'s), spilled as `LoneRows`' is, pairs a digest's old and new rows in
  rid order. A multiset tie (identical rows) pairs any old row with any new one, which is the same lake
  state. An update whose new values equal a row deleted in the same step (A (x) deleted while B goes
  from y to x) pairs as a move A → B and leaves B's old version, y, as the delete: the same lake state
  in `mirror`, but in `accumulate` / `retain` the archive and `__history` name y, which the source never
  deleted, instead of x. "As of" stays right as multisets (D3's limit; second review of #802). A pair at
  two rids is reported as an `update_preimage` / `update_postimage` with equal values. Every row gets a
  column `_mssql_old_rid` (NULL unless the row is the postimage of a move), which the applier matches on
  (D3). Default false: no pairing by value. The rest of PR 1c changes every listing, `rid_moves` given or not
  (second review of #823; CHANGELOG, `### Changed`): the two columns below; a rowset a TRUNCATE emptied or a SWITCH
  OUT took read whole, its rows deleted with a cause and a truncated one's inserted, where they paired by key before
  (`moves.sql`'s `t_trunc_ck`, `t_nu`); rows compared by value where the two states lay records out in more than one
  form; the TRUNCATEs read from the logs between the states. PR 1c: `_mssql_old_rid` and `_mssql_cause` are columns of
  every listing, after `_mssql_rid`, `rid_moves` given or not (one schema whatever the options), so a
  `SELECT * EXCLUDE (change_type)` against a scan excludes them too; the value digest is
  the compared columns in column id order, each its id, bytes and length, an off-row value assembled into it,
  so one value is one digest in row or off row and in any record form (measured on `moves.sql`: a heap
  REBUILD, a shrink, a PAGE heap rebuilt, a heap rebuilt into ROW form, values off row and in row, a SPLIT's
  rows -- every one a move). The digest is of the stored bytes, so it holds across record forms, not across a type:
  a column widened (int to bigint, every record rewritten) and the heap rebuilt in one step pairs nothing by value,
  each row a delete and an insert (second review of #823: `moves.sql`'s `h_type`; digesting each value in the newer
  state's type would decode every changed row's values twice).
  Review of #823 (owner, 2026-12-19: the memory bounded by DuckDB's own spilling structures, nothing of a
  table held whole). The pairing by value is two passes:
  1. the changed rows go to DuckDB's radix partitions (spilled) by their (digest, rid), so a value's rows
     spread as rids do however many share it; a partition is taken whole (bounded by the partitions' count, as
     the pairing by rid is), and a row both states hold at one rid with one value dropped as none;
  2. the rest go to two DuckDB `Sort`s, one per state, by (digest, rid) -- external past the operator budget,
     their runs in the buffer manager's blocks, evicted to `temp_directory` -- and are read back side by side a
     chunk at a time: within a value the k-th older row pairs with the k-th newer, the same pairs as before,
     the rest paired by rid.

  Measured on `moves.sql`'s `h_dups` (12,000 rows of three values rebuilt: 11,990 moves) under
  `operator_memory_limit = '1MB'` with `debug_force_external`. Where `_mssql_rid` is a unique clustered key
  both states form alike, equal values are one rid and the value pairing is skipped: the listing is then the
  one without `rid_moves`, a row whose record bytes differ with its values the same included (an update of
  equal values there, as without it). The collector's own
  bookkeeping no longer holds an entry a page: its work list is read off the partitions' page lists as units
  claim it, and the page owners are kept by extent (two bytes or so a page, where the work list and the owners
  were some 60). What still grows with the table: the scan's page lists (8 bytes a page and state, the
  attached backup's model), and the temp space of the rows that moved -- a REBUILD of a whole heap moves every
  row, about a hundred bytes each spilled.
- **`_mssql_cause`** on `table_changes`' rows: `truncate` or `switch_out` on a removed row whose
  rowset a TRUNCATE emptied or a SWITCH OUT took, by the rowset rule `schema_changes` reports
  `table_truncated` and `partition_switched_out` by; else NULL. The collector knows each page's rowset.
  Such a rowset is read whole on both sides, not page by page: every row P had in it is removed, every
  row Q has in a truncated one added, and none of them paired, though a reload in the step may reuse the
  freed page ids (third review of #802). The applier takes those events' rows by it (D3), never by
  evaluating the partition function in the lake, and never by partition number, which a SPLIT or MERGE in
  the step renumbers (second review of #802). Only these two values: `__history`'s `reload` is the
  applier's (D10). Measured in PR 1c (`moves.sql`, 2025):
  - a SWITCH OUT trades the target's empty rowset into the partition it empties, which `schema_changes`
    read as a partition switched in -- a `table_reload` of the whole table, so the cause could never apply.
    A rowset switched in is a reload only when it may have held rows in its other table (PR 1c): its row
    count, or any page of its units (sysrowsets' count is written lazily, so a copy can count 0 of a
    rowset that holds rows); rows put in the empty one since are on pages written since, which the row
    changes see;
  - a small table TRUNCATEd and loaded again whose reload takes back the page it started on keeps its
    unit's first page, its rowset and its row count; its first IAM page moves, but a shrink moves that too.
    Nothing in the catalog tells it from rows deleted and inserted in place, so it is no `table_truncated`
    and its rows pair by place: D3's limit (a row deleted and replaced inside one step reads as an update),
    not a wrong mirror. Measured with the reload first in the step; after a shrink the reload went
    elsewhere and the truncation was seen. Whether it happens is the server's allocation, so a reload may take
    the page: the committed 2025 fixture's did (the SQL test pins it), and in an earlier lane run of the script
    the reload took it on 2017 and 2019 and not on 2022 and 2025.
  - Review of #823 (owner, 2026-12-19: through the log, now): where the history holds the log between the two
    states, the TRUNCATEs are read from it. Measured with fn_dblog on 2017, 2019, 2022 and 2025: a TRUNCATE
    logs in one transaction a `LOP_HOBT_DDL` ALTER_HOBT naming each rowset it empties (a 36-byte fixed part:
    u32 @24 the object part, u16 @28 the index part, u16 @30 the partition part, u32 @32 the action, 2) and a
    `SET_BITS` in an IAM context clearing the extents it frees of the rowset's units, and modifies the rowset's
    rows of sys.sysrowsets and sys.sysallocunits -- `TRUNCATE ... WITH (PARTITIONS)` too, and one inside an
    explicit transaction (named `user_transaction`, not `TRUNCATE TABLE`: the name decides nothing). An
    `ALTER COLUMN` logs the HOBT_DDL alone, a `DELETE` that frees extents the SET_BITS alone; a REBUILD, a DROP
    TABLE and a partition MERGE log both, but delete the rowset's rows of sys.sysrowsets and sys.sysallocunits
    in that transaction (measured on `moves.sql`'s log), which a TRUNCATE never does. So: a committed
    transaction with both kinds for a rowset's unit and no such deletion is its TRUNCATE (`backup_log_truncates`:
    `TruncateScanner` streams each backup's records once -- a log backup's whole log, a data backup's tail --
    holding only the transactions open at once, its result kept beside the backup's entry in the opened-file
    cache; `LoggedTruncates::Merge` puts a transaction's parts together across two log backups). The backups
    read are the history's of the newer state's database and recovery fork whose LSNs reach past the older
    state's LastLSN and begin before the newer state's (its log backups, the later data backups' tails), or
    `diff :=`'s tail; a commit counts in [older LastLSN, newer LastLSN) (a LastLSN is the record after its
    state's), and only a transaction some backup read holds the BEGIN of (a part alone may lack the deletion
    that makes it a REBUILD). Such a rowset is `table_truncated` and read whole whatever its units say; one gone
    since (merged into another, `moves.sql`'s `p_part`) is read whole too, with no event (no newer partition is
    it) -- but one switched out keeps `switch_out` (a sliding window truncates its staging table after the
    SWITCH: the same rowset and units). Without the log between them (two data backups) the limit above stands;
    a TRUNCATE in one transaction with a REBUILD or a DROP is left to the units, one rolled back to a savepoint
    (its extents set again in compensation records) is none, and one transaction that runs an ALTER COLUMN and
    a DELETE freeing the same rowset's extents reads as a TRUNCATE -- the rowset read whole, the feed exact.
  - Second review of #823 (owner, 2026-12-19, B: read always, made cheaper):
    - A transaction begun before a backup's end with nothing of a TRUNCATE yet (an ETL transaction open across a
      log backup, or across the older state's own backup) was refused for want of its BEGIN. A backup's scan now
      keeps every transaction it began that is open at its LastLSN, and in the history form the older state's own
      backup is read too (its tail holds the BEGIN of a transaction open at its end; commits still count in [older
      LastLSN, newer LastLSN)); `diff :=` reads the differential's tail alone. A transaction put together from
      several backups counts only where their records reach from its BEGIN to its end with no gap (a full's tail and
      a later differential's leave one: a rollback or a REBUILD's deletion there is not read), and a backup that holds
      it whole and finds it no TRUNCATE has the last word (an overlapping tail's part cannot make it one).
    - Every listing between two states (`schema_changes`, `changed_tables`, `table_changes`) reads the logs between
      them: one pass over their bytes, local or remote, once per backup while its entry is cached. A log that cannot
      be read (one not whole) is kept in the cache with why, so it is not opened and read again by every listing; a
      TDE database's log is read under its DEK (spec 101 part 5), and with no secret for it the listing is refused
      by name and nothing is kept; a file the storage does not deliver (an I/O or HTTP error) fails the listing, as
      a read of the states' files does -- an error, a transient one too, is never taken for a log with no TRUNCATE
      (owner, review of #823: with a WARNING the feed would list a TRUNCATE the units cannot tell, its reload having
      taken back the page it freed, as updates in place); the logs are opened under the states' strict_layout, so an
      attached backup's entries serve them; `table_changes` reads them at init, so a DESCRIBE reads none.
    - A savepoint: a unit is given back when its last word in the transaction is a compensation record setting its
      extents again, so `SAVE TRAN s; TRUNCATE t; ROLLBACK TRAN s; TRUNCATE t; COMMIT` is a TRUNCATE; across two logs
      the latest log's word counts (they are merged in LastLSN order). A compensation record clearing an extent's bit
      (an allocation rolled back) frees nothing. By unit, not by extent: a TRUNCATE followed in its transaction by a
      DELETE freeing an extent of the same unit that a savepoint then rolls back reads as none, and a TRUNCATE rolled
      back leaves its rowset's alteration, so a later DELETE freeing extents of that rowset reads as one (the rowset
      read whole, the feed exact) -- matching each regained extent to its free would need an entry an extent.
    - A REBUILD in the TRUNCATE's transaction: the deletions name the rowset they drop (sysrowsets' rowsetid at 4,
      sysallocunits' ownerid at 13 and auid at 4 in the deleted row, measured on `moves.sql`'s log), so only that
      rowset and its units are none and the transaction's other rowsets still are TRUNCATEs; a deletion whose row is
      not read leaves the whole transaction to the units, as before. What the log keeps is a candidate: a REBUILD
      frees extents of the units it builds too (measured: units of the newer state's catalog, or of neither), but its
      rowsets are new ones, and a rowset is asked of the log only when both states have it or it is gone since.
    - A TRUNCATE past 128 extents gives the rowset new units and frees the old ones by a deferred drop in
      transactions of its own -- its own transaction holds the HOBT_DDLs and no IAM SET_BITS (measured on `moves.sql`'s
      log, 2025) --: the units say it (Truncated: replaced), the log does not. `moves.sql`'s `t_big` (150 extents,
      TRUNCATEd and loaded again) pins it in both forms on every version.
- **Clustered columnstore row changes** (088 D7, the evidence measured on E11). Between two states the
  changed rows are:
  - the rows of rowgroups that appeared, disappeared or became TOMBSTONE;
  - the delete-bitmap entries added or dropped;
  - the delta stores' changes, read as rowstore changes.

  Rows that only moved are paired: a tuple-mover compression, a REORGANIZE merge. They pair by a usable
  unique B-tree key when the table has one (no change then), else by `rid_moves`' value pairing (a move
  when `rid_moves` is on, else a delete and an insert). A REBUILD stays a `table_reload` (088 acceptance 8). The
  B-tree row locator (`column_id` 65535, 088 A4) is not used as an identity until its meaning is
  measured.
  PR 1d's design (owner, 2026-12-20: built on DuckDB's memory and threads from the start, every structure that grows
  with the rows one DuckDB spills):
  - **The sides.** A CCI partition gives the collector its delta stores (OPEN and CLOSED rowgroups) as rowstore
    rowsets (`BuildDeltaCursor`, keyed by the hidden column), compared page by page past the watermark as any rowstore
    (Compare, OldOnly, InsertAll, DeleteAll, and 1c's whole-rowset reads by cause); its COMPRESSED rowgroups by id;
    and its delete bitmap (ownertype 2, keyed by (rowgroup, tuple)).
  - **Compressed rows** (D7: a rowgroup's rows never change). By rowset and rowgroup id: a rowgroup COMPRESSED in both
    states changes by its bitmap entries -- one only the newer state has deletes the older tuple, one only the older
    has makes the newer tuple live again --; one COMPRESSED in the older state only (gone, or TOMBSTONE) has its live
    tuples deleted; one in the newer only its live tuples inserted. Both states' bitmaps are read whole, their pages as
    units, and their entries go through DuckDB's `Sort` by (rowset, rowgroup, tuple, side), external past the operator
    budget; one pass over the sorted runs gives each rowgroup its tuples, kept in a buffer-managed collection (no
    entry held per tuple in memory). A seek into the bitmap's B-tree, so only the pages of the rowgroups in question
    are read, is later work.
  - **Their values** come from `RowgroupReader`, a rowgroup a unit claimed by DuckDB's threads and read a vector at a
    time, its needed tuples sliced out: once for the pairing's digests, once more for the output. A rowgroup inserted
    whole with nothing to pair is not listed tuple by tuple: the output streams it.
  - **Pairing.** A CCI's rows are digested by their values as DuckDB holds them, the older state's cast to the newer
    state's types first -- a delta-store row and the compressed tuple the tuple mover made of it are one digest,
    whatever their stored forms (and a widened column's values too). With a usable unique B-tree key (D4) the rows pair
    by the key's values first, always: equal values are no change (the tuple mover, a REORGANIZE merge), others an
    update. Without one, `rid_moves` pairs them by their values (moves), else they are deletes and inserts. The
    pairing is 1c's: radix partitions and `Sort`s, spilled.
  - `_mssql_rid` / `_mssql_page` are the scan's (088 D3: `02` for a compressed tuple, `03` for a delta-store row); under
    `recovery := true` both states' rowgroups, bitmaps and delta stores are their recovered ones (090 PR 4).
  - As built (2026-12-20), measured on the committed fixtures: `columnstore_more`'s `cs_pk` (a nonclustered primary key
    beside the CCI: compressed rows deleted and updated, 300 rows trickled, a REORGANIZE) lists 63 deletes, 300 inserts
    and 50 updates -- the tuple mover's rows no change --, and each CCI's changes are its heap twin's by their values
    (`cs_addcol`'s columns added after compression too; the heap pairs two trickled rows by place with rows deleted
    from their slots, D3's limit, where the CCI gives a delete and an insert); `chain`'s keyless `cci` (c07: rows into
    its delta store, deletes, the tuple mover) passes the feed check over every pair of versions, recovered, and under
    `rid_moves` pairs its 2,994 moved rows as moves; `columnstore_rebuild`'s TRUNCATE gives its 1,000 compressed rows
    with `truncate` and its reload from the delta store, a REORGANIZE's rows a delete and an insert each (moves under
    `rid_moves`), a partition switched out to a table dropped plain deletes. The oracle lane checks `cci` on every
    version (compare_feed.py) and each CCI of `columnstore_more` and `moves` against its twin.
  - Review of 1d (a fresh agent's, 2026-12-20), folded in:
    - A job's digested tuples go to the unpaired rows' partitions a chunk at a time (a rowgroup is up to a million
      rows), its reader's memory held as the scan's (its open, then each chunk); the shared primary dictionaries
      (`PrimaryDictionaries`) serve its readers and the output's.
    - A column added in the step is in the digest, NULL in the older rows: an update of it is a change by the key (it
      was lost); a moved row whose added column holds a default other than NULL reads as an update to the same values.
    - Two rowgroups of one id in both states whose rows or segments' blobs differ are not one rowgroup: each read whole
      (a TRUNCATE neither the units nor the log told, its reload compressed, would have listed nothing).
    - The bitmaps' pages are read as the collector reads a state's (under recovery a rowless page holds none), a
      columnstore's LOB unit is no value tree's (ChangedOffRowPages takes its delta stores' units only), and what a
      rowgroup's reader could not read is said once (D5).
    - `moves.sql` gained three columnstores beside heap twins: `k_add` (keyed: a column added and set on every tenth
      row, every 97th row's v negated -- 547 updates by the key, the twin's), `k_trunc` (TRUNCATEd and compressed again:
      3,000 deletes for it and 3,000 inserts, both forms), `n_merge` (keyless: a REORGANIZE merging four rowgroups after
      two of three rows were deleted -- under `rid_moves` 1,333 moves and the twin's 2,667 deletes).
    - Measured there: a columnstore's ADD COLUMN logs its rowset's HOBT_DDLs, then allocates and frees its LOB unit's
      extents in the same transaction -- read as a TRUNCATE by 1c's rule. A unit allocated to before it frees anything
      is no TRUNCATE's (a TRUNCATE frees first, its reload after); an INSERT then a TRUNCATE of one table in one
      transaction is left to the units.
    - The mapping index a clustered columnstore keeps beside B-tree indexes (ownertype 5) holds none of the rows the scan
      reads: restore mode no longer guards it (its records in the tail made `k_add` unrecoverable), and a table's base
      units (`BaseUnitsOf`, D11's and restore mode's coverage) leave it out -- but count every unit of a columnstore
      its catalog does not describe, which restore mode guards whole.
    - A second fresh review: a unit's first word over every part of a transaction decides, not each part's alone (a
      TRUNCATE rolled back to a savepoint at one log's end, reloaded and truncated again in the next, was missed); every
      free is kept beside the allocated-first units, and Merge takes the earliest part's word. The scanner holds each
      unit's state for a lookup a record -- a bulk load allocates extents by the million, of thousands of
      partitions' units.
  - #826 (owner, 2026-12-21: with spec 090 C3's speed-ups, the candidates rule 089's): the logs between the states are
    read for their TRUNCATEs only when a rowset could hide one -- `AsksLoggedTruncates` over the rowsets
    `ComparePartitions` asks `LoggedTruncates::Emptied` of: one gone in the step, or one kept that `Truncated` does not
    decide whose unit keeps its first page while that page was laid out again in the step and its first IAM page is
    another or was laid out again too (a TRUNCATE frees the IAM chain, measured: with nothing reloaded its first IAM
    page goes; a reload allocates anew). Only under recovery with both catalogs exact (`StorageRowsExact`): with the
    copies compared as they are, a TRUNCATE in the newer backup's own tail after its data pass copied the page it took
    back leaves that copy below W (review of the PR), so the logs are always read there, and with a catalog not exact a
    unit's row may be the copy's. Laid out again: by a FORMAT_PAGE of the step's records (spec 090 C3's `WrittenPages`,
    which now keeps the pages a FORMAT_PAGE laid out, an IAM page's too) when they were read; else by the newer recovered
    state's copy of the page, its LSN at or past the older state's W or Pending (a page laid out after its copy is) --
    serial page reads, at most 256 a call before the logs are read instead (a remote backup of thousands of tables). One
    result changes: a transaction `backup_log_truncates` reads as a TRUNCATE though it is none (an ALTER COLUMN beside a
    DELETE) is so read only where it laid a first page out again. A first page written in place (a row updated on it,
    inserted into it) does not ask: on `chain`, `changed_tables` of a step reads the logs only for a REBUILD (`h_rebuild`) or a
    load laid out under an open transaction (`h_load`), and `table_changes` of `k`, `t0_upd` or `h` between versions 2
    and 3 reads none; `moves`' `t_trunc` (its reload took the page back) still reads them, its rows with their cause.
    Review of #853 (oluies, three Lows): an indexed view's rows, which CompareCatalogs asks nothing of, no longer walked
    (a rebuilt one read every log and spent the page budget); a Pending page of the newer recovered state -- laid out
    after its copy, on a log version anywhere on its path since the base -- is told by the LSN of its last FORMAT_PAGE
    (`RecoveredPages::laid_out_at`) against W, not taken as laid out in the step (on `chain`, schema_changes over its 20
    steps reads the logs for 4, not 7: no longer for `cci_bm`, made after the full, nor `sys.plan_persist_plan`); and
    the texts say a TDE log with no key refuses the call only when the logs are read.
    Test `mssql_backup_truncate_candidates.test` (both ways of telling a page laid out again, and without recovery);
    compare_feed.py over the committed chain, chain_fulls, bulk_logged, moves, chain_shapes and chain_damaged: 321 pairs,
    no failure.
  - Second review of #823, point 1, for C3: with a log version as the older state, a transaction open across two or more
    log backups before it has its BEGIN in none read; the merge must reach back a log backup at a time until it finds
    the BEGIN or a data backup's tail. Today the older state is a full or a differential, whose tail holds it.
- **By-value comparison where layouts differ** (files-as-base, 085's fixes). E25 §2 measured a REBUILD
  after an `ALTER COLUMN` listing every row. Whether 086 PR 2's by-value form (`ValueForm`) now covers it
  is checked first, and the comparison is fixed if not. PR 1c: it did not (`moves.sql`'s `c_alter`, a
  size-of-data `ALTER COLUMN` then a REBUILD, and `c_rowcomp`, rebuilt into ROW form: every row an
  update with equal values); rows are now compared by value whenever the two states' rowsets lay records
  out in more than one form (compression, or any physical column's place). Review of #823 (nit 4, rejected):
  comparing only the columns both states share would spare a metadata-only ADD COLUMN the comparison by value,
  but a REBUILD in the same step rewrites every record with the added column in its column count and null
  bitmap, the shared columns' places unchanged -- by bytes every rebuilt row would be an update of equal values,
  the case this fixed.

## The applier (surface)

```sql
ATTACH 's3://bak/sales/*' AS src (TYPE mssql_backup, history true, recovery true);
ATTACH 'ducklake:sales.ducklake' AS lake (DATA_PATH 's3://lake/sales/');

-- one step per new source version, each one lake snapshot; returns a row per applied version
CALL mssql_backup_apply('src', 'lake',
    tables       := ['dbo.*', 'sales.*'],                 -- fixed at the first call (registry)
    modes        := MAP {'dbo.events': 'accumulate'},
    retain       := MAP {'dbo.audit': {'column': 'created_at', 'older_than': INTERVAL 1 YEAR}},
    keep_history := ['dbo.orders'],
    step         := 'each',                               -- 'each' | 'latest' | INTERVAL '1 hour'
    unrecoverable := 'skip');                             -- 'skip' | 'as_read' | 'strict'

SELECT * FROM mssql_backup_apply_plan('src', 'lake');    -- the statements the next steps would run
SELECT * FROM mssql_backup_import_status('lake');        -- per table: applied version, mode, oldest file still needed
SELECT * FROM mssql_backup_lake_snapshot('lake', TIMESTAMP '2026-12-17 10:00');  -- the snapshot for AT (VERSION => …)
```

`mssql_backup_apply(source, target [, …])` options:

| option | default | meaning |
|---|---|---|
| `tables`, `schemas` | all user tables (`NOT is_ms_shipped`) | patterns, fixed at the first call; a table added later starts with an initial load at the next step |
| `modes`, `retain`, `keep_history` | `mirror`, none, none | D10; stored in the registry; changed later by passing them again (`accumulate` → `mirror` deletes the archived rows, D3) |
| `step` | `'each'` | the cadence (§ The operating model; step 1 below), with D10's WARNING |
| `until` | the newest | the last version to apply (a backup set, or a time: the last file finished by then, since the lake steps by files) |
| `refresh` | true | `mssql_backup_refresh(source)` first |
| `unrecoverable` | `'skip'` | owner 2026-11-28; D2, D8 |
| `initial_load` | `'per_table'` | D11 |
| `partitioning`, `sorting` | proposed | D12 |
| `conflict_retries`, `foreign_writes` | 3, `'refuse'` | D13 |
| `dry_run` | false | returns the plan, applies nothing |

It returns one row per applied version, with these columns:
- the version, its backup set, its kind;
- `snapshot_id`;
- tables changed, rows inserted / updated / deleted, tables skipped with their reasons;
- the duration.

A step:
1. picks Q by `step` from the versions after the registry's last applied one. P and Q must lie on one
   chain and fork, else D7. A hole in the log chain waits at the last continuous point, with a WARNING
   naming it; a later differential or full closes it (files-as-base § The chain's cases);
2. reads `changed_tables(P, Q)`, with each table's own P (D8);
3. under `per_table`, loads the tables not yet in the lake, but those the source created in the step,
   each in a commit of its own (D11);
4. in the step's transaction: turns `schema_changes` into DDL (D5), with `CREATE TABLE` and the rows of
   a table the source created (D11), and under `atomic` step 3's loads;
5. runs D3's two statements per changed table, by mode, and appends to `__history` (D10);
6. writes the registry (its `head` row, D13) and the commit message;
7. commits; on a conflict it retries (D13).

**The registry, `lake.__mssql_backup`** (the importer's own state; no `__mssql_sys` mirrors):

| table | content |
|---|---|
| `imports` | one row per source file seen: kind, `is_copy_only`; backup set, family and fork GUIDs; first / last / checkpoint / database-backup LSNs; differential base; start and finish times; files; base (full, differential); transactions undone; role (`snapshot` / `base_only` / `waiting` / `skipped` / `loading`). No `snapshot_id` (PR 2a): DuckLake numbers a snapshot at its commit, after the step's statements ran; the commit is found by its author and its extra_info, which starts with the backup set |
| `tables` | per source table: object id, source and lake names, mode and its parameters, `keep_history`, the key (D4), `applied_backup_set`, status (`live` / `dropped` / `inactive` / `loading`), whether its lake state is `as_read` (D2), the layout proposed and why |
| `columns` | per column: SQL Server type text, length, collation, code page, nullability, default, computed text, identity seed and increment |
| `views` | the views' T-SQL definitions per version (a lake cannot run them) |
| `config` | the `head` row (D13), the registry's layout version, the `tables` patterns, the defaults |

The commit's `extra_info` carries files-as-base's JSON (the file's kind, GUIDs, LSNs, times, files,
base, transactions undone).

## Maintenance (PR 3)

**Snapshots are the lake administrator's** (owner, 2026-12-24). A lake `mssql_backup_apply` fills is
maintained as any other DuckLake: `ducklake_expire_snapshots`, `ducklake_cleanup_old_files`, compaction,
`CHECKPOINT`. The importer has no pruning policy: the draft's `retention := {…}`, `mssql_backup_expire` and
the run after a new full are dropped, and DQ-30, DQ-31 and DQ-32 with them (DQ-33, no compaction by the
importer, stands). The applier lives with an expiry already (D13, `ducklake_apply.test`).

What DuckLake cannot know is which **backup files** the importer is done with. One function, after
`ducklake_cleanup_old_files`:

```sql
CALL mssql_backup_cleanup_old_files('lake', older_than := now() - INTERVAL 30 DAY, dry_run := true);
```

- `dry_run := true` lists the files; without it they are deleted, through DuckDB's file system, and listed.
- `older_than` (the backup's finish) or `cleanup_all := true`: exactly one, or the call is refused. There is no
  default age.
- **A file is needed** when it belongs to the last non-copy-only full the lake has passed, or to a version after
  it. "Passed" is by the version the lake holds, not the newest full in the folder: a lake behind keeps what it
  has yet to apply. A table that lags (D8) holds a version of its own, and the full before that one counts for it.
  A log backup whose range reaches past that full's FirstLSN is needed whenever it finished.
- A file of several backup sets goes only when none of them is needed; a striped backup's files go together.
- Only files the registry names (`imports`) are ever listed: a file the lake has not seen is never touched.
- The registry knows its own lake. Whether another lake, or a RESTORE of the database, needs a file is the
  caller's to know; the documentation says so.

Checked on `chain_fulls` (2026-12-24): applied up to its second full, taken while a transaction was open, then
the files before that full removed: the remaining versions applied as ordinary steps, and the 6 tables equal
those of a lake applied with every file.

`mssql_backup_import_status` names, per table, the oldest file still needed by the same rule.

**As built (PR 3, 2026-12-24)**, `backup_apply_cleanup`:

- An import is one parent's (PR 5). `parent_schema` names whose files are listed; a file goes only when **every**
  import of the lake is done with it. One whose registry is not whole refuses the call.
- The files the version held is read from are needed too: a version may be read over a full before the last passed.
- Every file is needed while no version is applied, or when a version held is not in `imports`.
- A needed differential's base is needed, whatever full came between: a RESTORE of an older full makes it the base
  again. LSNs are compared within one recovery fork only.
- Where the import has passed copy-only fulls alone (an availability group's secondary makes no others), the last of
  them counts. After one plain full, everything from it on stays until the next plain full.
- After a RESTORE, a version held of another recovery fork than the last full passed: that full may not be the next
  differential's base, so every file stays until a full of the new fork has been passed.
- A partial backup whose files others supply is no full passed (spec 101 E12): the read-only files it leaves out are in a
  backup before it, which the partial ones to come read too. `imports.part_files` names the backups that supply a version's, and a needed
  version's are needed. A filegroup backup that only supplies files is no version, so it is in no `imports` row and is
  never listed. Where no other full but copy-only ones was passed, every file stays: the partial one is the base of the
  partial differentials to come.
- A backup that is no version by itself but is in a version's path (`full_files`, `diff_files`, `log_files`: file backups
  of different times brought to one point by the logs, spec 101 E15) has no `imports` row either. Its file goes when no
  needed version lists it (2026-12-27; until then it was kept for good, with a WARNING that it had been written over).
  What the file holds must fit: one backup set, of the import's database and the version's recovery fork, no later than
  the first version that lists the file, a log backup in `log_files` and before that version's own. Anything else is
  taken for a backup written over it, and kept. `part_files` count as a version's path here. Nothing in the registry
  identifies such a set, so another import that needs a file of the same name by another path keeps it, with nothing
  said. One import that names a file by two paths is not looked for: it matters only where the version held is read over
  a base older than the last full passed.
- A file that cannot be deleted holds back no other; it is named in a WARNING, and the call fails when none could be.
- An object store's files go in one request, and one by one when that fails, by `RemoveFile`: httpfs's `FileExists`
  answers false for any failure, so `TryRemoveFile` would call a file deleted that could not be reached. An object that
  cannot be opened is kept with a WARNING, for the same reason.
- The registry's paths are names, never patterns: one with `?`, `*` or `[` whose file is gone stands for no other.
- Refused inside the caller's transaction, `dry_run` aside: a ROLLBACK brings no file back.
- All files are read before the first goes: a backup written over one in between is deleted with it (documented).
- **Not known**: a differential over an older full, made after a RESTORE of it and not applied yet, when a later full
  is applied already. The documentation says to apply first, then clean up. Nor is a RESTORE of which no later backup
  could be applied.
- The registry chooses the candidates, the file decides: its sets are read again before it goes. One written over,
  appended to, holding another database's backup, or that does not read is kept, with a WARNING. The other files of a
  striped backup stay with it.
- `older_than` is a TIMESTAMPTZ, as DuckLake's; it is compared with the server's clock in the session's time zone.
- `imports` still names a deleted file. Remote files are looked for by one listing per folder.
- The registry's layout is 6: `imports.expired` is gone. A lake of layout 5 is refused, as of any earlier one: apply into
  another lake. (7 since spec 101 E12: `imports.part_files`.) `mssql_backup_import_status` leaves `oldest_file_needed` NULL for a later layout.

**Operations missing, after PR 3** (in this order; each its own PR):
1. put a table another writer changed back to what the backup has: built, `repair` below;
2. change the list of tables after the first call (`tables`, `schemas` are fixed there);
3. remove what the source no longer has: a table gone at the source, archived rows of `accumulate` / `retain`,
   an old part of a `__history` (today each is a foreign write, or a table the applier misses);
4. compare the lake with the backup: the tables that differ, and by how many rows: `mssql_backup_compare`, below.

## `repair`: a table put back to what the backup has (owner, 2026-12-25)

**Why.**

A step moves only what changed between two versions, so it relies on a table being exactly at the version it holds. When
another writer changed a table, `mssql_backup_apply` stops (D13), for every table. `foreign_writes := 'ignore'` goes on
and leaves the difference: a row deleted by hand is missing until the source changes it. Until this, only a new lake put
it right.

**Surface.**

```sql
FROM mssql_backup_apply('bk', 'lake', repair := ['dbo.orders']);
FROM mssql_backup_apply('bk', 'lake', repair := 'sales.*');   -- names or patterns, as in keep_history; '*': all
```

A mode of the call, as `schema_only` is: it applies no version. It returns one row: the counts of rows added, updated and
deleted, and a new column `tables_repaired`, a list of (table, rows added, updated, deleted). `dry_run := true` gives the
statements, as it does today. A call with nothing to repair commits nothing and returns no row (one with no
snapshot when a pattern passed over tables, `tables_skipped`); a table written and put
back by its writer is committed with counts of zero, or the next step would refuse that write.

Refused beside every option but `refresh`, `conflict_retries`, `foreign_writes`, `parent_schema` and `dry_run`: a repair
changes no choice made before, and applies no version for them to take effect at.

**Decisions.**

- **R1 -- at the version the table holds.** The head's, or a lagging table's own (D8); the next step goes on from there.
  The version must be in the attached history: `mssql_backup_cleanup_old_files` keeps its files. When it is not, the call
  is refused; the next `mssql_backup_apply` with `foreign_writes := 'ignore'` compares the table anyway (D7, a lost P).
- **R2 -- every difference is another writer's.** At the version held the live rows of the lake are that version's rows.
  So a live row the backup lacks is **deleted**, in `accumulate` and `retain` too: it was never the source's. D7 archives
  such rows, because it compares with a later version, where the source may have deleted them.
- **R3 -- archived rows are not touched.** No backup has them, so one changed or deleted by hand cannot be put back; the
  lake's older snapshots may still have it. One made live again by hand (`_mssql_deleted_at` set to NULL) looks like an
  added row and is deleted. A live row archived by hand is added again, and the marked one stays beside it: nothing tells
  it from a row the source deleted. No backup has the values of columns the source dropped (`kept`) either: a row added
  back has NULL there.
- **R4 -- only what differs is written.** D7's comparison (`CompareSql`) with no evolution, by the key, or by values and
  `_mssql_rid` where there is none. One thing it does not do: with a key it deletes rows whose key the backup lacks and
  updates the matched ones, so a **second row of the same key**, which only another writer can make, would stay. Repair
  keeps the row of a key with the lowest `rowid` (DuckLake keeps a row's when it changes) and deletes the rest first. Done
  in `CompareSql` itself, unlogged (but for a table read as it is, whose loads by an earlier build may hold two), so a
  step's comparison (D7) gains it too.
- **R5 -- the history is not written.** `<table>__history` tells the source's changes, and the other writer's were never
  in it. The repaired table is again what the history says; repair rows would make a replay of it wrong. What a repair did
  is in the lake's snapshot (`ducklake_table_changes`), under a commit message of its own. *Not repaired*: old values that
  steps taken under `'ignore'` logged from a changed row, and a history another writer wrote into.
- **R6 -- other tables' foreign writes stay seen.** One number, `checked_through`, says up to which snapshot the lake was
  checked. A repair moves it, so it first looks at every imported table: a write to one not named in `repair` is refused,
  with all such tables named, unless `foreign_writes := 'ignore'`. Else repairing one table would hide the
  others'. The same goes for a write to a `__history` or to the registry, which no repair puts back. `checked_through` is
  moved in the head's `imports` row, and the snapshots accepted are added to its `foreign_snapshots`.
- **R7 -- a table whose columns were changed, or that was dropped.**
  - Dropped: made and loaded again at the version held, with the sort and partitions the registry has; its options are
    gone with it. Refused by name when another table or view holds its name now. A table with no version to put it back
    to (R9), or one not named, does not stop the repair of others: the next step looks for it again.
    Archived rows are gone with it; a WARNING says so.
  - Dropped and made again by another writer with the same columns: compared in place, as a table that is there; the
    archived rows it no longer has are in no backup. A WARNING says so when it was made since the lake was last checked
    (`checked_through`); DuckLake logs a rename as a table made, so one renamed away and back is warned of too.
  - Columns added, dropped, renamed or of another type, in `mirror`: made anew and loaded, in the same transaction.
  - The same in `accumulate` / `retain`: refused, as a new table would lose the archived rows.
  - Of these cases two stop the whole call, `repair := '*'` too, and no table is repaired: this last one, and a dropped
    table whose name another table or view holds. Somebody has to undo the other writer's change by hand first. (So do
    R1's version no longer in the history and R6's writes elsewhere.)
- **R8 -- one transaction, one snapshot** for all the tables named, with D13's retries. No row in `imports`; the head's
  count goes up, so an applier running beside it conflicts and starts its step again.
- **R9 -- not for every table.** One read as copied (`as_read`) is refused: the next version that recovers it compares it
  as a whole (D7). One never loaded (`schema_only`), or dropped at the source, has no version to compare with: a pattern
  passes over it, its name is refused.

**Cost.**

Each table is read whole, from the backup and from the lake; the writes are the difference alone. R7 rewrites the table.

**Tests.**

- Per mode (`mirror`, `accumulate`, `retain`), with a key and without: rows deleted, changed, added, a key changed, a
  second row of a key; then the table equal to the source's version, and the next step equal to a lake never touched.
- Values that differ in no way (VARIANT, floats, padded and folded keys): a repair of an untouched table writes nothing.
- R3's cases; a lagging table; a version no longer in the history; a history that replays to the live rows.
- Two tables written, one named: refused. A write that commits during the repair: seen by it or by the next call.
- R7's three cases; `parent_schema`; a repair killed and run again (`apply_kill.py`).

Comparing without writing (operation 4 above) is the same comparison with the counts alone: `mssql_backup_compare`,
below.

**Measured (2026-12-25)**, 28 histories of `test/data/backup` in `mirror` and in `accumulate`: `repair := '*'` after every
version found nothing in a lake nobody else wrote; with a third of each table's rows deleted and another third doubled it
made every table what it was, but for the values of columns the source had dropped (R3).

## `mssql_backup_compare`: how the lake differs from the backup (owner, 2026-12-26)

**Why.**

Nothing says whether a lake is right without changing it. `repair := '*'` finds every difference and writes it away;
with `dry_run := true` it gives its statements, not what they would find. The applier sees that another writer wrote,
not whether a row differs now, and what `foreign_writes := 'ignore'` once accepted it never mentions again. An
administrator wants to look first, and a scheduled job to check.

**Surface.**

```sql
FROM mssql_backup_compare('bk', 'lake');                                    -- a row per table
FROM mssql_backup_compare('bk', 'lake', tables := ['dbo.orders', 'sales.*'], parent_schema := 'erp')
WHERE status <> 'equal';
```

A function of its own, not a mode of `mssql_backup_apply`: its result is a row per table, not per version, and a name
that never writes can be given to somebody who may only read. `tables` takes names or patterns, as `repair` does;
without it every table the registry follows is compared.

| Column | |
|---|---|
| `object_id`, `schema_name`, `table_name` | the source's |
| `lake_schema`, `lake_table` | as `mssql_backup_import_status` gives them |
| `version`, `backup_set_guid` | the version the table holds, which it is compared with |
| `status` | `equal` / `differs` / `gone` / `columns_differ` / `not_compared` / `not_followed` |
| `rows_missing` | rows the backup has and the lake lacks: what a repair would add |
| `rows_changed` | rows both have, with other values: what it would update |
| `rows_extra` | live rows the backup lacks, a key's second rows among them: what it would delete |
| `rows_in_backup`, `rows_in_lake` | the rows on either side, live ones in the lake |
| `reason` | why it was not compared, or which columns differ |

**Decisions.**

- **C1 -- the numbers are `repair`'s.** At the version each table holds (R1), live rows alone (R3), values told apart as
  `CompareSql` tells them: by the key, else by values and `_mssql_rid`. `equal` means a repair would write nothing to
  that table, and the counts are those `tables_repaired` would give. The two share the code that pairs the rows; a
  second definition of "differs" would drift from the first.
- **C2 -- nothing is written.** No row, no snapshot, no `checked_through`: a foreign write seen here is still refused by
  the next step. Counted by queries, not by a repair rolled back, which would write Parquet files first and could not
  run on a read-only lake. The pairs of a keyless table are a temporary table of the function's own connection.
- **C3 -- it reports where `repair` refuses.** One table that cannot be compared must not hide the others:
  - *dropped* or renamed in the lake: `gone`; `rows_missing` is all the backup has;
  - *columns* added, dropped, renamed or of another type: `columns_differ`, the columns in `reason`, the counts NULL. In
    every mode: whether a repair may make it anew (R7) is the repair's question;
  - *its version not in the attached history*, read as copied (`as_read`), unrecoverable, or of other types than it was
    loaded with (another `datetime2_7_as` / `geometry_as` at ATTACH): `not_compared`, with the reason;
  - *never loaded* (`schema_only`) or *dropped at the source*: `not_compared`. No version has its rows.
- **C4 -- a source table the lake does not have is said.** One in the registry's scope at the head's version that the
  registry does not follow (skipped at each step so far, named only in those calls' `tables_skipped`) is `not_followed`,
  with the reason the scan gives now. Else a lake missing a whole table would compare as equal.
- **C5 -- only a name that matches nothing is refused**, and a lake with no registry, as `repair` refuses them.
- **C6 -- one state of the lake.** All tables are read in one transaction, so a step committing meanwhile is not seen in
  half. It is a transaction of the function's own connection: what the caller has not committed is not seen, which the
  documentation says.
- **C7 -- the source is not refreshed.** The versions held were applied from the attached files; newer ones do not
  matter. Versions renumbered by a refresh elsewhere start the comparison again, as in a repair.

**Not compared**, and documented so: archived rows and the values of columns the source dropped (no backup has them),
`<table>__history`, the registry, partitions, sort and options (the lake's own, D12).

**Cost.**

Each table is read whole, from the backup and from the lake, one table after another, each on DuckDB's threads.
`tables` is the way to compare less.

**Tests.**

- Another writer's changes of every kind (`ducklake_compare.test`): the counts equal what `repair` then reports, and after
  it every table is `equal`. Per mode, with a key and without, a second row of a key, a key changed, VARIANT values.
- C3's statuses beside a table that differs; C4 with a table the scan does not read; `parent_schema`; a pattern; a name
  that matches nothing.
- The lake's snapshots and `checked_through` before and after are the same; a read-only lake; a write accepted by
  `'ignore'` still found.
- The 28 histories of the repair's measurement, `mirror` and `accumulate`, after every version: `equal` everywhere.

**Settled (owner, 2026-12-26).** The name is `mssql_backup_compare`; the counts per table come first, the differing rows
themselves being a function of their own, later; `not_followed` (C4) is in the same result.

**As built (2026-12-26).**

- The pairing is `PairRowsSql` / `PairDiffers`, used by `CompareSql` and by `MatchedRowsSql`; the version a table holds and
  why it cannot be compared there is `ReadHeld`, used by `PlanRepair` too. The counts: `rows_missing` = the backup's rows
  less the matched, `rows_extra` = the live rows less the matched (a key's second rows and a NULL key among them),
  `rows_changed` = the matched that differ.
- A table the source dropped is told of only when `tables` names it itself, not by a pattern, and no table of the source
  has the name again: it stays in the registry for good, and there is nothing to compare it with.
- `not_followed` gives the reasons of a step: the scan's, and a column named as one the table's mode or history needs. It
  needs the head's version in the attached history; without it such tables are not told of.
- `gone` with counts NULL and a reason: the table's version could not be compared either (C3's reasons). Another table or
  view under its name is named in `reason`.
- An error while a table is read (a data file of the lake gone) ends the call, naming the table: DuckDB may have aborted the
  transaction the rest would be read in.
- Measured: over the 28 histories, `mirror` and `accumulate`, every table is `equal` after every version (or
  `not_followed`, for the tables of `lake_modes` named so on purpose); with a third of each table's rows deleted and another
  third doubled, the counts are what `repair := '*'` then reported, table by table, and every table is `equal` after it.

## The lake's own settings and place (PR 4 - 6; owner, 2026-12-24)

**Measured on 2026-12-24** (58 schema changes, a table each, rows changed beside them; a full, three log backups, a
differential; SQL Server 2022): `mirror` equals RESTORE at every version but for a computed column that is not
persisted, which a backup holds no value of and the lake no column, said nowhere. No table skipped in `mirror`,
`accumulate`, `retain` or with `keep_history`. What an administrator changed between two versions: encryption, Parquet
options, inlining, comments, defaults, tables and views of their own are kept; a column added, dropped, renamed, of
another type or NOT NULL, and a table renamed or dropped, are foreign writes (D13), as before. **A partition or sort
on a column the source later drops, or changes to a type DuckLake does not change into, stops the import**
(`Cannot drop column "a" - the table is partitioned by this column`): the applier resets only a layout the registry
holds. A `mirror` table moved to another schema at the source is made anew and loses the lake's settings.

**`schema_only := true`** makes the lake's tables and loads nothing: the schemas, every table of the scope as the next
step would make it (types, `_mssql_rid`, `_mssql_deleted_at`, its history, the proposed layout) and its registry rows,
in one commit. No row is written and no version is applied (rows are read only where a table's making asks: a json
column's documents, D12's sample). An administrator sets partitions, sort and options; the next
call loads into the tables that are there and keeps them so.
- The schema is that of the version the next step applies (`step`, `until` count). A source changed since then changes
  the empty tables as any others before they are loaded.
- Called again it makes the tables that are missing. An empty one the call gives another mode, history or layout is made
  again, with the lake's own layout and options; the others stay.
- A table under a name the applier needs that it did not make is refused by name, with this option as the way (today:
  DuckLake's `Table with name "t" already exists`). Tables made by hand are not taken over: what the columns must be is
  the applier's to know.

**The lake's layout is the lake's.** Each step reads the partitions and sort a table has from the lake, not from the
registry, and `mssql_backup_import_status` shows those. A layout on a column that goes, or is made anew under another
type, is reset for that table with a WARNING, and the step goes on. A `mirror` table that moves to another schema keeps
its partitions, sort and table options.

**As built (PR 4, 2026-12-24)**, beyond the above:
- The registry's layout does not change: an empty table is a `tables` row of `status` 'empty' with no
  `applied_backup_set`; a `schema_only` commit has no `imports` row and its `extra_info` begins with `{"schema_only":`.
- An empty table is loaded in a commit of its own (`per_table`) or in its step (`atomic`). Rows another writer put there
  are a foreign write; under `foreign_writes := 'ignore'` the table is compared, not loaded over them.
- An empty table in `accumulate` / `retain`, or with a history, whose source changed before its first load is made again,
  with its layout and options: evolved, it would keep columns no row ever had.
- The layout is read from the lake's metadata database, on a connection and in a transaction apart: a read left open in
  the step's would lock a SQLite metadata file against DuckLake's commit. The database is found by the lake's name or
  its METADATA_CATALOG / METADATA_SCHEMA; where it is not found, the registry's layout stands.
- The WARNING names any given layout lost, one a call's `sorting` / `partitioning` gave too, not a proposed one.
- A name the applier needs is checked before anything is loaded; until then the tables before it had been loaded.
- Not carried to another schema: comments, and `skip_stats_columns` (it holds column ids).
- An empty table's layout given in the lake (or by the call that made it) wins over a later call's `sorting` /
  `partitioning`, with a WARNING; the proposed one gives way to them.
- A mode, a history or a `json_type` a `schema_only` call gives is recorded for the calls after it. One for a table that
  is loaded is refused: no version is applied. An empty table whose object is not at the source at the first version
  loaded gives up its mode and history with the table: they are its name's, which another object has there.
- A table dropped at the source leaves the lake's layout in its registry row, for the table back again.
- The lake's names are listed from its root schemas: `duckdb_tables()` gives `crm.dbo.t` as `dbo.t`.
- Names of `modes` / `keep_history` are the applied version's: a table followed since `schema_only` and renamed before its
  first load keeps its history, which an import starting at that later version gives only under the new name.

Checked: `schema_only` then every version, and then the last one alone, against an ordinary import in `mirror`,
`accumulate`, with histories and `atomic`, over the 58 changes above: the tables both lakes have are equal. The committed
test is `ducklake_apply_schema_only.test`, over `lake_ddl`.

**`parent_schema := 'crm'`** puts everything one import writes under a schema of the lake: the source's `dbo.orders` is
`lake.crm.dbo.orders`, the registry `lake.crm.__mssql_backup`. So one lake holds several backups' databases, and tables
that come from no backup (a medallion's layers).
- The option is given on every call that means that import, `mssql_backup_import_status` and
  `mssql_backup_lake_snapshot` among them; without it, the lake's root, as now. Each parent has a registry, a head and
  a history of its own, and follows one database; two imports share nothing but the lake.
- A commit's `extra_info` names its parent, so one backup imported under two is found for each. What the applier looks
  for in the lake's snapshots (its own commits, foreign writes) it looks for under its parent.
- DuckLake has nested schemas (its 1.0 format does not: such a lake is refused by name). Checked at the pin: CREATE,
  INSERT, MERGE, UPDATE, DELETE, ALTER of every kind the applier uses, partitions, sort, table options,
  `ducklake_table_changes`, a flush, a compaction, `DROP SCHEMA … CASCADE`. The snapshot log and DuckLake's functions
  name such a schema `crm.dbo`; `duckdb_tables()` and `information_schema.tables` give its last name alone, so two
  parents' `dbo.orders` look alike there: the applier goes by the schema's parent in the catalog, a user by
  `duckdb_tables().schema_oid` = `duckdb_schemas().oid` and its `parent_schema`.

**As built (PR 5, 2026-12-24):**
- `LakeTarget` (`backup_apply_target`) is where an import is: the lake and the parent. A commit under a parent begins its
  `extra_info` with `{"parent_schema":"<lower case>",`; one at the root is unchanged, so a lake made before keeps working.
- The parent is one name at the lake's root, matched whatever its case; it is made if it is missing.
- The applier needs DuckLake's format 1.1 or later, with a parent or not (owner, 2026-12-24): `RequireLake` refuses 1.0,
  naming AUTOMATIC_MIGRATION.
- `mssql_backup_import_status` shows `lake_schema` as the path (`crm.dbo`). It refuses a given parent with no registry.
- A call without the parameter on a lake that holds imports under parents, and none at the root, starts one there, with a
  WARNING.
- Checked: `lake_ddl`, `lake_modes`, `lake_identity`, `lake_keys`, `lake_history` imported at a lake's root and under a
  parent of a lake that holds another import: every version's tables, histories and registry rows equal.
- From PR 4's review: a layout alone in a second `schema_only` is set in place; an empty table is looked at again in the
  transaction that loads it; the check for foreign writes no longer reads the layouts.

**Modes by pattern.** `modes`, `retain` and `keep_history` take patterns as `tables` does (`'dbo.*': 'accumulate'`), a
full name before a pattern, and a table made later takes the pattern's: today it is `mirror` unless its name was given
beforehand, and its deleted rows are lost without a word. A computed column that is not persisted is named in a WARNING.

**As built (PR 6, 2026-12-24):**
- A key with one of `*?[` is a GLOB over `schema.table`, whatever its case. A table goes by its own name's entry, else by
  the pattern with the most characters that are no wildcard, of two alike by the one that keeps more, and of two alike in
  that too (two `retain` rules) by the one that sorts first by its bytes, `*` before letters (`RuleFor`).
- A table whose own name holds `*`, `?` or `[` has a pattern for its key, which other tables may match too. A backslash
  before the character makes it a letter (`dbo.t\[1]`), and counts as none itself.
- `config` records a pattern as it records a name (`mode:dbo.*`), so a later call that gives no modes follows it for tables
  made since. `keep_history`'s list is still the whole of it: a pattern left out of a new list ends its histories.
- A pattern no table's name matches is refused, as a name is. With nothing to apply, a key the
  registry does not have as given is refused, a name as well as a pattern: it would not be recorded, and a name decides
  what a pattern given later does to its table.
- A pattern newly given that keeps less is followed, for a table renamed in the step too when it covers both names. A table
  that lags does not wait for it: the pattern is recorded for the others, and the skipped row says to give the mode by name.
- `retain` by a pattern: a table with no such date column keeps every row, with a WARNING; one given by name is refused.
  Its registry row then names no column, the one of a rule before it included. So does one loaded ahead of the step
  that records the rule, and one that lags there, from that step on. A pattern none of whose tables has the
  column as a date or a time stamp at a version the call applies is refused as mistyped, and one given `retain` with no rule at once.
- An entry recorded before that is closer to a table's name goes before a wider pattern given now. When it keeps less, or
  both are `retain` rules that differ, a WARNING names both, in the call that records the pattern (`schema_only` too).
  A class (`[abc]`) counts as no character.
- A table loaded ahead of its step holds no kept row, so it goes by the rule of the call that applies the step: one a call
  cut short gave, and did not record, is not carried on. Where it lags at that step, the
  rule is written to its row then.
- A `retain` rule by name whose column its table has as a date neither in the lake nor at a version the call goes over is
  refused before anything is applied: a step that skips the table, or has it not yet, would record the rule, no news then
  to the version that moves or loads it.
- `sorting` and `partitioning` take names alone: a layout names a table's columns. A pattern no table is named as is
  refused.
- Not done: a recorded pattern cannot be withdrawn, only given another mode, which every table that goes by it follows.
- The 58 schema changes are the fixture `lake_changes` (`LAKE_CHAIN`), not committed. Each version equals RESTORE but for
  `c05.x`, the computed column (`compare_apply.py`'s `NOT_STORED`).

## From the 2026-11-05 draft

| draft part | fate |
|---|---|
| need 1 and old D7, the chain check (`mssql_backup_chain_check`) | folded into the applier's step 1 over the history's versions; continuity of log backups is 090 chain mode's |
| needs 2–6, 9, 10, 12 (`since_lsn`, liveness from lake images, `changed_pages`, `allocation`, deletes by `_mssql_page`, ownership after a SWITCH) | dropped (DQ-52): P comes from the files, rows are matched by key (D4). A SWITCH IN is a `table_reload`, a SWITCH OUT an event |
| need 7, D5 (the catalog first, from a mirror) | dropped: each state's catalog is read from its own files |
| need 8, D6 (LOB hybrid walk, design C) | dropped: a value is read whole from Q's files; DQ-01 and DQ-05 have no subject left |
| D10 (`base` side files, side connection to read them) | dropped; the side connection survives as the applier's (D13) |
| need 11, 085 D8 (`_mssql_page`, `_mssql_lob` as lake columns) | not in the lake; `_mssql_rid` only on keyless tables (D4) |
| D9's "not `INSERT` / `MERGE` into the lake" (R§6.2) | reversed, as DQ-49 already did: rows go in by `DELETE` + `MERGE` (D3) |
| PR 2: `mssql_backup_export_plan` / `_export` | deferred until measured (D11; § Later versions). DQ-18 and DQ-24 wait with it |
| task 9's reference importer | the applier itself, against RESTORE in the oracle lane (§ Testing) |
| mssql-ducklake 022–025 (PRs #56, #57) | superseded. Carried over: 022 D5's partition proposal (D12), DQ-08, DQ-22, DQ-23, DQ-25–27, DQ-33. The DQ-49 modes and D10's history replace 025's freeze by `_mssql_page`. What mssql-ducklake hosts is a DuckLake catalog, nothing more |

DQ-28 (refuse encrypted lakes) lost its reason: the export and `ducklake_add_data_files` were what could
not encrypt, and DuckLake now writes every file itself. An encrypted DuckLake is accepted: task 7 ran
D3's statements, a compaction and a re-attach on one, its files encrypted
([measured/T7-ducklake.md](measured/T7-ducklake.md)).

## Later versions

- **Iceberg targets** (owner, 2026-12-17: after DuckLake). Checked against public documentation on
  2026-12-17, not tried. DuckDB's iceberg extension (2.0 docs) writes through a REST catalog:
  - CREATE / CTAS / INSERT / UPDATE / DELETE / MERGE INTO;
  - ALTER TABLE: add, drop and rename column, column type, rename table, partitioning;
  - merge-on-read only (positional deletes; deletion vectors in v3);
  - no GEOGRAPHY.

  What a profile must handle:
  - **No multi-table atomic commit** is documented, and the REST catalogs differ. A step becomes one
    commit per table, so D8's per-table `applied_backup_set` is the watermark. The registry maps each
    source version to the snapshot each table got.
  - **Merge-on-read** at a 15-minute cadence piles up delete files, and DuckDB compacts no Iceberg table.
    The platform maintains them: Unity's managed tables get Databricks' optimisation. Hence a coarser
    `step` for an Iceberg target than for the DuckLake beside it.
  - **Types by format version**: `timestamp_ns` and VARIANT need v3; geography is not written.
  - **Unity Catalog**: external writes to managed Iceberg tables through its Iceberg REST endpoint, with
    vended credentials (`EXTERNAL USE SCHEMA`).
  - **OneLake**: its table APIs announce Iceberg REST writes; the sources disagree between preview and
    GA. Reported limits: CTAS failing, field ids that must start at 1. DuckDB against it is unverified,
    so a live test comes first. The fallback is Iceberg in ADLS under another catalog, with a OneLake
    shortcut (OneLake virtualises it as Delta).
- **The Parquet export** (the old PR 2) is not needed for the initial load: DuckLake's writer costs what a `COPY` does
  for ordinary rows, about a third more for large values off row (task 13, [measured/T13-initial-load.md](measured/T13-initial-load.md)). Written for another reason, it would be over
  versions, not `since_lsn`.
- **Lake snapshots finer than a file.** The reader gets points inside a log backup with 090 D12's C5
  (#808; owner, 2026-12-18): `AT (TIMESTAMP => t)` gives the state `RESTORE … WITH STOPAT = t` gives,
  except inside a log backup with bulk-logged data (files-as-base open point 4). The applier still
  steps by files: `until := <time>` and `mssql_backup_lake_snapshot` resolve a time to the last file
  finished by it, and a snapshot per point inside a file is not planned (second review of #802).
- **More than one source database per lake** (DQ-22): later, with a schema prefix.

## Resources

| component | grows with | home or bound |
|---|---|---|
| a step's recovered Ps and Q | the pages the step's redo writes; one recovery per version (D2), and one per older P a lagging table needs (D8) | 090 D9's buffer-managed page states, cached under the opened backup's estimate, spilled past their budget |
| a table's net change set (D3) | its changed rows | a DuckDB temporary table: buffer-managed, spills to `temp_directory` |
| `rid_moves`' value pairing (heaps, CCI) | rows unpaired by rid | a second partitioning by value digest, spilled to `temp_directory` as `LoneRows`' partitions are |
| the initial load | the table | DuckLake's writer under `memory_limit`; the scan's reservations (085 D17) |
| the registry | files × tables | lake tables, small |

## Testing and acceptance

- **The test build links DuckLake** at the tag the duckdb submodule's
  `.github/config/extensions/ducklake.cmake` pins (`08089b16` at v2.0.1, with its patches): opt-in
  `MSSQL_TEST_DUCKLAKE`, as `MSSQL_TEST_SPATIAL` is (owner, 2026-12-01: standard mechanisms). The lake's
  metadata is a local DuckDB file, so the SQL tests need no server.
- **The feed check (PR 1, before any applier)**: for each chain fixture and each pair of versions
  P < Q, consecutive or not, the reader's recovered scan of P (its `_mssql_rid` included; equal to
  RESTORE of P, restore mode's own check) with `table_changes(P, Q, recovery := true, rid_moves :=
  true)` applied by rid (a move by `_mssql_old_rid`) equals RESTORE of Q by values, table by table
  (`EXCEPT ALL` both ways), and `changed_tables` lists every table that differs. The chains cover a
  transaction open at P that commits before Q (W(P)), a heap REBUILD, two in one step and a shrink
  (moves), the tuple mover and a REORGANIZE (a CCI), and a heap slot freed and filled again. They are
  points of one generator, `chain`, written in task 1 (review of #802). It runs in FULL recovery and
  takes a BACKUP LOG at every point, so 090's chain mode reads the same fixture. A differential is taken
  only at the points this spec compares, with runs of two or three log-only points between them, so
  chain mode's paths over several log backups, and a transaction spanning two of them, are tested too
  (090 D12).
- **The oracle lane** applies each chain fixture and checks every step's lake against RESTORE of that
  point (`EXCEPT ALL` both ways, LOBs by digest, as `compare_rows`). The chains are `load`, `schema_changes`,
  `history_break`, `columnstore_rebuild`, `lob_changes`, `switch_in`, `chain` and its log backups, spec
  090's chains and the applier's own `lake_*` fixtures; `generate.sh` makes them all by default since task
  13, so the lane's per-set compares run on them too. A route-independent check: applying every version
  and applying `step := 'latest'` leave equal mirror
  tables.
- **Modes**: a purge fixture (rows deleted by age, a TRUNCATE, a SWITCH OUT of the oldest partition):
  - `accumulate` keeps every purged row, except those D3's limit overwrites;
  - `retain` keeps the old ones and applies newer deletes;
  - `__history` holds every change with its cause, and "as of" each earlier point equals RESTORE of
    it;
  - `mirror` equals RESTORE;
  - a keyless heap purged and its freed slots filled by inserts, in a later version (the archived rows
    kept, D3) and in the same one (D3's limit: the deleted row overwritten; in `__history` with
    `keep_history`, the WARNING without it);
  - a table with a key purged and the same keys inserted again with other values, in a later version
    (the archived rows kept) and in the same one (D3's limit: an update; the old version in `__history`
    with `keep_history`, the WARNING without it);
  - a row deleted while another is updated to its values, in a keyless table (the tie: "as of" right);
  - keys updated only in case under a CI collation and only in trailing zero bytes in a binary key
    (`mirror` right; `accumulate` archives the old form, D3);
  - a TRUNCATE and the same keys loaded again in one step (the purged rows kept, logged once, D3),
    once on a small table whose reload is checked to reuse a freed page (third review of #802);
  - a SWITCH OUT and a partition TRUNCATE taken by `_mssql_cause` (D3): a string partitioning column
    under a CI collation, NULLs, RANGE LEFT and RIGHT, a SPLIT in the same step that renumbers the
    partitions; and a partition switched out to a table dropped in the same step (plain deletes, D3);
  - `accumulate` changed to `mirror`: no archived row left (D3).
- **Schema evolution**: every DDL case of `schema_changes.sql` and `ddl_window`, in every mode. A type
  change DuckLake promotes is not rewritten, except one into `datetimeoffset` (D5); a narrowing in
  `accumulate` goes to `__v2`. With `keep_history`, "as of" before each DDL equals RESTORE over the
  columns it keeps (D10).
- **Keys**: a keyless heap REBUILT and shrunk (rid moves, D4 (c)), in `mirror` and in `accumulate`
  (no duplicate); a key added and dropped (`table_key_changed`, a reload into and out of (c)); a unique
  clustered index holding a NULL key and a `time(7)` key (both (c)); a CCI through the tuple mover, with
  and without a unique B-tree key; an `UPDATE … SET pk = …` on a heap with a nonclustered primary key,
  and a swap and a chain of keys in one step, in every mode (D3); a heap with a primary key REBUILT
  (no row rewritten, nothing logged, D3); a key re-picked between two unique
  indexes, with live rows that hold the new key and with live rows that do not (D7 by values); a
  `datetime2(7)` key with a value past 2262 (not a key, D4).
- **Failure**: a step killed before its COMMIT, then run again, gives the same lake; so does a
  `per_table` first load killed between two tables. A concurrent `ducklake_merge_adjacent_files` is
  retried. Two appliers at once: one applies, the other finds the step done, also when the step changes
  no table (D13's `head` row). A foreign write is refused; a compaction and a partition ALTER between
  steps are not foreign writes.
- **Unrecoverable**: a table enters `as_read` with a transaction open at P that commits before Q, and
  heals at its first recoverable step (both by D7); under `skip` it catches up there (D8).
- **Version matrix**: 2017–2025, as the lane's other compares.

Acceptance:
1. PR 1: the feed check holds on every chain, on every version, with no applier.
2. Every step of every chain, on every version, equals RESTORE in `mirror`.
3. Each mode keeps exactly what its rule says on the purge fixture, D3's limit included.
4. A step applies only the tables `changed_tables` lists, and none it does not list differs from RESTORE.
5. A retried or concurrent apply leaves the lake equal to one applied once.
6. One snapshot per applied version, except where D11's `per_table` loads a table first (the first
   point, a table a pattern newly matches), its `extra_info` naming the file.

## Tasks

**PR 1 — the change feed completed (reader)**, as four PRs, each with its part of the feed check
(§ Testing; review of #802):

- PR 1a, the recovered feed:
  1. `recovery :=` on the three change functions; W(P) on a recovered full or differential
     (`RecoveredBackup::watermark`, D2); the step's recovered version shared through 090's
     `OpenedBackup::Recovered` / `RecoveredTableOf`; the statuses; the feed check in the oracle lane,
     and the `chain` fixture — 8 d
  2. `mssql_backup_changed_tables`; the new `mssql_backup_snapshots` columns — 4 d
- PR 1b, the keys:
  3. `mssql_backup_indexes`, `bk.indexes()` (the model reads `sysidxstats` / `sysiscols`), the
     `table_key_changed` event — 4 d
- PR 1c, the moves:
  4. `rid_moves`: the pairing by values first, then by rid; `_mssql_old_rid`; `_mssql_cause`
     (second review of #802) — 4.5 d
  5. By-value comparison where layouts differ: check, fix if needed — 1–2 d
- PR 1d, clustered columnstore:
  6. Clustered columnstore row changes (rowgroups, delete bitmap, delta stores, pairing by key or
     digest) — 8–10 d (revised 2026-12-20 with the design above: 9–11 d)

**PR 2 — the applier, DuckLake profile** (after PR 1a–1c; until PR 1d a clustered columnstore table
is applied by D7's comparison at each step that lists it: correct, slower)

7. First, the test build with DuckLake (`MSSQL_TEST_DUCKLAKE`). Its SQL tests carry task 7's checks
   of what the design assumes of DuckLake (review of #802), run on 2026-12-18 against stock DuckDB
   2.0.1 and DuckLake `08089b16` ([measured/T7-ducklake.md](measured/T7-ducklake.md)); they changed D5,
   D6 and D13. The checks:
   - D5's promotion rule;
   - D3's statements over inlined data;
   - D13's conflict rule and change kinds;
   - GEOMETRY's CRS and VARIANT's tags (D6);
   - an encrypted lake (DQ-28).

   — 3 d
8. The side connection (prototyped first), `mssql_backup_apply` / `_apply_plan` / `_import_status` /
   `mssql_backup_lake_snapshot`, the registry and its `head` row, version selection and `step`,
   retries, the refusals, foreign writes (D13) — 5 d

   **PR 2a, tasks 7 and 8 as built (2026-12-21).**
   - Task 7: `test/sql/ducklake/` (D5's promotion rule, D3's statements, D13's conflicts and the snapshot log's kinds,
     D6's types, DQ-28's encrypted lake), `make test-ducklake`; CI's build job links DuckLake in
     (`MSSQL_TEST_DUCKLAKE`, at the duckdb submodule's `ducklake.cmake` commit and patches; its roaring through the
     merged vcpkg manifest). Two findings beside T7's: an encrypted lake is written only through a crypto module other
     than DuckDB's read-only built-in one -- httpfs's OpenSSL, which a lake written for real loads (the test forces
     mbedtls) --; and a column of one VARIANT tag is written shredded and keeps a decimal's precision, where one of mixed
     tags, as a sql_variant column is, loses it.
   - Task 8: the side connection is `Connection::CreateInternal(caller)` -- its base context the caller's, so the
     caller's interrupt and `max_execution_time` reach a running statement -- with the extension settings the
     caller's session set copied in (`ApplySession`, as `DuckLakeTransaction::GetConnection` does); the prototype held:
     the committed `chain`'s 21 versions are 21 snapshots of one call, and three appliers at once apply each version
     once. `mssql_backup_apply`, `_apply_plan` and `mssql_backup_lake_snapshot`; the registry's `imports` and
     `config`. Decided while building it:
     - The registry is read in the step's own transaction. Read before BEGIN, a version another applier committed in
       between was applied again with no DuckLake conflict: three appliers at once made 112 steps of 105 versions.
       Read inside, the other commit is either seen or, both UPDATEing the head row, a conflict at COMMIT.
     - A conflict after which the head moved is the other applier's progress and spends no retry; `conflict_retries`
       bounds the others (a compaction, a flush, an ALTER).
     - A registry follows one database: its first step records the version's family GUID and name in `config`, and a
       version of another family is refused (two databases restored from one backup share one: not told apart). A
       lake with the applier's snapshots and no registry (dropped, renamed), or a registry lacking a table, is refused
       rather than given a new one, which would apply every version again.
     - The side connection sets `default_order` ASC and `errors_as_json` false in its own session
       (`Settings::Set(…, SetScope::SESSION, …)`), as DuckLake does on its own: a global SET of either would reverse
       the order of the applier's listings or wrap the errors it reads. Not by a SET statement (review of #844): one
       of `default_order`, a GLOBAL_DEFAULT setting, is global, so it reset every connection's, and
       `lock_configuration` refuses it. It is dropped when the steps end or one fails: its context's base is the
       caller's, which holds the function's state until the query is cleaned up.
     - With nothing to apply, a source holding no version of the registry's database is refused (review of #844):
       another database's backups all finished before the head plan no step, and were read as a lake up to date. Not
       by its newest version: a history keeps a database recreated under its name (another family GUID), and a call
       `until` cuts short of it must still be a no-op; a step of it is refused when planned.
     - The source's versions are read once a call (`mssql_backup_snapshots`), and the registry's rows and a commit's
       extra_info are made from them: binding the function per statement built every version's row each time.
     - A lost P is followed by the versions past its LastLSN, not its finish time, which is a second's: `chain`'s c03
       differential and the log backup after it finish in the same second (and share a LastLSN: one state).
     - `step := INTERVAL i`: a version is applied when it finished at least `i` after the last one applied (the first
       version of an empty lake). `until`: a backup set or a TIMESTAMP (a TIMESTAMPTZ is refused: a finish time has no
       zone).
     - Foreign writes cover the registry's own tables here, in another author's snapshots after the one the last step
       checked through (`imports.checked_through`, its transaction's newest: a write committed while that step ran is
       below its commit): its schema or a table made (`schemas_created` / `tables_created` -- dropped and made again,
       its rows and columns as they were), their rows (`ducklake_table_changes` over the range, which a flush or a
       compaction leaves empty), and their columns (DESCRIBE against the layout, nullability included; a comment,
       partition or sort change keeps them). The range starts at the oldest snapshot left: a snapshot expired since
       (a CHECKPOINT's expiry) is gone from the log, its writes not seen -- refusing every expiry would stop the
       applier at each one.
     - A lost P whose history went on in another recovery fork (a point-in-time restore) is followed by the versions
       finished after it there: the new fork's LSNs start below the old one's. The imported tables
       join with task 10, by the table ids the registry records at their creation (DuckLake keeps a table's id across a
       rename: the snapshot log lists a renamed table's later writes under it).
     - The tables' options (`tables`, `schemas`, `modes`, `retain`, `keep_history`, `unrecoverable`,
       `initial_load`, `partitioning`, `sorting`) and `mssql_backup_import_status` come with the tasks
       that use them (9-12, 14). (PR 2b: a registry a 2a build made lacks `tables` and `columns` and is refused as one
       lacking a table; 2a was never released.)
     - The side connection sets no TimeZone (ICU may not be loaded); task 9's casts name UTC themselves (D5).

   **Tasks 9-12 cut into slices (owner, 2026-12-21).** Each slice is a vertical one, a PR whose tests check every lake
   snapshot against the source's version: **PR 2b**, the tables in `mirror` (the registry's `tables` / `columns`, the
   scope, D6's types, D12's sort, D11's loads in both forms, D3 / D4's rows, the unrecoverable policy's `skip` and
   `strict`, `mssql_backup_import_status`); **PR 2c**, D5's DDL and D7's comparison by key, the views, D12's partition
   proposal, D5's promotion measurement; **PR 2d**, `accumulate` / `retain`, `keep_history` (D10), `as_read` and its
   healing, D8's lagging tables grouped by P. Task 13 follows them.

   **PR 2b as built (2026-12-21).**
   - The source must be attached with `recovery true` (no dirt in the lake, R§4): refused by name otherwise. Every
     listing and change function the applier calls passes `recovery := true` as well.
   - The scope: `tables :=` GLOBs over `schema.table`, `schemas :=` over schema names, case-insensitive; a table is in
     it when either matches (none given: every user table, `type 'U'`, not `is_ms_shipped`). Fixed at the first step in
     `config` (`tables` / `schemas`, a VARCHAR[] literal); a call giving another is refused.
   - Lake tables are made under the source's schema and table names and found by them. DuckLake numbers a table at the
     commit that makes it (`ducklake_table_info` lists no table of the open transaction), so the registry cannot record
     the id in the same transaction; a table gone from the lake (dropped, or renamed by hand: DQ-27) is refused by name
     until the ids join the registry.
   - The registry's `tables.applied_backup_set` is NULL while a table moves with every step (the head's version), set
     only while it lags (D8) or after a load ahead of its step: a step updates no row of a table it did not change.
   - D11's `per_table`: each load is a commit of its own before the step (CREATE, `INSERT … SELECT … FROM src.s.t AS s
     AT (VERSION => n)`, its registry rows, Q's `imports` row as `loading`, the head row's count + 1, a commit message
     whose extra_info begins with `{"loading":`). Every commit moving the count, a step reads it in each of its
     transactions and plans again when another applier's commit moved it; between its own commits it keeps its plan, so a
     version of ten thousand new tables lists the source once, not once a table. A table the source created in the step
     loads in the step's transaction (D11), and so does one whose name a table dropped in the step frees.
   - A step's statements run in phases, so no name is taken before it is freed (D5's order): the tables dropped (at the
     source, or to be made again), every rename to a temporary name (`__mssql_apply_rename_<object_id>`: a swap in one
     step), the final names, each table's rows, the tables made in the step last. A table the lake lacks whose name a
     table of the lake gives up in the step loads in the step, after them.
   - A table that holds a version after the step's Q (loaded ahead of a step cut short) has its rows replaced by Q's, so
     the snapshot holds Q's; one skipped under a lost P keeps that P, which the next step does not find and replaces.
   - A step that read the source by version numbers checks before each COMMIT that they still name the versions it
     planned with: a refresh in another connection renumbers them (DQ-48), and the step is then planned again over the
     versions read anew.
   - A source table with a column named as one the change feed adds (`change_type`, `_mssql_rid`, `_mssql_old_rid`,
     `_mssql_cause`) is skipped with that reason whatever the policy: `mssql_backup_table_changes` would list the name
     twice, which DuckDB refuses.
   - D3 / D4 in `mirror`: a table with row changes reads its change set once into a temporary table (DuckDB lets the
     side transaction write it beside the lake). By key: the removed rows with `_mssql_cause` deleted, then the keys
     removed and not added again, then one `MERGE` of the added rows (`WHEN MATCHED AND` a value differs: a REBUILD's rows
     touch nothing); a keyless table: the `delete` rows by `_mssql_rid`, then one `MERGE` of the postimages matched at
     `coalesce(_mssql_old_rid, _mssql_rid)` (a move takes its new rid) and the inserts. The output's counts are D3's
     classification of the set.
   - D4's kept key: the registry's key is the one the rows are matched by while the feed (given it, `keys :=`) names no
     `table_key_changed`, its columns named as Q names them (a key column renamed is the same column: `keys`'
     `c_rename`); Q's pick (`is_row_key`) is taken for a table made or replaced.
   - PR 2b's interim, replaced by 2c: a table whose lake columns would change (a column event, a keyed table made keyless
     or the reverse, another schema) is dropped and made again from Q; a `table_reload`, a key change, a break, a lost P
     or a lagging P on another fork replaces its rows (`DELETE`, then `INSERT … AT (VERSION)`); a rename at the source
     is an `ALTER TABLE … RENAME`. `mirror` ends right in all of them; DuckLake's row lineage does not survive them.
   - A column is told by its `column_id` as well as its name and type: one dropped and added again under both holds other
     values, and the two ALTERs are metadata only, no row change to list (review of #851). A `dropped` registry row is a
     table the lake lacks: one the source has again under its object id (a RESTORE of an earlier full) is loaded like any
     other and its old row replaced. `lake_identity` holds both (`ducklake_apply_identity.test`).
   - D6 as built: a fixed-size array a LIST; `GEOMETRY('…')` a `GEOMETRY`, the CRS in `columns.crs`; a sql_variant's
     `TIMESTAMP_SEC` / `TIMESTAMP_MILIS` a `TIMESTAMP`, `TIME_NANOS` / `TIMESTAMP_NANOS_TZ` truncated to microseconds
     through the value's text (DuckDB's cast rounds, and the reader truncates the columns of those types), a json
     document's integers of 2^63 or more, at any depth, `DECIMAL(20,0)` by `mssql_backup_lake_variant`, whichever
     `json_as` the source was attached with (review of #851: DuckLake refused the write, and every later call); a
     document holding an integer past 64 bits is kept as its text, exact, as DuckDB's cast rounds it to a DOUBLE (a
     source attached with `json_as := 'variant'` has rounded it by then). A
     column the scan does not read (a column set) is left out of the lake and recorded with no `lake_type`.
   - D12 as built: the sort is the clustered rowstore key when every key column's SQL type orders in DuckDB as on disk
     (integers, decimals, money, floats, dates and times; no string, binary or uniqueidentifier); the call's `sorting` /
     `partitioning` (`MAP {'schema.table': text}`, DuckLake's syntax) win. mssql-ducklake 022 D5's partition proposal
     comes with PR 2c.
   - D13 over the imported tables: another author's snapshots in the step's range, from the applier's first commit on
     (what other writers did before it is the lake's own history), name tables by id; those ids are mapped to names
     through `ducklake_table_info`, and only the registered tables of those names are read (`ducklake_table_changes` for
     rows, DESCRIBE against `columns`' lake types). A table made under a registered table's name is matched by the
     snapshot log's name, quoted as DuckDB quotes it. A table gone from the lake is refused whatever the policy.
   - Review of #851 (oluies, two High reproduced on 2022): a column dropped and added again under its name kept its old
     values (the lake's columns were compared by name and type only: now by column id too, the table made again); a
     table the registry had as dropped never came back (a restore bringing it back, a rename out of the scope and in
     again: a dropped row no longer passes the table over, and gives way to the one loaded). And: a table made again
     keeps the layout a call gave it (`sorting` / `partitioning`, unless this call gives another); a column's
     description changed (a widened varchar, its nullability, collation) rewrites the registry's rows; a new table whose
     lake name a lagging table still holds is skipped, named, until that table moves (its CREATE failed every call).
     Tested by the registry's states made by hand (the remake told by the lake table's DuckLake id), and chain_shapes'
     rename. The layout's reason is composed of its parts (`sorting given`, the proposed sort, `partitioning given`), so
     a later remake keeps what any call gave. A layout an earlier call gave follows its columns by their ids (a rename) and
     is let go when one is gone, `layout_reason` saying so (replayed as it was, it failed the step and every later one);
     a table loaded again after `dropped` keeps it too. A json_type given to a lake holding the newest version is
     refused (it takes effect at a version applied); one given after a call that loaded tables ahead and failed makes
     them again at the step. Left to 2c's D5 renames: a rename or a remake onto a lake name a lagging
     table still holds fails the step (a fresh review's finding; it takes an unrecoverable table and a rename into its
     old name in one step).
   - Review of PR 2b (a fresh agent's): a renamed key column left the registry's key under its old name (every later
     step failed); a table skipped under a lost P was taken for the head's; a swap of two names, or a name freed and taken
     in one step, failed every call; versions renumbered by another connection's refresh were read under the old numbers;
     a table made and dropped before the first commit was a foreign write; a quoted name in the snapshot log went unseen;
     a table loaded ahead of a later version was left there -- all fixed as above.
   - Measured: the committed `chain`'s 21 versions apply in 4 s (12 loads, then 21 snapshots), every snapshot equal to the
     source's version (257 table versions, 1.57 M rows, a keyless table's rids included), and so do `moves`,
     `history_break`, `chain_fulls`, `chain_shapes`, `chain_open_ddl`, the window fixtures (`ddl_window`, `row_window`,
     `page_window`, `xml_window`, `columnstore_window`, `undo_keys`), `keys`, `lob_changes`, `bulk_logged`,
     `boot_change`, `columnstore_more` / `_rebuild`, `vector`, `xml`, `sparse`, `clr_types`, `datetime2`; `variant` but
     for D6's truncated digit.
   - Found, decided (owner, 2026-12-21): the `json` fixture holds a value DuckDB's JSON type refuses (a lone surrogate,
     `{"\uD800":…}`). DuckLake wrote it into Parquet as JSON and could not read the file back ("Malformed JSON … no low
     surrogate"): the table unreadable. A json column is a VARIANT in DuckLake, that document NULL as the reader's
     `json_as 'variant'` has it, and a VARCHAR only for a target holding no VARIANT (D6).
   - Found, 090's (reported): the `chain` history without its differentials does not read version 14 (c12's log, the
     BULK_LOGGED window, over the full and its logs): a page an earlier log of the path formatted, on the catalog's
     system-table walk. Fixed by #852 (spec 090 C2a); `ducklake_apply.test` steps over every version of that history.
   **PR 2c as built (2026-12-21).** D5's DDL and D7's comparison, the views. What differs from the text above, and why:
   - A type change DuckLake refuses is a column dropped and added, its values read from Q, not a cast of the lake's old
     ones: Q's are the server's own conversion. Every column added or of another type is filled from Q after the change
     set, by key or rid -- the feed lists no untouched row, and a default added is metadata only at the source. So D5's
     promotion rule (measured in task 7) saves writes and decides no value; its measurement against SQL Server's
     conversions (task 10) is not needed.
   - A change into `datetime2(7)` is such a rewrite too, though DuckLake promotes it: a table holding a date outside
     1677-2262 (a sentinel's 9999-12-31) could not be read after it, and every later step failed (review of PR 2c). So
     did a sort set after the key's values were cast (DuckLake sets none over rows its transaction wrote inlined), and
     partitions given for a date on a column added again under its name as an int.
   - D7 by a new key needs no check of the lake's rows first: rows are paired by their values, the leftovers by the new
     key where exactly one lake row holds it (by rid in a table keyless on both sides), then every pair's values are
     compared and set. A wrong pair costs an update, never a wrong row. A `mirror` row whose key changed in the very step
     the table's key did is a delete and an insert.
   - A table built anew under its name (dropped and another made, or renamed over it) is one lake table, its columns
     matched by name; one moved to another schema is made again (DuckLake has no `SET SCHEMA`).
   - Lake columns are in the order they were made: an added one is last.
   - `views` is the registry's fifth table: a lake an earlier build made is refused by name.
   - Checked: `lake_ddl` (six versions, a kind or several of DDL each), each with rows inlined and in Parquet; every
     committed fixture history the applier reads, by steps and by `latest` from its first version, against the source.
   - Not in it: D12's partition proposal, a PR of its own (it needs nothing of this one).

   **D12's partition proposal as built (2026-12-22, its own PR).** 022 D5's rule, `PartitionTransforms`, checked against
   E7's functions (`test_backup_apply_partitions.cpp`). What differs, and why:
   - The size check counts: a DuckLake file holds one partition value, and the first and last partitions are open, so
     they may hold any number of values (integers 1, 2, 3 and then every id). `ProposePartitions` counts the distinct
     values the rows hold under each transform (one pass over the partition column, for a table whose listed row count
     times its row width is a quarter of `target_file_size` or more, or is not known) and takes the finest whose values average that quarter; when even the coarsest does
     not, none -- so a small partitioned table is not partitioned.
   - The size is the rows' as read, from a sample of 10,000: the listing has no page counts (`live_pages` is the scan's).
     Parquet's files are smaller, by a factor not known before they are written. A columnstore's row count is counted, not
     the listing's, which recovery does not bring up to date.
   - Boundaries the listing does not read (a `datetimeoffset(7)` with a 100 ns digit) propose nothing, and the reason says so.
   - A daily `date` is `epoch_day`, not the column itself: the same values, and still days should the column become a
     timestamp later.
   - The table made while small stays unpartitioned as it grows: DuckLake's `ALTER TABLE ... SET PARTITIONED BY` is the
     user's, as after creation.

   **A version whose aborted transactions are not known** (`fuzzy_status` / `status` 'unknown', accelerated database
   recovery, spec 090's PR): its tables lag as unrecoverable ones do, `unrecoverable := 'strict'` refusing the step. The doubt
   is the version's, not a table's, and the reason says so; the next full or differential whose log reads ends it. No
   fixture has such a version yet: spec 090's PR adds the state.

   **PR 2d as built, slice 1: `accumulate` / `retain` (2026-12-22).** D3's archive and DQ-49's schema rules, fixture
   `lake_modes`, `ducklake_apply_modes.test`. `keep_history` and `as_read` are parts 2 and 3, below. What
   the text above leaves open or has otherwise:
   - The modes are declarative, by name: `config` keeps a rule a name (`mode:<name>`), a call's over it. **A table
     never keeps less than before unless a call newly says so for the name it already has** (mirror < retain <
     accumulate; another retain rule counts as less). Of the rules, given or recorded, of its name at Q and its name
     before the step, the one that keeps more is taken; one that keeps more than the table does applies, one that keeps
     less only when it is not the recorded one and of the name before the step; else the table's own mode stays. A rule
     not followed gets a WARNING, once. A new table takes its name's rule. So a scheduled call can repeat its options
     through swaps and rotations; a rule that keeps less is recorded with the step that follows it.
   - `mirror` newly given for a name drops every lake table that had it before the step, one gone at the source too.
     Without it a gone table's lake table is never dropped.
   - A lake name held for good by an archive table (gone, or moved to another schema) makes the other table's `<name>__v2`,
     `__v3`, …, until a step finds its own free: `t` is applied through rotations `t` -> `t_old`. A name held by a table
     that lags, or by one that differs in case only, is a skip.
   - A rule for a table that appears later in the call is recorded unchecked: a mistyped retain column then gives the
     WARNING below.
   - The WARNING (D3) is given when a table is given an archive mode, whatever `step` is; it names `step := 'each'` as a
     way out under a coarser one, and `keep_history` since part 2.
   - The registry's `tables` gain `retain_column` (the lake's) and `retain_older_than`, its `columns` `lake_name` and
     `kept`; its version is 3, and one of version 2, made by a build of main between releases, is refused by name.
   - **An added column's default is not in the archived rows** (DQ-49 has SQL Server's backfill there): the listing gives
     no defaults, so an archived row has NULL, as has one deleted in the step that added the column.
   - Any row may be archived in the step that changes a column's type, by its old value. So the old column stays through the
     step's rows, `retain` judging by it; the archived rows' values are cast and the old column dropped after them; and
     "every kept row" (D5) is every row the lake holds, live ones too. Only a key's casts come before, for D7 to pair by.
   - A value converts when it comes back from the new type equal to itself (a decimal that rounds, `'007'` as
     an int do not). `mssql_backup_apply_plan` asks this of the lake as it is; a table an earlier step of the plan makes or
     alters is taken to convert, so a later step may add a `__v2` the plan did not list. A boolean's text, a string's instant, a nested type and a BLOB are not tried: `__v2`.
   - A sort or partitioning naming a column the lake keeps stays, so after a type change that kept the old column it
     names the old one, NULL in new rows: correct, but no longer of use to a reader; a call gives another only for a table
     made again.
   - A table of an archive mode moved to another schema keeps its lake table where it is.
   - A comparison's unmatched rows (D7) are archived under `retain` whatever their age, as D7 says. A table
     dropped at the source has every live row archived in that step, as a TRUNCATE's, whatever their age: back under its
     name in a later step, it is compared with none of them and its rows are added (DQ-49; review of #873). Dropped and
     made again within one step, it is D3's limit: compared by key, a row of the same key overwritten. A table no column of which tells rows apart (D7's reload) archives every live row at each
     comparison.
   - A table loaded ahead of its step (D11, a call cut short after its loads) holds rows of the source's future and no archive
     of its own: it is dropped and loaded again at Q, not compared, one whose name another object has at Q too.
   - A table built anew beside another and renamed over it (`t`, `t_new`), both followed: `t` is carried on, compared with
     Q, and `t_new`'s lake table dropped when it mirrors. If it keeps rows of its own both stay, and
     `tables_skipped` says so; if it has a column `_mssql_deleted_at` both stay too.
   - `retain` by a `datetime2(7)` read as TIMESTAMP_NS: a value outside 1677-2262 is NULL, so has no age, and its delete is
     applied; a WARNING says so when the rule is given. A negative `older_than` is refused.
   - A source column named `_mssql_deleted_at` dropped in the step that gives an archive mode is kept as
     `_mssql_deleted_at__v2`; a layout on a column the lake alone kept goes with it, back in `mirror`.
   - `retain`'s column is, under a new rule, the one it names; else the one with the recorded column id (a rename), else of
     its name (dropped and added again). With none, or no date there, a new rule is refused; a recorded one never fails a
     step: every deleted row is kept, as `accumulate` does, and a WARNING says so.
   - A promotion in place to REAL or DOUBLE from an integer or a decimal can round (D5 has it in place): in an archive mode
     it is made so when every value comes back exactly, else the column is `__v2`.
   - A table made again under its name in another case is carried on, unless a table at Q has the exact name; two that
     differ in case at the source stay two.

   **PR 2d as built, part 2: `keep_history` (2026-12-22).** D10's log, `backup_apply_history`,
   `ducklake_apply_history.test` over `lake_modes`: "as of" every earlier version from the live rows and the history equals
   the source, in `mirror` and `accumulate`. What D10 leaves open or has otherwise:
   - **The removed rows' values are the lake's own live rows**, logged before the step's statements touch them, so the
     history and the live rows add up. The values a column's DDL gives (its default, a cast) are no row change: not logged.
   - **`_mssql_cause` `drop`** (new): a table dropped at the source, or gone from the scope, logs every live row as deleted,
     before its lake table is dropped or archived. The history stays when its table goes; dropped by hand then, the
     registry forgets it at the next step.
   - **A comparison (D7) logs a row by every column the lake has a value of**, one widened or promoted in the step too:
     only one added in it is left out, and one of another type is told by its older value, compared in both
     types: a value the new one does not take, or rounds, is an update (review of #881). A value the type change itself
     altered cannot be told from an update there and is logged, so that no update is lost.
   - **"As of" across a type change reads both columns**: the older rows' values are in `x__v1`, NULL in `x`, so
     `coalesce(x, x__v1::<type>)` over the history (review of #881; the recipe in CLAUDE_FUNCTIONS.md).
   - **In a table with no key `_mssql_op` holds only as a multiset**: a slot a delete freed and an insert took reads as an
     update (D3's limit), and of rows with equal values which one was updated is not told. "As of" is right.
   - A table that lagged (D8) moves over several versions in one step, which its history has as one: a WARNING says so
     when it moves. `history_since` stays, as every version it was applied at is told.
   - **A table made again under the name of one dropped before goes on in its history**, as does the same object back: the
     rows it is loaded with are inserts. Any other first load logs nothing (no baseline).
   - **The history's current columns are named as the lake table's**; an older one of a name gives it up and becomes
     `<name>__v1`, `__v2`, … DQ-49's archive has it the other way (the newer is `__v2`), because there the kept column
     holds the archived rows' values in place; a query over the history and the live rows takes the same names in both.
     A type change is made in place only where the wider type holds every value; else a new column, the old one kept.
   - With a history, a type change in `mirror` that may round is not a promotion in place either: the preimage would be
     the rounded value. A column is dropped after the step's rows, so the preimages have it.
   - The list is declarative: given, it replaces the registry's (`config`, `keep_history:<name>`); a table goes on keeping
     its history under whatever name until a call takes the name it has off the list: one renamed since it was listed goes
     on under any other list, so a call repeated through a rotation is stable. `[]` turns every one off, renamed or not.
     A history turned off stays, and goes on when it is turned on again; `history_since`, the finish time
     from which it has no gap, is then that step's.
     A name taken off the list while its table lags (D8) is recorded with the value `left_on` instead of `true`: its
     history stays on until a step moves the table, whether that call gives the list again or none. With nothing to
     apply, only such a name may be missing from a list given, and one listed again is refused, as is any other table
     that would change.
   - The name is `<lake table>__history`, following the table's renames; one taken makes it `<lake table>__history__v2`, ….
     A source table of such a name keeps it when it was there first, else goes to `__v2` itself.
   - Tables with a history go where archive tables go: one moved to another schema keeps its lake table (a history cannot
     follow), one rebuilt beside and renamed over is carried on by comparison (`reload`), and where both have a history
     both histories stay, `tables_skipped` saying so.
   - A source column named as one of the history's own makes the table unreadable to `keep_history`: not applied, by name.
   - The WARNING at configuration is given for a table with a history only under a step coarser than every version: under
     `'each'` nothing is lost. An archive mode without a history has D3's under any step, now naming `keep_history`.
   - The histories are the applier's tables: another writer's rows or columns in one are a foreign write (D13).
   - The registry's version is 4: `tables` gain `history_table` and `history_since`, `history_columns` is new. One of
     an earlier version is refused by name.

   **PR 2d as built, part 3: `as_read`, lagging tables by P (2026-12-23).** `ducklake_apply_as_read.test`. No backup SQL
   Server wrote among the fixtures leaves a user table unrecoverable (every committed one asked, at every version), so the test damages copies of `open_tail` and `chain_fulls`: one log record of a table given
   an operation there is none of. What D2 and D8 leave open or have otherwise:
   - **A table read as it is is compared with Q at every step, not moved by the feed in between** (D2 had the feed, P and Q
     as read). Copies taken while a page split can hold a row twice: the lake has it once, and a change set that takes one
     of the two away would delete the live row. The price is one read of the table a step while it stays unrecoverable.
   - **Of a key the copies hold twice, one row is taken, of the lowest `_mssql_rid`**: an arbitrary one of the two, the
     old values or the new. A table with no key keeps both. Of a table read in doubt (`unknown`, below) too: one not
     clustered on its key can hold an aborted transaction's row of it beside the committed one (question 4 of #935's
     review). Keys are compared by their bytes: two spellings equal under the collation alone stay two until it heals.
   - Its columns, key and indexes are the copy's (`recovery := false`), its name the version's.
   - **A log version is not read as it is**: its pages are those of its full or differential, so the table lags under
     `as_read` too, until a full or differential. So does a table made in the tail, which has no copy.
   - **Healing needs no policy**: a table whose registry row says `as_read` is compared at the first version that recovers
     it under any `unrecoverable`. Under `skip` one still unrecoverable lags, its `as_read` kept.
   - A table the feed calls unrecoverable for P's sake alone is compared too, under every policy: it lagged before.
   - `unknown` (aborted transactions not known) is read under recovery, `fuzzy := 'ignore'`, in a log version too. The
     doubt being the version's, every table of it is compared, at that step and the next. No fixture has such a version, and
     damaging `adr_on`'s records made none; `ReadingOf` is unit-tested, and a build with every table forced into the state
     gave the source's rows over every committed history that opens without a secret.
   - `accumulate` / `retain` archive what healing removes, dirt included (D7), and a history logs it.
   - **What was read as it is stays marked** (review of #895): `tables.as_read` is the table's state now, cleared when it
     is put right. The version's `imports` row keeps `tables_as_read` (name, reason) and `tables_healed` (names), past the
     snapshot's expiry; the commit's `extra_info` has both when not empty, and the call's row returns them. A history's
     `_mssql_cause` is `as_read` for a comparison with the copy's rows and `as_read_healed` for the one that puts them
     right; either holds the source's own changes of the step too, not told apart from what the copy had otherwise. An archived row is told by its `_mssql_deleted_at`, the
     `backup_finish_date` of that `imports` row: whole seconds, so two versions finished in one second are told apart
     by a history alone. The registry's version is 5.
   - The tables that lag and move by the feed run after the step's others, by the version each holds; one compared instead
     has no P to hold.
   - A table the listing cannot describe because a catalog table was not recovered (a clustered columnstore's
     `syscsrowgroups`) is unrecoverable too, though its own pages are exact: `as_read` takes its copy, `strict` refuses.
   - `retain`'s new rule on a column the copy does not have yet (added in the tail) fails no step: every deleted row is kept
     until the next step has it.
   - The reason is the change feed's: with no P (a first load, a history break) it is `unrecoverable` alone.

9. DDL planner: events → DDL by mode (D5), the DuckLake profile's types (D6), the layout proposal (D12),
   the registry's columns and views — 6 d
10. Rows: the change set classified by key, equal updates dropped, TRUNCATE / SWITCH OUT first (by
    `_mssql_cause`), DELETE / archive + MERGE by key or `_mssql_rid` / `_mssql_old_rid`,
    `_mssql_deleted_at` (D3, D4), the modes and their changes, reloads, key changes and breaks (D7, by
    key or by values), the `unrecoverable` policy, `as_read`'s healing and the lagging tables' own Ps
    (D8, second review of #802); the promotion measurement of D5 — 8.5 d
11. `keep_history` (D10) — 2 d
12. Initial load (D11), both `initial_load` forms — 2 d
13. The oracle lane over the chains, with the four chain fixtures `generate.sh` does not make by
    default, checked on every version; the mode, evolution, key, failure and unrecoverable tests, the
    purge fixture's cases of the second review of #802 among them; the initial-load measurement that
    decides the export — 6 d

    In two PRs. The first, as built (2026-12-23): `test/backup/compare_apply.py`, called by `compare_rows.sh` for every
    chain of its `RECOVERY_CHAIN` and `LAKE_CHAIN`, the lane's parts chain and lake (a job of its own for the time: 2025's
    chain part took 37 of its 60 minutes before this).
    - `apply` applies the chain to three DuckLakes, each in a DuckDB of its own: `step := 'each'`, `step := 'latest'`,
      and every table in `accumulate` with `keep_history`. The first two end with equal tables (the route). The third's
      live rows equal the first's at every version, and its histories undone back to each version ("as of", by the backup
      sets after it) give the first's tables there, over the columns that are the same column then and at the end; a
      table live there with no history fails, and the ones gone by the end are counted. Each lake's own tables, columns
      and types are checked against its registry, which the comparisons go by.
    - `version` compares the first lake's snapshot of a version with the database RESTOREd to it, the one
      `compare_rows.py` has just compared the reader with: the same tables, the same columns, the same rows, and
      each column of the type `TYPE mssql` reads (json, a VARIANT in the lake, alone is another). The other
      two lakes are compared with RESTORE through the first.
    - The chains are all of the lane's: spec 090's and `chain` in the one; in the other `load`,
      `columnstore_rebuild`, `schema_changes`, `history_break`, `lob_changes`, `switch_in` and the five `lake_*`
      fixtures, of which `generate.sh` now makes the last nine too by default on every version (`lake_identity`'s json
      table on 2025 alone).
    - A table a step skips fails the lane unless a list in the script names it; the lists name nine tables, all of the
      lake in `accumulate`, which their own column names or a table renamed over another leave out.
    - The oracle build links DuckLake beside httpfs (`MSSQL_TEST_DUCKLAKE`), their vcpkg manifests merged as `ci.yml`'s
      build merges them.

    The second, as built (2026-12-23):
    - `test/backup/apply_kill.py` (`make test-ducklake-kill`, a CI step): runs killed (SIGKILL) at any moment over the
      whole history and run again, with a table's load in its own commit and in its step's; no commit is lost, no version
      applied twice, and every version equals an undisturbed run's.
    - `ducklake_apply_compaction.test`: files merged, inlined rows flushed and a partitioning altered beside every step.
      It found that a step reading inlined rows a flush had just dropped failed instead of being retried (D13). Two
      appliers at once have had a test since PR 2a.
    - The fixture `lake_keys` and `ducklake_apply_keys.test`: keys that are nullable, folded or padded by a collation,
      finer than the lake's type, swapped or chained between rows in one step, a key column changed, a heap's and a
      columnstore's rows; in mirror, accumulate and retain, step by step and in one, inlined and in files. Equal to
      RESTORE on 2017-2025; the lane's twelfth lake chain.
    - `compare_apply.py` excuses a table only at the versions whose step skipped it, and fails for a table whose history
      began anew unless a list names it (review of #903).
    - The initial load is 1.7 times a plain `COPY`: no export ([measured/T13-initial-load.md](measured/T13-initial-load.md)).

**PR 3 — maintenance**

14. `mssql_backup_cleanup_old_files`, the oldest file needed in `mssql_backup_import_status`; the registry's unused
    `imports.expired` goes

**PR 4 - 6 (owner, 2026-12-24), in this order, before PR 3:**

- PR 4: `schema_only`, and the lake's layout kept (§ The lake's own settings and place);
- PR 5: `parent_schema`;
- PR 6: modes by pattern, the computed column's WARNING, the 58 schema changes as a fixture of the lane.

**Across PRs**

15. Docs: README, `DATAMODEL.md` (the import flow and its diagram), `CLAUDE_FUNCTIONS.md`, CLAUDE.md,
    CHANGELOG — 2 d

**Total ≈ 68–71 days** (PR 1 29.5–32.5 over four PRs, PR 2 32.5, PR 3 4 as first costed, docs 2), on top of 090's chain
mode (spec 090 D12: ≈ 28–29 d with C5 and C6, #808; files-as-base costed 22–24 d). PR 2 does not wait for chain mode: on fulls and differentials it
mirrors at the differentials' cadence, and log backups join as versions when chain mode lands, with no
change to the applier. For comparison, the 2026-11-05 draft costed 41.5 d here, and mssql-ducklake's 022–024 117 d (PR #56 at
`7a1b80a`; 025 not costed).

## Open points (the owner's)

1. Whether mssql-ducklake's PRs #56 and #57 are closed with a pointer here.

Decided (owner, 2026-12-17): `initial_load` defaults to `'per_table'` (D11); `keep_history` is in v1
(D10). Decided (owner, 2026-12-18): D3's two refinements of DQ-49 (review of #802): a delete an
`accumulate` / `retain` table keeps leaves the row archived (`_mssql_deleted_at`), out of every later
match; and an update whose key changed is applied as a delete and an insert, so `accumulate` keeps the
old-key version.

## Risks

- **The side connection** inside a running statement has no precedent in this extension (DuckLake and
  duckdb-iceberg use worker connections). Session settings are not inherited, so the applier passes the
  `mssql_*` session values it needs. Prototyped first (task 8).
- **Keyless tables are costly on moves**: a heap REBUILD, a shrink, or a CCI's tuple mover rewrites that
  lake table's moved rows (D4 (c)). It is correct, named in a WARNING, and avoided by a unique key at the
  source.
- **`accumulate` / `retain` can lose a row deleted and replaced inside one step** (D3's limit): a key
  deleted and inserted again, a heap slot an insert reuses. Named in a WARNING when configured;
  `keep_history` keeps the row. A string key changed only in case or trailing spaces archives its old
  spelling (D3).
- **Value pairing** reads every row of the rowgroups that appeared and went; a REORGANIZE of a large
  partition is a large step.
- **Real-world coverage** rests on 090's guards. A TDE log tail is refused (087 E10), and its tables
  fall under `unrecoverable` (090 D3, D7). A database with RCSI, ADR or snapshot isolation is not caught
  at all: its version tags are unmeasured, and its tables are recovered and reported as recovered. Until
  090's guards land, the applier can only say so: in the docs, and in a WARNING when it can see the
  setting in the backup (to be located; 090 names a boot-page flag).
- **DuckLake behaviours the applier rests on**, checked at `08089b16` in task 7
  ([measured/T7-ducklake.md](measured/T7-ducklake.md)):
  - the promotion rule (D5);
  - the conflict rule and the snapshot log's change kinds (D13);
  - `MERGE`, `DELETE` and `UPDATE` over inlined, Parquet and mixed rows. DuckLake's data inlining is
    left at its default: the reason 022 D6 turned it off, deletes by page, is gone;
  - VARIANT's tags and GEOMETRY's CRS (D6).

  Any of these may change with the pin, so the test build carries them as SQL tests (task 7) and runs
  them on every bump.

## References

- DQ-47, DQ-48, DQ-49, DQ-52, DQ-53 ([decisions.md](../085-backup-reader-core/decisions.md));
  [files-as-base.md](../090-backup-tail-recovery/files-as-base.md); E25
  (`../085-backup-reader-core/research/experiments/E25-log-chain.md`).
- 085 D6, D8, D9, D17; 088 D3, D7, A4, acceptance 8; 090 D3, D7, D9, D10, chain mode; spec 077 W1
  (`IsRoundTripExactForKey`).
- mssql-ducklake PR #56 (`7a1b80a`): 022 D3 (types), D5 (partitioning), D8 (provenance); PR #57: 025.
- DuckLake at mssql-ducklake's pin `dcf71031`: `DL/storage/ducklake_merge_into.cpp`,
  `DL/storage/ducklake_table_entry.cpp:956-967,1463-1506`, `DL/common/ducklake_types.cpp`,
  `DL/functions/ducklake_set_commit_message.cpp`. At the test pin `08089b16`:
  `DL/storage/ducklake_transaction_state.cpp:228-371` (conflicts),
  `DL/functions/ducklake_snapshots.cpp:95-136` (change kinds), `DL/common/ducklake_types.cpp:202-203`;
  task 7's checks ([measured/T7-ducklake.md](measured/T7-ducklake.md)).
- Iceberg (checked 2026-12-17): duckdb.org/docs/2.0/core_extensions/iceberg/writing_to_iceberg;
  duckdb.org/2026/05/29/new-iceberg-features; unitycatalog.io/docs/how-to/iceberg-rest;
  learn.microsoft.com/en-us/fabric/onelake/table-apis/iceberg-table-apis-get-started.
