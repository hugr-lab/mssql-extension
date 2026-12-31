# Encrypted backups and TDE: the reader's speed, 2026-12-31

`make bench-backup BENCH_ARGS="--suite encrypted"` (test/backup/bench/README.md) on main at a8bc5e81: DuckDB 2.0.1, an Apple
M4 Max. One database of SQL Server 2025, 7.3 GB in five tables (what each holds: [2026-12-28](2026-12-28-speed.md)), backed up
nine times: in each of three containers plain, encrypted (`WITH ENCRYPTION`, AES 256), and from the same database under TDE
(AES 256). Every table's answer is the plain backup's.

GB/s are the tables' pages in SQL Server over the time of a new process, medians of three, of five for ZSTD at 16 threads. The
files are in the operating system's memory: a disk or a link sets the pace where it is slower.

| GB/s, 16 threads, all five tables | no compression | MS_XPRESS | ZSTD |
|---|---|---|---|
| plain | 9.48 | 3.36 | 5.11 |
| encrypted | 7.73 | 3.26 | 4.76 |
| TDE | 7.62 | 3.25 | 4.82 |

| GB/s, all five tables | none, 1 thread | 4 | 16 | MS_XPRESS, 1 thread | 4 | 16 | ZSTD, 1 thread | 4 | 16 |
|---|---|---|---|---|---|---|---|---|---|
| plain | 0.92 | 3.49 | 9.48 | 0.26 | 1.01 | 3.36 | 0.54 | 2.10 | 5.11 |
| encrypted | 0.76 | 2.93 | 7.73 | 0.26 | 1.03 | 3.26 | 0.50 | 1.95 | 4.76 |
| TDE | 0.79 | 2.99 | 7.62 | 0.27 | 1.02 | 3.25 | 0.50 | 1.89 | 4.82 |

One thread with MS_XPRESS and ZSTD: one run.

| GB/s, 16 threads | none: plain | encrypted | TDE | MS_XPRESS: plain | encrypted | TDE | ZSTD: plain | encrypted | TDE |
|---|---|---|---|---|---|---|---|---|---|
| `cci` | 5.70 | 4.27 | 4.63 | 1.92 | 1.89 | 1.92 | 2.62 | 2.27 | 2.28 |
| `docs` | 26.95 | 13.93 | 13.05 | 4.27 | 4.21 | 4.14 | 13.59 | 9.90 | 10.02 |
| `fact` | 5.49 | 4.94 | 4.98 | 2.88 | 2.79 | 2.62 | 3.61 | 3.17 | 3.54 |
| `heap_t` | 12.12 | 9.43 | 9.50 | 3.42 | 2.98 | 3.25 | 7.20 | 5.55 | 6.64 |
| `texts` | 15.02 | 11.42 | 11.50 | 3.94 | 3.78 | 3.80 | 5.37 | 4.81 | 5.15 |

- **Decryption costs 18 - 20% of the speed with no compression, 3% with MS_XPRESS, 6 - 7% with ZSTD** (all tables, 16
  threads). One table loses more or less than that: with no compression `docs`, 27 GB/s plain, is read half as
  fast, `fact` 9 - 10% slower.
- **Encryption of the backup and TDE cost the same** for all tables together, within the machine's own spread.
- The key costs an ATTACH 2 - 6 ms (7 - 15 ms plain, 9 - 19 ms with a key).
- The files are as large as the plain ones, within 0.1%: SQL Server compresses first and encrypts after, under TDE too.

Not measured: the same over S3. The lab's S3 server carries 0.3 GB/s, far below any number here, so decryption would not show.
The machine was not idle. ZSTD at 16 threads and no compression on one thread were measured again, all three forms of
each, and the tables have the second run: in the first, TDE with ZSTD made 2.85 GB/s (plain 5.61, encrypted 5.29), and encrypted
with no compression on one thread 0.42 (plain 0.79, TDE 0.71). One run of the three was as slow again there (0.36).

## Azure, the same day

The 096 lab: SQL Server 2025 on Windows (2 vCPU) writing `BACKUP TO URL`, stock DuckDB 2.0.1 on a machine of one core reading
over `az://`, one region.

- 1000 MB with no compression: written in 10.9 s; read whole in 28.4 s (512 requests, 1068 MB), some 38 MB/s; its tables listed
  in 1.4 s, a table of 10,000 rows read in 1.2 s (22 and 23 requests, 43 MB each).
- Page and block blobs, stripes, each compression, encrypted, TDE, a chain of four: every sum equal to the server's. Their
  speed was not measured: that database has 22,000 rows.
