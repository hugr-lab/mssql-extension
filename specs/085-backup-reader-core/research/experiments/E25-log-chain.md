# E25 — a log chain read as files: fulls, differentials, log backups, a second full

**Question.** The owner's model of 2026-12-03 (DQ-52) has three parts:
- the importer keeps the chain from the last full to the last log backup;
- every applied file is a lake snapshot;
- an import is the row changes between two chain points P and Q, both states recovered from the
  files.

What does such a chain look like over a long window?
- Is it continuous across a new full?
- Which log operations would a redo of `.trn` files have to apply: DDL, bulk loads, TRUNCATE,
  rebuilds, page splits, ghost cleanup?
- Is the page rule exact across full → differential → full? The rule takes the pages written since P,
  plus the pages the table no longer lists.

**Method** (2026-12-03, SQL Server 2022 16.0.4230.2, the `mssql-t6` throwaway container).
- **Files.** The driver is `design/001-mssql-backup-reader/experiments/E25/e25.py`, not committed.
  Its outputs sit beside it as `analysis_*.txt`.
- **Database.** `e25`, in FULL recovery, starts with six tables:

  | table | form | rows |
  |---|---|---|
  | `t_heap` | heap | 20,000 |
  | `t_ck` | clustered | 20,000 |
  | `t_ck2` | two-column clustered key | 20,000 |
  | `t_lob` | `varchar(max)`, values of 10–30 KB off row | 200 |
  | `t_nu` | non-unique clustered index | 5,000 |
  | `t_row` | ROW-compressed | 10,000 |

  `t_new` exists from t2 to t3, and `t_bulk` from t3 on.
- **Backups.** Every backup is taken `COMPRESSION, CHECKSUM`. The chain:

| step | workload before it |
|---|---|
| `f1` full | the tables loaded |
| `t1` log | inserts, updates and deletes on `t_heap` and `t_ck`; updates and inserts on `t_ck2`; LOB values rewritten and `.WRITE`; inserts into `t_nu`; updates of `t_row`; a rolled-back delete of 940 rows |
| `t2` log | DDL: `CREATE TABLE t_new` + 1,500 rows; `ADD COLUMN c` and an update of it; `ALTER COLUMN v int → bigint` (size of data); `CREATE NONCLUSTERED INDEX`; `sp_rename t_row → t_row2` |
| `d1` differential | — |
| `t3` log | `TRUNCATE t_nu` + 3,000 rows; **BULK_LOGGED**: `SELECT … INTO t_bulk` (60,000 rows) and `INSERT … WITH (TABLOCK)` into it (30,000); back to FULL; a delete of 9,412 rows; `ALTER INDEX ALL … REBUILD` on `t_ck2`; `DROP TABLE t_new`; 2,500 updates of `t_row2` |
| `f2` full (not copy-only) | — |
| `t4` log | updates, LOB inserts and deletes; **a transaction open across the backup** (4,078 updates, 500 inserts, 2,444 deletes; it waits 25 s, t4 is taken 8 s in, so it commits before d2) |
| `d2` differential | — |
| `t5` log | updates, 1,000 inserts, 200 deletes |

- **The oracle.** For each point, `RESTORE … WITH NORECOVERY` along its path, then `WITH RECOVERY` at
  its end, and every table dumped to Parquet. The points:

  | point | restore path |
  |---|---|
  | f1, t1, t2 | f1, then the log backups up to the point |
  | d1 | f1 → d1 |
  | t3 | f1 → d1 → t3 |
  | f2 | f2 |
  | t4 | f2 → t4 |
  | t4 again, over the old base | f1 → d1 → t3 → t4 |
  | d2 | f2 → d2 |
  | t5 | f2 → d2 → t5 |
- **The reader:**
  - `mssql_backup_info` per file;
  - `mssql_backup_transaction_records` per file, classified by allocation unit through the catalogs
    of f1, f1 + d1, f2 and f2 + d2;
  - `ATTACH 'bak/*.bak' (TYPE mssql_backup, history true)`, with versions 1 f1, 2 f1 + d1, 3 f2 and
    4 f2 + d2;
  - over that history, `mssql_backup_table_changes` between versions, and scans
    `AT (VERSION => n)` with `_mssql_page` / `_mssql_page_lsn`.

**Result.**

