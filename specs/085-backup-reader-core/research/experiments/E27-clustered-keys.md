# E27 — a clustered key as undo reads it: every key form, and the index's order of every key type

**Question** (spec 090 PR 4a, 2026-12-10). Undo finds an open transaction's row by its clustered key. The key comes
from the row's image (an insert, a delete) or from element 2 of a `MODIFY_ROW` / `MODIFY_COLUMNS`. A row whose ghost is
gone is re-inserted in key order. E6 measured `int` / `bigint` keys only. Until this PR, every other key form made its
unit unrecoverable when a transaction open at LastLSN changed its rows: a uniquifier, a variable-length column, a
nullable column, a bit. These questions decide whether undo can read them:

- What does element 2 hold for each key form?
- Is a key read from a record the same as the one read from element 2?
- How do the catalog's rows mark a descending key column?
- In what order does the server keep each key type's stored bytes?

**Method** (2026-12-10, SQL Server 2022 16.0.4305.5, a throwaway container).

- **Tables.** Database `e27`, FULL recovery. Each key form got a table:

  | key form | table |
  |---|---|
  | `varchar` | `k_v` |
  | `int` and a uniquifier | `k_u` |
  | nullable `int` | `k_n` |
  | `(a ASC, b DESC)` | `k_d` |
  | nullable `varchar`, `int`, a uniquifier | `k_vu` |
  | `int` and a `bit` | `k_b` |
  | `(bit, int, bit)` | `k_b2` |
  | `(bit, varchar NULL, bit NULL)` and a uniquifier | `k_bv` |
  | `(tinyint, smallint, bit, int)` over columns defined in another order | `k_r` |

  Each table had a non-key column updated in a named transaction. `fn_dblog`'s `RowLog Contents 2` then gave element 2, and `DBCC PAGE` gave the row's record.
- **Order.** Each key type got a table clustered on it (`o_*`), 1,500 random distinct values plus edge values
  (negatives, zero, the type's ends, prefixes and trailing zero bytes). Its leaf pages were read in the leaf chain's
  order. The order of slots along the chain is the server's order, read from the stored bytes themselves. Every
  adjacent pair was checked against a candidate comparator of the stored bytes. The tables:
  - `uniqueidentifier`, `money`, `smallmoney`;
  - `decimal(9,2)`, `decimal(28,4)`, `numeric(38,0)`;
  - `float`, `real`;
  - `datetime`, `smalldatetime`, `date`, `time(7)`, `time(0)`, `datetime2(7)`, `datetime2(0)`, `datetimeoffset(7)`;
  - `binary(4)`, a non-unique `varbinary(8)`, `bit`, `hierarchyid`;
  - a nullable key `ASC` and `DESC`, and `(a ASC, b DESC)`.
- **Catalog.** `sysrscols` and `sysiscols` were read from a backup by the reader.
- **A ghost's slot** (below): the same deletes and inserts on 2019, 2022 and 2025.

## Element 2 is an index record of the key's columns

| table | element 2 | reading |
|---|---|---|
| `k_v` `'key-17'` | `36 0100 00 0100 0e00 6b65792d3137` | status 0x36 (index record, null bitmap, variable columns), no fixed column, 1 column, bitmap 00, 1 variable column ending at 14 |
| `k_u` key 2, uniquifier 1 | `36 02000000 0200 00 0100 1000 01000000` | the int, 2 columns, the uniquifier as the variable column |
| `k_u` key 1, uniquifier 0 | `36 01000000 0200 00 0100 1000 00000000` | **the uniquifier is stored as 4 bytes even when it is 0** |
| `k_n` NULL | `16 00000000 0100 01` | status 0x16 (no variable column), bitmap bit 0 |
| `k_d` (2, 12) | `16 02000000 0c000000 0200 00` | a descending column stored as it is |
| `k_vu` (NULL, 14, 0) | `36 0e000000 0300 01 0200 0e00 1200 00000000` | fixed columns first (the int), bitmap bit 0 the varchar's, then the variable ones in key order, the uniquifier last |
| `k_b2` (1, 7, 1) | `16 27 07000000 0300 00` | **the key's bit columns packed into one byte where the first falls**, in key order (bit 0, bit 1). The byte's other bits are not cleared (0x24 here) |
| `k_bv` (1, 's1', 1) | `36 27 0400 00 0200 0d00 1100 7331 00000000` | the same byte; the varchar and the uniquifier |
| `k_r` (2, 9, 1, 9) | `16 02 0900 01 09000000 0400 00` | **key order**, not the columns' order: tinyint, smallint, the bit's byte, int |

So element 2 holds:

- the key's fixed columns in key order, with bit columns packed into one byte as above;
- a u16 column count and a null bitmap, where bit i is the key's i-th column;
- a u16 variable-column count and the columns' end offsets;
- the variable columns in key order, the uniquifier last.

## A record's key is element 2's

The data record holds the key in its own layout. For a clustered index, the server lays the key's fixed columns out
first, in key order: `k_r`'s are at offsets 4, 5, 7 (bit 0) and 8. The uniquifier is the record's first variable
column, at `sysrscols` offset −1. A uniquifier of 0 is either left out (`k_u`: no variable columns at all) or stored as
an empty variable column (`k_vu`).

**A NULL key column's bytes are not zeros in a record.** `k_n`'s NULL row holds `06000000`, while its element 2 holds
`00000000`. So a key compares as these, per column in key order:

- a NULL flag;
- not NULL: a fixed column's bytes (a bit column's bit), a variable one's length and bytes, or the uniquifier's four
  bytes (0 when absent or empty).

All ten measured records gave the key their modify's element 2 gave: `test_backup_recovery`, the cases above.

## Descending: `sysrscols.status` 0x8

