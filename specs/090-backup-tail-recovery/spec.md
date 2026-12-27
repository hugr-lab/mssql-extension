# Spec 090: redo and undo of a backup's own log tail

Status: **PR 1 (restore mode for a full) merged** as #724, 2026-12-04; **PR 2 (DDL in the tail) merged** as #738, 2026-12-06; **PR 3 (a differential, D11) merged** as #743, 2026-12-08; **PR 4** merged: 4a (undo by key) #773, 4b (ROW) #785, 4c (PAGE) #797 with #800, and its columnstore part #767 and #799 (2026-12-17) (§ PR plan below); draft of 2026-11-05. **Chain mode** (log backups as versions, D12) planned 2026-12-18 as PR 5's parts C0-C6 (§ PR plan): C0 is #808, C1 #810. **Revised by DQ-52** (2026-12-03, [files-as-base.md](files-as-base.md)): restore mode is the engine, extended over log backups (chain mode), so "never a chain of log backups" below no longer holds; lake mode (D4, D5, tasks 6–7, the lake parts of tasks 2, 3, 8 and 10, acceptance 3) is dropped, and with it the dependency on 089's lake mode. Depends on 085 (page store, log-tail reader) and 089 (lake
mode, `base`, the changed set). Series overview: `../README.md`. Markers and source abbreviations as
in 085; the owner's decisions as DQ-nn ([decisions.md](../085-backup-reader-core/decisions.md)).

## Problem

A full backup is fuzzy: pages are copied while the database changes, and RESTORE replays the backup's
log tail, redo then undo (W§9). Without that, a reader shows the database as of `CheckpointLSN`, dirty
reads included (E3§2): 0.2–0.4 % of the rows of busy tables differ at moderate load, 1–2 % under heavy
load, up to 12–20 % of an append-only heap; uncommitted work of open transactions is visible; torn
page splits show a row twice or not at all (E3§3).

**The owner's decision (R§4, 2026-11-05): no dirt in restored data.** Uncommitted work is deferred to
the next file, and the next file must restore exactly. For a loaded differential, **variant 1**:
tail transactions whose pages the file lacks are skipped whole, the affected pages are tracked as
stale, and the next file heals them.

E6 met it in Python on three loaded full backups and the differentials after them: 17 tables, LOBs
included, exact against RESTORE after every full and after every file that follows a fuzzy one, and
dirt-free at every file (E6 short answer). This spec builds that engine in the reader and surfaces it
through the scan and the incremental API. It replays only a backup's **own** tail, never a chain of
log backups (R§8 phase 4 stays out).

## Two modes

- **Restore mode**: the reader holds every base page, because it has the full (alone, or with its
  differential through `diff :=`). The result is what `RESTORE … WITH RECOVERY` gives: redo the last
  file's tail, then undo the transactions open at its `LastLSN`.
  - A full alone: exact on E6's F, F2 and F3 (0 differences, 8,457 differing keys without it).
  - A full with its differential: the page store is the overlay (085 D12) and the tail is the
    differential's. RESTORE redoes the full's tail first (`WITH NORECOVERY`: redo, no undo, W§9),
    then lays the differential over it and recovers with the differential's tail. The reader can skip
    the full's redo and get the same pages: every page that redo would change after the full's DCM
    reset is replaced by the differential's copy (the DCM is cleared at the start of a full, E6§2), and
    every record before the reset is already in the page copies (pass 1 reads pages as of the first
    checkpoint, E3§2). This matches E6's oracle run (D2 and D5 exact once the missing base pages were supplied, E6§3.4) — **inferred, to
    verify** (task 5).
- **Lake mode**: the reader has one file and the importer's `base` (089 D10), not the pages the lake
  was built from. Exact after a full; after a loaded differential, dirt-free and possibly stale, healed
  by the next file (E6§3.2).

## Decisions

