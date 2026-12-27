# Spec 102: the extension's memory in DuckDB's pool

Status: **agreed**, 2026-12-26: the owner answered DQ-1 to DQ-6 the same day (below); nothing is built. The owner, the
same day: everything the extension holds is to be counted in DuckDB's pool, the read buffers too, and allocated
by DuckDB's allocator, not by a copy of it. Follows spec 099, which bounded the buffers and counted the largest ones.
Takes in the request of duckdb-tsql for its wire buffer (W1 to W4, D9). Nothing here changes what goes on the wire.

## Problem

Spec 099 reserves (`BufferManager::ReserveMemory`) beside a `std::vector`. That leaves three gaps:

1. **A reservation only counts.** The bytes come from `malloc` / `operator new`. DuckDB returns freed pages to the system
   by counting what is freed through its own `BlockAllocator` (`TryFlushDeallocated`). It does not see ours.
2. **A loadable extension has a copy of DuckDB's default allocator.** It links DuckDB statically, so
   `Allocator::DefaultAllocator()` inside the extension is another object than the host's; on Linux it is a second jemalloc
   (DuckDB builds jemalloc on Linux only). `DataChunk`s and `Vector`s made without a context's allocator come from it.
3. **Several holders are not counted at all**, listed below.

What it costs us on Linux is measured below. Two sessions beside ours measured it for their extensions:
- duckdb-acl, its specs 244 to 246, Linux, `memory_limit` 2 GB: after all clients had left, the process held 1,968 MiB with
  batches from the extension's allocator, and 1,186 MiB with the instance's.
- duckdb-tsql, Linux, `memory_limit` 300 MB, whose rows our `BCPRowEncoder` encodes: 316 to 502 MB held after the clients
  left, with `duckdb_memory()` at 0.

## Measured (2026-12-26, main 74130a16, this Mac, SQL Server 2022)

`research/heap_audit.c` interposes `malloc` and keeps the live bytes by call stack at the process's peak, for allocations
of 1 KB or more; `heap_report.py` tells the buffer manager's (**pool**) from the extension's own (**ours**). Four threads,
`memory_limit` 4 GB (TDS) or 1 GB (backups). The idle CLI holds 7.6 MB. macOS has no jemalloc, so this shows who
allocates what, not gap 2 (Linux, below).

### The TDS paths

| statement | peak | pool | ours | what is ours | counted |
|---|---|---|---|---|---|
| scan, 10,000 `varchar(max)` of 18 KB | 107.8 MB | 67.2 | 33.4 | staging 33.1 | reserved |
| scan, one value of 100 MB | 685.1 MB | 537.0 | 140.9 | staging 132.4, the parser 8.3 | reserved |
| scan, geometry / xml / sql_variant, 40,000 rows | 26.0 MB | 9.6 | 9.1 | staging 8.8 | reserved |
| INSERT through BCP, 10,000 x 19 KB | 167.1 MB | 92.1 | 67.3 | two accumulators 67.1 | reserved |
| CTAS from a scan with geometry | 82.1 MB | 9.2 | 65.7 | accumulators 56.6, staging 8.5 | reserved |
| INSERT as VALUES, 3.2 KB a row | 28.5 MB | 8.5 | 12.5 | one batch, below | in part |
| preload and list 1,539 tables, 39,209 columns | 56.5 MB | 0 | 28.4 + 20 in small blocks | the metadata cache | **no** |
| 16 idle connections | 10.2 MB | 0 | 2.6 | socket buffers 1.3, OpenSSL 1.3 | **no** |

- **The metadata cache is the largest uncounted holder, and it has no bound.** Held after the statement, 536 tables with
  13,197 columns: 3.4 MB once preloaded, 14 MB once DuckDB has listed them -- about 1 KB a column, 27 KB a table of 26
  columns. `duckdb_memory()` says 0. By that rate 50,000 such tables hold about 1.3 GB (extrapolated).
- **A VALUES batch is counted short.** Its statement text of 1.6 MB becomes 3.2 MB of UTF-16, copied again behind the
  request's headers (3.2 MB) and once more into the packets, which are copied, not moved, as their vector grows
  (`TdsPacket` declares its destructor, so it has no move constructor): 12.2 MB, without the rows' literals.
  `BatchTextMemory` counts four times the text, 6.5 MB, literals included. Without TLS `ExecuteBatch` joins the packets
  into one more copy of the message; this run had TLS.