| table | column | `sysrscols.status` | `sysiscols.status` |
|---|---|---|---|
| `k_d` | `a1` ASC | 0x80 | 3 |
| `k_d` | `b1` DESC | 0x88 | 7 |
| `o_desc` | `b` DESC NULL | 0x8 | — |
| `o_ndesc` | `b` DESC NULL | 0x8 | — |

A uniquifier is 0x90 (0x10 with NOT NULL), its `ordkey` the key's last.

## The index's order of each key type

Every comparator below ordered every adjacent pair of its table's leaf chain, with no pair out of order:

| type | order of the stored bytes |
|---|---|
| tinyint, date, time(n), bit | unsigned little-endian |
| smallint, int, bigint, smallmoney | signed little-endian |
| money | a signed little-endian int64. The TDS form's two halves, high first, put 3 pairs out of order |
| decimal / numeric | the sign byte (0 negative, 1 positive), then the magnitude as unsigned little-endian, reversed for a negative |
| float, real | IEEE 754: a negative's bits reversed |
| datetime | the days (int32 at 4), then the 1/300 s ticks (u32 at 0) |
| smalldatetime | the days (u16 at 2), then the minutes (u16 at 0) |
| datetime2(n) | the date (the last 3 bytes), then the time (the first 3–5) |
| datetimeoffset(n) | its UTC instant: the date, then the time; the 2-byte offset after them takes no part |
| uniqueidentifier | bytes 10–15, 8–9, 6–7, 4–5, 0–3, each in stored order |
| binary(n) | bytes as they are |
| varbinary | bytes, the shorter value padded with zero bytes. 0x, 0x00 and 0x0000 are one key: their uniquifiers are one sequence (170, 171, 172, 173), as are 0x01, 0x0100 and 0x010000's (0–3). Taking the shorter value first put a pair out of order |
| hierarchyid | bytes (a prefix first, or padded: no pair tells them apart) |

NULL comes first ascending and last descending, which reverses the whole order: `o_nasc` NULL, −299 … 300;
`o_ndesc` 300 … −299, NULL.

Strings are not ordered here. A collation's order is not reproduced, so a string key's row re-inserted where its ghost
is gone stays unrecoverable by name (owner, 2026-12-10). So does `sql_variant`'s.

## A row that takes a ghost's slot is marked

The review of this PR asked what a re-insert does when its key equals a ghost's only under the collation. Example:
`DELETE 'b'` then `INSERT 'B'` under `Latin1_General_CI_AS`. Redo had matched a ghost by the key's bytes. To find out,
a case-insensitive `varchar` key and an `int` key each took deletes and inserts in named transactions, with trace flag
661 keeping the ghosts. The `INSERT_ROWS`' fixed parts were then compared. They differ in one field, **u16 @58: 0x0002
when the row takes the slot of a ghost of its key, 0 when it goes in before a ghost of another key**:

| transaction | the insert | @58 |
|---|---|---|
| `DELETE 'c'`, rolled back | the compensation, over its own ghost | 0x0002 |
| `DELETE 'e'` committed, then `INSERT 'E '` | over the ghost of `'e'`: a case and a trailing-space variant | 0x0002 |
| `INSERT 'h'` | before a live row | 0 |
| `DELETE 3; INSERT 3` (`int`) | over its ghost, the same bytes | 0x0002 |
| `DELETE 5; INSERT 4` (`int`) | before the ghost of 5 | 0 |
| `DELETE 'g'; INSERT 'G'` | over the ghost of `'g'` | 0x0002 |

The same on SQL Server 2019 (15.0.4500.2), 2022 and 2025 (17.0.5035.5). The server's page then holds `'B'` where the
ghost was: no ghost beside it. Redo going by the key's bytes put `'B'` in beside the ghost, and every later record of the
page a slot off. So redo follows the mark. Undo of a clustered insert makes the row a ghost, as the server's
compensation does, whether the insert was marked or not (review of #773: 2017's mark is not measured). A delete undone
after it then finds its ghost, by the same bytes. A ghost of a case variant is not found, and that table is named
unrecoverable (a unit test's case).

## What spec 090 PR 4a builds on it

- `RecoveryKeyColumn`, one per key column and the uniquifier among them, carries:
  - the column's place in a record (`offset`, length, null bit, bit position);
  - `descending` (status 0x8);
  - its order (the table above).
- `RecoveryKeyOf` reads a key from a record, `RecoveryIndexKey` from element 2. Both give the same string.
- `CompareRecoveryKeys` orders two keys:
  - a NULL first;
  - descending reversed;
  - a string's two different values refused by name.
- Redo of a clustered `INSERT_ROWS` follows the mark at @58. Undo of a clustered insert leaves a ghost.
- The fixture `undo_keys` (test/backup/gen/undo_keys.sql, committed as 2025's, made by test/data/backup/generate.sh)
  has 22 tables of every form above. One
  transaction is open across a full on all of them, with a split under way. On `k_varchar` and `k_char` it also
  deletes a row and inserts it again with its key.
  - **Before PR 4a**, ten of the 22 tables were read as copied: the variable-length, uniquifier, nullable, descending
    nullable, bit and mixed keys.
  - **After it**, all 22 are recovered.
  - **Checks.** All 22 equal the base backup row for row, in every local backup lane (default, by page, strict
    layout, read-ahead). On 2022 and 2025 they equal the full's RESTORE (`compare_rows.sh` RECOVERY). The set is run
    by default, so the oracle lane is to take it on 2017–2025; it has not run it yet.
- A row deleted and inserted again in another case (a case variant) is a unit test's case, not the fixture's. With
  the mark it is named unrecoverable; without one (a version that logs none) its re-insert would go in beside the
  ghost, so the lane's outcome would hang on the version (review of #773).
