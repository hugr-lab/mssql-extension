# Spec 088: columnstore tables

Status: **draft**, 2026-11-05; revised 2026-11-28 after E5b (the format on 2019 and 2022) and E11 (columnstore
in differentials and fuzzy backups). In progress: tasks 1-7a built (#705, 2026-12-01; its review below). Order (owner, 2026-11-19): after 087,
before 089 and 090.
Depends on spec 085 (pages, LOB reader, the MS-XCA decoder, the differential overlay) and on 086 PR 1's CD
records (merged). Series overview: `../README.md`. Markers and source abbreviations as in 085.

## Problem

Columnstore is **required** (owner, R§10.4). Spec 085 lists a clustered columnstore table and refuses
its scan. E5 decoded the whole format clean-room: 21 tables in three backups, 3.74 M rows, 168 column
checks, every one equal to the server's `SELECT` as a multiset, byte for byte in canonical form
(E5§1, §4) **(2025)**. E5b ran E5's batches on 2019 and 2022 and read every table equal to the server, with
the decoder unchanged (`E5b-columnstore-versions.md`). E11 did the same with each operation's full and
differential backups read as one state, 105 of 105 checks equal (`E11-columnstore-diff.md`). This spec turns
E5's decoder into the reader's columnstore path.

## Scope

In: clustered columnstore indexes (CCI), `COLUMNSTORE` and `COLUMNSTORE_ARCHIVE`, every rowgroup state,
delete bitmaps, delta stores, partitions, ordered CCI, every type a CCI accepts, `(max)` values in
and off row; the locators the lake needs; a CCI read through `diff :=` (085's overlay, E11). A CCI table is an
entry of an attached backup's catalog (`FROM bk.dbo.t`, owner 2026-11-22: the catalog is the primary
interface), read by the same scan as `mssql_backup_scan` and `mssql_backup_catalog`; `mssql_backup_tables` reports it
`decodable` from this spec on. No table read is refused (owner, 2026-11-22): what the
decoder does not know becomes NULL with a WARNING (D5).

Out: reading a nonclustered columnstore (NCCI) as a table. An NCCI duplicates columns of a rowstore
table whose base rowset 085 reads; the scan ignores it. E5's NCCI decoding (delete buffers, locators,
index-record delta stores) stays in the experiment. Native `json` text (086's spike) applies here
unchanged: a CCI stores the same binary (E5§6.2).

## The format (E5§3, quoted; every fact **(2025)** unless marked)

**Pieces.** `sysrowsets` rows with `idmajor` = object, `idminor` = index id, `numpart` = partition:

| `ownertype` | rowset | `cmprlevel` | layout |
|---|---|---|---|
| 1 | the columnstore itself | 3 COLUMNSTORE, 4 COLUMNSTORE_ARCHIVE | no pages of its own; segments and dictionaries live in its LOB allocation unit |
| 2 | delete bitmap | 2 (PAGE) | (rowgroup id, tuple id); CD records |
| 3 | delta store, one per OPEN or CLOSED rowgroup (CLOSED seen in E11: 1,048,576 rows, status 258, read as an OPEN one; a TOMBSTONE's old one remains until a REORGANIZE removes it, E11) | 0 | B-tree of data records (CCI) |
| 4 | delete buffer (NCCI only) | 0 | not read here |

- `syscsrowgroups` (obj 35): `hobt_id`, `segment_id` (= rowgroup id), `version`, `ds_hobtid` (the delta
  store of an OPEN or TOMBSTONE rowgroup, E5§3.1), `row_count`, `status`, `flags`, … State = `status & 0xFF`:
  1 OPEN, 2 CLOSED, 3 COMPRESSED, 4 TOMBSTONE (matched the DMV on 30 rowgroups; the high byte varies with how
  the rowgroup was made, e.g. 515 / 1283 / 1539 / 1795 all COMPRESSED, E11).
- `syscscolsegments` (obj 62): `hobt_id, column_id, segment_id, version, encoding_type, row_count,
  status, base_id, magnitude (float), primary_dictionary_id, secondary_dictionary_id, min_data_id,
  max_data_id, null_value, on_disk_size, data_ptr binary(16), …, collation_id, min_deep_data,
  max_deep_data`. `status` bit 0 = has NULLs. `column_id` here is the **hbcolid** (the view's
  `column_id + 1`).
- `syscsdictionaries` (obj 63): `hobt_id, column_id (hbcolid), dictionary_id, version, type, flags,
  last_id, entry_count, on_disk_size, data_ptr, container_id`.
- `data_ptr` = u64 blob id + RID (u32 page, u16 file, u16 slot) of an ordinary LOB root (type 5
  LARGE_ROOT); 085's LOB reader returns exactly `on_disk_size` bytes (279 of 279 blobs).
- Column mapping (CCI): `rscolid 0` is a hidden int with no segment; table column k has `rscolid` k
  and `hbcolid` k + 1. Types from `syscolpars`.
- **Blob container**: `version` bit 31 set = the blob is wrapped (every segment and dictionary of a
  COLUMNSTORE_ARCHIVE index, and the `(max)` and `json` columns of an ordinary CCI): `u32 0`, then
  frames `(u32 uncompressed ≤ 65,536, u32 compressed, MS-XCA LZ77+Huffman bytes)` to the end. A frame
  with compressed = uncompressed is taken raw (assumed, not observed).

**Segment, encodings 1–4** (lob type 3):

```
+0   u32 1, u32 1, u32 0, u32 w3      1, 1, 0 on 2019 / 2022 / 2025; w3 is NOT a constant (E5b): 10 on 2025;
                                       9, 0, 17799, 0xFFFFFFFF on 2022; 10, 0 on 2019. Not read.
+16  u32 3                             lob type
+20  u32 B   bookmark count = floor(rows / D) + 1
+24  u32 D   bookmark distance (64, 256, 512, 16384 seen)
+28  u32 R   RLE array size in 8-byte units
+32  u16 8,  u16 W   bit-pack width (0..64)
+36  u32 U   bit-pack 64-bit words
+40  i64 M   bit-pack MinId
+48  B x 8 bookmarks (not needed to decode), R x 8 RLE array, U x 8 bit-pack array
     total = 48 + 8(B + R + U) = on_disk_size (unwrapped)
```

- RLE entries in row order, ending in an all-zero entry. Narrow (encodings 1–3): `(u32 value, u32
  count)`; bit 31 of value set = a bit-packed run of `count` values starting at bit-pack index
  `~value`; else `count` rows of data id `value`. Wide (encoding 4): `(u64 value, u32 count, u32
  flag)`, flag 1 = a bit-packed run at `~value`. Bit-packed runs consume the array contiguously.
- Bit-pack: `floor(64 / W)` values per little-endian u64, least significant first, never straddling
  a word; data id = `M + raw` (int64 wrap). W ∈ {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 16, 21, 32, 64}
  (all 15 seen and decoded).
- Data id → value; NULL ⇔ has NULLs and `id == null_value` (encoding 4: `id + base_id == null_value`):

  | encoding | value |
  |---|---|
  | 1 VALUE_BASED | integer domains `(id + base_id) × magnitude`; float / real `(id + base_id) / magnitude`; ids usually start at 3, NULL id 2 |
  | 2 VALUE_HASH_BASED | ids 3..`last_id` index the primary dictionary at `id − 3`; NULL id 2 |
  | 3 STRING_HASH_BASED | id 2 NULL, **id 3 the empty string** (not in the dictionary), ids 4..`primary.last_id` → primary entry `id − 4`, larger → secondary entry `(id − primary.last_id) − 4`; with no primary, ids index the secondary directly |
  | 4 STORE_BY_VALUE_BASED | `id + base_id`; float / real: the IEEE-754 bits; `null_value` a free id |
  | 5 STRING_STORE_BY_VALUE_BASED | its own body (VLD, below) |

- Canonical value per type (what dictionaries hold and encodings 1 / 2 / 4 produce; encoding 5 and
  delta stores hold the row bytes): E5§3.3's table. The non-obvious rows: `datetime` = `days_since_1900
  × 2^32 + ticks`; `smalldatetime` = `days << 16 | minutes`; `datetime2(p)` = `days_since_0001 << 40 |
  time in 100 ns` for every p; `time(p)` in 100 ns; `datetimeoffset(p ≤ 2)` = `offset_minutes << 48 |
  UTC days << 24 | UTC time in 10 ms`, signed; `datetimeoffset(p ≥ 3)` and `decimal(p > 18)` always
  encoding 5; `real` widened to double; `char` / `nchar` / `binary` stored padded to n; case and
  trailing-space variants are distinct entries.

**Dictionaries.** Non-string (type 1 int, type 4 float): a 48-byte header, `u32 entry size (4 | 8),
u32 count N`, then N entries in hash order; entry k ↔ data id k + 3. String (type 3):

```
+0x00 Dictionary Header           u32 1, u32 3, u32 0
+0x0c String Store Header         u32 4, u32 last index (N-1), u32 8192, u32 2, zeros
+0x38 String Handle Array Header  u32 1, u32 8, u32 N
+0x44 Page Size Array Header      u32 1, u32 4, u32 P
+0x50 N handles (u32 offset, u32 page): offset = byte offset (plain page) or bit offset (Huffman page)
      P x u32 page sizes, then the P pages
```

- Strings are `[len][bytes]`: `len = b0` if `b0 < 0x80`, else `(b0 & 0x7F) | (b1 & 0x80) | ((b1 &
  0x7F) << 8)`.
- Page sub-lob type 5 (plain): `u32 5, u32 0, u32 count, u32 0, u32 0, u32 data size`, the strings.
  Type 6 (Huffman): `u32 6, u32 0, u32 count, u32 blob type, u32 bit count, u32 decoder bit size, u32
  data size`, `u8` character-set code, 128 bytes of 4-bit code lengths (byte values 0..255, low nibble
  first), 3 bytes padding, the bit stream. Canonical Huffman (codes in (length, byte) order, Kraft sum
  exactly 1), bits read from 16-bit little-endian words MSB first (MS-XCA's reader). Blob type 2: the
  `[len][bytes]` strings byte by byte; blob type 1: UTF-16 text whose characters share one high byte
  (the character-set code), only the prefix bytes and low bytes coded.
- `(max)` / `json` entries carry a prefix byte: `0x21` = inline; `0x11` = a 22-byte pointer `11 01 |
  u32 length | 8 bytes | RID` to an ordinary LOB tree whose content is the blob container.
- A full primary dictionary spills into a per-rowgroup secondary one (≈10 MB seen). REBUILD gives
  global dictionaries; bulk load and the tuple mover give local ones.

**Encoding 5 (VLD, lob type 7)**, 2-byte aligned: `u32 1, 1, 0, w3, 7, B, D, R; +32 u16 8` (w3 as in a
segment), B
bookmarks, R narrow RLE entries; `VLD Header (u32 8, u32 S strings, u32 8192)`; `Page Size Array
Header (u32 1, u32 4, u32 P)`, P sizes; pages `u32 9, u8 compression, u8 0, u16 common size, u32
count`: compression (low nibble) 0 raw, 1 `u16 (size − 1)` + MS-XCA; bit 0x10 canonical values (task 5: a
decimal(19)'s, twice the unscaled integer, 8 bytes two's complement; 2022). Uncompressed page: fixed width
(`count × common`) or, with common = 0xFFFF, the strings then `count × u16` start offsets **in reverse
order**; 0xFFFE = NULL. RLE value: bits 31..30 kind (2 = consecutive strings from the addressed one,
across pages; 1 = repeat the addressed string), bits 29..15 index in page, bits 14..0 page.

**Rows** (E5§3.7), per partition's columnstore rowset, rowgroups in `segment_id` order:
1. COMPRESSED: tuple t = position t in every segment (VertiPaq reorders rows within a rowgroup, the
   same way in every column); drop t if `(rowgroup, t)` is in the delete bitmap.
2. OPEN / CLOSED: the delta store `ds_hobtid` as a rowstore B-tree; live leaf records, ghosts skipped
   (085's record walk). Deletes there are physical. Its `(max)` / `json` values carry §3.5's prefix too (measured,
   task 6): `0x21` then the value in the row, and as the first byte of a value stored off row through an ordinary
   in-row root (kind 4) in the delta store's own LOB unit. A value of 8,000 bytes or more is §3.5's `0x11` form
   (measured 2026-12-22 on 2022 and 2025, columnstore_more's cs_long): 22 bytes in the row, its blob container in the
   columnstore rowset's own LOB unit; it has no `_mssql_lob` entry, as a compressed row's has none.
3. TOMBSTONE: skipped (its rows are in the rowgroup that replaced it); INVISIBLE (0): skipped
   (presumed, not seen). A state past 4, or an OPEN / CLOSED rowgroup with no delta store, is said with a
   WARNING and not read (review of #705, D5).
4. Delete-bitmap records are CD records: `01`, column count `02`, two CD nibbles, the short data;
   integers big-endian sign-flipped; 4 trailing bytes unexplained and ignored; no page carried a
   compression-info record, even at 226 pages and 120,300 entries.

A CCI on 2025 accepts `json`, `vector` and every `(max)` type, and refuses `sql_variant`, `xml`,
`rowversion`, CLR types, `text`, `ntext`, `image` (error 35343).

## Decisions

- **D1 — clean room, with E5's provenance kept.** The C++ follows E5§3 and its PROVENANCE table
  (E5§8); no columnstore decoder source is opened (Internals Viewer is GPL, R§7). E5§8 is the provenance's
  record (review of #705: the copy next to the code this said was never made; the research note is the one kept).

- **D2 — decode into DuckDB vectors per segment, not per value.** Bit-unpacking is a per-width kernel
  over whole words (vectorised); encodings 2 and 3 produce DuckDB dictionary vectors over the decoded
  dictionary (E5§7: "dictionary vectors for 2/3"), so a string column of 1 M rows and 50 k distinct
  values is decoded 50 k times, not 1 M. Encoding 1 / 4 values are an affine map over the data ids.

- **D3 — locators (owner, 2026-11-05; `_mssql_page`'s form 2026-11-06).** A compressed row has no
  page. Its `_mssql_page` holds its **rowgroup key**, in 085 D8's hex `VARCHAR` form: `02` + 16 hex
  digits of rowset id + 8 of rowgroup, 26 characters (a page is `01` + file + page, 14 characters).
  Its `_mssql_rid` is the `BLOB` `0x02 ‖ u64 rowset_id ‖ u32 rowgroup ‖ u32 tuple`. A delta-store row
  has `_mssql_page` = its delta page in the `01` form, and `_mssql_rid` =
  `0x03 ‖ u64 rowset_id ‖ u32 rowgroup ‖` its hidden key (`rscolid 0`). `rowset_id` is
  the columnstore rowset's id; it is in both because rowgroup ids are numbered per partition and one
  lake table holds every partition. A SWITCH keeps rowset ids (E7 s12; E11: an OPEN delta store's rowset
  changes owner with the others, no page moves), so the keys stay valid.

  Rowgroup ids (E11):
  - **Not reused while the rowset lives.** After every row of a rowgroup was deleted, a REORGANIZE, its cleanup
    and a new bulk load, the new rowgroup got id 4 after 0-3. A REBUILD builds new rowsets (new hobt ids),
    numbered from 0.
  - **A TRUNCATE restarts them at 0 in the same rowset**, the table form and `WITH (PARTITIONS …)` alike. The
    columnstore rowset's LOB unit then has another first page and first IAM page, or none, and
    `mssql_backup_schema_changes` reports `table_truncated` for both (E11).
  - So a key is unique between two truncates of its rowset. 089 must apply a `table_truncated` before the new
    state's rows (acceptance 8).
  - **A REBUILD replaces the rowsets, and 085 reports nothing for it** (no schema change: a rebuild keeps a
    rowstore's rows). Every key of the rebuilt partitions changes, so this spec reports a CCI whose columnstore
    rowset was replaced as a `table_reload` (acceptance 8): naming the partition when it kept its number, of the
    whole table when a MERGE / SPLIT renumbered it in the same window (task 9's REBUILD event).

  Reason for the keys:
  R§5's "(rowgroup, tuple), only within a rowgroup — the tuple mover renumbers; handle per rowgroup",
  and DuckLake's own `DELETE` by `_mssql_page` (research-ducklake-import §5): a removed, merged or
  rebuilt rowgroup is deleted by `_mssql_page` like a page; a delete-bitmap entry for tuple t deletes
  `WHERE _mssql_page = <rowgroup key> AND _mssql_rid IN (…)`, the rowgroup key pruning the files. The
  scan drops bitmap-deleted tuples; a tuple deleted before the import is not in the lake and needs
  nothing. No separate rowgroup column: service-column types are decided (DQ-02) — opaque values,
  `_mssql_page` hex `VARCHAR` and the others `BLOB`, no `_mssql_rowgroup`.

- **D4 — units are rowgroups.** One unit per COMPRESSED rowgroup and one per delta store, in
  `segment_id` order; projection reads only the projected columns' segments and dictionaries, which is
  most of a columnstore's I/O saving. Rowgroup elimination from `min_data_id` / `max_data_id` needs
  filter pushdown, which 085 defers; it is task 7's measured decision, because a columnstore is where
  it pays most.

  Resources (085 D17): a unit holds the segment and dictionary buffers of its own rowgroup's projected
  columns only, reserved before they are read (task 7's follow-up, 2026-12-08: a segment past 64 KiB read a window at
  a time -- its head, its leaves' map, a window of its words or a VLD page, an ARCHIVE frame --, one of 64 KiB or less
  whole; a dictionary read whole, reserved at the open by its stored size -- a string one's three times -- and a slot
  an entry, what it decodes to past that counted from the next chunk; a dictionary up to ~10 MB seen) and freed when
  the unit ends; a primary (global) dictionary that several rowgroups share is decoded once and shared by the readers
  that hold it, each counting it in its reservation. A chunk reserves what its reader holds; between the scan's calls a
  task's reader keeps its state (heads, maps, windows, the shared primaries) unreserved, at most what its last chunk
  reserved. So at most `MaxThreads()`
  (≤ `max_threads`) rowgroups' buffers are held at once, and a unit whose reservation would pass the
  reservations' half of `max_memory` waits; one that cannot fit alone is refused by name (085 D17's
  rule). A delta store is a rowstore unit (085 § Resources).

- **D5 — drift is absorbed, nothing is refused.** The three `syscs*` tables are decoded generically through
  their own `syscolpars` (085 D5), and fields are read by name: `collation_id` and `min_deep_data` /
  `max_deep_data` exist only from 2022 (E5§6.1; E5b: absent on 2019) and are optional.

  A word the decoding does not use is not checked. E5b found segment header word 3, which E5 had called a
  constant, to differ by version and segment, so a check would have refused valid 2019 and 2022 backups.

  What the decoder cannot read makes the values it would have produced NULL, never the table's read (owner,
  2026-11-22: no read refusals; 085's rule for a value). Cases:
  - a segment or dictionary `version` with low bits other than 1 (bit 31 is the container flag, set for
    every ARCHIVE blob and every `(max)` / `json` one);
  - an unknown encoding, page kind, Huffman blob type or VLD compression;
  - a segment that fails an invariant (Design).

  The NULLs are those of the segment's column in its rowgroup. Each case logs one WARNING per column per scan,
  naming the rowgroup and the case.

- **D6 — fuzziness is detected, not repaired, here.** 085's D11 covers a CCI through its rowsets, measured in
  E11:
  - **The setup.** A full backup was held twice (tail_window's FIFO). At the first hold, which the server put
    at 0 %, before the table was copied, deletes and a tuple-mover step (`REORGANIZE …
    COMPRESS_ALL_ROW_GROUPS`) ran. At the second, at 100 %, an insert, a delete and a REORGANIZE ran.
  - **What it showed.** The copy held the state after the first changes, consistent: the state before minus
    exactly the deleted rows, no row twice. The later changes were in the tail only, and D11 called the table `stale` and the heap beside it
    `consistent`.
  - **The policy.** A CCI's status, warning and `mssql_backup_fuzzy` policy are those of any table, and the
    read is never refused for it. Records of the tuple mover or of a compression (new segments,
    `syscsrowgroups` rows changing) must count as changes of the table.

    **They do** (E11, the tuple mover in the tail). A tail that holds only a `REORGANIZE … COMPRESS_ALL_ROW_GROUPS`
    flags the table `stale`. The new segments arrive as `LOP_FORMAT_PAGE` records carrying their page's image,
    which D11 already counts as it does a TABLOCK load's, and the catalog rows (`syscscolsegments`,
    `syscsdictionaries`, `syscsrowgroups`) as row operations. No change to D11 is needed.
  - **Two data passes keep the copy whole** (2019 on).
    - A tuple-mover step during the first pass is copied again by the second: the copy is the state after it,
      with nothing in the tail.
    - A step during the last pass is in the tail, and the copy is the state before it.

    In every placement E11 ran (three held backups), the copy was one consistent state, equal to the server's
    before or after.
  - **Not produced:** a copy holding the rowgroups from before a step and its segments or delete bitmap from
    after it. It needs the table's own pages copied in the last pass on both sides of the change, which the
    holds cannot place (the server reads ahead). Such a copy can read a row twice or lose one, and D11's status
    is what tells the importer. 2017 copies its data once, so the oracle lane's 2017 sets are where a torn copy
    is likeliest. A fixture there is the next step, not a blocker.

  The principle (owner, 2026-11-28) is to read the utmost a backup holds, under load too; consistency and the
  import rules are the importer's. So nothing here refuses a CCI, and a torn tuple-mover step is read as far
  as it can be. A rowgroup whose segment fails its invariants is a candidate to be read from the TOMBSTONE's
  delta store: E11 found it kept until a REORGANIZE, the same rows. No torn copy was produced to need it, so it
  is kept as an option for such a copy, not built.

  Recovery is 090's, which treats a CCI as any table (DQ-07 superseded). Its columnstore extension redoes
  delta-store and delete-bitmap records as rowstore. It redoes the tuple mover's records too, since the tail
  carries the new segments as page images (E11: `LOP_FORMAT_PAGE`, 312 to 8,192 bytes of each page's used part,
  no row records for their content) and the catalog's rows as row operations. That is a TABLOCK load's redo
  plus three base tables. **Built** (spec 090 PR 4, 2026-12-10): a CCI's delta stores and its segments' LOB units are
  recovered, its delete bitmap with the PAGE redo; the fixture `columnstore_window` equals its RESTORE on 2022 (FULL
  and SIMPLE) and 2025.

- **D7 — the differential evidence (E11, measured on 2022 and again on 2019, the same).** A full backup and its differential, overlaid in
  restore order, equal the server after each of 21 steps (19 run, 2 refused by the server), so 085's overlay reads a CCI as it is; nothing
  columnstore-specific. What 089 builds on:
  - a bulk insert adds a COMPRESSED rowgroup (its segment LOBs in the differential);
  - a trickle insert, a delta delete and an update change delta-store pages;
  - a delete of compressed rows adds delete-bitmap entries, and so does an update of them (with a delta
    insert). The rowgroup's own rows never change, and `syscsrowgroups` does not move;
  - the tuple mover (REORGANIZE COMPRESS_ALL) makes the delta rowgroup TOMBSTONE, keeping its rowset and
    pages, and adds a COMPRESSED one of its rows. REORGANIZE also merges compressed rowgroups into new ones,
    tombstoning them, and a later one removes TOMBSTONEs, their segments and their delta rowsets;
  - a REBUILD replaces the rowsets, and 085 reports no schema change for it (D3: this spec adds one);
  - a TRUNCATE empties the rowset and restarts rowgroup ids (D3);
  - a SWITCH, an OPEN delta store's included, is catalog-only: no data page in the differential;
  - SPLIT / MERGE are possible only on empty partitions (35346 / 35344) and add or drop empty rowsets.

  So a CCI's changed rows between two states are rowgroups that appeared, disappeared or became TOMBSTONE,
  delete-bitmap entries added or dropped, and delta-store rows as rowstore changes.

## Design

```text
src/backup/columnstore/        namespace duckdb::mssql::backup::columnstore; DuckDB-free unless noted
  cs_catalog.cpp               rowset roles, rowgroups, segments, dictionaries, column mapping
  cs_container.cpp             the blob container (version bit 31, Xpress frames)
  cs_segment.cpp               segment header, narrow / wide RLE, bit-unpack kernels (15 widths), a WordSource
  cs_values.cpp                data id → canonical value → its column's record form; non-string dictionaries
  cs_vectors.cpp               encoding 2 / 3's dictionary vectors through the column's kernels    [DuckDB]
  cs_dictionary.cpp            string dictionaries, plain and Huffman pages
  cs_vld.cpp                   encoding 5 pages and addressing
  cs_rowgroup.cpp              row assembly: states, delete bitmap, delta stores
```

The columnstore path plugs into 085's scan as another unit kind; `mssql_backup_tables` reports
`shape = 'columnstore'`, `compression` = COLUMNSTORE / COLUMNSTORE_ARCHIVE, and per partition the
rowgroups (state, row count, deleted count from the bitmap). Ordered CCI keys (2022+) are reported
for information; the importer does not propose them as a sort order (DQ-25, accepted: only the
clustered rowstore key, since VertiPaq reorders a rowgroup's tuples). The partition metadata is
085's `partitioning` column (E7). A partitioned CCI has, per partition, its own columnstore
(ownertype 1), delete-bitmap (2) and delta-store (3) rowsets with one `numpart`; its compressed rows
are keyed by **rowset**, not by page: `syscsrowgroups` and the segments are keyed by hobt id, and a
SWITCH leaves them unchanged while the columnstore and delete-bitmap rowsets swap `idmajor` /
`numpart` (E7 s12, catalog-only). 089's ownership rule moves a compressed row by the rowset its rowgroup key
names (`02`, D3).

A SWITCH of a partition with an OPEN delta store is catalog-only too (E11). Its delta-store rowset changes
owner and `numpart` with the columnstore and delete-bitmap ones, and no page of it is in the differential. So a
delta-store row keeps its `01` page and moves by its rowset, which the `03` key names. No lake row is on a
delete-bitmap page.

Every value goes through the reader's codec (owner, 2026-12-01: the codecs are shared): `RecordStager` /
`FinalizeStagedColumn`, with 093's kernels and 086 PR 6's / 095's `json`. A delta store's records and encoding 5's
strings and decimals are row bytes already; encodings 1, 2 and 4 put each data id's canonical value (E5§3.3) in its
column's record form (`cs_values`) and stage it through the columnar input (`RecordStager::StageColumn`). So a
value is in the column's DuckDB type as `mssql_backup_columns.duckdb_type` reports it (085 D6), the same a rowstore
table of those columns reads as, by the same kernel.

Invariants:
1. Every decoded segment satisfies `48 + 8(B + R + U) = on_disk_size` (unwrapped), and its RLE plus
   bit-packed runs cover exactly `row_count` rows.
2. Every column of a rowgroup yields the same number of tuples.
3. A dictionary id outside its dictionary, a VLD address outside its pages, a Huffman table whose Kraft sum
   is not exactly 1: never a wrong value. The segment's column is NULL in its rowgroup, with a WARNING naming
   the case (D5).
4. A rowgroup's surviving rows = `row_count` minus its delete-bitmap entries.

## Security and hardening

- Every count (B, R, U, N, P, S, frame sizes) is bounded by `on_disk_size` before allocation; bit
  widths outside the 15 are not decoded (D5: the segment's column NULL + WARNING); `~value` bit-pack
  indexes stay within U × (64 / W).
- Container frames: uncompressed ≤ 65,536, compressed ≤ the remaining bytes, total equal to the
  LOB's length.
- Huffman: 4-bit lengths, Kraft sum exactly 1, decoding bounded by the page's count and data size;
  the length prefix is bounded by the page.
- VLD: page and index fields within P and the page's count; reverse offsets monotonic; 0xFFFE only as
  NULL.
- Fuzz harnesses, seeded from E5's blobs (`experiments/E5/blobs/`) and the committed samples:
  `fuzz_backup_cs_segment`, `fuzz_backup_cs_dictionary` (both page kinds), `fuzz_backup_cs_vld`,
  `fuzz_backup_cs_container`, `fuzz_backup_cs_delete_bitmap`. DuckDB-free.

## Testing and acceptance

Fixtures: E5's scripts (`experiments/E5/sql/`) become the generator — round 1 (`cs_int`, `cs_num`,
`cs_dt`, `cs_str`, `cs_str_tm`, `cs_misc`, `cs_rg`, `cs_tomb`, `cs_arch`, `cs_ord`, `cs_dict2`),
round 2 (`e2_dto`, `e2_mag`, `e2_vld`, `e2_runs`, `e2_part`) and round 3 (`e3_del`, `e3_arch`), minus
the NCCI tables.

Added:
- E11's operations, with their full and differential backups: a CLOSED rowgroup (E11's `t_closed`, trace
  flag 634 holding the tuple mover), a TOMBSTONE whose delta store remains, a TRUNCATE that reuses rowgroup
  ids, a SWITCH out and in with an OPEN delta store, and a REBUILD;
- a page-compressed delete-bitmap page, if one can be produced;
- a non-string secondary dictionary with entries;
- the E5§5 cells "not produced on this server": nvarchar, UTF-8 and `(max)` under encoding 5. E5b did not
  produce them on 2019 or 2022 either, so they need values that defeat the dictionary.

Every insert of a fixture runs with `OPTION (MAXDOP 1)`. A parallel `INSERT … WITH (TABLOCK)` splits the rows
between threads, and each share under 102,400 rows lands in its own delta store (E11: 400,000 rows became 12
delta stores).
Generated in the oracle lane; a few small blobs and one small CCI backup committed for the
server-free lane and the fuzz seeds. Canonical comparison as E5's `truth_rows.py` (floats as IEEE
hex, strings and binaries as bytes, dates in styles 23 / 120 / 121), plus the `TYPE mssql` comparison
of 085.

Version matrix: 2017 / 2019 / 2022 / 2025, ordered CCI from 2022, `json` / `vector` in a CCI on 2025 only.
E5§6.1 called the untested versions "the main residual risk".

E5b retired it for 2019 and 2022. Every fixture table read equal, the segment and dictionary versions,
dictionary headers and encodings per type were the same as 2025's, and the only differences were header word 3
and 2019's missing catalog columns (D5). 2017 remains for the oracle lane: its image crashes at start under
Rosetta.

Acceptance:
1. Every fixture table of every version in the matrix equals the server's `SELECT` (E5's canonical
   form and the `TYPE mssql` comparison).
2. Invariants 1–4 hold on every segment of every fixture.
3. Projection reads only the projected columns' blobs (counted).
4. `_mssql_rid` is unique per table, across its partitions, and stable across two backups with no
   change between them; a compressed row's `_mssql_page` is its rowgroup key.
5. Every E11 operation's CCI, read through `diff :=` and as an attached backup with `diff`, equals the
   server after the operation.
6. Fuzz harnesses replay clean under ASan and UBSan.
7. A CCI table of an attached backup reads through `FROM bk.<schema>.<table>`, and its rows equal those of
   `mssql_backup_scan`.
8. `mssql_backup_schema_changes` reports `table_reload` for a CCI partition whose columnstore rowset a REBUILD
   replaced, and `table_truncated` for a TRUNCATE (E11's steps); 089's tests apply them before the rows. **Done
   (2026-12-02, task 9's REBUILD event)**: a REBUILD whose partition kept its number names it; one renumbered in the
   same window (a MERGE / SPLIT, another scheme) is a reload of the whole table. 089's half is 089's.

## Tasks

Costs follow E5§7, without its NCCI share.

1. System tables, rowset roles, column mapping, partitions, blob container — 3 d. **Built** (2026-12-01):
   `columnstore/cs_catalog` (`ColumnstoreMetadata::Read` reads the three base tables through their own
   description, the optional fields by `RowsetLayout::Find`; `IndexOf` a CCI's partitions -- rowsets by ownertype,
   the columnstore rowset's LOB unit --, rowgroups, segments, dictionaries, the columns on hbcolids from
   `sysrscols`) and `columnstore/cs_container` (`ReadBlob`: data_ptr is 085's 16-byte root-pointer form, walked by
   `WalkLob`, exactly `on_disk_size`; `UnwrapBlob`: the frames through `XpressHuffmanDecode`). The model lists each
   partition's rowgroups (`mssql_backup_tables.partitions[].rowgroups`). Found building it:
   - `syscsrowgroups.row_count` is 0 for an OPEN / TOMBSTONE rowgroup: its rows are its delta store's `rcrows`,
     what `sys.column_store_row_groups.total_rows` says;
   - a column dropped after compression keeps its `sysrscols` row (status 0x2, its hbcolid) and loses its
     segments: the server deletes them. `ColumnsOf` maps a partition's stored columns from `sysrscols` (rscolid =
     colid, hbcolid = colid + 1 on the fixture), per partition, a computed column that is not persisted not listed;
   - the listing reads `syscsrowgroups` only (`Read(…, false)`); the scan will read the segments and dictionaries.
   Fixture `test/data/backup/columnstore` (2022, compressed; `columnstore.sql`, `columnstore_golden.sql`):
   `test_backup_columnstore` equals the server's 8 rowgroups, 21 segments and 8 dictionaries (none of a column that
   is not live), reads all 29 blobs to their `on_disk_size` (7 unwrapped), and all 21 segments of encodings 1-4 then
   satisfy 48 + 8(B + R + U); E5's wrapped blobs (three, under `blobs/`) unwrap to their raw bytes. The fixture holds
   no CLOSED rowgroup (trace flag 634, E11's `t_closed`: task 8's oracle sets).
2. Segment decoder: header, narrow / wide RLE, bit-unpack kernels for the 15 widths, invariant 1 — 3 d. **Built**
   (2026-12-01): `columnstore/cs_segment` (`SegmentReader`: the header and invariant 1 at the parse -- the size, the
   runs covering exactly `row_count`, bit-packed runs contiguous from 0 and within U × floor(64 / W), a width one of
   the 15, a wide entry flagged 0 or 1 --, then `Next` a chunk of data ids at a time, a kernel per width over whole words, `UnpackWidth<W>`;
   zero-count entries carry nothing). Found building it: `min_data_id` / `max_data_id` are in the VALUE domain, not
   the ids' -- encoding 1 (id + base_id) × magnitude (a float's IEEE bits of (id + base) / magnitude), 4 id + base,
   3 the ids, 2 the dictionary's values --, and a segment with no primary dictionary (`primary_dictionary_id` -1)
   indexes its secondary. Tests (`test_backup_cs_segment`): segments built for every width, narrow and wide, read in
   chunks of random sizes, equal to a value-at-a-time reading; nine of E5's segments (`blobs/segments`: widths 2-16
   narrow, and a wide one of width 64 holding a repeated run of a raw 64-bit id) equal E5's decoder's ids; the
   fixture's 21 segments of encodings 1-4 parse, and their ids' extremes, mapped, equal the segment's min / max
   (the one of encoding 2 within its dictionary's ids: the values are task 4's); a width-0 segment; the refusals.
   `fuzz_backup_cs_segment` (seeds: E5's and the fixture's segments) re-reads the RLE array from the bytes and the
   bit-packed values a value at a time: 7 M inputs under ASan + UBSan, nothing found.
3. Values for encodings 1 / 2 / 4, ~25 types, dictionary vectors — 5 d. **Built** (2026-12-01). The owner's rule
   (2026-12-01): the codecs are shared -- a columnstore value goes through the rowstore's kernels, not a decoder of
   its own. So `columnstore/cs_values` (DuckDB-free) turns a data id into its canonical value (encoding 1 (id +
   base_id) × magnitude, a float's (id + base_id) / magnitude; 2 the dictionary's entry; 4 id + base_id) and that
   into the **record form** of the column's type -- what a delta store's rows hold: for most types the canonical
   value's low bytes (integers, money, smallmoney, date, datetime / smalldatetime, whose canonical value is their
   disk form), a decimal's sign byte and magnitude, a double / a float, and a time / datetime2 / datetimeoffset's
   time divided down to the column's scale. `RecordStager::StageColumn` / `CommitColumns`, its columnar input,
   stages a column's values of a chunk through the column's arm (Direct, Fixed, SwapHalves, Bit) as `Append` does a
   row's, and `FinalizeStagedColumn` runs one kernel a column a chunk -- D8's datetime2(7) NULLs and their count
   included. `ValueDictionary` reads a non-string dictionary (task 4's non-string half: E5§3.4, kind 2, entries of 4
   or 8 bytes). D2's dictionary vector (`columnstore/cs_vectors`, [DuckDB], `DictionaryColumn`): an encoding 2
   segment's dictionaries (primary then secondary) decoded once through a one-column `RecordStager` into a
   `DictionaryVector::CreateReusableDictionary` vector, its last slot NULL; a chunk is `Vector::Dictionary` over its
   ids' slots (`SegmentValues::Slots`). `SegmentReader` reads a chunk at a time: it parses the head (header,
   bookmarks, RLE array) and asks a `WordSource` for the words a chunk's runs use, at most ceil(n / floor(64 / W)) +
   1 (D2, task 7's source). Found building it:
   - under encoding 4 `null_value` is a VALUE (id + base_id), not an id as under 1-3 (`cs_enc_wide.i`: base_id
     -2146345036 = null_value, its NULLs id 0);
   - `min_data_id` / `max_data_id` order as the values do: a float's bits as the double, a datetimeoffset by its UTC
     instant (the low 48 bits), so they are not the ids' int64 extremes;
   - a float column whose values times 10^k are not exactly whole goes by value (encoding 4), not encoding 1
     (`f10` / `r10`, `v * 0.1e0`, `v * 0.3e0` as real): encoding 1's (id + base_id) / magnitude only meets values
     the division gives back exactly;
   - a secondary dictionary alone (a rowgroup's own, the primary -1) is read on `cs_basic.flag` (id % 2, its 3,000
     rows). A non-string primary with a secondary is not in a fixture (the server made none, E5§5): its secondary's
     entry `id - primary.last_id - 3` is E5's decoder's, unverified.
   Fixture: `columnstore.sql` adds `cs_enc_dense` / `cs_enc_few` / `cs_enc_wide` (24 types, NULL on every 11th row,
   one rowgroup each by REBUILD) beside their rows as heaps (`*_rows`); 1.9 MB. `test_backup_cs_values`: every row of
   the three, read a chunk at a time, equals its heap row as `mssql_backup_scan` reads it, under both
   `datetime2_7_as` forms -- 58 type × encoding cells (bit only 2; datetime2(0) / (7), time(7) never 1; the narrow
   types never 4) --, and each encoding 2 chunk again as a dictionary vector equals the flat values. A dictionary's
   D8 notes (`DictionaryColumn::TypeNotes`) count its entries, not the rows that use them.
4. Dictionaries: string plain and Huffman (blob types 1 / 2), length prefix, `(max)` prefix, off-row values,
   encoding 3's dictionary vectors through the string kernels (task 3's `DictionaryColumn`) — 5 d. **Built**
   (2026-12-01): `columnstore/cs_dictionary` (DuckDB-free) -- `StringDictionary` decodes every entry, plain pages and
   Huffman ones (a canonical code from the 4-bit lengths, refused unless its Kraft sum is exactly 1 -- or one symbol
   alone, deflate's one-code case --, decoded by length with no 2^max table: O(256) a page, so a dictionary of many
   pages costs what its bytes do; the bit stream as 16-bit little-endian words, most significant bit first, bounded
   by the page's bit count; blob type 1's characters given the page's high byte), each count and length bounded by
   its page before it is read; `ParseMaxEntry` a
   (max) / json entry's two forms; `StringSlots` encoding 3's ids. An entry is the value as a row stores it, so the
   string kernels convert it: `DictionaryColumn` now takes any `DictionaryEntries` -- task 3's `ValueEntries`,
   `StringEntries` (a (max) entry inline, or off row through `ReadOffRowEntry`, `cs_container`: the LOB tree at the
   pointer, at most 2^31 - 1 bytes, its content the blob container -- taken as the value as it is only when it is
   none and already the value's length, E5's reading) -- with an empty slot (id 3) beside the NULL one, staged
   through `RecordStager::StageColumnBytes` (the columnar input for values of their own lengths; a value no value of
   the column is, a FormatError) in pieces under the codec's payload budget: the entries' source stops at the
   budget before it reads a value off row. The dictionary's memory is DuckDB's to account in task 7 (the unit's
   reservation, D4). Found building it:
   - REBUILD gave the (max) columns a primary AND a secondary dictionary (2022): the secondary's own ids start over
     past the primary's last, entry k at `last_id + 4 + k` (as E5's decoder and its 10 MB dictionary had it);
   - an UPDATE after compression leaves the old versions in their rowgroup under the delete bitmap (task 6), so the
     fixture's tuple-mover table is filled from the updated rows.
   Fixture: `cs_str` (REBUILD: primary dictionaries) and `cs_str_local` (the tuple mover: a rowgroup's own) of every
   string, binary and uniqueidentifier form -- a code page's varchar, nvarchar, char / nchar, UTF-8, Cyrillic_General,
   the empty string, case and trailing-space variants, binary / varbinary, (max) inline and off row -- beside
   `cs_str_rows`; 2.5 MB. `test_backup_cs_strings`: every row of both, read a chunk at a time as dictionary vectors,
   equals the heap's (23 plain, 2 Huffman blob type 1, 16 blob type 2 pages; 22 secondaries, 3 beside a primary;
   16 values off row; 1,364 empty strings). `test_backup_cs_dictionary`: ten of E5's dictionaries (`blobs/dictionaries`,
   2025) decode to the entries E5's decoder gives, and the refusals. `fuzz_backup_cs_dictionary` (seeds: E5's and the
   fixture's dictionaries): 256 k inputs under ASan + UBSan, nothing found.
5. VLD (encoding 5) — 3 d. **Built** (2026-12-01): `columnstore/cs_vld` (DuckDB-free) -- `VldReader` parses the head
   (header, bookmarks, RLE runs, the VLD header, the page sizes) and every page's header, each run checked within
   its page and the values (kind 1 a value repeated, 2 consecutive values across pages; invariant 1 on the rows),
   then reads a chunk at a time: a page decoded on demand (raw, or MS-XCA by its u16 size - 1; fixed width, or the
   values and their reverse u16 offsets, 0xFFFE a NULL, the offsets checked in order), at most two held, a chunk's
   values copied into its own arena; its pages come from a `VldPageSource` (the segment held whole here; task 7's
   from the LOB, as `WordSource`). A value is its column's row bytes, so `RecordStager::StageColumnBytes` stages it
   and the kernels convert it. Found building it, on 2022 (`cs_canon` probes on a throwaway server): a page whose
   compression byte has bit 0x10 holds CANONICAL values -- a decimal(19)'s, each twice the unscaled integer, 8
   bytes two's complement (-0.0001 as -2, 0.0003 as 6) --, the low nibble still the compression; a column whose
   doubled values do not all fit 64 bits keeps its row bytes (decimal(19) at int64's edges, decimal(28) / (38)
   always). `VldReader` halves such a value into the column's record form (`RecordForm::Pack`, decimal now of every
   storage width: 5 / 9 / 13 / 17 bytes; `SegmentValues` still refuses a decimal past 18 digits under encodings 1 /
   2 / 4); a canonical page of another type or of a decimal under 10 digits, or an odd value, is a FormatError (D5).
   A page holds at most 65,536 values (bounded at the parse, before its arrays); four decoded pages are kept and a
   repeated run's value read once, so a run costs a page's decode at most.
   Fixture: `cs_vld` -- decimal(38) / numeric(28) / decimal(19) (canonical: d19, odd; row bytes: edge),
   datetimeoffset(3) / (7), uniqueidentifier, binary(16), char(20), NULL on every 11th row -- beside `cs_vld_rows`;
   the generator now holds the background tuple mover (trace flag 634, released after the goldens) so a TOMBSTONE is
   in the backup and its goldens alike; 3.1 MB. `test_backup_cs_vld`: every row equals the heap's (10 columns, 10 variable pages, 2
   canonical), two of E5's segments (`blobs/vld`, 2025: a vector column on five fixed-width and one variable-width
   compressed pages, a NULL among them; 8-byte fixed-width compressed pages) equal E5's decoder's whole, at random chunk sizes and page by page
   through a source copying just the page asked for; the refusals. `fuzz_backup_cs_vld` (seeds: E5's and the
   fixture's segments): 952 k inputs under ASan + UBSan, nothing found. Not in a fixture: a (max) / json value under
   encoding 5 (the server kept a dictionary for every string at 3,000 rows; its 0x21 / 0x11 forms are
   `ParseMaxEntry`'s, read as task 4's) and a string's VLD page (E5's vector one stands for it).
6. Row assembly: states, delete bitmap, delta stores, partitions — 4 d. **Built** (2026-12-01): `columnstore/cs_rowgroup`
   [DuckDB] (`ColumnstoreRows`: each partition's rowgroups in id order, a chunk at a time -- a COMPRESSED one's columns
   by tasks 2-5 (encodings 1 / 4 staged through the columnar input, 2 / 3 as dictionary vectors, 5 by value, a (max)
   value's prefix resolved), its delete bitmap's tuples dropped by a selection, a chunk cut where its encoding-5
   values pass half the codec's payload budget (the rest of the values read ahead kept for the next chunk); an OPEN /
   CLOSED one's delta store through `RecordStager::Append` on the layout the catalog model checked as a partition's
   (`CatalogRowgroup::layout`, `PartitionLayout`: declared types, unpadded columns, added columns' defaults), its slot
   array by `CheckedSlotOffsets` (shared with the system tables' `PageRows`); TOMBSTONE and INVISIBLE skipped; what
   cannot be read NULL from the chunk where it failed, said in `Notes()` (D5: no segment, another encoding, a segment
   of another row count -- invariant 2 --, a bitmap tuple past the rows -- invariant 4 --, a segment failing its
   checks; `StageColumnBytes` checks a round's every value before staging any, so a refused column is staged again as
   NULLs); a page that fails its checks the backup's error, as a rowstore page's, the reader done after it; the
   kernels' notes kept per rowgroup, `TypeNotes()`) and `DeleteBitmap` (the bitmap rowset read as a system table is,
   `ForEachRowsetRow`: CD records through 086's `CdRow`, PAGE information where a page has it). Found building it:
   - a delta store's `(max)` / `json` values carry the prefix (rule 2 above): `RecordStager::UseValuePrefix` drops it
     in the row and off row (`PrefixSink`; direct, streamed and staged values alike); an empty value is a lone `21`,
     varbinary(max)'s too (measured on a scratch CCI, 2022);
   - a delta store's `sysrscols` name the table's columns by colid, rscolid 0 its hidden key, and a TOMBSTONE's keep
     a column dropped after it was made unmarked (`cs_basic.gone`): `BootstrapTables::LayoutOf` leaves a delta store's
     unnamed columns unnamed (no reader of the table's columns takes them) and a delete bitmap's two unnamed;
   - an OPEN delta store's dropped column is renumbered (rscolid 67108865, status 0x2), the live ones keep their colid.

   `test_backup_cs_rows`: the six CCIs with heap twins equal them row for row (cs_str_local one compressed rowgroup
   with rowgroup dictionaries of its own; only cs_basic has a TOMBSTONE); cs_basic 2,969 compressed rows less 31 deleted plus 37 from its OPEN delta store, by the
   fixture's formulas; cs_part's two partitions (1,980 less 20 plus 2); cs_arch; the TOMBSTONE's delta store read
   through `UseValuePrefix`, a value in the row and two off row; a refused `StageColumnBytes` round leaving its column
   to be staged as NULLs. Not in a fixture: a chunk cut by its encoding-5 bytes (the server kept dictionaries for the
   fixture's (max) columns), a CLOSED delta store. Memory, units and DuckDB's tasks are task 7's: a rowgroup's blobs
   are read whole here.
7. Scan integration: rowgroup units, projection, locators; measure rowgroup elimination with filter
   pushdown and decide — 4 d. Settled (owner, 2026-12-01), as DuckDB's Parquet reader scans: no spill of a segment
   -- its bytes are in the backup; spill is for an operator's own state --, a segment read a chunk at a time:
   - the `syscs*` metadata read once, an `OpenedBackup` stage (D9's cache), as `UnitPageCache`;
   - a segment's leaves mapped once (`WalkLob`'s `MapOnly`), each leaf with its place in the FILE -- family, the
     container block's offset, kind and lengths, the page's offset in the block -- so a chunk's words go to their
     block with no search again (097's pass search, resync, D3) and a compressed or encrypted block is decoded once
     while a column's chunks run through it (a window of whole blocks a column);
   - a unit (a rowgroup) reserves its columns' heads, windows and chunk buffers before it starts (085 D17), and
     DuckDB's tasks claim units (no threads of its own); a dictionary decoded whole (random access) and reserved,
     a global one kept in buffer-managed blocks for the statement, pinned while a unit decodes against it (D4);
   - a rowgroup of a million rows is 512 chunks in one task: split by bookmarks only where measured.
   **7a built** (2026-12-01): a clustered columnstore is decodable (the catalog model: unless its metadata or a delta
   store's checked layout fails) and read by `mssql_backup_scan`, `mssql_backup_catalog` and as an attached backup's
   table. Its units (D4), claimed by DuckDB's tasks in partition then rowgroup order, each its batch index: a
   COMPRESSED rowgroup is one (`RowgroupReader`, `columnstore/cs_rowgroup`: the projected columns' segments and
   dictionaries only -- counted, acceptance 3 --, its partition's delete bitmap read once by the task that claims the
   partition's first rowgroup); an OPEN / CLOSED rowgroup's delta store is a rowstore cut into units of pages and read
   by 085's scan (`BuildDeltaCursor`: its in-row and LOB units, the layout the model checked, its values' prefix
   through `UseValuePrefix`), so its values stored off row are reserved, its pending pages and `_mssql_lob` are the
   rowstore's. D3's locators: `_mssql_page` the rowgroup key (`02` + rowset + rowgroup) or the delta page (`01`),
   `_mssql_rid` `0x02 ‖ rowset ‖ rowgroup ‖ tuple` or `0x03 ‖ rowset ‖ rowgroup ‖` the hidden key; a compressed row's
   `_mssql_page_lsn` and `_mssql_lob` NULL. D5's notes are one WARNING per column per scan, and a partition the
   metadata and the catalog do not both list is said. A page taken into use while the backup ran (or one that did not
   decrypt, a zero copy through the tail) is the scan's fuzzy policy, as a rowstore page's: refused under
   `fuzzy := 'error'`, else the rest of its rowgroup -- or that page of a delete bitmap -- passed over, said once; a
   changed file is an error. D17, for the call only as every reservation of the scan (a task between calls holds
   none): a rowgroup's reader's blobs and decoded dictionaries (their stored sizes while it opens), the chunk's
   staging, and twice its encoding-5 values' bytes (`PeekChunkBytes`: a chunk is planned before it is read, cut at
   half the scan's chunk allowance where a vector of the widest rows passes it, a value stored off row counted by its
   length), in one wait; the blobs held between calls are 7b's to bound (windows). A columnstore's row changes (D7) are refused by name by the change listing, its row images
   in `mssql_backup_transaction_records` stay bytes. `mssql_backup_columnstore_scan.test`: every CCI equals its heap
   twin both ways, the locators, an attached backup's `cs_bk.dbo.cs_basic`; `test_backup_cs_rows` reads through the
   scan on DuckDB's tasks and on one.

   **7b, built (2026-12-02):**
   - a rowgroup's blobs are read through the task's extents (`BlobPageFetch` over the scan's `OffRowExtents`, spec 097
     task 4 part 3): a container block decoded once a task, where 7a decoded it for every page of a blob;
   - a rowgroup's column blobs are read side by side on DuckDB's ASYNC pool (`BlobReadRunner`: `CallbackAsyncTask`s run
     with the calling thread), a failed one read again in column order, so an error is the one the columns' order
     meets first;
   - the `syscs*` metadata is a lazy stage of the opened backup (`OpenedBackup::Columnstore`), read once and kept in
     the opened-file cache, its memory reserved from DuckDB's pool (owner, 2026-12-01: refused by name when the pool
     cannot give it, no custom threshold, no spill) and counted in the entry's estimate;
   - a system table's extents are read a window of 32 at a time side by side, and the three `syscs*` tables side by
     side (`RunSideBySide`, a DuckDB-free hook the extension points at `RunOnAsyncPool`).
   - Memory and threads (the review of #719):
     - **What reading side by side holds is reserved before it.** A rowgroup's open reserves the chunk and its blobs'
       stored bytes, as one blob at a time did. The reads side by side also reserve another `stored` (each running
       read holds a stored copy beside the unwrapped one) and two extents a read. Without room for that, the blobs
       are read one after another.
     - **The metadata's memory is reserved before it is read.** The bound comes from the three tables' IAM chains:
       rows at the record's least size, their pages, a window of at most 32 extents. Then it is held at its size.
       Measured on the columnstore fixture: 1.9 MB bound, 0.44 MB in use while read, 39 KB kept.
     - **Threads.** With DuckDB's threads at 1, everything is read one after another on the calling thread. With the
       call's `max_threads` at 1, its blobs and its columnstore metadata are (`SerialSideBySide`, review of #719: the
       metadata went to the pool all the same); the backup's open, shared by every statement through the opened-file
       cache, follows DuckDB's threads. With `max_threads` given, at most that many blobs (clamped to the threads) at
       once. Otherwise a task a read: the ASYNC pool's threads bound reads that wait on the source, not the CPU.
     - **Errors.** A zero-copied page of the metadata, like a pending one, is not kept with the entry.

   Measured, a CCI of 10M rows (`SELECT count(*), sum(…)` of one column), 16 threads, main (before 7b) against this,
   interleaved, medians of 3; 20 / 100 ms each way through spec 097's latency lab. Taken again after the review's
   follow-up (reservations first, `max_threads`), with main merged (2026-12-03):

   | form | local | 20 ms | 100 ms |
   |---|---|---|---|
   | plain | 0.041 / 0.051 s | 0.88 / 0.91 s | 2.63 / **1.92 s** |
   | MS_XPRESS | 0.438 / **0.095 s** | 1.53 / **0.87 s** | 4.56 / **2.34 s** |
   | encrypted | 0.164 / **0.067 s** | 1.36 / **1.00 s** | 3.90 / **2.11 s** |
   | encrypted + MS_XPRESS | 0.453 / **0.109 s** | 1.25 / **0.72 s** | 3.33 / **1.64 s** |

   The same rows either way. A plain backup's rowgroup was read through its file already: locally it pays about 10 ms
   for the reads side by side and their reservations (0.039 / 0.044 s before the follow-up). The first run, before the
   follow-up: local 0.399 / 0.082, 0.117 / 0.053, 0.407 / 0.087 s; 100 ms 4.55 / 2.30, 3.91 / 2.08, 3.24 / 1.62 s.

   **Task 7's follow-up, built (2026-12-08; spec 097 task 10's item 10):** a segment's windows, ARCHIVE's frames, a
   primary dictionary shared, and C of #705's review (a reader held its rowgroup's segments whole between the scan's
   calls, unreserved, and its open reserved them whole: a rowgroup of 31 MiB of segments was refused under
   `max_memory := '64MB'`).
   - A segment is not held: its LOB tree is mapped once (`MapLobLeaves`: the walk's checks of every node of links, each
     leaf's place in the value and whether it is its parent's last link), its head read, then its words (encodings
     1-4, `SegmentReader`'s `WordSource`) or its VLD pages (`VldPageSource`) read through the leaves a window at a time
     (`OpenStoredBlob`; a leaf read and checked as the assembling walk checks it, `ReadLobLeaf`; 128 KB of words at a
     time, so each extent is read once however many columns read theirs in turn). Its first window of leaves is read
     ahead at the open, side by side with the other columns' (spec 097 task 10's read ahead), the next as the reads
     reach it.
   - An ARCHIVE (wrapped) blob's frames are indexed at the open from their headers -- each read where the one before it
     ends, its compressed bytes not -- and a frame decoded when its bytes are wanted, the last two kept
     (`OpenUnwrapped`: UnwrapBlob's checks and bound).
   - A primary dictionary -- a partition's column's, every rowgroup's -- is read and decoded once by the first reader
     that needs it and shared by those that hold it (`PrimaryDictionaries`, the scan's, weak: built again only once no
     reader held it; the rowgroups are claimed in partition order). A segment with a secondary too has a column that
     takes the primary's values as decoded (a string's bytes referenced in its heap) and decodes the secondary's.
   - D17: a rowgroup's open reserves its dictionaries read and decoded (a slot an entry and their stored bytes, a
     string dictionary's three times -- the blob read, its entries, the decoded column's copies; a Huffman or wrapped
     one's decoded bytes past that counted from the next chunk) and, for each segment, its stored size up to 1 MiB (its
     head and first window; a head past it -- an RLE array of more than 100,000 runs -- is held beyond the open's
     reservation, counted from the next chunk's); a chunk then reserves what the reader holds (`HeldBytes`: heads, maps,
     windows, frames, a VLD reader's decoded pages, dictionaries, the shared one counted by each). Between the scan's
     calls a task's reader keeps that unreserved: the reservation is a chunk's, released when the chunk is returned.
   - Measured (a synthetic CCI of 10M rows, 13 rowgroups, six columns, a primary string dictionary of 150,000 entries;
     the lab's `cci_xpress`, 10M rows of five columns; MS_XPRESS backups, every column summed, 16 threads; main
     against this, interleaved, medians of 3 locally and of 2-6 over the link):

   | | local | peak memory | `max_memory := '64MB'` | 20 ms | 100 ms |
   |---|---|---|---|---|---|
   | 10M rows, 6 columns | 0.19 / 0.21 s | 740 / 330 MB | refused / 1.36 s, 162 MB | 1.19 / 1.11 s | 2.25 / 2.32 s |
   | the same, ARCHIVE | 0.18 / 0.24 s | 770 / 340 MB | refused / 1.70 s, 201 MB | 1.65 / 1.58 s | 3.75 / 3.72 s |
   | `cci_xpress` | 0.08 / 0.10 s | 470 / 210 MB | 0.69 s, 304 MB / 0.19 s, 163 MB | 0.97 / 0.92 s | 2.14 / 2.18 s |

   The same rows. Peak memory is the process's (63 MB without a scan). Locally a table of fewer rowgroups than threads
   reads slower (a segment's backup blocks and frames are decoded by the task that reads it, not side by side at its
   open); over a link, as before. One run of the ARCHIVE table behind 100 ms took 21.6 s, once in 16 (the lab's delay
   proxy: not seen again in 10 more).
   - The review of the change: a combined column keeps the primary's kernel notes; the shared primaries are keyed by
     their kind too (a value dictionary and a string one of the same id are two); the VLD head's parse asks each page's
     header only, not the page (an ARCHIVE segment of encoding 5 still has its frames decoded at the open for those
     headers and again by its chunks); a head is read as far as its header says, not the segment whole for a header
     that claims past it; a column read as NULL lets its stream go. A leaf's error is met when its window is read, not
     at the open: the rows before it are returned (a pending page passes over the rest of the rowgroup, D5; a broken
     leaf makes its column NULL from that row), and a broken node of links, met by the map at the open, comes before a
     broken leaf. Every segment's leaves are read ahead, whatever its size (spec 097's three cache blocks were measured
     where reading ahead cost a map's round, which a segment's reader now walks anyway): the lab's tables of segments
     of 1.7-6.7 MB with and without it, 20 / 100 ms, within each other's noise (1.15-1.21 / 0.99-1.08 s and 2.16-2.23 /
     2.35 s; 1.18-1.56 / 1.09-1.50 s and 2.52-2.58 / 2.22-2.52 s).
   Tests: `test_backup_cs_rows` reads the six CCIs with heap twins and cs_arch through 8-byte windows
   (`SetSegmentWindowForTests`: every leaf's and frame's edge crossed), and a rowgroup by two readers sharing its
   primaries and one alone (the same values, each primary decoded once while held, again once none held it);
   `test_backup_columnstore` reads E5's wrapped blobs and a container of three frames through `OpenUnwrapped` in
   pieces of 1 B to 128 KB forward and backward, and its refusals. `fuzz_backup_cs_container` holds OpenUnwrapped to
   UnwrapBlob (the same bytes in pieces, the same refusals; 6M runs), `fuzz_backup_lob` the value read leaf by leaf
   to the assembled walk (3M runs).

   - The review of #750 (2026-12-09). A crafted ARCHIVE segment made the open allocate up to 2 GiB a column, unreserved:
     the frames' sizes are claims until a frame is decoded, and the head was sized by its header's B and R before it
     was read. A segment's head (`ReadSegmentHead`) and a VLD page (`BlobPages`) now grow as their bytes are read, in
     pieces of what was read (at least 64 KB), never sized by a claim first; an ARCHIVE blob's frames are checked and
     summed at the open, none indexed; a read indexes the frames before its end, their headers read again, none of them
     decoded (a frame of a byte claiming 64 KB made an index of 24 bytes a 9 stored at the open; now a read far into
     such a blob does, bounded by its stored bytes and counted). Every buffer grows exactly -- `reserve` before a
     `resize`, which would double it past a page's, a frame's or a head's bound. A primary whose build meets a FormatError is refused with it from then on: it was read again by every
     rowgroup of its column, one after another under the slot's lock -- not a pending page, a zero copy or a changed
     file, which may read next time and which the scan's policy tells apart; a refused primary counts as held, so a
     rowgroup's prefetch does not read it. A VLD reader's runs, its pages' places, a streamed one's page read and its
     decoded pages are counted (`VldReader::HeldBytesBound`, `LargestStoredPage`; the decoded pages as many as it
     caches, each the largest body and the largest page's offsets); main counted none, so `cs_vld` (3,000 rows, ten VLD columns)
     reads under `max_memory := '6MB'`, where main read it under 4MB. A segment of 64 KiB or less (unwrapped) is read
     whole and held, as before the follow-up (`SmallSegmentBytes`; 0 under the tests' window): its stream's page,
     window and frames held more -- `cs_enc_dense`'s rowgroup of 3,000 rows and 27 columns reserved 460 KiB streamed
     and was refused under 2MB, which main and this read. Tests: three CCIs read under `max_memory := '2MB'` as
     unbounded (`mssql_backup_columnstore_scan.test`); four threads reading cs_str's rowgroup with its primaries shared
     (3 segments of a primary and a secondary: the combined column), a failed build kept and an I/O failure built
     again (`test_backup_cs_rows`); `StoredBlob`'s leaves, its windows read ahead and `Use` (`test_backup_lob`); the
     crafted claims -- 100,000 frames claiming 6.5 GB, a head claiming 2 GiB, a page claiming 1 GiB, each read as its
     bytes came (`test_backup_columnstore`); the VLD bound (`test_backup_cs_vld`). `fuzz_backup_cs_container` reads a
     segment's head, both forms, from the input and from its content: a prefix, never a read past them.

   Left (7c, the rowgroup elimination, is built: below): a CCI whose delta store holds values off row
   (cs_basic) is refused under a small `max_memory` (2-16 MB): the scan's off-row slots take half the room past its
   chunk, and a compressed rowgroup's open finds the rest too small (main alike).

   The plan for 7b / 7c, 7b on spec 097 D8 (the read plan, owner 2026-12-01), after 097's rowstore PR that builds it:
   - the `syscs*` metadata read once per opened backup, a cached stage (7a reads it at each scan's init);
   - a unit's segments and dictionaries mapped by tree levels, one batch a level, their leaf maps kept in the opened
     backup's cache;
   - a segment's head read at the unit's open; its words or VLD pages through a window per column, its current
     decoded block (an ARCHIVE value's current MS-XCA frame, by a frame index), each block decoded once, every
     column's next blocks a chunk needs one batch;
   - a global dictionary decoded once per statement, shared by the tasks, in buffer-managed blocks pinned by the
     vectors that reference it;
   - (max) values off row batched per chunk;
   - 7c: rowgroup elimination with filter pushdown, measured.

   **7c, built (2026-12-08; the owner: after the memory of task 7's follow-up):** a compressed rowgroup no row of which
   can pass the query's filters is not read. Not a pushdown of the filters into the reader (085's deferred one, the
   owner's of 2026-11-19): no filter is taken, the rows are the filters' over every rowgroup.
   - The scan reads the query's filters (`pushdown_complex_filter`) and takes none: each stays in the plan, DuckDB applies
     it to every row as before. One that reads one column of the table -- nothing volatile, no parameter, not a
     locator -- is kept in the bind data (`RowgroupFilter`: its catalog column, the expression with the column as the
     input's first). Compared by `Equals`; not serialized: a plan deserialized reads every rowgroup, its filters still
     above it. DuckDB's common-subplan optimizer matches plans by their serialized bytes, so two scans under other
     filters match; it shares no plan of one operator, and a larger one holding the scan holds the `LogicalFilter`
     right above it, which keeps the filters (none is taken), so the two differ (review of the rebased 7c).
   - At Init a compressed rowgroup is ruled out where a kept filter is false or NULL for every value its segment's min
     and max allow: `min_data_id` / `max_data_id` (the values' domain under encodings 1, 2 and 4: task 2's finding)
     put in the column's record form and staged through its kernel as its values are (`SegmentBounds`), NULLs
     always possible (a segment the reader cannot decode is read as NULL, D5, whatever its `has_nulls`: review of the
     rebased 7c), and checked by DuckDB's own `ExpressionFilter::CheckExpressionStatistics`, as DuckDB
     checks its row groups' zone maps. Nothing is ruled out by: a string column (encoding 3's min and max are ids) or
     encoding 5; a float or a datetimeoffset under encodings 1 and 2 (their bounds' order, a float's bits and an
     offset in the top bits, is measured under encoding 4 only: cs_enc_wide's negative floats and offsets); a bound
     out of the column's width (`RecordForm::Fits`, as SegmentValues reads such an id as NULL), one the kernel reads as
     NULL (D8's range), or a max below the min. A delta store is always read. The rowgroups ruled out leave the
     progress's count; the scan logs how many (INFO: "N of M compressed rowgroups ruled out by the query's filters").
   - Measured (main, with #750, against this, 16 threads, interleaved: three runs locally, six behind a link; the lab's
     CCI of 10M rows built with MAXDOP 4, its ids spread over the rowgroups, and the same rows ordered by a datetime2
     column, `ORDER (c)`, MAXDOP 1, which SQL Server sorts in part; MS_XPRESS; 2026-12-10):

   | filter | ruled out | local | 20 ms | 100 ms |
   |---|---|---|---|---|
   | `id` in a 1% range | 8 of 12 | 0.135-0.155 / 0.126-0.130 s | 1.49-1.68 (one 2.85) / 1.42-1.51 (one 1.94) s | 3.57-3.97 / 4.04-4.25 s |
   | `c` in one month | 5 of 10 | 0.158-0.191 / 0.156-0.158 s | 1.27-1.68 / 1.23-1.65 s | 3.41-4.48 / 3.22-3.75 s |
   | `d < 0` (no row) | 12 of 12 | 0.038-0.040 / 0.001-0.002 s | | |

   The `id` range at 20 ms: 86 / 57 GETs, 180.4 / 119.5 MB, 2.5 / 0.6 s of CPU. Over a link a scan is bound by its
   rounds, not its bytes: the rowgroups left are read side by side as all of them were, and behind 100 ms no faster
   (the `id` range about a tenth slower, as before #750: fewer rowgroups, fewer reads side by side; not separated
   further); what is ruled out is its bytes and its decode. Behind a link of limited bandwidth (R2 from a desk) the
   bytes are the time. Locally the `id` range gains less than on main before #750 (0.14-0.16 / 0.08-0.10 s then):
   the rowgroups left take longer each since (not separated further).
   - Tests: `test_backup_cs_rows` filters each column of the three encodings' twins (24 types, NULLs) at its heap's
     min and max by each comparison and IS NULL / IS NOT NULL -- 962 filters, the heaps' counts --, each column past its
     max, its rowgroup ruled out but for the columns named with no statistics (a float or a datetimeoffset under
     encodings 1 and 2, a datetime2(7) out of TIMESTAMP_NS's range; under `datetime2_7_as 'timestamp'` it rules out),
     and a filter its rows pass keeping it; `mssql_backup_columnstore_elimination.test`:
     cs_part's two partitions each ruled out by the other's range (its delta stores read), filters at and past the
     bounds against the twin both ways, cs_addcol's columns added after compression (a segment all NULL: its bounds
     no values) under NULL-sensitive and compound filters, a LEFT JOIN, `datetime2_7_as 'timestamp'` at its max and
     past it, two scans of one table under other filters in one query, a parameter, a locator, an attached backup.
     The oracle lane (`compare_rows.py`) filters each numeric, date and time column of every CCI at its min and max by
     each comparison: the count through the scan against the same under a LIMIT (no rowgroup ruled out), on every
     server version's metadata.
   - The review of the change found no row lost (its own 266 filters of every shape over the twins -- COALESCE,
     IS DISTINCT FROM, NOT IN, CASE, TRY_CAST, NaN and infinity --, 39 over an all-NULL segment, 19 plan shapes, four
     time zones); built from it: a float's and a datetimeoffset's bounds used under encoding 4 only, bounds checked to
     fit and to be ordered (a max below the min would make DuckDB's monotone-function propagation throw), the column
     map read once a partition, the progress, the oracle's check.
   - The review of it rebased on #750 (2026-12-10): no row lost. Built from it: NULLs always possible in a segment's
     statistics (a segment the reader cannot decode is read as NULL, D5: `IS NULL` would have lost its rows); the
     progress's ruled out rows less their partition's delete bitmap's tuples (they were counted with them, the
     progress past its end); the `datetime2_7_as 'timestamp'` check with constant bounds (a scalar subquery's is a
     filter over two tables, not kept); the statistics checked to be there (each twin column past its max), not only
     never wrong; the common-subplan wording above.
   - Not done: a rowstore's partitions ruled out by their boundaries (the same check over a partition function's
     boundaries; a string key's collation is not DuckDB's order), and DuckDB's own row-group pruner for an ORDER BY ...
     LIMIT (`get_partition_stats` / `set_partitions_to_scan`).

8. Oracle matrix (E5's scripts) and the five fuzz harnesses — 6 d

   **Built (2026-12-02), the review of #705's A1, A2, A4, A5, B5:**
   - **A1.** `columnstore` and `columnstore_more` run by default (on every version since the matrix below) and their full sets, and
     the overlay `columnstore_more_over`, are compared with the server in the oracle lane (`compare_rows.sh`'s and
     `backup-oracle.yml`'s QUIET / OVERLAYS): a compressed rowgroup's rows against the restored database's.
   - **`columnstore_more`** (a database of its own, so `columnstore_full`'s ids and pages stay as its tests know them),
     every CCI beside its heap, equal both ways in the full and through its differential
     (`mssql_backup_columnstore_more.test`); its catalog equals the server's views (`test_backup_columnstore`):
     - **A2, measured on 2022:** columns added after compression get a segment in the old rowgroup from the server --
       a nullable one encoding 2 of its NULLs, `NOT NULL DEFAULT 42` encoding 2 of 42, a string default encoding 3, a
       (max) one its NULLs -- so the reader reads them as the server does; the "no segment: NULL" path stays for what a
       fixture has not shown (D5).
     - **A4:** a CCI beside a nonclustered primary key and a second B-tree index records its deletes and updates in the
       delete bitmap alone (equal to its twin after both). It holds a hidden column, the row locator the B-tree
       indexes map to: the server lists its segments under `column_id` 65535 (no `sys.columns` row), the reader finds
       it past the table's hbcolids, and the scan never projects it. Uses left for later, not needed to read: an index
       seek through the B-tree for a key filter (backup pushdown, its own spec), and a row identity that survives the
       tuple mover for 089's changes of a CCI with B-tree indexes (the locator's meaning to be measured first).
     - **B5:** incompressible `varbinary(max)` values past 64 KB keep a dictionary (encoding 3), whether three values
       repeat or each row has its own; each value past 8,000 bytes is an entry of its own row's, not shared (273
       entries for 3 distinct values over 300 rows: the fixture keeps 12 and 8 rows). Their blobs' frames read whole.
       The review asked for them "under encodings 3 and 5": encoding 5 is not dropped but not producible here -- the
       server (2022) gave every `varbinary(max)` column a dictionary, the incompressible ones too, as E5§5 found for
       every `(max)` column; encoding 5's values are `cs_vld`'s (task 5). A server that puts a `(max)` value under
       encoding 5 reads through the same `UnwrapBlob` (the blob) and `cs_vld` (the pages).
     - **A5:** a differential over it -- deletes, updates, a trickle insert, a REORGANIZE, a column added after the
       full -- read through `diff :=` equal to its twins.

   - **B4:** `fuzz_backup_cs_container` fuzzes `UnwrapBlob` (the first parser of every ARCHIVE blob and every (max)
     dictionary), seeded with the fixture's wrapped blobs and `stored_two_frames` (two frames stored as
     they are: B5's incompressible values, which the fixture's small blobs never reach; review of #712): an unwrapped
     blob no larger than its bound or than its
     frames can make, the same twice, refused under a smaller bound. A delete bitmap has no harness of its own: its
     records are CD records read by the record reader (`ForEachPageRow`), which `fuzz_backup_cd` and
     `fuzz_backup_record` fuzz; `DeleteBitmap::Read` adds only the tuple checks over a whole backup.

   **The oracle matrix on 2017 / 2019, built (2026-12-10):** the columnstore sets are made and compared on every
   version. Below 2022 generate.sh runs the columnstore scripts through `gen/before_2022.py`:
   - each `GENERATE_SERIES(a, b)` (2022 on; integer literals) becomes a derived table of the same `value`s, a
     `ROW_NUMBER()` over `sys.all_columns` crossed with itself; a call of any other form is refused, so no script
     runs half rewritten;
   - below 2019 a UTF-8 collation becomes its code page's (`Latin1_General_100_CI_AS_SC`): cs_str.c_utf8's values are
     Latin and the euro sign, so the rows are the same.

   On 2022 and 2025 the scripts run as they are, so the committed fixtures do not change. `compare_rows.sh`'s
   QUIET_CS / OVERLAYS_CS (QUIET_2022 / OVERLAYS_2022 before) expect the five sets on every version, a missing one a
   failure. Measured on 2019 (locally): the five sets made, every table equal to the restored database's
   (40,488 + 12,020 + 14,397 rows, and the two overlays). 2017's image crashes at start under Rosetta, so its sets are
   made and compared in the lane only: on #765's lane every columnstore set equal to its restored database, 0
   failures, at the head it merged at (`d1063d50`, Backup oracle run 49161876149, 2026-12-13; at `108a5388` before,
   run 48570064672). From 2022 on the scripts are copied as they are, not through the rewrite (the review of #765:
   byte for byte, whatever the host's locale); columnstore_window's (spec 090 PR 4) on every version, never through it.
   The rewrite reads the scripts' code only: comments, string literals and delimited identifiers pass as they are (the
   review of #765 after its merge).

   The lane's check of 7c (`compare_rows.py`'s `check_rowgroup_bounds`) filters each numeric, date and time column by
   every comparison at its own min and max and at each compressed rowgroup's (the review of #763: at the column's
   alone, a rowgroup whose metadata bound is narrower than its values passed while the column's extreme lay in another
   rowgroup), against the same counted over the scan under a LIMIT.

   Left of task 8 (the review of #765), **built 2026-12-17**:
   - **The matrix's version-gated cells.** Fixture `columnstore_gated` (`gen/columnstore_gated.sql`), made from
     2022 on and compared with its RESTORE in the lane (`compare_rows.sh`'s QUIET_GATED, required on 2022 and 2025;
     not committed):
     - an ordered CCI (`ORDER (k)`, 2022 on) over 150,000 rows out of order, a delete bitmap and a delta store beside
       it;
     - on 2025, a CCI of `json` documents and NULLs, and one of float32 and float16 vectors and NULLs.
     The reader reads every column (json as JSON, the vectors as FLOAT[n]). Each table is compared whole
     (`compare_rows.py --whole`, the sh's WHOLE / WHOLE_2025): a table skipped, or a column left out, fails the set,
     so a gated cell that became unreadable cannot pass with the rest (the review of #793). The script's header still
     names QUIET_2025 beside QUIET_GATED (the review's nit): fixed with the next change under `gen/`, whose files key the
     lane's stored backups, so as not to regenerate every version for a comment.
     - Measured locally: equal to the RESTOREd database on 2022 (149,850 rows) and on 2025 (155,850 rows, the bounds
       check of 7c included).
     - The json rows go in 100 a statement: 3,000 in one `INSERT ... SELECT` made 2025's server (the pinned image,
       emulated on an arm64 host) end in an access violation; 100 at a time do not.
   - **Acceptance 8's schema events on every version.** `compare_rows.py --events` checks
     `mssql_backup_schema_changes` of an overlay against `test/backup/events/<overlay>.events`; `compare_rows.sh` passes
     it when the file exists. The file is kept out of `gen/`, whose files key the lane's stored backups.
     `columnstore_rebuild_over.events` lists the seven events of the committed 2022 pair.
     - Measured locally on 2019: the same seven events, every table equal.
     - 2017 is the lane's: its image does not start under emulation.
   - `generate.sh` and `compare_rows.sh` pass `MSSQL_MEMORY_LIMIT_MB` to their server when it is set. On a host whose
     Docker memory other containers hold, a server sized at 80% of it was killed mid-script.
9. E11's remainder — done 2026-11-28 (`experiments/E11-columnstore-diff.md`):
   - a tail holding only a REORGANIZE: `stale`, counted through the FORMAT_PAGE images (D6);
   - three held placements, each a consistent copy (D6);
   - E11 on 2019: the same as on 2022;
   - the segments in the tail as page images (090's redo).

   Left for the build, not the spike: the REBUILD event (acceptance 8), and a 2017 fixture for a torn copy
   (D6).

   The REBUILD event, built (2026-12-02; the review of #717 the same day): `CompareCatalogs` reports a `table_reload`
   for a clustered columnstore whose rows moved to rowsets of their own (`Rebuilt`, `backup_schema_changes.cpp`), read
   from the rowsets: the partitions whose row-holding rowset left for no table (`left`, the older state's numbers) and
   those whose row-holding rowset came from no table (`arrived`, the newer state's); a delta store of unknown rows, or
   rowgroups not described, count as rows.
   - Both, the same numbers (a REBUILD keeps them): a reload with `partitions` = those numbers, the newer state's.
   - Both, other numbers -- a REBUILD in the window of a MERGE or SPLIT that renumbered its partition, the index made
     anew on another scheme or unpartitioned, a switch out beside a switch in --: a reload of the whole table,
     `partitions` NULL (the review: such a REBUILD was missed; the safe side).
   - Only one, or neither, is no event: a rowset gone with no rows put in its place (a switch out to a table since
     dropped, a MERGE or SPLIT of empty partitions), rows in a new rowset where none left (a switch in from a table
     since created, rows loaded into a partition a SPLIT made); a REORGANIZE (the same rowset); a rowstore's REBUILD.
     A switch out to a table since dropped and rows loaded into the same partition (a rotating window) reads as a
     rebuild of it, which is what it needs.
   - A table made a columnstore, or no longer one, rows or none, is a reload of the whole table (`ShapeChanged`; the
     review: an empty one made an empty heap had no event, and the change listing refused it).
   - **The contract**: a reload's `partitions` is advisory. The row changes (`IsReload`) read any reload's newer
     state whole -- a columnstore made a heap lists every row of the heap inserted, where its older state's columnstore
     was refused; a reload with `partitions` tells an importer that keys rows by rowset which partitions' keys changed.
     `partitions` is NULL for every event that names none (the function's form of an empty list).
   - No internal-table event: a columnstore's delta stores and delete bitmap are rowsets of the table itself (2022 and
     2025 measured on the fixture, the same events on both).

   Fixture `columnstore_rebuild` (2022, committed under test/data/backup/columnstore; run by default on every version and
   compared with its RESTORE in the oracle lane as `columnstore_rebuild_over`): a REBUILD of a partition and of a
   table, a slide with a REBUILD of a renumbered partition, a heap made a columnstore and the reverse, an empty one
   made a heap, a TRUNCATE, and the controls (a sliding window, a REORGANIZE, a rowstore's REBUILD);
   `mssql_backup_columnstore_rebuild.test`. Synthetic cases in `test_backup_schema_changes` (a rotating window, a
   sliding window with a switch in, another scheme, two partitions, a switch in beside a REBUILD, an unknown delta
   store).
10. Docs (README, `DATAMODEL.md` columnstore layer, CLAUDE.md, CHANGELOG) — 1 d

**Total ≈ 34 days, 6–8 weeks** (E5§7: ≈ 34 days, 5–8 weeks; plus E11's remainder, minus the NCCI work). R§8
phase 3 gave 5–8 weeks at medium risk after E5.

## The review of #705 (2026-12-01)

Fixed in the PR:

- **A string dictionary's entries do not overlap on their page** (B1): handles naming one entry again made a 553 KB
  dictionary 2.1 GB of entries; an entry now starts at or past the end of the one before it on its page (the
  server's lie one after another in all 50 committed dictionaries), so the entries are bounded by their pages' data.
- **A VLD chunk holds a value once** (B2): 2048 repeat runs of one row each, of one 64 KB value, made an 82 KB segment
  a 134 MB chunk; a value the chunk read already shares its place in the arena.
- **A rowgroup holds at most 2^20 rows** (B3): `syscsrowgroups`' count is refused by name past it.
- **A floating column's dictionary of 4-byte entries is refused** (B6), and a canonical value out of its column's width
  (an integer, a date, a decimal; a corrupt id or base) is NULL with one WARNING a column, not a narrower width's bytes
  of it (D5); a dictionary entry so is the column's error, its rowgroup's values NULL.
- **A rowgroup of a state the reader does not know, or OPEN / CLOSED with no delta store, is a WARNING** (A3).
- **A clustered columnstore's `row_count` is its rowgroups' rows** (A6): the compressed ones' less their delete
  bitmaps' tuples (the bitmap rowset's rcrows), and the open / closed delta stores'; the fixture's seven CCIs equal
  their scans' counts (cs_basic 3006, where the rowsets' sum was 6037).
- Docs: backups.md no longer says a CCI is refused, documents `partitions[].rowgroups` and that `max_memory` does not
  bound a CCI scan yet; CLAUDE_FUNCTIONS.md; this spec's nits.

Task 8 (fixtures and the server's comparison): A1, A2, A4, A5 and B5 built (task 8 above). 7b: C (a CCI scan under `max_memory`: readers between calls, unwrapped and decoded sizes) -- built in task 7's follow-up (2026-12-08). B4:
`fuzz_backup_cs_container` and `fuzz_backup_cs_delete_bitmap`, with task 8.

## Accelerated database recovery (2026-12-22)

A large rollback under ADR (2019 on) leaves its rows on the pages: a delete bitmap's, a delta store's, the catalog's rows
of rowgroups, segments and rowsets. #868's `PageVersions` resolves them below every reader, so a columnstore needs
nothing of its own. The fixture `adr_columnstore`, a full and a differential, equals its RESTORE on 2019, 2022 and 2025:
rows deleted and updated in compressed rowgroups and delta stores, a committed transaction between two aborted ones over
the same rows, savepoints, a bulk load, TRUNCATE (whole and one partition), SWITCH, REBUILD, an index made and dropped,
a column added. Read without the versions, 13 of its 16 tables give wrong rows and one
lists the column of the aborted ALTER.

- A rowgroup's and a partition's stored row count is not put back: it counts aborted inserts and lacks aborted deletes.
- After an aborted `DROP COLUMN` SQL Server cannot read the table: error 7105, "LOB data type node does not exist", in
  the database itself (2022) and restored (2022, 2025). Its rows are whole in the backup and are read. The fixture
  `adr_columnstore_drop` holds one, checked against the rows it had before.
- The change functions between the full and the differential list what committed and nothing of the aborted transactions
  (spec 090's part, #871), over delta stores and rowgroups, with `recovery :=` and without.

## Risks

- **Version drift**: 2019 and 2022 measured (E5b), same as 2025 but for D5's two cases; 2017 only in the
  oracle lane. An unknown version is NULL + WARNING (D5), never a refusal.
- **Unobserved states** (E5§6.4, after E11, which produced CLOSED):
  - INVISIBLE rowgroups (skipped, as a rowgroup being built has no rows to read; a state the reader does not know is
    a WARNING);
  - raw container frames;
  - VLD compression other than 0 / 1;
  - Huffman blob types other than 1 / 2;
  - dictionary page types other than 5 / 6;
  - a delete-bitmap page with a compression-info record (086's PAGE reader, merged, reads it).

  Each is NULL + WARNING (D5) until a fixture shows it.
- **Constants not understood** (E5§6.3) are not checked (D5). Checking them would have refused valid backups
  (E5b's word 3). A format change shows as an invariant failing or a value the oracle lane does not match.
- **A fuzzy copy that mixes a tuple-mover step's before and after** was not produced (D6); D11's status covers
  it.
- **Order and DQ-07**, from [decisions.md](../085-backup-reader-core/decisions.md):
  - Order: DQ-03's "090 before 088" was superseded by the owner's order of 2026-11-19 (088 before 089 and 090,
    series.md).
  - DQ-07, "a columnstore table whose tail the recovery cannot cover refuses the file", was **superseded on
    2026-11-28** (owner): read the utmost, under load too, and leave consistency and the import rules to the
    importer. A CCI is read, flagged and recovered like any table (D6).

## References

- RESEARCH.md §3 ("Columnstore: FULLY DECODED"), §5 (row identity table), §6.2 (columnstore under a
  diff), §8 phase 3, §10.4.
- E5 §1 (result), §3 (format), §4 (verification), §5 (coverage), §6 (unknowns), §7 (effort), §8
  (provenance); `experiments/E5/cs_decode.py`, `csbak.py`, `truth_rows.py`, `sql/`, `blobs/`.
- E5b (`../085-backup-reader-core/research/experiments/E5b-columnstore-versions.md`): the format on 2019 and
  2022.
- E11 (`../085-backup-reader-core/research/experiments/E11-columnstore-diff.md`): differentials, rowgroup ids,
  SWITCH with an OPEN delta store, the tuple mover during a backup.
- research-ducklake-import.md §5 (columnstore rowgroup keys; delete-bitmap entries deleted by
  `_mssql_page` and `_mssql_rid`).
- 085 (LOB reader, MS-XCA decoder, scan units), 086 (CD records), 089 (incremental), 090 (recovery).
