# Spec 097: targeted, parallel reads of a backup's containers

Status: **implemented and measured**, 2026-12-07: tasks 1-6, 8 and 9 below, task 7 in spec 088 (7b), task 10's
items 1, 4, 5 (A) and 6; what is left is task 10's deferred items (2, 3, 5's B) and *Later*. PR 1 implemented 2026-11-30 (D1, D2, D4 at the open by priming, task 3). Draft since
2026-11-29. Amends spec 085 (DQ-41, D4a, the option table, § Security; marked there) and,
once #670 lands, spec 087's container forms. Depends on PR #688 (containers in any BLOCKSIZE, their SFMBs located from
the file) and, for the encrypted and TDE forms, on #670 (spec 087: E4c's block kinds `0x31` / `0x33` / `0x61` /
`0x71`). Markers as in 085.

## Problem

A table read from a compressed or encrypted backup (an MSSQLBAK container: MS_XPRESS, ZSTD, `WITH ENCRYPTION`,
TDE) reads the whole file before its first row, and reads it as one stream:

- **Every byte.** By DQ-41's default, a container's pass 1 is found through its chain walked from its start or a
  seek index entry. A block's place is known only from the block before it, and its header is interleaved with
  its payload, so reaching a block deep in the file reads every byte before it.
- **One stream.** The walk reads through the container's stream one window at a time. Measured with DuckDB's HTTP
  log, every container form keeps exactly one GET in flight, whatever `threads` says. A plain family file reads
  parallel ranges (085 D3a, `BuildPassMapInRanges`, 3–4 GETs in flight).

Measured on 2026-11-29 on the 087 benchmark (SQL Server 2025, tables of 1M / 10M rows, ten forms), median of 3, 16
threads. The table of 1M rows is read through R2 (a ~7 MB/s link, so bytes dominate):

| form (t1m) | open + scan, chain walked | bytes | open + scan, resync (`trust_layout`) | bytes |
|---|---|---|---|---|
| MS_XPRESS | 23.4 s | 150 MB | **6.1 s** | **20 MB** |
| ZSTD | 32.7 s | 188 MB | **8.0 s** | **26 MB** |
| encrypted, MS_XPRESS | 26.3 s | 150 MB | **7.1 s** | **20 MB** |
| TDE, MS_XPRESS | 26.7 s | 152 MB | **7.4 s** | **24 MB** |
| MS_XPRESS, BLOCKSIZE 64 KB | 22.7 s | 150 MB | **6.8 s** | **20 MB** |
| encrypted, stored | 100 s | 694 MB | **14.2 s** | **76 MB** |
| plain MTF (no container), for scale | 17.1 s | 62 MB | — | — |

- Every result is equal across the modes (one digest).
- Resync is E13's search (085 DQ-41), switched on in an experiment build. Today it is reachable only from the tests.
- Resync's open is slower: 0.8 → 3 s on R2, because its probes for the catalog's pages are serial.
- A table that is most of the backup (t10m) gains little (MS_XPRESS 21.6 → 18.2 s, encrypted stored 94 → 76 s):
  there is little to skip.

## What the file says (E13, re-measured 2026-11-29)

- **One block, one group.** Inside a data pass every block of a container outputs exactly one 64 KB extent group (8
  pages), from a unit boundary. Block *k* is group *k*, so an extent's data-set offset gives its block's index.
  11281 of 11285 blocks on the benchmark; the others are 4 / 8 KB ones at the pass boundaries, which the seek index
  names.
- **Stored encrypted blocks have a constant stride (`0x33`).** Each block is 28 header bytes + 65536 of ciphertext.
  11264 of 11285 blocks on the benchmark form one run, so a block's physical offset is arithmetic from the pass's
  first. Compressed blocks (`0x21` / `0x31` / `0x61` / `0x71`) vary, 286–24667 bytes on the benchmark.
- **A block is found from any offset** by its next four plausible headers (E13: 0 wrong in 3.6 M probes). Its pages
  name themselves, and every pass ascends by (file, extent), so an extent is found by bisection over the blocks.

## Decisions

- **D0 — navigation reads headers only.** A block's kind, output and payload length are in its 28-byte header,
  which is stored in clear in every form, encrypted and TDE included. Finding blocks never decompresses or
  decrypts. Only the blocks whose pages a scan reads are decoded.

