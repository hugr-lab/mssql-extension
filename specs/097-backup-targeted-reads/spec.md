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
  - The window size is measured as part of the gate.

  The probes of the search are independent between extents and passes, and between the catalog's pages at the open.
  They are issued in batches through `ByteSource::FetchNow` (085 D3a's coalescing; a bounded number in flight). A
  bisection's steps stay sequential within one target; targets run together.

- **D5 — a table's blocks fetched in parallel, and nothing else.** A table's extents come in runs (its IAM / GAM say
  which, with no data read). Inside a pass a run of extents is a run of adjacent blocks, so a run is placed by two
  probes, its first block and its last.
  - Its bytes are one range, `[first block, end of last)`, whose headers arrive with it.
  - That range is read in 2–8 MB pieces, several in flight.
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
  arithmetic addressing (task 6) removes it. Before priming: 9 / 11 GETs, 4.5 / 6.2 s.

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
  mismatch is the backup's error, a FormatError naming the file and the page, no fallback
  (`PageIndexOptions::verify_checksums`, `PageIndex::VerifyChecksum`, `test_backup_container`). The default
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

## Testing and acceptance

- **Equality.**
  - Every committed fixture and every oracle-lane set reads equal rows under the default and under
    `strict_layout := true`: the scan, the catalog listings, `_mssql_lob`, the changes, the transactions.
  - `mssql_backup_info` equals RESTORE either way.
- **Bytes and requests** (DuckDB's HTTP log), on the 087 benchmark, over MinIO and R2:
  - a t1m scan reads ≤ 1.5× the table's own bytes plus the probes;
  - the open reads no more than the walk's;
  - the GETs in flight are > 1 wherever more than one target or run is pending;
  - the probe window (64 / 128 / 256 KB) and `max_gap` are swept on R2, and the chosen values recorded;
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
4. D4 in the scan, and D5: batched probes and coalesced parallel fetch of placed runs.
5. *Many tables*:
   - the placed blocks kept as bounded, sparse checkpoints, found by binary search;
   - the decoded-block cache for mixed extents;
   - the parallel sweep and its threshold;
   - the synthetic database of 10–20 thousand tables, and the import gate (≤ 1.1× the file).
6. D3: arithmetic addressing, after #670 (encrypted containers on main).
7. Measurements: the tables above re-run against main (MinIO, R2), recorded in this spec.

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
  3–4 in flight.
- A persisted block map, so a second session skips the search: not in DuckDB's model today (the opened-file cache is
  per instance).

## References

- 085 DQ-41, D3a, D4a; E13 ([`E13-ordered-passes-search.md`](../085-backup-reader-core/research/experiments/E13-ordered-passes-search.md);
  its probe scripts stay in the local research folder, `design/001-mssql-backup-reader/experiments/E13`, git-ignored).
- 087's benchmark (`bench_encryption`, the job's `bench087b.py` / `bench_bs.py` / `bench_r2.py`); PR #688.
