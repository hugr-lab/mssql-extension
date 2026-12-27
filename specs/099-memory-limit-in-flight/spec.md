# Spec 099: the TDS paths inside DuckDB's `memory_limit`

Status: **read path built**, 2026-12-10: #772 (tasks 1-4, the PR's own description below); **write path built**,
2026-12-13: #777 (task 5's BCP part, D7). For issue #536: the owner put it in the next release on 2026-12-10, and
answered DQ-1 to DQ-3 the same day (below). **Amended 2026-12-14:** DuckDB's `operator_memory_limit` sizes what the
extension holds per statement (D9-D12, tasks 8-10; DQ-4 to DQ-6 answered the same day); **built** the same day
(tasks 8-10, one PR on the v2.0.1 pin). Markers as in 085.

## Problem

DuckDB's `memory_limit` is the one memory setting a user has, and the extension promises to stay inside it. The
backup reader (spec 085 D17) and accumulation already do:
- every `ColumnDataCollection` in `src/` takes `context`, so a materialised scan in a transaction or the staged DML
  spills;
- the backup reader reserves what it holds (`ReservedBytes`).

The TDS paths do not. What is in flight between the socket and a DataChunk, and between a DataChunk and the
socket, lives in `std::vector` / `std::string` buffers DuckDB never sees. The limit then decides nothing:
- a scan runs past it and the process grows;
- or DuckDB refuses the one allocation it does see -- the chunk's string heap, asked for at its worst-case bound,
  rounded up to a power of two -- while far more sits outside it.

