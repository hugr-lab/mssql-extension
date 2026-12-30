# PR 3 (#988): text that is not valid UTF-8

From the pull request.

Old and new binary in turn, SQL Server 2022 in a container (x64 emulated on arm64). The 10M rows: 3 runs each for
the CTAS, 6 for the reads, median and range:

| | main | PR 3 |
|---|---|---|
| CTAS, 10M rows of mixed-script text | 34.2 s (33.8-36.1) | 34.2 s (34.1-34.2) |
| read of it, 4 columns | 9.65 s (8.9-10.7) | 9.51 s (8.8-10.9) |
| read of it, one nvarchar column | 3.16 s (3.12-3.23) | 3.19 s (3.10-3.80) |
| read of numbers and dates, 6 columns, 10M rows | 3.10 s (3.05-3.23) | 3.23 s (3.07-3.77) |
| 500 filtered reads by key | 0.47 s | 0.47 s |
| INSERT … VALUES, 50,000 rows | 0.80-0.84 s | 0.78-0.82 s |
| encoder only, 16 MB of valid SQL text | 7.7 ms | 7.7 ms |
| the same with one bad byte | 9.8 ms | 9.9 ms |
| the same with a bad byte in every 64 | 11.0 ms | 26.0 ms |

Length plus encode of 1 MB of ASCII with `0xE9` in it (arm64):

| | main | PR 3 |
|---|---|---|
| none | 0.08 ms | 0.08 ms |
| one | 1.03 ms | 0.10 ms |
| every 1024th byte | 1.09 ms | 0.15 ms |
| every 64th | 1.19 ms | 1.25 ms |
| every 2nd | 0.81 ms | 1.88 ms |
| all | 0.68 ms | 2.70 ms |

No change beyond the noise for valid text. Text dense with ill-formed bytes is 2 to 4 times slower than on main. The
INSERT was measured before the review fixes, which do not touch the path of valid text. The 10M rows are
`bench_codec_e2e.sh`'s data, but not run by that script, which cannot take the two binaries in turn.
