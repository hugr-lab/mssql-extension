# PR 2 (#989): bounded reads

1.2M rows of 10 columns, median of 8 runs. Measured before the last review fixes, which do not touch the read path.

| packet size | main | PR 2 |
|---|---|---|
| default | 0.681 s | 0.674 s |
| 32767 | 0.685 s | 0.673 s |
