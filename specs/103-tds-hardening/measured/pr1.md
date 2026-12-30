# PR 1 (#984): D1, D2, D3, D9

Median of 8 runs.

| | main | PR 1 |
|---|---|---|
| staged: int, float, money, datetime; 1.5M rows | 0.394 s | 0.390 s |
| staged: nvarchar(40), 1.5M rows | 0.295 s | 0.293 s |
| per value: composite rowid, 1.5M rows | 0.253 s | 0.252 s |
| per value: INSERT ... RETURNING, 20,000 rows | 0.113 s | 0.115 s |

D3's compare per value does not show above the noise.
