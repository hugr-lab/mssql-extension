# Task 7: what 089 assumes of DuckLake, checked

## Setup

- **Versions.** Run on 2026-12-18 against stock DuckDB v2.0.1 (`8d78114e90`, the pin) with DuckLake
  `08089b16dc`. DuckLake comes from the extension repository, at the commit the duckdb submodule's
  `.github/config/extensions/ducklake.cmake` pins.
- **The lake.** Its metadata is a local DuckDB file. Two transactions are two connections of one
  database instance.
- **Storage modes.** Most cases run twice: with the rows in Parquet (`DATA_INLINING_ROW_LIMIT 0`) and
  with them inlined (`1000`). Three run in Parquet only: checks G, followups §3's compaction cases, and
  §4.
- **Scripts.** `t7_checks.py` (sections A–H), `t7_followups.py` (§1–6) and `t7_variant_tags.py`. Each
  prints its `*.out.txt`. To run, use `TZ=UTC python <script>` with the DuckDB 2.0.1 Python package;
  `T7_WORK` names the scratch directory.

In checks D, the number after each line counts the snapshots both commits made. Two cases made no
snapshot of B's and test nothing: a compaction of inlined rows, and a flush of none. Followups §3 has
the compactions that do rewrite.

## Results, and what they change in the spec

| Assumption | Result | Spec |
|---|---|---|
| D5: a type change DuckLake promotes needs no rewrite | **Accepted** (checks B), whether the rows are in Parquet or inlined; older snapshots keep the old type: <br>• an integer to a wider integer, to a wide enough decimal, or to a float; <br>• a decimal whose integer digits and scale both do not shrink (past 18 digits too), or a decimal to a float; <br>• `real` → `float`; `bit` → an integer; <br>• `DATE` → `TIMESTAMP` / `TIMESTAMP_NS` / `TIMESTAMPTZ`; <br>• `TIMESTAMP` → `TIMESTAMP_NS` / `TIMESTAMPTZ`. <br>**Refused**: <br>• a decimal change that loses integer digits (`(10,2)` → `(10,4)` or `(11,4)`); <br>• anything to or from a string or BLOB; <br>• a narrowing; <br>• `TIMESTAMP_NS` → `TIMESTAMP` or `TIMESTAMPTZ`. <br>**A promotion into `TIMESTAMPTZ` casts the old rows when read, in the reader's `TimeZone`.** One row read as three instants under UTC, New York and Tokyo (followups §1). SQL Server gives them +00:00. | D5: a change into `datetimeoffset` is rewritten |
| D3: `DELETE`, `UPDATE … SET _mssql_deleted_at`, and `MERGE … WHEN MATCHED AND … IS DISTINCT FROM` over inlined data | Correct on inlined, Parquet and mixed rows, in one snapshot. A row whose values are equal is not written. An archived row is not matched by a later `MERGE` on its key (checks C; followups §2) | confirmed |
| D13: two steps conflict through the `head` row | Two transactions that each update `head` conflict, rows in Parquet or inlined, and the loser's error carries `Transaction conflict - …` on its second line. Insert against insert into one table: both commit. A delete against an insert, or against a delete of rows of the same file: conflict (checks D; followups §3) | confirmed; cite `08089b16` |
| D13: what is retried | A step conflicts with: <br>• a concurrent `merge_adjacent_files` that rewrote a file it deletes from ("has compacted it", followups §3); <br>• a flush of a table it deletes inlined rows from (checks D; the check compares whole tables, `ducklake_transaction_state.cpp:313-319`); <br>• a partition `ALTER` or a `COMMENT` of a table it inserts into (checks D). <br>No conflict with a compaction of files it only inserts beside (followups §3), or with a table rename (checks D) | D13: what is retried |
| D13: foreign writes from the snapshot log | `ducklake_snapshots()`' `changes` keys differ from the metadata's `changes_made` names (`DL/functions/ducklake_snapshots.cpp:95-136`). Every ALTER, a partition, sort or comment change included, is `tables_altered`. A rename is `tables_created`. An option change makes no snapshot (checks H). **A flush of inlined data also lists `tables_deleted_from`**, because it writes inlined deletions out to delete files. `ducklake_table_changes` is empty over a flush, a `merge_adjacent` and a `rewrite_delete` (followups §6) | D13: a row write is confirmed by `ducklake_table_changes` |
| D6: a `geography` column's CRS | **Lost.** DuckLake stores the type as `geometry` (`DL/common/ducklake_types.cpp:202-203`), so a `GEOMETRY('OGC:CRS84')` column reads back as `GEOMETRY` and `ST_CRS` returns NULL (checks E; followups §4) | D6: the CRS goes to the registry |
| D6: VARIANT round-trips | Measured value by value and as one mixed column, as a sql_variant column is (`t7_variant_tags`). <br>**Refused**, the whole write, in a mixed column whether inlined or in Parquet: `TIMESTAMP_SEC`, `TIMESTAMP_MILIS`, `TIME_NANOS`, `TIMESTAMP_NANOS_TZ`, and a `UINT64` of 2^63 or more. A column of `TIMESTAMP_NANOS_TZ` alone is accepted in Parquet. <br>**Changed** in Parquet, written there or flushed, though no value changes: <br>• `UINT8` → `INT16`; <br>• `UINT64` → `INT64`; <br>• a decimal keeps its scale but not its precision: `(9,2)` 3.25 → `(3,2)`, `(19,4)` → `(38,4)`. <br>Inlined rows keep their tags until flushed. `DECIMAL(20,0)` holds 2^64−1. The other tags round-trip. `INTERVAL` and `HUGEINT` are refused too, but no sql_variant gives them (checks F) | D6: the profile retags; the lane compares VARIANT by value |
| D6: JSON round-trips | yes (checks F) | confirmed |
| DQ-28: an encrypted lake | D3's statements, `merge_adjacent_files` and a re-attach work, and the files end in `PARE`, encrypted Parquet (checks G) | DQ-28 closed |