- **D1 — targeted reads by default (owner, 2026-11-29; DQ-41 amended again).** A container's passes are searched by
  resync, for every container form, plain compressed included. The owner's reasoning: "в основном сценарии этот
  риск не будет".
  - A table's scan reads, and decompresses or decrypts, only the blocks that hold its pages, plus the search's
    probes.
  - DQ-41's concern stays true but is now opt-in. A compressed block without encryption can carry row bytes
    verbatim, so someone who writes rows into the source database could plant a chain of fake headers and fake
    pages that a probe takes for real ones.
  - Encrypted and compressed-TDE blocks hold ciphertext (087 E4c, #670: every block of a compressed TDE backup is
    `0x61`, or `0x71` with the backup's key outside), which no row data can forge. An uncompressed TDE backup is
    no container (plain MTF, its pages encrypted one by one, their headers in clear) and is not this spec's
    subject.

- **D2 — strict layout, opt-in.** `strict_layout` (BOOLEAN, default false) restores DQ-41's walk: the chain walked
  from its start or a seek index entry, no resync. It is accepted in three places:
  - an ATTACH option;
  - a parameter of every backup file function (`strict_layout := true`);
  - the setting `mssql_backup_strict_layout`.

  The call's value wins, then the ATTACH option, then the setting. An overlay's differential follows its full's
  value. A call over an attached backup's name that asks for the other layout is refused by name: the attached
  backup is opened once, under its ATTACH's layout. 085's documented `trust_layout` option (its option table) is withdrawn in favour of this one. It is for a backup whose row data is not trusted
  (an importer that needs the guarantee). The internal `trust_layout` becomes `!strict_layout`.

- **D3 — arithmetic addressing for stored containers (`0x23` / `0x33`).** A pass's block *k* is at the pass's first
  block + *k* × (28 + its payload). Each address is checked where it is read: a header of the expected kind and
  lengths, its output one group. A pass whose span's sums do not prove its blocks one size (a short block inside it)
  is not placed: it is found as any container's pass is. A placed block that is not the run's where the arithmetic
  puts it gives the run up, and the chain is walked to it as to any block (`Locate`: on from the walk's frontier, or
  from the nearest mark before it). No probes. Landed after spec 087 (#670). Built as task 8 (2026-12-02, below): the
  sums of a pass's span prove its blocks one size, and its pass 1 is then ranked from its allocation pages as a plain
  backup's. It places a run of either stored kind (`(kind & 0x0F) == 3`: `0x23`, `0x33`) in a container with no
  compression, in pass 1 of a backup of one file (task 8); the one SQL Server writes is an encrypted backup without
  compression (`0x33`). The container tests build `0x23` runs; the encryption fixture's are `0x33` (the second review
  of #725).

- **D4 — parallel probes, at the open and in the scan (owner, 2026-11-29: in the first iteration).** The chain itself
  cannot be walked in parallel: a header's place is known only from the one before it. Probes can, because a probe
  finds a header by its form from any offset (E13).
  - A probe is a small targeted request: a window of about 64–128 KB, enough for four headers in a row.
  - On R2 a request costs about 30 ms almost whatever its size up to hundreds of KB, so smaller windows only add
    requests.
  - The window size is measured as part of the gate. (Superseded by D8: a probe reads what a resync needs; no window
    size is tuned.)

  The probes of the search are independent between extents and passes, and between the catalog's pages at the open.
  They are issued in batches through `ByteSource::FetchNow` (085 D3a's coalescing; a bounded number in flight). A
  bisection's steps stay sequential within one target; targets run together.

- **D5 — a table's blocks fetched in parallel, and nothing else.** A table's extents come in runs (its IAM / GAM say
  which, with no data read). Inside a pass a run of extents is a run of adjacent blocks, so a run is placed by two
  probes, its first block and its last.
  - Its bytes are one range, `[first block, end of last)`, whose headers arrive with it.
  - That range is read in 2–8 MB pieces, several in flight. (Superseded by D8: exact ranges, pieces of 32 blocks.)
  - Nothing between the runs is read.
  - Runs separated by less than `max_gap` are read as one range (D3a's `CoalescePolicy`): reading the gap costs
    less than the probes. The gap is tuned on R2.

  A backup holds many tables, each a small part of it: the usual case (owner, 2026-11-29), and the one this pays
  for. The blocks are decoded (decompressed, decrypted)
  by the scan's DuckDB tasks as today. A block is decoded only when one of its pages is read: decode stays lazy.

- **D6 — no change for plain families.** A plain family file keeps 085's ranked map and its parallel ranges. The
  open of a plain backup over R2 (8 s, 47 MB of allocation and catalog pages) is a separate question, recorded in
  *Later*.

- **D7 — columnstore (spec 088): projected and parallel (owner, 2026-11-29).**
  - **Projected.** A columnstore scan reads and decodes only the requested columns' segments. Each segment, one
    rowgroup × one column, is its own LOB tree, so with D1 / D5 only their pages, and the container blocks holding
    them, are read.
  - **Parallel in both directions:**
    - the requested columns' segments of one rowgroup are found, fetched and decoded together;
    - rowgroups are the scan's units, claimed by DuckDB's tasks as rowstore units are.
  - **Batched probes.** The segments' probes go in D4's batches.
  - A requirement for 088's scan: to be added to spec 088 (draft PR #680) and to its implementation's tasks.
  - Rowstore already skips the off-row values of columns not requested (`RecordStager` stages only the projection's
    columns).

- **D8 — the read plan (owner, 2026-12-01).** Every reader of a backup's pages works the same way:
  1. a plan of what it needs;
  2. the groups (blocks) holding it, numbered by arithmetic;
  3. their physical places;
  4. exact byte ranges read through the file layer;
  5. each block decoded once, by the task that read it;
  6. the pages handed to the consumer.

  It refines D4 and D5. Neither a cache of decoded groups (owner: not needed) nor a window size is part of it. The
  strict walk keeps its own (`ContainerStream`'s recent blocks, a block per thread): it is the walk's, not the plan's,
  and stays. Not yet measured: the piece size beyond the thread rule and the LOB trees' depth on real databases
  (task 4's gate; task 10, with task 9's synthetic blobs). Measured in task 9: the open's GAMs on a file of terabytes, and, in place of `max_gap` (D8
  coalesces nothing of its own), DuckDB's cache block.
  - **The numbers are arithmetic where the pass is ranked.**
    - A full's pass 1 carries one group per extent the GAM allocates (and the allocation pages' extents), ascending
      by (file, extent), so an extent's group is its GAM rank, and within a pass a container's block *k* outputs
      group *k* (E13: 11281 of 11285 blocks; not across a pass's boundary).
    - The exceptions, as main has them: a **striped** set's family holds a share of the groups, not its GAM rank's
      (searched, not ranked: `MapOrSearchPass` ranks one plain family only); a **differential**'s pass 1 is ranked
      over the extents its DCM marks (`BuildRankedPassMap(…, differential)`); **passes 2 and later** are mapped by
      their headers; a database **changing under the backup** can make the rank wrong, so a ranked place is checked
      where it is read (`CheckRankAt`, the 2017 pad case in `CheckCopy`) and falls back to the headers; a pass whose
      **order breaks** falls back too (D4a).
    - The physical place is arithmetic for a plain backup and for a container with no compression (D3: `0x33`, an
      encrypted one). For any other container it is found by a probe (the default) or by the chain (strict).
  - **Every placement is checked (review of #700).** A block placed by a probe, by the chain's next block or by
    arithmetic is kept as a sample of its pass's search and must fit their order by position (`PassSearch::Keep`); a
    decoded block's page units must name the extent planned for it at their places. Where two pieces abut in one
    run, the header walk of piece *i* must end on the probed start of piece *i + 1*: a block planted inside a payload
    is never where a header walk from a real block ends, so this catches a planted chain for any run longer than one
    piece. A mismatch maps the pass by its headers (the fallback of D4a), never a refusal: the default reads what the
    walk reads.
  - **Reads are the exact ranges needed.** Buffering and caching are the file layer's: httpfs and
    CachingFileSystem for a remote file (owner: "это дело httpfs"), which turns a small read into its 2 MiB block.
    - Parallelism comes from many tasks reading at once.
    - The reader reads ahead along its plan, not the file layer: a piece's successors are placed and their first
      blocks fetched while it decodes -- bytes the scan reads anyway. Measured (#702): over R2 from a desk, a link
      bound by its bandwidth (~3.5 MB/s whatever is in flight), only bytes count, and probes batched as a k-ary
      search cost the blocks they read and the scan does not need (3x slower); at a cloud region's latency (a
      local MinIO behind 20-100 ms each way) what is left after the interpolated probe is each unit's own search,
      serial within a task. So: read-ahead of the plan's own blocks, yes; probes beyond the plan's, no.
    - The 2–8 MB pieces of D5 are dropped.
  - **A heap's (or any rowstore's) scan.**
    1. The plan is built at a partition's first claim, with no data read: its IAM's extents; for each extent, the
       pass with its latest copy and its block; runs of consecutive blocks per family and pass.
    2. Runs closer than `max_gap` are coalesced. A gap's blocks are read for their headers only, never decoded.
    3. The runs are cut into **pieces of 32 blocks** (256 pages), shorter -- an extent at least -- where a partition
       has too few pages to give each task one (#702: a table of ~200 in-row pages whose values lie off row read
       2.4x slower as one piece). A piece is a scan unit and its batch index; the pieces' order is the pages'.
    4. A piece's first block is placed by the arithmetic above, or by a probe of its own. Under the default every
       piece is probed independently, in batches, so a long run is read by several tasks at once. Under strict it
       is placed by the chain only.
    5. A task reads its piece header by header (28 bytes, payload, next header) and decodes the table's blocks once
       each, eight pages a block, into the stager.
    6. A mixed extent's single pages are a block of the plan like any other: only the table's pages are taken.
    7. A plain backup follows the same plan with no probes. This replaces `ReadPage`'s group decoded per page read
       (a local resync scan's 1.03 vs 0.21 s, review of PR 1).
  - **Values stored off row, per chunk, by tree levels.**
    1. A chunk's rows are staged without their off-row values.
    2. The roots of every value of the chunk become one batch: their pages, then their blocks, read and decoded once.
       That gives each value's length and its reservation (085 D17).
    3. Each further level is one batch the same way: the internal nodes, then the leaves. A tree is 2–4 levels deep.
    4. A level is collected whole before it is fetched (review of #700): every known node of the level above is
       read for its child pointers, so all the level's missing pages -- of every value of the chunk -- are one
       batch. `WalkLob` then runs over a page source fed by the chunk's decoded blocks; a walk that still meets a
       missing page (a tree deeper than its siblings) orders it into the next level's batch, not a batch of its own.
    5. The decoded blocks live for the chunk only, and the reservation is of the blocks (a 64 KB block per 8 KB page
       at worst, eight times the value's bytes), not of the values. A block two chunks need is decoded twice; there
       is no cache.
    6. A value of 1 MiB or more is written straight into its vector, its leaves' runs read as a stream.
  - **A columnstore (spec 088 task 7b).**
    1. Its `syscs*` metadata is read once per opened backup, a cached stage.
    2. At a unit's (rowgroup's) open, the projected columns' segments and dictionaries are mapped by levels, one
       batch per level, as values off row are. Their **leaf maps** (page, record, length per offset) are kept in
       the opened backup's cache, as the IAM page lists are.
    3. A segment's head (header, RLE directory) is read at the open and reserved.
    4. Its words or VLD pages come through a **window per column**: its current decoded block (an ARCHIVE value's
       current MS-XCA frame, through a frame index built at the open), advancing with the column's chunks, each
       block decoded once.
    5. The next blocks of every column's window that a chunk needs are one batch.
    6. A local dictionary is decoded at the unit's open. A global one is decoded once per statement and shared by
       the tasks, in buffer-managed blocks (it may spill), pinned by the vectors that reference it
       (`ManagedVectorBuffer`) while DuckDB reads the chunk.
    7. (max) values stored off row are batched per chunk, as values off row are.
  - **The open, by levels, each level one batch.**
    1. Every family's headers.
    2. The GAM groups: arithmetic for a plain backup. In a container interval *i*'s GAM rank is the count of
       allocated extents before it, so the GAMs are read in turn (one per 4 GB of file): at the open today; for a
       file of terabytes, lazily up to the interval a read needs (open question). Measured in task 9: a compressed
       pass is searched, not ranked, and reads no GAM in turn; a plain or stored encrypted one reads one per
       interval at the open (about 250 for 1 TB), and so does a differential's first pass. Lazily is not built.
    3. The catalog in rounds: the boot page, then the IAMs of the tables needed, then their pages, then the next
       tables. Each round is pages, then blocks, then probes batched, then each block decoded once. Prime's head is
       the first round.
    4. Stages 1–4 stay cached as today.
  - **The log tail.** It is one contiguous range: in a container, the chain's tail, whose start the seek index names.
    - Tasks read and decode its pieces in parallel (under the default a probe places a piece's start) into a queue
      ordered by piece number.
    - One consumer parses them in order: records and transactions cross the pieces.
    - The queue is bounded by reservations (085 D17).
    - As built (task 5's rest, 2026-12-06, owner): the tail's file bytes read ahead in two waves into DuckDB's
      external file cache, decoded and parsed in order as before; decoding in parallel left, below.

## Design

- **The default.** `OpenPagesOptions::trust_layout` is set from the resolved `strict_layout` (D2), threaded from the
  bind (functions) and from `AttachedBackup` (ATTACH). It is part of the opened-file cache's key: the two layouts
  index the same file differently.
- **The open's probes (D4).** The catalog's pages (boot, `sysallocunits`, `sysrowsets`, `sysschobjs` …) are wanted
  together at the open. Their extents are searched together:
  - each round of bisection is one `FetchNow` batch of the probes every pending target needs;
  - a probe's window (the 64 KB block plus its resync slack) is the range;
  - the round ends when every target has its block.
- **The scan's probes and blocks (D4, D5).** A scan unit's pages map to extents and blocks:
  - the blocks not yet placed are searched in batches as at the open;
  - the placed runs are fetched as coalesced ranges, N in flight, the bound shared with the scan's read-ahead;
  - `ContainerStream` keeps the placed blocks as checkpoints, so later reads need no probe.
  (Superseded by D8: the placed blocks are the search's samples; no shared read-ahead bound.)
- **Arithmetic (D3).** `ContainerStream::PlaceByStride` places a pass's blocks from its first one to the seek index
  entry at its end when their sums prove them one size; `ReadAt` reads a placed block where the arithmetic puts it,
  checking its header (task 8, below).

- **Many tables: tens of thousands (owner, 2026-11-29).**
  - **The open does not grow with them.** The open and an ATTACH probe for the catalog's pages only, once; a table's
    extents are probed at its first scan. Table entries are built at first lookup, as today.
  - **Placed blocks are shared.** The blocks placed by any scan stay checkpoints of the opened backup's stream (the
    opened-file cache), found by binary search, not a linear walk of the marks. Their memory is bounded: past a budget
    they are kept sparse (every *N*-th block plus each run's bounds) and walked from the nearest.
    - For scale: 10 TB is about 160 M blocks, about 2.5 GB as a full map.
  - **Mixed extents.** A table under 8 pages lives in mixed extents, so one block holds pages of several tables.
    Decoded blocks are kept in a bounded cache, so a neighbouring table's scan does not decode the block again.
    (Superseded by D8: no cache; a mixed extent's block is decoded once by each reader of it.)
  - **Reading everything.** When a session reads all the tables, or most of a pass, thousands of separate probes lose
    to one parallel sweep: the pass read as parallel ranges once, every block placed, every scan served from that
    map. Two ways into the sweep:
    - automatically, once the probes spent, or the share of the pass wanted, passes a threshold measured on R2;
    - explicitly, for an importer.
  - An import of every table reads about the file in total, as parallel ranges rather than one stream.

## PR 1 (2026-11-30)

- **D1 / D2.** `strict_layout` as specified; the default resync (`trust_layout = !strict_layout`), the
  opened-file cache keyed by layout. Every committed fixture reads equal rows under both
  (`mssql_backup_strict_layout.test`, and the whole backup suite under `MSSQL_TEST_BACKUP_STRICT_LAYOUT=1`:
  `make test-backup-strict-layout`, a CI step, its files selected by name and counted through
  `scripts/ci/run_sql_suite.sh` -- the first cut's path glob matched none of the names CI's build registers, and
  the step passed having run nothing; review of #694, issue #212). The strictness fixtures are in
  `test_backup_container`: fake stored headers planted D bytes into six stored blocks chain with the real stride,
  a probe from inside them takes the fourth fake, the chain walked reads the real data set; and, at
  `PassSearch::Find`'s level (review of #694), fake COMPRESSED blocks (`0x21`, any length: three of 4 bytes and one
  whose 6 bytes decode to a whole group, 130 bytes in every page of an attacker's value): the search's first probe
  lands in the value and answers with the forged group, which `DecodeGroup` gives a page read under the victim's
  page ids, and keeps it as a sample (the next search reads nothing); the chain walked finds the real group. The
  fuzz harness already ran both layouts.
- **D4 at the open, as priming rather than parallel probes.** Measured on R2: the open's probes, batched and run in
  parallel (`PageIndex::Prefetch`), did not cut its GETs: each serial probe fetched a 2 MiB block of DuckDB's
  remote cache (`CachingFileSystem`), and the probes landed in different blocks. What cut them is priming the
  search with the pass's head (`PassSearch::Prime`): one window from the pass's start to the end of the 2 MiB
  block its first bytes lie in (which the headers' read fetched), and at least 64 groups (a stored, encrypted
  container holds ~30 in 2 MiB and its catalog lies past them), the window kept a block short of that end (a
  window reads its last block whole). The samples between are taken as the search's, the gap after the last not
  taken for empty (a first cut that did broke the encrypted container's open into a header scan of the file).
  The parallel probes are left out of PR 1 (raw threads beside DuckDB's scheduler, for no gain at the open); the
  scan's (task 4) run on DuckDB's tasks.
- **Measured** (R2, t1m, median of 3, re-measured 2026-12-01 on the review's build; `test/bench/bench_backup_layout.py`,
  which `bench_097.py` became; the open's GETs from DuckDB's HTTP log; walk = strict; one digest per form):

  | form | open, walk | open, resync | GETs, walk / resync | scan, walk | scan, resync | MB, walk / resync |
  |---|---|---|---|---|---|---|
  | MS_XPRESS, BLOCKSIZE 4 KB | 1.20 s | 1.12 s | 2 / 2 | 39.5 s | 6.4 s | 150 / 26 |
  | encrypted, stored | 1.62 s | 2.34 s | 3 / 4 | 176 s | 17.5 s | 694 / 76 |

  PR 1's own run (one each, 2026-11-30): 35.8 / 5.9 s and 168 / 20.0 s, the same bytes. The motivation's table above
  (23.4 -> 6.1 s, 20 MB) is open + scan of the 2026-11-29 experiment build, before priming. The encrypted, stored
  form's open still costs one GET more than the walk's (its catalog past the primed head is found by one probe): D3's
  arithmetic addressing (task 8) removes it. Before priming: 9 / 11 GETs, 4.5 / 6.2 s.

### Review of PR 1 (#694)

- **The strict CI lane ran nothing** (finding 1): `make test-backup-strict-layout` passed `"test/sql/backup/*"`
  to the runner, whose names CI's build registers under another prefix: "No test cases matched", the step green.
  The selection is now `scripts/ci/run_sql_suite.sh`, the integration lane's own (moved out of
  `integration_test.sh`, which calls it): files matched by name suffix from `--list-tests`, passed by
  `--input-file`, every file of `test/sql/backup` registered and run (the floor is their count). Locally 28 of 28 under
  strict, 3084 assertions; a runner that registers none, or runs none, and an empty selection whatever the floor
  (`-f` with an empty file filters nothing), fail the step.
- **The setting after an ATTACH** (finding 3): a backup attached while `mssql_backup_strict_layout` was false is
  refused by name once it is true, at every read -- its tables, the file functions and the change listing over its
  name (`RequireAttachedLayout`), and a history's version opened later (the catalog's Opener, before a page is
  read). An attached backup carries its layout and whether its ATTACH named it (`AttachedBackup::layout_given`), and
  is checked by them, never looked up again by its ATTACH name: a renamed one (`ALTER DATABASE … SET ALIAS TO`)
  kept its check, which a first cut lost, and another backup attached under the old name is not the one asked. An
  ATTACH's own `strict_layout false` keeps D2's order (owner, 2026-12-01: the ATTACH wins over the setting), and the
  safe direction stays silent. A call's `strict_layout := false` over such a backup reads it, a version it opens now
  included (the Opener takes the call's value).
- **The serialized layout** (the review's note): the scan resolves the layout at bind (`ResolveLayout`), so a plan
  bound under `SET … = true` and deserialized elsewhere still walks; an attached name keeps its ATTACH's.
- **`OpenTwoStates`** (finding 7): the layout is asked of the catalog, no version opened for it; a version detached
  meanwhile is refused by name, not dereferenced.
- **Prime's head is capped at 1024 groups** (finding 8) beside its bytes. Measured (local files, 8 threads) on SQL
  Server's own compressed backups of a database of 20000 one-row tables (2022 MS_XPRESS, 2025 ZSTD) and of one of
  150000 pages of blanks: 2042-4659 groups in the 2 MiB, 17-73 ms of decoding at the open (6-23 µs a group); under
  the cap 5-24 ms, the open no slower (a catalog page past the cap is found by a probe inside the cache block
  already fetched). The benchmark's forms never reach the cap (63-147 groups). Seen on the way, for task 4 and
  *Many tables*: the open of the 20000-table database is 0.88 s by resync against 0.31 s by the walk on a local
  file (its catalog past the head found by serial probes); a small one's 0.03 against 0.01 s.
- **Page checksums under `strict_layout`** (finding 2's suggestion; owner, 2026-12-01: "verify them under strict").
  Under strict every page `ReadPage` takes from a container's data set -- a compressed or encrypted backup's,
  our decoder's or decryption's output -- is checked against its checksum when its header says it has one
  (m_flagBits 0x0200; a pad, a zero unit, PAGE_VERIFY NONE and TORN_PAGE_DETECTION's 0x0100 have none); a
  mismatch is a `PageVerifyError` naming the file and the page, no fallback (`PageIndexOptions::verify_checksums`,
  `PageIndex::VerifyChecksum`, `test_backup_container`). Since the review of #699 (owner, 2026-12-01) it is an
  unreadable page, as a TDE page that does not decrypt: a scan passes it over with one WARNING, `fuzzy := 'error'`
  refuses the read, a catalog page the open needs fails the open; and the scan's extent read (`ReadExtent`, task 4)
  checks its units alike. The GAM and DCM pages the index build reads to rank a pass are not checked. The default
  (resync) checks nothing: a checksum stops no forger, who computes it. **A plain backup is not checked under
  strict**: its pages are the server's copy verbatim, read the same under both layouts -- `strict_layout` changes
  nothing else for it --, so checking them would make strict a different reader of a plain backup and refuse a
  page the default reads, against D11's read-the-maximum (a damaged plain page is the importer's to judge); a
  container's pages are what the reader itself decoded, which strict vouches for. Measured: every committed
  fixture's pages verify under both choices (the backup suite under strict, all families checked: 28 of 28), so
  checking plain families too is one condition, the owner's call. Cost (local, t10m, median of 5 on 8 threads /
  3 on one, strict vs strict + checksums): MS_XPRESS 0.208 / 0.209 s, ZSTD 0.153 / 0.157 s, encrypted stored
  0.168 / 0.171 s, TDE MS_XPRESS 0.209 / 0.209 s, encrypted ZSTD 0.160 / 0.160 s; one thread MS_XPRESS 1.431 /
  1.442 s, ZSTD 1.038 / 1.033 s, encrypted 0.993 / 0.974 s -- within noise. Under resync (measured for the
  review, not built) the same: 1.170 / 1.162 s, 0.512 / 0.513 s on 8 threads.
- **Seen on the way, for task 4**: on a local file a scan by resync is slower than the walk -- t1m 0.11 against
  0.05 s, t10m 1.03 against 0.21 s (MS_XPRESS, 8 threads) -- because `ReadPage` decodes a page's whole group
  for each page it reads by block (`DecodeGroup`, eight decodes an extent), where the walk's `ContainerStream`
  keeps each thread's last block. Over R2 the bytes dominate and resync wins (above). The fix goes with the
  pipelined read of the next PR (each block decoded once, by the reader that fetched it; owner, 2026-12-01), not
  with a cache of decoded groups.
- **The accepted risk** (finding 2): the owner's (D1). `test_backup_container` records it down to
  `PassSearch::Find` (a fake compressed block, 130 bytes a page), and backups.md says what the default reads.
- **`verify`** (the review's question): 085's option table documents a `verify` parameter that was never built;
  marked there.

## Task 4, part 1 (2026-12-01): an extent read once, the chain's next block, the search's prefix

A rowstore's scan under resync was slower than the walk on a local file (t10m MS_XPRESS: 1.06 against 0.21 s,
review of PR 1). Profiled: `ReadPage` decoded a page's whole group for every page it read, eight times an extent,
and the search behind each extent (`PassSearch::Find`) decoded every block of its window whole to read the extent
each names -- 80 % of the scan's reading time. Built (D8, the owner's read plan: each block decoded once, by the
task that read it, no cache):
- **An extent read once.** `PageIndex::ReadExtent` reads an extent's eight units at once -- a family file's 64 KB,
  a searched container block's group decoded once, a strict stream's 64 KB -- with each unit's TDE decryption and
  its failure kept for that page alone. `PageStore::LoadExtent` reads it for a live page; `FetchIn` / `ReadIn`
  answer each page of it as `Fetch` / `Read` do, with the same checks (`CheckCopy`, shared). The scan and the
  system tables' reader (`ForEachDataPage`) keep a task's current extent.
- **The chain's next block before a search.** A pass carries a table's extents in order, block after block where
  nothing lies between: `ReadNextBlock` tries the block after the one the task last read (`DecodeGroup` gives its
  position), its first page's header checked first (a block of another extent, a gap, is not decoded), its group
  checked to name the extent, only where that block is the extent's latest copy for sure -- the index's one
  family, no later pass carrying the extent (a header-mapped pass asked; a searched one declines). Anything else is
  searched as before.
- **Pieces of 32 extents.** The scan's units are 256 pages (`UNIT_PAGES`), D8's piece: one search a piece --
  shorter, an extent at least, where a partition has too few pages to give each of the scan's tasks one
  (`UnitPagesOf`). A table of few in-row pages whose values lie off row is mostly its values' work: in one unit it
  was read by one task, 2.4x slower (measured on a synthetic table of 50,000 `nvarchar(max)` values of 9 KB, about
  200 in-row pages: MS_XPRESS under resync 0.26 s before, 0.64 s at a fixed 256, 0.22 s sized by the threads).
- **The search's samples from a block's first bytes.** `ContainerPassMedium::GroupOf` takes a block's extent from
  its first page's header, its first 40 bytes decoded (`XpressHuffmanDecodePrefix`: the stream decoded no further,
  a match past the prefix cut), the block decoded whole only when its first unit names no extent. MS_XPRESS only:
  zstd decodes a 64 KB frame's one block whole whatever is asked of it (measured: no gain).
- **Tests.** `test_backup_extent_reads`: every page of every allocation unit of the plain sample, the containers in
  4 / 16 / 64 KB blocks and a differential over its full, read alone and from its extent alike (state, bytes,
  error), under resync and strict, the chain's next block taken under resync; `test_backup_xpress`: a prefix of any
  length is the output's first bytes.
- **Measured** (local files of the 087 benchmark, 8 threads, median of 3, `bench4a.py`; every result equal):

  | form | t1m resync, before -> after | t1m strict | t10m resync, before -> after | t10m strict |
  |---|---|---|---|---|
  | MS_XPRESS | 0.136 -> 0.033 s | 0.061 s | 1.076 -> 0.210 s | 0.215 s |
  | ZSTD | 0.058 -> 0.031 s | 0.044 s | 0.436 -> 0.183 s | 0.158 s |
  | encrypted, MS_XPRESS | 0.050 -> 0.026 s | 0.084 s | 0.348 -> 0.156 s | 0.179 s |
  | TDE, MS_XPRESS | 0.146 -> 0.038 s | 0.066 s | 1.106 -> 0.222 s | 0.222 s |
  | plain | 0.017 -> 0.017 s | 0.018 s | 0.122 -> 0.126 s | 0.126 s |

  Resync now reads a large table as fast as the walk and a small one faster; strict and plain are unchanged.

  Over R2 (t1m, 16 threads, one run, `bench_097.py`; walk = strict): the scan is bound by its GETs, not its
  decoding. MS_XPRESS resync 8.25 -> 8.23 s (26 MB, 13 GETs, 1.6 in flight on average); encrypted stored resync
  19.3 -> 16.2 s (76 MB, 38 GETs, 3.8 in flight); the walk 46 / 39 s and 180 / 175 s (150 / 694 MB).

- **The probe aimed by interpolation.** Where the 13 GETs went (DuckDB's HTTP log, MS_XPRESS t1m): a bisection of
  the 161 MB file, 76 -> 114 -> 134 -> 144 -> 138 -> 136 -> 142 -> 146 MiB, one probe after another -- and every task
  waiting on it: the first pages of all 16 units lie in one PFS interval, and the allocation map reads that PFS page
  (extent 24264) for each, all searching for one extent at once. A search of a container's bytes (`PassSearch`,
  resync) now:
  - estimates where its extent lies between the groups bounding the interval, as though the extents between were
    stored alike (`Interpolate`), and probes a probe's reach below that (`ProbeAt`, `PassMedium::ProbeReach`: a resync
    settles up to four blocks past where it lands -- aimed at the extent's own group it returned the third after it,
    and aimed into the interval's last blocks it settled past its end, so the search read the interval whole: 15.7 MB
    in one buffer in the unit test, caught by review);
  - reads the groups from the interval's start to a little past the estimate at once once the extent is expected
    within half a window (`ReadAhead`; never twice in a row);
  - bisects after an interpolated probe that left more than half (groups not stored alike: at most twice the
    bisection's probes);
  - with no group above its extent, reads the pass's last window once (`PrimeTail`, under a mutex: `std::call_once`
    can stay stuck after a throw on some libstdc++ targets, GCC PR 66146);
  - takes, each step, what other tasks' reads have found (`NarrowLocked`).

  A cold lookup of 2,000 extents stored alike: 5 reads and 2.4 MB (the tail's 1.4 MB among them) where bisecting took
  8 and 3.7 MB (`test_backup_pass_search`). Measured, t1m / t10m, 16 threads, #702's head against this:

  | link | set | before | after |
  |---|---|---|---|
  | R2 (this machine's: bandwidth-bound, ~3.5 MB/s) | MS_XPRESS t1m | 6.07 / 7.07 s, 26 MB, 13 GETs | **4.07 / 5.70 s**, 14 MB, 7 GETs |
  | R2 | encrypted stored t1m | 17.3 / 20.1 s, 76 MB | **14.6 / 17.3 s**, 70 MB |
  | MinIO + 20 ms each way (a cloud region) | MS_XPRESS t1m / t10m | 0.50 / 2.61 s | **0.33 / 1.61 s** |
  | same | encrypted stored t1m | 0.95 s | **0.65 s** |
  | MinIO + 100 ms each way | MS_XPRESS t1m / t10m | 1.98 / 10.1 s | **1.30 / 5.96 s** |

  The lab is a local MinIO behind a proxy that delays every byte by a fixed time each way, with no cap on its
  throughput (a cloud runner's link: latency-bound); medians of 3, interleaved.

  Batched probes (16 at once, their bytes fetched side by side on DuckDB's ASYNC pool, a k-ary search) were measured
  and left out of this step: over R2 here, bandwidth-bound, they made the scan 3x slower (17 GETs side by side took
  6.5-10 s each, 34 MB in 10 s; 13 s against 4); in the lab they won only where the latency is high and the table
  large (100 ms, t10m: 4.4 s against the interpolation's 6.2 before its fix), at the cost of the blocks a k-ary
  search reads and the scan does not need. What is left at a cloud's latency is each unit's own search, one or two
  round trips a unit, serial within a task (t10m: 21 units a task): the next part reads ahead along the plan -- the
  next units' first extents located and their blocks fetched while the current units decode, bytes the scan reads
  anyway -- measured in the lab and over R2 (no byte more).

- **Review of #702** (D8's "every placement checked", in code):
  - **The chain's next block is kept as a sample** (`PassSearch::Place`), as a probe's is: a block a planted chain
    leads to, or an extent the pass carries twice, does not fit the samples' order -- the pass is then mapped by its
    headers (`FallBack`) and the search decides. Before, a task that once landed on a planted chain followed it for the
    rest of its scan.
  - **A located block that does not decode, or whose pages name another place, gives its pass up**
    (`PageIndex::DecodeLocatedGroup`, for `ReadPage` and `ReadExtent`): the extent located again from the headers'
    map. A probe takes a block's extent from its first 40 bytes, so a block whose whole decode fails was a sample;
    main's whole-block probe had given the pass up there, and the statement now failed instead. A thread's last
    location (`LocateOnce`) is dropped once its pass falls back (`BlockOfFallenPass`).
  - **The prefix decoder checks the bits it consumed** as the whole decode does: 40 bytes out of a stream holding 32
    bits' worth decoded the zero-filled lookahead (CodeRabbit's case, `test_backup_xpress`).
  - **A miss reads only the block's first bytes**: `Decode` (the next block's test) and `GroupOf` (a probe's sample)
    take a block's extent from 48 bytes of a stored block or 1 KB of a compressed one's stream, an encrypted one's
    decrypted only that far (CBC decrypts a prefix from the prefix) -- not the whole payload, read and decrypted.
  - **A differential's scan takes the chain's next block** of its full: `ReadExtent` kept the cursor cleared before
    handing the extent to the base. `test_backup_extent_reads`' overlay is now the pair `blocksize/overlays.txt`
    names (`bs_diff_64k` over `bs_full_4k`) and requires it: 22 of the differential's extents by the next block.
  - **Fuzzed**: `fuzz_backup_xpress` checks the prefix against the whole decode (equal where the whole succeeds, of
    the whole stream and of its first 1 KB); `fuzz_backup_container` sets the prefix decoder and reads ascending
    extents through one `ExtentCopy` (for the sanitizers: a crafted file may place an extent twice, both fitting).
  - **Strict's checksums in the extent read** (review of #699, landed here as the PR merged second): `ReadExtent`
    checks each unit of a container read under strict as `ReadPage` checks a page; a page that does not verify is an
    unreadable page (`PageVerifyError`), as a TDE page that does not decrypt -- passed over with a WARNING, refused
    under `fuzzy := 'error'` (owner, 2026-12-01).
  - Answers: `GroupNames` now refuses a unit of a version a group does not hold, as `ScanGroup` does; the next block
    is tried for any later extent of the file (only its cost: a gap's block is told by its first bytes and declined);
    `ExtentCopy` (64 KB a task) stays outside D17's reservation, as a task's page buffer does; the change listing's
    units stay 64 pages (`backup_change_collector`: a unit there is pairing work, not reads).

- **The second review of #702** (cc27c5a7):
  - **The read-ahead is at most a window.** `per_extent` is the bounding samples' bytes over their extent numbers, so a
    sample far above whose extent lies a few extents up -- what a probe keeps from a planted chain's block -- made it
    the whole distance: one read, one buffer, of 185 MB in the review's demonstration (tens of GB on a large backup).
    `limit` is now `from + min(ahead, span, WindowSpan())`, a window that falls short followed by a probe
    (`test_backup_pass_search`: such a sample costs 1.1 MB, then `OrderBroken`, where it cost the interval).
  - **One rule for a group's units**: `GroupNames` / `GroupContradicts` (a located group) count a unit as
    `ScanGroup` does (the header scan) -- an all-zero unit and a pad name nothing, a version-0 unit with bytes in it
    (a page caught while it was formatted) names its place like a page and is checked (`KindOf`).
  - **The XPRESS input's end in whole words**: a word's bits are taken from its high byte first, so a word the window
    took a bit of needs both bytes; counted in bytes, a 257-byte stream's first bit came from the missing high byte of
    its word at 256-257 (`test_backup_xpress`; the reference decoder of `test_backup_xpress_diff` takes the same rule).
  - **A probe reads a block's prefix only, not its payload**: `GroupOf` decoded only the prefix but read the whole
    payload when the probe's buffer did not hold it; it now reads `PrefixInput` bytes, the rest only for a block
    decoded whole (prefix decoding and prefix I/O alike).
  - **`PrimeTail` only for an interval past a window**: a lookup a local window answers no longer waits on the pass's
    tail.
  - **A unit is at most a task's share** (`UnitPagesOf`): 200 pages of 1000 rows on two tasks wanted 410 pages a unit
    (a vector's rows), the whole partition one task's.
  - **Interpolation where extent numbers are not spread evenly** costs more reads than bisection, within twice its:
    extents each about 0.85 % past the one before, a cold lookup in at most 15 reads against bisection's 9
    (`test_backup_pass_search`; the review measured 17 at 0.95 %, 0 wrong answers anywhere). The mean is better on
    uniform data.
  - Answers: a window that finds nothing is not kept as empty past its last group -- an empty span must end where a
    group starts, and a window ends past its `limit` inside a block it does not name (tried: the next search started
    inside a block); `test_backup_xpress` ran past its own expected output for "a match before the block's start"
    (the test's builder, not the decoder), fixed; a next block's three reads (header, prefix, payload) fall in the
    file layer's 2 MiB cache blocks: one GET, two where the block crosses a cache block's end.

- **Task 4, part 3: values stored off row** (2026-12-02).
  - **A chunk's LOB extents read once each** (`ScanLocalState::OffRowExtents`): a value's tree pages were each a page
    read, a compressed block decoded for every page of it; the chunk keeps the extents its values' pages lie in
    (slots from the chunk's budget: half of what the decode budget leaves past the chunk, at most 8 x 64 KB), each read
    and decoded once, cleared with the chunk.
  - **A table whose values lie off row is read by every task**: its units are a task's share of the in-row pages
    (`UnitPagesOf`, when the LOB pages are at least as many: `OffRowPages`, the units' IAM chains counted when the scan
    cuts the partition, kept with an attached backup, `UnitPageCache::PageCount`), and the scan's units-based cap on
    its tasks gives way to its rows (a unit holds a page, a page a row) -- a table of 81 in-row pages and 30,000 LOB
    pages was 5 units by its rows, 5 tasks of 16 reading values one fetch after another.
  - The review of #711: the chains were walked by every `BuildPartition` (the change listing's too, for both states,
    never used there) and for an attached backup at every scan; a table with an empty LOB unit (values all in row)
    lost its cap; a lone row's reservation counted the extent slots, so a value that fitted the budget without them was
    refused (it now gives them up for its chunk, its values read page by page); a `FileChangedError` met counting a
    chain was swallowed; a slot `LoadExtent` left valid was marked empty. `UnitPagesOf` is a pure function, tested
    (`test_backup_unit_pages`). Not changed: a share's units are not whole extents (81 pages over 16 tasks: units of 6,
    two tasks reading one in-row extent each), not measured apart -- the values' pages are the work there (30,000
    against 81).
  - Not kept: the values' tree levels prefetched a chunk at a time (built, measured: nothing gained once the tasks
    read side by side), and units by the LOB pages' count (slower on a small compressible table: more units, more
    searches, no more fetches in flight).
  - Measured, MS_XPRESS, 16 threads, main against this, medians of 3: a table of 10,000 values of 24 KB (`lob2`)
    locally 1.08 -> **0.09 s**, at 20 ms each way 2.55 -> **1.31 s**, at 100 ms 6.53 -> **3.01 s**; one of 50,000 smaller
    values (`lob`) 0.31 -> 0.21 s and 0.81 -> 0.69 s. The same rows either way.

  Left for the rest of task 4: reading ahead along the plan (part 2, below).

## Task 4, part 2 (2026-12-04): reading ahead along the plan

A task read its units one after another, each waiting on its own reads: at a cloud region's latency a unit's search
and blocks took a round trip or two before it decoded, and the 16 tasks, reading neighbouring units, waited on the
same few 2 MiB blocks of the file layer's cache. At 100 ms each way a t10m MS_XPRESS scan had 2.8 GETs in flight on
average (69 GETs, 5.95 s). Built on DuckDB's own read-ahead, `ScanReadAhead` -- the driver of its Parquet and table
scans (the owner's rule: DuckDB's tasks and reservations, no threads or buffers of our own):
- **A unit is a read-ahead job.** A task takes its next unit through `ScanReadAhead`, which keeps jobs produced ahead
  of it: the next units cut (`ProduceUnitJob`, batch indexes dense in claim order, as before), each with one read on
  DuckDB's ASYNC pool (`UnitReads`). The task takes the oldest; one whose reads are not done parks (BLOCKED), its
  thread free for other work until the last read wakes it. How far ahead is DuckDB's `read_ahead_depth`: -1, the
  default, as many jobs as a memory reservation allows (16 MB a job at least: 57 in flight on the t10m scan); 0 turns
  it off.
- **A unit's read locates its blocks and reads them, nothing decoded** (`PageStore::PrefetchExtent`,
  `PageIndex::PrefetchExtent`): each extent once, for its first live page, as the decode asks for it, located as
  `ReadExtent` locates it -- the chain's block after the last when that is sure to be the extent's latest copy and its
  first page's header names no other extent (`PrefetchNextBlock`; `NextBlockMayHold`, `ReadNextBlock`'s rule, shared),
  else the search, whose probes and windows are kept as samples, so the decode finds the unit's first extent with no
  search (it tries its previous unit's next block first: a header and a prefix, read from the cache). The decode also
  checks the group it decoded (`GroupNames`) and keeps the block as a sample; ahead, only the first bytes are seen, so a
  block whose first unit names nothing is followed ahead and may be searched past when it is decoded -- a block read
  for nothing, never a wrong one decoded. A plain family's 64 KB; a searched container pass's block, its header and payload
  (`ContainerPassMedium::PrefetchBlock`, the early refusal `NamesOther` shared with `Decode`); a pass placed by
  arithmetic, its blocks (`ContainerStream::PrefetchPlaced`). Not a container's data set read through its walk
  (strict_layout, a pass mapped by its headers): the walk decodes. A read that fails ahead is dropped -- the decode
  reads it again and says what it meets there. Its reads are direct (`DirectReads`): none of the thread's read-ahead
  windows (`SourceAccess`, four of 256 KiB) is filled on an ASYNC thread, where it would stay unaccounted.
- **Only where it pays** (`ReadAheadPays`): a rowstore's units (a columnstore's rowgroups read their blobs side by
  side, 088 7b), more than one task, a remote file among the backup's (a local full under a remote differential is
  read ahead too), every file's reads kept (`StatementWarmUpsPay`, the review of #725: a remote file's by DuckDB's
  external file cache), and not a container under strict_layout (nothing of it is read ahead). It is bounded by
  DuckDB's `read_ahead_depth` and its memory reservation, not by the call's `max_threads` / `max_memory`. A local file's read
  costs what the decode's own does: measured, read ahead locally, a plain t10m 0.045 -> 0.055 s and an encrypted
  stored one 0.062 -> 0.074 s, the rest alike.
- **Tests.** `test_backup_extent_reads`: every allocation unit of the plain sample, the containers in 4 / 16 / 64 KB
  blocks and the differential over its full read ahead, then read -- each extent located alike (the same extents,
  each block followed by the same next block), the file read ahead; `test_backup_container`: a run placed by
  arithmetic read ahead as `ReadAt` then reads it, a read a block, and a block before the run not read;
  `fuzz_backup_container` reads ahead before it reads; `make test-backup-read-ahead`, a CI lane: every backup SQL
  test through the read-ahead, a local file counted too (`MSSQL_TEST_BACKUP_READ_AHEAD=1`, checked to take effect).
- **Measured** (#725's head against this; the lab's MinIO behind a proxy delaying each way, 16 threads, medians of 3,
  interleaved; every result equal, with the same GETs and bytes):

  | set | 20 ms, t1m | 20 ms, t10m | 100 ms, t1m | 100 ms, t10m |
  |---|---|---|---|---|
  | MS_XPRESS | 0.34 -> 0.24 s | 1.66 -> 1.19 s | 1.33 -> 0.90 s | 5.64 -> 3.46 s |
  | ZSTD | 0.35 -> 0.31 s | 1.86 -> 1.28 s | 1.34 -> 1.14 s | 6.63 -> 3.92 s |
  | TDE, MS_XPRESS | 0.38 -> 0.30 s | 1.72 -> 1.30 s | 1.52 -> 1.11 s | 6.07 -> 3.56 s |
  | encrypted, stored (0x33, D3) | 0.42 -> 0.37 s | 3.15 -> 2.72 s | 1.14 -> 0.87 s | 7.74 -> 3.88 s |
  | plain | 0.44 -> 0.37 s | 3.18 -> 2.57 s | 1.27 -> 0.87 s | 7.41 -> 3.86 s |

  With no delay at all (the lab's MinIO direct, medians of 7) the scan is up to 7 % slower -- MS_XPRESS t10m 0.68 ->
  0.73 s, ZSTD 0.81 -> 0.85 s, as before under `read_ahead_depth = 0` -- the read ahead's own searches and copies; at
  5 ms each way it is 10-12 % faster (MS_XPRESS t1m 0.136 -> 0.121 s, t10m 0.88 -> 0.77 s, ZSTD 1.04 -> 0.94 s, plain
  2.61 -> 2.37 s; medians of 5), the latency a nearby region's object storage has. Over R2 from this machine (bound by its
  bandwidth, ~3.5 MB/s; one or three runs): MS_XPRESS t1m 3.66 -> 3.08 s, t10m 35.6 -> 31.7 s, encrypted stored t1m
  13.7 -> 13.4 s, the same bytes. The read ahead of a unit, as first built, decoded its blocks too (`LoadExtent` on the
  ASYNC pool): as fast at 100 ms, slower at 20 ms (t10m 1.85 -> 2.02 s), each block decoded twice -- so it locates and
  reads only.
- **Review** (a fresh-context review of the change, before it was committed):
  - A partition's listing that failed while a job was produced reached the waiting tasks untyped (ScanReadAhead keeps
    the producer's error as `ErrorData`; a `FormatError` is no DuckDB exception), so the user's words depended on which
    task threw first: `ProduceUnitJob` throws it as Execute words it.
  - The read ahead filled the thread's read-ahead windows on every ASYNC thread (unaccounted, kept for the thread's
    life): its reads are direct (`DirectReads`).
  - A LIMIT, an interrupt or an error waited for whole units read ahead: each unit's reads stop at their next extent
    once the scan ends (`read_ahead_stop`, set as the global state goes) or is interrupted.
  - `test_backup_extent_reads` compared the extents located, not the bytes read: each extent read ahead is now read
    whole ahead (DuckDB's FileSystem log; a plain family's 64 KB, a block up to the chain's next), checked to fail
    when either read is removed.
  - Not changed: the next block followed on its first bytes (above); the first rows of a table of many small
    partitions wait for the partitions listed ahead (DuckDB's `AcquireJob` fills its queue first, each new partition's
    IAM chain read under the claim -- the same listings one after another as before, ahead of the decode now).
- **The review of #731** (approved; one low point, read against the source). On any end of the query but Ctrl-C -- an
  error, `max_execution_time`, a result closed early -- the reads ahead are not stopped before the parked tasks settle.
  DuckDB destroys a parked task (`Executor::CancelTasks`) before the scan's global state, and its job's drain (`SettleIO`
  -> `WaitForIO`) runs queued reads inline, any unit's, until its own are done, while `read_ahead_stop` is still unset.
  Confirmed against DuckDB's source and a trace: the units' reads went on after the teardown, unstopped. **Not changed
  (owner, 2026-12-05): measured, it costs nothing.**
  - A stop set by a task torn down holding its job (`~ScanLocalState`) was built and measured over the lab's MinIO at
    100 ms each way. t10m was failed by an error at 5 % and at 30 % of its rows (medians of 3, interleaved):

    | backup | without the stop | with the stop |
    |---|---|---|
    | MS_XPRESS, error at 5 % | 1.42 s, 23 GETs | 1.43 s, 23 GETs |
    | MS_XPRESS, error at 30 % | 1.98 s, 35 GETs | 2.24 s, 38 GETs |
    | plain, error at 30 % | 1.93 s, 134 GETs | 1.95 s, 138 GETs |

  - Why it costs nothing:
    - A parked task's drain runs queued reads only while its own are in flight, about a unit's.
    - `~ScanReadAhead` then cancels the rest.
    - A unit's blocks are asked for at its first extents, so a read in flight has little left past its next extent.
      Measured on units of `UNIT_PAGES` (one or two 2 MiB cache blocks); units cut longer for wide rows, up to
      `MAX_UNIT_PAGES` (eight blocks), were not.
  - Why it is not tested: no check over the committed samples told the two apart. Their largest table is five 64 KB
    cache blocks, two or three extents a unit. Counting the reads after a failure did not tell them apart, and neither did
    the stop's own debug log: without the stop, the scan's state goes as the reads in flight end.
  - `read_ahead_stop`'s comment now says so.
  - Found as the branch was rebased (a fresh review), documented, not changed:
    - Under `recovery := true` (spec 090 PR 1, merged after this was built), the read ahead locates a unit's extents by
      the copies' allocation (`PageStore::PrefetchExtent`, `allocation_.IsLive`), and the decode by the recovered one
      (`data.Store()`, `IsLive`).
      - A page the tail laid out is read as it is decoded; one the tail freed may be read ahead for nothing.
      - No row changes, and it concerns a few pages.
    - A read ahead's error is dropped (`catch (...)`); the decode meets it again on the scan's thread, in the scan's
      words. #733 logs a warm-up's errors that are neither I/O nor an interrupt; the read ahead does not. An error only
      an ASYNC thread could meet (a file binding) would leave it doing nothing, slower and no less correct.
- **Left.** At 100 ms the t10m scan keeps ~5 GETs in flight of the 57 jobs queued: each job's own search (a probe,
  then its window) is a round trip or two before its blocks are known, and a small table's start -- its partition's
  IAM pages, then its first units' searches -- is serial; the IAM chains could be read ahead too. The open's and the
  log tail's reads are task 5's.

## Task 5 and task 8 (2026-12-02): the open by rounds; D3

The open over a remote file, traced at 100 ms each way (DuckDB's HTTP log), was a chain of fetches: HEAD, the head,
the tail, then 16 rank checks one after another (a plain backup), then each catalog table past the file's head a
search or a fetch of its own, each table's IAM page a round before its pages.

- **Step 1.** The modules' texts (`sysobjvalues`) are read only where the model's scope has a use for them (a view, a
  computed column): their pages lie deep in the file, 1.55 s of an encrypted CCI's 2.7 s open. So a damaged
  `sysobjvalues` fails only the calls that need it. The exception is a database with a partition scheme: its partition
  functions' boundary values are `sysobjvalues` rows (valclass 30), so there it is read whole whatever the scope
  (`ReadBoundaryValues`; damaged, it leaves only the partitioned tables' partitioning undescribed), warmed with the
  other partitioning tables (`systypedsubobjs`, `syssingleobjrefs`, `sysiscols`) in the model's round -- read unwarmed
  they were rounds of their own, an IAM page and then its pages (the follow-ups of #725, below). A remote file's
  head and tail are fetched side by side where its headers are about to be read (`StatementFiles::FetchEdges`:
  `FillHeaders`, and a history's files that a refresh reads again), not for a statement over an opened backup it finds
  cached, which reads neither, nor one after another (`max_threads := 1`, DuckDB's threads 1) or where nothing keeps
  them (DuckDB's external file cache off).
- **Step 2.** A ranked pass map's 16 rank checks are read side by side (`RankedPassBuilder::CheckRanks`,
  `RunSideBySide`), decided in their order: 3.3 s of a plain backup's 4.4 s open were those checks.
- **Task 8 (D3).** A container with no compression (`BACKUP … WITH ENCRYPTION, NO_COMPRESSION`, 0x33 blocks) stores a
  pass's groups in blocks of one size, 28 + 65536 bytes. Measured on SQL Server 2022 under `BLOCKSIZE` 4 / 64 KB,
  `MAXTRANSFERSIZE` 64 KB / 1 MB / 4 MB and `BUFFERCOUNT` 2: `MAXTRANSFERSIZE` changes how many blocks a pass has
  (693 / 773), not their size; `BLOCKSIZE` only where the chain starts; the other blocks are the 4 - 16 KB ones at the
  passes' bounds, which the seek index names (3 entries in every form). A compressed block's payload ranges from 309 to
  48,144 bytes there, and its header's bytes 4-20 are `0xFF` (an encrypted one's IV): nothing in the file places a
  compressed pass's blocks but their chain. `ContainerStream::PlaceByStride` places a pass's blocks from its first one
  (walked to) to the seek index entry at its end where the sums prove them one size: no compression (a stored block is
  never shorter than its output), the first block a full 64 KB, the span a whole number of its size whose outputs reach
  the entry -- n stored blocks of at most that size and output fill n of its sizes and outputs only when each is it.
  The sums prove it of stored blocks only: a block of another kind in the span (which such a container is not written
  with) is not excluded by them, and a placed read inside one whose bytes parse as a header of the run's kind and
  lengths is served -- D1's trust in the layout, as a seek entry that lies; `strict_layout` walks. A placed
  block is read alone, its header checked to be the run's kind and lengths; one that is not gives the run up, and the
  chain is walked to it from the walk's last mark (the pass's start, when nothing was walked: placed reads leave no
  marks). Not under `strict_layout`, which walks the chain. A backup of one file (as a plain backup's ranking wants:
  a striped set's family holds a share of the groups) then has such a pass 1 ranked from its allocation pages as a
  plain backup's (E12), its groups read where the arithmetic puts them, no search; a striped one is searched, as
  before.
- **Step 3.** The catalog's tables are warmed in a warm-up of two rounds (`WarmUnits`): their IAM chains with each
  unit's first and root pages' extents (`sysallocunits` names them), then the first 32 other extents of each, read side
  by side into the file layer's cache. The bootstrap reads `sysrowsets` first (in the head), then warms the other three
  bootstrap tables with the base tables every model reads, `sysseobjvalues`, `sysscalartypes`, `sysclsobjs` -- by their
  ids on 2019, 2022 and 2025 (9, 50, 64), their units through `sysrowsets` -- once an opened backup. A wrong id warms
  its IAM chain and at most 32 extents the model does not read; the model, built every statement, finds its tables by
  name and warms only those whose ids are none of these. `sysobjvalues` and `syscsrowgroups` (the columnstore metadata,
  its unit an ordinary one, not `(index << 48) | (id << 16)` as the older tables' are) are warmed together, one warm-up,
  by the model whose scope needs them: a view or a computed column, a columnstore (a heap's or clustered index's rowset
  in columnstore compression, as the table's shape is decided); with them, for a database with a partition scheme
  (`ListsPartitionScheme`), the partitioning tables its `ReadPartitionCatalog` reads whatever the scope. A warm-up runs
  only where it pays: its reads side by side (not under `max_threads := 1` or DuckDB's threads 1) and kept for the
  reads that follow (`WarmUpsPay`, `StatementFiles::KeepsReads`, `ByteSource::KeepsReads`) -- a remote file's where
  DuckDB's external file cache serves it, as `CachingFileHandle::CanUseCache` (private) decides: the cache on and for
  the file, reuse not prohibited (an HTTP `no-store`, `private`, `Vary`), a freshness deadline the file system gives
  (`Cache-Control`, `Expires`) deciding whatever the validators, else an ETag or a last-modified time, and under
  `NO_VALIDATION` served (there `CanUseCache` asks the cached entry's deadline, which is not public: a deadline passed
  under `NO_VALIDATION` is warmed still) -- a local file's by the OS's page cache. With the cache off a remote warm-up
  fetched each range twice. A local file is warmed still: a backup on an SMB or NFS share is a local path to DuckDB,
  whose latency the warm-up hides, and on a local disk it costs a copy and a decode (the open 9 / 13 / 18 / 17 ms with
  it, 9 / 12 / 17 / 16 without, the plain / encrypted / encrypted MS_XPRESS / MS_XPRESS CCI's). Nothing a warm-up
  meets fails it: every range it reads the reads that follow read again (a wrong id's aside, which none needs), and
  raise what matters there -- a fetch that failed once would otherwise fail an open whose own read succeeds. Its errors
  that are no format error are handed to the DuckDB layer in turn (`ReportWarmUpErrors`, `LogWarmUpError`) until one
  is logged as a WARNING -- an I/O error or an interrupt is not, so a failed fetch hides nothing after it: one the reads
  may not meet again (an internal error only the warm-up's path raises, a refused reservation) is seen. A log that
  fails fails nothing.
- **Step 4 (owner, 2026-12-02: lazy, bounded, nothing beside the file).** A pass's search keeps the blocks it places as
  its samples, lazily, one a block; at its cap they are thinned (a spacing that leaves half the cap over the pass, and
  from then nothing nearer a kept one), where they stopped at 256 K. The cap is 1/64 of DuckDB's memory limit an opened
  backup, split between its families (at least 4 K), and bounds the known-empty spans too (capped as the samples are),
  and is the search's own 256 K under no memory limit; their memory counts in the cache entry's estimate as a statement
  opens it (`Reweigh`). Thinned samples narrow what the order check of a new sample sees (`PassSearch::Keep`: its
  neighbours, an extent carried twice) -- a planted block a dropped sample would have contradicted may be kept: within
  the default's accepted risk (D1), not under `strict_layout`, which does not search.

Measured, the open (`mssql_backup_tables`) of the latency lab's backups (a CCI's database, 210 MB), main against
this, interleaved in one session, medians of 3 (local: of 5); re-measured 2026-12-03 against main after spec 088 task
7b (#719), with the review's changes:

| backup | 100 ms each way | 20 ms each way | local |
|---|---|---|---|
| plain | 5.03 -> **1.45 s** | 1.22 -> **0.48 s** | 9 / 9 ms |
| encrypted (0x33) | 2.66 -> **1.25 s** | 0.65 -> **0.44 s** | 15 / 13 ms |
| encrypted + MS_XPRESS | 2.94 -> **1.33 s** | 0.70 -> **0.35 s** | 19 / 18 ms |
| MS_XPRESS | 1.33 -> **1.12 s** | 0.33 / 0.31 s | 17 / 17 ms |
| MS_XPRESS, no columnstore (`eb_xpress`) | 0.67 -> **0.45 s** | 0.17 -> **0.12 s** | |

A call whose scope needs no columnstore -- `mssql_backup_views`, a rowstore table's scan -- no longer reads the
columnstore metadata. The review found it warmed for every scope (by its id, with the bootstrap's tables): a views
listing of the MS_XPRESS CCI's backup went 0.65 -> 1.10 s at 100 ms, its search the warm-up's longest. Warmed only by
the scope that needs it, the listing is 0.65 -> **0.44 s** (plain 4.89 -> 1.21 s, encrypted 2.42 -> 1.04 s); the
whole catalog's open pays for it a round of its own, 0.2 s at 100 ms for a plain or encrypted CCI's (1.23 -> 1.45 s and
1.06 -> 1.25 s against the warm-up for every scope).

What is left of an open at 100 ms is HEAD, the head and tail, the rank checks and the catalog's rounds -- and for a
compressed container its probes, which only a block map would spare (owner: built lazily, bounded, kept with the
opened backup; it is step 4's samples). A CCI's first scan at 100 ms, main against this: a plain one 2.02 / 1.95 s,
an encrypted one 2.08 / 1.97 s, an MS_XPRESS one 2.36 / 2.35 s.

- **Review (2026-12-03).** Two fresh reviews of the rebased branch; fixed: the head and tail were fetched by every
  statement's files, a cached opened backup's and a refresh's unchanged files too (`FetchEdges`, where headers are
  read); the columnstore metadata warmed for every scope (above); the model's warm-up repeated the bootstrap's every
  statement (skipped by id) and the chains' extents read twice; the run list published before it was owned (a
  `push_back` that throws left a freed list); a memory share that holds no sample left the largest cap, not the least;
  the cap did not bound the known-empty spans; the rank checks after the deciding one read but not counted. Tests added
  for each of D3's sums alone (a span over two half blocks, whose outputs are whole blocks; a run from a half block
  whose sums hold; seek entries one block and 512 bytes past their block) and for a placed block whose header parses but
  is not the run's (every read the walk's) -- each fails with the check it covers removed. Not changed: the fuzz harness
  does not compare placed reads with walked ones (a lying seek entry makes them differ by design: the default trusts the
  layout, D1); a placed block's 64 KB thread buffer, as the decoder's own. A final review of the whole branch: under no
  memory limit the cap was none (a share of no limit), now the search's own 256 K; under `max_threads := 1` the open's
  new side-by-side reads went to the pool, now one after another as the scan's (the review of #719); D3 places a backup
  of one file only (the docs said so of any).
- **Review of #725 (2026-12-03).** Fixed: under `max_threads := 1` a plan's deserialized open and the head and tail's
  fetch still read side by side (the serial scope now wraps `Deserialize`'s bind, and `FetchEdges` fetches nothing one
  after another); a warm-up of a remote file fetched each range twice with DuckDB's external file cache off (now only
  where its reads are kept, above). Measured at 100 ms, the open's GETs and time with the cache off, before / after /
  main: plain 105 / 73 / 85 GETs, 7.6 / 6.8 / 10.5 s; MS_XPRESS 123 / 86 / 94, 10.9 / 9.5 / 9.9 s (its counts vary run to
  run with its search's probes); encrypted (0x33) 74 / 68 / 140, 7.2 / 8.6 / 16.0 s -- there the container's 64 decoded blocks had kept part of the warm-up. With the
  cache on nothing changes (plain 20 GETs, 39 MB, 1.41 / 1.40 s). The bootstrap indexed `sysrowsets` before
  the other three were read, raising its "listed twice" earlier than before (the rowsets are looked through as read);
  D3's comment said more than the sums prove (above). Kept: a warm-up raises nothing (above), and warms a local file.
  Answered: the samples' cap is per opened backup and fixed at its search, as intended (a full and its differential
  are two entries, each counted in its own estimate); a broken run walks from the span's last mark, as every read of
  such a pass did before D3. An encrypted backup stored without compression of a TDE database (`tde256_enc_stored`, its
  pages in clear in the container) is placed and ranked now; it is not in the oracle lane (no key leg yet: spec 087's
  "Not yet"), so measured once on 2022: every table of it, and of `tde256_full`, `tde256_enc_full` and two encrypted
  stored backups, equal under the default and `strict_layout`, on main and on this branch.
- **Second review of #725 (2026-12-04).** Approved. Corrected here: D3's fallback (a pass the sums do not prove is not
  placed; a broken run walks the chain), D3's scope (a run of either stored kind, `0x23` too, in a container with no
  compression), and step 1's claim, which a database with a partition scheme breaks. The rest followed in a PR of its
  own (below).
- **The follow-ups of #725 (2026-12-04).**
  - **The partitioning tables warmed.** Where sysclsobjs lists a partition scheme (`ListsPartitionScheme`, as
    `ReadDataSpaces` reads it), `systypedsubobjs`, `syssingleobjrefs`, `sysiscols` and `sysobjvalues` are warmed in
    the model's round with the texts and the columnstore metadata. Measured on a synthetic database that grew (194 MB
    of rows, then a partition function, scheme and table, so their rows lie past the data), the open
    (`mssql_backup_tables`) at 100 ms each way 1.66 -> 1.43 s, at 20 ms 0.50 -> 0.45 s, locally 10 / 10 ms; a backup
    with no scheme unchanged (0.453 / 0.459 s at 100 ms). Medians of 3 (20 ms: 5), every result equal.
  - **A pass mapped by its headers one range -- one request -- at a time** under `max_threads := 1` or DuckDB's threads 1
    (`BuildPassMapInRanges`, which maps pass 2 on and a failed rank, had two or more in flight there) -- a scan's too:
    its `Execute` holds the serial scope under `max_threads := 1`, so a pass mapped at a lookup (`PageIndex::FallBack`,
    on the scan's thread) and every side-by-side read of the scan go one after another.
  - **`KeepsReads` as DuckDB decides it** (`ByteSource::KeepsReads`, above): httpfs at the pin sets a freshness
    deadline from `Cache-Control` / `Expires` (`no-cache` and `max-age=0` expire at once, `no-store` / `private` / a
    `Vary` on a header sent prohibit reuse), which `CanUseCache` follows whatever the ETag -- such a file's ranges were
    warmed and fetched twice; under `NO_VALIDATION` a file with no validator is cached, and was not warmed. Not matched:
    a deadline passed under `NO_VALIDATION` (the cached entry's deadline is not public, and the handle need not have
    opened its file: asking would cost a request).
  - **A warm-up's lost round seen** (step 3: `ReportWarmUpErrors`, `LogWarmUpError`).
  - **Tests** (`test_backup_warm_gate`, through a remote file system of the test's own -- `s3://fake/` over local
    files, its validators and deadline set by each case, its reads and the most in flight counted): `KeepsReads` for a
    local file, an ETag, a last-modified time, neither, a deadline ahead / passed, reuse prohibited, the cache off,
    `NO_VALIDATION`; `StatementWarmUpsPay` over a differential's full (`also`), an outer binding, DuckDB's threads 1;
    `FetchEdges` fetching nothing one after another or for a file nothing keeps; a header-mapped pass one range at a
    time under `max_threads := 1` and threads 1 (8 at once by default); `WarmSystemTables` reading nothing where the
    gate says no; a plan deserialized (`debug_verify_serializer`, `mssql_backup_cache` off) reading one range at a
    time under `max_threads := 1` (16 at once under 4); the warm-up's errors through the fake file system -- a refused
    read logged once, an I/O error and a format error (its bytes corrupted) not, none escaping -- and
    `ReportWarmUpErrors` logging the first that is not I/O after an I/O one, a sink that throws failing nothing;
    `LogWarmUpError` logging an internal error and a refused reservation, not I/O or an interrupt. Each fails with its
    fix undone.
  - **Review** (a fresh-context review of the change). Fixed: only the first error was reported, so a failed fetch
    could hide the internal error after it; a log that threw would fail the open; a pass mapped at a lookup during a
    scan under `max_threads := 1` kept 8 in flight (the scan had no serial scope); the test's temporary file named the
    same for two runs at once. Documented, not changed: the `NO_VALIDATION` deadline (above).
  - **The review of #733** (approved, two low points, both taken):
    - the partitioning tables' warm-up was reached by no test (its predicate always false, every test passed): the
      model's list is `ModelWarmTables`, and `test_backup_warm_gate` builds it from the `sysclsobjs` of the committed
      columnstore sample, which has a partition scheme (the four tables), and of `full.bak`, which has none (nothing);
      with the texts and a columnstore too, `sysobjvalues` once;
    - under `max_threads := 1` a range was one wave and still several requests: DuckDB's cache fetches a range's
      cache blocks side by side (`CachingFileHandle::Read`: a task a block on its ASYNC pool, which DuckDB's threads 1
      does not shrink), and its uncached read splits one past a block alike. So a pass mapped by its headers reads one
      request at a time there: a remote file's range takes no more than a cache block (`BuildPassMapInRanges`). Where
      the cache keeps its reads, a range ends at the end of the block it starts in (its last group whole, a group across
      the block's end the next range's first, its first block held: the wave before is kept until the next is fetched);
      where it does not, a range is a block's bytes. Other reads under `max_threads := 1` are not bound so: the chain
      walk's 4 MiB windows, a page across two uncached blocks. Tested through the cache with its default 8 MiB range:
      two blocks at once by default, one under the serial scope and under DuckDB's threads 1, the same map; the cache
      off, two reads of a block each, one at a time.

    Each fails with its fix undone.

## Task 6 (2026-12-04): many tables, the sweep

**The fixtures.** A synthetic database of 20,000 tables (`bench/many_tables_a.sql`, `bench/many_tables_b.sql`, run on
a throwaway SQL Server 2025; the backups stay in the lab's MinIO and in R2, not committed). Its tables, in twenty
schemas, `MIXED_PAGE_ALLOCATION ON`:

| share of tables | rows | where they lie |
|---|---|---|
| 80% | 1–30 (one page) | a mixed extent |
| 15% | 60–359 (2–6 pages) | mixed extents |
| 4% | 1,000–9,999 | |
| 1% | 10,000–69,999 | |

Half of the tables are heaps and half have a clustered key; some of the larger ones have a second index. In all,
1.1 GB of rows; backed up WITH COMPRESSION, the MS_XPRESS file is 328 MB and the ZSTD one 312 MB. Two variants:
- **A.** Each table is created and loaded in turn, so its catalog grows with its data. Its 5,300 catalog pages
  (`syscolpars` 2,066, `sysschobjs` 1,044, `sysallocunits` 266 ...) lie over the whole file.
- **B.** Every table is created first and loaded after. Its catalog lies at the file's head.

**Found on main** (the lab's MinIO behind 20 / 100 ms each way, 16 threads):
- **A's open reads the whole file.** At 20 ms 5.8 s, 165 GETs, 328 MB; at 100 ms 20.9 s; the walk (`strict_layout`)
  9.7 / 36.4 s. A trace of its GETs showed 78 rounds of one or two GETs, 17 of the 21 s: sysallocunits' leaf chain,
  walked page by page over extents spread through the file.
- **B's open reads 9.7 MB** (0.54 / 1.35 s). An import of B -- every table read, one query each -- takes 11.6 / 37.4 s
  and reads 318 MB in 159 GETs, nearly one after another (each table a small unit, one task).
- **Each statement opens the files again, and httpfs asks for their size and ETag** (a HEAD): an import at 20 ms paid
  46 ms a table, 15 minutes for 20,000. DuckDB's `enable_http_metadata_cache` keeps the answer for the instance: 1000
  tables in 0.14 s instead of 46 s (owner, 2026-12-04: documented for an importer in backups.md; no file handle kept
  across an ATTACH, so a file replaced in place is still noticed without it).
- **The cache's request sizing.** DuckDB's Parquet reader sizes its own requests (`RequestSizing::BY_READER`, since
  2026-09-25); ours are rounded to the cache's 2 MiB blocks (`BY_CACHE`). Under `external_file_cache_request_sizing =
  'EXACT'` A's open read 186 MB in 580 GETs, twice as slow at 20 and 100 ms (more rounds); over a link bound by its
  bandwidth (R2 from a desk) it may pay. Recorded, not changed.

**Decisions (owner, 2026-12-04).** A sweep, *Many tables*'s "one parallel sweep", two ways in:
- explicit: the setting `mssql_backup_sweep` and the ATTACH option `sweep` (the setting at the ATTACH when unset, for
  every version of a history);
- automatic: once what a pass's readers want covers half of its 2 MiB cache blocks -- at the open by the catalog's
  extents, between statements by what was read. The bytes read then stay within twice what was wanted.

**Built.**
- **The sweep** (`PassSearch::Sweep`, DuckDB-free).
  - A searched container pass is read as ranges of 8 MiB, a wave of them at a time (twice the threads, up to 16, at
    most an eighth of `memory_limit`). The DuckDB layer fetches a wave as one span -- its ranges and as far past the
    last as its walk reads -- in pieces of one remote cache block, each held as the cache's block while the wave is
    walked (`SweepSearchedPasses`). Under `max_threads := 1` or DuckDB's threads 1 a wave is one range, its pieces
    fetched one after another (an interrupt asked at each, the rest not fetched after one fails) and its walk on the
    calling thread: one request at a time, as the review of #733 settled it. A piece across two blocks would come back copied and the
    blocks let go (`ByteSource::Fetch`). A local file's walks read it themselves.
  - Each range is walked on the ASYNC pool (`RunSideBySide`) from its resync, reading each block's header and first
    bytes (`ContainerPassMedium::Walk`). It walks past its end by the resync's reach, so the blocks a resync skips are
    its predecessor's.
  - The successor's resync must be a block that walk reached: a range that settles on a planted chain breaks the order
    (OrderBroken, as D8 checks two pieces that abut).
  - Every group is kept as a sample, and the spans between them as empty, so no extent needs a probe after it and an
    absent one no read.
  - A pass of a family file (a striped plain set's, positions that are groups), a plain backup's (ranked), an
    uncompressed encrypted one's of one file (placed, D3) and a strict one's (walked) are not swept.
  - A sweep that fails fails nothing: an interrupt stops it and ends the open or the statement (asked once a wave --
    up to 16 ranges, ~128 MiB, none asked inside a range's walk -- and at each piece fetched one after another);
    otherwise the pass is given up for
    sweeps (`GiveUpSweep`: a broken order, a failed fetch, memory refused), so no statement reads it to the failure
    again, and an error that is neither I/O nor HTTP is logged as a WARNING. A statement does not wait for another's
    sweep (`try_lock`).
- **Regions.** A pass counts the remote cache blocks (`external_file_cache_remote_max_block_size`, under the default
  request sizing) its kept groups and empty spans lie in (`PassSearch::CoveredShare`, marked as they are kept, whether
  or not the cap keeps a sample). It estimates where wanted extents lie by interpolating between the samples around
  them (the tail read first when none lies above). `PageIndex::SweepWanted` asks it of one pass of
  `SweepablePasses` (its own and its full's): half covered, and its groups within the samples' cap.
- **When.**
  - The setting sweeps a call's backup that the opened-file cache keeps (one opened anew each call would be read whole
    each call), the ATTACH option an attached one: before the boot page is read (`EnsureTables(context, sweep)`), or
    at a later statement's open of an entry built without it. Not a remote file whose reads DuckDB's external file
    cache does not keep (its pass read whole, the bytes kept by nothing). An entry the opened-file cache let go is
    swept again when built again, from DuckDB's file cache while that holds the blocks.
  - Without them, `WarmUnits` asks with the extents the IAM chains it read list (`SweepWhenWanted`), before it warms
    them (its second round after a sweep too), and `EnsureTables` asks, for an entry built before, with what was
    read. The DuckDB layer sweeps the passes
    that are wanted, of a remote file, where warm-ups pay (`SweepWherePays`, `WarmUpsPay`: side by side, no serial
    scope). Asking fails nothing (it may read a pass's tail) but an interrupt, which ends the open or the statement.
- **sysallocunits' extents warmed** where they are spread. Its own row, on its first page, names its IAM chain; where
  its extents lie in eight cache blocks or more that no read has touched (`PageIndex::RegionsUnread`), they are read
  side by side (`WarmUnits`, every extent) before its leaf chain is walked, which also lets the open ask for a sweep
  there. Where they lie together the walk reads them in a few rounds: side by side the searches read up to two cache
  blocks more (measured on B before the gate: 13.7 against 9.7 MB, 3.4 against 2.8 s over R2).

**Measured** (MS_XPRESS, the lab's MinIO, 16 threads; main, then this change; every result equal, by count and a digest
of every row's hash):

| | 20 ms | 100 ms |
|---|---|---|
| A, the open | 5.8 s -> 2.1 s (swept by itself) | 20.9 s -> 4.7 s |
| A, the open with `sweep` | 1.8 s | 2.6 s |
| B, the open | 0.54 s -> 0.55 s (the same 5 GETs, 9.7 MB) | 1.35 s -> 1.37 s |
| B, an import (`enable_http_metadata_cache`) | 11.6 s -> 7.2 s (swept by itself, halfway) | 37.4 s -> 19.9 s |
| B, with `sweep`: the open, then the import | 1.8 + 2.0 s | 2.7 + 2.1 s |

- Each import read the file once (0.96–1.0× its bytes): *Testing and acceptance*'s ≤ 1.1×.
- ZSTD (A, 20 ms): 5.6 s -> 2.1 s.
- The benchmark's backups (`eb_xpress`, `eb_zstd`, `eb_enc`) open as before: the same GETs and bytes, the same time.
- Locally (a load of 7-8 on the machine, six interleaved runs) the opens are the same, and an import of A takes a
  median of 1.97 s on main and 1.91 s with this change.
- Over R2 from a desk (a link bound by its bandwidth, ~5 MB/s): A's open 77 s -> 58 s, the same 328 MB; B's open
  2.7-2.8 s -> 2.4-3.0 s, the same 9.7 MB; an import of B 2.8 + 75 s -> 59 + 2.1 s with `sweep`, 75 s by itself (the
  sweep's ranges no faster than the reads they replace on a link that bandwidth bounds).

**Tests.**
- `test_backup_sweep` (DuckDB-free, over a container of stored blocks, some naming no extent, the last among them):
  - Walk's groups and tail;
  - a sweep's waves fetched as spans over the pass, each past its last range by the walk's reach, each held until
    walked;
  - every group kept, every extent then found or found absent with no read, past the last group too;
  - every region read, those a block only crosses into too (regions smaller than a block);
  - a second sweep reading nothing, a family file's pass not swept;
  - a planted chain that rejoins the real one breaking the order, and the sweep given up;
  - CoveredShare and RegionsUnread: the head's regions, extents spread over the pass more than half and those of its
    first tenth less, the unread ones with the read ones the whole, everything once swept;
  - `SweepWanted`: extents spread over the pass wanted, those of its first tenth not, nor a pass of more groups than
    its samples.
- `test_backup_sweep` through DuckDB, on the committed compressed samples: the setting sweeps a kept backup at the next
  call (not without it, nor one opened anew each call), a stripe's passes and a differential's full's, an ATTACH's
  `sweep 'yes'` does, the automatic sweep is asked at the open and at a later statement's, and the extension's sweeper
  leaves a local file alone.
- `mssql_backup_sweep.test`: the rows the same with the setting on (read through the opened-file cache, so swept),
  every container form (MS_XPRESS, ZSTD, a stripe, 4 / 64 KB blocks, a differential over its full) and the listing;
  through the ATTACH option, a string; a value that is no boolean and a misspelt option refused.
- `test_backup_warm_gate`, `WarmUnits` after a sweep: a pass no sweep read still warmed, a swept one's extents taken
  from the cache. The automatic sweep end to end through its remote file system: at the open, and at the next
  statement after an open under `max_threads` 1, every table's rows the local file's; an interrupt it raises ends the
  open; the setting sweeps no remote file DuckDB's file cache does not keep (a WARNING once), a local one all the same.
- Each fix undone fails its check: the join check, the walk past its range, the empty span past the last group, the
  empty spans' regions, giving up, the cache condition, the remote condition.

**Review** (a fresh-context review of the change). Fixed:
- the wave's "pins" were a copy of each unaligned 8 MiB range, the cache blocks let go: now pieces of one cache block,
  held as the blocks themselves;
- a failed sweep was tried again by every statement: now given up;
- the share's tail read could fail an open: asking now fails nothing, and the gate is asked first;
- a local file's sweep could not be interrupted: asked at each wave;
- the automatic sweep ran under `max_threads := 1`: `WarmUpsPay`, which knows the serial scope;
- a second statement waited for another's sweep: `try_lock`;
- the setting swept a backup opened anew each call: only a kept one;
- a pass larger than the samples' cap was swept automatically: not now;
- a differential's full was not swept at the open: its passes are the overlay's sweepable ones too;
- every family of a striped set was swept when one was wanted: only the wanted ones;
- a wave's last range read past what was fetched, a resync decoded past its range, the tail was read again after a
  sweep, an extended sample's regions went unmarked;
- the docs (the passes swept, "pinned", the count of settings, the speed-up).

Documented, not changed:
- under `external_file_cache_request_sizing = 'EXACT'` the regions are not the fetches;
- a striped set's family counts every extent wanted as its own (an estimate by extent), so it is swept sooner;
- an explicit sweep of a pass larger than the samples' cap keeps its groups thinned.

**Rebased onto #731 and #724 (2026-12-05).**
- Measured again on main with #731's read ahead (the lab's MinIO, 100 ms, 16 threads, two interleaved runs; every
  result equal, by count and digest):
  - A, the open: 21.2 s -> 4.6 s, the same 165 GETs and 328 MB;
  - B, an import (`enable_http_metadata_cache`, the open not counted): 37.6-37.8 s -> 20.5-20.6 s by itself, the same
    159 GETs and 318 MB; 1.9-2.4 s and no GET after an open with `sweep`.
- Fixed (a fresh review of the rebase): the scan's init read side by side under `max_threads := 1`, outside the
  bind's serial scope. Under `recovery := true` (spec 090 PR 1, #724) it builds the whole model -- its warm-ups, an
  automatic sweep among them -- and redoes the tail; D11's status (`CheckStatementFuzzy`, the default) reads the tail
  and may map a pass for a page its search misses. The init now holds `SerialSideBySide` throughout, as the bind's
  open does (the review of #725). Not tested: no check over the committed samples told the two apart, what the init
  reads being cached by then (tried: `tail_window` under `recovery := true` and `max_threads := 1`). Since spec 090
  PR 2 (#738) restore mode recovers at bind (`RecoverCatalog`), under the bind's scope; the init's holds D11's reads.
- Found, not changed (on main; #733's places do not reach it): under `max_threads := 1`, a read that spans several of
  DuckDB's cache blocks is still several requests at once. `CachingFileHandle::Read` fetches the blocks a read misses
  side by side (`FetchBlockTask`), and with the cache off `ReadUncached` splits a read into `ReadRangeTask`s, whatever
  the serial scope. #733 split its own reads by DuckDB's block size; others are not, e.g.:
  - the open's head: sized by a 2 MiB cache block (`CACHE_BLOCK`, in `SearchFor`), so where DuckDB's block is
    smaller it spans several, 6 at once under a test file system of 256 KiB blocks; and at least 64 stored blocks,
    so a container stored without compression (64 KiB blocks) spans three 2 MiB ones or four, the first likely
    cached by the headers' read (not measured);
  - `PrimeTail`'s windows of up to 4 MiB, and a 1 MiB search window that straddles a block boundary.

  A follow-up: such reads made a block at a time under the serial scope.

**The review of #736** (oluies, at 3704f10f; two points, read against the source). Both fixed:
- `mssql_backup_sweep.test` compared a read with no sweep with another: it turned `mssql_backup_cache` off and left
  it so, and the setting sweeps only a backup the cache keeps. The rows under the setting are now read with the cache
  on (the ATTACH's with it off again, opened anew), and `test_backup_sweep` checks that the setting sweeps both
  families' searched passes of a stripe and a differential's full; its ATTACH check, which met the backup the setting
  had swept, now opens it anew.
- `WarmUnits` left its second round out once any pass was swept, so the extents the chains list in a pass no sweep
  read (a stripe's other family under the half, a differential's full, a pass mapped by its headers) were fetched one
  after another by the tables' reads. The second round now always runs. A swept pass's extents are decoded from the
  cache there, nothing fetched, or fetched side by side again where the cache let them go.
  - Skipping a swept pass's extents was built first and dropped (a fresh review): a pass swept explicitly can be
    larger than DuckDB's file cache, its first waves let go, and its catalog's extents would then be read one round
    trip at a time; past the samples' cap, locating them probes. As after an explicit sweep before this, they are
    warmed.
  - `test_backup_warm_gate`, through its remote file system: a sweep said to have taken place where none of the
    passes was swept still has the second round read (with the file cache off; none with the return put back), and
    every pass swept has it fetch nothing.
  - Measured (the lab's MinIO, 100 ms, interleaved, before -> after): the same GETs and bytes everywhere, the same
    rows; A's open 4.64 -> 4.64 s (medians of 3), B's open 1.37 -> 1.36 s and its import 20.6 -> 20.5 s (two runs
    each).

**The second review of #736** (oluies, at 3704f10f, posted before the fixes above; its points 1 and 4 are theirs).
Read against the source, each holds:
- **An interrupt during the automatic sweep was swallowed.** `WarmUnits` caught everything `SweepWhenWanted`
  raised and returned, and the reads after it ask for no interrupt: Ctrl-C at a remote open stopped the sweep, and the
  open went on to its end probe by probe. `WarmUnits` (DuckDB-free: it cannot name `InterruptException`) now catches
  nothing there -- the sweeper raises nothing else (`SweepSearchedPasses`' contract, stated on `PassSweeper` too).
  A fresh review of these fixes found an interrupt also lost inside the sweep: one that comes back through a fetch's
  or a walk's `ErrorData` is a plain `Exception` of type INTERRUPT, not `InterruptException`, so the serial fetch's
  piece stopped its wave on it and the pass was given up (`GiveUpSweep`). Asked by its type and of the context, it now
  ends the sweep there and in the share's read.
- **The automatic sweep was run by no test.** `test_backup_warm_gate` now drives the extension's own sweeper and gate
  through its remote file system on `json_full`: the open sweeps the pass by itself and every table's rows equal the
  local file's; an open under `max_threads` 1 sweeps nothing and the next statement sweeps it by what the open read
  (`SweepBuilt`; an open with no model, whose warm-ups could ask too; the pass lies in two cache blocks, so this is
  the wiring), the rows the same; an interrupt ends the open, raised inside the sweeper (a shim notes it; the open
  succeeds with the catch put back). `test_backup_sweep` checks `SweepWanted`'s two gates on a synthetic pass: the half, and no more groups than
  the samples kept. The samples' cap is never below `MIN_SAMPLES` (4,096 groups, ~256 MB of data), and every
  committed sample's catalog fills most of its pass: neither gate says no through DuckDB on them.
- **The setting rebuilds and sweeps again an entry the cache let go** (not measured). Kept as it is and documented:
  while DuckDB's file cache holds the blocks the sweep fetches nothing; when it let them go too, the bytes are those an
  import reads anyway. Where `memory_limit` is too tight to keep the entry, the setting off spares the reread.
- **An explicit sweep of a remote file nothing keeps** (DuckDB's external file cache off, a file with no version) read
  the pass whole and kept only its map, the scans then reading the bytes again; the automatic one is not asked there.
  Now not run (`SweepSearchedPasses`: `KeepsReads`), a local file still swept; `test_backup_warm_gate` checks both
  (with the check removed, the remote one is swept). Asked for and not run, it is said once a pass as a WARNING in
  DuckDB's log (owner, 2026-12-06: `PassSearch::NoteSweepSkipped`), noted only where the log takes it (a fresh review:
  noted with logging off, as it is by default, it was never said once logging was turned on); every file skipped
  for the first time named. Checked: with logging off at the first open, the next statement says it, the one after
  nothing more.
- **Docs**: `backup_files.hpp`'s contract and *Sweep*'s "asked at each wave" (once a wave, up to ~128 MiB, none inside
  a range's walk) are corrected.
- Its conflicts with main were the rebase's (*Rebased onto #731 and #724*), resolved as it says; the sweep tests ran
  under the read-ahead lane, and restore mode builds on the same `EnsureTables`, so its open carries the sweep.

## Task 5's rest (2026-12-06): the log tail read ahead

**Measured first** (latlab: MinIO behind a delay proxy, SQL Server 2022's log backup of 800k inserts, a third of the
rows updated, a seventh deleted -- 531 MB, 81 MB under MS_XPRESS; `mssql_backup_transactions`, main at cf8a87e8):

| | local | MinIO | 20 ms | 100 ms |
|---|---|---|---|---|
| plain, 266 GETs, 531 MB | 0.26 s | 2.2 s | 8.7 s | 32.2 s |
| MS_XPRESS, 41 GETs, 81 MB | 0.63 s | 0.97 s | 2.9 s | 10.0 s |

`LogTailCursor` read the tail in 4 MiB chunks, one after another: 266 × ~120 ms is the 32 s. MS_XPRESS's decode is
about 0.4 s of a 556 MB log on one thread.

**Decided (owner, 2026-12-06): A, reading ahead, before B, decoding in parallel** -- "но нужно учитывать что большие
бекапы по несколько терабайт могут быть". A reads the tail's file bytes ahead into DuckDB's external file cache, as
the scan's read-ahead (task 4 part 2) and the sweep (task 6) do; its decode and parse stay in order on the reader. B
(the design above: pieces decoded side by side into a reserved queue) would also work with the cache off and
decode in parallel, but places a compressed piece's start by a probe and accounts its queue itself, for 0.4 s of a
556 MB log. At terabytes nothing is read whole ahead: a window of two waves moves with the reads.

**Built.**
- `RandomAccess::ReadInOrder(from, to)` (DuckDB-free, null by default): a stream asked to read a range in order
  returns an `InOrderReads`, told where before each read (`Before(offset, count)`, offsets never going back).
  `LogTailCursor` asks once, at its first chunk, from it to the last stream's end, and tells it before each chunk.
  Every reader of the tail goes through the cursor: D11's summary, restore mode's two passes, the record listing.
- `ContainerStream::ReadInOrder` asks its file for the bytes from at or before the first read's block to the chain's
  end (no farther than the range's output, a sixteenth more and a slack, could reach) and maps each read to where the
  chain's reads of it start, reading nothing: `FileAtOrBefore`, the walk's frontier, or the mark before the block
  where the walk has passed it (a recovery's second pass reads a walked tail). Told length: the read's, a sixteenth
  more, a mark's distance and a block either side. It tells the larger of that and the last: a read that walked less
  than a mark past the frontier leaves the next one at the mark before it (a fresh review; not reached by the
  committed tests, the max kept as the contract says, offsets never going back).
- `BoundFile::ReadInOrder` keeps two waves ahead of the reads: each up to 16 ranges of 8 MiB (the sweep's) and at
  most a sixteenth of `memory_limit`, in pieces of the cache's block (the cache's block itself held, not a copy),
  fetched by a DuckDB `TaskExecutor` on the ASYNC pool. A wave is held while the reads are in it and let go when they
  pass it; the waves a read touches are scheduled and one more past them. Going, a wave's executor cancels the
  fetches not started and waits for the others (at most a piece a thread). A failed fetch is dropped (the read meets
  it again, in its own words); an interrupt is asked before each read. The cursor lets its waves go at the tail's
  end, and when a reader that stops early says so (`StopReadingAhead`): restore mode's first pass stops at LastLSN
  and its cursor lived through the second pass, its last waves held beside the second's (a fresh review).
  - The read waits for no wave. DuckDB's cache makes a read of a block being fetched wait for that fetch
    (`CacheBlockState::LOADING`) and fetches one not started itself, which the wave's task then finds loaded: a
    read waits for its own pieces only, each fetched once. A first build waited for the waves a read touched
    (`WorkOnTasks`): the same requests, 3-7 % slower (below), so it was dropped; the test's "each piece fetched once"
    held without it, which is how the cache's wait was found.
  - Where it pays: a remote file whose reads the cache keeps (`KeepsReads`: else every range fetched twice), not
    under a serial scope (`max_threads := 1`) or DuckDB's threads 1. A local file is read as before
    (`MSSQL_TEST_BACKUP_READ_AHEAD=1`, `ReadsAheadLocally()`, counts one too: the read-ahead lane runs the backup SQL
    tests through it -- its scheduling and lifetimes; DuckDB does not cache a local file, so its pieces are copies,
    2 MiB as a remote file's, not the local cache block's 16 KiB: a fresh review counted 8,192 tasks a wave).

**Measured** (the same log, interleaved, two runs each, the median; ra1 waited for the waves, ra2 is what is kept):

| | MinIO | 20 ms | 100 ms |
|---|---|---|---|
| plain: main / ra1 / ra2 | 2.26 / 2.01 / 1.95 s | 8.66 / 2.72 / 2.57 s | 31.6 / 5.19 / 4.82 s |
| MS_XPRESS: main / ra1 / ra2 | 1.02 / 0.96 / 0.94 s | 2.93 / 1.34 / 1.28 s | 9.82 / 2.63 / 2.58 s |

The same GETs and bytes (266, 531 MB; 41, 81 MB) and the same rows (42,942 transactions, 1,993,772 records, equal
hashes). A full backup's tail of a few MB reads as before (eb_xpress, many_xpress, eb_plain at 100 ms: within 1 %).
The proxy (one python process) caps the waves' bandwidth: at 100 ms what is left is about one round trip a wave and
the transfer.

**Tests.**
- `test_backup_log_tail`: the cursor asks once, from its first stream's log to its last's end, and tells each chunk
  before reading it, never going back; the records the same; what it holds ahead let go at the tail's end and on
  `StopReadingAhead`.
- `test_backup_container`: `FileAtOrBefore` reads nothing and is at or before the block (the frontier unwalked, a
  mark within 256 KiB and a block once walked); the file asked once, from at or before the first block to the
  chain's end; each read's blocks inside what the file is told, in order; a memory file reads nothing ahead.
- `test_backup_warm_gate` (the fake remote file system, 64 KiB cache blocks, `memory_limit` 8 MiB: waves of 512 KiB):
  each piece fetched once and the reads served from the cache, never more than two waves fetched past the reads, a
  wave's pieces side by side; gone early, nothing left running and nothing fetched after; not where nothing keeps
  the reads, under `SerialSideBySide`, DuckDB's threads 1, the cache off, nor for a local file; a log backup's
  records and transactions read through it as the local file's.

**Left.**
- The pieces decoded in parallel (B): the decode is 0.4 s of a 556 MB MS_XPRESS log on one thread; it would pay
  where the link outruns a core (in-region object storage, a log of hundreds of GB). Task 9 measured the decode: B
  would pay above about 200 MB/s. Not built.
- With the external file cache off a remote tail is read as before, one chunk at a time.

**Also here: the review of #736's nit.** `SweepWherePays` lets an interrupt through and, in a debug build, raises an
internal error naming anything else that escapes it -- `PassSweeper`'s contract, which `WarmUnits` (DuckDB-free: it
cannot name an interrupt) takes on its word.

## Task 9 (2026-12-07): the measurements

The problem table re-run, and this spec's gates, against main before spec 097. Three builds read the same files in
fresh processes, interleaved, three runs each, the median:
- **before**: main of 2026-11-29, which walks the chain (the build that measured the problem table);
- **strict**: main at cbe17f42 under `mssql_backup_strict_layout := true`;
- **now**: main at cbe17f42, its default.

The numbers are the open (`mssql_backup_tables`) plus the table's scan, and the MB both read, from DuckDB's HTTP log.
Every run of a set returned the same rows (one digest across the three builds).

**R2** (from the owner's Mac, over a link of about 5 MB/s that bounds the reads; `t1m`, 16 threads):

| form | before | strict | now | |
|---|---|---|---|---|
| MS_XPRESS | 0.97 + 27.97 = 28.9 s, 154 MB | 28.7 s, 154 MB | 0.80 + 2.51 = 3.3 s, 18 MB | 8.7× |
| ZSTD | 0.81 + 34.52 = 35.3 s, 192 MB | 36.2 s, 192 MB | 0.96 + 2.80 = 3.8 s, 22 MB | 9.4× |
| encrypted, MS_XPRESS | 0.96 + 27.26 = 28.2 s, 154 MB | 28.9 s, 154 MB | 0.87 + 2.49 = 3.4 s, 18 MB | 8.4× |
| TDE, MS_XPRESS | 0.82 + 28.95 = 29.8 s, 155 MB | 29.0 s, 155 MB | 0.76 + 2.67 = 3.4 s, 19 MB | 8.7× |
| MS_XPRESS, BLOCKSIZE 64 KB | 1.00 + 27.50 = 28.5 s, 154 MB | 28.1 s, 154 MB | 0.88 + 2.62 = 3.5 s, 18 MB | 8.1× |
| encrypted, stored | 1.17 + 135.26 = 136.4 s, 699 MB | 127.5 s, 699 MB | **6.76** + 10.18 = 16.9 s, 103 MB | 8.1× |
| plain MTF (no container) | 8.57 + 9.43 = 18.0 s, 109 MB | 17.5 s, 109 MB | 8.29 + 9.56 = 17.9 s, 109 MB | 1.0× |

**MinIO behind the delay proxy** (latlab; the same files, no BLOCKSIZE 64 KB copy there). `t1m` and, for a table that
is most of the file, `t10m`; before → now, open + scan:

| form | t1m, 0 ms | t1m, 20 ms | t1m, 100 ms | t10m, 20 ms | t10m, 100 ms |
|---|---|---|---|---|---|
| MS_XPRESS | 1.0 → 0.2 s | 4.1 → 0.4 s | 16.9 → 1.4 s | 4.0 → 1.3 s | 15.7 → 4.1 s |
| ZSTD | 1.1 → 0.2 s | 5.2 → 0.5 s | 21.1 → 1.8 s | 4.8 → 1.5 s | 19.5 → 4.1 s |
| encrypted, MS_XPRESS | 0.9 → 0.2 s | 4.8 → 0.5 s | 17.1 → 1.5 s | 3.9 → 1.4 s | 16.1 → 4.2 s |
| TDE, MS_XPRESS | 0.9 → 0.2 s | 4.3 → 0.5 s | 17.1 → 1.6 s | 4.0 → 1.4 s | 15.9 → 4.2 s |
| encrypted, stored | 3.8 → 0.6 s | 17.8 → 0.8 s | 75.5 → 1.9 s | 17.0 → 3.5 s | 69.0 → 5.5 s |
| plain MTF | 0.6 → 0.5 s | 1.8 → 0.9 s | 6.8 → 2.1 s | 7.2 → 3.4 s | 23.5 → 5.6 s |

`t10m` reads the same bytes either way (the table is most of the file); what it gains is GETs side by side (peak 9-13
in flight for the compressed forms, 59-60 for stored and plain, against one before -- four for plain). Strict reads the
bytes before read. A plain file has no container, so strict changes nothing there and it reads as now (`t10m` at
100 ms: 19.2 s before, 4.1 strict, 4.3 now): task 4 part 2's read-ahead and task 5's side-by-side checks (the plain
open 4.3 -> 1.3 s at 100 ms) serve every mode. Strict's and now's container opens are a round faster than before's
(0.44-0.65 against 0.65-0.86 s at 100 ms).

**The gates** (*Testing and acceptance*):
- *t1m open + scan at least 3× faster for every container form* (R2): met, 8.1-9.4×; over MinIO 4.9-6.8× at 0 ms,
  9-23× at 20 ms, 11-39× at 100 ms.
- *A t1m scan reads ≤ 1.5× the table's own bytes plus the probes*: met. `t1m` reserves 7,945 pages, 62 MB
  (`sysallocunits.pcreserved`); stored, the scan reads 62 MB; compressed, 14-18 MB, against about 13.5 MB at the
  file's own ratio (161 MB for 739 MB plain).
- *The GETs in flight are > 1 wherever more than one target or run is pending*: met; 2-3 for `t1m` compressed (a
  table of 7-9 GETs' worth), 29-30 stored and plain, 9-13 / 59 for `t10m`.
- *The open no slower than the walk's*, and *the open reads no more than the walk's*: met for the compressed forms
  (2-3 GETs and 2.8-4.3 MB either way; 0.12 against 0.17-0.22 s at 20 ms, 0.44-0.65 against 0.65-0.86 s at 100 ms; on
  R2 0.76-0.96 against 0.81-1.00 s, within its noise). **Neither met for a stored encrypted container**: 6.76 s against
  1.17 s on R2, 21 GETs and 41 MB against 3 and 5 MB; 1.03 against 0.65-0.86 s at 100 ms. D3 ranks its pass from the GAM, as a plain backup's is
  ranked, and the rank's 16 checks (`CheckRanks`, side by side) each read a 64 KB group through a 2 MiB cache block:
  32 MB the link carries for 1 MB used. On a link that latency bounds it is one round; on R2 from here, 5 s. The
  whole is still 8× faster. Reading the checks' bytes alone would bring it to about 3.4 s (the sweep below, its
  EXACT row): the rest is the rank's rounds, the GAMs read in turn and the checks, which the walk does not make.
- *An import of every table reads ≤ 1.1× the file*: met in task 6 (0.96-1.0×).

**A file of terabytes: the GAMs** (the open question of D8's open, step 2). Two synthetic full backups of SQL Server
2022, each database dropped after its backup. Each holds a table of 100k rows at the file's start (the *first table*),
a heap of one row a page filling the file, and a table of 100k rows after it (the *last table*):
- **MS_XPRESS, a 65 GB data file, 16 GAM intervals** (the heap 62 GB; a 597 MB backup): the open reads 2 GETs
  (2.9 MB) whatever the intervals, and the last table's scan 4 GETs (8 MB): a full's first pass in a compressed
  container is searched by page id, not ranked, so no GAM is read in turn. Behind 100 ms each way the last table is
  scanned in 1.1 s against 61 s walked (283 GETs, 566 MB); 0.27 against 14.5 s at 20 ms.
- **Plain, an 18 GB data file, 5 intervals** (the heap 16 GB; a 17 GB backup): the open reads 27 GETs (52 MB) and
  takes 2.2 s at 100 ms, against `eb_plain`'s one interval, 24 GETs (47 MB) and 1.2 s: about a quarter of a second an
  interval, one after another (`RankedPassBuilder`: an interval's GAM is found at the rank its predecessors' allocated
  extents give). The last table's scan 4 GETs, 0.9 s.
- So a compressed or TDE full's open reads no GAM in turn: 2 GETs from one interval to 16. How many probes the search
  needs on a file of terabytes is not measured here. What is ranked reads a GAM group per interval in turn at the
  open: a plain backup of one family, a stored encrypted container (D3), and a differential's first pass of one
  family, compressed or not (ranked from its GAM and DCM pages). At 1 TB, about 250 intervals: by these numbers about
  a minute behind 100 ms each way, about 2 min over R2 from here (2 MiB each). Reading only the intervals a read
  needs (D8's "lazily") is not built: task 10.
- The search's own cost: a table at the very start of the file pays the probes the walk does not need. The
  MS_XPRESS database's first table, its scan: 2-3 GETs against 1; 0.65 against 0.42 s at 100 ms, 0.20 against 0.10 s
  at 20 ms.

**The log tail decoded in parallel (B)** (task 5's rest left it to this measurement). The 531 MB log of task 5 (81 MB
under MS_XPRESS), `mssql_backup_transactions`, main:

| | local | MinIO, no proxy |
|---|---|---|
| plain | 0.29 s | 2.92 s (531 MB) |
| MS_XPRESS | 0.71 s | 1.07 s (81 MB) |

The decode is 0.4 s of MS_XPRESS's 0.71 s locally: 81 MB in 0.4 s, so B, which would decode it side by side, pays
only where the link carries more than about 200 MB/s (derived, B not built). MinIO with no proxy is at that edge (its
plain log at about 180 MB/s); there B might save up to about half of the 1.07 s. Behind 20 ms or more, or over R2,
the transfer bounds the read and B gains nothing. Not built: in-region object storage, a log of hundreds of GB, is where it would be
measured first.

**`max_gap`** (*Testing and acceptance*: swept on R2). Since D8 no range is coalesced by a gap of ours: every read
goes through DuckDB's external file cache, whose block (`external_file_cache_remote_max_block_size`, 2 MiB) decides
what a GET carries. Swept instead, on R2, interleaved, three runs, `t1m` under the default, open + scan:

| `external_file_cache_remote_max_block_size` | MS_XPRESS | encrypted, stored | plain MTF |
|---|---|---|---|
| 2 MiB (DuckDB's default) | 0.91 + 2.25 s, 9 GETs, 18 MB | 7.63 + 10.02 s, 52 GETs, 103 MB | 8.10 + 10.12 s, 55 GETs, 109 MB |
| 1 MiB | 0.98 + 2.89 s, 18, 18 MB | 4.67 + 10.53 s, 85, 84 MB | 5.30 + 10.35 s, 88, 87 MB |
| 512 KiB | 0.75 + 3.07 s, 36, 18 MB | 3.95 + 11.19 s, 152, 76 MB | 4.39 + 10.70 s, 155, 77 MB |
| 256 KiB | 0.76 + 3.64 s, 71, 18 MB | 3.41 + 10.81 s, 286, 71 MB | 2.92 + 10.76 s, 288, 72 MB |
| `external_file_cache_request_sizing = 'EXACT'` | 2.02 + 3.15 s, 67, 18 MB | 3.37 + 11.40 s, 1,056, 67 MB | 2.35 + 11.15 s, 1,053, 66 MB |

- The scans read best at 2 MiB, every form: fewer, larger GETs, the same bytes (the table's own and the probes').
- The opens of a stored and a plain file read best small: their checks, GAMs and catalog pages are 64 KB groups, a
  2 MiB block apiece. On a link that bandwidth bounds, as R2 from here, 2 MiB costs them 4-6 s.
- Chosen: DuckDB's default stays, nothing of ours to set. The open's small reads sized by the reader (DuckDB's
  `RequestSizing::BY_READER`, a file opened for them alone) would take the best of both: about 3.4 + 10.0 s for the
  stored file and 2.4 + 10.1 s for the plain one on R2. Task 10, not built.


**Columnstore and values off row** (the owner, 2026-12-07: a clustered columnstore now reads, spec 088, and its
segments and dictionaries are LOB trees, as values off row are). Strict against now (before is left out: it cannot read a
columnstore, spec 088 came after it), the same three runs, open + scan; a full read hashes every column, a projection one
(`a`). The files:
- 088 7b's clustered columnstore of 10M rows (`id bigint, a int, b varchar(40), c datetime2(3), d decimal(12,2)`),
  125 MB under MS_XPRESS, 211 MB plain;
- task 4 part 3's 10,000 values of 24 KB off row (`lob2`, MS_XPRESS, 233 MB);
- `deep97`, new, synthetic (SQL Server 2022): a clustered columnstore of 4 rowgroups of 1,048,576 rows whose two
  bigint columns and a float are random, each such segment 8.4 MB (`on_disk_size`); and 14 values off row of 8 MB
  (12) and 32 MB (2), random in every 64 KB, about 1,000 and 4,000 data pages a value. 273 MB under MS_XPRESS,
  300 MB plain.

| read | 20 ms | 100 ms | R2 | in flight, now |
|---|---|---|---|---|
| CCI 10M, MS_XPRESS, every column | 5.9 → 2.3 s | 14.3 → 4.0 s | 23.2 → 21.4 s | 37-38 |
| CCI 10M, MS_XPRESS, one column | 3.6 → 1.2 s | 13.3 → 3.6 s | 24.1 → 14.4 s | 12 |
| CCI 10M, plain, every column | 2.2 → 2.5 s | 4.1 → 4.0 s | 32.8 → 32.4 s | 50 |
| CCI of 8.4 MB segments, MS_XPRESS, every column | 4.2 → 1.7 s | 12.3 → 4.1 s | 21.7 → 17.6 s | 12-14 |
| CCI of 8.4 MB segments, MS_XPRESS, one column | 2.8 → 1.3 s | 10.3 → 4.2 s | 16.7 → 11.6 s | 4-5 |
| CCI of 8.4 MB segments, plain, one column | 1.1 → 1.2 s | 3.4 → 3.4 s | 13.9 → 14.1 s | 4 |
| 10,000 values of 24 KB, MS_XPRESS | 7.7 → 2.9 s | 26.4 → 4.1 s | 47.2 → 33.5 s | 14 |
| 14 values of 8-32 MB, MS_XPRESS | 9.1 → 6.3 s | 29.7 → 20.0 s | 54.8 → 35.3 s | 2 |
| 14 values of 8-32 MB, plain | 4.9 → 5.5 s | 18.9 → 17.8 s | 37.5 → 39.3 s | 1 |

The same rows in every run. A plain file has no container, so strict changes nothing there.
- **A large blob is read by one task, a page at a time.** `BlobPageFetch` (7b) and a chunk's `OffRowExtents` (task 4
  part 3) fetch the extent of the page `WalkLob` asks for, then the next. The 14 large values lie in one in-row page,
  one unit, one task: 1-2 GETs in flight, the scan's 142-164 MB in 16-18 s at 100 ms (about 9 MB/s), where `t10m`'s 600 MB took
  4.3-4.4 s with 59 in flight. A columnstore's rowgroup reads its column blobs side by side (7b), each blob still a
  page at a time: one column of the 8.4 MB segments keeps 4-5 GETs in flight, one a rowgroup. Many small values are
  read side by side by the tasks (`lob2`: 14 in flight, 26.4 → 4.1 s at 100 ms).
- How deep a tree is matters less than this: `WalkLob` walks it depth first, a fetch an internal page; those are few,
  the leaves are the bytes, and all are read one after another.
- Over R2 from here the link's bandwidth bounds these reads either way (the large values: 164 MB in 32 s, about
  5 MB/s); the gain of reading a blob's leaves side by side is where latency bounds, as for every read here.
- A plain columnstore backup's open is the plain open (6.7-7.7 s on R2, 20 GETs, 39 MB); an MS_XPRESS one's 2.7-2.9 s
  now against 6.7-8.2 s strict.

**Left**: task 10 below, with what the columnstore and the values off row showed.

## Task 10, step 1 (2026-12-07): a blob's leaves read ahead

Task 9 measured a large blob -- a value stored off row, a columnstore's segment or dictionary -- read by one task a page
at a time: 14 values of 8-32 MB at 100 ms in 20 s with 1-2 GETs in flight.

**Built** (the owner's go-ahead, 2026-12-07).
- `LeavesReadAhead` (backup_lob, DuckDB-free). Before an assembling walk of a value of `min_bytes` or more, the value is
  mapped (`LobWalk::MapOnly`) and its leaves' pages kept in the walk's order. The walk's fetch reads a window of leaves
  ahead (`LobLeavesRead`) when it reaches the window's first leaf. During the map, a node's children of links are read
  ahead before the map reads the first: the walk now tells its sink a node's children before it descends
  (`LobSink::Children`, asked only of a sink that wants them: `WantsChildren`), so a level of the tree is a round, not a
  page after another. A map that fails, whatever the error, gives the walk its own fetch: the walk meets in its own
  order what it met before (a pending leaf before a later page's I/O error is NULL under `fuzzy := 'warn'`, as it was)
  and says it as it did.
- `LeavesAheadFor` (backup_files, DuckDB):
  - `min_bytes` is three cache blocks, 6 MiB with DuckDB's default.
  - A window is as large as `BoundFile::ReadInOrder`'s wave, up to 16 × 8 MiB, but every thread's together a sixteenth
    of `memory_limit` at most: each of DuckDB's threads may walk a value at once.
  - Its read takes the extents a window's leaves lie in, each once, through the first of its leaves' pages that is
    live. It cuts them into up to 16 runs read side by side (`RunSideBySide`). Each run's extents are read in turn by
    `PageStore::PrefetchExtent`, located as the decode locates them, not decoded, and kept by DuckDB's external file
    cache for the walk.
  - Errors are dropped, and an interrupt ends a run.
- Where:
  - the scan's values off row (`RecordStager::ReadLeavesAhead`, its three assembling walks);
  - a columnstore rowgroup's blobs (`RowgroupReader`: segments, dictionaries and values off row, through `ReadBlob` /
    `ReadOffRowEntry`).

  Both only where `LeavesAheadPay`: not `max_threads := 1`, DuckDB's threads more than 1 and ASYNC threads, and as
  `ReadAheadPays` -- a
  remote file whose reads are kept, a container read by the search (`MSSQL_TEST_BACKUP_READ_AHEAD=1`: a local one
  too). Restore mode's and the change listing's walks are as before.
- Task 10's item 7 is dropped (the owner, 2026-12-07): `ColumnstoreReadBound` reads IAM pages the open already holds.
  A test that failed every read inside side-by-side jobs found none of its reads reaching the file.

**Measured** (MinIO behind the delay proxy, main against this, open + scan, the median of 5 runs, of 3 where marked; the
same rows and GETs):

| | 20 ms | 100 ms | in flight |
|---|---|---|---|
| 14 values of 8-32 MB, MS_XPRESS | 5.8 → 4.2 s | 20.2 → 10.8 s | 2 → 13 |
| 14 values of 8-32 MB, plain | 4.9 → 3.2 s | 17.8 → 9.6 s | 1 → 13 |
| one column of 8.4 MB segments, plain | 1.28 → 1.07 s | 3.4 → 3.0 s | 4 → 7 |
| one column of 8.4 MB segments, MS_XPRESS (3 runs) | 1.36 → 1.25 s | 4.1 → 4.0 s | 4 → 5 |
| CCI of 10M rows, every column (one column's segments 6.4 MB) | 1.58 → 1.71 s | 3.84 → 3.59 s | 38 → 40 |
| CCI of 10M rows, one column (3.2 MB segments: not read ahead) | 1.39 → 1.57 s | 4.23 → 4.01 s | 12 |
| 10,000 values of 24 KB (3 runs: not read ahead) | 1.95 → 1.94 s | 4.05 → 3.95 s | 15 |

- The rows read through main's code differ by the lab's spread, about 0.2 s at 20 ms.
- A first build read ahead a value of one cache block or more. The columnstore of 10M rows (segments of 1-3 MB) then
  read 1.3 → 1.8 s at 20 ms (3 runs: 1.1-1.6 s against 1.0-1.8 s), so the threshold is three blocks: below that a map
  round and a leaves round cost about what the blocks one after another do.
- Why 2× and not more:
  - a value is still three rounds -- its root, a level of internal pages, its leaves;
  - a chunk's values are read one after another;
  - a compressed segment's blocks are located by the search before they are read, which reading ahead does not take
    out (MS_XPRESS segments: no gain).

- A fresh review (no bug found), fixed:
  - Every value off row walked copied the scan's fetch, and every node of links built its children's list, read ahead
    or not. Now `AssembleFetch` hands the fetch itself over where nothing is read ahead, and the walk lists children
    only for a sink that wants them. Measured locally, within the spread: 10,000 values of 24 KB 0.097 / 0.105 s,
    the 14 large values 0.52 / 0.55 s.
  - A window was a single reader's wave. Each task's now has its share of the sixteenth.
  - The map let an error other than a FormatError out (a later page's I/O error before a pending leaf's NULL).
  - With no ASYNC threads the windows were read on the walk's thread: the map's round for nothing.
  - A test could not fail on what it named: the map's own refusal is now checked to throw nothing.

**Tests.**
- `test_backup_lob`: a value read ahead is the value. A level's nodes are read ahead before the map reads the first, and
  each window of leaves before the walk reaches its first leaf. Under `min_bytes`, or with no read, the walk is as
  before. A tree the map refuses gives the walk's own error.
- `test_backup_warm_gate` (the fake remote file system, 64 KiB cache blocks): the threshold and window, and the leaves'
  extents read side by side (16 extents, 13 at once). The walk then reads them from DuckDB's cache: 1 read against 23
  with nothing read ahead. The one read is an extent `PrefetchExtent` does not find, by its contract never `expected`.
  The test also found the first build reading an extent through its first listed page only, which may not be live.

**Step 2 (2026-12-07): a page's values together.** A value was still three rounds and a page's values were read one
after another.
- `ReadValuesLeavesAhead` (backup_lob, DuckDB-free): the values a page's rows store off row are mapped side by side
  (`RunSideBySide`, in at most 16 runs, each reading through the store's own `ReadLive`, which several threads may use). Then the
  leaves of those of `min_bytes` or more are read ahead together, one window in the rows' order. A value past the window
  has its own read ahead as its walk reads it (step 1); a value whose map fails is left to its walk.
- The scan (`ReadPageValuesAhead`): when a task takes a page, every live slot's row is read once more for its projected
  pointers (`RecordStager::CollectOffRow`), copied, before the rows are staged. Only where the leaves are read ahead and
  the scan reads a MAX type's values (`ScanGlobalState::max_values`; the reviews of the branch and of #744 below), and
  only values whose pointer says their length (not behind a 16-byte root pointer). A row the read refuses ends the
  collection: the staging reads it again and says what is wrong.
- Measured (main against this, 5 runs on MinIO, 3 on R2, open + scan; the same rows and GETs):

| | 20 ms | 100 ms | R2 | in flight |
|---|---|---|---|---|
| 14 values of 8-32 MB, MS_XPRESS | 5.0 → 2.2 s | 19.2 → 6.0 s | 38.5 → 31.3 s | 2 → 15 |
| 14 values of 8-32 MB, plain | 4.1 → 1.5 s | 16.8 → 4.0 s | 36.5 → 29.8 s | 1 → 16 |
| 10,000 values of 24 KB, MS_XPRESS | 1.46 → 1.51 s | 3.72 → 3.63 s | 37.5 → 35.6 s | 15 |

  Step 1 alone gave 10.8 and 9.6 s at 100 ms. Over R2 from here the link's bandwidth bounds the read either way.
- A fresh review (no bug found), fixed:
  - A job a pointer: a page of hundreds of small values scheduled hundreds of tasks to map none. The candidates are now
    chosen on the calling thread (a root pointer, or a pointer saying `min_bytes` or more), mapped in at most 16 runs.
  - A page's rows were read twice where no value off row was projected (`SELECT id` over a table with a (max) column):
    not now (`RecordStager::HasVarColumns`).
  - The maps' pages, read on ASYNC threads, filled the threads' own windows (`SourceAccess`'s 4 × 256 KiB a thread): now
    read for the file layer's cache only (`DirectReads`, as `PrefetchExtent`'s).
  - The maps asked for no interrupt: a page of values of gigabytes mapped on for tens of seconds after Ctrl-C. Now each
    page they read asks.
  - The test's value under `min_bytes` was a level-0 root, which a map reads nothing of: now a level-1 one, its node
    checked unread.
- `test_backup_lob`:
  - two values are each mapped (a level's nodes read ahead), then their leaves read together in order;
  - one window;
  - a value under `min_bytes` (its length known from its pointer) is not mapped, its node not read;
  - one value of `min_bytes` or more, or none: nothing at all;
  - a value whose map fails is left to its walk, nothing thrown.

**A compressed columnstore: where its time goes** (2026-12-07, measured, nothing kept). One column of the 8.4 MB
segments under MS_XPRESS at 100 ms is 9-10 rounds of 2-3 GETs, in main and in step 2 alike, against 4 for the plain
file.
- The leaves are not the cost. A segment's 132 extents are read ahead in one round (about 230 ms); for half of the
  segments they are already cached.
- The rounds are the search's. Locating the root and internal pages of a tree in a new part of the file took 4-6 probes
  one after another; one run of a single extent took 916 ms.
  - Traced for one extent: an interpolated probe fell 100 extents short, a bisection, an interpolated probe 13 short, a
    bisection, then 2 short.
  - The interpolation takes the groups between two samples as stored alike, and other tables' groups there compress
    otherwise.
  - The bisection after a probe that left more than half of the interval spends a round to learn little.
  - Two threads (a walk and a read ahead) also searched one extent at once.
- Tried, measured, not kept (patches in the session's scratchpad):
  - Probes aimed by the GAM's count of allocated extents, not their numbers (`AllocationMap::AllocatedBetween`, a
    ranker on a full's pass 1): no change, as there were no free extents between the samples.
  - The next probe aimed by the bytes an extent took between the bound below and the group a probe found short of the
    extent, not a bisection: the cold searches traced fell from 829 steps to 139.
  - A secant through the last two groups found, on either side.

  Open + scan at 100 ms, 5 runs interleaved (main / local step / secant):

  | | main | local step | secant |
  |---|---|---|---|
  | CCI of 10M rows | 3.33 s | 3.33 s | 2.93 s |
  | 8.4 MB segments | 3.85 s | 3.65 s | 3.60 s |
  | t1m, MS_XPRESS | 1.35 s | 1.34 s | 1.54 s |
  | t1m, ZSTD | 1.58 s | 1.57 s | 1.56 s |

  The synthetic search tests: a cold lookup where two halves are stored otherwise in at most 13 / 10 reads (150 / 135
  in all), geometric extent numbers in 15 / 17. Gains of up to 12 % here and a 14 % loss there, in the core every
  compressed read goes through: not kept.
- So a compressed columnstore at a cloud's latency is bound by its search's rounds. Fewer of them needs the search to
  know more before it probes (a block map kept across statements, *Later*), not a better aim.

**Task 10's item 2, the open's small reads sized by the reader: deferred** (owner, 2026-12-07, after this analysis).
- DuckDB sizes a cached read by the handle (`FileOpenFlags`'s `RequestSizing`), so the open's small reads would need a
  second handle a file. A remote file's second handle is another HEAD, a round more at every open.
- Exact reads also lose the 2 MiB block's neighbours that the open's next reads find in the cache today:
  - task 6 measured `external_file_cache_request_sizing = 'EXACT'` making an open twice as slow at 20 and 100 ms;
  - on R2 from here it took 4-6 s off a plain or stored open, but a compressed `t1m` scan read 2.25 -> 3.15 s.
- It pays where bandwidth bounds the link and costs where latency does. DuckDB keeps an estimate of both
  (`CachingFileHandle::TryGetNetworkThroughput`), which an adaptive version would need, ready at the open. Not built.

## Task 10, item 4 (2026-12-07): a ranked open of a file of terabytes

Task 9 measured a ranked pass's GAMs read one after another at the open: a group an interval, each found where the
extents of the intervals before it put it. A plain backup of one family, a stored encrypted container (D3), and a
differential's first pass are ranked this way. At 100 ms each way that is about a quarter of a second an interval: about
a minute for 1 TB.

**Built** (the owner's go-ahead, 2026-12-07): a warm-up ahead of the unchanged chain (`RankedPassBuilder::
StartGamWarmUp`, `WarmGams`).
- A full's file of four GAM intervals or more (`LOCATED_INTERVALS`, 16 GB) within its recorded Size has its later
  intervals' GAM groups read side by side before the chain reaches them.
- What the warm-up reads is kept by the file layer's cache, where the chain, as it was, reads it again: a group warmed
  is a read with no round. Nothing is held in memory but where the groups read lie, and nothing in the map changes. A
  group warmed wrongly or not at all costs the chain its read in turn, as before, and the warm-up's own reads.
- In waves (the owner's point: every read tells where a group lies, and narrows every other search, not only its
  own). Each wave reads, as one `RunSideBySide` of a job a group, the groups `GamProbes` places for every GAM not read
  yet, from every group the waves before it read, whichever GAM's they were.
- Placing (`GamProbes`). A full always copies the extents that hold allocation pages, an interval's first and each PFS
  page's (`AllocationExtents`). Between the nearest groups read below and above a GAM, it lies in a range their
  extents bound:
  - its top is where a stretch packed from the group below puts it: a dense file, or what lies after a hole;
  - its bottom is where a stretch packed up to the group above puts it (what lies before a hole), or, with no group
    above, an empty one up to the file's end (a file grown ahead of its rows);
  - between them, where the share of the extents copied between the two groups puts it: free extents at random;
  - the first wave reads the top only, which in a packed file is the GAM; the next ones the bottom too, where a group
    above or the file's end has been read, and the point between, where a group above has.
- At most `LOCATE_WAVES` (3) waves, one fewer for up to `FEW_INTERVALS` (9) GAMs, where the chain's reads in turn are
  few; at most three reads a GAM a wave (`WARM_READS_PER_GAM`, 7 in all).
- In windows (the third review: at 16 TB the reads ahead were 8-40 GB of cache before the chain read any, and the
  blocks fetched first, the ones the chain reads first, would be evicted). A window holds the GAMs whose reads, seven
  cache blocks each at most, fit 1/16 of DuckDB's memory limit (`warm_memory` -> `PageIndexOptions::warm_bytes`; 73
  GAMs of 1 GB). The first is warmed before the chain; each next one when the chain reaches it, from where the chain's
  rank puts its first GAM, which its first wave reads beside the others. A window of fewer GAMs than would save the
  chain a round (nine, or the file's) warms nothing.
- A warm-up raises nothing (`WarmUnits`'s way). A format error is the chain's to meet; any other is handed to the DuckDB
  layer (`ReportWarmUpErrors`), skips the wave's reads not begun, and ends the file's warm-up. The jobs read for the
  file layer's cache, not their threads' windows (`DirectReads`).
- Not for a differential: its DCM marks what it carries, and it leaves out intervals that did not change.
- Not where reads side by side do not pay (`WarmUpsPay`): a serial scope, DuckDB's threads 1, reads nothing keeps.
- Modelled on the third review's replica of the C++ (a round a 2 MiB block not yet fetched, the jobs over 16 threads and
  the caller; one window), 250 intervals, the chain's 249 rounds and about 500 MB (the fourth review modelled windows
  of 9, 18 and 73 GAMs over 100 intervals: below the chain's 99 rounds in every layout, the worst 85):

  | layout | rounds | bytes |
  |---|---|---|
  | packed | 15 | 0.5 GB |
  | three holes / twenty holes | 33 / 41 | 1.0 / 1.1 GB |
  | grown ahead of its rows (10% used) | 16 | 0.5 GB |
  | 2% / 30% of the extents free at random | 67 / 87 | 2.2 / 2.6 GB |
  | each interval half used | 78 | 2.6 GB |
  | four files, 10% used each | 143 of 996 | 4.7 of 2.0 GB |

  A file of 5-9 intervals heavily fragmented (twenty holes in 20 GB, 30% free at random) takes up to two rounds more
  than its chain, and at four threads a large one 30% free at random 270 of 249: the warm-up's reads miss and the chain
  reads every GAM as before. Up to about 0.5% free at random, and every layout of whole tables (packed, holes, grown
  ahead), it saves most of the chain's rounds.
- Six builds were dropped before this one:
  - Locating by the pass's search (`PassSearch` over a `FilePassMedium`): its guess missed by a group and its bisection
    spent about 14 reads an interval, 5 intervals opening 2.17 -> 4.52 s at 100 ms.
  - Locating, then checking the chain over what was found, with one fallback for the whole file. A fresh review found
    its search failing on most common layouts in a model (a pre-grown 1 TB file, a half-full one, random density), each
    failure throwing every read away, and its test never taking the located path.
  - Keeping the located groups for the chain to take where its rank says. It was correct, but it held 64 KB an interval
    outside DuckDB's accounting (256 MB at 16 TB), and its phase cost more rounds than the chain on files of few
    intervals (the second review).
  - A dense file's single probe of one group missed its GAM by a group across a 2 MiB cache block's edge, and 5
    intervals opened slower (2.12 -> 2.33 s at 100 ms).
  - A search of up to eight reads a GAM, each on its own, with a window of eight groups for a file of up to nine
    intervals (2.11 -> 1.49 s for 5 intervals, 4.76 -> 1.94 s for 16). The third review modelled it: its searches
    converged only on packed or empty stretches, and a file with free extents scattered, or holes in every interval,
    took more rounds than the chain and five to eight times its bytes; a window missed after any hole.
  - Waves of the range's two ends only, with no window. The fourth review's replica: with free extents at random both
    ends lie the free share of the distance away, and 30% free at random took 313 rounds of 249; nothing capped its
    reads against memory.
- The fourth review also found a later window's first wave reading a range's bottom and the point between beside its
  top (from the points the windows before it left), up to 29% past the window's share: every window's first wave reads
  the top only. The fuzz harness of the page index never reaches the warm-up (at most 32 groups; a full file of four
  intervals is at least 190); its reads parse nothing the chain does not parse again.

**Measured** (MinIO behind the delay proxy, the open, 3 runs; the same pages and rows):

| | 20 ms | 100 ms | GETs |
|---|---|---|---|
| plain, 16 intervals, sparse (a 64 GB file nearly empty; 80 MB backup) | 1.23 → 0.69 s | 4.76 → 1.81 s | 30 → 38 |
| plain, 5 intervals, dense (an 18 GB file, 16 GB of rows; 17 GB backup) | 0.66 → 0.57 s | 2.12 → 1.70 s | 27 |
| plain, 1 interval (`eb_plain`) | as before | as before | 24 |

The dense file takes two waves: each GAM lies a group below where its number puts it, a free extent before it, and
across a 2 MiB cache block's edge. At 1 TB (about 250 intervals) the GAMs are a few windows of three waves each on
DuckDB's ASYNC pool where they were 250 reads in turn. Not measured at that size: a plain backup of a 256 GB database
did not fit the lab's disk.

**Tests** (`test_backup_page_index`; the side-by-side runner counted under an RAII guard):
- eleven nearly empty intervals: the header scan's map, each later GAM group read ahead of the chain, in at most three
  waves of at most seven reads a GAM in all;
- five packed intervals: the same map, the four later GAMs read by one wave of four reads;
- five intervals packed but for two holes: the same map, each later GAM read by the second wave;
- eleven intervals packed but for one extent in 50 free at random: the same map, most later GAMs read ahead within
  three waves;
- twenty-one intervals, a window of ten GAMs: the same map, each later GAM read ahead, the first window's waves before
  the chain reads its tenth GAM and the second's after it, no wave past three reads a GAM of its window; a window of
  eight: nothing read ahead;
- three intervals: the same map, nothing read ahead;
- eleven intervals with the fourth's GAM not a GAM page: refused by the chain, nothing thrown;
- eleven intervals with an allocated extent not copied, every later GAM a group short of its rank: refused as the chain
  refuses it;
- eleven intervals with an I/O error on the first probe: the wave's other reads skipped, no wave after it, nothing
  thrown, the same map.

## Task 10, item 5 (2026-12-07): the plan read ahead further

Measured first (main, the lab's MinIO behind 100 ms each way, 16 threads, a trace of the scan's GETs):
- A plain t10m scan keeps ~59 GETs in flight, its 297 blocks in ~6 rounds: bound by the lab link's bandwidth, nothing
  to gain from rounds.
- An MS_XPRESS t10m scan reads its 69 blocks in 14 rounds, 5-9 GETs a round, 3.4 s (0.75 s with no delay). DuckDB's
  read ahead charges a job 16 MB at least (`ScanReadAhead::MINIMUM_JOB_IO_CHARGE`), so its 57 jobs hold about 26 MB of
  compressed units -- about 13 cache blocks -- and each job finds its first block by a probe, then reads it: two
  rounds a job. The ASYNC pool (64 threads) is not the bound.
- An MS_XPRESS t1m scan reads its 7 blocks in 3 rounds: the table's start, its IAM pages and its first units'
  searches, one after another.

Three ways, the owner's order (2026-12-07): **A**, task 6's sweep asked by the scan; then **B**, the plan's units
warmed in waves ahead of the jobs, as item 4 warms the GAMs (any table, the start of a small one); not C, larger units
for a compressed pass (coarser decode for small tables, more rounds in a job).

**A, built.** The scan asks task 6's automatic sweep with its table's extents (`SweepForScan`):
- When: once `SweepAfter` units are taken -- an eighth of the units the catalog's count puts in the table, one at
  least and eight at most -- and a task comes back for its second (`ClaimUnitAhead`), in the background, a task of the
  scan's own ASYNC executor (`ScheduleSweepForScan`, `ScanGlobalState::sweep_executor`), while the tasks decode: no
  task waits for it. A scan that ends (a LIMIT met, an error, a result closed) stops it at its next wave as its state
  goes (`read_ahead_stop`, `SweepStopScope`: the pass left unswept, not given up) and drains it -- a sweep not started
  does not run -- the drain waiting for the wave in flight (up to 16 ranges of 8 MiB). Asked first on the task itself,
  which a `LIMIT 100000` of a 3 GB pass then held to the pass's end; then on the read ahead's executor, whose jobs'
  drains run its queued tasks inline, on a scan's thread or at an early teardown before the stop is set (the reviews
  of the branch). Measured at 100 ms (the machine loaded): t10m 3.66 -> 2.06 s as before; a `LIMIT 100000` 1.67 ->
  1.47 s, a `LIMIT 10` 0.22 s either way. A query done with its first chunks (a LIMIT, an EXISTS) ends with each task holding its
  first unit, and none comes back: it reads as before. Built first at the scan's init, before its first unit (a LIMIT 10
  waited for the whole pass, and the sweep's reads overlapped no decoding: 10-17% slower behind no delay), then at the
  eighth unit taken (16 tasks take eight in their first wave: a LIMIT swept all the same) -- the two reviews.
- Its extents: its partitions' units' IAM chains, read side by side (`TableExtents`; the in-row unit's list kept for the
  scan, `ListUnitPages`, an off-row unit's count, `UnitPageCache::PageCount`), each extent once; the LOB units' only
  where the scan reads a large value (a MAX type, text, ntext, image), the row-overflow units' where it reads a
  variable-length one (`RecordStager::HasVarColumns`): a `count(*)` of a table whose LOB pages are most of the pass, or a
  `SELECT id, title` beside its `nvarchar(max)`, would have swept the pass for its in-row pages (the reviews). The
  `_mssql_lob` column maps trees, their leaves not read: none counted.
- Where: the scan reads ahead (`ReadAheadPays`: a remote file whose reads are kept, a container read by the search,
  side by side), the searched passes a sweep may read fit a quarter of `memory_limit` by their compressed bytes (the
  container's, `PassMedium::End - Begin`, summed over them: a stripe's families are swept together; a larger set the
  file cache would let go before the scan read it again, every byte read twice). Not a columnstore's scan (its blobs
  read side by side, 088 7b, its projected columns' only), a restored model's (its lists built anew each time over the
  recovered store) nor a differential's (its extents lie in its own passes and its full's, which the count would set
  against the full's groups -- the review).
- Its share, counted two ways (`PageIndex::SweepWanted`): the cache blocks the samples place the extents in (task 6), or
  -- for a pass that carries every allocated extent, a full's pass 1 of one family (`IndexedPass::carries_all`) -- the
  extents themselves against its groups. The placement interpolates by extent number and missed where the file holds
  unallocated extents: t10m's extents, 89% of the pass's groups, were placed in 48% of its cache blocks. Not a
  differential's pass (what it carries is its DCM's) nor a stripe's family (a share).
- Asking fails nothing but an interrupt (one that came back through a read's ErrorData too): a chain that cannot be read
  is left out, the scan meeting it in its own words.

**Measured** -- the first build, swept at the scan's init (the lab's MinIO, 16 threads, medians; the same rows, by count
and a digest of every row's hash):

| t10m | 0 ms | 5 ms | 20 ms | 100 ms |
|---|---|---|---|---|
| MS_XPRESS | 0.84 -> 0.92 s | 0.96 -> 0.98 s | 1.24 -> 1.04 s | 3.44 -> 1.58 s |
| ZSTD | 0.95 -> 1.11 s | 1.13 -> 1.12 s | 1.39 -> 1.23 s | 3.83 -> 2.03 s |
| TDE, MS_XPRESS | | 0.94 -> 1.00 s | | 3.57 -> 2.00 s |
| encrypted, MS_XPRESS | | | | 3.61 -> 2.17 s |

- 9% more bytes (150 against 138 MB: the pass's other data), 75 GETs against 69, 64 of them at once.
- Behind no delay at all the sweep reads the file before the scan decodes it, where the probes overlapped the two:
  10-17% slower. Behind 5 ms, a nearby region's object storage, within 6%.
- t1m (7 blocks of the 140 MB pass), plain, encrypted stored: no sweep, as before (three runs each; a first run's
  outliers at 100 ms were the lab's noise).

**Measured** -- as built, asked at a task's second unit (three runs interleaved, medians; the machine loaded, a load
average of 20-27, so the absolute times above and here differ; every result equal):

| t10m | 0 ms | 5 ms | 20 ms | 100 ms |
|---|---|---|---|---|
| MS_XPRESS | 1.00 -> 0.93 s | 1.09 -> 0.99 s | 1.49 -> 1.22 s | 3.55 -> 2.02 s |
| ZSTD | 1.21 -> 1.13 s | 1.19 -> 1.16 s | 1.46 -> 1.39 s | 3.80 -> 2.29 s |
| TDE, MS_XPRESS | | | | 3.70 -> 2.18 s |
| encrypted, MS_XPRESS | | | | 3.57 -> 2.05 s |

- No delay slower now: the sweep's ranges are read while the units read ahead decode.
- At 100 ms slower than the first build (1.58 s): the first units are found by their probes, about 60 units read ahead
  before the sweep starts.
- A `LIMIT 10` and an `EXISTS` of t10m at 100 ms: 1.64 / 1.63 s on main, 1.60 / 1.68 s, the same 17-18 GETs, 34-36 MB.

**Tests.**
- `test_backup_sweep`: `SweepWanted` wants a pass that carries every allocated extent where the extents are half its
  groups, placed in few regions as they are; one short of half not, nor a pass that carries a share. Through DuckDB, a
  full's searched pass 1 of one family carries every allocated extent, a stripe's families do not, a differential's
  full's does.
- `test_backup_warm_gate`: through the fake remote file system, a scan asks the automatic sweep once with its table's
  extents (a declining sweeper; at a task's first unit, `SetScanSweepAtFirstUnit`, the samples' tables being a unit or
  two -- without it the sample's scans ask nothing): `count(*)` its in-row extents only (1), `SELECT *` its json off row
  too (90); not under `max_threads := 1`. The extension's own sweeper (asks naming extents only): the pass of a backup
  opened under `max_threads 1` and kept, unswept, is swept by the scan's ask in the background, the rows the local
  file's (under `SetScanSweepAtFirstUnit` the scan's state runs its queued sweep to its end before it stops it, so
  the check does not depend on the scan's pace). `test_backup_sweep`: a sweep asked under a stop already set sweeps
  nothing, the pass neither swept nor given up, and asked again sweeps it. The LIMIT's behaviour is the lab's measurement above (no committed sample has a table of more units than
  tasks).
- The review of the branch also narrowed step 2 (a page's values off row read ahead together) to a scan that reads a
  large value (`sweep_lob`: a MAX type, text, ntext, image): a row-overflow value is at most 8,000 bytes, never past
  the threshold, and its pages' rows were read twice for nothing. And `test_backup_warm_gate` now reads values past the
  threshold remotely (over 16 KiB cache blocks, the samples' 70-80 KB values: heaps and clustered columnstores of
  `columnstore_more`), every row the local file's -- through `LeavesReadAhead` and `ReadValuesLeavesAhead`, traced.

**The review of #744** (at f8e8d8e6; the fixes 2026-12-08):
1. A page's maps held every value's whole leaf list, unreserved, though the window takes `window_pages` leaves: a
   crafted page of about 500 root pointers to one tree of a million one-byte leaves, about 500 × 8 MB; a real page of
   values of 1 GB about 1 MB a value. A value's map now stops at the leaves the window can still take (`MapLeaves`'
   `max_leaves`, its length then the one its root claims), a run once its own values' fill a window (the window takes
   them in the rows' order), and a value left out is let go at once: the maps hold 16 windows' leaves at most (2 MiB
   at a 128 MiB window). Not reserved: bounded by the window, itself a share of a sixteenth of `memory_limit`.
2. An interrupt a map met was dropped with the job's other errors: `ReadPageValuesAhead` asks for it once the maps are
   done, and the scan's off-row fetch, once it has seen one, throws at every later fragment (a value's map in
   `LeavesReadAhead` drops it too, and the walk asked again only 256 fragments later).
3. A value behind a 16-byte root pointer was a candidate whatever its length, which only its root says: each such
   value's root was read once more, a round of tasks a page. Measured on a synthetic plain backup over MinIO
   (300,000 `text` values of 36-288 bytes; 32 `image` values of 8 MB), the scan, medians of 3:

| roots mapped → left out | none | 20 ms | 100 ms |
|---|---|---|---|
| small `text` | 1.09 → 0.43 s | 1.18 → 0.58 s | 1.93 → 1.52 s |
| `image` of 8 MB | | 2.49 → 3.54 s | 7.59 → 12.64 s |

   Roots mapped where the task's last page of them held a large one kept both (0.59 s, 2.48 s, 7.20 s), but text,
   ntext and image are of the past (owner, 2026-12-08): root pointers are left out, a large one read ahead by its own
   walk (step 1), and a page's rows read twice only where a MAX type is projected (`ScanGlobalState::max_values`). A
   MAX value lies behind a root pointer only under `large value types out of row`; it too is then read ahead alone,
   its page's rows read twice for nothing (measured on the text table with the gate on its columns, against off:
   0.56 / 0.37 s against 0.54 / 0.37 s at 20 ms / none).
   A large root-pointer value is still mapped twice (`PrepareRow` for its length, `LeavesReadAhead`), its internal
   pages read once.
4. A leaf was matched by its page alone: an internal node on the page of the leaf after it (a text-mix page holds
   both) moved the cursor a leaf early, that window read at the node's read. The cursor met the walk again at the next
   leaf on another page (not the rest read a page at a time, as the review had it); a leaf is now matched by its place
   among the walk's reads (`LeafPages::at`: the walk reads a page a node, in the map's order).
5. A scan that ends early waits for its sweep's wave in flight (16 × 8 MiB at most): as documented above, kept.
6. The leaves' runs and a page's maps follow the call's `max_threads` (`LeavesAheadFor`, `LobLeavesAhead::runs`), as
   the columnstore's blob runner does; step 2's
   text above names its gate; `fuzz_backup_lob` drives `MapLeaves` (its children's reads, capped), `LeavesReadAhead`
   (each window a run of the leaves, in order, the walk's bytes and nodes unchanged) and `ReadValuesLeavesAhead`.
- Tests (`test_backup_lob`, each failing on the code before): a value's map stops at the window's leaves; 32 values in
  16 runs, each run's second not mapped; root pointers not mapped beside values mapped; a leaf on its parent's page
  read ahead as the walk reaches it. `fuzz_backup_lob` run 3 minutes (libFuzzer, no sanitizer: 3.3M runs), the corpora
  replayed. The 14 values of 8-32 MB behind 100 ms: 3.2-3.5 s, as before.

**B, investigated and deferred** (owner, 2026-12-07). Two prototypes, measured on t10m over MS_XPRESS behind 100 ms
each way with A turned off (single runs, then three):
- Each unit read ahead also locating the first extent of the unit 64 past it (a probe ahead, an `AsyncTask` among the
  job's reads, so DuckDB's job charge covers it): 2.97 -> 3.36 s. A job settles only when its probe ahead is done.
- A compressed pass's units scaled by its ratio (its groups' 64 KB against its blocks' bytes, at most 8x, a task's share
  at most), so the read ahead's 57 jobs hold more of the pass: 3.68 / 3.78 / 2.86 -> 3.57 / 3.33 / 3.38 s; with A,
  1.86 s -> 1.87-2.06 s. Neither the searches' rounds nor the bytes in flight bound the ~7 cache blocks a round.
- Left: a profile of a unit's job (its search's probes, its windows, its blocks, each timed) to find what it waits on;
  the start of a small table (t1m: 7 blocks in 3 rounds) with it. Task 10's item 8 (the piece size beyond the thread
  rule) is the second prototype: no gain.

## Task 10, item 6 (2026-12-07): one request at a time under the serial scope

Task 6's follow-up (above, *Found, not changed*): under `max_threads := 1` a read across several of DuckDB's cache
blocks was still several requests at once -- `CachingFileHandle::Read` fetches the blocks a read misses side by side,
and with the cache off `ReadUncached` splits a read into `ReadRangeTask`s by the same block size. The open's 2 MiB head
over 256 KiB blocks was 6 at once; `PrimeTail`'s windows and a search window across a block boundary alike.

**Built.** `ByteSource::Read` decides (`SerialPiece`), `ByteSource::Fetch` splits:
- Where: under the serial scope (`SerialSideBySide`, on the calling thread) or DuckDB's threads 1, as #733's places, for
  a file DuckDB's external file cache serves (`ShouldCacheFile`, DuckDB's own condition for both of its splits): a
  local file is read in one request, as before -- its block, `external_file_cache_local_max_block_size` (16 KiB), would
  have cut a 256 KiB window into 16 (the review).
- How: the cache's block (`GetCacheMaxBlockSize`, read at each fetch: the setting may change while an opened backup is
  kept). With the cache on, a range across several blocks is fetched a block at a time, at the blocks' boundaries;
  with it off, a range longer than a block in pieces of a block from its start, as DuckDB's `ReadUncached` would split
  it (a range within a block's length stays one request, wherever it lies). The pieces go into one contiguous copy from
  the buffer manager's allocator, as a range across blocks already was copied.
- Every read of a bound file goes through `ByteSource::Read` (`SourceAccess`'s windows, the searches' probes and
  windows, the open's head, `PrimeTail`); the fetch tasks on the ASYNC pool (side by side by design) and the sweep's own
  pieces (one block each under the scope already) do not ask.

**Tests.** `test_backup_warm_gate`: a compressed sample opened over 256 KiB cache blocks, the cache cleared, makes one
request at a time under `max_threads 1` with the cache on and with it off, and under DuckDB's threads 1; the controls,
by threads 4, 6 at once cached and 8 with the cache off. Without the change the serial opens make 6 at once.

**The review** (a fresh-context review of the change). Fixed: a local file split into its 16 KiB blocks; the test's
cache-off case ran with the cache on (its clearing turned it back on); DuckDB's threads 1 not covered, which #733's
places and DATAMODEL's text cover; with the cache off a range of a block's length across a boundary made two requests.

## Task 11 (2026-12-26): a compressed differential's open

- **The problem.** A compressed differential opened over its full was read whole (ATTACH of a chain at 20 ms each way
  8 s, 327 MB, where its full alone took 1 s). Its pass 1 was ranked from its DCM (085 DQ-41 revisited), and the ranks
  were right, but a group of a rank is read through the container's stream, which walks the chain to it: the last
  extent's check alone walked the file. A striped compressed one was read whole too: `StripedDcmBuilder` refused a pass
  whose positions are blocks a resync finds, and the pass was mapped by its headers.
- **Now** (`SearchedDcmBuilder`, by default; `strict_layout` ranks as before): its pass 1 is searched as a full's, and
  its DCM set says which extents it carries, as a plain striped one's did. The set must be exact, since what it lacks is
  read from the full:
  - **The count.** A block says no index, but every block of a pass is one group (E13) and the pass's length says how
    many there are, so the blocks behind the last named group, walked to the pass's end, give the pads and with them the
    groups carried. They must be as many as the set holds.
  - **Under load the set is put right, not refused.** Pass 1 copies its GAM and DCM pages at one moment and their
    extents at others. Measured on three differentials of a 2025 server under load: 2570 extents in the set and 2559 in
    the pass, 2854 and 2839, 2340 and 2341. The extents that may differ are known (those a later pass copies again,
    those whose GAM or DCM bit moved): each is in the set exactly when the search finds it. Where the count then finds
    more groups than the set, the extents marked and free are asked for too (a table dropped as the backup started).
  - 4 to 16 blocks sampled side by side, each in the set and followed by the set's next extent.
  - **Afterwards** a group read that names an extent the set lacks gives the search up, as one out of order does, and so
    does a live page of an extent the set holds and the search does not find, whichever way it is read (a page, a scan's
    extent): the pass, and with it every family's that shares the set, is mapped by its headers. A sweep and the tail's
    read, which give nothing up themselves, mark the set (`DcmSet::Refute`), and the next search asks it (review of
    #947). What was answered before that is not answered again: a set wrong in a way the count and the samples passed
    over could have sent an earlier read to the full, and what an open keeps of it (the catalog, the allocation maps)
    stays as it was read. None such was found (each extent compared with the headers' map: the committed compressed
    differentials, and those under load).
- A table's sweep counts only the extents the differential carries (`CarriedOf`).
- **Left.** A differential taken while the server still frees a dropped table's extents carries them with neither its
  GAM nor its DCM saying so (measured: 4829 extents); it is mapped by its headers, as before. A small differential
  gains nothing: its few cache blocks are read either way. Nor does one that a 2017 server took under load (one data
  pass: no later one says what changed, so the set is refused and the headers map it): four of 33 MB each read 74 -> 49, 39 -> 49, 40 -> 50 and 49 -> 55 MB at the
  ATTACH, their rows equal to main's and to `strict_layout`'s. The chain's walk by version is not touched.

**Measured** (the speed bench's chain, #946: a 0.5 GB full of nine tables of a million rows, a 286 MB differential, both
MS_XPRESS; an S3 server on the same machine behind a delay; main and this in turn, one run each, seconds; MB on one
thread). ATTACH of the chain opens three log backups too:

| | 20 ms each way | 100 ms each way | MB |
|---|---|---|---|
| ATTACH of the chain | 7.98 -> 1.72 | 33.5 -> 6.7 | 327 -> 80 |
| a heap, full and differential | 7.27 -> 1.20 | 30.6 -> 4.5 | 299 -> 100 |
| a columnstore, full and differential | 8.85 -> 2.97 | 36.9 -> 11.0 | 420 -> 194 |

Those were before the set was put right under load; with it, on a busier machine, medians of three: 2.25 / 1.53 / 4.03 s
and 7.0 / 4.8 / 11.9 s. Local: 305 -> 50 MB read at the ATTACH, 0.08 -> 0.07 s. **The cost**: the open no longer leaves the
differential in the file cache, so the first read of a version after an ATTACH pays for its own bytes (a table's last
version at 20 ms 0.11 -> 0.35 s, a clustered one's 0.88 -> 1.16 s). Rows equal to main's and to `strict_layout`'s on six
differentials of one server, four taken under load and two quiet, single and of three files.

## Testing and acceptance

- **Equality.**
  - Every committed fixture and every oracle-lane set reads equal rows under the default and under
    `strict_layout := true`: the scan, the catalog listings, `_mssql_lob`, the changes, the transactions.
  - `mssql_backup_info` equals RESTORE either way.
- **Bytes and requests** (DuckDB's HTTP log), on the 087 benchmark, over MinIO and R2:
  - a t1m scan reads ≤ 1.5× the table's own bytes plus the probes;
  - the open reads no more than the walk's;
  - the GETs in flight are > 1 wherever more than one target or run is pending;
  - `max_gap` is swept on R2, and the chosen value recorded (the probe window is no longer a parameter: D8);
  - an import of every table of the benchmark reads ≤ 1.1× the file;
  - a synthetic database of 10–20 thousand tables of mixed sizes (small ones in mixed extents), over R2:
    - open and listing time independent of a table's scan;
    - one table's scan;
    - an import of every table, targeted reads against the sweep: the sweep's threshold (*Many tables*) chosen here.
- **Time gates** against main, interleaved A/B, R2: t1m open + scan at least 3× faster for every container form; the
  open no slower than the walk's.
- **Strictness.** A synthetic container with a planted chain of fake headers in a stored block:
  - the default may read it, which is documented;
  - `strict_layout := true` never takes the planted blocks.
- **Fuzz.** The search's resync under the container harness, both layouts.

## Tasks

1. D2: the parameter, the ATTACH option and the setting; the cache key; docs (backups.md: what strict means and when
   an importer wants it).
2. D4 at the open: the catalog's probes batched. It lands with task 3 or before it: resync's serial open is slower
   than the walk's (0.8 -> 3 s on R2), and the gate wants it no slower.
3. D1: the default flipped; every test run under both layouts (a test matrix knob); the strictness fixture (a stored
   block with a planted chain of fake headers); the fuzz harness under both layouts.
4. D8 for a rowstore's scan and its values off row (the next PR):
   - the plan;
   - pieces of 32 blocks;
   - probes batched, one per piece under the default;
   - each block decoded once;
   - LOB trees by levels per chunk.

   Its gate, local and on R2: t1m / t10m, the forms, bytes, GETs in flight and time against today's; the piece size
   and `max_gap` swept.

   Part 1 (#702) ships without the plan object: units are cut from the IAM page list (pieces of 32 extents, sized by
   the threads), a piece's start is found by the search (an interpolated probe), its next extents by the chain's
   next block, each block decoded once by its task, and the checks above (samples kept, a group naming its extent).
   The plan itself -- runs, gaps read for their headers only, a piece's successors read ahead -- and values off row
   by levels are the next parts. Built since: values off row (part 3, 2026-12-02) and the successors read ahead (part
   2, 2026-12-04: DuckDB's `ScanReadAhead`, each unit's blocks located and read ahead of its decode).
5. D8 for the open and the log tail: the catalog by rounds; the tail's pieces decoded in parallel and parsed in order.
   Built (2026-12-02, below): the open's rounds (steps 1-3) and the samples bounded (step 4, item 6's first). Built
   since (2026-12-06, below): the tail read ahead in two waves. Left: its pieces decoded in parallel, measured not to
   pay yet.
6. *Many tables*:
   - the placed blocks kept as bounded, sparse checkpoints, found by binary search (built as task 5 step 4: the
     search's samples, thinned at a cap that is a share of DuckDB's memory);
   - mixed extents as blocks of the plan (D8: decoded once a piece, no cache);
   - the parallel sweep and its threshold;
   - the synthetic database of 10–20 thousand tables, and the import gate (≤ 1.1× the file).

   Built (2026-12-04, above): the sweep, its threshold (half a pass's cache blocks, owner), the synthetic databases,
   the gate met (0.96–1.0×).
7. D8 for a columnstore: spec 088 task 7b, on task 4's plan.
8. D3: arithmetic addressing, after #670 (encrypted containers on main). Built (2026-12-02, below).
9. Measurements: the tables above re-run against main (MinIO, R2), recorded in this spec. Done (2026-12-07, above):
   the gates met but the stored encrypted open's two, its time and its bytes (R2: 6.8 s and 41 MB against the walk's
   1.2 s and 5 MB; the whole read 8× faster). A columnstore and values off row measured too: a large blob is read a
   page at a time.
10. What is left, measured in task 9; a PR of its own. Status (2026-12-07): 1 built (step 1, step 2); 2 deferred
    (the owner: the reader sizing its requests may serve it better), 3 with it; 4 built; 5 A built, B deferred
    (above); 6 built; 7 dropped (the owner: the IAM pages it reads are the open's, held); 8 measured as far as synthetic
    data reaches (the piece size: B's second prototype, no gain; the search's probes: item 4's 16 intervals; no real
    database's blobs: spec 085 T4); 10 is spec 088's:
    1. **A blob's leaves read side by side**: a value off row and a columnstore's segment or dictionary. Built
       (*Task 10, step 1* above): `WalkLob`'s map with each node's children prefetched together (`LobSink::Children`),
       then its leaves read ahead into the file layer's cache a window at a time, within the scan's memory share;
       a page's values together (step 2). Planned as a new walk by levels, the leaves fetched as one batch within the
       chunk's reservation. Task 9: 14 values of 8-32 MB
       at 100 ms 20 s with 1-2 GETs in flight; one column of 8.4 MB segments 4.2 s with one GET a rowgroup.
    2. **The open's small reads sized by the reader** (DuckDB's `RequestSizing::BY_READER`) for a ranked pass -- a
       plain backup (a columnstore's too), a stored encrypted container: rank checks, GAMs, catalog pages, a
       64 KB group each through a 2 MiB block. Task 9's sweep: 4-6 s of a 7-8 s open on R2.
    3. **The stored encrypted open's two gates** (time and bytes against the walk's): what is left after 2 is the
       rank's rounds; decide after 2 is measured.
    4. **A ranked open of a file of terabytes**: the GAMs read in turn, one an interval (a plain backup, a stored
       encrypted container, a differential's first pass); read only up to the interval a read needs (D8's lazily).
    5. **The plan read ahead further** (task 4 part 2's *Left*): each job's own search, a round trip or two before its
       blocks are known; a partition's IAM chains; a small table's start.
    6. **Reads under the serial scope** that DuckDB still splits side by side: `SearchFor`'s 2 MiB head, `PrimeTail`'s
       windows (task 6's follow-up).
    7. **`ColumnstoreReadBound`'s jobs** (#719's code) let an error other than `FormatError` (I/O, an interrupt) out
       of a `RunSideBySide` job, against its contract that none escapes the run. DuckDB's executor waits for the other
       jobs and then rethrows it as a base `Exception` of its type, so an `IOException` or `InterruptException` is no
       longer one to its catchers. Catch every error in the job and rethrow it after the run, as `CheckRanks` and
       `ColumnstoreMetadata::Read` do.
    8. **Measure**: the piece size beyond the thread rule; the search's probes on a file of terabytes (16 intervals
       here); blobs of a real database (its trees' depth and sizes).
    9. Not planned, measured not to pay or out of DuckDB's model: the log tail decoded in parallel (B, above 200
       MB/s only), a persisted block map (*Later*). On request: `ReadInOrder` over a list of ranges, should spec 090's
       record listing filtered to a few tables (its step 1.5) measure gaps worth skipping.
    10. **Spec 088's own** (its task 7's *Left*): a segment's windows and ARCHIVE's frame index, a global dictionary
        decoded once a statement and shared, C of #705's review (a columnstore scan under `max_memory`), 7c's rowgroup
        elimination. They build on 1. Status (2026-12-08): all but 7c built (spec 088, task 7's follow-up); 7c next.

## Risks

- **Probes on a pass whose order breaks.** E13 and DQ-41: the pass falls back to its header scan. It is measured
  under load (the `load` / `fuzzy` fixtures) before the default flips.
- **More, smaller requests on a fast local disk.** Resync's probes cost little locally. The walk's single stream
  reads in 4 MB windows, so a local A/B is part of the gate.
- **The forgery (D1).** The owner's accepted risk of the default (review of #694, finding 2): a fake compressed
  block in one large value is enough, its pages pass the page-id and AU checks, the catalog's pages past the head
  included, and a forged sample is kept with the opened backup. Documented (backups.md, spec 085 § Security) and
  recorded by `test_backup_container`'s fixtures. An importer that cannot trust the source's row data sets
  `strict_layout` (the setting before its ATTACH, or the call's).

## Later

- A plain backup's open over object storage: 8 s on R2, its allocation and catalog pages read 2 MB at a time,
  3–4 in flight (task 9 measured why: task 10's 2 and 4).
- A persisted block map, so a second session skips the search: not in DuckDB's model today (the opened-file cache is
  per instance).

## References

- 085 DQ-41, D3a, D4a; E13 ([`E13-ordered-passes-search.md`](../085-backup-reader-core/research/experiments/E13-ordered-passes-search.md);
  its probe scripts stay in the local research folder, `design/001-mssql-backup-reader/experiments/E13`, git-ignored).
- 087's benchmark (`bench_encryption`, the job's `bench087b.py` / `bench_bs.py` / `bench_r2.py`); PR #688.
