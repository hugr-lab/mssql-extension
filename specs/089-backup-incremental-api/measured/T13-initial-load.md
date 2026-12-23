# The initial load against a Parquet export (task 13, 2026-12-23)

**Question (D11, § Later versions).** Does DuckLake's writer limit the initial load of a large database, so that an
export of the versions to Parquet would be worth writing?

**Answer.** No. The whole backup, 7 GB of data, loaded in 8.6 s: 1.7 times a plain `COPY` of its rows into Parquet files
(1.5 to 2.6 times for a table alone). Where it was broken down (`fact`, `cci`), the rest is the sort by the clustered key
(D12) or `_mssql_rid` (D4), which an export into the same layout would need too, and, in the slower runs, a thread DuckDB
loses to waiting, there the larger part. The writer showed only for `docs`, large values off row.

**How.** `test/backup/bench/initial_load.sh` makes the backup (SQL Server 2022, five tables, a compressed full of 3,776
MB); `initial_load.py` runs each way in a process of its own, in turn, and prints medians. DuckDB 2.0.1, DuckLake
`08089b16`, an Apple M4 Max with 16 cores and 128 GB, a local SSD, other work running beside it. The backup was in the page
cache: a remote one is bound by its reads, which all three share.

- `scan`: every column read under recovery and hashed;
- `copy`: `COPY … TO` Parquet, unsorted, with no `_mssql_rid`: the least an export could cost;
- `apply`: `mssql_backup_apply` into a new lake.

Wall seconds, median of 5:

| table | rows | scan, 8 threads / 16 GB | copy | apply | scan, 4 threads / 4 GB | copy | apply |
|---|---|---|---|---|---|---|---|
| `fact` (clustered key, numbers and dates) | 30 M | 1.34 | 1.69 | 2.56 | 2.53 | 3.17 | 5.35 |
| `texts` (clustered key, strings) | 5 M | 0.74 | 1.02 | 1.54 | 1.40 | 1.92 | 2.92 |
| `heap_t` (no key) | 10 M | 0.63 | 0.85 | 1.36 | 1.26 | 1.67 | 2.57 |
| `cci` (clustered columnstore, no key) | 30 M | 0.95 | 1.27 | 1.98 | 1.14 | 1.42 | 2.88 |
| `docs` (16 KB off row a value) | 100 k | 0.69 | 0.86 | 2.25 | 1.26 | 1.50 | 3.43 |
| all five, one process | | 3.74 | 4.95 | 8.57 | 7.45 | 9.62 | 16.33 |

The files written are the same size within 5%, but for `cci`'s (788 MB against 633), whose lake table carries
`_mssql_rid`.

**Where the rest goes.** Plain statements with no applier, beside it; 4 threads, 4 GB, wall seconds, typical of 3 to 5 runs:

| | `fact` | `cci` |
|---|---|---|
| `COPY` / `CREATE TABLE lake.x AS`, the same columns | 3.2 / 3.1 | – / 1.4 |
| sorted too (an `INSERT` into a lake table `SORTED BY (id)`; `COPY … ORDER BY id` the same) | 3.9 | |
| `_mssql_rid` written too | | 2.0 |
| `mssql_backup_apply` | 3.9 to 4.2, or 5.3 to 5.4 | 2.2, or 2.8 |

- **DuckLake's writer** costs what `COPY` does for `fact`; for `docs` 1.9 s against 1.4 (one run each). `texts` and
  `heap_t` were not broken down.
- **The applier itself** adds 0 to 0.3 s to `fact` and about 0.2 s to `cci`, in the faster runs.
- **The slower mode is DuckDB's.** `mssql_backup_apply` runs its statements inside one call of its table function. When a
  worker thread takes that call, the thread that waits for the result finds no task and polls without sleeping
  (`BufferedData::Participate`, seen in a stack sample): 358 G instructions against 224 G for the same load, and one of the
  `threads` does no work. Which thread takes the call is chance; the medians of `fact` and `cci` above at 4 threads are of
  this mode. By its cause it is not the applier's alone, but no other function was measured.
- **Peak resident memory passes `memory_limit`** (4 GB) where rows are sorted into Parquet, by a plain
  `COPY … ORDER BY` (6.6 GB for `docs`, 4.4 for `fact`) as by the applier (6.5 and 4.6; 7.9 for all five). `docs` comes
  close unsorted (3.9). It is DuckDB's; what part of it is macOS's allocator keeping freed memory was not measured.
  `sorting := MAP {'dbo.docs': ''}` loads a table without the sort.
