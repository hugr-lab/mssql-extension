# Backup reader: the spec series (drafts)

Status: **drafts**, 2026-11-05, for review. Numbers start at 085 (082 is reserved; 083 and 084
exist).

The design and every owner decision are in `research/RESEARCH.md` (R§n). The evidence is in
`research/research-*.md` and the experiments `research/experiments/E1`–`E7` (E7, partitioning, finished after
the first draft and is integrated: 085's partition model, 089's ownership rule (dropped with the lake
as base, DQ-52) and maintenance evidence). The importer that consumes this work was to be mssql-ducklake,
whose draft specs are 022–024 in
[hugr-lab/mssql-ducklake](https://github.com/hugr-lab/mssql-ducklake/tree/main/specs); since DQ-53 it is
089's applier, in this extension, and those specs are superseded.
The owner's decisions on both series' questions are in one list, [decisions.md](decisions.md)
(DQ-nn; each one decided or accepted).

Markers used in every spec: **(2025)** = verified on SQL Server 2025 RTM-CU8 only, the one build every
experiment ran on; **(unverified)** = inferred or never observed.

## The series

| spec | title | scope in one line | depends on | estimate | risk |
|---|---|---|---|---|---|
| [085](spec.md) | the core | MTF, `MSSQLBAK` (MS_XPRESS, ZSTD), stripes, several data files, page store with liveness, catalog with E7's partition model, FixedVar rows, LOBs and row-overflow, common types, the file functions with the opened-file cache, read-only ATTACH, DuckDB FileSystem I/O (ranged, asynchronous, parallel: D3a), `mssql_backup_info`, the fuzzy status, a differential overlay for browsing | 091's `src/codec/code_page/` (for PR 2) | 84.5–86.5 d, 15.5–17.5 wk (PR 2 in five PRs, 2a–2e) | low–medium (version drift) |
| [086](../086-backup-row-formats-and-types/spec.md) | row formats and types | ROW and PAGE compression, sparse, `xml`, the 2025 `json` spike (`sql_variant`, spatial, `hierarchyid`, `vector`: spec 093, both paths, 2026-11-13) | 085 | 25 d, 5 wk + `json` spike 1–2 wk | medium (ROW / PAGE known only through DbReader's facts); high for `json` |
| [087](../087-backup-encryption/spec.md) | encryption and TDE | the `mssql_backup_key` secret, selection by scope then thumbprint, encrypted containers, TDE pages | 085 | 16.5 d, 3–3.5 wk + E10 spike | low–medium; the TDE log tail is open |
| [088](../088-backup-columnstore/spec.md) | columnstore | E5's decoder in C++: segments, dictionaries, VLD, rowgroups, delete bitmaps, delta stores, archive | 085 (+ CD integers from 086 PR 1) | 37.5 d, 6–9 wk | medium (version drift) |
| [089](../089-backup-incremental-api/spec.md) | the change feed and its applier | **revised 2026-12-17 (DQ-53)**: the change feed completed (row changes over recovered states, clustered columnstore changes, changed tables, indexes and keys, rid moves) and `mssql_backup_apply`, which writes it into a DuckLake, one snapshot per source version, with DQ-49's modes; Iceberg later. Was: the lake-mode reader and the Parquet export (41.5 d) | 085, 088, 090 | 68–71 d | medium |
| [090](../090-backup-tail-recovery/spec.md) | tail recovery | redo and undo of a backup's own log tail, restore mode, and chain mode over log backups (planned, D12). Lake mode (pending pages with the allocation-first rule, stale pages with variant 1, the allocation images of the recovered state) was dropped by DQ-52 | 085 (089 until DQ-52) | 58.5 d, 10–12 wk | medium |

**Total ≈ 264–266 working days since 2026-11-13 (with 089 at its old 41.5 d; revised to 63–66 d on 2026-12-17, DQ-53, to 66–69 d after its review on #802, and to 68–71 d after its second: ≈ 290.5–295.5 d in all), about 53 weeks for one developer (274.5–276.5, 55 weeks, before 086's shared types moved to spec 093); about 37 weeks with two** (085's
84.5–86.5 days (79 before PR 2 was split in five, owner 2026-11-10), then track A's 89 days beside track B's 101, 089's docs day included; see below). The
`json` decoder (086 PR 6, ~3 d, only if E9 passes), the spikes E9 and E10, and spec 091 (SQL Server
code pages, generated tables and vectorized kernels), which 085 PR 2 needs, are outside the total;
E11 is 088 task 9, inside it. On 2026-11-13 10.5 days of 086 (its shared types) moved to spec 093,
which runs beside the series (31–41 d, both read paths); track B is about 90.5 days.

**What approving the series approves** (the review of #526, 2026-11-06): the design, not the
calendar. Building is decided per track: 085 with track A (085 → 089 PR 1 → 090; 84.5–86.5 + 89 working
days) as one commitment, and 086, 087 and 088 each as its own call. After 089 PR 1 mssql-ducklake
already imports quiet backups and refuses the rest by name, so stopping there leaves a working
product. (Track A has been 085 → 090 restore mode → 089 since DQ-52 and DQ-53, § Order and
dependencies.)

### Why this split (and where it departs from the suggested one)

The suggested split was kept, with these placements made explicit:

- **The log-tail reader is in 085**, because the fuzzy status needs it (blocks, sector parity, record
  headers, the transaction table); 090 adds the record contents and the engine. Otherwise 085 could not
  report the status the owner asked for.
- **Filter pushdown is out of 085's first cut.** DuckDB 2.0 makes a scan apply every filter it accepts
  (CLAUDE.md); 085 ships projection pushdown and measures filter pushdown with late materialisation
  before committing to it (088 revisits it for rowgroup elimination, where it pays most).
- **089 completes the change feed 085 PR 4c began** (DQ-52, DQ-53). It compares two versions read
  from the files, both recovered (`table_changes` past W(P), `changed_tables`), and 085 stays the
  restore-a-file reader. The first plan here (`since_lsn`, `mssql_backup_changed_pages` and the base
  state a lone differential needs) was dropped with the lake as base.
- **The Parquet export is deferred** (089 § Later versions). It was 089's second PR, for "Parquet first"
  (R§6.2): a writer keeping physical order, so that DuckLake's `DELETE` by `_mssql_page` read few files.
  The lake no longer has `_mssql_page`; 089's applier matches rows by key and loads through DuckLake's
  own writer (089 D4, D11). The export comes back only if 089 task 13's measurement of the initial load
  asks for it.
- **NCCI reading is dropped from 088**: the scan reads a table's base rowset, which an NCCI duplicates.

## Order and dependencies

```mermaid
flowchart LR
  c085[085 core] --> c090[090 restore mode]
  c090 --> c089a[089 PR 1a-1c: change feed]
  c089a --> c089b[089 PR 2: DuckLake applier]
  c089a --> c089d[089 PR 1d: columnstore row changes]
  c088 --> c089d
  c090 --> c090c[090 chain mode]
  c089a -.PR 1a: W, shared versions.-> c090c
  c090c -.log backups as versions.-> c089b
  c085 --> c086a[086 PR 1-2: ROW, PAGE]
  c085 --> c087[087 encryption, TDE]
  c086a --> c088[088 columnstore]
  c085 --> c088
  c086a --> c086b[086 PR 3-6: types, json]
  c086a -.ROW in recovery.-> c090
  c088 -.delta stores in recovery.-> c090
  c087 -.E10: TDE log.-> c090
  c091[091 code pages: tables, kernels] -.085 PR 2.-> c085
```

**Spec 091, before 085 PR 2**: 085 PR 2 (the catalog and the rows) needs spec 091's module
`src/codec/code_page/` merged. Spec 091 builds the code-page tables, the decode kernels and the
collation → code page table; 085 maps the on-disk CollationId onto 091's table and reuses its
tables, the double-byte ones included (085 D7, task 13; moved from 086 D9 by the owner, 2026-11-11:
a backup has no server to convert a varchar).

**Track A (the lake's critical path): 085 → 090 restore mode → 089 PR 1 → 089 PR 2, with 090's chain mode
beside 089** (DQ-52, DQ-53; it was 085 → 089 PR 1 → 090 before them). Once 089 PR 2 lands, the applier
mirrors fulls and differentials exactly, every table recovered; a table recovery cannot cover follows the
`unrecoverable` policy (the owner's "no dirt", 089 D2). Log backups join as versions with chain mode. A
step across a recovery fork (a restore) is not a change set: the history reads the fork ids (085 task 3),
and 089 D7 compares such a step by key.

**Track B (coverage): 086 PR 1–2 (ROW, PAGE) → 087 → 088 → 086 PR 3–6.** ROW and PAGE first
because real databases use them widely and 088 needs the CD integer decoder; then encryption (small);
then columnstore (required, owner); then the long tail of types. (It ended with 089's export before
DQ-53.)

With one developer, interleave (before DQ-52): 085, 089 PR 1, 086 PR 1–2, 090, 087, 088, 086 PR 3–6, 089
PR 2: 090 before 088 (R§10.4; DQ-03, accepted). With two, the tracks run side by side.

**Revised by the owner, 2026-11-19: coverage first, the import last.** The DuckLake import (089, then 090)
is built once the reader covers everything a backup holds, so it is not reworked for each format: 085
(PR 5 last) → 086 PR 2–4 (PAGE, sparse, `xml`) → 087 (encryption, TDE) → 088 (columnstore), spec 093's
types beside them → 089 → 090. The dependencies above still hold (088 needs 086 PR 1's CD integers, merged;
090 needed 089 until DQ-52, below).

**Revised again, 2026-12-03 and 2026-12-17 (DQ-52, DQ-53).** The files are the base, so 090 no longer
needs 089. 090's restore mode was built first (PR 1–4c, merged by 2026-12-17), and its chain mode comes
next. 089 is now the change feed and its applier. Its PR 1 (the feed, as four PRs since the review of #802)
and PR 2 (the DuckLake applier) do not wait for chain mode: on fulls and differentials the lake follows the differentials' cadence, and log
backups join as versions when chain mode lands.

Each PR merges before the next opens (no stacked PRs).

## Phase map: R§8 against this series

| R§8 phase | R§8 estimate | now | spec | what changed |
|---|---|---|---|---|
| 0: container, page store, catalog, FixedVar, LOB, common types, file functions, cache, ATTACH, fuzzy flags | 6–8 wk, low–med | 15.5–17.5 wk | 085 | 085 also takes phase 1's overlay, locators and parallel scan (~2 wk) and E7's partition model (2 d), and costs per spec the hardening, fuzz harnesses, CI oracle lane and docs R§9 lists but §8 did not cost; D3a's ranged, asynchronous I/O (+3.5 d) and D4a's index with E12 (+2.5 d); DQ-40's IAM chain (+1.5 d); DQ-41's search (+2.5 d); PR 2 split in five, the oracle lane first (+5.5–7.5 d) |
| 1: ROW / PAGE, sparse, `sql_variant`, xml, spatial, vector; overlay; locators; parallel scan | 5–6 wk, med | 7–8 wk + json spike | 086 | overlay / locators / parallel moved to 085; `hierarchyid` added (the double-byte code pages moved to 085 PR 2d); one oracle test per type |
| 1b: encryption and TDE | 1–2 wk, low–med (E4) | 3–3.5 wk + E10 | 087 | the secret type, the selection rule, CI fixtures; the TDE log tail found open |
| 1c: tail recovery | 9–12 wk, med (E3, E6) | 10–12 wk | 090 | about a week of it (the log reader) is in 085; guard extensions listed separately (ROW and PAGE 2–3, ADR / RCSI 3–4, DDL 1–2 wk) |
| 2: mssql-ducklake import | 3–4 wk, med | 68–71 d, ≈ 14 wk | 089 | the importer is 089's applier, in this extension since DQ-53, with the change feed it needs (mssql-ducklake 022–024, 18.5–23.5 wk, superseded) |
| 3: columnstore | 5–8 wk, med (E5) | 6–9 wk | 088 | E11 (columnstore in differentials) added, NCCI dropped |
| 4: log backups | 3–6 mo, high | 090's chain mode: spec 090 D12, ≈ 28–29 d with C5 and C6 (#808) | 090, 089 | log backups as versions of a history, recovered as one log (DQ-52); 089's applier takes them as it takes differentials. CDC stays out |
| 5: QAT_DEFLATE, 2025 `json` | open | `json`: 086's spike; QAT: none | 086 | QAT_DEFLATE is refused by name (read since spec 101 E9) |

## What mssql-ducklake consumes from each

The rows of 085–088 and 090 are the plan of 2026-11, with the lake as base (`_mssql_page`, LOB maps,
pending pages). Since DQ-52 and DQ-53 the importer is 089's applier, in this extension: its row says
what it uses, and the lake holds no `_mssql_page` or `_mssql_lob`.

| spec | functions and columns | what the importer does with them |
|---|---|---|
| 085 | `mssql_backup_info` (GUIDs, LSNs, dates, database, family and recovery-fork ids, compression, `consistent`); `mssql_backup_tables` (schemas, tables, columns with DuckDB types, AUs, partition counts, `partitioning` from E7, `fuzzy_status`); `mssql_backup_views`; `mssql_backup_scan` with `_mssql_rid`, `_mssql_page` and, from PR 3, the plain `_mssql_lob`: root bytes and node list (task 20, DQ-05) (and `max_memory`, `max_threads`, 085 D17); `mssql_backup_catalog` (the scan of a table of schema sys; `mssql_backup_tables` lists every table) | the DDL of a full import, the proposed partition and sort specs, the provenance tags and snapshot `extra_info`, views as text in `__mssql_backup.views`, the rows of a full import (v1, Parquet first in plain SQL: `COPY` of the scan to Parquet plus `ducklake_add_data_files`; the export of 089 PR 2 later), the LOB maps every lake carries from its first import, refusal of non-consistent tables until 090 |
| 086 | the same functions on compressed tables and the remaining types | real-world tables; `VARIANT` columns (not inlined); `FLOAT[n]` cast to `FLOAT[]` (DuckLake has no `ARRAY`) |
| 087 | the `mssql_backup_key` secret; `needs_key`, thumbprints in `mssql_backup_info` | nothing of its own: secrets apply to the file functions; a TDE backup's status is `unknown` until E10, so the importer refuses it until then (no dirt) |
| 088 | columnstore tables in the scan, a compressed row's rowgroup key in `_mssql_page`; rowgroups in `mssql_backup_tables`; ordered-CCI keys, for information | columnstore tables (no sort is proposed for an ordered CCI, DQ-25); rowgroups deleted by `_mssql_page`, delete-bitmap entries by `_mssql_page` and `_mssql_rid` (after E11) |
| 089 | revised (DQ-53): `mssql_backup_table_changes` / `_insertions` / `_deletions` over recovered states (`recovery :=`, past W(P)), with `rid_moves` / `_mssql_old_rid` and `_mssql_partition`; clustered columnstore row changes; `mssql_backup_changed_tables`; `mssql_backup_indexes` / `bk.indexes()` and the `table_key_changed` event; the LSNs and family GUID in `mssql_backup_snapshots`; the applier, `mssql_backup_apply` / `_apply_plan` / `_import_status`, `mssql_backup_lake_snapshot`, `mssql_backup_expire` | the importer itself, in this extension: one lake snapshot per source version, the schema changes as DDL by mode, rows matched by key (`_mssql_rid` on keyless tables only), DQ-49's modes and `keep_history`, reloads and breaks compared by key, the initial load through DuckLake's own writer. Was (the 2026-11-05 draft): the chain check, changed pages, allocation images, deletes by `_mssql_page`, the Parquet export |
| 090 | `recovery`, `loaded_diff`, `reflected_lsn` on the scan, the export, `changed_pages` and `mssql_backup_allocation` (the recovered state's allocation images); `fuzzy_status` after recovery; `mssql_backup_pending_pages`; `changed_pages` kinds `pending_*`, `stale` (reasons `baseless`, `skipped_transaction`, `lob`); `base/pending.parquet` | exact full imports of busy databases; the pending images and stale page set kept between files; healing by the next file, checked by the importer |

## Test corpus strategy

**T1 — two kinds of fixtures, with different jobs.**
- **Generated in CI** (the oracle lanes): the authority for every acceptance criterion. Generator
  T-SQL under `test/backup/gen/` (ported from `experiments/E1`–`E6`'s `sql/` and E6's `gen.py`) runs on
  a SQL Server container, the backups land on a host volume, RESTORE gives the truth. Reasons: the
  oracle needs a server anyway; workloads during a backup (E3, E6) and large sizes cannot be committed;
  new cumulative updates are picked up.
- **Small committed samples** (`test/data/backup/`): for the server-free lane (`make test`, every PR,
  every platform, Windows and macOS included, where the docker lane does not run), the fuzz seed
  corpora, and frozen regressions (a file that once broke the reader). Each sample carries its
  generator script, its HEADERONLY output and golden results captured from RESTORE at generation time
  (row count and a canonical SHA-256 per table, a few rows in full). Compressed backups are preferred
  (ZSTD shrank the probe 3.7×, X§2); at most 2 MB per sample and 16 MB in total, committed to the
  repository (DQ-36, accepted; a pinned test-data release asset was the alternative).

**T2 — the oracle is RESTORE + SELECT of the same file on the server that wrote it** (R§9). Two
comparisons:
- *canonical* (authoritative): one string per row computed on the server through `mssql_scan` (E3 /
  E6: `CONCAT_WS` of the values, hashes of fillers, `DATALENGTH` + SHA-1 of LOBs; E5: floats as IEEE
  hex, strings and binaries as bytes, dates in styles 23 / 120 / 121) against the same string built from
  the reader's rows; multisets per table;
- *typed* (a cross-check of the type map): the restored database attached as `TYPE mssql`, compared
  with `EXCEPT ALL` both ways. Both sides use one type map (085 D6), so a difference is a decoding bug,
  except where `TYPE mssql` reads lossily (time(7)'s 100 ns digit, datetime2(7) past 2262) or types
  differently (086 D2, until spec 093 makes both paths one); those columns rely on the canonical
  comparison.

Locators are checked against `%%physloc%%` (E1§3).

**T3 — version matrix**: the Linux images `2017-latest`, `2019-latest`, `2022-latest`, `2025-latest`,
each fixture gated by what its version supports (UTF-8 collations from 2019, ordered CCI from 2022,
ZSTD, `vector`, `json` on 2025). Pinned CU tags per PR run, plus a weekly `-latest` run to catch drift.
The lane starts SQL Server with `docker run -v <host dir>:/var/opt/mssql/backup` (not a service
container, so the directory's permissions can be set first: 2019+ images run as uid 10001). 2016 and
older (Windows-only images): best effort, through committed samples contributed with their generator
and HEADERONLY output; no CI.

**T4 — what is never committed**: anything from a real database; any backup made on an instance that
held other data (pad bodies are stale buffer memory: E2§7 found row data of the backed-up database in
26 of 35 files and could not rule out other databases); any key material except a test-only
certificate made for the samples (087).

**T5 — fuzz seeds** are cut from the committed samples: MTF headers, a block chain, single pages,
records, LOB trees, log blocks, columnstore blobs (E5's `blobs/` come from synthetic tables). Each
parser has its harness (listed per spec), DuckDB-free so ClusterFuzzLite runs it per PR.

**T6 — the experiments' own backups** (`experiments/E*/bak/`, up to 961 MB for E6) are research
material, not fixtures; their generator scripts are what is ported.

**T7 — scale**: a manual lane builds a ~100 GB database, backs it up to MinIO (S3), and checks 085's
open-pass and memory bounds.

## Conventions across the series

- **Names**: `backup`, never `bak` (owner). Internals in `src/backup/` (namespace
  `duckdb::mssql::backup`, no prefix), the catalog in `src/catalog/backup/` (namespace `duckdb`,
  `MSSQL` prefix: `MSSQLBackupCatalog`, `MSSQLBackupSchemaEntry`, `MSSQLBackupTableEntry`,
  `MSSQLBackupTransactionManager`), headers mirrored under `src/include/`. Source files
  `backup_<component>.cpp` (085 D16; DQ-37, accepted).
- **Code**: C++11-compatible (CLAUDE.md: no structured bindings; the ODR rule on Linux). DuckDB 2.0
  contracts: `DataChunk::SetChildCardinality`, `SetFallible()` on throwing scalar functions,
  `FlatVector::GetDataMutable` hoisted out of row loops, a scan applies every filter it accepts,
  table-function bind data serialises (else the common-subplan optimizer may merge two scans).
- **Parsers are DuckDB-free** over byte spans (085 D15), so their fuzz harnesses run per PR.
- **Resources** (085 D17): DuckDB's `memory_limit` and `threads` are the ceiling; whatever grows with
  the input is buffer-managed and spills; parallelism is `threads`, throttled by memory; a call's own
  `max_memory` and `max_threads` bound the reader's allocations and units. `max_memory` is split: half
  to DuckDB's operators (the importer's `operator_memory_limit`), half to the reader's and importer's
  reservations, of which the export's writers take half. A reservation that does not fit waits, and
  alone is refused by name; out of temp space a file is refused by name.
- **Functions** register through `mssql::RegisterDocumentedFunction`; their parameter names are API.
- **Settings** are `mssql_backup_*`.
- **Refusals name** the object, the feature and the SQL Server type; nothing undecodable becomes NULL.
- **Warnings** (fuzzy status, partial features) go to `duckdb_logs`, one line per table, never per row.
- **Docs** in every PR: README (user-facing), `DATAMODEL.md` (a backup-reader layer section with
  Mermaid diagrams), CLAUDE.md (functions, settings, layout), CHANGELOG.

## New experiments proposed by the series

| id | question | spec | timebox | state |
|---|---|---|---|---|
| E7 | partitioning in a backup | 085 (the partition model), 089 (ownership rule, dropped by DQ-52; maintenance evidence), mssql-ducklake 022 / 023 | — | **done** (`research/experiments/E7-partitioning.md`), integrated |
| E9 | the 2025 `json` binary, decoded and gated against `CAST(j AS nvarchar(max))` | 086 | 1–2 wk | planned |
| E10 | the log tail of a TDE backup | 087, 090 | 3–5 d | planned |
| E12 | does a full backup's first pass carry exactly the GAM-allocated extents, in order (so the open reads the allocation pages, not every page) | 085 (D4a, task 7) | 1.5 d | **done** (`research/experiments/E12-gam-rank.md`): yes for one media family, 56 of 56 fulls; not per family on a striped set |
| E13 | are passes ordered, and can a compressed backup's block be found without walking its chain (so a striped or compressed backup opens by search) | 085 (D4a, DQ-41, task 7a) | 1 d | **done** (`research/experiments/E13-ordered-passes-search.md`): 210 of 210 passes ascending; a container's block = one extent group; resync from any offset, 0 wrong in 3.6 M probes |
| E17 | where a later GAM interval puts its allocation pages | 085 (PR 2b, allocation) | — | **done** (`research/experiments/E17-gam-intervals.md`): GAM, SGAM, DCM, BCM at +0, +1, +6, +7 of the interval |
| E18 | does the boot page follow a rename, a level change and a restore under another name | 085 (PR 2b, the boot page check) | — | **done** (`research/experiments/E18-boot-page.md`): it does; the check passes |
| E19 | IAM chains across two files and after a file is removed | 085 (PR 2b, DQ-40) | — | **done** (`research/experiments/E19-iam-chains.md`): a page per (file, interval); not renumbered after a removal (chains start at 1); the removed file an SFIN record flagged 0x20 |
| E11 | columnstore in differentials (incl. a partitioned CCI's SPLIT / MERGE, a SWITCH with an OPEN delta store, rowgroup id reuse), and the tuple mover during a backup | 088, 089 | 3.5 d | planned |

(E8, the import commit cost, was not run, R§12.) R§12 lists E9–E11 as planned; E12 joined with 085 D4a, E13 with DQ-41 (2026-11-09), E17-E19 with PR 2b (2026-11-10).

## Decisions for the owner

The questions this series raised are merged with mssql-ducklake's into [decisions.md](decisions.md), one
deduplicated list ordered by impact, with the blocking ones marked. This series' fourteen map to:

| here | DECISIONS | here | DECISIONS |
|---|---|---|---|
| 1 fuzzy default for browsing | DQ-13 | 8 service-column types (decided: opaque values, `_mssql_page` hex `VARCHAR`) | DQ-02 |
| 2 minimum SQL Server version | DQ-04 | 9 lake state as Parquet side files | DQ-12 |
| 3 which base tables `mssql_backup_catalog` serves (all, since 2026-11-21) | DQ-11 | 10 LOB splice source | DQ-01 |
| 4 `backup_<component>.cpp` names | DQ-37 | 11 the export in mssql | DQ-18 |
| 5 `VARIANT` / `FLOAT[n]` | DQ-19 | 12 `recovery := true` for browsing | DQ-13 |
| 6 spatial Z / M, CRS | DQ-20 | 13 order of 088 / 090, guard order | DQ-03 |
| 7 `key_secret` override | DQ-29 | 14 committed samples or a release asset | DQ-36 |

The consistency pass added DQ-05 (085 PR 3 carries the plain `_mssql_lob`, so a lake born before 089 has
its LOB maps), DQ-06 (an unhealed stale page is a named error), DQ-07 (a columnstore table under load
refuses the file; superseded 2026-11-28: read the utmost, the importer judges), all accepted, and the shape questions of DQ-02. The owner's 2026-11-05 decision to
follow DuckLake's rules for partitioning and file layout is recorded there as DQ-10 (decided).

## Not in this series

CDC (R§8 phase 4; its log backups are 090's chain mode since DQ-52); QAT_DEFLATE; mssql-ducklake's import
specs (superseded by 089's applier, DQ-53); changes to the live `TYPE mssql` catalog's type map; forensic
recovery of deleted or pad data (the reader returns what RESTORE returns); writing backups.