- An idle connection holds about 160 KB: a socket buffer of 80 KB and OpenSSL's 80 KB.

### The backup reader

| statement | peak | pool | ours | what is ours |
|---|---|---|---|---|
| scan, 376 MB full, 127,650 rows | 99.4 MB | 67.7 | 22.7 | staging 16.8, read-ahead windows 4 |
| scan, compressed | 93.5 MB | 50.9 | 33.7 | staging 16.8, read-ahead 7, decoded blocks 5 |
| two tables of a columnstore backup | 37.6 MB | 3.3 | 24.1 | read-ahead 15.7, the pass's windows 3.2 |
| recovery, 51 MB full with a changed tail (opened only) | 23.6 MB | 0 | 15.3 | the log tail's blocks 12.2 (reserved) |

- **A thread's own buffers** (`thread_local`) are counted nowhere and stay with the thread after the statement. The large
  ones: `SourceAccess::ReadAt`'s four read-ahead windows of 256 KB, the container's windows and its decrypted and placed
  blocks (`backup_container.cpp`), the pass search's block group (`backup_pass_search.cpp`), the pages of off-row values
  (`backup_lob.cpp`). Small ones besides: the zstd and deflate contexts, a record's scratch.
- **The opened backup's cache entry weighs less than it holds.** Beyond the idle CLI, an attached backup held 12 MB with
  3.6 MB counted (OBJECT_CACHE), the `chain` fixture's history 35 MB with 16.9 MB counted (OBJECT_CACHE and EXTENSION).
  The windows above and the catalog's entries are part of the difference; it is not taken apart yet.

Not measured: a change listing, a differential and a recovered large table (the files at hand did not fit together), a
MERGE, Azure and Fabric, Windows.

### Linux: what the process keeps after the statements

`research/linux_rss.py`, 2026-12-26: main 74130a16's CI builds for linux_amd64, under emulation on this Mac, `memory_limit`
1 GB, four threads. Each cell is the process's anonymous memory above its start, three seconds after the statement ran
for the third time; `duckdb_memory()` said 0 in every one.

- **loadable**: a stock DuckDB 2.0.1 (Python) that loads the extension, so with the second jemalloc.
- **built in**: the CLI with the extension linked in, so with one DuckDB allocator. It stands for D1.
- **`malloc` returned**: the same, with glibc told to give back every block of 64 KB or more when it is freed
  (`MALLOC_MMAP_THRESHOLD_`). The difference is what `malloc` keeps of our `std::vector`s: D2's part.

| statement | loadable | loadable, `malloc` returned | built in | built in, `malloc` returned |
|---|---|---|---|---|
| scan, 10,000 `varchar(max)` of 18 KB, six at once | 185 MB | 79 | 106 | 47 |
| scan, one value of 100 MB | 154 MB | 23 | 90 | 27 |
| INSERT through BCP, 10,000 x 19 KB | 357 MB | 263 | 334 | 208 |
| control: the same rows made by DuckDB, none of our code | 119 MB | 118 | 80 | 164 |

- **`malloc` under our buffers keeps the most**: 94 to 131 MB of the loadable's. So D2 is worth more than D1.
- **The second jemalloc keeps 79 and 64 MB** of the two scans. An earlier run of both gave 83 and 96. For BCP the
  difference (23 MB) is within the noise.
- **Not all of it is ours.** DuckDB alone keeps 80 to 164 MB of the control, and there two runs of the built-in build that
  differ in `malloc`'s setting alone, which hardly matters to it, are as far apart as that. The bulk load holds 208 MB with
  both of our causes away; its source is the control's.
- The other statements ran once, in the two builds only, for the same three runs: loadable against built in, a narrow scan
  28 and 22 MB, geometry / xml / sql_variant 79 and 43, VALUES 67 and 67, preload and list 68 and 71, a backup scan 110 and
  123, a compressed one 115 and 102.
- Not known: whether what is kept grows past three runs. And D2 does not promise that DuckDB's allocator gives back at once
  what it frees: it decides that by its own thresholds, which is measured after PR 3 and PR 4.

### What DuckDB's allocator costs

`research/allocator_bench.cpp`: one allocation and its free, best of five.

