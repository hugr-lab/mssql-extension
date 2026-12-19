# Files as base: the import from a kept backup chain (DQ-52)

Status: **decided in principle** (owner, 2026-12-03); the open points at the end are the owner's.
Revises spec 089 (its lake mode) and spec 090 (its lake mode; restore mode becomes the engine), and
gives mssql-ducklake 022–024 their model of a chain. Evidence: E25
([research/experiments/E25-log-chain.md](../085-backup-reader-core/research/experiments/E25-log-chain.md)).

## The decision

- **The chain is kept.** The importer can rely on every file from the last full to the last log
  backup being there (owner: the importer may require keeping the whole chain from the last full to
  the last `.trn`).
- **One lake snapshot per applied file** (full, differential or log backup). It holds the state
  `RESTORE … WITH RECOVERY` gives at that file's end. A point in time is a choice of snapshot; a log
  backup is a snapshot over the differential before it.
- **An import is the row changes between two chain points:** the lake's point P and the new file's
  point Q, both states recovered from the files.

This replaces R§6.2's "the lake is the base state; a file is applied without reading any earlier one"
for the import. That model is why log backups were phase 4 (R§8): a lake holds rows, not pages, so a
log record had nothing to apply to. With the files at hand every state is exact, and there are no
stale or pending pages to carry.

## A chain point's state

**State(X)** = the base of X, plus redo of the log backups from the base to X, minus undo of the
transactions open at X. The base is the full or differential with the highest LastLSN at or below X's on
X's recovery fork, and the path from it follows continuity (spec 090 D12, as C1 builds it). This is 090's
restore mode run over a chain.

- **What redo needs beyond 090 D2.** D2 covers seven row operations and the PFS byte on user tables'
  data and LOB pages, enough for a full's own tail. It ignores NC-index and interior pages,
  `MODIFY_HEADER`, allocation records and the delta records. A chain of log backups also needs
  (E25 §5):
  - **every page kind redone:** data, index, interior and LOB pages, with `MODIFY_HEADER`,
    `ROOT_CHANGE` and `INSYSXACT`. The redone state is read again by IAM chains, page headers and the
    catalog's root pointers. Which of these the scan truly reads is measured in the chain-mode task,
    and the rest may be skipped;
  - **the catalog's base tables:** DDL arrives only as their rows, through those same operations. The
    catalog model is read again from the redone pages, so no DDL decoder is needed, and 090's DDL
    guard goes;
  - **`FORMAT_PAGE` page images:** index builds and rebuilds under FULL recovery;
  - **allocation records:** `SET_BITS` on PFS / GAM / SGAM / IAM, `SET_FREE_SPACE`, IAM
    `FORMAT_PAGE`. TRUNCATE and DROP are deallocations only;
  - **a log backup's own data section:** under BULK_LOGGED, a `SELECT INTO` or a `TABLOCK` load is not
    in the log at all, only in the bulk-changed extents the log backup carries;
  - **ghosts carried across files:** `EXPUNGE_ROWS`, already in D2, removes in a later log backup the
    ghosts an earlier one left.
- **The watermark W(X)** = the lower of X's LastLSN and the first LSN of the oldest transaction open
  at X (E25 §4). A transaction undone in X that commits later leaves its pages at LSNs below X's end.
  A data backup's page copies, read without recovery, keep 089 need 2's `min(FirstLSN,
  CheckpointLSN)`.
- **Points inside a log backup** (STOPAT): spec 090 D12's C5 (owner, 2026-12-18), except in a log backup
  with bulk-logged data, which SQL Server restores only to its end. One snapshot per file needs neither.

## The import P → Q

The import is `mssql_backup_schema_changes` and `mssql_backup_table_changes` (DQ-47) run over two
recovered states.
- **The pages compared:** Q's pages written after W(P), plus the pages P's table listed and Q's no
  longer does.
- **The pairing:** with P's versions of those pages, by `_mssql_rid` (`LoneRows` pairs a row that left
  its page by its rid, partition by partition). A heap row whose rid changed (a REBUILD, a shrink) is a
  delete and an insert (DQ-47); 089's `rid_moves` pairs such rows by their values (corrected 2026-12-17:
  this said "by digest", which the code does not do).
