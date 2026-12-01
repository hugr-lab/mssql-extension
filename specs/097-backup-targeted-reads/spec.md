# Spec 097: targeted, parallel reads of a backup's containers

Status: **PR 1 implemented**, 2026-11-30 (D1, D2, D4 at the open by priming, task 3; § PR 1 below). Draft since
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

- **D3 — arithmetic addressing for stored encrypted containers (`0x33`).** A pass's block *k* is at the pass's first
  block + *k* × (28 + its payload). Each address is checked where it is read: a header of the expected kind and
  lengths, its output one group. A stride that breaks (a seek index entry inside the pass, a short block) falls back
  to the search from there. No probes, no walk. Lands after spec 087 (#670): main reads no encrypted container yet.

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
  and stays. Not yet measured: the piece size beyond the thread rule, `max_gap`, the LOB trees' depth on real
  databases, the open's GAMs on a file of terabytes (task 4's and task 9's gates).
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
    - The physical place is arithmetic for a plain backup and for `0x33` (D3). For any other container it is found
      by a probe (the default) or by the chain (strict).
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
       file of terabytes, lazily up to the interval a read needs (open question, measured in task 9).
    3. The catalog in rounds: the boot page, then the IAMs of the tables needed, then their pages, then the next
       tables. Each round is pages, then blocks, then probes batched, then each block decoded once. Prime's head is
       the first round.
    4. Stages 1–4 stay cached as today.
  - **The log tail.** It is one contiguous range: in a container, the chain's tail, whose start the seek index names.
    - Tasks read and decode its pieces in parallel (under the default a probe places a piece's start) into a queue
      ordered by piece number.
    - One consumer parses them in order: records and transactions cross the pieces.
    - The queue is bounded by reservations (085 D17).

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
- **Arithmetic (D3).** `ContainerStream` learns a pass's stride from its first two blocks and its seek entries;
  `BlockOf(logical)` computes it, and the block's own header is checked when it is read.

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
  `make test-backup-strict-layout`, a CI step). The strictness fixture is in `test_backup_container`: fake headers
  planted D bytes into six stored blocks chain with the real stride; a probe from inside them takes the fourth
  fake, the chain walked reads the real data set. The fuzz harness already ran both layouts.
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
- **Measured** (R2, t1m, `bench_097.py`, one run each; the open's GETs from DuckDB's HTTP log; walk = strict):

  | form | open, walk | open, resync | GETs, walk / resync | scan, walk | scan, resync | MB, walk / resync |
  |---|---|---|---|---|---|---|
  | MS_XPRESS, BLOCKSIZE 4 KB | 1.18 s | 1.03 s | 2 / 2 | 35.8 s | 5.9 s | 150 / 26 |
  | encrypted, stored | 1.59 s | 2.45 s | 3 / 4 | 168 s | 20.0 s | 694 / 76 |

  The encrypted, stored form's open still costs one GET more than the walk's (its catalog past the primed head is
  found by one probe): D3's arithmetic addressing (task 8) removes it. Before priming: 9 / 11 GETs, 4.5 / 6.2 s.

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
   by levels are the next parts.
5. D8 for the open and the log tail: the catalog by rounds; the tail's pieces decoded in parallel and parsed in order.
6. *Many tables*:
   - the placed blocks kept as bounded, sparse checkpoints, found by binary search;
   - mixed extents as blocks of the plan (D8: decoded once a piece, no cache);
   - the parallel sweep and its threshold;
   - the synthetic database of 10–20 thousand tables, and the import gate (≤ 1.1× the file).
7. D8 for a columnstore: spec 088 task 7b, on task 4's plan.
8. D3: arithmetic addressing, after #670 (encrypted containers on main).
9. Measurements: the tables above re-run against main (MinIO, R2), recorded in this spec.

## Risks

- **Probes on a pass whose order breaks.** E13 and DQ-41: the pass falls back to its header scan. It is measured
  under load (the `load` / `fuzzy` fixtures) before the default flips.
- **More, smaller requests on a fast local disk.** Resync's probes cost little locally. The walk's single stream
  reads in 4 MB windows, so a local A/B is part of the gate.
- **The forgery (D1).** It is documented. An importer that cannot trust the source's row data passes
  `strict_layout := true`.

## Later

- A plain backup's open over object storage: 8 s on R2, its allocation and catalog pages read 2 MB at a time,
  3–4 in flight.
- A persisted block map, so a second session skips the search: not in DuckDB's model today (the opened-file cache is
  per instance).

## References

- 085 DQ-41, D3a, D4a; E13 ([`E13-ordered-passes-search.md`](../085-backup-reader-core/research/experiments/E13-ordered-passes-search.md);
  its probe scripts stay in the local research folder, `design/001-mssql-backup-reader/experiments/E13`, git-ignored).
- 087's benchmark (`bench_encryption`, the job's `bench087b.py` / `bench_bs.py` / `bench_r2.py`); PR #688.