Measured 2026-12-10 on main (ad28d5ec; the build of #767, whose changes are the backup reader's), SQL Server 2022
on this Mac, the DuckDB CLI, `threads = 1`. Each value is distinct, so no constant path. Peak RSS by
`/usr/bin/time -l`; the CLI alone is 34 MB.

| what | no limit | `memory_limit` | at the limit |
|---|---|---|---|
| streaming scan, `varchar(max)` (code page 1252), 21,000 × 19 KB = 380 MB | 122 MB | 100 MB / 70 MB | 122 MB / 122 MB: past it, not refused |
| the same | | 50 MB | refused: *failed to allocate 64.0 MiB* (48 KB of 47.6 MB in use) |
| streaming scan, `nvarchar(max)`, 21,000 × 19 KB = 380 MB | 185 MB | 70 MB | 185 MB |
| the same `varchar(max)` scan in a transaction (materialised) | 122 MB | 100 MB | 121 MB (the collection spills) |
| one `varchar(max)` value of 190 MB | **932 MB** | 500 / 300 / 200 MB | each refused: *failed to allocate 1.0 GiB*, RSS already 742 MB |
| INSERT of 21,000 × 19 KB (403 MB) through BCP (the default) | **507 MB** | 100 MB | **515 MB** |
| the same INSERT as VALUES statements (`mssql_insert_use_bcp = false`) | 181 MB | 100 MB | 185 MB |

So:
- **Reads.** A streaming read of large values runs ~2-5 times the limit, and one large value costs about five
  times its size. Its heap request (3 bytes per code-page byte, then rounded to a power of two) is refused long
  before the value would not fit.
- **Writes.** A BCP load holds more than the whole load.

Accumulation behaves: the materialised scan stays at 121 MB under a 100 MB limit.

## What holds memory in flight (read from the code, 2026-12-10)

**The read path**, socket to DataChunk, per stream (one connection, one scan):

| holder | where | grows with | lives | accounted |
|---|---|---|---|---|
| socket receive buffer | `TdsSocket::receive_buffer_` (`tds_socket.hpp`), sized by `SetReceiveFraming` | a read plus a straddling frame | the connection | no |
| TLS records | `tds_tls_*` | a record | the connection | no |
| token parser buffer | `TokenParser::buffer_` (`tds_token_parser.hpp`), `Feed` appends, `CompactBuffer` erases the front past half | **a whole row** (raw-row mode parses a row once it is all there, PLP values included) | capacity kept for the parser's life | no |
| column staging, per variable column | `ColumnStaging::buffer` (`PayloadBuffer`, `std::` allocator via `CacheLineAllocator`; `codec/staging/column_staging.hpp`), `GrowPayload` doubles | a chunk's payload: closed early at `STAGING_CHUNK_PAYLOAD_BUDGET_BYTES` = 32 MB (`mssql_result_stream.cpp:443`), plus the value that crossed it | high-water capacity kept for the stream | no |
| output string heap | `StringVector::EmptyString(out, capacity)` (the kernels of `code_page_codec.cpp`, `string_codec.cpp` and `binary_codec.cpp`) | the bound: 3 bytes per code-page byte (`OutputCapacity`), `Utf8UpperBound` per UTF-16 unit; one allocation per chunk and column, an arena block rounded up to a power of two | the chunk | **yes** (`BufferAllocator`: the pipeline's chunk) |
| accumulation | `ColumnDataCollection(context)`: a scan in a transaction, staged DML | rows | the statement | yes, spills |

One 190 MB value is thus held in the parser buffer (the row: 190 MB, capacity up to 256 MB), then in staging
(256 MB capacity), then in the heap. The heap is asked for at 570 MB and rounded to 1 GiB -- the request
refused -- though only the decoded 190 MB is touched. That accounts for the 932 MB.

**The write path**, DataChunk to socket:

| holder | where | grows with | lives | accounted |
|---|---|---|---|---|
| staged rows before the BCP / VALUES decision | `MSSQLStagedRows` (`dml/mssql_staged_rows.hpp`), `ColumnDataCollection(context)` | up to `mssql_insert_bcp_threshold` rows | the decision | yes |
| BCP accumulator | `BCPWriter::accumulator_buffer_` (`bcp_writer.hpp`), drained to the socket every `STREAM_BLOCK_CHUNKS` = 2 chunks | two chunks' encoded rows (~80 MB for 19 KB values), capacity doubling | per batch, reset by swap | no |
| BCP frame buffer | `BCPWriter::frame_buffer_` | a packet | the writer | no |
| VALUES statement text | the batch builders (`mssql_batch_builder`, `mssql_insert_batch`) | a batch's literals, then UTF-16 for the wire | the batch | no |
| socket send | none of its own: a packet goes from the frame buffer to the socket, under TLS through OpenSSL's record | a record | the connection | no |

Why the BCP load peaks at ~470 MB above the CLI when two chunks are ~80 MB: task 1 found the accumulator's capacity,
below (*The write path: what task 1 found*).

## The read path, built (#772, 2026-12-10)

**What the counters showed on main** (`MSSQL_COUNTERS=1`, task 1: each stream's peak parser, staging and chunk bytes;
the BCP writer's peak accumulator):

| read | parser | staging | chunk (DuckDB's) |
|---|---|---|---|
| `varchar(max)`, 19 KB values | 0.1 MB | 31.6 MB | 64 MB |
| `nvarchar(max)`, 19 KB values | 0.1 MB | 63.1 MB | 64 MB |
| one 190 MB value | 253 MB | 253 MB | 1 GiB (190 MB touched) |

So a long value was held three times, each copy rounded up by doubling, its heap asked for at 1 GiB.

**What was built, against the decisions below:**
- **D1.** Built as proposed, with these details:
  - The parser's buffer and the staging reserve before they grow: the new buffer whole, the old one held beside it
    while it is copied, then given back. Without the copy counted, the accounting was a third short of the peak.
  - The arena's other allocations (per-chunk arrays, a fixed column's payload, its watermark shrink) are reconciled
    once a result set and a chunk (`StagingArena::Reconcile`).
  - A stream's reservation steps 256 KB, not 4 MB: a query runs many scans, a few buffers each.
- **D2.** The bound first, then, when DuckDB refuses it, the measured size (`EmptyStringWithin`): no extra pass on
  the common chunk. A measured size in the same power-of-two band as the bound fails again: DuckDB's own out of
  memory, not D4's wording.
  - Since 2026-12-27 measured first where the limit cut D3's budget below its ceiling and the chunk fills half of it
    (`ColumnStaging::measure_output`): a bound that just fitted left the operators above the scan nothing (1 MB
    `varchar(max)` values, an UPDATE at 46 to 50 MB; a CTAS at 40 to 56).
- **D3.** Built as proposed: a quarter of `max_memory / threads`, at least 256 KB. The staged bytes checked against
  it are the MAX-typed columns', and the bounded columns' too where their chunks' worst cases together reach it
  (review of #772: two full `nvarchar(4000)` columns under 32 MB never closed a chunk, and were refused).
- **D4.**
  - A refusal while staging or while the heap is allocated keeps the row whole in the parser, so the stream drains
    as after any error.
  - A refusal of a packet already taken from the socket loses that packet: the connection is closed, never drained
    or pooled. The review found this; a drain of a stream one packet short read shifted lengths.
  - A drain is never accounted: it runs from the destructor too, where a refusal would end the process.
- **D5.**
  - The staging's watermark existed already (`StagingArena`, every 64 chunks).
  - The parser gives back a buffer grown past twice the budget when the chunk closes on it
    (`TokenParser::ReleaseRawRow`), before the chunk's heap is allocated. A compaction keeps the capacity: given back
    at every compaction, a stream of 100 MB rows regrew its buffer per row (the review).
- **D6.** A taken, as the owner decided.

**Measured on #772** (peak RSS, the CLI's 34 MB included; the limit counts only what is reserved):

| read | limit | main | #772 |
|---|---|---|---|
| `varchar(max)`, 380 MB | 70 MB | 122 MB | 88 MB |
| `varchar(max)`, 380 MB | 50 MB | refused | 69 MB |
| `nvarchar(max)`, 380 MB | 70 MB | 185 MB | 113 MB |
| one 190 MB value | 700 MB | refused (under 1 GB too) | read |
| one 190 MB value | 600 MB | refused | refused by name (631.7 MiB in flight) |

The 190 MB value's RSS stays near 930 MB under a 700 MB limit. That is memory the macOS allocator keeps after it was
freed, as DuckDB's own; what is held at once is within the limit.

**Known limit: a long value in the parser.** It is held at about three times its size while its buffer doubles: the
old buffer beside the new one, twice as large. D6 B, a PLP value streamed into the staging, removes it.

## The write path: what task 1 found

- **BCP sends every char type as `nvarchar` (UTF-16).** A 403 MB INSERT of `varchar(max)` values put 807 MB on the
  wire, as `nvarchar(max)` PLP.
- **The accumulator holds two chunks.** At 78 MB each (2,048 rows of 38 KB), its capacity peaked at 315 MB by
  doubling.
- **The rest of the ~470 MB was not attributed holder by holder.** With the accumulator bounded (task 5, measured on
  its branch), the same load peaks at 203 MB, and at 199 MB under a 200 MB limit: what is left follows the limit.
- **Small rows were never the problem.** A million rows of 192 bytes peaked at 49 MB.

D7 bounds the accumulator by bytes. Spec 100 is the owner's idea of 2026-12-10, to be written, its timing open: write
`varchar` in the column's code page, encoded on the client as SQL Server's conversion would, and a UTF-8 collation's
bytes as DuckDB holds them. It halves those bytes, and `MSSQL_VARCHAR(n)` avoids MAX and PLP.

## Decisions (the owner's answers to DQ-1 to DQ-3, 2026-12-10, are in each)

- **D1 -- account, do not spill.** A string_t points into its chunk's heap, and a value being decoded or sent
  must be whole in memory, so in-flight data cannot spill. It is accounted instead:
  - Each holder above reserves its bytes with DuckDB (`BufferManager::ReserveMemory` / `FreeReservedMemory`)
    before it grows and gives them back when it shrinks. This is the backup reader's `ReservedBytes`, moved
    from `backup/backup_opened.hpp` to a shared header (`src/include/mssql_reserved_bytes.hpp`) so both paths use one
    class.
  - A reservation the pool cannot give asks DuckDB to make room: other operators spill, and failing that the
    statement ends in DuckDB's own Out of Memory error, named. The OS never ends it.
  - The containers stay `std::vector` (the kernels' contracts on `PayloadBuffer` stay), with a reservation beside
    each, as in 085 D17.
  - Rejected: allocating them through `BufferAllocator`. Its blocks are not resizable in place, and staging grows
    by doubling.
- **D2 -- the heap sized exactly when its bound is large.** Today a chunk's output heap is asked for at its
  bound: 3× for a code page, 1.5× for UTF-16, rounded up to a power of two by the arena. When that bound passes a
  fraction of the limit (D3's), the column takes one extra pass over its staged values for the exact UTF-8
  length (the code-page kernels have `ExactCapacity` already) and asks for that. Measured cost first (task 2); the
  common chunk stays on the bound. The limit is `max_memory` whatever set it, DuckDB's default (80% of RAM)
  included (DQ-1, the owner: one rule).
- **D3 -- the chunk's payload budget from the limit.** `STAGING_CHUNK_PAYLOAD_BUDGET_BYTES` (32 MB) stays the
  ceiling. Under a lower limit a chunk closes at `max_memory / (threads × K)`, K covering staging + heap + the
  parser's row (K = 4 to start; measured in task 2). So a 70 MB limit with one thread closes chunks near 17 MB.
- **D4 -- one value is the floor.** One value must fit whole: the parser's row, the staging copy and the heap's
  bytes. A value whose reservation is refused ends the statement with DuckDB's out of memory, naming the catalog's
  in-flight buffers and the bytes needed, and saying that a row's values are read whole. **As built (#772), it
  names no column:** the parser grows before its row is parsed, so no column is known then (task 4). A heap refused
  at a measured size in its bound's power-of-two band is DuckDB's own out of memory, not this wording (D2). It is never truncated and never NULL. **It never overshoots the limit either (DQ-3, the
  owner): refused by name.** SQL Server's 2 GB `varchar(max)` therefore needs a limit of a few GB, and the error
  says so.
- **D5 -- capacities given back.** After a chunk that grew a buffer past the budget, its capacity is given back
  (`shrink_to_fit`, the reservation with it), so one large row does not pin hundreds of MB for the stream's life.
  The parser buffer and staging both follow this. Rows of ordinary size never shrink, so no churn.
- **D6 -- the parser hands a long value over, not a whole row (DQ-2).** Today raw-row mode waits for the whole
  row in `TokenParser::buffer_`, then staging copies it, so a value is held twice. Two options:
  - **A, account both (D1 alone).** Simple, and the 2× stays.
  - **B, stream a PLP value from the parser into staging chunk by chunk** (its chunks are already length-prefixed
    on the wire). The parser keeps only the row's fixed part. One copy of the value, at the cost of a second
    path in the parser for PLP columns (spec 058's skip forms).

  **A first, B measured after it (DQ-2, the owner).**
- **D7 -- the write path bounded by bytes.**
  - The BCP accumulator drains at a byte budget (D3's), not every two chunks, and reserves what it holds.
  - A VALUES batch's text is reserved and closed at the same budget. Batches by row count stay as they are, so
    the budget only cuts a batch short.
  - Staged rows already spill.
- **D8 -- per stream, then per connection.** Reservations are per stream and per writer, as the buffers are. The
  pool's idle connections keep only their parser and socket buffers, shrunk to a packet at release (D5).
  **As built (#772):** nothing to shrink at release. The parser is the stream's (`MSSQLResultStream::parser_`) and
  goes with it; an idle connection keeps only its socket's receive buffer, a frame (`SetReceiveFraming`).

## Questions, answered by the owner (2026-12-10)

- **DQ-1.** No limit set: DuckDB's default is 80% of RAM. Should D2's exact pass and D3's budget follow it too, or
  only an explicit `SET memory_limit`? **Answer: yes, one rule.** `max_memory` decides whatever set it.
- **DQ-2.** D6: A first (account the two copies), B later if measured worth it? **Answer: yes.**
- **DQ-3.** D4's floor: refuse a value past the limit, or let one value overshoot the limit (warn) so that a 2 GB
  value reads under a 1 GB limit? **Answer: refuse, as proposed.**

## Amendment (2026-12-14): DuckDB's `operator_memory_limit`

The owner, 2026-12-14 (relayed by the 090 session): spec 099 takes DuckDB's `operator_memory_limit` too, in the
release, as #536's tail. **Past the limit an operator spills, it is never refused**; a refusal stays only where nothing
can be evicted (DQ-3's one value past `memory_limit`; no temp directory).

**What DuckDB does with it** (read in the pin `4569c0a1eeb`; unchanged at v2.0.1, the pin since #787 -- the review of
#786):
- A LOCAL setting (per connection), unset by default (`ClientConfig::operator_memory_limit`).
- `BufferManager::GetBufferManager(context)` is the connection's `ClientBufferManager`. Its `GetOperatorMemoryLimit()`
  is `min(memory_limit, operator_memory_limit)`, and `memory_limit` when the setting is unset
  (`BufferPool::GetOperatorMemoryLimit` = `GetMaxMemory`). A `BufferManager` taken from the `DatabaseInstance` does
  not see the setting.
- It is a budget, not enforcement: `ReserveMemory` and `Allocate` still count against `memory_limit` alone. The
  operators size themselves by it:
  - `TemporaryMemoryManager`'s cap per state (`query_max_memory`);
  - `PhysicalOperator::GetMaxThreadMemory`, the budget over threads over 4 (D3's formula, exactly);
  - the radix hash table, the batch memory manager, a CTE's materialization (half of it).
- Over its budget an operator goes external (a hash join, an aggregate): it partitions, keeps only its reservation
  pinned, and leaves the rest unpinned for the pool to evict to the temp directory.

**What the extension sizes by `memory_limit` today** (read from the code, 2026-12-14; the 090 session's inventory,
checked and completed). Every one reads `BufferManager::GetBufferManager(context).GetMaxMemory()`, the client's, so
the change at each is the call:

| class | where | what it sizes |
|---|---|---|
| (a) accumulation | `ColumnDataCollection(context)`: a scan materialised in a transaction, `MSSQLStagedRows`, the session stage before its threshold, the change collector's partitions | nothing: blocks unpinned after their append, evictable as DuckDB's own materialisations. **No change.** |
| (b) recovery's state | `backup_opened.cpp` (the by-page threshold, `memory_limit / 8`); `backup_page_spill.cpp` (`RecoverySpill`'s buckets and their staging, `/ 16`, `/ 64`) | when a table's recovery leaves the heap for buffer-managed blocks by page: the external hash join's analogue |
| (c) the change listing | `backup_change_collector.cpp` (lone rows' radix bits `/ 2`; the placed changes' bits `/ 32`, `/ 8`; a list taken `/ 32`); `backup_table_changes_function.cpp` (tasks `/ 4`, the chunk budget `/ 2`) | the partitions of rows that spill, so one partition's heap fits the budget; the tasks that each pin a chunk a partition |
| (d) in flight | `InFlightShare` (`mssql_reserved_bytes.cpp`: a stream's chunk, a BCP writer's encoded rows); the scan's `max_memory` default and clamp, its chunk budget `/ 2`, the sweep's share (`backup_scan_function.cpp`); the passes' read waves `/ 8` (`backup_open_pass.cpp`, `backup_files.cpp`), file read-ahead `/ 16`, a value's leaves `/ 16` per thread (`backup_files.cpp`); a ranked pass's warm-up `/ 16` and the showing pages `/ 16` (`backup_opened.cpp`) | what cannot spill -- a chunk being decoded or encoded, a read in flight -- so a chunk, a batch or a wave closes earlier |
| (e) VALUES text | `mssql_batch_builder` (INSERT, up to `mssql_insert_max_sql_bytes`, 8 MB); the UPDATE / DELETE VALUES join (by rows only) | not reserved today (D7's remainder) |
| shared | the opened backup's search samples, `memory_limit / 64` (`backup_opened.cpp`), kept in the instance's `ObjectCache` across statements and connections | **stays on `memory_limit`**: one connection's setting must not size what every connection reads |

- **D9 -- one budget, from the context.** `mssql::OperatorBudget(ClientContext &)` returns the client buffer
  manager's `GetOperatorMemoryLimit()`. Each per-statement size in (b)-(e) reads it where it read `GetMaxMemory()`;
  `InFlightShare` takes it in place of the buffer manager's limit. Unset, it equals `memory_limit`, so every size
  (b)-(d) picks is what it is today, bit for bit: the setting changes them only when set. (e) is new either way (D10):
  an INSERT's batch, closed at `mssql_insert_max_sql_bytes` before, also closes at its share -- the same 8 MiB under
  any `memory_limit` of 128 MiB or more --, and an UPDATE's, bounded by rows alone before, at 8 MiB of text or its
  share (review of #790: "every size" overclaimed). What outlives the statement (the shared row above) keeps
  `memory_limit`.
- **D10 -- past the budget, spill or close earlier; never refuse.**
  - (b), (c): the thresholds that send state to buffer-managed blocks come from the budget. A smaller budget means
    the by-page path sooner and more partitions; what is unpinned is evicted under `memory_limit`'s pressure, as
    DuckDB's own external operators are. No new path: both exist and are tested (`MSSQL_TEST_BACKUP_BY_PAGE`).
  - (d): a chunk, a batch or a read wave closes at the budget's share. Their floors stay (one row, one value, one
    cache block).
  - (e): the VALUES text is reserved through `ReservedBytes` as it grows, and a batch closes at
    `min(mssql_insert_max_sql_bytes, InFlightShare)`, counting the UTF-16 copy the wire takes. The UPDATE / DELETE
    VALUES join closes at the same bytes, beside its row and parameter counts. One row is the floor: a row whose text
    `memory_limit` cannot hold is refused by name, as D4's value is.
    **As built:** `mssql::BatchTextMemory` (`mssql_reserved_bytes.hpp`) reserves the pending rows as they are held
    (an INSERT's literals; an UPDATE's Values at their own size, review of #790) and one batch of their text three
    times more (the statement, its UTF-16). It closes a batch at `InFlightShare` over those four -- one batch a
    statement, so the share is not divided by DuckDB's threads (review of #790) --, never past
    `mssql_insert_max_sql_bytes` (an INSERT) or 8 MiB, INSERT's default (an UPDATE, whose text was not bounded by bytes
    at all). A refused reservation gives back what it grabbed. With rows pending it closes the batch
    -- an UPDATE sends the rows before the one refused --; the row alone is the floor, refused by name where
    `memory_limit` cannot hold it. An UPDATE that holds its rows until Finalize (`defer_to_finalize`, DuckDB's
    optimizer off) sends none early: its rows past what `memory_limit` leaves are refused by name. A DELETE's VALUES
    carry the key alone, at most 1,700 bytes a row times `mssql_dml_batch_size` rows, so it is not cut. An UPDATE's
    row is estimated from its values (`RowTextBytes`: a string at twice its bytes, a vector or a sql_variant at twice
    its text).
- **D11 -- what is still refused.** Only what cannot be evicted, against `memory_limit`, never against the
  operator budget: DQ-3's one value (and D10's one row) past what `memory_limit` leaves, and DuckDB's own out of
  memory when there is no temp directory to spill to. A value or row larger than the operator budget but within
  `memory_limit` is read or sent whole, as DuckDB's operators exceed their budget by one row.
  **As built, the backup reader's gate:** a backup scan's and a change listing's reservations pass D17's
  `ReservationGate`, which refuses one that alone passes its budget. That budget stays half of `memory_limit` -- of
  the call's `max_memory` within it, for a scan; a change listing has no `max_memory` -- never the operator budget; the sizes they pick -- a chunk's reservation, the off-row
  extents, the listing's tasks -- come from the operator budget within it. So DQ-5's clamp is of those sizes: a
  `max_memory` above the budget is said by the WARNING, and the chunks are sized by the budget. Measured: with the
  gate on the operator budget, `mssql_backup_operator_memory_limit.test`'s 4 MB case refused a row of values stored off
  row (1.9 MiB, past the gate's 1.9 MiB).
- **D12 -- tests and measurements.**
  - A SQL test under `SET operator_memory_limit` below the data: a scan of large values, a COPY, an INSERT past its
    threshold, an INSERT as VALUES, and a backup's restore mode and change listing run whole and equal to the same
    statements without the setting. With `MSSQL_COUNTERS`, the budgets they used are the setting's.
  - Unset: the A/B of tasks 3 and 5, no difference (the sizes are the same numbers).
  - Peaks under `operator_memory_limit` set and `memory_limit` large, against 099's tables: each in-flight holder at
    the operator share.
  - **As built:** each holder logs the size it closes at, at debug level (`mssql::LogInFlightBudget`: "MSSQL: a
    stream's chunks close at 2.0 MiB (the operator budget 8.0 MiB)"), which the tests read from `duckdb_logs`:
    `test/sql/integration/operator_memory_limit.test` (a stream, a COPY, an INSERT and an UPDATE as VALUES, under 8 MiB
    and unset) and `test/sql/backup/mssql_backup_operator_memory_limit.test` (restore mode of a columnstore and a
    rowstore, values off row, a change listing: the same rows unset, under 4 MB and under 16 KB; DQ-5's WARNING).
  - **Measured** (2026-12-14, this Mac, the 2022 container; `memory_limit = '16GB'`, 4 threads, `MSSQL_COUNTERS`): a
    COPY of 403 MB of 19 KB values (four writers), then a scan of it.

    | | BCP accumulator, peak | a stream's staging, peak | process peak RSS |
    |---|---|---|---|
    | unset (the budget is `memory_limit`) | 32.0 MiB | 31.5 MiB | 140 MB |
    | `operator_memory_limit = '64MiB'` (a share of 4 MiB) | 4.0 MiB | 4.0 MiB | 57 MB |

    Each holder at its share, every row written and read; the largest writer's encode time 6.2 s unset, 5.8 s under the
    budget (one run each, not an A/B).

**Questions, answered by the owner (2026-12-14): each as proposed.**
- **DQ-4.** Only size by the budget, as DuckDB does (proposed), or also refuse a statement's in-flight bytes past it?
  The proposal follows "spill past it, never refuse". **Answer: size only.**
- **DQ-5.** A backup scan's `max_memory :=` above the operator budget: clamped to the budget with the WARNING it
  gives today for `memory_limit` (proposed), or the call's value wins? **Answer: clamped.**
- **DQ-6.** The shared entry's search samples stay on `memory_limit` (proposed), since one connection's setting
  would size what every connection reads. **Answer: yes.**

**Risk.** The opened backup's stages reserve through the client buffer manager of the statement that builds them
and give it back in `PutInCache`, within that statement. The setting makes nothing outlive its statement, but a test
with two connections, the first closed before the second uses the entry, checks it once.
**As built:** read again, not every stage gives its reservation back in its statement -- with the cache off, the
entry keeps it for its life (an attached catalog's, read by every connection), and a recovered table keeps its
spilled pages. Each of them (the tail's summary, the columnstore metadata, recovery, a recovered table, its spill, the
verdicts) now reserves through the instance's buffer manager, `GetBufferManager(*context.db)`, which outlives every
connection; what lives only in its statement keeps the connection's. A sqllogictest cannot close a connection
mid-file, so this is held by the code's rule (`mssql_reserved_bytes.hpp`), not a test.

## Testing and acceptance

1. **Under the limit.** The measurements above repeated after each part, in the same harness. Script in this
   spec's `bench/` (task 1), interleaved A/B as the bench protocol says.
   - For each streaming read and each write, peak RSS stays within the limit plus the CLI's baseline plus a
     stated slack (proposed: 16 MB).
   - Exempted by name: a value of hundreds of MB, whose freed buffers the macOS allocator keeps (the 190 MB value:
     ~930 MB under a 700 MB limit, above). It is judged on the bytes reserved, which stay within the limit.
   - At a limit below one value's floor, the statement is refused by name, as D4 is built: the catalog and the bytes
     needed.
   - The materialised and staged cases keep spilling.
2. **SQL tests under a low limit,** with the SQL Server suite's data (`test/sql/integration`; a table of large
   values in `docker/init`):
   - a scan of 50 MB of 1 MB values under `memory_limit = '24MB'` reads every row (as built, #772: 64 values of
     1 MB, `varchar(max)` and `nvarchar(max)`, under `'32MB'`, `memory_limit_in_flight.test`);
   - one 64 MB value under `'16MB'` is refused by name, never cut short (as built: under `'32MB'`, and read whole
     under `'1GB'`);
   - a COPY of 50 MB under `'24MB'` writes every row (task 5's test).

   RSS is not testable there; the outcome is.
3. **No slowdown.** A scan and a COPY of the default bench tables with no limit, within noise, A/B interleaved.
4. **C++ tests.** The reservation class and the D3 budget arithmetic.

## Tasks

1. **Measure each holder** (counters under `MSSQL_COUNTERS`: high-water bytes per holder per stream / writer) and
   attribute the BCP load's 470 MB. 1 d. **Built (#772)**: the counters, and the
   attribution above. The bench script is not committed yet (the measurements are this spec's tables).
2. **Shared reservation class** (D1). Staging, the parser buffer and the socket buffers reserve. D5's
   give-back. 2 d. **Built (#772)**, but the socket's buffer: it is the connection's, sized at a frame, and lives in
   the pool.
3. **D3's budget and D2's exact heap**, with their costs measured. 2 d. **Built (#772)**; an A/B timing against
   main without a limit is still to be taken.
4. **D4's floor:** one value refused by name. 0.5 d. **Built (#772)**: the refusal names the catalog and what is
   needed, not the column -- the parser grows before its row is parsed, so no column is known then.
5. **The write path:** the BCP accumulator by bytes, the VALUES text, both reserved (D7). 1.5 d.
6. **Tests, docs and measurements:** CLAUDE_SETTINGS.md if a setting comes, DATAMODEL.md's read / write sections,
   CHANGELOG. 1.5 d.
7. **D6 B (measured):** after 1-6, and only if the owner wants it.
8. **The operator budget (D9-D11), the TDS paths:** `mssql::OperatorBudget`, `InFlightShare` on it, the VALUES text
   reserved and its batches closed by bytes (INSERT, the UPDATE / DELETE VALUES join). 1 d. **Built.**
9. **The operator budget, the backup reader:** (b), (c) and (d) of the amendment's table on it; the shared samples
   left on `memory_limit`. 1 d. **Built**, the gate split as D11 says.
10. **D12's tests and measurements, and docs** (DATAMODEL's read / write / backup memory paragraphs, CHANGELOG,
    CLAUDE_SETTINGS.md's note that DuckDB's `operator_memory_limit` sizes the extension's buffers). 1 d. **Built.**

About 8-9 days for 1-6. Tasks 1-4 landed together in #772, task 5's BCP part in #777 (its VALUES part with task 8).
Tasks 8-10, the amendment, about 3 days: one PR on the v2.0.1 pin, after this amendment was agreed (#786).

## Risks

- **Reservation calls on the hot path.** A reservation per grow only, never per value: growth is by doubling, so a
  stream reserves a few times then stops. Measured in task 3's A/B.
- **A limit too small for one chunk of ordinary rows.** D3 closes the chunk earlier down to one row. Below that
  one row is D4's floor, refused by name.
- **Threads.** N scans reserve N times. That is the point (the limit is shared), but `threads = 16` under a small
  limit makes chunks small. D3's formula divides by threads; measured in task 3.

## References

- Issue #536 and its 2026-11-07 measurement (feat/092 branch).
- Spec 085 D17 (`ReservedBytes`, in `backup_opened.hpp` until #772; `ReservationGate`, `backup_reservation.hpp`).
- Spec 083 D4 (staging, no reservation up front).
- Spec 092 (a code-page column counts twice against the chunk budget).
- `src/codec/staging/`, `src/query/mssql_result_stream.cpp`, `src/tds/tds_token_parser.cpp`, `src/copy/bcp_writer.cpp`.
- The owner's rule on threads and memory (2026-11-30): DuckDB's tasks and reservations, never raw threads or
  unaccounted buffers.