- **Pages a table lists but never wrote** (a SWITCH IN; 089 need 12's change of owner) are not in
  that set. The listing covers them as it does today: `schema_changes` names the switch, and the
  table's rows come in as a reload.
- **Measured:** E25 §2 measured this between quiescent fulls and differentials, those with no open
  transaction. It was exact on all 42 table pairs of six transitions, four of them across a new
  full. W on recovered states rests on E25 §4.

**Within one base**, the redo yields both sides at once:
- redo to P;
- keep P's version of every page the redo writes past W(P) (copy-on-write);
- continue to Q.

The written set is the redo's own, so no LSN scan is needed.

**Across bases** (a new full or differential), Q's pages are compared by LSN against P's pages,
recovered from P's own chain. The reader already does this between two fulls.

**P's side comes from the files, not the lake** (E25 §3). The one exception is the fallback
comparison by key below. The page rule with the lake as P's side misses nothing, but every moved row
changes its `_mssql_page`. E25 counted all 22,000 rows of a rebuilt table, and 2,728 to 8,013 rows
a table from page splits. A lake holding locations would rewrite each of those rows for its location
alone. With P from the files, moves pair by `_mssql_rid` and cost the lake nothing. Nothing in the
lake is read except the importer's record of P, so an `accumulate` / `retain` table's archived rows
(DQ-49) need no marking.

## The chain's cases

| case | what the importer does |
|---|---|
| the next log backup | P → Q, a snapshot |
| a log backup missing (a hole) | Wait at the last continuous point. A differential or a full past the hole closes it: that file is Q, and P → Q is ordinary (P is recovered from its own files; the hole is after it). Log backups apply again from the one whose range holds that file's LastLSN |
| a differential | P → full + differential, a snapshot. When its LastLSN ≤ P, it is recorded as a closer base only |
| a new full, not copy-only | The new base. When the lake is behind it: P → full, a snapshot. When the lake is ahead: recorded only. It does not break the log chain (E25 §1), so log backups keep applying |
| a copy-only full | a state, usable as Q, never a differential's base; the log backups after it take it as their base when it is the nearest (spec 090 D12) |
| a copy-only log backup | a state at its end, usable as Q, never needed for continuity: its range overlaps the next regular log backup's |
| a history break (`history_break`: a restore, a new recovery fork) | P's chain does not reach Q. Q is compared with the lake by key (DQ-48's reload, with deletes in `mirror`), then Q is the base |
| P's files gone (retention not kept) | the same comparison by key |

**Chain check.** Log backups are ordered by continuity (FirstLSN = the previous LastLSN), not by
CheckpointLSN: a log backup's CheckpointLSN can equal its base's (E25 §1). 090's chain mode (its continuity
check) and 089's applier (its step 1, which replaced the chain check function, DQ-53) take this rule.

**What the importer must keep:**
- the files P's state needs: its base, and the log backups up to P;
- the files from Q's base on.

In steady state that is the last full, its last differential, and the log backups from that
differential on. While the lake waits at a hole, or has not yet reached a new full, it is also P's
older files.

## The lake (for mssql-ducklake 022–024)

- **One DuckLake transaction per applied file.** DDL comes first, then rows, in DQ-49's order. The
  snapshot's commit `extra_info` carries this JSON:
  - the kind and `is_copy_only`;
  - the backup set, family and recovery fork GUIDs;
  - the first, last, checkpoint and database-backup LSNs;
  - the differential base GUID and LSN;
  - the start and finish times;
  - the files;
  - the base (full and differential GUIDs);
  - the count of transactions undone at the point.
- **The imports table** (`__mssql_backup.imports`, as 090 already names it) has one row per file seen.
  - Its columns: identity, kind, LSNs, `as_of` (the backup's finish), role (`snapshot` /
    `base_only` / `waiting` / `skipped`), `snapshot_id`, `expired`.
  - A point in time goes through it to `AT (VERSION => n)`. DuckLake's own `AT (TIMESTAMP => …)`
    gives the import's commit time, not the source's.
- **Pruning** runs at each new full, by a policy. For example: every snapshot for N days, one a day for
  M weeks, the snapshot of each full for K months.
  - `ducklake_expire_snapshots` on the dropped snapshots, then `ducklake_cleanup_old_files`. Compaction
    (`ducklake_merge_adjacent_files`, `ducklake_rewrite_data_files`) stays DuckLake's own, on the lake's
    schedule (DQ-33; 089 § Retention).
  - The imports rows stay, marked `expired`.
  - Snapshot retention is independent of the backup files' retention.
- **DQ-49's modes are unchanged:** they act on the change listing. A keyless heap's row whose rid
  changed is a delete and an insert today, which in `accumulate` would duplicate it: 089's `rid_moves`
  reports it as an update, linked to its old rid, so the lake follows it (open point 1, decided by
  DQ-53).