| bytes | threads | `malloc` | reservation + `malloc` (today) | `BufferAllocator` |
|---|---|---|---|---|
| 4 KB | 1 | 15 ns | 54 ns | 57 ns |
| 4 KB | 8 | 0.14 us | 0.92 us | 0.94 us |
| 64 KB | 1 | 72 ns | 112 ns | 116 ns |
| 1 MB | 1 | 82 ns | 111 ns | 118 ns |
| 32 MB | 8 | 6.5 us | 7.8 us | 8.3 us |

Appending to 33 MB by doubling: 0.79 ms with `std::allocator`, 0.92 ms with DuckDB's. So it costs what the reservation
costs. It is for buffers, never for a value or a row.

## What DuckDB has already (v2.0.1, the pin)

- `BufferAllocator::Get(context)` / `Get(db)`: evicts, counts under `ALLOCATOR` and throws `OutOfMemoryException` before it
  allocates; frees through `BlockAllocator`. It is the instance's allocator whichever way it is asked for.
- `duckdb::stl_allocator<T>` (`common/stl_allocator.hpp`): an STL allocator over an `Allocator &`, made for this. The
  buffer is `duckdb::vector<uint8_t, false, stl_allocator<uint8_t>>`; no allocator of our own is needed.
- `DBConfig::default_allocator`: the process's allocator, the host's own.
- Its `ReallocateData` counts the growth **without** evicting or refusing. So a buffer grows by allocate, copy, free, as a
  `std::vector` does, never by it.

## Decisions

- **D1 -- one allocator in the process.** At load, once, the extension points its `Allocator::DefaultAllocatorReference()`
  at `DBConfig::default_allocator`, as duckdb-acl's `OneAllocator` does. The former one is kept alive, since what it gave
  out is freed through it: leaked on purpose, so that no static destroyed later frees through a dead object. The switch is
  the first thing the loadable's entry point does, under `std::call_once`. It is not in the load code the two builds share:
  one linked into DuckDB has the process's allocator already and must not change it. This closes gap 2 for every `DataChunk` and `Vector`, ours and those DuckDB's code makes inside the extension.
  It does not count them. Measured on Linux and macOS; Windows (MSVC, MinGW) is not checked yet.
  `test_loadable_allocator.cpp` loads the built file into a host with an allocator of its own (Linux, macOS; no server).
- **D2 -- a buffer is allocated by `BufferAllocator`.** `mssql::WireBuffer`, a name for the vector above in one header,
  replaces the `std::vector` of each holder below, **and its reservation goes**: the same bytes must not be counted twice.
  - Spec 099 D1 rejected this because the blocks do not grow in place. A `std::vector` does not either, and the table shows
    the same cost, so the reason does not hold.
  - The old and the new buffer are both counted while one grows, as 099 counts them now.
  - The allocator has no default: a buffer is built with the one it uses. That is wanted, since a forgotten one does not
    compile.
  - Bytes a statement holds move from the tag `EXTENSION` to `ALLOCATOR` in `duckdb_memory()`.
- **D2b -- the DuckDB-free files go through the hook.** The token parser, the socket and everything of the backup reader
  below its functions include no DuckDB header (085 D15), so that their fuzz harnesses run on every pull request. They
  cannot name `stl_allocator`. They have `mssql::MemoryHook` today, by which a buffer asks before it grows. It gets two
  more methods, `Allocate(bytes)` and `Free(pointer, bytes)`: over `BufferAllocator` in the extension, over `operator new`
  in a harness. `mssql::HookedBuffer` is a `std::vector` with an allocator over it. A file that knows DuckDB uses
  `WireBuffer`.
  - **It must add no overhead (the owner).** Only an allocation is a virtual call. An append is `std::vector`'s own inlined
    code: a compare with the capacity and a copy; it never sees the hook. The compiler cannot inline the call itself, since
    the implementation is in another file, and need not: one a growth, and our buffers keep their capacity.
  - Measured (`research/hook_bench.cpp`, this Mac), ns an append into a buffer that keeps its capacity, then into a new one
    that grows by doubling, allocations included:

    | bytes an append | `std::vector` | the hook over DuckDB's allocator |
    |---|---|---|
    | 8 | 3.0 / 3.4 | 2.7 / 2.9 |
    | 100 | 3.9 / 5.6 | 3.4 / 5.1 |
    | 4096 | 39.2 / 93.5 | 40.2 / 94.8 |