1. **The chain is continuous across a full** (`analysis_chain.txt`, `analysis_guids.txt`).
   - Each log backup's FirstLSN is the previous one's LastLSN, t3 → t4 straight across f2.
   - A log backup's DatabaseBackupLSN is the CheckpointLSN of the latest full: t4's is f2's.
   - A differential's base LSN is its full's CheckpointLSN, and its base GUID is its full's backup set
     GUID.
   - f2's DatabaseBackupLSN is f1's CheckpointLSN.
   - t4 restored over f2 and t4 restored over f1 → d1 → t3 are the same state, all seven tables row
     for row.

   A non-copy-only full does not break the log chain; it is only a closer base. A log backup's
   CheckpointLSN can equal its base's (t4's is f2's, t5's is d2's). So ordering by CheckpointLSN
   (089's chain check, 090 D6) does not order log backups: their order is FirstLSN = the previous
   LastLSN.

2. **The page rule is exact across fulls and differentials** (`analysis_rule.txt`).
   - **Scope.** Six transitions — f1 → d1, d1 → f2, f2 → d2, f1 → f2, f1 → d2, d1 → d2 — over the
     seven tables Q holds: 42 pairs.
     - Four of the transitions cross the new full. There the reader reads every page of the newer
       state by LSN.
     - Five pairs have no table in P (`t_new` at d1, `t_bulk` in four), and they are all inserts. The
       dropped `t_new` is `schema_changes`' to report, not paired.
     - All four data backups are quiescent: consistent, no open transaction, FirstLSN = CheckpointLSN.
       So P's checkpoint on its page copies is its recovered state. Fuzzy copies and the watermark of
       a recovered state are not exercised here (E3 / E6, and 4 below).
   - **Result.** On every pair, P's rows, minus the listing's deletes and pre-images, plus its inserts
     and post-images, equal Q's rows exactly, and no delete names a row P lacks. That covers:
     - ADD COLUMN, a size-of-data ALTER COLUMN, a rename;
     - TRUNCATE + reload, a bulk-logged load, a rebuild;
     - a mass delete;
     - heap updates;
     - LOB rewrites.
   - **Noise:** changes beyond the minimal set, on two tables only.
     - **`t_ck2`, the `int → bigint` change:** 20,000 updates for 4,000 true ones (f1 → d1). Its
       16,000 equal-valued rows are rewritten in the lake anyway, since DQ-49 rewrites a column whose
       type changes.
     - **`t_ck2`, the REBUILD after it:** all 22,000 rows listed as updates with equal values
       (d1 → f2). Records are compared by bytes, and the rebuild drops the dropped column's bytes.
     - **`t_nu` after TRUNCATE + reload:** rows of a non-unique clustered index pair by uniquifier,
       1,036 changes more than the minimal set (d1 → f2) and 736 more (f1 → f2).

   Every other listing is the minimal change set.

3. **With the lake as P's side, the rule misses nothing, but moves cost the lake**
   (`analysis_pages.txt`).
   - **Method.** P's rows are taken by their `_mssql_page`, as a lake holds them, on two kinds of
     pages: those Q wrote since P's checkpoint, and those the table no longer lists. Q's rows come
     from the written pages.
   - **Result.** On all 42 pairs: zero missed deletes, inserts or updates.
   - **Cost.** This workload (`id % n`) writes every page, so both sides are the whole table. For
     d1 → f2 `t_ck` that is 21,647 P rows and 12,235 Q rows for 9,412 deletes.
   - **Moves.** Paired by key the result is exact again, but rows move with their values unchanged.
     Counted as same key, same values, another `_mssql_page`:
     - the REBUILD moves all 22,000 rows of `t_ck2`;
     - page splits from growing rows: 8,013 under the `int → bigint` change, 3,259 under `t_row`'s
       updates;
     - page splits from inserts into `t_nu`: 2,728;
     - LOB rows: 42 (f1 → d1).

     A lake holding locations would rewrite each of those rows for its location alone. With P's
     pages from the files, moves pair by `_mssql_rid` and cost the lake nothing.

4. **A transaction open at P moves P's watermark back** (`analysis_open_tx.txt`).
   - RESTORE of t4 undoes the open transaction (7,523 records, its first LSN 47000002515200001). The
     transaction committed before d2.
   - In d2, all 4,078 of its updates and all 500 of its inserts sit on pages whose LSN is **at or
     below t4's LastLSN** (the lowest 47000002696800482). Nothing touched those pages after the commit.
   - A watermark of LastLSN(P) loses them. The watermark of a recovered state P is the lower of its
     LastLSN and the first LSN of the oldest transaction open at P.
   - 089 need 2 (`min(FirstLSN, CheckpointLSN)`) is defined for data backups, whose FirstLSN already
     reaches back to the oldest open transaction. Applied to a log backup, it covers this case only
     because the transaction began inside t4. One open across two log backups begins before the later
     one's FirstLSN.

5. **What a log backup's redo must apply.**
   - **Counts.** 135,234 records over five log backups: t1 44,217, t2 49,850, t3 17,040, t4 22,227,
     t5 1,900.
   - **Where.** `analysis_census.txt` and `analysis_by_table.txt`. Both count `t_row` / `t_row2`'s
     records twice, because the rename gives its allocation unit two names.
   - **Row operations** on data, index and LOB pages:
     - `INSERT_ROWS`, `MODIFY_ROW`, `MODIFY_COLUMNS`, `INSYSXACT`, `DELETE_SPLIT`, `MODIFY_HEADER`,
       `ROOT_CHANGE`, `FORMAT_PAGE`;
     - `DELETE_ROWS`, as a ghost, on a heap, on `TEXT_MIX`, and in the clustered context without a
       ghost (3,712 of t3's 9,412 deletes);
     - `EXPUNGE_ROWS`, ghost cleanup, which lands in a later log backup. t4's 7,053 expunges on `t_ck`
       are t1's 1,353 committed deletes and 5,700 of t3's ghosted ones.
   - **Whole page images under FULL recovery:**
     - the rebuild of `t_ck2` is 77 `FORMAT_PAGE` records and no row operation;
     - `CREATE INDEX` is 48 more.
     - 18 more are in context `LCX_BULK_OPERATION_PAGE` (0x1d). *Corrected by spec 090 C0 (2026-12-18; review of
       #808):* they are not `CREATE INDEX`'s and carry no image. They are 88-byte `FORMAT_PAGE` records of
       `t_new`'s clustered unit, from t2's 1,500 `INSERT_ROWS`, each page's type then set to data or index by a
       `MODIFY_HEADER` at offset 1 (spec 090 D12).
   - **Allocation:**
     - `SET_BITS` on PFS / GAM / SGAM / IAM / DIFF_MAP, `SET_FREE_SPACE`, PFS `MODIFY_ROW`, IAM
       `FORMAT_PAGE`, `CLEAR_GAM_BITS`, `BULK_EXT_ALLOCATION`, `CREATE_ALLOCCHAIN`;
     - TRUNCATE and DROP TABLE are deallocations only: allocation records, no row operation;
     - the bulk loads mark their extents in the bulk-changed map: 79 `SET_BITS` under `LCX_ML_MAP`
       (context 0x19) in t3, and one `CLEAR_GAM_BITS` under it in t4. That map is how a log backup
       knows which extents to carry, and a redo of the data needs nothing from it.
   - **DDL is rows of the catalog's base tables**, changed through the same row operations on their
     pages, `ROOT_CHANGE` among them:
     - `sysschobjs`, `syscolpars`, `sysrscols`, `sysrowsets`, `sysallocunits`, `sysidxstats`;
     - `sysiscols`, `sysobjvalues`, `syssingleobjrefs`, `sysprufiles`,
       `plan_persist_context_settings`.

     A redo that applies row operations to catalog pages, then reads the catalog model again from the
     redone pages, needs no DDL decoder.
   - **BULK_LOGGED:**
     - the 90,000 rows `SELECT INTO` and `INSERT … WITH (TABLOCK)` wrote are one `FORMAT_PAGE` in the
       log;
     - their pages exist only in the log backup's own data section, the bulk-changed extents
       (HEADERONLY `HasBulkLoggedData`, Flags 0x1);
     - a redo of such a file takes those page images from the file;
     - SQL Server allows no STOPAT inside it, so its state exists only at its end. One snapshot per
       file is exactly that.
   - **Records that change no page:**
     - transaction control, `LOCK_XACT`, `MIGRATE_LOCKS`;
     - `HOBT_DELTA`, `HOBT_DDL`, `COUNT_DELTA`;
     - checkpoints, `SHRINK_NOOP`, `INVALIDATE_CACHE`, `BUF_WRITE`;
     - `FILE_HDR_MODIFY`, boot-page updates.

   A log backup holds no catalog of its own: names come from the base's catalog plus the redone
   catalog pages.

6. **Reader defects found.**
   - **A log backup with bulk-logged data is reported as a full.**
     - **Cause.** `ReadBackupSet` takes the kind from the SSET attributes and from whether an MSDA
       stream is present. t3's bulk extents are an MSDA stream.
     - **Effect.** `mssql_backup_info` says `full`, and a history ATTACH would order the file as a
       full. `mssql_backup_transaction_records` fails with "page 1:9 is live, and the backup carries
       no copy of it".
     - **Where the kind is.** The SCIN record carries it as `msdb.backupset.type`'s letter at offset
       87: `D` full, `I` differential, `L` log, and `F` / `G` / `P` / `Q` for the file and partial
       kinds. The HEADERONLY Flags sit at offset 8, with 0x1 for `HasBulkLoggedData`. The dumps of f1,
       t2, t3 and d1 are in `analysis_scin.txt`.
     - **Check.** Read with a local patch that takes the kind from that byte, t3 gives 17,040
       records.
   - **Page and allocation unit on records that change no page.**
     `mssql_backup_transaction_records` reports both anyway, for example `LOP_COMMIT_XACT` at
     "page 46357:9242316" (`analysis_page_on_commit.txt`).
   - Contexts 0x07, 0x14 and 0x19 have no name. `fn_dump_dblog` calls them `LCX_DIAGNOSTICS`,
     `LCX_BOOT_PAGE` and `LCX_ML_MAP` (named by #723, which fixes the kind too).

**Consequences** (DQ-52 and `specs/090-backup-tail-recovery/files-as-base.md`):
- **The import's P side comes from the files**, not the lake (3). The change listing between two
  recovered states is the import, as `mssql_backup_table_changes` already is for quiescent fulls and
  differentials (2).
- **A recovered state carries its watermark:** the oldest LSN an undone change holds (4).
- **Spec 090's restore mode, extended over log backups, is the engine:**
  - row redo on every page kind, the catalog's included;
  - allocation redo;
  - page images from `FORMAT_PAGE` records and from a log backup's bulk extents;
  - undo at the chain point (5).
- **Log backups need a chain check of their own:** continuity, not CheckpointLSN order (1).
- **The SCIN kind is a fix of its own**, before any log-chain work (6).
