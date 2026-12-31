# The backup reader's benchmarks

None is run by CI: they are for a developer's machine, by hand. To see whether a change made the reader slower, or what an
operation costs, start with `make bench-backup`. The others answer narrower questions, and are what earlier work was
measured with.

## Speed by operation: `make bench-backup`

```bash
make bench-backup                                     # local files; the backups are made the first time (docker, 3 min)
make backup-oracle-build                              # a build with httpfs, which the next needs
make bench-backup-remote BENCH_DELAYS="20"            # the same over S3, 20 ms each way (0, 20 or 100, or several)

make bench-backup BENCH_ARGS="--suite depth"          # tables | chain | depth | scale | encrypted
make bench-backup BENCH_ARGS="--suite scale --threads 8"          # GB/s: 7 GB of tables, 15.5 GB of backups made the first time
make bench-backup BENCH_ARGS="--only 'attach' --repeats 5"
make bench-backup BENCH_ARGS="--duckdb /tmp/duckdb-main"          # that build against this one, run in turn
make bench-backup BENCH_ARGS="--against ~/.cache/mssql-backup-speed/local_20261226_160000.json"   # against an earlier run
```

Each run writes its numbers to a file of its own beside the backups (`local_<when>.json`, `remote_<delay>ms_<when>.json`).
In `BENCH_ARGS` a `$` is written `$$` (make).

| suite | what |
|---|---|
| `tables` | `mssql_backup_info`, ATTACH, the listing (nine tables; 3,000 tables; In-Memory); a million rows in a heap, a clustered table, ROW, PAGE, partitioned, columnstore, columnstore archive: every column and one; values off row; memory-optimized; no compression and ZSTD beside MS_XPRESS |
| `chain` | a full, two busy steps, a one-row step, a differential between: a table under recovery, with the differential, at a version; the changed tables and a table's changes of a step |
| `depth` | a full with 1, 4, 16 and 64 log backups, and the 64 with a differential after every 16th: ATTACH, the last version of a table changed never / once / at every step / a columnstore, the last step's changes, all steps' at once, and each step in turn, as an applier goes |
| `scale` | GB/s and rows a second: 7 GB in five tables (numbers, strings, a heap, a columnstore, values off row), each and all, with no compression, MS_XPRESS and ZSTD. Not in a run of all suites |
| `encrypted` | `scale`'s cases over nine backups of that one database: each container plain, encrypted (AES 256) and under TDE, by the committed test-only certificates. An answer that is not the plain backup's fails the run. 46 GB of backups made the first time. Not in a run of all suites either |

`speed.sh` makes the backups (`speed.sql`, `speed_depth.sql`), `speed_bench.py` measures, `speed_remote.sh` puts
`latency_lab.sh` around it. What a run says:

- **`cold`** is a statement's first run in a new process, **`warm`** the same statement again there. The file is in the
  operating system's cache, but for a first run after a reboot.
- **`http`, `reads`, `MB`** come from a run of their own on one thread. Locally they do not change from run to run: with
  another machine or a busy one, compare these, not the times. A time marked slower wants a second run; more bytes do not.
- A history's ATTACH is not in the time of what reads it: add `attach ...`.
- The lab delays, and does not limit how much a link carries: over a slow one add the MB divided by its speed.
  Its S3 server carried some 0.3 GB/s itself (2026-12-28): `scale` without
  compression says that at 0 and 20 ms, not the reader's speed.
- **`GB/s`** (`scale`) is a table's pages in SQL Server over the cold time. From the system's memory, it is the reader's own
  speed: a slower disk or link sets the pace instead.
- Every answer is compared, the warm one with the cold one and the two builds' with each other; one that differs fails the
  run. The first `--duckdb` is the older build, and what is marked is the second's.
- Read-ahead that needs more than one thread (the log tail's) does not run while reads are counted.
- The server's background tasks are off while the backups are made (`speed.sh`). Its ghost cleanup, for one, logs pages of
  tables no statement of the step changed, and the reader takes those for touched.

The full local run takes about 6 minutes, most of it `depth`'s steps in turn; `--suite tables` about one.
The last results: [2026-12-28](../../../specs/097-backup-targeted-reads/measured/2026-12-28-speed.md); `encrypted`:
[2026-12-31](../../../specs/097-backup-targeted-reads/measured/2026-12-31-encrypted-speed.md).

## The others

| what | question | results |
|---|---|---|
| `latency_lab.sh`, `delay_proxy.py` | an S3 server of its own behind 0 / 20 / 100 ms each way, for any of these | |
| `changes_bench.py`, `changes_summary.py` | every change function over every pair of a chain's versions: time, bytes per file, requests, what the reader says it skipped | spec 090, *C3's speed-ups* |
| `big_chain.sh`, `big_chain.sql` | a chain for it: a 185 MB full, 98 MB of logs, steps of every kind | the same |
| `initial_load.sh`, `.sql`, `.py` | a DuckLake's first load by `mssql_backup_apply`, against a scan and a Parquet `COPY` | [T13](../../../specs/089-backup-incremental-api/measured/T13-initial-load.md) |
| `../gen/bench_changes.sql` | changes against a whole scan: 10 million rows, 10 thousand to 1.1 million changed, an index rebuild, values off row | spec 085, tasks 24d and 25 |
| `test/bench/bench_backup_layout.py` | the open and a scan with the container's blocks searched and walked (`strict_layout`), over R2 or a directory | spec 097, *PR 1* |
| `specs/097-backup-targeted-reads/bench/many_tables_*.sql` | 20,000 tables of mixed sizes: the open and an import | spec 097, task 6 |
| `make bench-backup-xpress` | the MS_XPRESS decoder alone, MB/s | |

## What was measured before

The numbers are of their day and machine (an Apple M4 Max, 16 threads); each spec has the whole table.

| when | what | before | after |
|---|---|---|---|
| 097 PR 1 | open and scan 1M rows over R2, MS_XPRESS | 39.5 s, 150 MB | 6.4 s, 26 MB |
| 097 task 4 | the 10M-row table at 100 ms each way, read ahead | 5.64 s | 3.46 s |
| 097 task 5 | a log of 531 MB at 100 ms each way (`mssql_backup_transactions`) | 31.6 s | 4.8 s |
| 097 task 6 | the open of a database of 20,000 tables at 100 ms each way | 20.9 s | 4.7 s |
| 097 | the open of a plain backup at 100 ms each way | 5.03 s | 1.45 s |
| 090 C3 PR 2 | `table_changes`, 105 calls over the big chain, local | 94.5 s | 71.2 s |
| 090 C3 PR 3 | one `table_changes` call at 100 ms each way | 1.05 s | 0.30 s |
| 090 C3 PRs 4, 5 | `big` at version 2 at 100 ms each way | 23.3 s | 4.3 s |
| 089 task 13 | 7 GB into a new DuckLake, local | | 8.6 s |