- **D3 -- what may be refused.** A growth that DuckDB refuses keeps 099 D4's wording (the catalog, the bytes needed) and
  its rules: the row stays whole in the parser, or the connection is closed when a packet is lost. **A drain, a cancel and
  a destructor must not fail**, so what they read is not kept: they reuse the capacity there is, or a buffer over an
  allocator that counts and never refuses (`BlockAllocator` with a `BufferPoolReservation`, one class).
- **D4 -- the read buffers.**
  - `TdsSocket::receive_buffer_`: the connection's, from the instance's allocator (D2b). The pool belongs to the catalog,
    which DuckDB closes before its buffer manager. A connection whose buffer is refused is not opened, and says why.
  - `TokenParser::buffer_`, over D2b, and the staging's payload (`PayloadBuffer`). The payload starts on a cache line
    (`CacheLineAllocator`), which DuckDB does not promise: an adapter over its allocator keeps the 64 bytes.
  - The per-chunk arrays of a column (offsets, lengths, validity) come from the same allocator, a vector each (as built).
- **D5 -- the write buffers.**
  - `BCPWriter`'s accumulator, and the codecs' `EncodeToBcp`, `BCPRowEncoder` and the wire helpers over `HookedBuffer`
    (D2b's), not `WireBuffer` (amended 2026-12-26). `stl_allocator` has a `construct` of its own, which clang's library
    calls for every byte of an insert. Measured (`research/append_bench.cpp`), ns an append of 100 bytes with the
    capacity kept:

    | | macOS, clang | Linux, gcc 13 |
    |---|---|---|
    | `std::allocator` | 2.8 | 4.0 |
    | an allocator shaped as `stl_allocator` | 11.9 | 3.7 |
    | shaped as `HookedAllocator` | 2.8 | 3.7 |

    One type also serves duckdb-tsql: without a hook it is `operator new`, with one it is what the caller counts by.
  - **A request is sent a frame at a time.** `BuildSqlBatchMultiPacket` and `BuildRpcMultiPacket` build every packet
    before the first is sent. One frame buffer, filled from the UTF-16 text or the RPC body, replaces the packets, the
    copy behind the headers and the joined message; a connection without TLS then sends a frame a call too, or a few. Of
    the 12 MB above about 5 stay, and 099's factor of four becomes more than enough.
  - The statement's text stays a `std::string`, reserved as now: DuckDB's own SQL text is one too.
- **D6 -- the metadata cache is counted.** Its estimated bytes (a table's strings and columns, its entry) are
  counted in the buffer pool when a load publishes and given back when an entry is dropped. As first planned it counted
  and never refused; under D6b a load that does not fit is refused by name. Other operators spill earlier, which is the
  point.
  - **Up to a quarter of `memory_limit`, the instance's catalogs together; the rest uncounted** (found while building PR 2).
    DuckDB cannot evict these bytes, so counted whole they stop everything else: 1,500 tables, 37 MB, under a limit of 32 MB
    made every later statement fail, `mssql_refresh_cache`, which frees them, among them. D6b is to lift the cap.
  - The count is a member of the object it counts, not one reservation of the catalog's: every path that drops the object
    gives it back.
- **D6b -- then limited (the owner, DQ-2), a PR of its own before the release** (the owner, 2026-12-26; first put
  after it). Agreed 2026-12-26, in place of a first design in which DuckDB's `ObjectCache` evicted the tables:
  - **`mssql_catalog_cache_limit`**, one for all attached catalogs of the instance: a percentage of `memory_limit`
    (`'10%'`, following it) or a size (`'256MB'`). Past it we drop the expired first (`mssql_catalog_cache_ttl`), then the
    least recently used.
  - **Unset, the default: nothing is dropped but the expired.** Reserving memory drops nothing else either, limit or not
    (the owner, 2026-12-26). What does not fit is refused, naming the setting,
    `mssql_invalidate_cache` and DETACH; those run when the cache has filled the
    memory, where an ordinary query no longer does. The quarter's cap of D6 goes.
  - **What the default costs** (review of #942). Unset, and with a TTL of 0, the cache only grows, up to `memory_limit`,
    and DuckDB cannot evict it: a cache near the limit leaves every other query of the instance short of memory, those
    that never touch SQL Server included. That is D6's 1,500 tables under 32 MB, 37 MB of them. Accepted, because a
    default limit would read tables again, round trips nobody asked for, in every instance whose cache passes it, and few
    caches come near a usual `memory_limit` (25 KB a table there: 4,000 such tables are 100 MB). Who has many tables and
    little memory sets `mssql_catalog_cache_limit`, such as `'10%'`, or a TTL; the documentation says so.
  - **Two values a table:** the table entry (about three quarters of the bytes, DuckDB's `ColumnList` most of it), built
    again from the metadata with no round trip; and the metadata's columns and key, read again by the table's one query.
    Its name, row count, kind and oid stay, so that a dropped table is known to exist.
  - **A drop is no invalidation:** it does not move the invalidation epoch, or every transaction would withhold what it
    publishes. A change made outside may therefore show before `mssql_refresh_cache`; documented.
  - **What a query holds is not dropped.** A listing holds what it loaded until its query ends, for DuckDB asks for one
    schema at a time and each would read the whole catalog again. So it may pass the limit, and is trimmed at its end.
  - Memory is reserved as a load reads, before it publishes. A listing that is refused gives back what it added, nothing
    that was there before.
  - **The TTL reaches a table already read** (it did not: found by a run, a bug older than this spec), a listing and a
    name not found.
  - **`mssql_catalog_cache_ttl = -1`:** nothing is kept between statements. Within one a table is read once; an explicit
    transaction keeps what it read to its end; a listing reads the catalog again for each statement, one query.
  - **A transaction's own layer**, a statement's under -1 too, is never dropped; it keeps to the operator budget
    (`operator_memory_limit`, `memory_limit` when unset) and is refused past it.
- **D7 -- chunks that can hold long values.** Our `DataChunk`s over `Allocator::Get` / `DefaultAllocator` (about 25 places)
  keep their string heaps outside the pool. Those that take a user's values are initialized with
  `BufferAllocator::Get(context)`, as DuckDB's pipeline does; those of fixed-width keys stay.
  - **The TDS paths' four in PR 1; the backup reader's in PR 5, with its reservations** (found while building PR 1). Its
    reservations cover part of these bytes already ("staged and then cast: twice", `2 * values` for a columnstore), so
    moved alone they would be counted twice.
  - Not covered: DuckDB gives the child vector of an ARRAY column no allocator, so a `vector(n)` read as FLOAT[n] stays
    uncounted.
  - A chunk that is kept is sized to its rows: `INSERT … RETURNING` keeps one per batch until the statement ends, and a
    batch of five columns is 200 rows, not a vector's 2048.
- **D8 -- the backup reader.**
  - The read-ahead windows leave `thread_local` for the opened statement, a set per task, from `BufferAllocator`. A
    `thread_local` cannot hold an instance's allocator: it outlives the instance.
  - The container's windows and blocks, the pass search's group and the off-row pages go with them. A thread's small
    scratch stays (D10).
  - Decoded container blocks, the pass's windows and the log tail's blocks over D2b.
  - The cache entry's estimate is compared with the heap audit and corrected until it is within 20 percent.
  - What is kept across statements uses the instance's allocator and never a connection's reservation, as 099 has it.
- **D9 -- duckdb-tsql's request.** W1 is D2 and D5: its `WireBuffer` is `HookedBuffer` (D5's amendment). W2 (the size of the
  rows before they are encoded, and what will be reserved) and W3 (a ceiling for the doubling) come with D5. W4 (a value
  decoded without a copy) is after them, measured first.
- **D10 -- what stays outside, by name.** OpenSSL's memory (about 80 KB a connection; `CRYPTO_set_mem_functions` is the
  whole process's), GSSAPI, httplib, a thread's scratch of a bounded size (zstd and deflate contexts, a record's spans,
  UTF-16's 128 KB), small strings and objects of a plan or a catalog lookup, and one chunk's plans. A session's total of
  these is bounded by its connections and its plan, not by its data.

## Questions, answered by the owner (2026-12-26)

- **DQ-1. When?** W1 to W3 were put off until after the release, together with spec 100. **Answer:** as proposed. PR 1 (D1,
  D7) and PR 2 (D6) before the release, since they close what is not counted at all. **And PR 3, the read buffers, before
  it too** (the owner, once the Linux numbers were in: `malloc` under the buffers keeps the most). The rest after it.
  **Changed the same day:** the owner asked for the write buffers before the release too, for duckdb-tsql: W2 and W3 in a
  PR of their own, then W1. A request sent a frame at a time (D5's second point) and W4 stay after it.
- **DQ-2. The metadata cache: count it, or evict it too?** **Answer: evict it too**, in a PR of its own; first put after
  the release, then before it, once D6 alone was seen to need a cap. So D6 counts it first, and D6b limits it.
- **DQ-3. A connection when the pool is full:** **refused** with a named out of memory, as proposed.
- **DQ-4. The TDS-only tests** (login, routing, the parser), which link no DuckDB today: they may link `libduckdb_static`.
  Not needed since DQ-6.
- **DQ-5. The order with spec 100**, which changes `string_codec` and `bcp_row_encoder` too: **this spec first**, spec 100
  on the new buffer.
- **DQ-6. The DuckDB-free files** (found by the review of the draft): the fuzz harnesses of the parser, the containers and
  the log tail cannot link DuckDB, since the job that runs them on every pull request builds none. **Answer: the hook**
  (D2b), provided it adds no overhead. The other ways were `malloc` with a reservation, as now, or no fuzzing of these files
  on pull requests.

## Tasks

1. **Linux:** done, above. Repeated after each PR, the loadable build in a stock DuckDB.
2. **PR 1:** D1, D7 for the TDS paths' chunks.
3. **PR 2:** D6.
4. **PR 3, the read buffers:** D3, D4. **And wide values in a scan materialised in a transaction** (the owner, 2026-12-26):
   64 values of 1 MB ran out of memory instead of spilling. The cause: `ColumnDataCollection::Append` pins the chunk it
   fills up to 2048 rows; long strings go in by parts of 4 MB now (`SpillingRows`), an UPDATE's rows and RETURNING's too.
5. **The metadata cache limited:** D6b.
6. **PR 4, the write buffers,** in two: the rows' size before they are encoded and a ceiling for the growth (W2, W3; it
   depends on nothing); then the encoders and `BCPWriter` over `HookedBuffer` (W1), after PR 3, whose type it is.
7. **PR 5, the backup reader:** D8, and D7 for its chunks.
8. A request sent a frame at a time (D5).
9. W4, if measured worth it.

Before the release: 1 to 6. After it: 7 to 9, then spec 100.

Each PR from main, none stacked.

## Acceptance

- **The audit again after each PR** (macOS): what that PR moved is no longer under "ours". After PR 5, of the statements
  above, "ours" is at most 1 MB plus D10's and the two that are counted but not allocated by DuckDB: the metadata cache
  (until D6b) and a statement's text.
- **Counted is what is held** (macOS, the same audit): `duckdb_memory()`'s total is within 10 percent of the audit's pool
  and ours together, D10's left out.
- **Given back:** after the statements, nothing is counted but the caches and the idle connections' socket
  buffers; after an exception, a cancel and a DETACH too.
- **On Linux, kept no more than DuckDB keeps:** `linux_rss.py` over the loadable build, with and without
  `MALLOC_MMAP_THRESHOLD_`, differs by no more than the control does.
- **Under a small limit:** 099's tests (`memory_limit_in_flight.test`, `operator_memory_limit.test`) unchanged; a refused
  growth leaves the connection usable or closed, as D3 says.
- **No slower:** the hook adds nothing to an append (`hook_bench.cpp` over the built class); 099's A/B against main (narrow
  read, `varchar(max)`, `nvarchar(max)`, BCP), interleaved, within noise.
- **The tests that read a tag** (`mssql_backup_scan.test`: `EXTENSION` is 0 after a scan) check `ALLOCATOR` too, else they
  pass without checking. The DuckDB-free harnesses still link no DuckDB.
- The bytes on the wire are the same: the byte tests of the encoders.

## Risks

- **A buffer that outlives its instance** frees through a dead allocator. Holders: the connection's (closed by the
  catalog), the opened backup's (the ObjectCache's), a result stream's (the query's). ASan on Linux with a DETACH and a
  close in the middle of a read.
- **Contention.** Eight threads that only allocate pay about 1 us each time. Buffers keep their capacity, as now, so an
  allocation is rare; the A/B runs with eight threads too.
- **Statements that passed by not being counted** may now be refused under a tight limit. 099's floors stay (one row, one
  value).

## References

- Specs 099 (its D1, D4, D10), 085 D17, 100. Issue #536.
- duckdb-acl: specs 244, 245 and 246 (`OneAllocator`; `AclQuackBatchStream` over `BlockAllocator`).
- duckdb-tsql: `design/013-memory/mssql-extension-wire-buffer.md`.
