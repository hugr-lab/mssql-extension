# Decisions for the owner: the backup reader and its DuckLake import

**Status (owner, 2026-11-05; DQ-02 restated 2026-11-06): DQ-02, DQ-10 and DQ-33 decided as stated in
their sections, DQ-02 with `_mssql_page` a hex `VARCHAR` since 2026-11-06; every other item is
ACCEPTED AS RECOMMENDED.** The recommendations below are therefore the decisions.

2026-11-05. One deduplicated list of the questions raised by the two draft series:
- mssql 085–090 (`mssql/README.md` and the specs);
- mssql-ducklake 022–024 (`mssql-ducklake/README.md` and the specs).

Cross-checked 2026-11-06 against mssql-ducklake#56 (specs 022–024, head `7a1b80a`): the 29 DQ ids it
cites are all defined here, none is cited that is not, and the three decided ones (DQ-02, DQ-10, DQ-33)
read the same from both ends (`_mssql_page` a hex `VARCHAR`; DuckLake's partitioning rules; expiry
only, compaction DuckLake's own).

It also holds E7's datetimeoffset question, now decided (DQ-10), and the disagreements found when the two
series were checked against each other and against `../RESEARCH.md` (R§n). Ids are `DQ-nn`; the specs
cite them so, and their own question lists map to them (§ Where each question came from).

Ordered by impact: the lake's on-disk format and correctness first, then scope and schedule, then
defaults, then names. Each entry gives the question, the options, a recommendation with its reason, and
the specs it affects. **Blocking** means the named PR cannot open until the question is answered.

## Blocking, by when the answer is needed

| needed before | questions |
|---|---|
| 085 PR 1 (the first PR of the series) | DQ-04 minimum version, DQ-36 committed samples, DQ-37 file names |
| 085 PR 2 (the catalog and the scan) | DQ-02 service-column types, DQ-11 what base tables leave the backup |
| the first lake (022 phase A) and 089 PR 1 | DQ-01 LOB splice source, DQ-02, DQ-05 LOB maps in phase-A lakes |
| scheduling anything after 085 | DQ-03 the order of 088 and 090 |

## Summary

| id | question | recommendation | blocks |
|---|---|---|---|
| DQ-01 | where a LOB splice's old bytes come from | re-encode the lake value; keep raw bytes only for values that do not round-trip (022's hybrid) | 022 phase A, 089 PR 1 |
| DQ-02 | physical types of the service columns | **decided** (owner, 2026-11-05 / 2026-11-06): opaque values serialized by the C++ code; `_mssql_page` hex `VARCHAR`, so file statistics prune deletes, the others `BLOB` | — |
| DQ-03 | order of 088 and 090; order of 090's guard extensions | 090 before 088 for one developer; ROW / PAGE guards first | planning |
| DQ-04 | minimum SQL Server version | 2017 | 085 PR 1 |
| DQ-05 | phase-A lakes have no LOB maps | move the plain `_mssql_lob` output into 085 PR 3 | 022 phase A |
| DQ-06 | a stale page the next file neither carries nor frees | a named error | 023 I4, 090 |
| DQ-07 | a columnstore table whose loaded tail recovery cannot cover | **superseded 2026-11-28**: no refusal; read and flag it like any table | 023 I5, 088, 090 |
| DQ-08 | users' writes to imported tables | refuse the import by default | 023 |
| DQ-09 | where pending page images (uncommitted rows) live | in the lake, `__mssql_sys.pending_pages` | 022 D11, 023 I4 |
| DQ-10 | partition values, file layout and SWITCH in the lake | **decided** (owner, 2026-11-05): follow DuckLake's rules | — |
| DQ-11 | which base tables and rows leave the backup | every one, whole (owner, 2026-11-21; was an allow-list of tables and of `sysobjvalues` value classes, no module source) | 085 PR 2 |
| DQ-12 | how lake state reaches the reader | Parquet side files under `base`, side connection | 089 PR 1 |
| DQ-13 | browsing defaults | `recovery := true`, `fuzzy := 'warn'` | 085 PR 5, 090 |
| DQ-14 | `mode := 'rebase'` in v1 | yes | 023 |
| DQ-15 | the diff base of a lake born from a copy-only full | the base its header reports, if verified; else refuse diffs | 023 |
| DQ-16 | which fulls start a generation | non-copy-only fulls only | 023, 024 |
| DQ-17 | offer `loaded_diff := 'partial'` | yes, as a non-default option | 023, 090 |
| DQ-18 | the Parquet export lives in mssql | yes | 089 PR 2 |
| DQ-19 | `VARIANT` for `sql_variant`, `FLOAT[n]` for `vector` | yes | 086 PR 3 |
| DQ-20 | spatial Z / M and CRS | 2D WKB as `STAsBinary()`, optional per-column CRS | 086 PR 5 |
| DQ-21 | import entry points | one PRAGMA for any data backup, plus the strict diff form | 022 |
| DQ-22 | one source database per lake in v1 | yes | 022 |
| DQ-23 | nullability of lake columns | all nullable | 022 |
| DQ-24 | Parquet field ids or name maps | name maps in v1 | 022 phase B, 089 |
| DQ-25 | which sort orders the importer proposes, given a sort's delete-scan cost | only those the physical read order already satisfies | 022, 089 |
| DQ-26 | `bucket` overrides at creation | allow, with a warning | 022 |
| DQ-27 | renames on both sides | apply a SQL Server rename only while the lake name is the importer's | 023 |
| DQ-28 | encrypted lakes | refuse in v1 | 022 |
| DQ-29 | an explicit `key_secret` override | none in v1 | 087 |
| DQ-30 | what `keep_snapshots` counts | ~~the last *n* over all kept generations~~ moot (owner, 2026-12-24): the importer prunes nothing, 089 § Maintenance | 024 |
| DQ-31 | `dry_run` default of the expiry | ~~`true`~~ moot (owner, 2026-12-24): the importer prunes nothing, 089 § Maintenance | 024 |
| DQ-32 | `include_other` and other writers' snapshots (users' commits, DuckLake's compaction) | ~~leave them by default~~ moot (owner, 2026-12-24): the importer prunes nothing, 089 § Maintenance | 024 |
| DQ-33 | whether the automatic policy also compacts | **decided** (owner, 2026-11-05): no, expiry only; compaction is DuckLake's own | — |
| DQ-34 | the run id in file names | keep it | 022 |
| DQ-35 | the helper naming family | keep as drafted | 022–024 |
| DQ-36 | committed samples or a release asset | committed, ≤ 16 MB in all; **decided** (owner, 2026-11-10): three samples over 2 MB accepted (a plain full 4.4 MB, a plain stripe 2 × 2.2 MB: a database's system tables alone are ~3 MB), 12.9 MB in all, ~3 MB in git | — |
| DQ-37 | `backup_<component>.cpp` source names | yes | 085 PR 1 |
| DQ-41 | how a striped or compressed pass is indexed | **decided** (owner, 2026-11-09): searched, not read (E13: every pass ascending, a container's block = one extent group); samples kept; the header scan only for pass 2, a differential's pass and a pass whose order breaks -- **revisited** (owner, 2026-11-19: a large database's differential is not small, and over object storage its header scan read the whole file -- 8.3 s / 1.5 GB of 1.5 GB to open one): a differential's pass 1 carries exactly the extents its DCM marks that are allocated or hold an allocation page, within the file's size (measured on 15 differentials, 2022: plain, compressed, striped, of three files, of one filegroup, after a shrink, under load), so one plain family's is ranked from its own GAM and DCM pages as a full's is (0.4 s / 79 MB to open over S3), checked also where the database changed while the backup ran (owner: a differential under load is the usual case, not a rare one -- the extents its later passes copy again and the GAM / DCM bits that moved, each at its rank), a compressed one's too, through its container's stream (the chain walked from known blocks, only the groups read decoded: 1.5 s -> 0.03 s to open a 2.2 GB one), a striped one's families searched as a full's, the DCM set of its data files saying which extents they carry together (`StripedDcmBuilder`, checked by the families' group count, samples and the extents changed while the backup ran); a container is walked from known blocks by default (rows can forge a resync), resync search under `trust_layout := true` (085 D4a, task 7a); **revisited again** (owner, 2026-11-29, spec 097): resync by default for every container, the chain walk opt-in (`strict_layout := true`) | — |
| DQ-40 | which pages are a table's | **decided** (owner, 2026-11-09): its AU's IAM chain, walked at the table's first scan through the page store; the page header checked at read; a differential's own pages by their header AU; an ATTACH reads the headers, allocation and catalog pages only (085 D4, D4a) | — |
| DQ-39 | what an opened backup keeps in memory | **decided** (owner, 2026-11-09): at most 0.4 MB resident per GB of backup (4 GB for 10 TB); extent bitmaps with ranks, block checkpoints, the catalog model resident; the AU index buffer-managed (replaced by DQ-40's IAM chain); page bytes not kept; a slow open is acceptable; a saved index later, as an option (085 D4a) | — |
| DQ-38 | how the reader does I/O | **decided** (owner, 2026-11-09): coalesced ranges, fetched asynchronously and in parallel through DuckDB's I/O pool and `CachingFileSystem`, as the Parquet reader does (085 D3a) | — |
| DQ-47 | how an importer applies a differential | **decided** (owner, 2026-11-17): it names the full; the reader gives the schema changes and the row changes between two states (versions of DQ-48's history) through DuckLake-shaped functions (`mssql_backup_schema_changes`, `_table_changes`, `_insertions`, `_deletions`); empty with no differential | 085 PR 4c-3, 089, 022–024 |
| DQ-48 | time travel over backups | **decided** (owner, 2026-11-17): a set of backups attaches as one catalog with a history; `AT (TIMESTAMP / VERSION)` picks a state; `mssql_backup_snapshots` | 085 PR 4c-2 |
| DQ-49 | tables the lake accumulates while the source purges them | **decided** (owner, 2026-11-17): importer modes `mirror` / `accumulate` / `retain` per table; TRUNCATE and SWITCH OUT named as events, not a reload | 022–024, 085 PR 4c-3 |
| DQ-50 | the T-SQL of procedures, functions and triggers from a backup | **follow-up** (owner, 2026-11-17): listed with their definitions as views are, their changes in `schema_changes`; together with issue #210 (TYPE mssql) | follow-up, #210 |
| DQ-51 | how a geometry / geography value is written | **decided** (owner, 2026-11-30, spec 093 G4 / G8): MS-SSCLRT built on the client by a vectorized kernel on every path, polygons included, as GDAL's driver does -- the bulk wire as varbinary(max) (the server refuses the UDT in COLMETADATA), the statement path as `CAST(0x… AS geometry)` until #515's RPC parameters (a UDT parameter, no cast); V by simple checks, H 0, geography rings oriented to the smaller polygon; `spatial_validate` adds `spatial`'s GEOS `ST_IsValid`, refused while `spatial` is not loaded; the SRID from the plan's CRS, else 0 | 093 T6 |
| DQ-52 | the import of a log chain: what is the base | **decided in principle** (owner, 2026-12-03): the importer keeps the chain from the last full to the last log backup; one lake snapshot per applied file; an import is the row changes between two chain points, both recovered from the files (090's restore mode over the chain); supersedes R§6.2's lake-as-base for the import and 089 / 090's lake modes; E25; open: the delete path, the retention handshake, pruning defaults | 089, 090, 022–024 |
| DQ-53 | where the import lives, and what 089 becomes | **decided** (owner, 2026-12-17): 089 revised into the change feed (row changes over recovered states, columnstore changes, changed tables, indexes and keys, rid moves) and an applier, `mssql_backup_apply`, in this extension; DuckLake first, Iceberg (Unity, OneLake) later; rows matched by key in the lake; mssql-ducklake 022–025 superseded | 089, 090, 022–025 |

## The questions

### DQ-01 — Where does a LOB splice take the old value's bytes from? *(the known disagreement)*

**Blocks** 022 phase A (the first lake's format) and 089 PR 1 (task 7). Affects 089 D6 / D10, 022 D3,
023 D6, and DQ-02 / DQ-05.

A `.WRITE` leaves most of a value's fragments out of the differential (736 of 749 for 6 MB, E2 §5). The
reader rebuilds the value from the file's nodes plus the lake's fragment map, copying **byte ranges of
the old stored form** (E1 §4.5). So the old bytes must be reproduced exactly. The drafts disagree on how:

| option | what the lake keeps | cost |
|---|---|---|
| **A. Store the bytes** (E1 rule 8: "store LOB bytes (or a lossless mapping), not decoded text: the splice re-encodes the old value") | every off-row value twice, as text and as its stored bytes | roughly double LOB storage (more for ASCII `nvarchar(max)`: its UTF-16 bytes are twice its UTF-8 text). Never refuses; covers `xml`, `json` and CLR values; no re-encoder to get wrong |
| **B. Re-encode, guarded per value** (089 D6 as drafted) | the text only, plus a `text_exact` flag set at decode | no extra storage. A splice over a value that does not round-trip is refused by name, and the table then needs a rebase from a later full. Values that do not round-trip: an unpaired surrogate in `nvarchar(max)` (no valid UTF-8 for DuckDB's `VARCHAR`), a code-page byte with no mapping or a best-fit mapping that is not one-to-one, invalid UTF-8 under a UTF-8 collation; and `xml` (stored as BINXML), `json` and CLR values are never spliceable. A bug in a re-encoder would be a wrong splice, which the guard catches only for the values it checks |
| **C. Re-encode, bytes for the exceptions** (022 D3 as drafted, `raw BLOB`) | the text, plus the stored bytes only where re-encoding would not reproduce them, and for every off-row `xml` / `json` / CLR value | storage grows with the exceptions only. Never refuses. Two code paths (re-encode and copy) |

**Recommendation: C**, with one refinement: keep `raw` for `xml` / `json` / CLR values only if a fixture
shows that a partial update can leave their fragments out of a differential (E1 and E2 tested
`varchar(max)` `.WRITE` only); until then such a splice is refused as in B. Reason: C is exact in every
case and never blocks a table, which the owner's "the next file must restore exactly" asks for. Its
storage cost is proportional to the rare values that need it. A doubles LOB storage, the same order of
cost for which the owner rejected keeping raw record bytes per row (R§4, variant 1). B turns an
unusual character into a forced rebase.

### DQ-02 — What are the service columns' physical types?

**DECIDED (owner, 2026-11-05; `_mssql_page`'s type 2026-11-06): every service column is an opaque
value, serialized and read only by the C++ code that writes and applies backups — nothing else uses
them — and each value starts with a shape, so the encoding can evolve. `_mssql_page` is hex `VARCHAR`
so that DuckLake's file statistics prune deletes (owner, 2026-11-06); the others are `BLOB`.**
- `_mssql_rid` `BLOB`: heap `0x00 ‖ u32 page ‖ u16 file ‖ u16 slot`, clustered `0x01 ‖` key,
  columnstore `0x02` / `0x03` (085 D8, 088 D3).
- `_mssql_page` `VARCHAR`: the uppercase hex of the shape-byte encoding, fixed width per shape. A page
  is `01` + 4 hex digits of file id + 8 of page id (14 characters); a compressed columnstore row's
  rowgroup key is `02` + 16 hex digits of rowset id + 8 of rowgroup (26 characters, 088 D3); a
  delta-store row carries its delta page in the `01` form. Hex digit order is byte order, so within a
  shape string order is page order, and a file's min/max on it prunes DuckLake's
  `DELETE … WHERE _mssql_page IN …`. Not `BLOB`: DuckLake builds no file filter for a `BLOB` column
  (`DL/storage/ducklake_metadata_manager.cpp:1764-1765`; measured by mssql-ducklake: a BLOB delete
  read 5 of 5 files, the same values as BIGINT 1 of 5). Not `BIGINT`: a rowgroup key is 96 bits, and
  a second column was refused (no `_mssql_rowgroup`, below). One check is left (089 § Risks): that
  `IN (SELECT …)` prunes through DuckDB's dynamic join filter. Hex orders as bytes on a SQL Server
  metadata catalog: mssql-ducklake stores every `VARCHAR` column there, the min/max statistics
  included, under `Latin1_General_100_BIN2_UTF8` (its `src/mssql_catalog_shape.cpp:833-847`), and a
  test keeps it so.
- `_mssql_lob` `BLOB`: the serialized list of off-row entries: column id, root bytes, fragment nodes
  with a binary page (file id, page id; the C++ code compares the decoded page with the changed
  pages, 089 D6), and the raw old bytes where DQ-01's design C keeps them.
- No `_mssql_rowgroup`: the rowgroup is inside `_mssql_page` and `_mssql_rid`.

Everything that carries a page uses `_mssql_page`'s `VARCHAR` form: `mssql_backup_changed_pages.page`,
`delete_pages.parquet`, the moved-page lists, `__mssql_sys` wherever it is compared with these
columns; `alloc_pages` keeps `file_id` / `page_id` (089's schema).

**Blocks** 085 PR 2 (D8) and 022 phase A. Affects 085 D8, 088 D3, 089 D6, 022 D3.

These columns are materialised in every lake table, so they are fixed once lakes exist.
- **`_mssql_rid`**: an opaque `BLOB` with a tag byte per shape (085 D8, 088 D3; as both series draft),
  or a `STRUCT` per table shape (022 Q3).
- **`_mssql_lob`**: one `MAP(INTEGER, STRUCT(root, nodes, …))` keyed by column id (022), one
  `LIST(STRUCT(column_id, root, nodes, …))` (089), or one service column per LOB column (022 Q3).
  The node's page was drafted as `page BIGINT` (022), or as `file_id USMALLINT, page_id UINTEGER`
  (089); decided: a binary page inside the `BLOB`, read only by the C++ code. The last field follows
  DQ-01 (design C).
- **`_mssql_rowgroup INTEGER`** for columnstore rows (088 D3), or none.

**Recommendation**:
- `_mssql_rid`: `BLOB`. A table can change shape between files (heap → clustered → columnstore), so a
  per-shape STRUCT would need a lake ALTER, while the BLOB compares byte-wise whatever the shape.
- `_mssql_lob`: one opaque `BLOB`, its entries keyed by column id inside, so a lookup by column is
  direct and a column rename changes nothing; the drafts' typed `MAP` / `LIST` would have fixed a
  shape in every lake. Nodes keep a binary page, which only the C++ code reads. One column per LOB
  column would add DDL whenever a LOB column is added or dropped.
- No `_mssql_rowgroup`. The rowgroup is already in `_mssql_rid`, and a compressed row's `_mssql_page`
  is its rowgroup key (088 D3), by which a DELETE prunes the files.

### DQ-03 — In what order do 088 (columnstore) and 090 (tail recovery) come, and 090's guard extensions?

**Blocks** planning past 085. Affects the mssql README's tracks, 088, 090, and mssql-ducklake I4 / I5.
R§10.4 left it open.

Options:
- 090 first (track A: 085 → 089 PR 1 → 090), as the mssql README's single-developer interleave does;
- 088 first;
- two developers on both tracks (about 35 weeks instead of 52.5).

The guard extensions of 090, each refused by name until built: ROW / PAGE compression (2–3 wk), ADR /
RCSI (3–4 wk), DDL in the tail (1–2 wk), columnstore delta stores and bitmaps (1 wk, after 088).

**Recommendation**: 090 before 088 for one developer; among the guards, ROW / PAGE first, then DDL in
the tail, then ADR / RCSI, then columnstore. Reason: after 089 PR 1 the importer already takes quiet
backups; 090 unblocks every busy rowstore database, while 088 unblocks only columnstore tables. ROW /
PAGE compression is the commonest guard refusal in real databases (090 risks).

### DQ-04 — What is the minimum SQL Server version?

**Blocks** 085 PR 1 (the D14 version gate) and PR 2 (the CI oracle lane). Affects every mssql spec's
version matrix. R§10.5 left it open.

Options: 2016 (Windows images only: no CI), 2017 (the oldest Linux image), 2019.

**Recommendation: 2017.** It is the oldest version CI can verify. Older backups are accepted only with
`unsupported_version := true`, or through committed samples contributed with their generator.

### DQ-05 — Do lakes written before 089 carry LOB fragment maps?

**Blocks** 022 phase A (I1). Affects 085 PR 3, 089 task 7, 022 D2.4 and D3, and the mssql-ducklake
README's I1.

Phase A (I1) needs only 085 (+086), but `_mssql_lob` is 089's column. A lake imported before 089 PR 1
would have no maps, and 023 would then refuse a partial LOB update on it.

Options:
- (a) move the plain `_mssql_lob` output (root bytes and the node list the LOB reader already walks; no
  hybrid walk, no `base`) into 085 PR 3, about one day out of 089 task 7;
- (b) phase-A lakes have no maps and need a rebase before their first differential with a partial LOB
  update;
- (c) phase A waits for 089 PR 1.

**Recommendation: (a).** Every lake is then born ready for its next file, at no extra cost. Its format
follows DQ-01 and DQ-02.

### DQ-06 — A stale page the next file neither carries nor frees: error or report?

Affects 090 (stale invariant), 023 D7 and its I4 phase. A disagreement between the series; RESEARCH
does not settle it.

E6 never saw it: the next file carried or freed 551 / 551 and 1,419 / 1,419 stale pages.
- **090 as drafted**: a named error at that file.
- **023 D7 as drafted**: report it by name, keep the page stale and proceed.

The check runs in the importer either way, since the stale set is lake state, not a reader input
(089 D10).

**Recommendation: a named error**, with `mode := 'rebase'` on the next full as the way out (DQ-14).
Reason: such a page means a broken assumption of the model, not an expected state. Proceeding would
leave committed work missing for good, against the owner's "nothing lost".

### DQ-07 — Columnstore under load: refuse the file, or mark the table stale?

Affects 088 D6, 090 D7, 023 D9, and mssql-ducklake I5. A disagreement between the series.

When a loaded tail touches a columnstore table (delta stores, delete bitmap, the tuple mover, new
segments), recovery cannot cover it until 090's columnstore guard extension exists.
- **090 D7**: the table is `unrecoverable`, so the importer refuses the file.
- **023 Q4 as drafted**: mark the table stale for that file and let the next file heal it.

**Recommendation: refuse the file** until 090's columnstore extension and E11. Reason: "stale" is
dirt-free only if no open transaction touched the table and the tuple mover's state is not torn (a
rowgroup compressed while its delta store still holds the rows would show them twice). Neither is
measured (E5 §6.6), and the owner allows no dirt.

**Superseded (owner, 2026-11-28; PR #680).** The owner's words: "прочитать максимально что можем прочитать из
бекапа, включая те что под нагрузкой, а согласованность и правила импорта будут там". That is, read the
utmost a backup holds, under load too; consistency and the rules of import belong to the importer, and that
covers broken and partial backups as well. So:

- the reader reads a columnstore table under load and reports it, D11's `dirty` / `stale`, as it does any
  table;
- 090 recovers what it covers of a CCI as of any table, with no columnstore-specific refusal: delta stores and
  the delete bitmap are rowstore records, and the tuple mover's records are redone if the tail carries their
  pages (088 task 9 measures it);
- what stays uncovered falls under 090 D7's rule, the same for every table, and the importer's policy decides.
  Since the same day (owner: "не отказывал во всем файле, возможно режим strict когда отказываем") that policy
  never refuses the file by default. Its options are `unrecoverable := 'skip'` (default: the table is not
  advanced by the file and is reported), `'as_read'` and `'strict'` (refuse the file).

E11 measured what the recommendation lacked: a TOMBSTONE keeps its delta store, so the tuple mover's rows
are in the backup twice until a REORGANIZE, and only the rowgroup state tells which to read.

### DQ-08 — What if users write to imported tables?

Affects 023 D12 and 022 D2.3. It is the mssql-ducklake README's question 3.

Options:
- refuse the import, naming the snapshot, its author and the table (as drafted;
  `foreign_writes := 'ignore'` accepts the divergence and records it);
- accept silently;
- present imported schemas as read-only by some other means (DuckLake has no per-table read-only).

**Recommendation: refuse by default**, as drafted. Reason: a user's insert adds rows that no page of the
database holds, so no delete by `_mssql_page` ever removes them; a user's update or delete makes the lake
differ from the database until that page next changes, when the delete by `_mssql_page` and the page's
new rows overwrite it. Partition, sort, option and comment changes stay allowed, since manual layout
changes win (DQ-10), and so does a compaction, which changes no row.

### DQ-09 — Where do the pending page images live?

Affects 022 D3 / D11, 023 D7, 024 D3, and 090. It is the mssql-ducklake README's question 4.

`__mssql_sys.pending_pages` holds pre-undo page images, that is, rows of transactions still open. Healing
needs them (E6: without them a differential loses 2,282 committed keys for good). But they are
uncommitted data, kept in a hidden table and in its history until expiry.

Options:
- in the lake, as drafted;
- a sidecar outside the lake (the run directory, with its own retention);
- encrypted in the lake.

**Recommendation: in the lake**, as drafted, documented, and expired with their snapshots (024).
Reason: the images are then atomic with the import's snapshot, so a retry or time travel sees the
images that belong to that state. A sidecar needs its own consistency and retry protocol. User tables
never show them, so the owner's "no dirt in restored data" holds.

### DQ-10 — Partition values, file layout and SWITCH in the lake — **DECIDED** (owner, 2026-11-05)

This closes E7's datetimeoffset question ("derive nothing for datetimeoffset unless every writer runs in
UTC?") and the drafts' per-rowset files. The owner's decision: **follow DuckLake's rules, do not
replicate SQL Server.**
1. SQL Server's partitioning only **proposes** the initial DuckLake spec at table creation (which
   transform to declare). Nothing beyond that mirrors SQL Server.
2. Partition values are computed exactly as DuckLake computes them, with DuckLake's own
   `DuckLakePartitionUtils::ApplyPartitionTransform` bound in the importing session, like any DuckLake
   writer. At the pin (`dcf71031`) that means:
   - `epoch_*` transforms are computed on a TIMESTAMPTZ's UTC instant, and TIMESTAMP_NS /
     TIMESTAMP_TZ_NS are floored to µs (`FloorNanosToMicros`), not rounded
     (`DL/storage/ducklake_partition_data.cpp:224-255`; tests `DL/../test/sql/partitioning/`
     `epoch_timestamptz.test`, `epoch_transforms.test:192`), so no session setting changes them;
   - the calendar transforms `year` / `month` / `day` / `hour` are DuckDB's own functions (`:263-267`):
     on a TIMESTAMPTZ they are ICU's, bound with the session `TimeZone` (2026-01-31 23:30Z is
     `month` 1 under UTC and 2 under Europe/Berlin, checked on the pin), and on TIMESTAMP_NS they round
     to µs (E7 §3).

   UTC is not forced. The importer proposes only identity or `epoch_*` (022 D5), which do not depend
   on the TimeZone; the docs say that a calendar transform a user declares on a TIMESTAMPTZ column
   takes the importing session's TimeZone. E7 §3's "TIMESTAMPTZ transforms follow the session
   TimeZone" was measured with DuckDB's own `date_diff` / `month()`, not with DuckLake's `epoch_*`.
3. Files are laid out by DuckLake partition values, sort order and file size, not per SQL Server
   partition or rowset. SQL Server partitions may still serve as work units of the parallel writers.
4. A SWITCH is done with DuckLake means: a lake-side copy of the affected rows into the target, plus a
   `DELETE … WHERE _mssql_page IN (…)` in the source, in the import's transaction, before the new
   files. The rows are found by E7's AU / rowset rule: 089's `au_moved` names the AU, and the moved
   rows are those on its pages in the base IAM image, minus the changed pages, which the delete set
   handles. In a columnstore, compressed rows move by their `02` rowgroup key carrying the moved
   rowset id, and the delta-store and delete-bitmap rowsets move as AUs: their base IAM pages, with
   delta-store rows found by `_mssql_page` in the `01` form (a SWITCH with an OPEN delta store is
   unmeasured, 088 E11). It is not a file move, and not a match on partition boundary values: a range
   predicate evaluated in DuckDB would compare a string key by DuckDB's order, not the column's
   collation; the pages are exact for every key type (owner, 2026-11-05).
5. The sort order and file sizes follow DuckLake's settings; defaults derived from SQL Server (the
   clustered key as the sort order) are proposals at creation only.

Applied in: RESEARCH §6.2; 089 D9 and § Surface (`partition_by`, `order_by`); 022 D1, D2, D4, D5; 023
D3, D8; the mssql-ducklake README. The `datetimeoffset` proposal is still derived from the boundaries'
UTC instants, as SQL Server defines its partitions and as DuckLake computes `epoch_*`; it is a proposal
only. Its follow-ups, DQ-25 and DQ-26, are accepted.

### DQ-11 — Which base tables and rows leave the backup?

**Blocks** 085 PR 2 (`mssql_backup_catalog`). Affects 085 § Security, 089 D5, 022 D3. It merges the mssql
README's question 3 with 022's question 9.

The reader's `mssql_backup_catalog` serves an allow-list:
- E1's mirror set;
- `sysobjvalues`, `sysidxstats`, `sysiscols`;
- the columnstore tables;
- E7's `systypedsubobjs` and `syssingleobjrefs`.

It refuses the rest by name, such as `sysowners` (contained users' password hashes) and the key and
certificate tables. Of `sysobjvalues`, 022 mirrors only the value classes the recommendation names,
without module source.

Options:
- the reader serves `sysobjvalues` whole and the importer filters it;
- the reader filters it too;
- allow-list tables only, with no row filter.

**Recommendation: the reader allow-lists tables and `sysobjvalues` value classes.** The classes are
view definitions, partition boundaries (valclass 30), and the computed-column and default definitions
that `__mssql_backup.columns` records; the classes are pinned by 085 task 11. Module source of
procedures, functions and triggers never leaves. The mirror takes `syssingleobjrefs` classes 7, 8, 30
and 31 only. Reason: the least exposure that still gives the importer everything it needs (E1 §4.8,
E7 §2).

**Revised by the owner, 2026-11-21 (review of #591): every base table leaves, whole.** Whoever holds
the backup -- and, for an encrypted one (spec 087), its key -- may read all of it; protecting a backup
is encryption's job, not the reader's. `mssql_backup_catalog` serves every system base table with a
unique clustered key, `sysobjvalues` with module source and `sysowners` included, and the log's records
are given whole. What the lake mirrors is the importer's choice (022 D3), as it always was.

**And 2026-11-22 (review of #612): no table is refused, and the attached catalog is the way a backup is read.**
A table the reader cannot decode yet is a defect to fix, not a refusal to name: every table of the database --
user, system base (S), internal (IT), MS-shipped -- is described by the catalog model and read by the one scan
(heap, non-unique key, ROW / PAGE compression included), `mssql_backup_catalog(path, t)` being
`mssql_backup_scan(path, 'sys', t)`, and an attached backup has every one as an entry (`bk.sys.sysschobjs`):
functions never stand in for the catalog.
The schema changes (DQ-47) compare every table too, and each event carries its object's `type` (`U` / `S` /
`IT`, a view's `V`) and `is_ms_shipped` (owner, 2026-11-23, oluies' review of #612: a history break reloads
every table, ~115 of schema `sys`; the importer keeps `NOT is_ms_shipped`, a choice of its own as above).
Fixture `test/data/backup/history_break`.

### DQ-12 — How does lake state reach the reader?

**Blocks** 089 PR 1 (task 2). Affects 089 D10, 090, 023 D2 / D3.

Options:
- Parquet files under one `base` prefix with fixed names, read by the reader on a side connection (as
  drafted);
- a SQL string run on a side connection (it reads committed lake state, not the caller's transaction);
- a session object filled by an aggregate (order-dependent, no precedent).

**Recommendation: as drafted.** Prototype the side connection first. Reason: it keeps mssql
lake-agnostic, makes a retry deterministic (the inputs are frozen files), and has precedents in DuckLake
and duckdb-iceberg.

### DQ-13 — What are the defaults for browsing a backup?

Affects 085 D11, 090 D3. It merges the mssql README's questions 1 and 12. R§10.3 is settled for the
lake: the importer always refuses (R§4).

Options for `mssql_backup_scan` and ATTACH:
- `recovery := true` (RESTORE's answer) or `false` (the page state as of CheckpointLSN);
- `fuzzy := 'warn'`, `'error'` or `'ignore'`. With recovery on, `fuzzy` matters only for tables recovery
  cannot cover.

**Recommendation: `recovery := true`, `fuzzy := 'warn'`.** Reason: RESTORE is the oracle, so the default
answer should be RESTORE's. A browsing user sees the per-table status and the warning in `duckdb_logs`;
refusing by default would make busy backups unbrowsable until 090's guards exist.

### DQ-14 — Is `mode := 'rebase'` in v1?

Affects 023 D10.

`rebase` re-reads every page of a full whatever its LSN. It is the only repair, the only way through a
recovery fork or a filter change, and the way out of DQ-01 B and DQ-06.

**Recommendation: yes** (about 2 days, 023 task 12).

### DQ-15 — What diff base does a lake born from a copy-only full record?

Affects 023 C6.

Options:
- the base that file's header reports, if it reports the database's current diff base (to verify on
  E1's copy-only sample);
- no base: refuse differentials until a non-copy-only full is applied.

**Recommendation: as drafted**: take the reported base once it is verified, else refuse. Reason: a
differential holds every page changed since its base, which is a superset of the changes since a later
copy-only full, so applying it is correct when the base is right.

### DQ-16 — Which fulls start a generation?

Affects 024 D1, 023 C5. A contradiction inside mssql-ducklake:
- 023 C5 (and D10) said "a non-copy-only full ... starts a generation";
- 024 D1 says any full, copy-only included.

R§6.2 says only "an applied full".

**Recommendation: non-copy-only fulls only.** Reason: COPY_ONLY means "outside the backup sequence".
Counting ad hoc copy-only fulls would let `keep_fulls := m` expire the scheduled history faster than the
user expects.

### DQ-17 — Offer `loaded_diff := 'partial'` at all?

Affects 090 D4, 023 D1 / D7.

`'skip'` is the default (the owner's variant 1). `'partial'` gives fewer stale keys but shows rows twice
and torn LOBs until the next file (E6 §3.4).

**Recommendation: offer it as a non-default option, documented.** Reason: the owner chose skipping
"by default", which implies an alternative may exist, and the code is E6's main variant.

### DQ-18 — Does the Parquet export live in mssql?

Affects 089 D9 and PR 2.

**Recommendation: yes.** Reason: only the reader can write in physical order, so a page's rows sit in
few files. The export writes files and registers nothing, so mssql stays lake-agnostic.

### DQ-19 — `VARIANT` for `sql_variant` and `FLOAT[n]` for `vector`?

*Made moot 2026-11-13 by DQ-43 and spec 093: `TYPE mssql` reads these types the same way, so the
divergence is gone.*

Affects 086 D2. The backup reader would type these columns differently from `TYPE mssql`, which returns
`VARCHAR`.

**Recommendation: yes.** Reason: both are lossless (the base type and precision survive; the exact
vector type). DuckLake stores `VARIANT`, and the importer casts `FLOAT[n]` to `FLOAT[]`. The live
catalog may follow later.

### DQ-20 — How are spatial values returned: Z / M, and the CRS?

*Superseded 2026-11-13 by DQ-45.*

Affects 086 D6.

**Recommendation: 2D WKB, byte-equal to `STAsBinary()`.** Z and M are dropped, as the live catalog
drops them, and documented; curves are refused by name; the column is `GEOMETRY` without a CRS, with an
optional per-column `crs := MAP {…}` that refuses other SRIDs. Reason: parity with `TYPE mssql`, and an
oracle the server provides.

### DQ-21 — How many import entry points?

Affects 022 D1, 023 D1. It is the mssql-ducklake README's question 1.

**Recommendation: as drafted.** `ducklake_import_mssql_backup` takes any data backup and decides from
its header; `ducklake_import_mssql_diff_backup` is the strict form that refuses anything but a
differential. Reason: it keeps the owner's names, gives scripts one call, and gives a schedule that
expects a differential a safety catch.

### DQ-22 — One source database per lake in v1?

Affects 022 D2.1.

**Recommendation: yes.** A `schema_prefix` and per-database `__mssql_sys_<db>` can come later without
changing a v1 lake.

### DQ-23 — Are lake columns nullable?

Affects 022 D3, 023 D5.

**Recommendation: all nullable**, as drafted, with SQL Server's NOT NULL kept in
`__mssql_backup.columns`. Reason: `SET NOT NULL` scans the table in DuckLake, and SQL Server changes
nullability as metadata only.

### DQ-24 — Parquet field ids, or name maps?

Affects 022 D2.3 / D7, and 089 `field_ids`.

Field ids save T·(1 + C) name-map rows per commit, but they mean predicting DuckLake's depth-first ids
for a new table.

**Recommendation: name maps in v1**, as `ducklake_add_data_files` does. Field ids come later, if 022
task 12's commit measurement asks for them (E8 was not run).

### DQ-25 — Which sort orders does the importer propose at creation, given a sort's delete cost?

Affects 022 D5, 089 `order_by`. With DQ-10 the export writes in the table's DuckLake sort order. A sort
the physical read order does not already satisfy forces a sort per unit and scatters a page's rows over
many files. A `DELETE … WHERE _mssql_page IN …` reads the `_mssql_page` column of the files its
min/max cannot exclude, so a scattered page makes it scan more of them: a cost, never a wrong row
(research-ducklake-import §5).

Options:
- (a) the clustered rowstore key, when every key column orders in DuckDB as on disk;
- (b) as drafted: (a) plus an ordered CCI's `ORDER (col)`;
- (c) every clustered key;
- (d) none.

**Recommendation: (a).** Reason: the leaf-chain order already satisfies it, so it is free and keeps a
page's rows in few files. An ordered CCI's order does not hold row by row inside a rowgroup (VertiPaq
reorders), so (b) would sort every rowgroup and spread its rows, which a rowgroup key otherwise finds
in few files. A string key under a collation orders unlike DuckDB. The user can still declare any sort
with DuckLake's own ALTER, at that delete cost.

### DQ-26 — `bucket` overrides at creation?

Affects 022 D5.

The draft refuses them, because a bucket scatters a page's rows over n files, which a delete by
`_mssql_page` then scans.

**Recommendation: allow, with a warning naming the cost.** Reason: under DQ-10 the layout is DuckLake's,
and the importer must write correctly under a bucket spec a user sets later anyway, since manual changes
win. Refusing it at creation saves nothing.

### DQ-27 — Renames on both sides?

Affects 023 D5.

**Recommendation: as drafted.** A SQL Server rename is applied only while the lake name is still the
one the importer last set; a manually renamed lake table keeps its name, with a notice. Reason: the
same "manual changes win" rule as for partitioning.

### DQ-28 — Encrypted lakes in v1?

Affects 022 § Enforcement.

**Recommendation: refuse in v1.** Reason: the export cannot encrypt with DuckLake's per-file keys, and
`ducklake_add_data_files` refuses encrypted catalogs too.

### DQ-29 — An explicit `key_secret := 'name'` override beside scope-then-thumbprint?

Affects 087 D3.

**Recommendation: none in v1.** Reason: one selection rule (the owner's, R§6.1), and a scope already
pins a secret per path.

### DQ-30 — What does `keep_snapshots := n` count?

Affects 024 D2.

**Recommendation: the last *n* import snapshots over all kept generations**, as drafted, plus each kept
generation's full snapshot. Reason: "the last 14 days" is what users mean.

### DQ-31 — The expiry's `dry_run` default

Affects 024 D3.

**Recommendation: `true` for a call by hand.** The automatic policy passes `false`. Reason: an expiry is
irreversible and can drop many snapshots at once. This departs from DuckLake's own default.

### DQ-32 — Does retention leave other writers' snapshots by default (`include_other`)?

Affects 024 D2 / D5.

Retention counts and expires import snapshots only. Other writers' snapshots — users' commits,
DuckLake's own compaction — are expired only when `include_other` names them.

**Recommendation: leave them by default** (owner, 2026-11-05). Reason: they are not import state; a
compaction snapshot references files that later snapshots reference too, so keeping it costs almost
nothing, and a user's snapshot is that user's history.

### DQ-33 — Does the automatic policy also compact after imports?

Affects 024 D4 / D5.

**DECIDED (owner, 2026-11-05): no; expiry only.** Compaction is DuckLake's standard maintenance
(`CHECKPOINT`, `ducklake_merge_adjacent_files`) on the lake's own schedule. Nothing the importer keeps
refers to file positions, so a compaction changes nothing for it. One committed during an import can make
the import's commit conflict. In autocommit `ducklake_mssql_backup_commit` runs validate, DDL, DELETEs,
the SWITCH copy and apply in one transaction on a side connection and retries them up to N times (N =
`import.conflict_retries`, 3 by default; N+1 attempts); inside an explicit transaction the COMMIT fails
and a re-run resumes from the export (022 D1, 023 D11). The docs recommend running maintenance between
imports.

### DQ-34 — The run id in file names?

Affects 022 D4. The owner asked for names keyed by BackupSetGUID / table / chunk.

**Recommendation: keep the run id** (`mssql-<guid>-<run8>-o<object>-p<partition>-u<unit>-<seq>`).
Reason: two concurrent attempts on one lake cannot overwrite each other's files, and resume keys on it.

### DQ-35 — The helper naming family

Affects 022–024. It is the mssql-ducklake README's question 2.

**Recommendation: as drafted.** The owner's user-facing names stay (`ducklake_import_mssql_*`,
`ducklake_mssql_backup_expire`); the helpers use `ducklake_mssql_backup_*`.

### DQ-36 — Committed samples, or a pinned test-data release asset?

**Blocks** 085 PR 1 (task 10: the fuzz seeds and the server-free lane). Affects the mssql README's T1.

**Recommendation: committed samples**, at most 2 MB each and 16 MB in all, each with its generator, its
HEADERONLY output and golden results. Reason: `make test` and the fuzz seeds then work offline on every
platform. Only synthetic data made on a clean instance is ever committed (T4).

**Decided (owner, 2026-11-10):** the samples of `test/data/backup/` (made on a throwaway clean
instance by its `generate.sh`) are committed as they came: 12.9 MB in all, three of them over 2 MB (a
plain full of the smallest database is ~4.4 MB, its system tables ~3 MB), about 3 MB once git
compresses them.

### DQ-37 — `backup_<component>.cpp` source names?

**Blocks** 085 PR 1 (task 1: the skeleton). Affects 085 D16 and CLAUDE.md's file rule, which names only
`mssql_` and `tds_`.

**Recommendation: yes.** `backup_<component>.cpp` is the peer of `tds_<component>.cpp`, and CLAUDE.md's
rule is extended to name it.

### DQ-38 — How does the reader do I/O? — **DECIDED** (owner, 2026-11-09)

**DECIDED: as the Parquet reader does on DuckDB 2.0. Reads are byte ranges (HTTP range requests on
httpfs), adjacent ones coalesced, fetched as `AsyncTask`s on DuckDB's ASYNC pool from a `BLOCKED`
table-function result, through `CachingFileSystem` / `ExternalFileCache`; the open pass fetches the
data stream in parallel ranges, and a compressed chain too where its seek index gives the blocks'
offsets.** Recorded as 085 D3a; +3.5 d on 085 PR 1 (tasks 2, 4, 7).

The draft (D3) read positionally through the FileSystem, which on httpfs is already a range request,
but one at a time, and the open pass as one sequential read of the whole file, the main cost of a
backup on object storage (085 § Risks). The parsers are unchanged: they stay DuckDB-free over spans
(D15), and only the I/O layer is DuckDB's.

**Affects** 085 D3 / D9 / D17 (the fetched ranges are buffer-managed), tasks 2, 4, 7 and acceptance 8;
089's export and 090's recovery read through the same layer.

### DQ-39 — What does an opened backup keep in memory? — **DECIDED** (owner, 2026-11-09)

**DECIDED: at most 0.4 MB of resident memory per GB of backup, 4 GB for a 10 TB backup. The open may
be slow; a bind and a read must be fast.** Recorded as 085 D4a:
- resident while open: the headers, per pass an extent bitmap with ranks (a page's place in O(1)),
  compressed-media checkpoints every 64 blocks, the catalog model, the fuzzy status;
- buffer-managed: the AU index (runs of live extents per allocation unit, sorted at open; replaced
  by DQ-40's per-table IAM chain), liveness applied once and GAM / PFS dropped;
- not kept: page bytes, decoded pages, LOB values, log records;
- E12 decides whether the open reads every page;
- a saved index is a later option at a path the user names (`temp_directory` does not outlive the
  process).

The draft (stage 2) kept 16 bytes per page, about 0.2 % of the backup: 20 GB for 10 TB, buffer-managed
but far past the budget. +2.5 d on 085 PR 1 (task 7 and E12).

### DQ-40 — Which pages are a table's? — **DECIDED** (owner, 2026-11-09)

**DECIDED: the allocation unit's IAM chain, read through the page store, walked lazily at the table's
first scan; the page header is the check at read, not the map; a differential's own pages are read
by their header AU.** Recorded as 085 D4 / D4a; tasks 7a −1 d, 11a +2 d, 24 +0.5 d.

D4 took the page header as the map (E2: right on 10,473 of 10,473 allocated pages), so the AU index
needed every page's header: a 10 TB backup read whole at open, which E12's rank path had just made
unnecessary for the extents. E2 chose the header for differentials, which lack the IAM pages of
unchanged AUs; it did not find the IAM wrong on a live page. Through the page store a differential's
overlay takes the full's IAM pages where its own did not change, and its own pages, indexed from
their headers anyway, keep the header path.

So an ATTACH reads the MTF headers, the allocation pages and the catalog (enough to list the schemas,
tables and views and to bind them with `rcrows` as cardinality), and a table's first scan reads its
IAM pages (one per 4 GB the AU spans) and then its pages. The per-AU runs are buffer-managed and kept
for later scans; D4a's sorted AU index and the resident PFS bitmap (168 MB for 10 TB) are gone.
A striped set is still indexed from its page headers (E12: extents split between families at run
time), and a compressed backup still walks its block chain at open.

**Affects** 085 D4 / D4a, stages 2–4a, § Resources, acceptance 12, tasks 7a / 8 / 11a / 24, § Risks;
089's previous-owner rule already reads the base IAM images (E7); its changed-set pass over the
page headers (089 D3) is unchanged.

### DQ-41 — How is a striped or compressed pass indexed? — **DECIDED** (owner, 2026-11-09)

**DECIDED: by searching it, not by reading it.** Recorded as 085 D4a and E13; task 7a +2.5 d.

D4a and DQ-40 left two backups read whole at open: a striped set (its passes indexed from their page
headers, E12 found no rank per family) and a compressed one (its chain walked, a header per ≤ 64 KB
block, which on object storage reads most of the file). E13 found every pass of the samples
ascending by (file, extent), 210 of 210, each family of a striped set included; in a container
every block of a pass outputs exactly 64 KB from a unit boundary (block *k* = extent group *k*), the
seek index names the pass boundaries, and a block is found from any offset by its next four
plausible headers (0 wrong in 3.6 M probes). So an extent is found by bisection over a family's
groups or a container's blocks, interpolating on the block index where the rank gives it, with the
probes kept as samples: 6–8 requests a cold lookup on the samples, 0.4–1.9 warm; extrapolated, the
open of a 10 TB compressed full reads about 1 GB instead of the whole file.

**Amended the same day (owner, 2026-11-09), after the review of the search:** a block found by
resync from an arbitrary offset can be forged by row data (a stored block carries row bytes
verbatim, so four chained fake headers in a row take a probe; reproduced). By default a container
is therefore not resynced: its groups are read at their data-set offsets through the chain walked
lazily from its start or a seek index entry (checkpoints kept), the search gallops from the nearest
walked sample, and the GAMs are read per interval when first needed, not at ATTACH; a first scan
deep in the file walks the chain to it. The ATTACH option `trust_layout := true` turns E13's resync
search on, for backups whose row data is trusted. A striped set of plain files is unaffected (its
groups are at computed offsets).

The order is checked by every probe; a pass whose order breaks falls back to its header scan.
Pass 2 and a differential's pass stay header-scanned (small; a differential's yields DQ-40's
`(AU, page)` pairs). The chain walk stays for that fallback and `verify`.

**Affects** 085 D4a, stage 2, the block index (now samples), § Rules (MSSQLBAK), § Resources,
acceptance 12, task 7a, § Risks.

**Amended again (owner, 2026-11-29), spec 097 D1-D2:** resync is the default for every container, plain compressed
included ("в основном сценарии этот риск не будет"); measured over R2, a table of 1M rows read 3.3-7x faster and
with 6.3-9x fewer bytes. The chain walk is opt-in, `strict_layout := true` (ATTACH option, function parameter,
setting `mssql_backup_strict_layout`), for a backup whose row data is not trusted; 085's documented `trust_layout`
option is withdrawn in its favour. Encrypted and compressed-TDE blocks hold ciphertext (087 E4c, in #670, not yet on main), which row data
cannot forge. Under the new default the header-scan fallback of a pass whose order breaks and `verify` still walk the
chain.

**Affects** (once spec 097 lands) 085 D4a, the option table (`trust_layout`), § Security ("Does not let row data
steer the block chain"); 087 (its container forms, after #670); 088's scan (D7).

### DQ-42 — Does "no refusals after PR 3" cover storage formats? — **DECIDED** (owner, 2026-11-13)

**DECIDED: types and off-row values only.** After 085 PR 3 every type in a backup reads, as its
DuckDB type once spec 093's kernel lands and as its stored bytes before (085 D13). ROW / PAGE
compression, sparse columns and columnstore are storage formats and keep their named refusals until
086 / 088.

**Affects** 085 PR 3, spec 093 (scope), 086 (unchanged).

### DQ-43 — `sql_variant` in `TYPE mssql` too? — **DECIDED** (owner, 2026-11-13)

**DECIDED: `VARIANT` on both paths, breaking accepted.** The base value keeps its own type;
`time(7)` inside keeps its nanoseconds (`TIME_NANOS`); a write of a value SQL Server's `sql_variant`
cannot hold is refused by name.

**Affects** spec 093 D3 (T1, T2), #354, #515 (Types); makes DQ-19 moot.

### DQ-44 — `datetime2(7)` outside 1677 – 2262? — **DECIDED** (owner, 2026-11-13)

**DECIDED:**
- inside a `VARIANT`, per value: `TIMESTAMP_NANOS` inside the range, else `TIMESTAMP_MICROS`; never NULL;
- a plain column keeps `TIMESTAMP_NS` by default and logs one `WARNING` per column on an out-of-range
  value (today a silent NULL, #168; a temporal table's `ValidTo` is the common case);
- `mssql_datetime2_7_as = 'timestamp_ns' | 'timestamp'`, the setting, with the ATTACH option
  `datetime2_7_as` beside it (the house form, as `client_transcode` is to `mssql_client_transcode`),
  read at ATTACH;
  `'timestamp'` reads microseconds over 0001 – 9999, as `time(7)` / `datetimeoffset(7)` are read;
- the backup scan follows the same setting.

**Affects** spec 093 D3, D8 (T9).

### DQ-45 — Spatial: CRS, Z / M, curves, CTAS? — **DECIDED** (owner, 2026-11-13)

**DECIDED:** `geography` → `GEOMETRY('OGC:CRS84')` for the whole column (amended below); `geometry` → `GEOMETRY` with
no CRS (a column declares no SRID, the bind sees no values); a CTAS from `GEOMETRY` creates
`geometry`; a curve or `FullGlobe` value is an error naming the column and the escape hatch
`geometry_as := 'blob'` (ATTACH option, `mssql_backup_scan` parameter: the whole column as bytes); no
linearisation. Both paths read the stored MS-SSCLRT bytes, so Z / M are kept. Full support, both
paths (2026-11-12).

**Affects** spec 093 D6 (T5, T6, T8); supersedes DQ-20 and 086 D6.

**Amended the same day (owner, 2026-11-13: "это одно и то же"):** first decided as `EPSG:4326`. At
the DuckDB pin `EPSG:4326` cannot be written in SQL without the spatial extension and fails a
GeoParquet write, so the label is `OGC:CRS84`: the same WGS 84, longitude first, built in (spec 093
§ Why `OGC:CRS84`). The rest of DQ-45 stands.

**Amended (owner, 2026-11-20, on G1 / K1):**
- a curve or `FullGlobe` value read as `GEOMETRY` is NULL with one WARNING per column per scan, not an
  error ("так не пойдет": a query is not failed for a value);
- `geometry_as` takes `'geometry'` (default), `'wkb'` (ISO WKB as BLOB, curves included) and `'native'`
  (the MS-SSCLRT bytes, the first `'blob'`), on both paths;
- a stored POINT EMPTY is POINT EMPTY;
- the lake's CRS (DuckLake keeps none, K1) is an explicit import parameter of mssql-ducklake, off by
  default; a column rarely mixes SRIDs.

### DQ-46 — 085 PR 3's open points — **DECIDED** (owner, 2026-11-13)

**DECIDED as recommended by PR 3's recon:**
- `_mssql_lob` is NULL when a row has no off-row value, maps every off-row column of the row (not only
  the projected ones), keeps leaves as nodes, and is keyed by catalog column id;
- values between 2047 MiB and 2^31 − 1 bytes are read: the cap is raised on the backup path only;
- a code-page value whose UTF-8 passes 4 GiB is refused by name (a DuckDB limit);
- a ~1 MB LOB sample may be committed;
- a Pending or torn LOB page is refused by name until 090;
- about 9 days, plus a day of experiments (M1 – M4) first.

**Affects** 085 PR 3 (recorded in 085's spec by that PR).

### DQ-47 — How does an importer apply a differential? — **DECIDED** (owner, 2026-11-17)

**DECIDED: the importer names the full backup the differential is based on, and the reader gives it
the changes between two states -- schema first, then rows -- through functions in DuckLake's shape,
on an attached backup (or a path with `diff :=`), whatever the ATTACH's mode.** Reached during 085 PR 4c
(the overlay).

A differential is cumulative since its base full (its DCM resets only at a full without `COPY_ONLY`):
`full + diff_N` alone is the state at diff N, whatever came between. An importer that loads a full
once a day and a differential every hour therefore needs the change between the last state it applied
and the new one, not between the full and the new differential, or it would delete and insert again
what an earlier differential already brought.

- **Two states, as versions of a history (DQ-48).** A state is a full backup, with or without a
  differential over it; an attached history numbers them. The new state is the one attached (or the
  end version); the old one is the version the importer applied last (the start version). The next
  day's full is applied as the change since yesterday's last differential, about an hour of work, not a
  reload; two fulls in a row the same way. Without a start the old state is the attached full alone.
  Only the pages of the new state whose `m_lsn` is past the old state's checkpoint (089's W) are
  compared, their old versions read from the old state; a skipped file costs nothing. This holds while
  the two states are of one database whose LSNs only grow (the same family GUID and recovery fork,
  checked first, with the chain of each state): a database restored, recreated or on another fork makes
  every table `reload`, said by name, never guessed. An attached backup always reads as one state;
  there is no row-change mode on ATTACH.
- **Open, for mssql-ducklake**: how each change lands in DuckLake -- a schema change as DuckLake's
  `ALTER TABLE` (add / drop / rename column, rename table, type widening; its history kept), and a
  `reload` as a table recreated under the same name -- to be checked on a prototype there (time travel
  by name across the recreation, old files gone only at expiry).
- **Schema changes first**: `mssql_backup_schema_changes(catalog [, start, end])` compares the two
  catalogs by `object_id` and `column_id` (a rename is a rename): `table_created`, `table_dropped`,
  `table_renamed`, `column_added`, `column_dropped`, `column_renamed`, `column_type_changed`,
  `column_nullability_changed`, each with its old and new description; and the views alike (owner,
  2026-11-17: how a lake learns a view or table was dropped is this function, not one of its own):
  `view_created`, `view_dropped`, `view_renamed`, `view_definition_changed` (its T-SQL old and new, which
  a lake keeps though it cannot run it), `view_indexed` / `view_unindexed` (an indexed view's stored
  rows appear or go: a `table_created` / `table_dropped` of its rows for an importer that keeps them). A change that cannot be
  expressed row by row -- a type change that rewrites the rows, a table rebuilt under a new object id, a
  partition SWITCH -- marks the table `reload`: its row changes are then its whole new content, and the
  importer rebuilds it. As built (PR 4c-3a, measured on the oracle fixture): a type change that rewrites the rows
  and an index rebuild write every page anew, so the row changes see them and neither is a reload; a
  partition switched *in* is (its pages keep their LSNs), a switch *out* and a TRUNCATE are DQ-49's
  events.
- **Measured for the row changes (lob_changes.sql, 2022):** a change to a value stored off row -- the
  whole varchar(max) replaced, `.WRITE` appending or overwriting in place, `UPDATETEXT` on a text, a
  varbinary(max) replaced at its length -- rewrites LOB pages only: the data row's page and its LSN
  stay as they were, and for all but the appending `.WRITE` so do the tree's node pages (the leaves
  change). Only a value that grows from in row to off row rewrites the data page. So the changed data
  pages alone miss them, silently: for a table whose LOB / row-overflow pages changed, a row is also a
  candidate when its value tree touches a changed LOB page (a map-only pass over the newer state's data
  pages and tree nodes, the leaves not read), and its two versions are compared by their assembled
  values, not by the tree. The importer applies the DDL before the rows.
- **Row changes, in the new schema**, as DuckLake names them: `mssql_backup_table_changes(catalog,
  schema, table [, start, end])` (versions or timestamps, as `ducklake_table_changes`) with `change_type` `'insert'`, `'delete'`, `'update_preimage'`,
  `'update_postimage'`; `mssql_backup_table_insertions` / `_deletions` the rows an importer inserts /
  deletes (an update in both: delete the old row, insert the new). Rows are matched by `_mssql_rid` (a
  clustered table's key; a heap's physical place, so a heap row the server moved reads as a delete and
  an insert -- documented, not a fault). A deleted row's old values are laid on the new schema by
  `column_id` (a dropped column gone, an added one NULL); its key and `_mssql_rid` are always there,
  which is what a delete in the lake needs. A metadata-only `ADD` / `DROP COLUMN` changes no row. A
  created table is `table_created` plus all its rows as inserts; a dropped one `table_dropped` and no
  rows. The functions take a path and `diff :=` too, as every file function does. With no differential
  (a full attached alone, or a path without `diff :=`) the two states are the same and every function
  returns an empty set, not an error (owner, 2026-11-17): an importer can call them on every file.

**Why.** The lake then deletes only the rows that changed, by their key, which DuckLake's file
statistics prune well, instead of every row of every changed page by `_mssql_page` across thousands of
files (089 needs 10); and the importer keeps no mirror of the allocation pages and no previous-owner
logic (089 needs 3, 4, 6, 9, 12): the reader works them out from the full it is given. The cost: the
full's file must stay at hand while its differentials are applied, and the old versions of the changed
pages are read from it (about the differential's size again).

**Affects** 085 (PR 4c-3: `mssql_backup_schema_changes`, then the three row-change functions, over
DQ-48's versions); 089 (its lake-as-base contract becomes the fallback for a full no longer at hand, or is
retired -- to be decided when 089 is revisited); mssql-ducklake 022-024 (the importer's apply step: DDL
from the schema changes, then `DELETE … WHERE <key> IN` the deletions and `INSERT` the insertions), to
be told.

### DQ-48 — Time travel over backups? — **DECIDED** (owner, 2026-11-17)

**DECIDED: a set of backups of one database attaches as one catalog with a history; DuckDB's `AT
(TIMESTAMP => …)` / `AT (VERSION => …)` picks a state.**

- `ATTACH 's3://bak/sales/*.bak' AS b (TYPE mssql_backup, history true)` reads the headers of every file
  (cheap) and orders the states: each full, and each differential over it, is a version, at its
  backup's finish time. `mssql_backup_snapshots('b')` lists them, as `ducklake_snapshots`.
- A query without `AT` reads the latest state. `AT (TIMESTAMP => T)` reads the latest state finished by
  T -- a full, or a differential over the full it names as its base (a copy-only full is a state of
  its own and never a differential's base: with F at 00:00, a copy-only C at 02:00 and D at 03:00 over
  F, T = 03:30 reads F + D, never C + D); `AT (VERSION => n)` the n-th
  (`Catalog::SupportsTimeTravel`, the AT clause reaching `LookupEntry`). A state's overlay (task 24) is
  built at its first query and cached.
- DQ-47's change functions take two versions or timestamps of the history, as `ducklake_table_changes`.
- Owner, 2026-11-17 (on PR 4c-2's plan): a version's number is its position among the files, stable
  while backups are only added, and a time or the files is what an importer keeps; a copy-only full is
  a version (no differential lies over it); and, as DuckLake's, `bk.snapshots()` beside
  `mssql_backup_snapshots('bk')`, with `snapshot_version` / `snapshot_time` on the ATTACH for the version
  read without AT. New backups are taken in by `mssql_backup_refresh('bk')` (owner, the same day,
  replacing "attach again"; not a glob expanded on every statement, a LIST of an object store per
  query): the glob expanded again, the headers of new or changed files read, the others kept; the
  versions renumbered, a version already read kept by its backups (not its number).
- **The importer** (owner, 2026-11-17): one ATTACH of the folder (`history true`) for the database's
  life; on a schedule `mssql_backup_refresh`, then the versions after the last one imported (by time or
  files, from `snapshots()`), each applied through DQ-47's change functions from the version applied last
  to it -- a differential over the same full, a new full, alike; `history_break` a reload. The modes
  (DQ-49) and the tables are arguments of the import (mssql-ducklake), per table, not ATTACHes: no
  row-change mode, no marker column, no second catalog.

**Affects** 085 (PR 4c-2: the history ATTACH, `mssql_backup_snapshots`, `AT`; PR 4c-3: DQ-47 over it).

### DQ-49 — Tables the lake accumulates while the source purges them? — **DECIDED** (owner, 2026-11-17)

**DECIDED: the importer has a mode per table -- `mirror` (the default: inserts, updates and deletes
applied), `accumulate` (no delete applied: what was ever there stays) and `retain` (a delete of a row
older than a threshold on a column, against the backup's time, is a purge and is not applied; a delete
of a newer row is).** An OLTP system writes `events` or `order_items` and every few months purges what
is older than a year or so, for its own speed, while the lake is to keep years of it.

- An update is still applied in every mode (a delete of the old row and an insert of the new one, by
  key): only deletes are judged.
- **The reader names a purge that is not row by row**: `TRUNCATE` and a partition `SWITCH OUT` (a
  sliding window) are explicit events of `mssql_backup_schema_changes` (`table_truncated`,
  `partition_switched_out`, with the partitions concerned), not a `reload`: for an `accumulate` /
  `retain` table a reload would drop what the lake keeps, so the importer applies only that table's
  inserts after such an event.
- Deleted rows carry their old values in full (DQ-47), so `retain` is judged on them.
- DuckLake's snapshot expiry (024) does not touch them: they are not deleted in the lake.
- **Deletes and updates, from the row changes (DQ-47)**: an update (`update_preimage` +
  `update_postimage`, or a delete and an insert of one key in one change set) replaces the lake's row
  of that key in every mode -- else the key would be there twice; a delete with no insert of its key is
  skipped in `accumulate`, and in `retain` when the row is older than the threshold. A purge (`DELETE …
  WHERE created_at < …`) is many such deletes in the next file, skipped; a skipped file or the next
  full changes nothing, the change being between two versions.
- **Schema evolution of an `accumulate` / `retain` table**: the lake holds rows of every past schema,
  so its schema only grows. A column added: added in the lake, its older rows what the source holds for
  them -- the default only where SQL Server backfills it, a metadata-only `ADD … NOT NULL DEFAULT x` or an
  `ADD … DEFAULT x WITH VALUES` (every older row reads x, the archived ones of an `accumulate` / `retain`
  table included), NULL otherwise: a nullable column added with a default and without `WITH VALUES`
  leaves the older rows NULL, the default governing later inserts only (review of #575). The default is
  the lake column's for later inserts either way. A column dropped at
  the source: kept in the lake (older rows have values), NULL in new rows. A column renamed (one
  `column_id`): renamed in the lake. A type widened: widened in the lake (DuckLake's type promotion), no
  rewrite. A type narrowed or changed incompatibly: the column rewritten when every kept value casts
  (below), else never -- the old column kept, and the new values in a new column `<name>__v2` (owner,
  2026-11-17). A table
  dropped at the source: kept in the lake, marked inactive. A table recreated under its name (a new
  object id): its rows appended to the same lake table when the schema is compatible by these rules,
  else to a new one. A `reload` (the history broken, DQ-48): an upsert by key from the new state, never a
  delete -- rows no longer at the source stay.
- **Applying changes to DuckLake** (its documentation, checked 2026-11-17): an update goes in as
  `MERGE` / `UPDATE`, never DELETE + INSERT, so DuckLake keeps the row's `rowid` (row lineage) and its
  own change feed (`table_changes`) reports `update_preimage` / `update_postimage`; deletes as DELETE by
  key, inserts as INSERT; all of one backup version in one DuckLake transaction (one snapshot), its DDL
  first, in this order: renames (through a temporary name for a swap or a chain), drops (`mirror`
  only), adds, type changes, then the rows. A rename is DuckLake's `RENAME COLUMN` / `RENAME TO` (DQ-27
  for tables), no rewrite; an added column is `ADD COLUMN`, its rows already there what the source holds
  (above: the default where SQL Server backfills it, a metadata-only `ADD … NOT NULL DEFAULT x` or
  `WITH VALUES`, else NULL); a column dropped and added again under its name in an `accumulate` / `retain` table, the old
  one kept, is `<name>__v2`. DuckLake's type promotion is narrow -- integer widening and float32 to
  float64 only, no decimal precision, no string length -- so **a type change is applied by rewriting
  the column** (owner, 2026-11-17), as a large SQL Server table's column is changed: in one snapshot,
  `RENAME COLUMN c TO c__old`, `ADD COLUMN c <new type>`, `UPDATE … SET c = CAST(c__old AS <new type>)`,
  `DROP COLUMN c__old`. The rows keep their `rowid` (an UPDATE); the table's files are rewritten once,
  the old ones gone at expiry; `table_changes` shows every row updated, which they are. In an
  `accumulate` / `retain` table the same when the cast holds for every row kept; when any does not
  (a narrowing, an incompatible type) nothing is rewritten: the old column stays and new values go to
  `<name>__v2`. Wide lake types from the start (`DECIMAL(38,s)`, `BIGINT`) are an importer option for a
  table whose types change often, not the default.
- **Large batches of inserts as files** (owner, 2026-11-17): when a version brings more new rows to a
  table than a threshold (about a row group or a target file size, configurable), the importer writes
  them as Parquet itself -- `COPY (SELECT * EXCLUDE (change_type) FROM mssql_backup_table_changes(…)
  WHERE change_type = 'insert' AND <key> NOT IN (the keys of the change set's deletes) ORDER BY <date or
  key>) TO … (FORMAT parquet, PARTITION_BY (…))`, streamed and parallel: the true inserts only -- a key
  the change set does not also delete --, never `_insertions`, which holds the updates' new rows too.
  Every replacement goes through `MERGE`, both shapes of one: an `update_preimage` / `update_postimage`
  pair, and a delete and an insert of one key in one change set (above; a heap row the server moved, a
  row deleted and inserted again); the importer classifies the change set by key before it splits it
  (review of #575: a replacement in both would land twice) -- and registers
  them with `ducklake_add_data_files`, in the version's one transaction with its DDL, `MERGE` and
  `DELETE`; fewer rows go in as INSERT. The natural path for `accumulate` / `retain` tables (mostly inserts), and for a
  `mirror` table's first import or reload. Files sorted and partitioned this way keep DuckLake's
  min/max narrow and need little merging. Open, for the mssql-ducklake prototype: `add_data_files`
  in one transaction with DELETE / MERGE / ALTER; with a partitioned table (the files' partition values
  matching the table's); the files' schema against the table's after that transaction's DDL; who owns
  the files once added (expiry, drop); `rowid`s of the added rows for later MERGEs.
- **Modes per table in one import** (owner, 2026-11-17, replacing "two imports, an ATTACH per mode"):
  the import function takes the tables and each one's mode (`mirror` the default, `accumulate`,
  `retain` with its column and threshold) over one attached history. The ATTACH's filters
  (`schema_filter` / `table_filter`, and `schema_exclude` / `table_exclude` of TYPE mssql_backup, #576) only
  narrow what the catalog is built for, a large database's memory; the mode is never an ATTACH option.

**Affects** mssql-ducklake 022-024 (the modes, per table; the schema-evolution rules), 085 PR 4c-3 (the
two events), the exclude filters (their own PR).

### DQ-50 — Procedures, functions and triggers? — **FOLLOW-UP** (owner, 2026-11-17)

**A follow-up, not 085's: a backup's modules -- stored procedures, scalar and table-valued functions,
triggers (DML and DDL), with their T-SQL -- listed as `mssql_backup_views` lists views, so a history
shows what changed in them as well as in the data.** A lake keeps the text though it cannot run it.

- A listing, `mssql_backup_modules(path)` (and `bk.modules()`): schema, name, type (`P`, `FN`, `IF`,
  `TF`, `TR`, …), the parent table of a DML trigger, created / modified dates, `definition` (the module's
  `sysobjvalues` valclass 1 text, read on demand when off row, as a view's; NULL `WITH ENCRYPTION`), and
  a CLR module's assembly method instead of a definition. `mssql_backup_catalog` already serves those
  rows of `sysobjvalues` (DQ-11's revision).
- In DQ-47's `schema_changes`: `module_created`, `module_dropped`, `module_renamed`,
  `module_definition_changed` (old and new text), as the views' events.
- With issue #210 (the same objects in a `TYPE mssql` catalog, from the server's `sys.sql_modules`):
  one shape of listing on both sides, so a live database and its backups answer alike. What the two
  share is the listing only: #210 also means calling the server's functions and procedures from DuckDB
  -- OUT parameters, procedures returning result sets (tables), scalar functions called for many rows
  at once rather than per row, volatility (what DuckDB may fold, cache or reorder), errors and
  transactions -- a design of its own there; a backup's modules are text and are never called.

**Affects** a follow-up spec (with #210); 085 PR 4c-3 leaves room for the module events in
`schema_changes`.

### DQ-52 — The import of a log chain: what is the base? — **DECIDED IN PRINCIPLE** (owner, 2026-12-03)

**DECIDED: the files are the base, not the lake.** The importer can rely on the chain from the last
full to the last log backup being kept. Each applied file (full, differential or log backup) is one
lake snapshot, holding what `RESTORE … WITH RECOVERY` gives at its end. An import is the row changes
between the lake's chain point P and the new file's Q, both states recovered from the files: 090's
restore mode, run over a chain of log backups. This supersedes R§6.2's "the lake is the base state,
earlier files are never read" for the import. It retires 089's and 090's lake modes: stale and
pending pages, base files, allocation images and the catalog mirror in the lake, LOBs rebuilt from
the lake's bytes. A log backup no longer waits for phase 4 (R§8).

- E25 (`research/experiments/E25-log-chain.md`):
  - the log chain runs straight across a new full, and log backups are ordered by continuity, not by
    CheckpointLSN;
  - the page rule is exact between quiescent fulls and differentials;
  - P's side must come from the files, because the lake's row locations go stale on every move
    (22,000 rows of a rebuild, thousands from page splits);
  - a transaction open at P moves P's watermark back to its first LSN;
  - DDL is rows of the catalog's base tables;
  - a BULK_LOGGED load's pages are only in the log backup's data section.
- The design, the chain's cases (holes, a new full, a copy-only full, a history break), the lake side
  (a snapshot per file, the imports table, pruning) and the spec changes:
  `../090-backup-tail-recovery/files-as-base.md`.
- **Open** (the owner's): the delete path in the lake (by key or `_mssql_rid`, not `_mssql_page`),
  who keeps the old chain until the lake stands on a new full, pruning defaults, and points finer
  than a file.

**Affects** 089 (PR 1's lake-mode reader dropped; the chain check given a rule for log backups; the export re-cut), 090 (restore
mode first, then chain mode; lake mode dropped), 085 (the backup kind from SCIN, E25 §6), mssql-ducklake
022–024.

### DQ-53 — Where does the import live, and what does 089 become? — **DECIDED** (owner, 2026-12-17)

**DECIDED: 089 is revised into the change feed and its applier, and the applier lives in this
extension.** DuckLake is the first target. Iceberg targets (Unity Catalog, OneLake) come in a later
version.

- **089 revised** ([spec](../089-backup-incremental-api/spec.md), 2026-12-17). Of the 2026-11-05 draft
  the lake-mode reader is dropped (DQ-52 had cut it), the chain check function is folded into the
  applier's first step, and the Parquet export is deferred until a measurement asks for it. In its
  place:
  - the reader completes the change feed of DQ-47 / DQ-48: row changes over recovered states, clustered
    columnstore row changes, `mssql_backup_changed_tables`, `mssql_backup_indexes`, the
    `table_key_changed` event, `rid_moves`;
  - an applier, `mssql_backup_apply(source, target)`, writes it into an attached DuckLake through
    DuckDB's own SQL, one DuckLake transaction per source version, with DQ-49's modes and a registry in
    the lake.
- **The applier lives in mssql-extension** (owner: "очень много чего завязано на сам ридер бекапов").
  This supersedes the owner's note of 2026-11-11 that the import is mssql-ducklake's (recorded in
  mssql-ducklake's `specs/025-frozen-history/spec.md`). mssql-ducklake 022–025 (PRs #56, #57) are
  superseded. What they settled and still holds is carried into 089: 022 D5's partition proposal,
  DQ-08, DQ-16, DQ-22, DQ-23, DQ-25–27, DQ-30–33.
- **Rows are matched by key in the lake** (DQ-52's open point 1). The key is the unique clustered index,
  else the primary key or a unique index, each with NOT NULL key columns whose DuckDB type holds their
  values one to one. A keyless table keeps `_mssql_rid`, and a row whose rid changed reaches the lake
  as an update linked to its old rid (089's `rid_moves`, a pairing by values the reader does not do
  today). There is no `_mssql_page` or `_mssql_lob` in the lake.
- **Retired with the lake-mode reader**: DQ-01, DQ-05, DQ-06, DQ-09, DQ-12, DQ-15 (a lake's diff base:
  P is read from the files), DQ-17, DQ-21 (one CALL replaces the PRAGMAs), DQ-34 and DQ-35 (the old
  helpers' run ids and names). DQ-18 and DQ-24 wait with the export. DQ-14 becomes 089 D7's reload by
  key. DQ-28 lost its reason (DuckLake writes every file itself) and is revisited by a test.
- **The first load and the history log** (owner, the same day): `initial_load` defaults to
  `'per_table'` (each table its own commit, the first point reached over several snapshots, resumable
  by table), and a per-table `keep_history` log (every row change, append-only) is in v1 beside DQ-49's
  modes.
- **Review of #802** (oluies, 2026-12-17; folded into 089 the same day). A delete an `accumulate` /
  `retain` table keeps leaves the row archived (`_mssql_deleted_at`), out of every later match, and an
  update whose key changed is applied as a delete and an insert (089 D3); both refine DQ-49, and the
  owner confirmed both on 2026-12-18. A change to `mirror` deletes the archived rows; a TRUNCATE or
  SWITCH OUT is applied before the rows, as DQ-49 says; an update that changes no value is dropped.
  `rid_moves` pairs rows by their values before their rids. A key change at the source, and a table's
  steps into and out of `as_read`, go through D7's comparison. `__history` logs both rows of an update
  and needs no baseline. Every commit of the applier updates one registry row, so two appliers always
  conflict. Retention keeps a snapshot any rule keeps, through `mssql_backup_expire`. 089 PR 1 splits
  into four PRs with a feed check of its own.
- **Open, the owner's** (089 § Open points): the pruning defaults, and closing mssql-ducklake #56 / #57.

**Affects** 089 (rewritten), 090 (chain mode: a version's recovered state built once per apply step),
085 / 088 (the change feed's additions, built under 089), mssql-ducklake 022–025 (superseded).

## Settled during the consistency pass (no question)

RESEARCH or an experiment already answers these, and the drafts were aligned to it:

- **No dirt in the lake** (R§4):
  - the importer always refuses an inconsistent file. 022's `fuzzy := 'allow'` is gone; the
    counterfactual is a test-only switch;
  - a TDE backup is refused until E10 (087 D9);
  - a table recovery cannot cover refuses the whole file (090 D7).
- **An unresolved LOB node**: the old value and its map are kept only when the node lies on a page that
  a loaded differential's recovery marks stale (E6 rule 8 amended), and the page is reported `stale` with
  reason `lob`. Otherwise the value is refused by name (E1 rule 7). 023 D6 said "keep" in every case, and
  089 mentioned a `lob_unresolved` parameter that 090 never defined. Both are fixed.
- **Database identity** is the FamilyGUID (R§3) plus the RecoveryForkID (023 C1). 089's chain check also
  takes the base LSN (R§3 "DifferentialBaseGUID, base LSN, FamilyGUID"). 085 reports the fork id once
  its task 3 locates it. The check fails closed (089 D7): while the file's fork id cannot be read,
  every apply by LSN, a differential or a full applied incrementally, is refused, and the way out is a
  full imported as a new base (rebase), which takes no LSN from the lake's chain; a rebase lets fulls
  in, but differentials stay refused until 085 reads the fork id. When the lake has no fork recorded
  but the file's can be read, the apply is refused, and a rebase on a full records it.
- **No page LSN is stored** (owner, 2026-11-05; R§6.2 point 4). Which pages changed is decided by the
  file (the DCM and `m_lsn > since_lsn`, 089 D3) plus `pending_pages` / `stale_pages`; lake tables do
  not get `_mssql_page_lsn`, and 089's export writes the data files only.
- **Deletes are DuckLake's own `DELETE` by `_mssql_page`** (owner, 2026-11-05), each page in the table
  of the AU the base IAM image names (089 need 6), run before the file's new files are registered.
  The delete set is 089's `changed`, `freed`, `dead_au`, `gone_au`, `dead_rowgroup` and 090's
  `pending_applied` rows with `holds_rows` (data pages and rowgroup keys only); `au_moved` rows feed
  a SWITCH's copy.
- **Columnstore locators** (owner, 2026-11-05; 088 D3): a compressed row's `_mssql_page` is its
  rowgroup key, `02` + 16 hex digits of rowset id + 8 of rowgroup, and its `_mssql_rid` is the `BLOB`
  `0x02 ‖ u64 rowset_id ‖ u32 rowgroup ‖ u32 tuple`; the rowset id is in both because rowgroup ids
  are numbered per partition and one lake table holds every partition. A delete-bitmap entry deletes
  `WHERE _mssql_page = <rowgroup key> AND _mssql_rid IN (…)`.
- **Resources** (owner, 2026-11-06; 085 D17, 022 D12): DuckDB's `memory_limit` and `threads`, both
  global, are the ceiling; whatever grows with the input is buffer-managed and spills; parallelism is
  `threads`, throttled by memory, and out of temp space a file is refused by name. A call's
  `max_memory` / `max_threads` (the reader's scan, export and recovering functions, the importer's
  export and commit; DuckDB's limits by default, clamped to them) bound the reader's and the
  importer's own allocations and concurrency, not the DuckDB statements an import runs, which only
  `operator_memory_limit` on the importer's side connections narrows. `max_memory` is the whole
  budget: the side connections get `operator_memory_limit = max_memory / 2`, the reader's and the
  importer's own reservations stay under the other half, and the export's writers take half of that
  (F from `max_memory` / 4). A reservation that does not fit waits for other units, and one that
  cannot fit alone is refused by name, naming `max_memory` and `temp_directory`.
- **Code pages** (owner, 2026-11-06): the transcode is a vectorized kernel over tables generated from
  SQL Server's own CAST. Spec 091 (SQL Server code pages, generated tables and vectorized kernels)
  builds them; 085 and 086 reuse them (085 D7, 086 D9).
- **E7 integrated**:
  - where the partitioning lives (085);
  - the ownership rule, `au_moved`, the dead-AU clause and the maintenance evidence (089);
  - a row's AU is its page's AU in the base IAM image, a columnstore row's rowset is in its rowgroup
    key, nothing per row (023);
  - SWITCH as a lake-side copy (023), per DQ-10.
- **One vocabulary across the series**:
  - `position` (was 022's `backup_set`);
  - `loaded_diff` (was 023's `diff_tail`);
  - `reflected_lsn` (was `prev_last_lsn`);
  - `base :=` with 089's fixed file names (was `catalog_base`, `lob_side`, `alloc_base`, `pending`);
  - `xids`;
  - `mssql_backup_tables(path)` lists every table, `type` saying which (`mssql_backup_catalog` takes a table);
  - pending pages come from `mssql_backup_pending_pages`, not from the export.
- **The stale set** is lake state, not a reader input. The importer checks healing (089 D10, 023 D7);
  a failed check is a named error at that file, the way out a rebase (DQ-06, accepted).
- **Experiments**: E8 (the commit cost) was not run; E9 (`json`), E10 (the TDE log tail) and E11
  (columnstore in differentials) are planned, and R§12 lists them.

## Where each question came from

| source | items → DQ |
|---|---|
| mssql README decisions 1–14 | 1 → 13, 2 → 04, 3 → 11, 4 → 37, 5 → 19, 6 → 20, 7 → 29, 8 → 02, 9 → 12, 10 → 01, 11 → 18, 12 → 13, 13 → 03, 14 → 36 |
| mssql-ducklake README questions 1–4 | 1 → 21, 2 → 35, 3 → 08, 4 → 09 |
| 022 questions 1–10 | 1 → 34, 2 → 24, 3 → 02, 4 → 23, 5 → settled (no dirt), 6 → 22, 7 → 26, 8 → 25, 9 → 11, 10 → 28 |
| 023 questions 1–6 | 1 → 15, 2 → 27, 3 → 17, 4 → 07, 5 → 08, 6 → 14 |
| 024 questions 1–5 | 1 → 30, 2 → 16, 3 → 31, 4 → 32, 5 → 33 |
| E7 (datetimeoffset) | → 10, decided |
| found in this pass | DQ-01's three-way split (E1 rule 8 vs 089 vs 022), DQ-02's shape split, DQ-05, DQ-06 (090 vs 023), DQ-07 (090 vs 023), DQ-16 (023 vs 024) |