- **D1 — repeat history, then undo (E6§6.1).** Redo every tail record newer than its page copy, for
  committed, aborted **and** open transactions, compensation records included; then undo the
  transactions open at `LastLSN` from their logged images. Skipping the open transactions instead
  (E3's prototype) left 7,519 dirty keys and broke a split (E6§5).

- **D2 — seven row operations and the PFS byte, nothing LOB-specific (E6§5,** which counts them
  as "8 operations plus the PFS byte"; its table, like `wal.py`'s `ROW_OPS`, has seven plus PFS). LOB fragments are records
  on TEXT_MIX / TEXT_TREE pages, changed by the same operations; whole-value updates, `.WRITE` and
  appends all redid exactly. Only data and LOB contexts of the user tables' base rowsets are redone;
  NC-index and interior pages, MODIFY_HEADER, SET_BITS, SET_FREE_SPACE, IAM / GAM / DCM records and the
  delta records are ignored. *Amended by PR 2 (D10)*: pass 1 redoes the catalog's base tables the same way, the
  IAM pages' bits (SET_BITS in LCX_IAM) and sysallocunits' ROOT_CHANGE (a hobt's root, first page or first IAM
  page, which no MODIFY_ROW sets: 4 of ddl_window's 262 allocation units were short of them against RESTORE's
  `sys.system_internals_allocation_units`; its layout, the same on 2019, 2022 and 2025: @48 u32 the field, @64
  u32 + @68 u16 the row's auid, @72 the new page pointer, @80 the old, @88 u32 the field's offset in the record).
  *Amended by PR 4b / 4c (E26)*: a ROW / PAGE rowset's records are redone in their ROW form, and PAGE compression adds an
  eighth operation (opcode 0x14), `LOP_COMPRESSION_INFO` (no transaction, slot -1, a 52-byte fixed part): `Compress_Page` and
  `Copy_CompressionInfo` set the page's CI, `Reset_PageModCnt` changes nothing a reader reads.
  *Amended by D12* (chain mode): a bulk-operation page's layout (FORMAT_PAGE in context 0x1d) and a page's header
  (MODIFY_HEADER, any offset, C2a), and the boot page's row (C4's first PR), are redone too.

- **D3 — recovery is on by default** (once spec 090 is done, owner 2026-12-03; and only when the whole-file
  refusals -- a tail not read whole, a TDE log, a differential before PR 3 -- fall back per table to 085's page state
  under `fuzzy`, as a guarded table does, so that no backup readable today stops being read by default: review of
  #724). `mssql_backup_scan(…, recovery := true)` returns what RESTORE
  returns; `recovery := false` returns 085's page state with its fuzzy status. A table recovery cannot
  cover (D7, the guards) falls back to 085's page state under the `fuzzy` policy: rows and a warning
  under `'warn'`, refused under `'error'`. The importer passes `'error'`, so that such a table comes back
  `unrecoverable`, never silently read; what is then done with it is D7's `unrecoverable :=` policy. Reason: the owner's
  rule, and an oracle that is RESTORE. Browsing takes the same default, `recovery := true` with 085
  D11's `fuzzy := 'warn'` (DQ-13, accepted).

- **D4 — variant 1 for loaded differentials (owner).** `loaded_diff := 'skip'` (default) or
  `'partial'` (E6's main variant: fewer stale keys, but rows twice and torn LOBs until the next file),
  offered as a non-default option and documented (DQ-17, accepted). mssql-ducklake's import option
  of the same name passes it through (023 D1).
  Keeping raw record bytes per row to make a loaded differential exact on its own is not done (owner:
  it roughly doubles storage).

- **D5 — pending pages are resolved with allocation first (E6§4).** The rule order below; the
  inference is "absent means unchanged since the image", not "committed".

- **D6 — files are ordered by `CheckpointLSN`** (E6§6.5). *Amended by D12*: log backups are ordered by continuity
  (FirstLSN = the previous LastLSN). Enforced by chain mode's continuity check (D12) and by 089's applier, its step 1
  (DQ-53, which retired 089's chain check).

- **D7 — what the engine does not cover is judged per table, never by refusing the file by default (owner,
  2026-11-28).** Recovery either makes a table exact (restore mode, a lake-mode full) or dirt-free (a loaded
  differential), or the table is `unrecoverable`, with the reason. A columnstore table follows the same rule as
  any table, with no refusal of its own: what the engine covers of it is recovered (the extension below), and
  the rest is `unrecoverable` like an uncovered rowstore table.

  The owner's words: "не отказывал во всем файле, возможно режим strict когда отказываем". The importer's
  option, `unrecoverable :=` (mssql-ducklake 023, passed through like `loaded_diff`), decides what happens to
  such a table:
  - **`'skip'` (default).** The file is imported, and the table is not advanced by it. It keeps its previous
    state in the lake, is absent on a first import, and is named with its reason in the import's report. A
    later file that recovers it heals it. Nothing is dirty. The cost is that the snapshot holds that table one
    file behind the others, which the report says.
  - **`'as_read'`.** The table is imported as the copy holds it (085's page state, D11's `dirty` / `stale`)
    and marked so in the report: dirt the user asked for.
  - **`'strict'`.** The importer refuses the file, naming every such table. That was the rule before
    2026-11-28.

  DQ-07's columnstore refusal was superseded the same day: read the utmost, the importer judges. Browsing
  (`recovery := false`) reads every table whatever its state, with D11's status.

- **D8 — the page-state model is the reader's.** A page under recovery is its 96-byte header plus a
  slot list of record bytes (E6 `PageState`); its serialisation (versioned, checksummed) is the pending
  image format. Rebuilt pages join the page store as page sources like any other; the decoders above
  do not know a page was rebuilt. *Amended for PR 4c (E26, review of #771)*:
  - **The state.** A PAGE-compressed page's state is its header, its latest CI and its records in ROW form.
  - **The flag.** The header's typeFlagBits 0x80 follows the state. It is set when a `COMPRESSION_INFO` gives the page
    its first CI, and it tells the render to encode the records against the CI.
  - **The render.** The state is rendered where redo renders a page today (`RecoveredPage::Render`: at the end, or a
    bucket at a time by page). Where a page is rendered more than once (the heap path renders a handed page again),
    the rendered bytes are kept rather than encoded twice. A render that does not fit a page makes the unit
    unrecoverable by name.
  - **The pending image.** For such a page, the pending image this D names is its rendered form: the PAGE form and its
    CI. A reader of the image so needs no ROW-form state; the uncompressed pages' images keep the state's form.

- **D9 — the recovery state is buffer-managed (085 D17).** The page states of the tail's pages (D8),
  the per-AU key index of undo, the transaction table and the pending images grow with the tail and
  with what its open transactions touched (12 % of E6's small database). They live in buffer-managed
  storage, so they are counted against `memory_limit` and spill to `temp_directory`. A page state is
  pinned only while redo or undo applies a record to it, an AU's key index only while undo searches
  that AU, and a pending image only until `mssql_backup_pending_pages` returns it. `max_memory` and
  `max_threads` (085 D17) are accepted by every function that recovers (§ Surface), and the call that
  recovers first bounds what recovery pins and its per-record buffers, within the reservations' half
  of its `max_memory`, by 085 D17's rule (wait, then refuse by name). When the temp space runs out
  (`max_temp_directory_size`), DuckDB throws (085 D17) and the file is refused by name, naming the
  table under recovery, the pages it holds and the setting: never a crash. The recovered state kept in
  the `OpenedBackup` (§ Surface) counts in that cache entry's estimated memory and is evicted with it;
  an evicted state costs a second recovery, never a wrong answer. *Amended for PR 4c*: a PAGE page's state can hold many times
  a page's bytes, since its records are in ROW form. On `p_c` it was about twice; a dictionary symbol standing for a
  long value expands far more. The state is accounted by the bytes it holds (`RecoveredPage::MemoryBytes`, per
  record), as every state is. The by-page path is chosen on an estimate of 24 KB a changed page (`PAGE_STATE_BYTES`,
  backup_opened.cpp), which 4c takes up for a PAGE unit: built as a fixed twice that (`PAGED_PAGE_STATE_BYTES`, the
  ratio p_c measured), not each copy's ROW-form size, which would mean reading the pages before choosing.

- **D10 — DDL in the tail is recovered, in the committed schema (owner, 2026-12-03).** A table whose schema
  changed while the backup ran is recovered too: in the schema it has at `LastLSN` when the DDL transaction
  committed, in its old one when it rolled back or stayed open. Recovery first decides which DDL committed in the
  tail and so which catalog form each table takes, then recovers its rows in that form. The schema changes it finds
  are visible in a table function of their own (what changed in each table's schema: a `recovery :=` form of
  `mssql_backup_schema_changes`, the copy's catalog against the recovered one, or a sibling), so that the importer
  applies them before it loads the rows. The owner's words: "нужно восстанавливать таблицы схема которых была
  изменена … в итоговой схеме если транзакция изменения схемы была закомичена", and "изменения должны появится в
  отдельном представлении (табличной функции) что бы понять как изменилась схема таблицы и применить ее перед
  загрузкой данных в ducklake". Until it is built, D7's guard stands (PR 1): such a table is `unrecoverable`.
  *What the schema changes compare* (owner, 2026-12-03, review of #724): one backup's `schema_changes(…, recovery :=
  true)` is its copy's catalog against the recovered one -- what its tail's committed DDL changed, a view of that tail,
  not a state the importer holds (the copy's catalog is no state of the database: its pages were copied at different
  LSNs). The importer compares states: two backups' recovered catalogs (the previous one the lake was loaded from
  against this one), the two-state form, each state recovered; acceptance: PR 2's `ddl_window` listing against the
  server's catalog before and after.

- **Row counts (owner, 2026-12-19; measured on 2019, 2022 and 2025).** Under recovery a table's `row_count` is
  RESTORE's (`sys.partitions`), not the catalog's as copied. SQL Server keeps a rowset's count in memory and writes it
  into its sysrowsets row (rcrows, offset 31) at a checkpoint: a LOP_COUNT_DELTA of kind 1 (@48), the rowset at @56 and
  the count itself at @80 -- not a delta -- at the row offset @88 (kind 0 is sysallocunits' page counters, 2
  sysrscols', 3 another unit's pages). Between checkpoints no record holds the count: RESTORE counts the rows the row
  records insert and delete, and a LOP_HOBT_DELTA (0x8c: the rowset at @24, kind @32, 2 the rows, at @40) logs the rows
  an operation wrote as page images (a REBUILD's, a TABLOCK load's). So:
  - pass 1 redoes a kind-1 COUNT_DELTA as the MODIFY_ROW of eight bytes it is and notes, by rowset, the LSN of the
    last record that set its count (a COUNT_DELTA, its sysrowsets row inserted, the row changed where its count is:
    `row_count_base`; not a change by a transaction open at LastLSN, which undo reverts), and sums the HOBT_DELTA
    rows after it (`rows_logged`; a transaction's open at LastLSN taken back from the count it is in, or left out; a
    rollback logs the opposite HOBT_DELTA -- measured on 2025, a TABLOCK load of 1,000 rows rolled back after a
    checkpoint: +1000, then -1000 --, so one that ended counts as logged). HOBT_DELTA records come among the log map's
    allocation records. The base and the counts stand only where pass 1 recovered sysrowsets (not given up, guarded
    or read as copied: `RecoveredBackup::row_counts`), and a kind-1 COUNT_DELTA in a transaction is passed over;
  - a table's recovery counts, by in-row unit, the rows its records insert and delete after its rowset's base
    (`row_delta`): one an INSERT_ROWS, a DELETE_ROWS or a MARK_AS_GHOST of a heap's or a clustered index's page, unless
    the record says it changes no count (bit 0x80 of byte 60, below); the inserts of a transaction that only moves rows to another page
    count nothing -- a split's, and SwapPage and MoveRowsLeft (DBCC SHRINKFILE, REORGANIZE), which log one insert of a
    page's rows and no delete (2026-12-22: a log backup taken inside a shrink listed 468 - 1,046 rows too many of
    150,000, 2019 and 2025; `IsRowMoveBegin`); each record undone takes its rows back, whether counted or in the count a checkpoint wrote while its
    transaction ran;
  - the listing's `row_count` is the final catalog's rcrows plus both (`RecoveredRowCount`), for a table recovery
    covers; a clustered columnstore's its rowgroups', the rows its OPEN / CLOSED delta stores gained since added and
    its delete bitmaps' new tuples taken off, one a record (2026-12-24: 800 listed for 1,000, 102,400 for 101,376).
    A delete bitmap keeps the tuples of rowgroups a REORGANIZE replaced, and counts them, until the server drops the
    tombstones (5,200 for 5,600, 2017 and 2025): with such rowgroups in a partition its bitmap's records are read, the
    live rowgroups' tuples counted (`LiveDeletedRows`; the review of #922). A table recovery does not cover (one of a
    file backup, `pa_merged`) has its bitmap read as copied, but in a log version, whose copy is its base's: no count.
    2017 logs no count of the bitmap when it deletes the dropped rowgroups' tuples, so the catalog's sum can be below 0
    until those deletes are added (500 rows less 1,000): only the sum after them is judged, and one below 0, a
    rowstore's too, is listed as no count (NULL), as is a table whose recovery needs a page that cannot be read. Fixture `chain_tombstones`. Compared with the live rowgroups'
    `total_rows - deleted_rows`, not sys.partitions, which counts tombstones up to 2022 and, after a RESTORE, on 2025
    (9,980 for 4,990). Pass 1's bases and logged rows are in the redo stage (C2b),
    and so is a base set by a transaction open at the stage's LastLSN, decided again at each later LastLSN: a later
    version resumed over the stage reads the transaction's end, not its records (review of #827, roborev 3045;
    test_backup_recovery's RowCountBaseStageChecks, the base the same resumed as read whole; test_backup_log_version
    compares the bases and logged rows of every split of `chain` and `bulk_logged`);
  - bit 0x80 of byte 60 of a row record: it changes no count (2026-12-22; measured on 2017, 2019, 2022 and 2025, the
    same records on each). On an INSERT ... SELECT's rows after its first page, which it logs one by one under FULL
    recovery too and counts in a HOBT_DELTA at its end (5,615 of 6,000, 1,963 of 2,000, 312 of 500); on a forwarded
    record inserted (its stub stays the row); on a stub deleted (its forwarded record's delete, without the bit, is the
    row's); and on the compensation of each, which logs no image to tell it by. Until then the counts were told by the
    records' types and the compensations by undo-next LSNs: a load's rows were counted twice (11,615 listed for 6,000),
    and an open load's taken back uncounted (-5,615). Fixture `bulk_rows`.

  Not yet: a partition's `rows` in `partitions`, an indexed view's `row_count` and an attached table's cardinality stay the catalog's.
  Checked: the fixtures' recovered tables (restore mode, differentials, every log version of `chain` and
  `bulk_logged`) list the rows they read; a rolled-back TABLOCK load and REBUILD equal RESTORE's (2025); RESTORE's
  `sys.dm_db_partition_stats` in the oracle lane (`compare_rows.py --recovery`), and locally on 2025 for `chain`'s
  full and differentials, `tail_window`, `undo_keys` and `ddl_window`.

- **D11 — navigate the log, never copy the backup (owner, 2026-12-06; revises D8's stored page states and D9).**
  Recovery keeps in memory what tells it where to read, not what the backup already holds: no copy of a page, no
  recovered page kept for a table nobody reads, no index of a table's rows. Built lazily, buffer-managed, spilling
  to `temp_directory` (085 D17).
  - *Positions* (fresh review of the log reader, 2026-12-06, measured): each MQTL stream of a file holds one VLF, its
    blocks contiguous -- block id k at (k - the stream's first id) x 512 (13 streams, 332 blocks, no exception) --,
    so a record's position is its LSN (VLF, block, slot) through a run table, one row per stream: VLF, first block
    id, family, data-set offset, length. A block is self-contained (parity is its own sectors', records never cross
    blocks); a re-read checks its header's VLF, id and size against the run. The checks that need a block's
    neighbours -- each block following the one before, a zero header ending a stream, the record LastLSN follows --
    are the first pass's alone. Today the tail is read three times for one recovered backup (D11's status, pass 1,
    pass 2): the first pass builds the log map, the fuzzy summary and the transaction table at once.
  - *The log map*, built by one sequential pass over the tail at the first recovered use of an opened backup (no
    record bytes kept): the transaction table (each transaction's begin and end, its outcome -- committed, rolled
    back, open at LastLSN --, whether it is a page split, and an open one's undo-next after its last compensation
    record: ARIES's rule); for each allocation unit the tail's log blocks holding its records (ranges of block
    positions in the tail stream) and their count; and the allocation state pass 1 recovers whole, as PR 2 does --
    the catalog's base tables, the IAM bits, the PFS bytes, each page's last FORMAT_PAGE (owner, LSN, rowless). The
    catalog is small and every table's description needs it.
  - *A table's plan*, made when a statement first binds the table under recovery: its units' blocks read, in order,
    their records alone applied over the pages they touch (copies as base) -- redo, then the undo of the open
    transactions' records of these units, the rows a split moved found among the same records --, the guards judged
    (recovered, or unrecoverable with why, before any row is returned). What is kept is navigation: per page, the
    positions of the records that change it (block, offset) and the undo actions resolved onto it (which record's
    image, which slot). The page states of the pass are transient: spilled while it runs (D9's arena, scoped to one
    table), dropped after it. A plan is kept in the opened backup's cache, evictable (a second plan costs a re-read,
    never a wrong answer). *Revised by steps 1.4 and 1.5b (below), for this bullet, The scan, Cost and the plan and
    block cache of Storage forms:* they describe step 1.4, dropped. No positions and no cache of decoded log blocks
    are kept; a table is recovered whole when a statement reads it (its units' records read once, in log order,
    through the log map), its pages held while it reads (`SpilledPages`), and the entry keeps its verdict.
  - *The scan* reads each page as copied, then its records from the plan through a cache of decoded tail blocks
    (DuckDB's external file cache below it), applies them, and stages the rows: redo per page, as ARIES's physiological
    redo is, and in parallel as the scan's units already are. A recovered page is never stored.
  - *Cost*: the tail's blocks of a table are read twice -- for its plan, then by its scans (the block cache and the
    file cache serve the second over a remote file) --, and a hot table reads most of the tail; tables never read
    are never recovered. Memory: the log map (a few bytes per block per unit, a record per transaction), the plans
    of the tables read (a position per record), and one table's transient pages while its plan is made.
  - *Storage forms* (owner, 2026-12-06: compressed and encrypted backups from the start). A position is an offset
    in the tail's decoded stream (LogTailReader's spans: the MQTL streams' data in file order), whatever the file
    holds; a read at it goes through the family's `RandomAccess`, the layer the page reads use:
    - a plain file: read at the offset (a remote one through DuckDB's file system and its external file cache);
    - a compressed container (XPRESS, ZSTD) or an encrypted one (087: AES under the content key the
      `mssql_backup_key` secret gives, then decoded): `ContainerStream` locates the container block holding the
      offset from its marks (097: one per 256 KiB walked, a thread's last block kept, `PlaceByStride` where the
      sums prove the blocks one size) and decrypts and decodes that block. A random read costs a container block,
      so the log map records, per unit, the tail's ranges as data-set offsets, the container marks over the tail
      are kept from its sequential pass (a later read seeks without a walk), a plan reads its blocks in offset
      order, and the scan takes a page's records through a cache of decoded log blocks (buffer-managed, LRU)
      shared by its tasks. An encrypted backup's later reads need its key as the first did: the statement's
      secret is required again (087's `RequireBackupKeySecret`), as for its page reads;
    - a TDE database's log: its blocks are encrypted under the DEK (087 D9) and not decrypted yet (E10) -- recovery
      stays refused by name; a log block decrypts on its own once E10 lands, so the positions hold unchanged;
    - a striped set: measured 2026-12-06 (2022, the load workload backed up to two files -- a full, a compressed
      full, a log backup): the log **is** split across the families, in units that do not follow block boundaries
      -- VLF 56's blocks 416-544 in the first file, 544-784 in the second, 784 back in the first --, with padding
      sectors ('@' then spaces) between them and a block in both files (1144: its first 9 KiB in one, whole in the
      other). The reader takes the first family's streams only, so such a tail is not read: its tables' status is
      NULL with a WARNING, `fuzzy := 'error'` and `recovery := true` refuse by name -- nothing silently wrong (a
      striped tail of three records, the committed fixtures', fits the first family). The layout is an experiment
      of its own, against `fn_dump_dblog` over the set (which blocks the server reads from where); D11's positions
      name the family for it. Until then a striped set's tail stays refused. *Read since spec 101 part 4 (2026-12-19,
      its E2): 64 KB units dealt in turn from the first family in each VLF, every family's MSTL blocks naming the VLFs'
      ranges, the log put back by that rule (`StripedLog`); the 'padding sectors' above are the log's own. D11's
      positions do not name the family: they are offsets in that striped address space (`OpenedHeaders::LogStream()`),
      and `LogRuns`, `ReadLogBlockAt` and `MapRecordCursor` read it as they read one file's.*
    Acceptance adds an encrypted, compressed backup taken under the load fixture's workload (its full and its
    differential), equal to RESTORE; a striped one with the experiment above.
  - *Chain mode* (DQ-52) takes the same shape: a log map per log backup, a table's plan across the chain. Owner,
    2026-12-07: a folder opened as a history keeps time travel under recovery -- every version recovered from its own
    log: a full from its tail, a differential from its tail over the overlay (PR 3), a log backup's version from its
    base's tail and the log backups up to it read as one log (RESTORE ... WITH NORECOVERY of each, RECOVERY at the
    last: the transactions open at that version's LastLSN alone undone). Each version's tables recovered on demand
    from its files' maps, nothing re-read that a version already read (the opened file per file). *Revised by step
    1.5b and D12's C2b:* a table is recovered at each statement that reads it, along its version's path; what is
    kept is each file's log map and each version's pass-1 stage.
  - Measured tails (2026-12-06): fuzzy_full 25,514 records over 658 pages and 15 tables, load_full (2022) 22,308
    over 2,097 pages and 8 tables, ddl_window 1,886 over 160 pages and 19 tables: 11-39 records a touched page.
  - *Built so far* (PR 3, 2026-12-06): step 1.1, the runs and a record read again at its LSN (every record of tails
    2017-2025, plain, XPRESS, ZSTD, an encrypted container); 1.2, the log map built by D11's status pass (one read of
    the tail; fuzzy_full's map 28 KB, 2017's load_xpress 1.1 MB for 105k records); 1.3a, recovery fed through the map
    -- both passes equal to the passes over the whole tail; 1.3c, the switch: pass 1 through the map, each table
    recovered alone at its first bind (its pages over the catalog stage's, cached per table), the listings honest, the
    index of a whole table replaced by the moves the tail's splits log -- equal to RESTORE on every set and pair of
    2019, 2022 and 2025. Still materialised: a recovered table's pages, and no spill yet (1.5).
  - *Step 1.4, tried and dropped (2026-12-06, measured).* A recovered table's pages kept as recipes (each page's copy,
    then the LSNs of the records redone and the undo actions resolved onto it) and made again at each read of a page,
    the records read again through a cache of decoded log blocks (32 MiB). Equal to RESTORE, but on long_tail (below:
    a 256 MB tail, one hot clustered table of 6,124 pages changed 286 times each) the recipes held 45 MB -- the pages
    50 MB -- and a scan read 2.86 M log blocks for 3.5 M records: 9.1 s where the rendered pages took 0.003 s (11.1 s
    against 1.7 s with the plan), the blocks from the OS's page cache; from a remote file, millions of requests. A
    page's records are spread across the tail, a scan reads in page order: redo per page at the read is random I/O.
    Reverted; so is B (a plan redoing only undo's pages, the rest at the scan), which would do the same for more pages.
  - *Step 1.5, agreed with the owner (2026-12-06/07; terabyte backups of busy databases; with 097's session):* each
    block of a table's tail is read once, in log order, and only what a statement asks for is kept, only while it
    reads.
    - 1.5a -- `mssql_backup_transaction_records` as the tail's scanner, user-facing: a filter on the table, its
      allocation units or a page pushed into the read (the log map's spans of those units read alone, joined so a block
      they share is read once); `record BLOB`, the raw record, copied only when selected; only the columns selected
      computed.
    - 1.5b -- a table's recovery holds what it must, not every page the tail changed, its pages in DuckDB's
      buffer-managed memory (`SpilledPages`: the buffer manager's blocks, evicted to `temp_directory` under
      `memory_limit`, ZSTD-compressed by DuckDB) while a statement reads it; the entry keeps its verdict alone. The path
      is chosen by the table's size: the pages the tail changed (the summary's, by unit) at 24 KB of state each --
      - within an eighth of the memory limit, redo in log order on the heap: no copy of the records;
      - past it, redo by page: the records redo needs kept in buckets by page (`PageSpill`, `RecoverySpill`: staged a
        little on the heap, then the buffer manager's blocks), each bucket streamed back once a block at a time over its
        pages' states, in LSN order, each page redone once over its copy and handed to the store; only the pages undo
        may reach (the open transactions' records' pages, those their splits moved rows to) kept on the heap for it.
        The buckets are as many as keep one bucket's pages' states within a sixteenth of the memory limit: a page's
        record count costs nothing (review: a bucket read whole would hold a row updated ten million times). A page
        that does not fit is named at the end, in key order, as the heap's are. The same pages and verdicts as the
        heap's path: every recovery unit test runs both, so does `fuzz_backup_recovery` (it found four divergences, all
        fixed: a unit's redo stops where it was given up in the log, its cause is the earliest in the log, a record of
        one unit on another unit's page -- or one of no unit -- gives its unit up rather than writing its row there,
        checked before a state is made from the copy, in both paths; and a copy of no bytes); the second review's, both
        paths: every unit that changed a page with no base is judged, not the first alone (the heap's path let a second
        unit escape too). The CI lane `make test-backup-by-page` (`MSSQL_TEST_BACKUP_BY_PAGE=1`) runs the backup SQL
        tests through it. Not the same, by design: a unit given up in a later bucket at an earlier LSN had its records
        past that point redone in the earlier buckets -- its pages are taken back, as the heap's are not kept, but its
        `redone` count is larger (a table read as copied either way). Under a memory limit too small for a block per
        bucket (some 64 MB of last blocks at 128 MB and 175,000 changed pages) each bucket's last block is read back
        from `temp_directory` at every append to it: slow, not wrong.
      Measured on long_tail (2022): a 2 GB tail, its hot table (2.06 M rows, 13.5 M records, 65,667 changed pages) at
      a 2 GB memory limit recovered by page in 15.8 s (13 buckets, 1.3 GB of them evicted to `temp_directory`) where
      1.5b's LRU took 37.6 s; 13.5 s at 8 GB. Its peak footprint, 3.4 GB at the 2 GB limit, is the open's: the fuzzy
      summary's build reaches 2.1 GB before recovery starts (as at 1.5b), its freed memory still the process's while
      the buckets fill DuckDB's pool to the limit. A 256 MB tail read over S3 at 20 ms: the hot table's scans 1.0 s at
      4 GB (the heap's path), 5.7-9 s at 600 MB (by page: the buckets evict DuckDB's file cache, the backup read again).
    - Tried and dropped, measured:
      - an LRU of page states parked past a budget (1.5b's first form): a hot table's records touch its pages at
        random, so past the budget every record parked one page and took another back -- under memory pressure from the
        disk: 82 s where 1.2 s;
      - a cache of the whole tail (`cached_log`, the owner's idea of 2026-12-07, 1.5c): it held 1.5 times the tail;
        with memory to spare DuckDB's external file cache already serves a second read, so it gained nothing (1.03 s
        both ways over S3); under memory pressure its evictions made the recovery 82 s against 1.2 s.
    - The fuzzy summary within the limit (owner 2026-12-08, after the owner's question of a probabilistic structure):
      it held a change per page and transaction -- 698 MB of the 2 GB tail, 2.1 GB to build past a 2 GB limit,
      about 14 M pairs, as many as its row records, so no folding helps. A Bloom filter cannot say D11's status (it
      compares LSNs, and a false positive would read a consistent table stale, refused under fuzzy := 'error'), but
      no pair is needed: every rule is one on a record (a finished transaction shows on a page when a record of it
      there is newer than the copy, an open one when one is no newer, a rolled-back one with records on both sides).
      So the summary keeps the transactions, the pages laid out, each unit's IAM pages and an estimate of its pages
      (HyperLogLog, the recovery's choice of path); a table's status reads its units' records again through the log
      map (`ShowingOf`), holding its pages' copy states, in passes past a sixteenth of the memory limit; an IAM page's
      changes made whole (extents freed and set again), a rolled-back transaction's pairs by page. Equal to the pairs'
      rules (kept as `test/cpp/backup/fuzzy_reference.hpp`) over every committed sample, the 2019-2025 sets under
      load and long_tail, and in `fuzz_backup_log`. `mssql_backup_transactions`' `tables.pages` dropped (owner: the
      record listing gives each record's page). Measured on the 2 GB tail at a 2 GB limit: a listing's status 3.8 s
      and 155 MB peak (12 s, 2.29 GB before), the hot table recovered 5.8 s and 2.39 GB (15.0 s, 3.68 GB), the
      transactions' tables 3.2 s and 155 MB (10.3 s, 2.29 GB); over S3 at 20 ms faster too (a listing's status 2.7 s
      against 4.3 s at 600 MB).
    - Review of #748 (after its merge): the passes' page estimate is bounded by the unit's row changes, counted
      (`FuzzySummary::Unit::row_changes`; the sketch's hash can be inverted -- crafted page ids estimated 1e14 pages,
      about 4e8 passes at the 16 MB floor); a listing works out a chunk's tables' units in one `ShowingOf`
      (`FuzzinessMemo::Prefetch`: one table's at a time read a block holding twenty tables' records twenty times); the
      status's second read failing is the tail's failure, WARNING and NULL in a listing, refused or said in a scan, not
      an error with no function's name -- but a file that changed under the statement (`FileChangedError`) is an
      error named with the function whatever the mode, as everywhere in the reader, in the status's page copies
      (`CopyOf`: read as Pending, it was kept for the entry's life) and the partitioning tables' read too (review of
      #755); an allocation
      alone names no unit (`set_iam_pages`: its records were read for a status that learns nothing); the summary's
      bytes kept as they grow. `after_checkpoint` (`mssql_backup_info`'s counts): extents set after CheckpointLSN by a
      transaction that changed any row count as its change after it, where the pairs asked for a row change on the
      same page -- wider, so the database level never says consistent where they said otherwise (no workload measured
      sets extents after the checkpoint and writes no row after it); `fuzz_backup_log` holds it to the pairs' rule (a
      superset) and the row operations equal, and cuts at a LastLSN among the records.
    - Still: 097's in-order read-ahead on a table's spans; the table's records' copy by page is as large as its share of the tail (under memory pressure it
      evicts DuckDB's file cache: 96 S3 requests where 1, at 600 MB, when the hot table was redone by page).

- **D12 — chain mode: log backups as versions, recovered as one log (owner, 2026-12-18; DQ-52,
  [files-as-base.md](files-as-base.md)).**
  - *Versions.* Every log backup a base reaches (below) is a version of the history. Its state is its base's, plus
    the log backups from the base to it read as one log: redo to its LastLSN, then the transactions open there
    undone (RESTORE ... WITH NORECOVERY along the path, WITH RECOVERY at the end).
  - *A version's base and path, by LSN on its recovery fork* (C1, #810; review of #808). Dates choose nothing.
    - The base is the full or differential version with the highest LastLSN at or below the log backup's
      LastLSN, of the same recovery fork (`RecoveryForkID`) and the same database (`FamilyGUID`). A differential
      is a version only over its own full (`DifferentialBaseGUID`, as before), so the base is a full, or a full
      and its differential.
    - The path is walked back from the log backup by continuity: the step before a log backup is the regular
      (not copy-only) log backup of its fork whose LastLSN is its FirstLSN. The walk stops at the first log
      backup that begins at or below the base's LastLSN; what the base already holds is read once (*One record
      stream*, below).
    - A hole (no log backup of the fork ends where the walk's front begins) leaves the log backup out, named. No
      farther base reaches it either: a continuous path from a farther base passes the nearer one's LastLSN. A
      differential or a full past the hole is a base again (files-as-base § The chain's cases).
    - A copy-only full is a state, so the log backups after it take it as their base when it is the nearest:
      RESTORE takes a copy-only full with the log backups that follow it. A differential still finds its own full
      by its GUID.
    - A copy-only log backup is a version of its own, never on another's path: its range overlaps the next
      regular one's.
    - A full restored over its database (`history_break`) starts a recovery fork. The log backup that spans the
      fork point (`HasForkPoint`) is left out, named, and the log backups after it take only a base of the new
      fork, never the older fork's full, whose LSNs they overlap. Until a full or a differential of the new fork
      is among the files, they are left out, named. RESTORE could cross the fork from the restored full through
      the spanning log backup (`FirstRecoveryForkID`); that is not done.
    - A log backup that holds no record (FirstLSN not below its LastLSN) is a version, and no other's step.
    - Versions are numbered by finish, then LastLSN, then CheckpointLSN as the last tie-break, a data state first
      on a full tie. A path follows continuity alone: a log backup's CheckpointLSN can equal its base's (E25 §1),
      so it places no log backup on a path (acceptance 4). D6 is the data backups' chain order, not the numbering.
    - A tail-log backup (`NO_TRUNCATE`, `NORECOVERY`) is a log backup like any other: its range continues the
      chain, and it is a version. One taken from a damaged database (HEADERONLY's `IsDamaged`,
      `HasIncompleteMetaData`) may lack metadata. The reader does not decode those flags yet, so today such a
      backup is a version like the others. C4 adds one to `chain` and maps the flags: it is read where it equals
      RESTORE, and refused by name where it does not.
  - *Version numbers* are places among the versions of the files listed now. A log backup among the files takes
    its place by finish and moves the versions after it. A refresh, and a file added or removed (C6), renumber
    them too. So a stored number is no lasting name of a state, and neither is a time: a backup that arrives late,
    retention (C6), C2a (log versions chosen by time) and C5 (a time a point) all move what one names. The backups
    themselves are its lasting name (a log version's, its own log backup's set GUID, as the catalog keys it), as
    `snapshot_version` keeps its version by them across a refresh. The history came after
    0.3.0, so C1's log versions renumber no released history (review of #810).
  - *One database; files that come and go* (C1).
    - A history keeps one database: at its first read the newest full's, after that the one it has. A refresh
      never switches it, so a stray file cannot, and it fails naming the database when none of its fulls is
      left. A backup of another database is left out, named.
    - A file that does not read as a backup (one still being written or copied in) is left out, named, and read
      again at the next refresh. So is one a backup is being written over (`WITH INIT` / `FORMAT` keep the older
      backup's end until they finish; measured 2026-12-23 on 2022): its SSET's date is not its trailer's
      BackupStartDate, as it is, to the second, in every finished backup measured (1,600 sets of 2017 - 2025).
      The file's size and times tell nothing: the server allocates it near its final size at once, and both stood
      still for 12 s of a 14 s backup. Two things are not seen here (C6): a hole left by a copy written out of
      order, and a file kept by its size and time (a refresh, the opened-file cache) that a backup began to
      overwrite without moving either.
      A glob's file that fails to open and is no longer listed is dropped; a file named
      outright that fails to open still fails.
    - Whether a file is gone is decided by a fresh listing, never by an existence check (httpfs answers
      "absent" on any error), and an interrupt is never "gone".
  - *Until C2a* a log version is listed (`mssql_backup_snapshots`: `backup_type` `log`, `log_files` its path) and
    refused by name when read; the default version and `AT (TIMESTAMP)` choose among the data versions.
  - *One record stream.* The base's tail and the log backups are one stream of records in LSN order. Where two
    files hold the same records, they are taken once: the first log backup overlaps the base's tail, and each log
    backup starts at the previous one's LastLSN. A file is read as D11 reads a tail.
    - A log backup can end between any two records: a Copy_CompressionInfo and the move after it, a split's moves.
      Recovery's state per record (`tail_ci_`, the held moves, each page's layout and owner) therefore runs on
      across files and is never reset at a file's end (097, 2026-12-18).
  - *Each version's plan from its own catalog.* A version's catalog is pass 1's over its stream (PR 2: the
    catalog's base tables redone as rows, the model read again from the redone pages). Its rows' plan is that
    catalog's (`PlanRecovery`).
    - A unit in an earlier version's plan and not in this one's keeps its pages' layout and owner, since another
      unit can take those pages (`laid_out_at`, `owner`).
    - A clustered columnstore's rowsets come and go across a chain (a delta store made, a delete bitmap at its
      first delete, a TOMBSTONE's delta store dropped), so they too are each version's own.
  - *Built over the previous version (C2b; review of #808).* No table's pages are kept across statements: D11's step
    1.5b holds a recovered table's pages only while a statement reads them, and the entry keeps its verdict alone.
    What a version takes over from the one before it is smaller. Below, V+1 is the version whose log backup begins
    at V's LastLSN (the next on V's path), not the version numbered after V.
    - Within one base only: V+1's path is V's plus V+1's log backup. A log backup past a newer full or
      differential takes that one as its base (the nearest, above) and is recovered from it, not over V. Both give
      the same state (E25 §1), and the nearer base reads less.
    - Kept per file: its log map, made once by its status pass and kept in the file's entry of the opened-file
      cache (with its header and page index), shared by every version whose path holds the file.
    - Kept per version, two stages:
      - its redo stage: pass 1's state at its LastLSN before its undo -- the catalog's base tables' pages, the IAM
        bits, the PFS bytes, each page's last FORMAT_PAGE, the transaction table, and the state that runs on across
        files (`tail_ci_`, the held moves: a catalog page splits too, and 2017's catalog is compressed);
      - its recovered stage (`RecoveredBackup`): the redo stage with the transactions open at its end undone. Its
        tables lie over it.
    - V+1 copies V's redo stage and redoes its own log backup over the copy, which is V+1's redo stage; its undo
      runs over another copy, which is its recovered stage. V's stages stay as they were. A transaction open at
      V+1's end may have begun several log backups back: its records are read back through the log maps of the
      files that hold them, from its first LSN on (the oldest such is W), as D11 reads records again at their LSN.
      No copy of them is kept across versions (097, 2026-12-18). *Revised by C2b (owner, 2026-12-19): pass 1's held
      records -- the open transactions' catalog rows, PFS bytes and IAM bits -- are kept in the redo stage, those of
      a transaction that ended since dropped as the next version loads it: the log maps are kept by unit, not by
      transaction, so reading them back from W would read the files from W again at every version. A table's rows
      keep nothing (they read the whole path at each statement).*
    - The stages are reserved (085 D17) and evictable, as the opened file's entries are; C6 drops them too. A
      version whose predecessor's redo stage is gone is built over the nearest redo stage kept on its path, else
      from its base. *Revised by C2b (as built, below; review of #820): a stage is not reserved against the heap but
      lives in DuckDB's buffer-managed blocks, which the buffer manager evicts to `temp_directory` under
      `memory_limit`; the version's entry holds only their list. It goes when its entry is let go -- out of the
      opened-file cache (evicted, or dropped by C6's TTL check) and no later entry's base (a log entry holds the
      version below it) --, and the next version on its path is then built over the nearest stage still kept below
      it, else from its base. C6 drops nothing of a stage on its own.*
    - *As built (C2b).* The record loop and what is done at LastLSN are two steps (`RecoveryRun`: `Redo`, then
      `Finish`); the redo stage is the state between them, written out (`Save`) into DuckDB's buffer-managed blocks
      (`SpilledBytes`), which the buffer manager evicts to `temp_directory` under `memory_limit` -- not the heap
      (owner, 2026-12-19); the entry holds only their list. No thread of its own: it is written and read on the
      statement's. A log version keeps its own; a data version keeps none (the first log version over it reads its
      tail, once). A version's pass 1 loads the nearest stage kept on its path below it (`Load`) and reads only the
      log backups after that version (`RecoveryInput::Cursor`'s first file; a backup set, spec 101):
      - each page's layout (owner, `laid_out_at`, rowless) is not in the stage: it is the loading version's merged
        map's, as a run through a map always takes it;
      - the held records, `unundoable_` and `unbegun_` of a transaction that ended since are dropped, and the units
        held for are those of the records kept; a split's move and a page's kept CI, noted only for a unit an open
        transaction holds, are kept from the unit's first held record on -- the earlier version's run noted them from
        its own first, which a transaction that ended since can make earlier (each is written with its LSN);
      - a unit given up stays given up, and so does everything else the loop gathers (the PFS bits, the pages laid
        out, the guarded units changed, the split moves).
      A stage is not resumed from -- the next one down is, or the whole path is read -- when it is another plan's (a
      print of the plan heads it), when it does not read (a format error, or evicted blocks that cannot be pinned or
      read back), or when a later log backup carries a page whose copy decided something the stage keeps: that copy
      is where the whole path's redo goes on from (D1), and what the stage did over the older one would stay. A page
      is carried when a later data section maps its extent, whatever its unit there holds (a page, a pad, a zero unit:
      every page of every mapped extent, review of #820). Decided from a copy (review of #820):
      - state of the page (`pages`), a page with no base (`unbased_`), an IAM page laid out (`laid_out_iam`);
      - a decision taken from the page's copy with no state of it kept (`copies_read_`): a unit given up on a copy that
        does not read or on an IAM record's page that is not an IAM page, a record passed over on a copy of another
        unit or a MODIFY_HEADER's copy that does not read, a split's PAGE-form moves read against the copy's CI;
      - liveness: the PFS and GAM intervals the run fetched pages as live through (`pfs_read_`, `gam_read_`), refused
        when a later log backup carries the interval's PFS, GAM or SGAM page.

      Nor is a stage resumed from when a data file was added after it under the id of an earlier file of the path (spec
      101 E16): its run read the earlier file's pages, which the version does not.

      A stage is passed over too when the set of carried pages cannot be built or reserved, and so is every stage
      below it when the set was not built whole (each needs a superset): the whole path is read.

      After a log backup of a BULK_LOGGED window -- whose data section carries its extents and its interval's
      allocation pages (E25) -- a stage below it whose run fetched a page of that interval is therefore passed over,
      and pass 1 reads the path from the base, or from a stage at or past that log backup. Its own and the later
      versions' stages are resumed from as before. A stage that cannot be kept (no memory, no room in
      `temp_directory`, the heap's `bad_alloc`) is not: the version recovers all the same (review of C2b).
      A pass split at any file equals the pass over the whole path (pass 1 and the rows' pass, on `chain`'s c00-c02
      -- T1 open across two log backups, undone -- and on `bulk_logged`), and every version of `chain` read in path
      order equals the same version built from its base, all 16 and their 11 tables, row for row with each row's
      place.
    - A TDE database's stage holds plaintext (its catalog pages, its held records), and so may `temp_directory`, as
      step 1.5b's pages and DuckDB's own spilled data do. The stage lives in the version's entry, reached only
      through an open that asks every level of the chain for its keys (`RequireKeysHeld`, through `base_`), so a DEK
      rotated along the path is asked for before the stage is used (097, 2026-12-19).
    - A table is recovered for each statement that reads it, as step 1.5b recovers one: over its copies (its base's,
      and the extent stores', below), its units' records along the whole path, read once in log order through each
      file's log map, then the transactions open at the version's end undone; its pages held while the statement
      reads them. A transaction open at V's end that commits in V+1 is redone and never undone. So V+1's pass 1
      reads no earlier file again but for undo, and a table read at V+1 reads its share of the whole path, at each
      statement.
    - A copy-only log version is built over the regular version whose LastLSN is its FirstLSN when the two share a
      base, else from its base along its path. No version is built over it.
    - "Exact as copied" (`KeepsFromRecovery`) is judged over the whole path: a guarded unit that no record of the
      path touches is read as copied. A unit guarded at V for more than its records stays guarded.
  - *A log backup's own pages.* Under BULK_LOGGED, a log backup carries the extents its bulk operations changed
    since the previous log backup (HEADERONLY `HasBulkLoggedData`; E25 §5), each page as the backup copied it.
    They make a page store of its own.
    - They are copies, as a data backup's pages are, and D1 applies to them (review of #808). A page's starting
      copy is the one with the highest page LSN among its base's copy and the stores of the log backups on the
      path, its own log backup's included -- the outermost layer's, each copied after the layers below it (as
      built: the store over its base, its own copy winning). Redo then applies the records newer than that copy,
      the same log backup's included. A page in no store starts from its base's copy, as before.
    - A copy's page LSN is taken to be at most its log backup's LastLSN (the log backed up past the extents'
      copy), or the store would hold changes past its version. C2a checks it on every page of the store as it takes
      their layouts (`ChainMap`), and a copy past it fails its version by name.
    - The store is read for any unit (a columnstore's LOB unit included), and says which pages it supplied.
    - *As built (C2a), measured on bulk_logged's bl_log_bulk (2022):* its data section (MSDA / MQDA) is laid out
      as a data backup's pass, one 64 KB group an extent, zero units where a page is not -- 113 data pages of the
      two loaded tables and their GAM interval's allocation pages (file header, PFS, GAM, SGAM, DIFF_MAP, ML_MAP);
      its extents are its ML_MAP's, so its passes are mapped by their headers (`OpenPagesOptions::log_extents`)
      and it is a page layer over its base's, as a differential's pages are over its full's (its own win; at or
      below its LastLSN, every copy's m_lsn, measured; no record of its log lies above one).
    - No record of its log touches those data pages (no FORMAT_PAGE, no row operation: minimal logging), so the copy
      is their layout (097, 2026-12-18): their unit the one the page's header names, at its m_lsn, unless a later
      record lays them out again (`OpenedBackup::ChainMap`), and they are that unit's laid-out pages
      (RecoveredPages::formatted): a unit made in the window has its IAM page laid out there, its chain ending
      before them. "As copied" (KeepsFromRecovery) reads through the layered store, so a unit the store supplies
      reads at the store's state.
    - A transaction open at the version's end that wrote such pages cannot be undone (no record of its rows): a unit
      it allocated for (its allocation records carry it: `LogMap::allocating`) whose carried pages lie at or after its
      BEGIN is unrecoverable, named (097; the review of C2a narrowed it from any open transaction) -- unless its undo
      drops the unit from the catalog, the table then not in the version's. A page of a carried extent older than its
      log backup's FirstLSN is a page the bulk operation did not write: read as carried, not taken as a layout. A
      fixture of a log backup taken during a bulk load (C4) checks the rule.
    - No point inside such a log backup exists: SQL Server refuses STOPAT there.
  - *What redo applies beyond D2* (C0, measured on E25's chain, 2022, log backups t1-t5):
    - `MODIFY_HEADER`, 1,304 records.
      - 1,298 of them change a page's previous / next page pointers (header offsets 8 and 16, six bytes), in
        contexts LCX_HEAP, LCX_INDEX_LEAF and LCX_INDEX_INTERIOR. *Revised by C2a (owner, 2026-12-18): every
        MODIFY_HEADER is redone, at its offset (u16 @56 of its 62-byte fixed part, its second element the bytes
        after), on a page recovery holds -- a page with no state and no copy (an index's, one freed) is passed over,
        no row read from it --, so a header field that is not listed here is right too: the chain fixture's DBCC
        SHRINKFILE (089's c05, 2025) logs offsets 1 (a moved page's old place made type 0x13), 8, 14 (pminlen) and 16.
        The render sets the slot count, the free counts and the LSN after.* No reader needs the links: a unit's data
        and index pages come through its IAM chain, never through these links. Two readers do follow links, and
        neither needs these records. One is the IAM walk (`backup_iam.cpp`), over IAM pages: no MODIFY_HEADER of them is
        in the chain. The other is sysallocunits' leaf chain (`backup_system_tables.cpp`): under recovery it is
        followed only while each page is a level-0 data page of sysallocunits' own unit, it ends at the first that is
        not, and when it lists other pages than the IAM chain the rows are read through the IAM (review of #738).
      - 6 change the type (offset 1, one byte) of a page laid out as a bulk-operation page, to data (5 records)
        or index (1). Such a page is laid out by a FORMAT_PAGE in context 0x1d: 88 bytes, with no image. All 18
        such records and these 6 are `t_new`'s clustered unit, from t2's 1,500 INSERT_ROWS (E25 §5 counted the
        18 with CREATE INDEX's images; they carry none). They are redone (C2a): the 0x1d FORMAT_PAGE lays the page
        out as an empty data page, its rows are inserted in its unit's context, and the MODIFY_HEADER sets its type
        (`IsRedoneRecord`). The chain fixture's c12 brings such a load; until then built records test it.
    - The boot page: MODIFY_ROW on its one row, at offsets 36, 324, 336, 500, 524 and 744 (checkpoint LSNs and
      counters). None of these is a field the reader reads: the version (+4), the name (+52, its length +308),
      the compatibility level (+314), the collation (+392), the family GUID (+408) and `firstSysIndexes` (+516).
      They are to be redone as a row of one slot all the same, so an ALTER DATABASE that changes a read field is
      right -- not in C2a: the boot page stays as copied until a fixture changes a read field (a rename, a
      compatibility level; with C4's), since a wrong redo there would fail every recovery. (E25 §5 lists boot-page
      updates among the records that change no table's page.)
      *As built (C4's first PR, owner 2026-12-19, measured on 2022 and 2025):* until then every log version after an
      ALTER DATABASE that changed a read field was refused: EnsureTables checked the base's boot page -- a log backup
      carries no copy of 1:9 -- against the log backup's trailer, which records the name, level and collation at its
      end ("the boot page and the backup set's trailer disagree", measured for SET COMPATIBILITY_LEVEL and COLLATE; a
      rename meets the same check, its first field, not measured alone). The records: MODIFY_ROW on 1:9, slot 0, allocation unit 99 << 16 (`BOOT_PAGE_UNIT`, the
      allocation pages' unit too), in contexts 0x14 LCX_BOOT_PAGE (an ALTER DATABASE's, in its transaction, and some
      with none), 0x17 LCX_BOOT_PAGE_CKPT (a checkpoint's, offsets 336 and 500) and 0x0d LCX_OBJECT_ID (offset 736, the
      next object id); a rename writes the name at 52 (its 256 bytes) and its length at 308, a level 314 (one byte), a
      collation 392 (four), SINGLE_USER a status bit at 36. Pass 1 plans the boot page as a heap's unit of one slot
      (PlanCatalogRecovery), its records -- whatever their context (`IsBootPageRecord`) -- read among the log map's
      allocation records (its unit's spans are the PFS pages', the whole log's) and redone as a heap's MODIFY_ROW, an
      open transaction's undone from its before images; the final catalog reads the page as redone. Of the unit's
      records only the boot page's row is planned (review of #824): a PFS, GAM, SGAM, map or file header record
      naming 99 << 16 is no planned unit's, and a MODIFY_ROW on 1:9 naming another unit, or no slot, gives the boot
      page up by name (not seen). For a log version
      the check moves there: the recovered boot page against the version's own trailer, a disagreement a FormatError
      naming the boot page's failure when redo had one. A data version keeps EnsureTables' check on its copy (a
      field changed while a full ran is not measured; a follow-up: check the redone page for a data version when
      recovery is asked for, review of #824). Checked by the `boot_change` fixture (a level, a name, a collation,
      then the name and the level back, a log backup after each): the records and offsets measured on 2022 and 2025,
      its five versions equal to RESTORE there, and compared in the oracle lane on 2017 - 2025 (compare_rows.sh's
      RECOVERY_CHAIN, the first log versions the lane compares; equal on all four); each version's recovered boot
      page holds its trailer's level, name and collation (test_backup_log_version). A rename is measured after a
      level change, not alone.
    - `FILE_HDR_MODIFY` (the file's size): not redone. The size is a lower bound that the liveness rule does not
      stop at.
    - GAM / SGAM `SET_BITS`: not redone. Liveness takes a page's recovered PFS byte first (`PageStore::IsLive`),
      and a unit's extents come through its IAM chain, which pass 1 redoes. The lane (C4) checks this.
    - *As built (C4a, 2026-12-20):* the census is taken again on every version by the oracle lane
      (`census_log_kinds.py` over every set of the version's fixtures) against `test/backup/log_record_kinds.txt`,
      which lists each kind met -- operation, context, and the boot page's row apart (`on 1:9`) -- with what the
      redo does with it: `RecordKindOf` (`backup_recovery.hpp`), the redo loop's one choice, which
      `test_backup_recovery` checks line by line. A kind not listed fails the lane. 77 kinds on the committed
      fixtures (2025); the lane's first run (#830) found two more on 2017 - 2025, in its load and fuzzy fixtures, both
      passed over: DELETE_SPLIT in LCX_INDEX_INTERIOR (an index's interior split) and MODIFY_ROW in LCX_SCHEMA_VERSION
      (D2's ignored context). TDE's encryption scan's kinds (spec 101 part 5, #829; measured on tde_tail, whose key the
      lane does not hold) are listed too: ENCRYPT_PAGE in nine contexts, passed over, and FORMAT_PAGE in
      LCX_ENCRYPT_UNALLOC_PAGE, which names allocation unit 0 -- no table's -- and would refuse a planned unit. Two the
      census above did not list, both passed over:
      - `MODIFY_ROW` in LCX_IAM: an IAM page's header row (slot 0, the single-page slots) or its bitmap (slot 1)
        rewritten whole -- DBCC SHRINKFILE (`chain_c05`) and ALTER DATABASE COLLATE (`bc_log_collation`). Not
        redone: a unit's pages there come from the pages the tail laid out and the PFS bytes; the versions after
        both compare equal to RESTORE in the lane (2022, 2025 measured locally). *Revised 2026-12-22: wrong for
        the shrink. An IAM page SHRINKFILE moves lists pages the log does not touch, and their rows were lost with no
        error (`versioned_chain`, 2022's k_page and 2025's h_lob; `chain_c05`'s shrink touched every page). Such a
        page's FORMAT_PAGE says the page before it in its chain (@52), the first page it maps (@68) and its number in
        the chain (@76): every IAM page laid out in the log is made from it, and its rows, bits and links are redone
        over it as over a copy (until then its chain ended before it). A table on several data files, or past 4 GB,
        has a chain of such pages: their links are LCX_IAM MODIFY_HEADERs of six bytes at the header's offsets 8 and
        16, and a chain's new first page is given the single pages of the one that leaves (a MODIFY_ROW of slot 0,
        offset 46, 48 bytes; `iam_moves`, 2017 - 2025). A page of the table's own rows
        may be freed and laid out again as its IAM page (2017): the catalog's state of it is read, not the table's.*
      - `SET_BITS` in LCX_PFS: bit 3 of a PFS byte (the page holds ghost records; measured on `chain_c05`: u16 @48
        the first bit counted from the record's start, every one `32 + 8n + 3`), not the allocated bit liveness
        reads.
    - Interior and nonclustered pages: their FORMAT_PAGE is noted (owner, LSN, `rowless`), as passes 1-2 note it
      today; the page is not laid out, and its rows are not redone. The scan reads base rowsets' leaf pages.
    - DIFF_MAP and ML_MAP pages (contexts 0x18 and 0x19), `CLEAR_GAM_BITS` among their records: not read.
    - Passed over as D2 passes them: `INSYSXACT`, `SET_FREE_SPACE` (a PFS byte's free-space bits; liveness reads
      only its allocation bit), `COUNT_DELTA`, `HOBT_DELTA`. `BULK_EXT_ALLOCATION` and `CREATE_ALLOCCHAIN` change
      allocation bookkeeping only, under the GAM rule above.
    - `ROOT_CHANGE`: sysallocunits' only, as PR 2 applies it (`RootChangeAsModify`).
  - *The watermark.* Every recovered state carries W: the lower of its LastLSN (or stop point) and the first LSN
    of the oldest transaction open there (E25 §4, files-as-base). It is `RecoveredBackup::watermark`: 089's PR 1a
    adds it for restore mode, and chain mode fills it for log versions.
  - *A point in time (C5; owner, 2026-12-18).* `AT (TIMESTAMP => t)` is the state `RESTORE ... WITH STOPAT = t`
    gives, where the history's files can give it. `snapshot_time` follows it, as the default's `AT (TIMESTAMP)`.
    - The fork is that of the last version finished by t, as today; with none, an error, as today.
    - *The stop, as RESTORE finds it* (measured for C5 on SQL Server 2017, 2019, 2022 and 2025: 140 restores of 140
      at a commit's own time, 87 of 87 at times holding several commits and rollbacks of concurrent sessions). t is a
      `datetime`: the nearest 1/300 s. In LSN order, the first BEGIN_XACT, COMMIT_XACT or ABORT_XACT whose time is t
      or later stops it, and is left out -- unless it is a COMMIT_XACT at exactly t, which is kept, and the redo stops
      after it. So a transaction that began before t and commits at t is kept when its commit is the first record of
      that 1/300 s; one that began and committed within it, or a second commit in it, is not. The times are the
      server's local time as the record carries it (`u32` 1/300 s, `i32` days since 1900: BEGIN_XACT @40, the other
      two @24), as STOPAT and the history's own times are. (Until C5 this text said "the first commit later than t".)
    - It is looked for in the log backups of the history, not in the data backups' tails, on the path the state is
      read by; one that finished more than an hour before t is not asked (its records are earlier; the hour is a
      clock set back at the end of daylight saving time).
    - The base is the full or differential version of the fork with the highest LastLSN among those finished before
      t's second. A finish has no fraction, so one finished in t's own second may end past t: those are asked next,
      the earliest first, and one that does end past t is read with a WARNING (RESTORE: 4335).
    - Redo runs from the base up to the stop and the transactions open there are undone: the log version of the log
      backup holding the stop, read with the stop for its LastLSN (`HistoryVersion::stop`, `LogStep::stop`,
      `BackupSetHeader::whole_last_lsn`), so W, the undo and the log functions follow it. A stop at the log backup's
      first record or past its last is the version before it or its own.
    - No stop in the log backups a base reaches (t past the last of them, a hole before the stop): the last version
      finished by t, and a WARNING when it finished in an earlier second than t: the database may have changed after
      it (review of #808), as RESTORE leaves the database restoring for a STOPAT past the end of the log.
      `'infinity'` asks for the latest and is given it with no WARNING. t before every version: an error, as today.
    - A stop inside a log backup with bulk-logged data is refused by name, with the versions before and after it
      (RESTORE: 4341). Where every record of it is before t its own version is read, which RESTORE refuses too when t
      is before the backup's end.
    - Read under recovery only, as log versions are: without it the last full or differential finished by t, as
      before C5. A bound of the change functions given as a time stays the last full or differential version finished by it.
    - A catalog keeps the states of the last 4 points read, beside its versions'.
    - *A change of meaning:* on a history with log backups, `AT (TIMESTAMP => t)` and `snapshot_time` become the
      state at t, where until C5 they were the last version finished by t. So a version's own `snapshot_time`, whole seconds, given as
      t names a state up to a second before that version: `AT (VERSION)` names the version.
    - `AT (VERSION)` and 089's snapshots stay one per file.
  - *A backup folder as a catalog (C6; owner, 2026-12-18).* A folder (a glob over it) attached once with `history
    true` stays a catalog while backups are added and removed, fulls included. 089's importer names its files
    and needs none of this.
    - The default version is the head, the last version in order (`Latest()`, as today; the log versions among
      them from C2a), unless `snapshot_version` / `snapshot_time` choose another: kept by its backups, and when
      they are gone the latest, with a WARNING, as today.
    - Nothing watches the folder. Each version's state records its last access. At a transaction's first touch of
      the catalog (its first bind; below), when the last check is older than the TTL:
      - every version's state untouched for longer than the TTL is dropped, the head's included: its catalog and
        its stages (C2b), built again at its next read. A state a transaction reading it holds stays until no such
        transaction is open, as today. The files' entries in the opened-file cache (header, page index, log map)
        stay the ObjectCache's, evicted under memory as today; a file the listing no longer holds is let go. The
        pages are DuckDB's buffer pool's and file cache's, which evict them on their own;
      - the folder is listed again, as a refresh lists it: new or changed files' headers read, gone files out,
        bases and paths worked out again by C1's rules.
      Between checks a statement lists nothing. This replaces "a version read stays loaded while the history has
      it" (085 PR 4c-2) for a `history true` ATTACH. An idle catalog thus gives its memory back, and its head's
      first read after the TTL builds its stages again along its path: intended; a TTL longer than the gaps
      between reads keeps them.
    - A transaction keeps the history its first touch saw: the versions, their numbers and the head, as DuckDB's
      catalogs (and a DuckLake's snapshots) keep a transaction's view, and as `MSSQLTransactionMetadata` keeps the
      TDS catalog's (review of #808). So the check runs at a transaction's first touch of the catalog, an
      autocommit statement being a transaction of its own, never between two statements of one transaction; a
      check or a refresh made meanwhile by another transaction reaches it only at its next transaction. Its own
      `CALL b.refresh()` is seen by its next statement, as its own act. This replaces 085 PR 4c-2's "a
      transaction keeps no versions, so its next statement reads a refresh made meanwhile". C6's tests take two
      statements of one transaction across a TTL and across another connection's refresh.
    - The TTL: setting `mssql_backup_cache_ttl`, in seconds as `mssql_catalog_cache_ttl`, 300 (5 minutes) by
      default, and ATTACH option `cache_ttl` over it. It drives both the eviction and the listing; 0 turns both
      off (a refresh by `CALL b.refresh()` only, the states kept while the history has them, as today). It is read
      by a `history true` ATTACH only: a backup attached without `history` is one version, never listed again.
      `CALL b.refresh()` still checks at once. C6's PR adds the setting's row to CLAUDE_SETTINGS.md and the
      option to CLAUDE_FUNCTIONS.md's ATTACH row.
    - *A change of meaning* (review of #808): a `history true` ATTACH, which today stays as it was until `CALL
      b.refresh()`, takes new backups in on its own and moves its head once the TTL has passed. That is C6's point;
      C6's PR records it in the CHANGELOG, and `cache_ttl 0` keeps today's behaviour.
    - *As built (C6 PR 1, 2026-12-23): the checks.*
      - A check takes a new or changed local file only when it was last modified 60 s ago or more, or when the checks have
        found it with the same size and time for 60 s (its time may lie ahead of this clock); an object of a store at
        once. The sets of a file being appended to stay. ATTACH and a refresh take every file at
        once. A backup's file grows to near its size at the start and its time may stand still for 12 s (above):
        60 s is past that, and what is met half-written still fails C1's checks and is left out.
      - A kept local file's first set is read again at every check and refresh (one read): a backup written over it
        with its size and time unmoved is seen, which the head/trailer check alone (#900) could not.
      - A folder that does not list, or a history with no full left, keeps the versions; the check says so once, a
        refresh fails. A file left out is named once, not at every check.
      - The latest version does not read (a damaged file whose header and trailer are whole): the default is the newest
        version found that does -- of the next four, the default before, the fulls and differentials -- with a
        WARNING, at an ATTACH too (until now its latest full or differential, C2a); the latest is tried again at
        later checks, fewer and fewer of them (a secret back, a store reached). A log backup after a damaged full has that full as its base, so it is not read either until the file
        is replaced or gone.
      - A check that gives versions it kept other numbers says so in a WARNING, run by run (review of #909).
      - None of the new files' versions reads: the versions before stay, and those files are tried again at fewer and
        fewer checks too, not opened at each.
      - The schema of a one-part name is fixed at the ATTACH (DuckDB asks for it with no transaction to ask of).
      - One query checks (the refresh's lock, tried); the others read the versions before it.
      - Not seen: a hole left by a copy written out of order and older than 60 s, as before.
    - On S3 a check is one LIST: a file whose size, ETag and time in the listing are unchanged keeps its header and is
      not opened. *Revised by PR 2: the listing's ETag does not go into the open in place of a HEAD, as first planned.
      The version tag an open gives may be another thing (a GCS object's generation), and a version opened later by its
      path would then be refused as changed. The listing is compared with the earlier listing only; ATTACH and a new
      file cost their HEAD as before.*
    - *As built (C6 PR 2, 2026-12-24): the eviction and the S3 requests.*
      - A state untouched for the TTL goes at the next check, unless a query or a transaction holds it. *Revised: the
        default's stays (above: the head's included). Every lookup takes it, `b.snapshots()` too, so without it a
        listing of the versions would open its files again, and fail while they are out of reach.* A dropped state's
        opened files' entries, a log version's redo stages among them, are left to the ObjectCache, which evicts them
        under memory: while a state held them their eviction freed nothing. So a read after an idle spell builds its
        catalog again (milliseconds) and recovers its log only where memory was short.
      - A file left out or read in part is opened at every check, and so is every file with
        `validate_external_file_cache` off: an open may then answer with a replaced object's old identity, which the new
        listing would have confirmed for good.
      - A check does not ask whether the glob is a file's own name (a HEAD): the read before told.
      - Measured (a chain of 21 files over a local S3 server, one run each; +0 / +20 / +100 ms each way): a query that
        makes the check 21 / 151 / 624 ms before (22 HEAD, 1 LIST), 9 / 93 / 412 ms now (3 HEAD, the query's own, and
        1 LIST).
    - The versions renumber at a check (*Version numbers*, above). A file that a state reads and that changed or
      left after the check fails that statement, naming the file, as a changed file does today.

## PR plan

- **PR 1 -- restore mode for a full** (tasks 1-5 for a full, less D9's spill; 8, 9 in part, 10 in part, 11, 12):
  - `backup_recovery` (DuckDB-free): `RecoveredPage` (D8's model: the 96-byte header and the slots' records,
    `StoredRecordLength`, `Render`); `RecoverTail` -- redo of the seven row operations on the user tables' base
    rowsets (heap, clustered, LOB), FORMAT_PAGE laid out empty or from its logged image (whole, or the page's head
    and its slot array: the last page of a bulk load, measured), every PFS record's after image (one byte or a run
    of eight: an extent; taken whatever the PFS page's copy holds, since a page's liveness reads its GAM page too,
    which may be copied before the extent was taken: fixture `load_full`, 106 rows), then undo of the transactions
    open at `LastLSN` newest first (heap / LOB physically, clustered by key through a per-unit key index, their PFS
    bytes); `PlanRecovery` (units, D7's guards, and the catalog rows a DDL changes: sysallocunits, sysrowsets,
    sysrscols, sysschobjs, syscolpars, sysidxstats / sysiscols at index id <= 1, counters and the modify date
    aside -- a row the tail changes names its table by its key, a compensation by its transaction's changes, and
    makes it `unrecoverable`, D10's floor). A compensation record (header flag 0x0001 @14, measured: every record of a
    rollback's undo, a savepoint's too) is redone and never undone; undo passes over the records of its transaction
    after its undo-next LSN (@4). A tail not read whole is refused, as D11's summary refuses it. A page with no copy of
    its own (a zero or pad copy, one that does not verify) is a page with no base. The guards apply "with tail
    records": a guarded table is read as copied, D11's status deciding.
  - *Review of #724* (oluies, roborev): a unit is `unrecoverable`, never silently short, when the tail holds an
    operation of unknown effect on its rows (one beside the seven and D2's ignored list -- MODIFY_HEADER, SET_BITS,
    SET_FREE_SPACE, COUNT_DELTA, ROOT_CHANGE, INSYSXACT, HOBT_DELTA, measured on 2019-2025 over every fixture -- or
    a row operation in a context beside its rows', its index's interior and nonclustered leaf pages, its IAM page,
    the allocation pages, a bulk load's pages and its schema version), a page split under way at `LastLSN` (its
    DELETE_SPLIT is not undone), a change by a transaction with no BEGIN in the tail and no end, a FORMAT_PAGE image
    of a form not known, a record grown past a page, a copied record that does not read, or a PFS record off a PFS
    page or past its interval. Undo reserves as it grows (bounded by the records' images) and asks for an interrupt.
    A transaction named SplitPage passes the DDL guard only for a split's moves. The tests drive `Run` whole through
    `RecoverRecords` (built records and pages: the LSN rule, undo, the compensation records' skip, undo by key,
    EXPUNGE, MODIFY_COLUMNS, the PFS bytes, the guards); `fuzz_backup_recovery` runs tails through it and holds the
    redo-then-undo property for a heap's records.
  - *Undo coverage by key shape*: a clustered row is found by its key when every key column is of a fixed length and
    there is no uniquifier and no column is nullable (a NULL's bytes are a value's too: review of #724), and a row
    re-inserted where its ghost is gone is placed in key order for tinyint /
    smallint / int / bigint / binary keys. Any other shape -- a uniquifier (a non-unique clustered index), a
    variable-length key (varchar, nvarchar), another fixed type (datetime, uniqueidentifier, char, decimal) for the
    re-insert -- makes the unit `unrecoverable` when an open transaction changed its rows; the rest of the table's
    tail is redone as any other. PR 4 owns those shapes. *Amended by PR 4a*
    ([E27](../085-backup-reader-core/research/experiments/E27-clustered-keys.md)): every key form is read, by
    `RecoveryKeyOf` from a record and by `RecoveryIndexKey` from element 2 -- a NULL flag per column and its value, a
    variable column's length, the uniquifier's four bytes (0 when a record leaves it out) -- and a re-insert is
    placed in the index's order of every type but a string's or `sql_variant`'s (`CompareRecoveryKeys`: E27's orders,
    NULL first, a descending column, `sysrscols` status 0x8, reversed), which alone stays `unrecoverable` -- as does an
    open delete of a string key whose re-insert took its ghost's slot in another case or with trailing spaces (undo
    finds no ghost of the deleted row's bytes). The fixture `undo_keys` -- 22 tables of every key form, a transaction
    open on all of them across a full, a split under way, a row deleted and inserted again with its key -- is
    recovered equal to its base backup in every backup lane and to its RESTORE on 2022 and 2025 (`compare_rows.sh`
    RECOVERY, run by default, so the oracle lane is to take it on every version; committed as 2025's, made by
    test/data/backup/generate.sh); ten of its tables were read as copied before. The case variant is a unit test's,
    not the fixture's: its outcome would hang on the ghost-slot mark, unmeasured on 2017 (review of #773).
  - *Third review of #724*: undo by key finds and re-inserts a row only on a page of its own unit (a page the tail
    laid out for another unit, or for no rows, holds none of its rows; another unit's copy is not taken into the
    state); a compensation re-inserting a row over its own ghost on a clustered unit with no key of fixed offset (a
    uniquifier, a variable-length column) replaces the ghost when the row is the ghost's but its type -- inserted
    beside it, every later record of the page landed a slot off; a catalog row the tail inserts whose key names no unit of the
    plan names its table by its owner (sysrowsets' idmajor, sysallocunits' ownerid, at the reader's literal offsets) --
    measured on 2025: a partition function's `SPLIT RANGE` inserts a sysrowsets row for the new partition's rowset (its
    idmajor the table's id), a sysallocunits row for its unit, two sysrscols rows, and changes no row of an existing id
    but sysschobjs' modify date (ignored), so the table was read short of its new partition before.
  - *A table created in the tail* (review of #724): PR 1 reads the copy's catalog, so a table created and committed
    in the tail after the catalog's pages were copied is absent under `recovery`, silently -- RESTORE has it. Said in
    backups.md; PR 2 recovers the catalog (the table is then there), and a signal for the database
    (`recovered_consistent`, PR 3) and a CREATE / DROP in a held fixture (PR 2's `ddl_window`) come with them.
  - *Not in PR 1, by name*: D3's default (off until spec 090 is done); the status columns of task 8
    (`mssql_backup_tables.fuzzy_status` = recovered / unrecoverable: PR 2; `raw_status`,
    `mssql_backup_info.recovered_consistent`: PR 3); acceptance 4 (a differential) and 7 (D9's spill): PR 3; TDE:
    refused (087's E10 first); the guards of ADR, RCSI and snapshot isolation (version tags): PR 4, with a fixture
    taken under each -- until then a database with them on is read as any other, its version tags unmeasured (said in
    the user docs); 2017: the oracle lane's leg (its image does not start under emulation).
  - The overlay: `RecoveredPages` (rendered pages, PFS overrides) read first by a second `PageStore`; a unit's pages
    its IAM chain as copied plus the pages the tail laid out for it, less those it freed or gave to another unit.
  - `OpenedBackup::Recovered`: built once per opened backup, reserved (`ReservedBytes`, counted against
    `memory_limit`, refused by name past it) and handed to the opened-file cache's estimate; its error kept.
  - Surface: `mssql_backup_scan(…, recovery := true)` and the ATTACH option `recovery`, **off by default** (owner,
    2026-12-03: D3's default is taken once spec 090 is done, "включить можно будет после того как доделаем 90"). An unrecoverable
    table follows `fuzzy :=` (D7). A differential is refused, TDE refused.
  - Tests: `compare_rows.sh RECOVERY` / `compare_rows.py --recovery` (every recovered table equal to RESTORE,
    `_mssql_rid` = `%%physloc%%` for a heap), `test_backup_recovery`, `mssql_backup_recovery.test`,
    `fuzz_backup_recovery`. Measured equal to RESTORE on 2019, 2022 and 2025 locally (`fuzzy_full`, `fuzzy_xpress`:
    594k rows, 9 tables; `load_full`, `load_xpress`, `tail_window_full`: 11 tables recovered, the 6 with DDL in the
    tail unrecoverable, pinned by `RECOVERY_UNRECOVERABLE`; `open_tail_full`), and in the oracle lane on 2017-2025.
- **PR 2 -- DDL in the tail (D10)**, designed 2026-12-03 from tail_window's records (2025):
  - *What a DDL writes* (measured): a `TRUNCATE` of a small table, a MODIFY_ROW of its sysallocunits row
    (pgfirst / pgroot / pgfirstiam zeroed, offset 27, 35 bytes) and of sysrowsets' rcrows, its extents freed (PFS,
    GAM, IAM SET_BITS); an `ALTER INDEX … REBUILD`, a new allocation unit -- its IAM page laid out (FORMAT_PAGE in
    LCX_IAM, empty; SET_BITS by an AllocFirstPage system transaction; LOP_CREATE_ALLOCCHAIN), its leaf pages logged as
    images (FORMAT_PAGE in LCX_HEAP, head and slot array), its sysallocunits / sysrowsets / sysrscols / sysidxstats /
    sysiscols rows inserted and the old ones ghosted, the new unit's page pointers set by MODIFY_ROWs of its
    sysallocunits row, the old unit's extents freed; an `ALTER COLUMN` int -> bigint, every row rewritten in place
    by a MODIFY_ROW (the record grows) beside its sysrscols rows replaced and its syscolpars row changed.
  - *Two passes over the tail.* Pass 1 recovers the catalog: every system base table with a fixed clustered key
    (sysallocunits, sysrowsets, sysrscols, sysschobjs, syscolpars, sysidxstats, sysiscols, sysobjvalues, sysclsobjs,
    sysscalartypes, ...) as a recovery unit -- redo, then undo of the open transactions, as PR 1 does a user table's
    -- with the PFS bytes and every FORMAT_PAGE's unit. The final catalog -- BootstrapTables and the CatalogModel --
    is built through a page store over pass 1's pages. Pass 2 recovers the rows: PlanRecovery on the final model,
    redo and undo as PR 1. The DDL guard stays for a catalog unit pass 1 could not recover (an S table keyed by a
    variable-length column, a record that does not parse): the tables it names are unrecoverable, as in PR 1.
  - *A unit's pages.* Pass 1 redoes the IAM pages' bits (SET_BITS in LCX_IAM, over D2: @48 the first bit counted
    from the record's start, @50 the count, @52 the value, slot 1 the bitmap; over the page's copy whatever its
    allocation -- an open TRUNCATE frees the IAM page whose bits its undo gives back -- and undone for a transaction
    open at LastLSN). A unit's pages are its IAM chain over the recovered pages, read up to the first IAM page the
    tail laid out, with the pages the tail laid out for it, less those it freed or gave to another unit. An IAM page's
    FORMAT_PAGE carries no image (measured: the server lays it out from nothing), so an IAM page laid out after its
    copy has as copy an earlier use's page: never redone over, pending (`RecoveredPages::laid_out`). A unit made in
    the tail (a REBUILD, a table created) has all its pages laid out there; a TRUNCATE's first IAM is zeroed in the
    recovered sysallocunits row. A page the tail laid out that recovery holds no state of (an index's interior page,
    a catalog table's split) is pending too, passed over by the scan and the catalog's readers.
  - *Surfaces.* With `recovery := true` the scan binds against the final model (the stage read at bind, once per
    opened backup: a DESCRIBE pays the tail's read), the listings (`mssql_backup_tables` / `_columns` / `_views` /
    `_schemas`) take `recovery :=`, and `ATTACH … (recovery true)` builds its entries from it: a table created in
    the tail is there, one dropped is not, a renamed one has its new name, an altered one its new columns.
    `mssql_backup_schema_changes(path, recovery := true)` lists what the tail's committed DDL changed: the copy's
    model against the final one, through CompareCatalogs (its events: created, dropped, renamed, columns added /
    dropped / changed, truncated, reloaded).
  - *Acceptance.* tail_window's 17 tables equal RESTORE on 2019, 2022 and 2025; a new fixture, ddl_window, taken as
    tail_window is (the backup held in a FIFO): CREATE / DROP / sp_rename of tables and columns, ADD COLUMN NULL and
    NOT NULL DEFAULT, DROP COLUMN, ALTER COLUMN, a clustered index created and dropped, a large table's TRUNCATE (a
    deferred drop), a partition switched in and out, each committed, rolled back and left open: every table equal
    to RESTORE, and the schema change listing equal to the server's catalog before and after. *Measured*:
    ddl_window's tables equal RESTORE on 2019, 2022 and 2025 (25 compared, 4507 rows, `_mssql_rid` included; with
    a partition SPLIT and a clustered root split in the tail since the review of #724), but `page_altered` --
    PAGE-compressed, so read as copied, a column added in the tail -- named unrecoverable (pinned); its recovered
    sysallocunits' page pointers equal RESTORE's `sys.system_internals_allocation_units` (264, 250, 223 units);
    its listing the tail's 17 committed events (a rowstore's heap made clustered and back is no event, as between
    two backups). The
    open transaction is begun after the hold's DDL: an open CREATE / DROP / sp_rename holds metadata locks of the
    whole database that a later DROP TABLE waits for (1222 on 2025), so the fixture cannot hold both across the
    backup at once. Committed under test/data/backup/ddl_window without its deferred drop (`DDL_WINDOW_DEFERRED=0`,
    7 MB; review of #738: the DDL cases tested with no server, mssql_backup_ddl_window.test), the lane's with it
    (a table past 128 extents: 20 MB).
  - *Review of #738 (oluies, 2026-12-05)*: an ATTACH with `recovery` whose tail recovery refuses (a differential, a
    TDE log, a tail not read whole) attaches with the copy's catalog, what reads it under recovery refused by name;
    under recovery sysallocunits' leaf chain (its links not redone) ends at a leaf that is not its own and its rows
    are read by the IAM; an IAM page's copy parsed and its type checked before it is kept, a SET_BITS on another page
    or slot failing its unit; an IAM chain cut at a pending page only where the tail laid it out. An IAM page's
    single-page slots and its link to the next are not redone -- not measured (2017-2025's tails change IAM pages by
    SET_BITS and FORMAT_PAGE only; one data file, mixed page allocation off): a unit's pages there come from the pages
    the tail laid out and the PFS bytes, a stale chain refused where it does not read. ddl_window committed (7 MB,
    without its deferred drop).
  - *The owner's choices (2026-12-03)*: the schema changes through `mssql_backup_schema_changes(…, recovery :=
    true)`, not a function of their own; the tail read at bind under `recovery := true` (DESCRIBE pays it once per
    opened backup), so the columns are the final schema's; the catalog functions over an attached name (the
    listings, `schema_changes`, the `bk.*()` macros) take the ATTACH's `recovery` unless the call's `recovery :=`
    says, as the scan does (`AttachedRecovery`).
  - *Review of the rebased branch* (2026-12-05): sysallocunits' ROOT_CHANGE redone and undone (D2 amended); a
    catalog table pass 1 could not recover (a unit failed, or a guarded one whose rows the tail changed) read as
    copied where the DDL guard covers it, else refused with all its units; any other pending page a catalog read
    meets that is not `rowless` fails the recovery with why (never a catalog short of rows); undo by key on a unit's
    data / text pages only; a table recovery does not cover is unrecoverable when the tail changed its description,
    found in the copy by object id when renamed, and described as copied by an attached backup's entry; pass 1's
    maps given back once merged; built-tail tests and `fuzz_backup_recovery` bit 6 for pass 1.
  - *Estimate*: pass 1 and the model over it 3 d; page lists 1 d; surfaces (bind, listings, ATTACH) 3 d; schema
    changes 1-2 d; ddl_window and the oracle 3 d; tests, docs, reviews 2 d -- about 13-14 d (2.5-3 weeks).
- **PR 3 -- a full with its differential** (task 5's second half), and D11: the log map, a table's plan, the scan's
  redo per page, spilling (acceptance 8) -- in place of the whole tail's recovered pages kept (PR 1-2) and of
  undo's index of a whole table's rows (owner, 2026-12-06).
  - *A full with its differential* (step 1, 2026-12-05): the refusal lifted; `OpenedBackup::Recovered` of a
    differential runs both passes with the differential's tail over its overlay (085 D12), its catalog read through
    the overlay. The inference of § Two modes **verified** (acceptance 2): equal to RESTORE of the pair -- the full
    `WITH NORECOVERY`, the differential `WITH RECOVERY` -- on 2019, 2022 and 2025 for `fuzzy_over` (589k rows,
    three committing sessions), `load_over` (131-135k rows, a workload), `open_tail_over` (a transaction open at the
    differential's LastLSN, undone) and `load_live_over`: the only pair whose full is taken under the workload, not
    COPY_ONLY (the other fulls are taken quiet, so their tails have nothing to redo; review of step 1) -- its own tail
    changes 341-395 rows after their copies (its tables stale or dirty read alone), and the pair equals RESTORE with
    that redo skipped. Compared in the lane by `compare_rows.sh RECOVERY_OVERLAYS` (load_over, load_live_over and
    open_tail_over new pairs of generate.sh). A log backup is refused (no pages).
  - *Status columns* (owner 2026-12-05): `mssql_backup_tables.raw_status` added -- D11's status before recovery,
    beside `fuzzy_status` after it (equal without recovery). `mssql_backup_info.recovered_consistent` is not built:
    lake mode is out while every source file (fulls, differentials, log backups) is at hand, and the listing's
    `unrecoverable` tables answer it.
  - *A copy older than its page's layout in the tail* (review of step 1): a page the tail laid out after its copy was
    taken, with no state recovered (an interior page, an extent freed and taken again), was read from that copy -- an
    earlier use's page; under a differential the full's, which the differential does not carry. Such a copy is now
    Pending (`RecoveredPages::laid_out_at`, the LSN of the page's last FORMAT_PAGE; `PageStore::CheckCopy`), so a
    stale leaf is never read where an interior page is.
- **PR 4 -- the guards' extensions**: ROW / PAGE records, a columnstore's delta stores and delete bitmaps, undo by
  key for every key shape (a uniquifier, a variable-length key, the other fixed types' order), and the guards of
  ADR, RCSI and snapshot isolation (version tags), each measured on a fixture of its own.
  From #724's fourth review, fixed ahead of PR 4 in a PR of its own (2026-12-08: wrong rows on a unit read as
  recovered, already on main): redo's same-slot match of a row re-inserted over a ghost compared a nullable key by its
  bytes, so a NULL whose bytes are zeros matched a ghost of key 0 and replaced it where it goes in before it -- the
  page a slot short, every later record of it a slot off. The key columns' null bits are compared beside their bytes
  (`RecoveryUnit::key_null_bits`, from each nullable key column's `null_bit` -- since PR 4a the key's NULL flags,
  `RecoveryKeyOf`; a record whose null bitmap does not hold
  them fails its unit). Tests through `RecoverRecords`: a page [ghost(0), 1], an INSERT_ROWS of a NULL-key row of zero
  key bytes at slot 0, an EXPUNGE_ROWS at slot 1 -- rows NULL and 1; a NULL key re-inserted over its own ghost
  replacing it; an open transaction on such a unit unrecoverable (since PR 4a undone by its key). `fuzz_backup_recovery` builds such a unit
  (options 0x80).
  **PR 4's columnstore part, built (2026-12-10; split with ROW / PAGE and undo by key by the owner the same day):**
  - **The plan.** A clustered columnstore is planned by its rowsets' roles (`AddUnits`, from 088's model):
    - its columnstore rowset's units physically, as LOB: the tuple mover's and a bulk load's segments are LOB
      records (`LOP_INSERT_ROWS` / `LOP_MODIFY_ROW` on `LCX_TEXT_MIX`, measured on 2022 under FULL) or page images
      (E11);
    - each delta store as a clustered rowstore of its own layout (`CatalogRowgroup::layout`), keyed by its hidden
      NOT NULL int (rscolid 0, offset 4), so undone by key as it is;
    - a TOMBSTONE's delta store with no key: no layout, and the scan reads none of its rows;
    - its delete bitmap, PAGE-compressed CD records, guarded with the other PAGE rowsets until their redo lands;
    - a rowset of no role guarded by name;
    - a CCI its catalog does not describe -- its rowgroups not read, pass 1 having given up on syscsrowgroups
      (2017's is compressed) -- guarded whole, read as copied as before (the review's finding: the final entry
      would not read).
  - **The rowgroups as RESTORE gives them.** The syscs* tables are recovered by pass 1 (uncompressed on 2019 on), so the
    final model holds the rowgroups at LastLSN. A recovered table's segments and dictionaries are read over the stage
    (`OpenedBackup::Columnstore` with the stage: a slot of its own beside the copy's), and its blobs through the
    recovered store.
  - **One coverage rule (agreed with the ROW / PAGE side).** A unit guarded for its records alone (PAGE -- ROW until
    PR 4b recovered it --, the delete bitmap: `RecoveryPlan::guarded_by_records`) that the tail holds no record of -- none in the log map, an
    allocation record filed under it included -- is exact as copied and keeps no table from being recovered
    (`KeepsFromRecovery`, `RecoveredBackup::untouched`: "the guards apply with tail records"). Not a unit guarded
    because its table cannot be described (a layout, a CCI its catalog does not describe), and none at all once pass
    1 left a defining unit as copied (D10's floor: the final catalog may miss a DDL that only a table recovered alone
    would see). The scan's `BindCoverage`, `RecoveredTableOf` and the listings' `RecoveryStatus` ask this one rule.
    A table one of whose guarded units the tail changed is read as copied, so `RecoveredTableOf` recovers none of
    its units (a CCI whose delete bitmap the tail changed). So a CCI whose delete
    bitmap the tail did not change is recovered. So is a ROW / PAGE table whose rows the tail did not change:
    ddl_window's `page_altered` (a column added in the tail) and `page_renamed2` now read `recovered`, in their final
    schema, the rows as before. The review of #767 kept the other case under test: `page_rows_altered` and
    `page_rows_renamed2`, each given a row in the tail beside the column added or the rename, are not covered. The
    first is unrecoverable, its schema changed, and the ATTACH describes the copy's columns under its final name; the
    second is found in the copy by its object id and read as copied. Both are pinned in `compare_rows.sh` (2025: 26
    tables, 4607 rows, equal to RESTORE). *Since PR 4c* both are recovered, the inserted row with them, in the final
    schema and under the final name, and the pin is gone.
  - **The fixture, `columnstore_window`** (held as ddl_window's, every version since the delete bitmap's redo). Its tail:
    - delta-store rows inserted, deleted and updated;
    - two REORGANIZEs, 5,000 and 60,000 rows;
    - a bulk load compressed directly (110,000 rows);
    - a delta store made;
    - rows deleted from a compressed rowgroup (the bitmap);
    - an open transaction's delta-store rows, bulk load and delete-bitmap rows (undone; the bitmap's since the review
      of #799).

    Equal to its RESTORE on 2022 under FULL and under SIMPLE recovery, 419,578 rows each, `cs_bitmap` pinned
    unrecoverable (`RECOVERY_UNRECOVERABLE`) until its delete bitmap's redo (below), and every table since, cs_bitmap
    among them (the committed 2025 set: 194,478 rows, none unrecoverable; the 100 rows its tail deleted gone). Under SIMPLE the segments
    are minimally logged: no LOB record of their content (75 row operations against 115 for the same REORGANIZE),
    yet the copy held them in this placement. A placement where the copy misses them is not produced.
  - **2017.** Its syscsrowgroups is compressed (a guarded catalog unit), so restore mode recovered no CCI whose
    rowgroups its tail changes until the ROW / PAGE redo, and generate.sh skipped the fixture there (compare_rows.sh's
    `RECOVERY_2019`). Since PR 4c pass 1 plans a compressed catalog unit as any ROW / PAGE unit (AddUnits), so
    generate.sh makes the fixture on every version and compare_rows.sh's RECOVERY compares it on every version (the
    lane's: 2017's image does not start under emulation here).
  - **The delete bitmap, built (2026-12-17, on PR 4c).** A clustered columnstore's delete bitmap is a clustered
    rowstore of its own, keyed by (rowgroup, tuple), two int columns, PAGE-compressed. The model gives each partition its
    bitmap's rowset and layout (`CatalogPartition::delete_bitmap`, `delete_bitmap_layout`: its own columns from
    sysrscols, as `columnstore::DeleteBitmap` reads them), and AddUnits plans it as any PAGE clustered unit by that
    layout (`cd`, `paged`, its key). One whose layout cannot be had is guarded for its records alone (exact as copied
    where the tail holds none of them); the table's reason is not touched, so the scan reads it as it always has.
    - A recovered scan's bitmap reader passes over a page the tail last laid out for no rows -- the interior page its
      root's split leaves --, as the rowstore page loop does (`RecoveredPages::rowless`).
    - Measured on `columnstore_window`'s `cs_bitmap_split`: its bitmap is one page at the copy, and 3,000 tuples in
      the tail grow it to several. Without the skip it was refused under `fuzzy := 'error'`; with it, it is equal to
      RESTORE.
    - The committed 2025 set, regenerated with that table: 11 tables, 203,466 rows equal to RESTORE, none
      unrecoverable.
    - 2019, measured locally on the set before that table: its 10 tables equal.
    - Undone too (the review of #799): `columnstore_window_open.sql`'s transaction, open at LastLSN, deletes 100 rows on
      the page of `cs_bitmap`'s bitmap the tail's committed deletes made, and 1,000 across `cs_bitmap_split`'s split
      pages. Its own inserts split that bitmap three more times, one split moving tuples it had inserted (the moves
      undo by key follows). Its bitmap inserts are undone by key, and both tables equal RESTORE (2025, regenerated:
      203,466 rows; the log, 21,235 records, equal to `fn_dump_dblog`; 2017-2022 the oracle lane's).
  - *The split* (owner, 2026-12-10): the columnstore part is the 097 session's (#767, merged: a CCI's delta stores, the
    tuple mover's segments, and one coverage rule, `KeepsFromRecovery`: a unit guarded for its records alone that the
    tail holds no record of is exact as copied). ROW / PAGE and undo by key are this spec's other PRs. ADR / RCSI stay
    after the release.
  - *ROW / PAGE, measured first* ([E26](../085-backup-reader-core/research/experiments/E26-compressed-log.md), 2022
    and 2025; its follow-up for the review of #771 below). The log speaks ROW form:
    - a row image is the record's ROW form, but a split's moves into a page with a CI, which are in PAGE form and
      flagged `0x10` in the fixed part's last byte;
    - `MODIFY_COLUMNS` of a PAGE rowset (flag `0x20`) carries its ranges in the ROW form;
    - PAGE compression adds `LOP_COMPRESSION_INFO`, of no transaction. `Compress_Page` and `Copy_CompressionInfo`
      log the new CI only (the page's records re-encoded are not logged); `Reset_PageModCnt` resets the CI's
      modification count.

    A page's PAGE encoding is a function of its CI: every record of every page of `p_c`, `p_vk`, `p_h` and `r_c` was
    rebuilt byte for byte from its row's values and the CI (`p_c`: 10,620 values, 3,540 records), on 2022 and 2025.
    So redo keeps a compressed page's records in **ROW form**:
    - a copy's PAGE records are turned into ROW form against its CI;
    - a `0x10` image is turned into ROW form against the page's current CI;
    - `COMPRESSION_INFO` sets that CI;
    - a ghost is CD type 3.

    The page is **rendered in PAGE form again** against its current CI by that rule: in ROW form it would not fit
    (`p_c` holds about 440 records a page compressed, `r_c` about 200 in ROW form), while the server's page held the
    same records encoded the same way. Undo works on the same ROW-form images. A key is read from a record and from a
    modify's element 2, which on a compressed rowset is a CD record of the key in ROW form (header 0x19, CD type 6, the
    uniquifier a column of it; E26's follow-up), through 086's CD decoder. That decoder is extended in 4b: today
    `ReadCdKind` refuses type 6, and `ReadCdRecord` reads a record on a page only, not an element. It gives each value
    in its uncompressed form, so 4a's `RecoveryKeyOf` form and `CompareRecoveryKeys` hold. New code: a CD record writer and the PAGE
    encoder (086's `CdRow` gives a value's ROW form only inside its read today). The rules per record are
    § Rules' *Compressed rowsets*.
  - *Order* (owner, 2026-12-10, after the review of #771):
    - **4a**, merged (#773; [E27](../085-backup-reader-core/research/experiments/E27-clustered-keys.md)): undo by key
      for every key shape, on uncompressed rowsets first.
      - The key is read by the record's layout: variable-length columns, a uniquifier, NULLs, bits, descending
        columns.
      - A row is found by its stored key.
      - A re-insert is placed in the index's order: E27 gives the order of every key type, `binary` / `varbinary`
        (zero-padded), `float` / `real`, `bit`, composite keys and `DESC` columns among them.
      - A string key's re-insert where its ghost is gone stays unrecoverable by name: a collation's order is not
        reproduced, and only that one case is refused, not the unit beforehand.
      - A clustered insert into a ghost's slot follows the log's own mark (u16 @58, 0x2).
    - **4b, ROW** (clustered and heap, forwarded records included). The stored form is the ROW form:
      - byte-range redo on CD records, their lengths by 086's CD walk;
      - the CD ghost bits;
      - keys through the CD decoder, element 2 a CD record;
      - no writer, no encoder.

      Its fixture has a transaction open on ROW tables at a full's end: an update, a delete, an insert, a split's
      moved row, a forwarded row. It lifts the `guarded_by_records` mark #767 puts on ROW units.

      *Built (2026-12-14).*
      - `RecoveryUnit::cd` marks a ROW rowset's in-row unit. Its LOB and row-overflow units are not compressed and
        are recovered as any other's.
      - `RecoveredPage::cd` and `FromCopy(copy, cd)` take a record's length by 086's walk (`StoredRecordLength`), and
        a ghost by the CD type bits 2-4 (`IsGhost`, `Ghosted`, the render).
      - A key's values go through `CdRow` into the uncompressed form (`CdKeyOf`), so `RecoveryKeyOf` and
        `CompareRecoveryKeys` hold as 4a has them:
        - a record's key columns are found by their layout index (`RecoveryKeyColumn::index`);
        - a modify's element 2 is read as a CD record of the key (`ReadCdBytes(…, key_element)`, CD type 6, by
          `RecoveryUnit::key_layout`: the key's columns at CD indexes 0 to n - 1);
        - a uniquifier that is absent or NULL is 0.
      - `CheckCdRecord` refuses every cell of the matrix this PR does not build: a MODIFY_COLUMNS, and a byte 61
        other than 0x00. It applies to redo and to undo alike.
      - The fixture is `row_window`, made as `columnstore_window` is (a FIFO held inside the last data pass), on ROW
        tables:
        - committed in the window: updates, ghosting deletes, an insert into its ghost's slot, a rolled-back
          transaction, page splits, a heap's rows forwarded, grown again and shortened;
        - the open transaction: updates, deletes, inserts and key updates on undo_keys' 22 key forms, split moves
          on `r_split`, forwarded rows on `r_h`;
        - `row_window_after`: a full taken once that transaction ended, which holds the RESTORE's rows.
    - **4c, PAGE**: the CI in the page's state; `LOP_COMPRESSION_INFO`; the `0x10` decode; the CD record writer and
      the PAGE encoder; the render; a PAGE heap whose pages hold a CI.
      - The writer and the encoder are taken first, on a criterion of their own before redo leans on them: every
        record of the committed `cd` / `page` fixtures is decoded and written back against its page's CI, equal by
        bytes to its structural end (E26's prototype check).

        *Built (2026-12-17).* `backup_cd_writer` (DuckDB-free): `WriteCdRecord` lays a record out by E22 (the unused
        nibble 1, the cluster array, the long region's flags 0x01 and per-cluster counts, a back pointer, a version
        tag, the 9-byte minimum); `CdRecordRowForm` puts a stored record in ROW form against its page's CI (as
        `CdRow::RebuildFromPage` does); `PageEncoder` encodes a ROW-form record against a CI by E26's rule. One rule
        E26 left open, measured: a value the page rebuilt (a symbol, a prefix, an anchor's EMPTY) takes the code of its
        size, any other keeps its own; a value encoded as it is keeps its ROW code, a prefix-coded one takes its size's.
        The criterion runs under `MSSQL_TEST_BACKUP_CD_ROUNDTRIP=1`: every CD record the scan and the system-table
        reader read is put in ROW form, encoded back and compared with the server's bytes. Met on 2022's `cd` /
        `page` fixtures (90 tables, `page_over`'s 21 through the differential) and on every compressed table of the
        committed fixtures (`datetime2`, `json`, `vector`, `xml` PAGE; `row_window`, `clr`, `variant` ... ROW); the
        oracle lane sets the switch on every version.

      *Built (2026-12-17), the redo.*
      - `RecoveryUnit::paged` marks a PAGE rowset's in-row unit (`cd` too; AddUnits no longer guards it).
      - `RecoveredPage::paged` and `ci` hold the page's state as D8 says. `FromCopy(copy, cd, paged)` keeps a copy's CI
        and puts its records in ROW form (a stub kept whole). The render encodes each record against the CI (a stub,
        CD type 2, written whole), its CI at offset 96 and the header's 0x80 set; with no CI it clears the flag.
      - `COMPRESSION_INFO` (op 0x14) is redone by the LSN rule: kinds 1 and 3 set the CI (read first, so one that does
        not read fails its unit there), 0 changes nothing; another kind, or one on a unit that is not a PAGE clustered
        one, makes the unit unrecoverable. A FORMAT_PAGE with no image lays the page out with no CI, its flag clear; one
        with an image takes the image's.
      - A split's moves of byte 61 0x10 are decoded against the page's current CI (`CdRecordRowForm`); on a page with
        no CI they make the unit unrecoverable.
      - Undo notes a moved row's key in ROW form (`NoteMoves`), so it needs the CI the moves were encoded against
        while the records are read, before any page is redone. On 2019 and 2025 (`page_window`), a split lays its new
        page out and gives it the old page's CI (a `Copy_CompressionInfo`, of no transaction). The moves are the very
        next record. A `Compress_Page` is always followed by an ordinary record on its page, never by a move. So only
        such a CI is kept (`tail_ci_`), and only where undo notes moves: a keyed clustered unit that a transaction not
        yet ended changed (`held_units_`; with a log map, one open at LastLSN):
        - a `Copy_CompressionInfo` keeps it, and so does the image of a split's FORMAT_PAGE that carries one, as redo
          takes it;
        - a later `COMPRESSION_INFO` of the page replaces it;
        - the page's first other record that changes it drops it.

        Review of #797: a load into a PAGE table used to keep one CI per page it compressed, on the heap, by page or
        not. Now what is kept is bounded by the splits whose new page the tail changes no further. Pages compressed in
        the tail, or laid out from images by a load or a rebuild, add nothing.
      - `CheckCdRecord` holds the matrix below for ROW and PAGE units, for redo and undo alike.
      - The fixture is `page_window`: row_window's three scripts on PAGE tables (`:setvar WINDOW page_window`,
        `WINDOW_COMPRESSION PAGE`, `:r`), with rows appended to `r_c` in the hold and in the open transaction, so that
        pages are compressed in the tail, and rows of `r_h` on pages with no CI, grown past their page. On 2022 its tail
        held 4 Compress_Page, 3 Copy_CompressionInfo, 2 Reset_PageModCnt, 3 INSERT_ROWS of 0x10, 231 MODIFY_COLUMNS of
        0x20 and 126 heap MODIFY_ROW of 0x20 (51 on pages with no CI). Every one of its 27 tables was recovered equal to
        `page_window_after` (the RESTORE's rows), as `row_window`'s are after its scripts took the variables.
      - ddl_window's `page_rows_altered` / `page_rows_renamed2` are recovered (above).
      - Its fixture has a transaction open on PAGE tables, as 4b's has.
      - #767's delete bitmap (PAGE-compressed) and a 2017 CCI (whose `syscsrowgroups` is compressed) waited on 4c: the
        097 session's next step (AddUnits' delete-bitmap branch is left guarded for it).
- **PR 5 -- chain mode (D12)**, its parts each a PR from main (≈ 28-29 d): C0, C1, C2a and C2b in this order; C4
  grows with C2 from C2a on; C3 after 089's PR 1a; C5 after C2a; C6 after C2b.
  - **C0** -- D12 and its measurement (this text, #808): 1 d.
  - **C1, the history** (4.5 d; #810, 2026-12-18), as D12's items up to *Until C2a* say:
    - log backups as versions in `BackupHistory` (`HistoryVersion::logs`, the path, its own last). `BuildHistory`
      leaves out only a log backup no version reaches (past a hole, before any base of its fork, across a fork
      point), and `LogHistorySkipped` warns of it by name;
    - the base by LSN on its fork, the path by continuity, the order by finish, LastLSN, CheckpointLSN;
    - one database per history, kept by a refresh; half-written files, a glob's vanished ones and other databases'
      left out by name;
    - their rows in `mssql_backup_snapshots` (`backup_type` `log`, a last column `log_files`). 089's PR 1a adds
      five LSN / GUID columns there, and whichever merges second rebases;
    - a log version refused by name until C2a; the default and `AT (TIMESTAMP)` over the data versions.
  - **C2a, a log version recovered** (5 d; built 2026-12-18, D12's items as built):
    - the stream: the base's tail, then the log backups;
    - a log map per log backup (D11);
    - a log backup's extent page store;
    - redo and undo as passes 1-2 do today, with D12's 0x1d layout and type change and the boot page;
    - W.
  - **C2b** (4-5 d): V+1 built over V's pass-1 stage within one base (D12), and the units that leave a plan. As
    built (2026-12-19): the redo stage in buffer-managed blocks, the held records kept in it (D12's revision); the
    units that leave a plan need nothing of their own -- pass 1's plan is the base's catalog along one base, a
    table's plan its version's, and each page's layout the merged map's over every unit (the REBUILDs and the shrink
    of `chain` read through stages as from their base); a log backup's carried pages' headers kept from their
    mapping (`PassMap::pages`, the review of #814); a cached log entry adopts its cached chain (`AdoptChain`). The
    boot page's row goes to C4, with the fixture that changes a field the reader reads.
  - **C4's first PR, the boot page** (1 d; owner 2026-12-19, ahead of C4a / C4b): D12's boot page row redone in pass
    1, the boot page checked after recovery for a log version, the `boot_change` fixture, and compare_rows.sh's
    RECOVERY_CHAIN (chains.txt; compare_rows.py `--version`), the lane's first comparison of log versions with
    RESTORE, which C4a widens to `chain` and `bulk_logged`.
  - **C4a, the lane over `chain` and `bulk_logged`** (1.5 d; owner 2026-12-20, then C3, C4b, C5, C6): compare_rows.sh's
    RECOVERY_CHAIN takes every history of `chains.txt` (`boot_change`, `chain`, `bulk_logged`, and #827's
    `chain_open_ddl`; a line is every set of one history) and restores each version along the path the reader gives it (`compare_chain.py paths`:
    `mssql_backup_snapshots`' full, differential and log backups by position -- a version of `chain` past a
    differential is that differential and the log backups after it), each step restored as the history says it is
    (full, differential, log); the first log backup after a differential, if RESTORE finds it too early (4326, not
    met on 2022 or 2025), is passed over and counted, 4326 anywhere else a failure; the history must have a version
    per set. Each version is read cold (compare_rows.py, a DuckDB of its own) against RESTORE, then all of them in
    order in one DuckDB (`compare_chain.py warm`): each version's tables and their statuses, and each recovered
    table's rows -- their count and the sum of their hashes --, the cold read's, and every log version whose path
    holds a log backup before its own -- two log backups or more by their backup sets -- built over that one's stage
    (C2b; its DEBUG log, version by version, so the check cannot pass with the stages not taken: review of #830). And D12's census on every version (above; a set whose log does not read fails it, but an
    encrypted one with no key). On 2025 and 2022 locally: `boot_change`'s 5 versions, `chain`'s 16 and
    `bulk_logged`'s 4 equal to RESTORE, the warm reads to the cold, 3 + 4 + 1 versions built over a stage
    (`chain_open_ddl`'s 1 of 1 after the rebase over #827). A version whose own log backup carries pages (SET_BITS in
    LCX_ML_MAP) is not expected over a stage: the carried pages may refuse the stage below it (097's c12).
  - **Times in the lane** (C5, 2026-12-24): compare_rows.sh's STOPAT_CHAIN takes, for `chain`, `chain_fulls`,
    `chain_shapes`, `bulk_rows`, `versioned_chain`, `bulk_logged` and `chain_savepoint`, times from the log backups
    themselves (`compare_chain.py times`: commits of the users' transactions, at the commit's own 1/300 s, one before
    and one after), restores the path of the version that holds each WITH STOPAT and compares every table's rows
    with `as_of := t`, and its `row_count` as for a version. What RESTORE refuses (4341) must be refused for the same:
    all of `bulk_logged`'s times are such. A log backup with bulk-logged changes takes no STOPAT past its end either
    (4341, measured on 2019 and 2025), so one before the stop is restored whole WITH NORECOVERY. `chain_savepoint` is
    the fixture for a `sysrowsets` count written by a checkpoint after a TRUNCATE that is rolled back to a savepoint, or
    whose transaction is open at the time.
  - **C4, the chain oracle lane** (4 d): it grows with C2.
    - One fixture generator, `chain`, in FULL recovery: a BACKUP LOG at every case point, a differential at some.
      Log versions then also sit several log backups past their base (C2b's paths).
    - One owner per case. 089's session writes the generator for its PR 1a, with its cases: a transaction open
      at P that commits before Q, a heap REBUILD, two in one step, a shrink, the tuple mover and a REORGANIZE,
      a slot freed and filled again. Its points take a BACKUP LOG too, so chain mode's lane reads the same cases.
    - This session adds, from c15 (089's are c00-c10, 097's columnstore cases c11-c14): a full mid-chain, a copy-only log backup, a BULK_LOGGED
      window (the model switched for it, then back), a differential over the mid-chain full; a fork (log backups
      before and after a `RESTORE … WITH REPLACE` of that full, then a full of the new fork and a log backup after
      it: `history_break` holds no log backup); and a tail-log backup at the end, one with incomplete metadata if a
      container can make it. A hole is a subset at test time (a log backup left out). 097 adds the other
      columnstore cases (below).
    - *C4b as built (owner, 2026-12-20: a fixture of its own, `chain` kept as 089 and 097 pinned it; the changes
      between any two versions -- rows, the tables changed, the schema -- the priority):* `chain_shapes` (2025,
      committed; run by default): `csh_full1`, `csh_log1` and `csh_log2` with T open across both (it began before
      `csh_log1`'s end), `csh_log3` (T TRUNCATEd `tr` and added a column, then committed: C3's reach-back -- the step
      from `csh_log2`'s version reads `csh_log1` for T's BEGIN), `csh_copy` (copy-only), `csh_log4`, `csh_full2` in the
      middle, `csh_log5`, `csh_diff2` over it, `csh_log6`; then `csh_full2` RESTOREd WITH REPLACE (a new recovery
      fork): `csh_log7` across the fork point (left out, named), `csh_full3`, `csh_log8`, `csh_tail` (a tail-log
      backup, NORECOVERY: a version like any other; `NO_TRUNCATE` is `COPY_ONLY` with `CONTINUE_AFTER_ERROR`, a
      damaged database's, left to C4b-2 with HEADERONLY's damaged-metadata flags). DDL on the steps: a column added,
      one widened, one dropped, a rename, a table made and dropped. A pause before each backup: HEADERONLY's finish
      dates are to the second, and versions are numbered by them first (D12), so a quick generator interleaved the two
      forks by LSN. Checked: every pair of its 13 versions by compare_feed.py (78; on 2022 and 2025) -- across the
      break every table a reload, its rows the newer state's as inserts (`history_break`'s semantics) --, and for
      every chain fixture now the schema too: `mssql_backup_schema_changes` names exactly the tables made, dropped,
      renamed and the columns added, dropped, renamed or retyped between the two recovered catalogs, by object and
      column id (by name across a break); `mssql_backup_chain_shapes.test` the versions, the reach-back, the copy-only
      steps, the break, the tail-log's step, and a hole (the files without `csh_log2`: three log backups left out, the
      step over it comparing every page); compare_rows' RECOVERY_CHAIN each version against RESTORE along its path.
      Found and fixed: a log version of two log backups or more did not read a table whose page (lob's root) one of its
      earlier log backups laid out over a zero unit of the base -- the scan looked the page up in the version's own
      log's summary only (`ThrowPendingOrFormat`; now every file of its path).
    - *C4b-2 as built:* `chain_damaged` (2025, committed; run by default): `cdm_full`, `cdm_log1`, then the database
      taken offline, its data file removed (RECOVERY_PENDING), and `cdm_tail` WITH NO_TRUNCATE. HEADERONLY: IsCopyOnly
      1, HasIncompleteMetaData 1, IsDamaged 0; Flags 0x680 (0x80 incomplete metadata, 0x400 copy-only, 0x200 on every
      set; a NORECOVERY tail-log 0x300). Its FILELISTONLY lists the data file with no size, a zero UniqueId, not
      present, and its SFGI names filegroup 1 DEFAULT. The reader reads it as a version over its path equal to RESTORE
      (990 rows of k, v summing to 1192), so the flags are said (`mssql_backup_info`'s `is_damaged`,
      `has_incomplete_metadata`, compare_info against HEADERONLY), never a refusal (the owner's "read the maximum");
      filegroup 1 is named PRIMARY whatever its SFGI says, and a zero UniqueId is none. IsDamaged (0x20, as
      documented: a backup WITH CONTINUE_AFTER_ERROR over a damaged page) is not met yet.
    - The committed `bulk_logged` set (a BULK_LOGGED window, a copy-only log backup with bulk data) is a case too.
    - *A log version's copy under a BULK_LOGGED window's allocation (found by 089 PR 2b, 2026-12-21; fixed after C4b):*
      `chain`'s history without its differentials -- the full and c00-c14's log backups, a log version's path the full
      and every log backup to it -- failed to open c12's version and after ("page 1:745 is live, and its copy is not a
      page", reading syscsrowgroups). A log version's copies are its base's pages with its path's log backups' data
      sections over them, and its allocation is read through the same overlay: c12's log backup, a BULK_LOGGED
      window's, carries extent 0 (PFS, GAM, SGAM) in its data section, so 1:745 -- formatted by c11's log --
      is live by allocation newer than its only copy (the full's zeros). Along the differentials' path c10's
      differential is the base and the page passed unnoticed. Such a copy is no state (a log version is read under
      recovery only): `PageStore::MarkLogVersionCopy` (OpenBackupPages, for a log version's pages) makes a live page
      whose copy is a zero unit, a pad or none Pending there -- "laid out by a log backup of the log version's path,
      after its copy" --, and every catalog table's walk there (ForEachDataPage, its IAM chain) passes such a page
      over: the copy's catalog holds the base's rows of the table, the recovered one every row (review: not the
      columnstore metadata alone). Data versions are never marked; over recovered pages (a recovered store is made
      without the mark) such a page is checked as any other, and recovery's CopyOf took any copy that did not read as
      Pending already. A locator's fault or a short backup in a log version's copies is told by the recovered store
      then, not at the copy. `mssql_backup_chain_log_path.test`: c12's to c14's versions open, the latest the default,
      and their tables read both ways as the same points along the differentials' path (all 15 log points' 185
      tables compared while fixing, 0 differences).
      The freed direction too (oluies, review of #852, roborev 3099): sysallocunits' leaf chain in a log version's
      copies may name a leaf freed along the path, its allocation newer -- it ends there and the rows are read by the
      IAM, as over recovered pages (the walk's `tolerant` branch, `by_iam` against the chain), where the open was
      refused by name ("the leaf chain of sysallocunits points to page ..."). Reasoned from the code; no fixture holds
      the case yet.
    - RESTORE ... WITH RECOVERY at every point (STOPAT points with C5): every version's tables equal to it, on
      2017-2025 (acceptance 9).
  - **C3, P -> Q over redo** (4 d), after 089's PR 1a, since it touches the change listing. Within one base, the
    pages redo wrote past W(P) are Q's side, with P's version of each kept (copy-on-write, within the listing's
    statement), so no LSN scan is needed; with them, as files-as-base says, the pages P's table listed and Q's no
    longer does.
    *As built (owner, 2026-12-20; ≈ 4.5-5 d with the folder of several fulls):*
    - A log version is a bound of the change listing under recovery, by its number or as the default (an unset end:
      the history's latest or the pinned version, whatever its kind); a time still resolves among the full and
      differential versions until C5. `OpenTwoStates` opens a log version along its path (`OpenBackupCatalog`'s
      `logs`), and `same_full` is two data versions' alone (a log version's base is the version below it).
    - Both states are recovered on their own, each along its path (a table's rows read the whole path at each
      statement since C2b), not P's pages kept copy-on-write while Q is redone: the copy-on-write set needs the two
      runs to be one, and the two recoveries already exist. The candidates come from the log instead: a step to or
      from a log version, or across fulls on one recovery fork (owner: a folder of several fulls, a full every week and
      a log backup every 15 minutes -- a full does not break the log chain), takes the pages the records of the
      history's log backups covering [W(P), LastLSN(Q)) write -- a row's, an index's, a bulk operation's page, by
      unit; not an allocation map's that names the unit, nor a system transaction's marker -- into
      `TwoStates::written` (`FindStepWritten`), log backups on neither version's path included (`cf_log2` below), each
      checked to be the set the history read. With a log backup missing there, one that does not read (gone, out of
      reach, encrypted with no key -- before P's LastLSN: one past it refuses the call, 089 PR 1c reading its
      TRUNCATEs) or past what memory_limit leaves for the pages, or one holding a minimally logged
      operation (HEADERONLY's HasBulkLoggedData -- the SCIN record's flag 0x01, set whatever the recovery model at the
      backup's end --, or a SET_BITS in LCX_ML_MAP: under BULK_LOGGED no record writes the loaded pages, the log
      backup carries their images, E25), the step's pages are not known: every page of Q past W(P) is compared, as
      between two fulls before, and a DEBUG message says why. Files under the call's recovery end at their latest version too, as an attached
      history with recovery does. A one-state `schema_changes` of a log version lists the DDL along its path since its
      base (its copy is its base's catalog), as a data version's lists its tail's. The log backups are read again at
      every call (no cache yet), `table_changes`' at bind (a DESCRIBE reads them too): a cost proportional to the
      step, measured if it matters. With 089 PR 1c, which reads the TRUNCATEs between the states from the backups
      holding the BEGIN of every transaction open at P (its own tail, for a data version), an older log version's
      reach back along its path -- its base and log backups, not a copy-only log beside it -- to W(P)
      (`logged_to_watermark`, review of C3): its transactions may have begun in an earlier log backup of its path. No
      fixture holds that case yet (a TRUNCATE in a transaction open across two log backups, the older bound the
      second): `chain`'s T1, open at c03's log version, began in c02's log backup, but c03's differential, the
      version's base, holds its BEGIN in its tail. A follow-up. A history break compares everything, as before. Copy-on-write stays an optimisation for later,
      if the two recoveries measure slow.
    - The `chain_fulls` fixture (2025, committed): `cf_full1`, `cf_log1`, `cf_log2` (a clustered table REBUILT),
      `cf_full2` taken while a transaction is open (undone there, committed by `cf_log3`), `cf_log3`, `cf_diff2` over
      `cf_full2`, `cf_log4` (a TRUNCATE). It also covers C4b's mid-chain full. compare_rows.sh's RECOVERY_CHAIN
      takes it too (each of its 7 versions against RESTORE along its path, the warm read, D12's census).
    - Checked: every pair of `chain`'s 21 versions (210, 097's c11-c14 among them), of `chain_fulls`' 7 (21) and of
      `moves`' 3 (089 PR 1c's fixture, its log backup now a version too), each listing taken with `rid_moves` and
      without, the older state with the changes applied equal to the newer and every changed table listed by
      `changed_tables` (compare_feed.py in the oracle lane, with `bulk_logged`'s 6; `mssql_backup_log_changes.test` the
      steps to the next version, across bases, across the fulls, with `cf_log2` left out, and over `bulk_logged`'s
      minimally logged load). `cf_log4`'s TRUNCATE is told from the log between the states (089 PR 1c's
      `ReadLoggedTruncates`) from a log version across the full and from `cf_diff2` alike; the step's log backups are
      opened under the strict_layout its TRUNCATEs' logs are (`TwoStates::logged_layout`). Each state against RESTORE is
      C4a's lane.
  - **C3's speed-ups, with #826** (owner, 2026-12-21: after C4b, 089's lazy TRUNCATE read taken in, together with the
    089 session; measured first, httpfs included). Measured with `test/backup/bench/` -- `changes_bench.py` (every
    pair's changed_tables, schema_changes, and EXPLAIN and listing of table_changes for every table, one process or
    one each; bytes read per file from DuckDB's FileSystem log, HTTP requests, the reader's debug lines),
    `latency_lab.sh` (RustFS on TLS behind proxies adding 0 / 20 / 100 ms each way, no throughput cap: a link latency
    bounds, as 097's lab), `big_chain.sh` (a 185 MB compressed full, five log backups of 98 MB, a differential in the
    middle, steps of every kind and one of a single row) -- on `chain`, `chain_fulls`, `moves`, `bulk_logged`,
    `chain_open_ddl`, `boot_change` and the big chain:
    - A table the step did not touch was recovered in both states all the same: table_changes of `big` across the
      one-row step, 1.5 s and some 850 MB read (each state's recovery redoes its version's own log for the table).
    - The step's pages (FindStepWritten) were read again at every call, at bind: EXPLAIN read the step's log backups;
      over every pair of `chain` (10 MB of logs) 6.7 GB of them read, one process.
    - Within one recovery a compressed log's blocks were decoded again and again (`log3`, 20 MB, read 175 MB to recover
      one table).
    - Over httpfs DuckDB's external file cache holds what was read, so the bytes that crossed the link were about
      the files' once; what the link cost was every file's HEAD, 4-14 a call one after another: at 100 ms each way a
      call took about one second whatever it read (`chain`'s 260 table_changes 273 s; 11 ms on the link with none).
    - A step through a BULK_LOGGED window has no known pages: every page compared (`cci_bm`, 0.55 s a call).
    The plan, in PRs, by gain: (1) an untouched table recovered in neither state, behind one per-table interface
    #826's candidates rule shares; (2) the step's pages once per pair -- kept in the instance's cache, read at init,
    one pass with the TRUNCATEs; (3) a statement's files opened side by side over httpfs (one round trip; the check
    per transaction is C6's); (4) a recovery decoding each log block once; (5) a BULK_LOGGED step's pages from the
    extents its log backup carries (E25). Every check of the change functions (compare_feed.py over every pair,
    RECOVERY_CHAIN, the SQL tests) answers as before.
    - *PR 1 as built:* `StepTouch` / `TouchOf` (backup_changes_function): what the step did to one table without a
      page of it read -- `known` (the step's written pages are: a step read from log backups, under recovery), the
      table's units (every rowset of the object: nonclustered indexes, a columnstore's delete bitmaps and delta
      stores) with a page written, the units whose SysAllocUnit row (type, owner, first, root, first IAM page)
      differs or that one state lacks, whether it is described otherwise (SameDescription, its partitions'
      rowsets, a columnstore's rowgroups and delete bitmaps), and whether both catalogs are RESTORE's (`StorageRowsExact`:
      pass 1 made every catalog unit exact, kept no defining unit back -- else a unit's row is the copy's, and a
      TRUNCATE with no reload, whose records are IAM, PFS and GAM ones, a HOBT_DDL of no unit and sysallocunits' own,
      would show nowhere; review). `Untouched()`: known, catalogs exact, none written, none changed, alike -- exact as
      RESTORE gives the two states, since the written pages are every page the records in [the older
      state's recovered W, the newer state's LastLSN) write (a transaction open at either bound wrote inside it), and
      a page freed or replaced shows in the catalog (a TRUNCATE whose reload takes its page back writes it).
      table_changes / _insertions / _deletions of an untouched table return no rows at init with a DEBUG line,
      neither state recovered, no page or TRUNCATE log read -- even a table whose own recovery is not exact, refused by
      name otherwise: the two states are alike whatever they hold. `changed_tables` may still list it (a record of its
      units in a log version's path, `TailUnits`): a superset, as before. #826's candidates rule, 089's next PR, is to
      take `known`, `catalogs_exact` and the written pages. The big chain's 48 untouched calls of 105, one process: 19.8 s to 7.6 s (what is left is the step's
      pages read at bind, PR 2's). `mssql_backup_step_untouched.test`: `quiet` untouched, recovered in neither state;
      `cci_bm`'s delete bitmap alone and `cci_ds`'s delta store alone written, touched; no short-circuit across a
      bulk-logged step. `test_backup_step_touch.cpp` says why on built catalogs and stages (each rowset's unit, a unit's
      row, a rowgroup, a catalog pass 1 gave up).
    - *PR 2 as built:* `StepWritten` (FindStepWritten's body, which stays as a wrapper setting `states.written`): the
      step's written pages kept in the instance's object cache (`CachedStepWritten`) by the step -- its log backups'
      sets (GUID, position, files), the older state's W, the newer state's LastLSN, the layout -- weighed by their
      lists (the build's own reservation let go once kept: the cache reserves its entries with DuckDB's pool); a
      step known not to be read from its logs kept too (a minimally logged operation met in a log, a log that does not
      read), never what a missing key, the storage or memory_limit refused. The same pass over each chosen log feeds a
      TruncateScanner and keeps its TRUNCATEs where ReadLoggedTruncates looks first (TruncatesOf's cache), so no step
      log is read twice; it also fills `WrittenPages::formatted` (the pages a FORMAT_PAGE in the range laid out, an
      IAM page's among them), for #826's candidates rule (089's PR). The key's layout is the one the logs open under
      (StrictLayoutOf), a hit is served only to a statement whose session holds every key the chosen logs need (each
      opened as a miss opens it, its log's DEK asked: 087 D4), and `mssql_backup_cache = false` keeps nothing (review).
      table_changes / _insertions / _deletions read it at init, not at bind (a DESCRIBE or EXPLAIN reads no log for
      the step's pages; a log version's catalog is still recovered at bind), and hand it to TouchOf (`const
      WrittenPages *` now) and the ChangeCollector. The big chain, one process, 105 calls: EXPLAIN 24.1 s to 0.1 s, its 4.7 GB of logs to
      none; table_changes 94.5 s to 71.2 s (median 347 ms to 1 ms), its logs 8.2 GB to 3.5 GB -- what is left is the
      log versions' own recoveries (PR 4's). `mssql_backup_step_untouched.test`: an EXPLAIN reads no step page, the
      second call over a pair says "(kept)", a cold call over a touched table reads the step's log once (its TRUNCATEs
      "read with the step's pages", never by the listing's own read), and nothing is kept with the cache off.
    - *PR 3 as built (owner: DuckDB's async calls; "one file, but ranges" -- what httpfs' cache does looked at first):*
      the HEADs are DuckDB's: under `validate_external_file_cache = 'validate_all'` (the pin's default) a CachingFileHandle
      opens the underlying file -- httpfs' HEAD -- at every construction, its blocks cached or not; a ranged GET's
      Content-Range is not taken for it. So `ByteSource::OpenSideBySide`: the remote paths a statement needs opened once
      a statement (a ClientContextState keyed by the running query number, `transaction.GetActiveQuery()` -- DuckDB
      numbers each statement --, cleared at its begin and end; outside one nothing is kept), side by side on DuckDB's
      ASYNC pool (CallbackAsyncTask, AsyncResult::FromTasks ... ExecuteTasksSynchronously; one after another under a
      serial scope, max_threads := 1), every later open of a path in the statement taking its CachingFileHandle (reads
      at offsets, FILE_FLAGS_PARALLEL_ACCESS, as the scan's threads read one file). Not a local file (no request to
      save; its handle a descriptor) nor a history's listing, whose batches are opened side by side and let go (review:
      holding a folder of thousands of files ran past the descriptor limit, #579's batches undone), nor a pattern. A
      failed open is kept until an open of the path takes it as its own failure, the path passed over by OpenSideBySide
      until then and asked again after; a caller that goes on without the files it opened ahead (StepWritten's "pages
      unknown") forgets their failures first (ForgetFailures), or a later reader would fail with one of them (second
      review, and #858's: kept by nobody, a file out of reach was asked for two or three times at every place that opened
      it, the error later by as much). Called by OpenHeld for a held version's whole base chain, OpenBackupFiles for a log version named by its
      files, OpenTwoStates for both versions' paths, StepWritten for the chosen logs (a kept step's key check
      too; none for a step kept as unknown) and ReadLoggedTruncates for its sets. Measured over `chain` at 100 ms each way, every consecutive pair:
      table_changes 1051 to 298 ms a call, changed_tables 1083 to 345 ms, schema_changes 1036 to 232 ms, EXPLAIN 869 to
      284 ms, the same requests (4-5 a call: each file's check stays one a statement). `enable_http_metadata_cache = true`
      takes the rest (no request, table_changes 8 ms); documented, with what a file replaced in place then does, and
      why `validate_external_file_cache = 'no_validation'`, as fast, is not the same (a replaced file read as a mix of
      both, review). Turning the check off for chosen backups -- a call's parameter and an ATTACH option passing
      DuckDB's per-file override, not the session's setting -- is PR 3b (owner; 089's applier takes the ATTACH's).
      `compare_remote.sh` (every function over s3:// and https:// against the local files): 3073 comparisons, 0
      differences.
    - *PR 3b as built (owner: "turn it off selectively", per call; the name DuckDB's, owner's choice over
      `validate_files`):* `validate_external_file_cache` -- a BOOLEAN parameter of every function that takes
      `strict_layout :=` and of `mssql_backup_snapshots`, and an option of `ATTACH … (TYPE mssql_backup)` -- is DuckDB's
      per-file option (`OpenFileInfo::extended_info`, which `ExternalFileCacheUtil::GetCacheValidationMode` asks before
      the session's setting): false, a CachingFileHandle whose file's blocks the cache holds opens nothing, its size and
      version tag the cached ones. Carried as `FileValidationScope`, a thread-local scope (as SerialSideBySide):
      `OpenBackup` / `OpenBackupCatalog` set the call's (`BackupAt::validate_cache`), `OpenAttached` the call's over
      the ATTACH's (`AttachedBackup::validate_cache`), the catalog's Opener / Reader and the ATTACH's history read the
      ATTACH's -- `OpenAttachedBackup`'s only when no call's scope is set, so a version a call opens first (the catalog's
      `Pin` / `BackupAt`, which set the call's) is opened as the call says (review) --, `OpenTwoStates` the pair's
      (`TwoStates::validate_cache`, the call's else an attached name's), which `StepWritten` and
      `ReadLoggedTruncates` set again where they run (at init); `ByteSource::Open` / `OpenSideBySide` read it on
      the caller's thread and hand it to the opens they run side by side, and a kept handle's key carries it (a
      statement that opens one file both ways keeps each). Serialized with a scan's plan. Measured over `chain` at
      100 ms each way, every consecutive pair, attached with the option: table_changes 77.3 s to 2.0 s for its 260
      calls (median 1 ms), changed_tables 7.2 to 0.4 s, schema_changes 4.8 to 0.05 s, no request; `compare_remote.py`
      counts the requests of a second read (none with false, the call's and the ATTACH's; some with true, the call's
      over an ATTACH's false; some with no option). For backups written once, documented: a file replaced in place
      reads as a mix of both.
    - *PR 4 as built (measured again first: the plan's "a recovery decodes each log block once" was already so, a pass;
      the pages were decoded again and again, and XPRESS's decoding is some 90 % of a call's CPU):*
      - `PageIndex::ReadPage` keeps the last 64 groups it decoded (`RecentGroups`, 4 MiB an index at most, counted in
        `MemoryBytes`, which the opened-file cache reads when a statement next opens the backup, as it does the search's
        samples), by family and block: a page located in a searched pass decoded its whole 64 KB block for itself,
        so redo, the change collector and a value's fragments, which read page by page, decoded an extent once a page
        (94 % of table_changes of `big` 1 to 2). ContainerStream keeps its blocks the same way.
      - `PageStore::LoadExtent` over a recovered store reads nothing for an extent whose live pages are all recovered
        (`AllRecovered`): FetchIn asks recovery first, so its copy was decoded for nobody; nor does the scan's
        read-ahead fetch it, which asked the copies' store (review).
      - `RecoverySpill`'s buckets go by the page's extent, not the page: redo by page meets an extent's pages in one
        bucket, their copies mostly decoded once (a bucket is redone in log order: a block out of the last 64 between
        two of its pages is decoded again).
      - ContainerStream's window of the file is two a thread, of two streams: a recovery reads the log and another
        file's pages by turns, and each threw the other's 256 KB out.
      The big chain, four threads, warm, table_changes: `big` 1 to 2 5.1 to 0.8 s, 1 to 7 2.5 to 0.9 s, `heap_t` 1 to 2
      1.4 to 0.2 s; by page (MSSQL_TEST_BACKUP_BY_PAGE) `big` 1 to 2 5.9 to 1.1 s, 1 to 7 4.6 to 1.5 s; `big` 4 to 5 as
      before (0.9 s: the differential's pass is mapped by its headers, whose blocks ContainerStream already kept; each is
      still decoded twice, for redo and as the older state). One
      read of `big` at version 5: log3 (20 MB) read as 58 MB, not 176, its pages' file as 181 MB, not 375 (its time 0.87 to 0.73 s).
      Over S3 (the latency lab, the same chain, each statement in a process of its own, 20 ms each way): `big` at
      version 2 9.2 to 3.2 s, its requests 93 to 51 and its bytes 190 to 102 MB, table_changes `big` 1 to 2 7.8 to 3.4 s,
      1 to 7 5.3 to 3.9 s, `heap_t` 1 to 2 2.5 to 1.2 s, these three with the same requests; `big` at version 2 at 100 ms
      23.3 to 10.6 s. `lob_t`, `big` at version 5 and 4 to 5 as before.
    - *PR 5 as built (the BULK_LOGGED step's pages are PR 6 now): pages read ahead side by side over a remote backup.*
      Traced at 100 ms each way: a recovery of `lob_t` at version 3 took 21 s, 19 of them 85 requests of one 2 MB cache
      block of the full, each after the last; the log was read side by side already.
      - Redo (`RedoReadAhead`, RecoverRows): a second cursor over the table's records, which the file cache then holds,
        runs a window ahead -- of pages, or of log -- and notes the pages they name; their extents are fetched by
        `FetchAhead`, `LeavesAheadFor`'s read (up to 16 jobs on DuckDB's ASYNC pool, into its external file cache; no thread of ours).
        By page (a spill), each bucket's pages are noted as its records are kept (`RecoveryContext::read_ahead`), fetched
        before its redo.
      - The change collector (`ReadAhead`): its tasks waited for one another at the one search of a pass. The task that
        first comes to a page past what was fetched fetches the next window for all; the older version of a page only where
        the pages written are known (the step's log, the differential): it is read only once the newer one is seen
        written since.
      - A window is 128 MiB at most, a sixteenth of the operator budget, counted in the file cache's 2 MB blocks, which
        one extent brings whole (`ReadAheadWindow`; review); a bucket spread over more than a quarter of the budget is
        not fetched ahead. Only for a statement
        with a remote file and more than one thread (`StatementReadsAheadPay`), or under MSSQL_TEST_BACKUP_READ_AHEAD;
        never under strict_layout. What fails in it is dropped: the reader meets it again, in its own words; an error
        that is no damage or I/O is logged as a WARNING (`ReportWarmUpErrors`). The collector's first window is 8 blocks, each later one
        twice the last (a LIMIT fetched a whole one). Each says its first window in the log, which the READ_AHEAD lane
        asks for (the Lows of #884's review).
      - `PageIndex::LocateOwn`: a page asked for as one that must be there, and not found, had every searched pass mapped
        by its headers, the whole full read again (`lob_t` at version 3: 97 MB for one page a log backup took into use
        after the full). An extent the backup's own GAM marks free is one its pass 1 did not copy (E12): absent, the
        passes left as they are (`FreeAsCopied`). What it gives up: in a pass whose order is broken where no search
        looked, a page pass 1 carries though the backup's last GAM marks it free (freed since) is no longer found; no such
        break has been seen in a server's backup.
      The big chain over S3 at 100 ms each way, a process a statement, before (PR 4) and after: `lob_t` at version 3
      21.3 to 5.5 s (109 to 63 requests, 222 to 125 MB), its changes 2 to 3 21.5 to 6 s; `big` at version 2 10.6 to
      4.3 s, its changes 1 to 2 11.3 to 4.5 s, 1 to 7 12.0 to 5 s; `heap_t` 1 to 2 3.5 to 2.1 s; `big` at version 5 and
      4 to 5 as before. At 20 ms `lob_t` at version 3 7.4 to 2.5 s.
    - *PR 6 as built (measured first, on 2019, 2022 and 2025): a BULK_LOGGED step's pages from the log backup's data.*
      A log backup with HasBulkLoggedData left the whole step's pages unknown: every table compared page by page, the
      ones nothing touched too. The pages its minimally logged operations wrote are in its data section (E25), and
      `StepWritten` now takes them from there (`CarriedPagesOf`: each page's header, its unit, type and LSN; read once a
      step, its result kept with it), beside the ones the log's records write:
      - a carried page counts as written, and as laid out (no FORMAT_PAGE says so: #826's candidates rule), unless its LSN
        is below the older state's W -- an extent is carried whole, and again by the log backup after a copy-only one;
        one written past the newer state's end (a full or a differential inside the window) counts, but in an extent
        marked before that end its unit in the step is not told by its header (the table dropped since, its extent
        another's): no table is then called untouched, and `changed_tables` reads the pages' LSNs
        (`WrittenPages::units_known`); so for a page caught while it was formatted; the allocation maps' pages are no unit's, an IAM page is laid out and no more;
      - the extents the operations marked before the newer state's end (LOP_SET_BITS in LCX_ML_MAP: the bit, less 32, is the extent's place in the
        map page's interval) must all be carried, else the step's pages are unknown as before, said in the log.
      A first call over a window reads each of its log backups' data whole (its headers alone are kept): the price of a
      step that was not read at all before. Not again where a state's version read it: one on either state's path keeps
      its pages' headers for its chain map, and the step takes them from there (review of #887).
      In no pair of the fixture do the *rows* need the carried pages -- a load's pages are new to the table, or its
      catalog row moves --; they are what says a table was not touched, and `est_pages`.
      Fixed with it: with the step's pages not known (a log backup missing, say), `mssql_backup_changed_tables` asked
      only the newer log version's last log backup for its records, and a table changed only in an earlier one of its
      path was not listed; now every log backup of the path past the older state (`TailUnits`).
      Measured on two tables of 1,000,000 rows (2025, local, four threads) across a window that loads a third one: a
      repeated call over either 18 - 19 to 1 - 2 ms, the untouched one recovered in neither state; each call
      in a process of its own over the latency lab (100 ms each way), the untouched one 0.94 - 0.98 to 0.24 s and 9
      requests of 12 MB to 3 of under 1 MB, over the longer step 2.0 - 2.8 to 0.4 - 0.6 s; the loaded one as before.
      Fixture `chain_bulk` (loads into a new table, a heap with rows, of large values, after a TRUNCATE, rolled back; an
      index made, one rebuilt; .WRITE appends; a load into a keyed table with rows; a transaction open across; a full inside the window; a striped log backup): every version
      equal to RESTORE's on 2017, 2019, 2022 and 2025, every pair by compare_feed.py. A table a transaction still open at
      a log version's end was bulk-loading stays not recovered in that version, as before (D12).
  - **C5, a point in time** (2-3 d): D12's item. Its PR records the change of `AT (TIMESTAMP)`'s meaning in
    CLAUDE_FUNCTIONS.md and the CHANGELOG.
  - **C6, a backup folder as a catalog** (3-4 d), after C2b: D12's last item. The TTL setting and ATTACH option,
    each version's last access, the check at a transaction's first touch (eviction, then the listing), the
    version list kept per transaction, the S3 listing's size and ETag into the open, the head as the default.
  - **The columnstore part** (the 097 session, after C2a): a clustered columnstore's units across log backups --
    the tuple mover, delete bitmaps, delta stores. Its cases in `chain` (the tuple mover and a REORGANIZE are
    089's, above), points c11-c14 (097, 2026-12-20; each one's state on the server checked by its script, THROW
    50014-50017, through `sys.dm_db_column_store_row_group_physical_stats`):
    - c11 (L): a delete bitmap's first rows made inside one log backup -- `cci_bm` made and loaded straight into one
      compressed rowgroup (102400 rows, MAXDOP 1), then its deletes from it and an update, a delete there and an
      insert into a delta store made in the same log backup. Measured: the bitmap's rowset exists, empty, from the
      index's creation (`sys.internal_partitions`), so "made" is its first rows and pages. The tables are made here,
      not with 089's before c00, so that c00-c10 run 089's scripts as they were: a megabyte more before c05 changes
      the file's layout, and with it what c05's shrink moves (measured: `cci_bm` moved, `h_shrink` and `quiet` not).
      That set is not the same in every generation anyway -- the server's background work shapes the file's tail as
      well as the scripts --, so 089's tests pin the committed generation's (agreed with 089);
    - c12 (L): a rowgroup compressed straight from a bulk load in a BULK_LOGGED log backup -- `cci_bulk` made and
      loaded, and a second compressed rowgroup bulk loaded into `cci_bm`; the log backup carries their extents;
    - c13 (L): a transaction open at a log backup's end that deletes through a bitmap -- T3's deletes from both of
      `cci_bm`'s compressed rowgroups and its changes of `cci_ds`'s delta store -- and commits before c14 (D);
    - `cci_ds`: a delta store open across the four log backups, one OPEN rowgroup grown at every point.
    - **Measured** (2025, compare_rows.sh's RECOVERY_CHAIN of C4a over the whole history, 21 versions): every
      version's tables recovered and equal to RESTORE along the reader's path, the five overlays too; every set's
      log equal to fn_dump_dblog; no record kind outside `test/backup/log_record_kinds.txt`. Nothing in the
      columnstore's recovery needed changing: restore mode's units (`AddUnits`) and the state carried across files
      (C2b) cover the four cases. The BULK_LOGGED log backup's extents read for the columnstore's LOB unit (the point
      C2a's item 5 left open): c12's version reads `cci_bulk` and `cci_bm`'s new rowgroup from them.
    - **Found**, outside the columnstore: a LOP_ROOT_CHANGE on sysallocunits with the field @48 3, 4 or 5 -- the same
      three fields as 0, 1 and 2, at the same offsets @88 -- was "a layout not known" (RootChangeAsModify), and
      sysallocunits went unrecovered in that log version and every one built over it: the delta store made at c11 had
      no allocation unit in c12's and c13's versions, and `cci_bulk` no rowset. Seen for `CREATE CLUSTERED
      COLUMNSTORE INDEX` under BULK_LOGGED (c12) and for a shrink moving a unit's first IAM page (c05, as the server's
      timing has it: not in every generation). Taken as the field modulo 3, refused past 5 or where @88 is not that
      field's offset.
    - A race in 089's c07, found by regenerating the fixture: the ten rows its DELETE leaves in `cci`'s delta store
      are ghosts until the server's background cleanup expunges them (ten LOP_EXPUNGE_ROWS of no transaction), after
      c09's differential in one generation -- `cci` then listed as changed between c09 and c10. c07 now waits for
      `sys.dm_db_index_physical_stats`' ghost count to reach 0 (agreed with 089).
    - c12's version is built from its base, not over c11's redo stage: a BULK_LOGGED log backup carries its
      interval's PFS and GAM pages, which the stage read (`RecoveryRun::Load`, the review of #820) -- the
      expected cost, not a failure.
  - **With 089** (its change feed and applier):
    - A recovered version is `OpenedBackup::Recovered` (the stage, with W) and `RecoveredTableOf` (a table).
      Restore mode and chain mode are its two producers. 089's apply step holds a table's `RecoveredTable`
      while that table's listings run.
    - C3 keeps page versions for any P a step asks for, not only the step's own (089 D8: a lagging table's last
      applied version too); one redo pass may keep several.
    - Chain mode's files: `backup_recovery`, `backup_history`, `backup_log_map`, `backup_log_tail` and the
      extent store.
    - 089's files: `backup_changes_function`, `backup_change_collector`, and `backup_snapshots_function`'s
      columns.
    - Before touching `backup_opened.{hpp,cpp}` or `generate.sh`, each tells the other.

- **ADR** (owner, 2026-12-22: before the release, ahead of the chain mode's speed-ups; after #868's reader). Restore
  mode, log versions and the change functions under accelerated database recovery, measured on 2019, 2022 and 2025.
  - *The log.* A large rollback logs no compensation: LOP_ABORT_XACT in context 0x16, and the rows stay. Later a row is
    put back by LOP 0x7B (the whole committed record; an empty one: the row removed), and the cleaner's LOP 0x7D strips
    the tags of a page's rows by bitmaps of slots. A delete logs its tag after the row's image (element 1), a LOB
    fragment's too; the row stays as a ghost with the tag. A delete with no tag of a row that has one is final. A
    whole-record MODIFY_ROW (byte 61 = 0x40, on PAGE 0x60, and 0x20 on 2019) puts a row in a ghost's place.
  - *The page.* A tag lies at a CD record's values' end, before the padding to 9 bytes; what it keeps follows it
    (`form >> 5` bytes). A heap page's last empty slots are given back with no record of it.
  - *The version store* is recovered like a table's rows, in DuckDB's spillable memory.
  - *Checked.* `adr_chain` (14 tables: every row form, off-row values, columnstores, savepoints, DDL, transactions open
    across a log backup and a differential, the cleaner) and `adr_on`: every version equal to `RESTORE`, every pair of
    versions by `compare_feed.py`.
  - *`row_count`* is not compared with the server's, which depends on when its cleaner ran (measured: two runs, two
    answers), but with the rows read (2026-12-26). Measured on 2019, 2022 and 2025: a rollback under accelerated
    database recovery leaves the count kept with the rowset wrong until the cleaner has run, and not by the rows on the
    pages alone (a clustered table of 60,000 rows with 62,300 on its pages: 59,302 on 2022 and 2025). The PFS byte's
    0x80 (`sys.dm_db_page_info`'s PFS_HAS_VERSIONS) marks a page that may hold row versions; the cleaner takes it off.
    All 8,741 pages with aborted rows of 346,307 read had it, and so does every page a load has just written. So, while
    the state names aborted transactions (`CountVersioned`):
    - a clustered columnstore's `row_count` is its compressed rowgroups' rows less its bitmaps' tuples, and its delta
      stores' rows, each resolved: no segment is read;
    - another table's is NULL when a page of it holds a row of one -- the marked pages asked, 64 at most (`heap_good`:
      4,000,000 rows just loaded, none aborted, NULL), and those recovery rebuilt --, else the count as ever; an
      indexed view's the same. An exact one would read the whole table: 850 MB took 0.06 s locally, and would take
      minutes over a slow link.
    - once no aborted transaction is named, the count is the log's (2026-12-27; the oracle lane's `adr_chain` of 2019,
      version 5: 1,401 listed for 1,240): the cleaner's records change it too, and until a checkpoint writes the count
      nothing else says so. A STRIP_VERSION_INFO counts the ghosts it makes rows again (its second bitmap) less the
      rows it removes (its third), of which its fifth element, a u64, counts those no count held (put on new pages by
      an INSERT … SELECT rolled back: measured on a columnstore's delta store); a REVERT_ROW, from 2022 on, holds its
      change as an i32 in its second element, empty when none; 2019 logs plain row records there (`RowsCleaned`). With
      them the count is the server's, after the cleaner and after a RESTORE, in every table of `adr_counts` on 2019,
      2022 and 2025, and in a draft of it whose heap rows had grown too: a heap's wrong 2,920 for 3,000.
    What stays: the cleaner can leave a heap's count wrong for good, with no mark on its pages and no transaction named
    (measured on 2022: rows inserted, then grown past their pages by an UPDATE, rolled back and cleaned: 1,364 for
    2,000, `sys.partitions.rows` and a RESTORE's the same; a clustered table's was right). The listing gives the
    server's count then.
  - *What the fresh review found* (2026-12-22, each fixed with a check): ADR turned on by a log of the chain over a base
    that never had it (the boot byte 0; `adr_on` had set it OFF first, which leaves 2) -- told by the log's change of the
    byte, `FuzzySummary::row_versions` --; a transaction open at a full's end that commits before the differential
    writes no page, so the change functions compare such a table's every page (`older_undone_`; `adr_chain`'s `e_com`,
    `e_rb`; 2019 and 2022 show it, 2025's differential holds the pages); rows whose earlier versions no longer fit
    8 KB (the `adr` sample's `a_heap`), laid out on a wider page; the version store's size counted, so it spills; under
    READ_COMMITTED_SNAPSHOT alone a tagged ghost still gives up its room.
  - *A second review* (2026-12-22): whether an open transaction's rows are undone by their versions or by the log is told
    by ADR being on at LastLSN (`TailBounds::versions_on`: the boot page's bit, then the log's last change of it; it
    changes with no transaction open), not by the rows' bytes alone -- with it off again, a key equal to the
    transaction's id was taken for a version tag and 6,000 uncommitted rows were returned (`adr_on`'s `ao_log4`, 2019 and
    2025; checked by the server's RESTORE); `mssql_backup_changed_tables` without recovery compares a table's every page
    under the same condition as the change functions (`ChangedByOpen`); a doubt met while the recovered state is built
    -- a log backup's list of aborted transactions of a form not known, the version store not recovered -- is said (a
    WARNING), refused under `fuzzy := 'error'`, and makes `fuzzy_status` 'unknown' in place of 'recovered', as `mssql_backup_changed_tables`' status.
    Under recovery the recovered state's own doubt decides, not the copy's. *Open:* a doubt met after the open (an index
    listing's, a view definition's rows) is said by the next statement over the cached backup, not by the one that met it.
  - *Clustered columnstores along a chain* (2026-12-25, with 097; `adr_columnstore_chain`, a table per case, and
    `adr_columnstore_bulk`, the setting turned on, off and on and loads under BULK_LOGGED): delta stores, delete bitmaps,
    compressed loads, DDL, the tuple mover and the version cleaner over aborted rows. Two rules came out of it, each a
    named error before (2022), neither of the columnstore alone. **A LOB page's slots do not move:** a REVERT_ROW with no
    record empties a LOB fragment's slot as it does a heap's (slots 0, 1, 2 by three records, in that order), where a
    clustered row's slot goes with it. **An aborted transaction the cleaner has finished with is forgotten:**
    LOP_FORGET_XACT in context LCX_CTR_XACT_CLEANUP, logged after the records that put its rows back, takes it out of
    the transactions the recovered state is without. A row still tagged with it is committed (the transaction was rolled
    back to a savepoint, then committed), and the version store's page its earlier version was on may be gone. A copy
    read without recovery keeps it, for a page copied before the cleaner came by.
  - *What the fresh review found* (2026-12-25; `adr_forget`, on 2019, 2022 and 2025): a transaction that ended before
    the full, its FORGET_XACT the only record the log after it holds, was taken for one open at the log's end and undone
    whole (a transaction the logs hold nothing but FORGETs of is not open, `LogTransaction::Open`); and with no
    transaction left to name, the change functions compared a heap's rows by their records again, so rows an aborted
    transaction had moved, put back in another form, were listed as updates with equal values: by value now wherever the
    database keeps row versions (`PageStore::RowVersions`). A system table left as copied beside a forgotten transaction
    is a doubt, said as the others are.
  - *Checked.* Both columnstore chains and `adr_forget`, every version against `RESTORE` and every pair by
    `compare_feed.py`, on 2019, 2022 and 2025.

  - *A row read twice* (2026-12-25, found by the oracle lane on 2019: `adr_chain`'s `dbo.hr`, 1,262 rows for 1,260 at
    versions 7 and 8). A copy a moved row had left was read beside the row: 085's `research/adr/README.md`, *A live
    forwarded record no stub names*. The scan and the change functions pass over it (`VersionResolver::Left`), with
    recovery and without; the two files are the sample `adr_moved_twice`.
    A page such a copy lies on may not be written by the step at all, so the change functions would pass over it and
    list the row as inserted at its new place, or miss its delete. The row's first place is written by every move, so
    the two states' stubs are compared there, and the place either names on a page passed over is read
    (`KeepUnwrittenPlaces`). Checked once by hiding that page's writes from the reader (two false inserts without it,
    none with it); no fixture has such a step.

  - *Two forms of versions read wrong* (2026-12-26, found by 097's random workload; 085's `research/adr/README.md` has the
    rules). A tag that points to the version store may have bit 0x2000 set in its slot: the version was not found, and
    the aborted row was read with a WARNING. A difference of a heap's moved row is of the record without its back
    pointer: a read failed, or could give wrong values. Fixture `adr_versions`.

## Rules

Log-format facts are E3§6 and 085's log-tail reader: sector parity, record header, opcodes, contexts,
the AU of a row operation (`u32 @32`, `u16 @46`), row-log contents at the record's fixed length: u16
n, n × u16 lengths, the elements 4-byte aligned. Op-specific fields: MODIFY_ROW offset u16 @56, size
u16 @58; DELETE_SPLIT rows u16 @54. Element layouts (E6 `wal.py`): INSERT_ROWS `[row…, '', lock]`
(rows = all but the last two; a split moves many rows in one record); DELETE_ROWS `[before, lock]`;
MODIFY_ROW `[before, after, key, lock, …]`. Every fact **(2025)**.

*Under row versioning (2026-12-22; measured on 2017 - 2025, fixture `versioned_chain`):*

- A heap's DELETE_ROWS (a LOB fragment's too) whose byte 59 has 0x04 leaves a version ghost in its slot: 15 bytes, first
  byte `0x4E`, `0x07` in a ROW / PAGE heap, which the ghost cleanup takes with a second DELETE_ROWS. The record names
  neither the ghost nor its tag (accelerated database recovery's names both, as a third element).
- A PAGE heap's MODIFY_ROW in a rollback (a compensation) has byte 61 `0x00`, not `0x20`; its image is in ROW form all
  the same.
- A PAGE heap's page the rows of a SHRINKFILE fill gets a COMPRESSION_INFO of kind 1, in LCX_HEAP.

*REORGANIZE (same measurements)* moves rows to a page laid out by a FORMAT_PAGE in LCX_UNLINKED_REORG_PAGE (0x1c), of type
`0x13`; a MODIFY_HEADER in that context makes it type 1, an INSERT_ROWS puts the rows, and the page they were on becomes
`0x13`. A swap open at LastLSN is undone with its page types.

**Redo** — records with `page_lsn(copy) < lsn < LastLSN`, in LSN order, on contexts 1 HEAP,
2 CLUSTERED, 5 TEXT_MIX, 6 TEXT_TREE, 19 MARK_AS_GHOST of a user table's base-rowset AUs, plus PFS:

| operation | effect on the page state |
|---|---|
| FORMAT_PAGE (0x01) | an empty page, allocated: TEXT_MIX for context 5, TEXT_TREE for 6, data otherwise |
| INSERT_ROWS (0x02) | clustered: insert each row at slot s + i (shift). A compensation record re-inserting over **its own ghost** (same key) replaces the ghost. *Amended by PR 4a (E27)*: a row the server put into a ghost's slot is marked so (u16 @58 of the fixed part, 0x2; the same on 2019, 2022 and 2025) -- a re-insert after a delete, equal in bytes or only under the key's collation (a case or trailing-space variant), and a rollback's compensation -- and replaces the ghost whatever its key's bytes (it went in beside it: every later record of the page a slot off); the key match stays for an unmarked one. Undo of a clustered insert makes it a ghost, as the server's compensation does, marked or not (review of #773: on a version logging no mark the same-key re-insert's ghost would be lost), so the delete undone after it finds its ghost. Heap / LOB: set the slot |
| DELETE_ROWS (0x03) | context 19: the record's type becomes 6 (ghost) -- a CD record's type bits 2-4 become 3 (E26, PR 4b / 4c); clustered: remove the slot (shift); heap / LOB: free the slot |
| MODIFY_ROW (0x04) | *On a compressed rowset*: the ranges are on the stored record of a ROW rowset (byte 61 0x00: a multi-column update too, its compensation too), and on the ROW form of a PAGE heap's record (0x20: a whole-record replace, a forwarded row's). Replace **`size` (u16 @58)** bytes at `offset` (u16 @56) with the after image — not `len(before)`: a compensation record has an empty before-image (5 rows damaged otherwise). On a LOB fragment (record type 4, context 5 / 6) rewrite its u16 length @2 (21 LOB values wrong otherwise) |
| MODIFY_COLUMNS (0x06) | element 0 = offset pairs, element 1 = replaced lengths, after images at elements 5 + 2i; ranges applied last to first. *On a PAGE rowset (byte 61 0x20)* the ranges are on the record's ROW form, its compensation's too; a compensation carries no key element (E26's follow-up) |
| DELETE_SPLIT (0x0b) | remove `rows` (u16 @54) slots from slot s |
| COMPRESSION_INFO (0x14) | *PR 4c (E26)*: context 0x02, a fixed part of 52 bytes, transaction id 0; its page (@24, @28) and unit (u32 @32, u16 @46) where every record has them, its slot −1, its kind u32 @48 (1 `Compress_Page`, 3 `Copy_CompressionInfo`, 0 `Reset_PageModCnt`). `Compress_Page` and `Copy_CompressionInfo`: after the fixed part u16 1, u16 length, a CI (E23's layout), which becomes the page's CI. `Reset_PageModCnt`: 4 zero bytes, nothing a reader reads. Redone by the LSN rule as any page record; never undone, and never counted in an open transaction (it has none). Another kind or payload, or one on a heap unit's page (not seen: a heap's CI comes from a rebuild or a bulk load), makes the unit unrecoverable |
| EXPUNGE_ROWS (0x0d) | remove the ghost: clustered shifts, heap / LOB frees the slot |
| PFS MODIFY_ROW (context 11) | the byte of page `offset − 4` of the interval; bit 0x40 sets the page's allocation |

**Compressed rowsets** (PR 4b ROW, 4c PAGE; E26 and its follow-up, the same on 2022 and 2025; review of #771). A row
record is redone on a compressed unit only in a cell below. The cell is chosen by the operation, the rowset's level
(`cmprlevel`), byte 61 of its fixed part, and whether the page's state holds a CI. Every other combination makes the
unit unrecoverable by name (D7). That covers a byte 61 other than 0x00 / 0x10 / 0x20, a 0x10 image on a page with no
CI, and a 0x20 record of a ROW rowset: none has been seen.

| operation | level | byte 61 | page has a CI | redone as |
|---|---|---|---|---|
| INSERT_ROWS (and its compensation) | ROW | 0x00 | no | its image, the stored form (a forwarded record's too, CD type 4) |
| INSERT_ROWS (and its compensation) | PAGE | 0x00 | either | its image in ROW form; encoded at the render against the page's CI, if any |
| INSERT_ROWS, a split's moves | PAGE | 0x10 | yes | its images decoded to ROW form against the page's current CI |
| INSERT_ROWS, a split's moves | ROW | 0x00 | no | its images, the stored form |
| DELETE_ROWS, EXPUNGE_ROWS (and compensations) | either | 0x00 | either | by slot; a ghost is CD type 3 |
| DELETE_SPLIT | either | — (a shorter fixed part) | either | by slot |
| MODIFY_ROW (and its compensation) | ROW | 0x00 | no | ranges on the stored record (a stub's turning too, CD type 2) |
| MODIFY_ROW | PAGE (a heap's) | 0x20 | either | ranges on the record's ROW form (seen on a rebuilt heap's pages, and on pages laid out in the tail with no CI: 51 of `page_window`'s 126 on 2022, the review of #771's first point) |
| MODIFY_COLUMNS (and its compensation) | PAGE | 0x20 | either | ranges on the record's ROW form |
| COMPRESSION_INFO | PAGE, clustered | — (no byte 61: a 52-byte fixed part) | — | sets the page's CI (above) |

A copied page of a PAGE rowset is read into its state in ROW form, against its own CI if it has one. A ROW rowset's
page never has one. **Undo by key** on a compressed rowset reads a modify's element 2 as a CD record of the key in ROW
form (E26's follow-up: header 0x19, CD type 6; on an uncompressed rowset it is an index record of the key's columns,
E27), and a row's key from its ROW form, both through the CD decoder 4b extends. A compensation `MODIFY_COLUMNS` has
no element 2: it is redone, never undone.

A page formatted in the tail is live; liveness after redo reads the redone PFS byte. (GAM records are
not redone: a page in a newly allocated extent is formatted and its PFS byte redone, which is what E6
needed.)

**Undo** — the row operations of transactions open at `LastLSN`, in reverse LSN order:
- heap and LOB pages, physically (slots are stable): an insert frees its slots; a delete puts back its
  before image (element 0); a modify puts the before range back over the after range (and rewrites a
  LOB fragment's length);
- clustered pages, **by key**: the key comes from the row image (inserts, deletes) or from element 2
  of MODIFY_ROW / MODIFY_COLUMNS (`0x16`, the key columns, u16 column count, the null bitmap); the row
  is searched on the logged page, then across the allocation unit through a per-AU key index, because a
  split may have moved it (200 rows on F). An insert's row is made a ghost (since PR 4a, as the server's compensation
  leaves it; a page that then does not fit is rendered with its ghosts as freed slots); a ghost is replaced by the before
  image (re-inserted in key order if the ghost is gone); a modify is reverted. E6 had only `int` /
  `bigint` keys: the uniquifier, variable-length and multi-column key forms of element 2 are
  **unverified**; *measured by E27 (PR 4a)*: element 2 is an index record of the key's columns -- the fixed ones in
  key order (bit columns packed into one byte where the first falls), a null bitmap of the key's columns, then the
  variable ones in key order, the uniquifier last and always four bytes;
- a heap or LOB record on a page the file does not carry is not undone: the lake never received it, or
  holds it undone already as a pending page.

**Pending pages** (lake mode). Recorded after a file's recovery: the pre-undo image (copy-on-write) of
every page undo changed, including pages where it found a moved row, and of every page an open
transaction logged a row operation on; each with its transaction ids (for a moved row, the transaction
that undid there, E6§4 counterexample 4). At the next file, for each pending page P, **in this order,
before the file's own redo**:
1. P in the file → processed normally; cleared.
2. P free by the file's allocation (GAM free, or PFS without 0x40; the base image when the file lacks
   the interval, 089 D4) → the image is discarded; its rows go by the freed rule. (Rolled-back
   transactions freed whole extents: 97, 115 and 96 pages whose images still held rolled-back rows.)
3. Any of P's transactions open in the file's tail → kept pending; the lake keeps P's rows undone.
4. Otherwise → P's image is applied as if the file carried it, and cleared. (Right for 822 / 822,
   838 / 838 and 525 / 525 pages, equal record for record to the server's page; one of them belonged
   to a transaction that rolled back after splits had moved its rows away.)

A differential resets no DCM, so its pending pages are always in the next file or freed (0 applied of
2,341, E6§3.3); the rule matters after a full.

**Reflected records** (lake mode): a tail record older than the previous file's `LastLSN`
(`reflected_lsn`), on a page the file does not carry and with no pending image, is already in the lake;
it is ignored, FORMAT_PAGE included (rebuilding such a page lost 3 rows for good, E6§3.4).

**Stale pages** (lake mode, a loaded differential):
- A tail record on a page with no base (not in the file, no pending image, no earlier FORMAT_PAGE, not
  reflected) cannot be redone: a lake of rows has no image to apply it to (86 records on 62 pages in
  D2; 142 on 125 in D5, all after the file's `CheckpointLSN`).
- `skip` (D4): a committed or aborted transaction with any record on a baseless page is skipped whole,
  and so is every later transaction with a record on a page a skipped transaction left behind, to a
  fixed point (127 transactions in D2, 174 in D5); open transactions are never skipped (their records
  there are already absent from the lake). Every page those transactions touched is **stale**. Result:
  older, never a duplicate, never a torn value (383 and 518 stale keys, 0 dirty).
- `partial`: redo what has a base; the baseless pages are stale (71 and 151 differing keys, 0 dirty).
- A LOB whose missing node lies on a stale page keeps its old value **and** its fragment map (E6§6.8:
  dropping the map lost 3 LOBs for good), and the row's page is reported `stale` with reason `lob`;
  any other unresolved LOB is 089's named refusal.
- **Invariant**: the next file carries every stale page or frees it (62 / 62, 125 / 125; with skip 551
  / 551, 1,419 / 1,419). The stale set is lake state, not a reader input (089 D10), so the importer
  checks it at that file against `mssql_backup_changed_pages` (023 D7). A page the file neither
  carries nor frees is a named error at that file (DQ-06, accepted); the way out is the next full
  with `mode := 'rebase'` (DQ-14).

**The changed set in lake mode** (089 D3) adds the applied pending images, reported as kind
`pending_applied` (one row per page, with 089's owner columns, not also as `changed`), and the pages
formatted in the tail and every page recovery rebuilt, reported as `changed` with reason
`formatted_in_tail` / `rebuilt` (E6§3.1 step 5). All of them are in the delete set (089 § Surface)
and in the export.

**Allocation images in lake mode.** The next file finds the table a page's lake rows are in through
the base IAM images (089 need 6, rule 10: only the chain from each AU's first IAM counts, and only a
page live in the base GAM / PFS gets an owner), so the images the importer keeps after a recovered
file must put every page the lake holds rows of, live, on the IAM chain of the AU whose table holds
them; else a stale page is later deleted from the wrong table and its old rows stay. Redo sets PFS
bytes but replays no IAM, GAM or SGAM record (D2), so the file's copies can lag the recovered pages.
`mssql_backup_allocation` with `recovery`, `loaded_diff`, `reflected_lsn` and `base` returns, in lake
mode, the images of the recovered state, which the importer stores in `alloc_pages` (replacing and
dropping images as 089 says) and passes back as the next `base/allocation.parquet`:
- the file's allocation pages, and every base image the recovered state changes, with redo's PFS
  bytes and the GAM and SGAM bits of the extents the tail allocated. Those bits come from the tail's
  own allocation records: the GAM / SGAM / IAM SET_BITS records of the transactions redo applies are
  replayed into the images only (the data path still ignores them, D2). Every extent that holds a page
  the tail formats and that the file's GAM shows free must come out allocated, which checks them;
- every page the lake gets rows of from this file (the rows the scan and the export return),
  whatever its kind (`changed`, with or without reason `formatted_in_tail` / `rebuilt`, or
  `pending_applied`), on the IAM chain of its header AU and on no other (089 rule 10 refuses a double
  claim), as an extent bit or a mixed extent's single-page slot; the attribution check (089:
  `mssql_backup_allocation` itself, and the export again on the pages it writes) runs against these
  images and refuses by name a page they leave off its chain;
- every stale page, live, on the IAM chain of the AU whose rows the lake still holds on it: the base
  image's owner for a baseless page, its copy's header AU for a page a skipped transaction touched,
  both usually the extent's owner already;
- a page whose owner the images cannot express (its extent is another AU's in the recovered images,
  and it is not in a mixed extent) makes its table `unrecoverable` (D7), naming the page and both AUs. The
  importer's `unrecoverable :=` policy decides, as for any such table. Under `'skip'` no later differential
  can heal it, since it could not attribute that page either; a full reloads it.

E6 never met the last case, and E6's lake (E1's) deleted every page from every table, so none of this
was measured. **To verify** (tasks 7 and 10): a loaded differential whose skipped transactions free and
reallocate extents, then the next file, which must delete every page from the table that holds its
rows.

## Surface

- `mssql_backup_scan(…, recovery := true, loaded_diff := 'skip', reflected_lsn := …)`, and the same
  three parameters on `mssql_backup_changed_pages`, `mssql_backup_allocation`,
  `mssql_backup_export_plan` and `mssql_backup_export` (089), so the importer's export, delete
  evidence, allocation images and pending set come from one recovery. Each of them, and
  `mssql_backup_pending_pages`, also takes `max_memory` and `max_threads` (085 D17, D9). The
  recovered page state is kept in the `OpenedBackup` (085 D9), keyed by (`since_lsn`, `base`,
  `reflected_lsn`, `loaded_diff`), so the functions an import calls on one file recover once
  (evictable with it, D9).
  In lake mode `base` also carries `pending.parquet`, the previous file's `mssql_backup_pending_pages`
  rows `(file_id, page_id, page, xids LIST(UBIGINT), lsn, image BLOB)`, `page` in `_mssql_page`'s hex
  `VARCHAR` form (085 D8).
- `mssql_backup_tables`: `fuzzy_status` after recovery is `recovered`, `stale` (with
  `stale_pages`, `skipped_transactions`), or `unrecoverable` (with `reason`); `raw_status` keeps 085's
  pre-recovery status.
- `mssql_backup_changed_pages` gains kinds `pending_applied` (an applied image, one row per page:
  in the delete set and the export, never also `changed`), `pending_discarded`, `pending_kept`,
  `stale` (with `reason`: `baseless` / `skipped_transaction` / `lob`, and the skipped transaction ids),
  and `changed` rows with reason `formatted_in_tail` / `rebuilt`. Only `pending_applied` of these
  kinds joins the delete set (089 § Surface); a discarded image's page is `freed`, and a kept or stale
  page keeps its lake rows.
- `mssql_backup_pending_pages(path, since_lsn, base, reflected_lsn)`: `(file_id, page_id, page, xids,
  lsn, image)`, the pending pages this file leaves, which the importer stores and passes back as
  `base/pending.parquet` with the next file.
- `mssql_backup_info`: `recovered_consistent` (database level after recovery), `skipped_transactions`.
- Chain mode (D12): `mssql_backup_snapshots` lists log versions (`backup_type` `log`, `log_files` their path;
  C1). A version number is a place among the versions of the files listed now, moved by a log backup among
  them, a refresh, a file added or removed (C1, C6); the backups themselves are a version's lasting name.
  `AT (TIMESTAMP => t)`, `as_of :=` and `snapshot_time` on a history with log backups, under recovery, are the state
  at t (C5; until then the last version finished by t). A `history true` ATTACH is checked again after `mssql_backup_cache_ttl` / `cache_ttl` (C6, 5
  minutes by default).

What mssql-ducklake stores between files (its own tables; R§6.2, research-ducklake-import §9):
pending images with their transaction ids (`__mssql_sys.pending_pages`, the rows above plus its
import sequence), the stale page set (`__mssql_sys.stale_pages`), `reflected_lsn` per import
(`__mssql_backup.imports.last_lsn`). The pending images, which hold uncommitted rows, are kept in the
lake, in `__mssql_sys.pending_pages` (DQ-09, accepted).

## Guards: refused by name (D7), each with its extension estimate

| case | why | detection | extension |
|---|---|---|---|
| ROW-compressed rowset with tail records | byte-range redo applies to CD records as they are (E6§5), but record lengths need 086's CD walk | `cmprlevel` 1 | built (PR 4b, 2026-12-14; E26: the stored form is the ROW form; no writer, no encoder): a MODIFY_COLUMNS or a byte 61 other than 0x00 stays refused |
| PAGE-compressed rowset with tail records | `LOP_COMPRESSION_INFO` (a new CI, not logged re-encodings), PAGE-form split moves (E26) | `cmprlevel` 2 | PR 4c (the records kept in ROW form, rendered against the CI; § Rules' *Compressed rowsets*) |
| ADR, RCSI, snapshot isolation | in-row version tags change record lengths; ADR reverts logically from the version store | version tags (statusA 0x40) in records the tail touches; a boot-page flag to locate | ADR built (§ PR plan, *ADR*) |
| DDL in the tail | catalog pages would need redo | row operations on catalog base tables beyond the counters plain DML writes (which ones it writes is measured first, task 9) | 1–2 wk |
| TDE | the log tail is encrypted (087 D9) | 087 | after E10 |
| columnstore delta stores and delete bitmaps | rowstore records (the bitmap is CD) | 088's rowset roles | delta stores built (PR 4, 2026-12-10); the delete bitmap with the PAGE redo |
| the tuple mover or a compression in the tail | new segments and rowgroup rows | 088 D6; the segments are LOB records (FULL) or page images (E11) | built (PR 4, 2026-12-10): the LOB units redone physically, the syscs* rows by pass 1 |
| an operation outside the seven and the ignored list, on a data or LOB context (since PR 4c, `COMPRESSION_INFO` on a PAGE unit's page is the eighth) | unknown effect | opcode | — |
| a record that cannot apply (slot out of range, modify past the record) | the state is not what the log assumes | the engine | — (E6: 0 in every run) |

## Security and hardening

- Log contents are bounded: element counts ≤ 64 (`wal.py`), lengths within the record, offsets and
  sizes within the target record, slots within the slot list, rows within 8,060 bytes.
- The page-state model never grows a page past the reconstructed limit of its type; a page that would
  is `unrecoverable`, named (E3's prototype overflowed pages: a sign of a wrong rule, not data).
- Pending images from `base` are untrusted: version, checksum, header naming the claimed page, record
  lengths, xids; a malformed image is a named error, never applied.
- Undo by key searches only the logged page and the AU's own pages through the key index; no unbounded
  scans.
- Fuzz harness (DuckDB-free): `fuzz_backup_recovery` -- one page and its records redone or undone
  (RedoRowRecord / UndoRowRecord, the page rendered and read back), whole tails through `RecoverRecords` (redo,
  undo, the compensation records, the PFS bytes, the guards), and the oracle: a heap's records made consistent with
  the page, one transaction open at `LastLSN`, redone then undone, must give back the page as copied (PR 1, review of
  #724). The log contents' own parser is `fuzz_backup_log`'s; no image is serialised (the recovered pages are kept in
  memory, rendered), so there is no `fuzz_backup_pending_image`.

## Testing and acceptance

The oracle lane ports E6's harness: `experiments/E6/gen.py`'s workloads (three sessions of short
transactions, 5 % rolled back; open transactions T1–T8 with E6§1's outcomes, including two open across
a full and the next differential), backups stretched `WITH CHECKSUM, COMPRESSION (ALGORITHM = ZSTD,
LEVEL = HIGH), BUFFERCOUNT = 1, MAXTRANSFERSIZE = 65536`, truth = RESTORE of the same chain, and
E6's comparison classes (`dirty`, `stale`, `stale_del`, `dup`, `lob_only`) plus the locators. In CI the
workloads run as background `sqlcmd` jobs, free of the 30 s helper timeout that bounded E3 / E6
(E6§7). Added beyond E6: E3's runs (r1–r6, heavy r3); a uniquifier, a variable-length key and a
three-column key; heap and clustered tables with row-overflow.

Version matrix: 2017 / 2019 / 2022 / 2025 for restore mode and cycle 1 at least.

Acceptance:
1. **Restore mode, full**: every table of every loaded full equals RESTORE; 0 dirty.
2. **Restore mode, full + differential**: equals RESTORE of the pair (verifies the inference above).
3. **Lake mode**: E6's three cycles reproduce: after every full and every file that follows a fuzzy
   one, exact; after a loaded differential, 0 dirty and the stale set healed by the next file; a lake
   built by F2 applied incrementally equals F2 imported fresh, mirror and service columns included;
   the allocation images returned after every file put each page the lake holds rows of on the IAM
   chain of its table's AU, and give it as live (R3: `Size`, GAM, PFS).
4. **Counterfactuals** fail as E6§5 measured, each rule switched off in a test build: no repeat
   history, no undo, `len(before)` for MODIFY_ROW, no LOB length rewrite, no allocation-first pending
   rule, no reflected-LSN rule, FirstLSN ordering; in chain mode (C4), log backups ordered by CheckpointLSN
   instead of by continuity.
5. Every guard case is refused by name for its table; the other tables recover.
6. Fuzz harnesses replay clean under ASan and UBSan.
7. Recovery of a 1 GB loaded full stays within a measured bound (E6: 1.2 s of a 6.6 s Python import
   on 240 MB); the C++ target is set by the first measurement.
8. A recovered file whose tail touches more pages than fit in `memory_limit` (E6's workload scaled up
   in the manual lane, with a small `memory_limit`) spills and completes, equal to RESTORE; with a
   `max_temp_directory_size` too small for the spill it is refused by name, naming the setting (D9).
9. **Chain mode** (C4, review of #808), on 2017 / 2019 / 2022 / 2025: every log version's tables equal RESTORE ...
   WITH NORECOVERY along its path and WITH RECOVERY at its end, and every STOPAT point (C5) equals RESTORE ... WITH
   STOPAT; over `chain`'s cases (C4) and the committed `bulk_logged` set. D12's census (*What redo applies beyond
   D2*, measured on 2022 only; `IsIgnoredContext`'s list was measured on 2019-2025) is taken again on every
   version, and a record kind it does not list fails the lane.

## Tasks

1. Log contents on 085's reader: elements, op-specific fields, the transaction table with outcomes —
   2 d
2. Page-state model: header plus slot list, record lengths (FixedVar, blob fragment, stub, version
   tag), the overlay into the page store, the pending-image serialisation; D9's buffer-managed storage
   for the page states, the key index, the transaction table and the pending images, the named
   refusal when the temp space runs out, acceptance 8 — 6 d
3. Redo: the seven row operations, PFS, compensation, ghost replace, LOB length, reflected records — 8 d
4. Undo: physical; by key with a per-AU key index; uniquifier, variable-length and multi-column keys;
   transaction attribution — 10 d
5. Restore mode: a full; a full with its differential — 2 d
6. Lake mode: pending images, the four-step resolution before redo, `mssql_backup_pending_pages`,
   `base/pending.parquet` — 6 d
7. Stale pages, the `skip` planner (fixed point), `partial`, LOB keep-old on stale pages, the
   next-file invariant; the allocation images of the recovered state (GAM and SGAM bits of the
   extents the tail allocated, owners of written and stale pages, the refusal) — 4.5 d
8. Surfaces: `recovery`, the status columns, the new `changed_pages` kinds — 2 d
9. Guards, and the measurement of which catalog row operations plain DML writes — 2 d
10. Oracle harness: E6 / E3 workloads in CI, RESTORE truth, the three cycles, restore-mode checks,
    counterfactual builds, the new key shapes, the version matrix; a loaded differential whose skipped
    transactions free and reallocate extents, then the next file — 13 d
11. Fuzz harnesses log_contents / redo / pending_image — 2 d
12. Docs (README: what "recovered" means; `DATAMODEL.md`: the recovery layer and the lake-mode
    flow with a diagram; CLAUDE.md; CHANGELOG) — 1 d

**Total ≈ 58.5 days, 10–12 weeks** (57.5 before D9's buffer-managed recovery state joined task 2).
E6§5 estimated 9–12 weeks (~3,000 lines) including the log-tail reader, of which 085 carries about a
week. R§8 phase 1c: 9–12 weeks. The guard extensions are on top.

## Risks

- **Only E6's shapes are measured**: one 2025 server, one data file, uncompressed rowstore, `int` /
  `bigint` clustered keys, no ADR / RCSI, no DDL during the backups, backups of 3–3.6 s (E6§7). Real
  backups have longer windows, so a loaded differential leaves more stale pages.
- **Restore mode with a differential** is inferred (task 5 verifies it).
- **The pending set** is proportional to what open transactions touched: 12 % of E6's small database,
  about 8 KB per page in the lake (E6§7); in the reader it is buffer-managed and spills (D9).
- **Undo by key** for the key shapes E6 lacked.
- **Guards will refuse real tables** (ROW / PAGE compression is common). The guard extensions come
  ROW / PAGE first, then DDL in the tail, then ADR / RCSI, then columnstore (DQ-03, accepted).
- Decided ([decisions.md](../085-backup-reader-core/decisions.md)): 088 before 089 and 090 (owner,
  2026-11-19, superseding DQ-03's 090 before 088);
  `recovery := true` as the browsing default too (D3; DQ-13); an unhealed stale page is a named error
  (DQ-06); a columnstore table is recovered and judged like any table (D7; DQ-07 superseded
  2026-11-28); `'partial'` is
  offered as a non-default option (D4; DQ-17); pending images live in the lake (DQ-09).

## References

- RESEARCH.md §4 (consistency: E3's measurements, the owner's decisions, E6's verification), §6.2
  ("For the lake model"), §8 phase 1c.
- E3 §2 (how a backup is taken), §3 (the error), §5 (the first redo), §6 (log format).
- E6 short answer, §2 (DCM timing), §3 (the cycle; §3.1 the importer, §3.3 pending at work, §3.4 loaded
  differentials), §4 (the pending rule and its counterexamples), §5 (operations, undo, which rule
  mattered, effort), §6 (changes to the design), §7 (caveats); `experiments/E6/wal.py`, `lake6.py`,
  `gen.py`.
- research-web.md §9 (consistency of a full backup), §11 (log format).
- 085 (log-tail reader, page store; D17, resources), 087 D9 (TDE), 088 D6, 089 need 6, D3, D4, D10.