## What changes in the specs

- **085 (fixes first):**
  - the backup kind from SCIN offset 87, since a log backup with bulk-logged data was read as a full
    (E25 §6), and names for contexts 0x07, 0x14 and 0x19: #723;
  - a page and an allocation unit only on records that change a page;
  - `table_changes` compares by values where the record layouts differ. Today a REBUILD after an
    `ALTER COLUMN` lists every row (E25 §2).
- **090:**
  - **restore mode first**, as planned: tasks 1–5 and 8–12, less their lake parts;
  - **then chain mode:**
    - log backups as input, with their bulk extents as a page store;
    - redo of every page kind, with catalog, page-image and allocation records;
    - the base selection and the continuity check;
    - a history that holds log backups as versions (today it leaves them out with a WARNING), so
      `AT (VERSION)`, the scan and the change listings reach every chain point;
    - W on every recovered state;
  - **dropped:** lake mode, and with it the dependency on 089's lake mode. That is D4, D5, tasks 6–7,
    the lake parts of tasks 2, 3, 8 and 10 (the pending-image serialisation, reflected records, the
    new `changed_pages` kinds, E6's lake cycles and the loaded-differential fixture), and acceptance
    3. Restore mode needs none of them.
- **089** (since revised as a whole, 2026-12-17, DQ-53: the change feed and its applier, in this
  extension; [spec](../089-backup-incremental-api/spec.md). The list below is what DQ-52 cut first):
  - **no longer needed:**
    - the lake-mode reader: PR 1 tasks 2–7 (base inputs, lake-mode liveness, `changed_pages`,
      `allocation`, the hybrid LOB walk), and needs 3–4 and 6–10 in their lake form;
    - task 1: 085 already reports `DECIMAL(25,0)` LSNs, and versions replace `since_lsn`;
  - **the chain check (task 8) stays**, with the rule for log backups;
  - **the export (PR 2, DQ-49's large inserts) stays, re-cut** over versions and the change
    listing. It was defined over `since_lsn` / `changed_pages`, and its attribution check goes with
    task 5;
  - **task 9's oracle lane** becomes chain mode's: E25's chain as a generated fixture, with RESTORE at
    every point.

**Estimates** (rough, to be costed in the specs):

| piece | estimate |
|---|---|
| 085 fixes | 1 d |
| 090 restore mode | 28 d (tasks 1–5) + ≈ 20 d (tasks 8–12, less their lake parts) |
| chain mode | ≈ 22–24 d; costed in spec 090 PR 5 at ≈ 28–29 d with C5 and C6 |
| 089 | from 41.5 d to ≈ 13.5 d (since revised whole: 68–71 d, DQ-53 and the reviews of #802) |

- **Chain mode:**
  - page store of a log backup: 1.5 d;
  - redo of every page kind, catalog, images and allocation: 8–10 d;
  - base selection and log versions in the history: 3 d;
  - P → Q over redo: 4 d;
  - oracle lane: 4 d;
  - measurement of what the scan reads: 1 d.
- **089:**
  - chain check: 1.5 d;
  - its rule for log backups: 1 d;
  - export, re-cut: ≈ 10 d;
  - docs: 1 d.

## Open points (the owner's)

1. **The delete path in the lake.** Decided (DQ-53, 089 D4): by key, `_mssql_rid` on keyless tables only,
   a moved row reported as an update.
   - With P from the files, `_mssql_page` is no longer what a delete needs (2026-11-05: DuckLake's
     DELETE by `_mssql_page`). A row is deleted by the table's key, or by `_mssql_rid` where there is
     no key.
   - A heap's `_mssql_rid` is stable for a forwarded row (the back pointer, 085 D8) and changes on a
     heap REBUILD.
   - Proposal: the listing reports a rid change of a keyless heap's row as a location-only update, so
     the lake follows it.
2. **The retention handshake.** 089 reports, per table, the oldest file its P needs
   (`mssql_backup_import_status`); who keeps it is still the owner's. Who holds P's older files until
   the lake passes them: the backup retention, the importer copying what it still needs, or the
   comparison by key as the fallback.
3. **Pruning defaults** (N, M, K).
4. **Points finer than a file** (STOPAT inside a log backup): decided (owner, 2026-12-18).
   `AT (TIMESTAMP => t)` stops at transaction commit time as STOPAT does, except inside a log backup
   with bulk-logged data: spec 090 D12, PR 5's C5. The lake's snapshots stay one per file.
