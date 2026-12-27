# Spec 101: every correct backup reads -- the file forms refused today

Status: **part 1 implemented**, 2026-12-18 (§ Part 1 as built); what is left to read: § Plan (2026-12-23); parts 4 and 5 built 2026-12-19; part 3 waits for a
Windows sample; part 2 measured 2026-12-21 (E4), its steps A and B built (§ Part 2 ... as built).
Draft of 2026-12-18. The work was handed to the 097 session by the 090 session's owner while spec 090 does chain
mode's C2a. The owner chose all five parts on 2026-12-18. Amends spec 085 (the `position` parameter, "What is
refused"; marked there) and spec 090 D12's history. Markers as in 085.

## Problem

`website/docs/reading/backups.md` ("What is refused") lists the forms of a correct backup that the reader refuses
by name. These are not damaged or partial backups. They are forms SQL Server writes in ordinary use:

1. **A file holding several backup sets.** `BACKUP … WITH NOINIT`, the default for a file that exists, appends a
   set; maintenance plans and many scripts do this. A plain file of more than one set is refused, even at
   `position = 1`, and any `position` other than 1 is refused.
   - A compressed file of several sets is **not** refused. It is read as its first set with no word of the others,
     and a history over it has its first set only (E1). The docs say otherwise.
2. **A database with FILESTREAM, full-text or In-Memory OLTP files** in its file list. The whole backup is
   refused, naming the file id, though its disk-based tables are all there.
   *E4: an In-Memory OLTP database's backups failed earlier, in the MTF walk at the container's PH6S block; part 2
   step A reads them.*
3. **QAT_DEFLATE** (SQL Server 2022+, `COMPRESSION (ALGORITHM = QAT_DEFLATE)`). It needs no QAT hardware: software
   mode works. It is refused, naming the container's flag word.
4. **A striped set's log tail.** Its families split the tail in units that do not follow the log's blocks (spec 090
   D11, *Storage forms*, measured 2026-12-06). Only the first family's streams are read, so a striped tail is
   refused: no recovery and no fuzzy status.
5. **A TDE database's log** (spec 087 D9, E10). Its blocks are encrypted under the DEK, so recovery and log
   backups of a TDE database are refused.

## E1 -- several sets in one file (2026-12-18, SQL Server 2022, 16.0.4305.5)

Measured on a throwaway container (BLOCKSIZE 4 KB, the disk default). The sets were written with NOINIT in this
order:
- **Plain media:** full, differential, log, full, then a full of *another database*.
- **Compressed media (MS_XPRESS):** full, differential, log.
- **`COMPRESSION (ALGORITHM = MS_XPRESS)`:** full, differential.
- **Striped media (two families):** full, differential.

Results:
- **The set's number.** RESTORE HEADERONLY's `Position` is the set's MTF data set number, u16 at +62 of its SSET.
  The sets are numbered 1..n in file order.
- **Plain media.** The file is TAPE, a head SFMB (block 1), then for each set: SSET … its streams, an SFMB, its ESET
  blocks, an SFMB. Set *k*'s SSET is one block after filemark 2k-2 (the head's for k = 1), and its data ends at
  filemark 2k-1.
- **The filemark list.** Each SFMB lists every filemark before it, latest first: u32 *used* at +56, the entries
  from +60's offset. The file's last block is an SFMB listing all of them, 2n of them for n sets. So one read of
  the last block places every set.
- **Containers.** A container has the header block, the head SFMB, then for each set its own whole container body:
  - its chain, starting with a compressed block (0x21) one block after filemark 2k-2;
  - its seek index and the 16-byte tail record (u16 1, u16 1, the entry count -- 3 for a data set, 1 for a log
    set --, the distance);
  - its tail SFMB (filemark 2k-1);
  - its ESET in a block of its own (0x21);
  - an SFMB.

  Each set's body is laid out exactly as a container of one set. The media label is in the header block, one for
  all sets. The last block lists every filemark, as in plain media.
- **Striped media.** Every family holds every set in the same layout.
- **What SQL Server refuses to append:**
  - a compressed set to uncompressed media, and the reverse (3098: "the media was formatted with an incompatible
    structure");
  - any set to an encrypted media set, and an encrypted set to any media (3095). An encrypted media set holds one
    set.

  So a file's sets share their compression; only one encrypted set exists per file.
- **Another database** can be appended to plain media.
- **BackupSize** (HEADERONLY's, measured as the reader computes it): the media's head filemark is the first set's
  alone. A plain set's is MSLS − SSET, plus one filemark for the first set (085's MSLS − filemark, its SSET two
  filemarks in); a container set's is its MSLS offset in its own data set, plus one filemark for the first. A later
  set computed as the first is one block too large (seen on every later set of every form). The head filemark is left
  out of the first set's too when the backup is made WITH INIT over files that are there, without FORMAT: the media's
  header is kept, and every family's filemark is missing from the number (2022; plain, compressed, CHECKSUM, COPY_ONLY,
  differential, log, two files, a BLOCKSIZE of 64 KB, a small backup over a larger one). The server refuses INIT over a
  media set of another file count (3231) and one with a file missing (3258), so it is all or none.
- **HEADERONLY / FILELISTONLY `WITH FILE = n`** list set *n* alone; without it HEADERONLY lists every set. LABELONLY
  is the media's.
- **A full list keeps the latest filemarks** (measured after the review, 2022: 260 log backups in one file). An SFMB
  has room for 503 entries at 4 KB (u32 at +52, `(4096 − 72) / 8`); 260 sets make 520 filemarks, and the last SFMB
  lists the latest 503, the head not among them. The oldest it keeps is an SFMB, which lists the ones before it.
- **Today's reads:**
  - A plain file of six sets is refused (`FindAll("SSET").size() > 1`).
  - A container of three sets reads as its first set. `LocateFilemarks` expects the last SFMB to list two
    filemarks (`used == 2`). With six it falls back to the head SFMB's walk, which stops at the first set's chain.
  - A striped file of two sets is refused.

## Decisions (part 1)

- **D1 -- a backup is its files and a position.** `position` (INTEGER, default 1) names the n-th set of every
  family file.
  - It is a parameter of every function that takes backup files:
    - `mssql_backup_info`, `_schemas`, `_tables`, `_views`, `_columns`, `_catalog`, `_scan`;
    - `mssql_backup_transactions`, `_transaction_records`, `_schema_changes`, `_table_changes` over a path;
    - `ATTACH … (TYPE mssql_backup, position n)`.
  - Position 1 of a file of several sets reads its first set: no refusal. *Amended by oluies's review of #815, the
    owner's (c), 2026-12-18:* with no `position :=` named, a file of several sets WARNs once per query (its count,
    and that the first is read as RESTORE's FILE = 1 is), and `mssql_backup_info` gains `backup_sets`, the count.
    An explicit `position := 1`, an ATTACH's `position` option and a history's versions do not WARN.
  - A position past the last set is refused by name, naming how many sets the file holds. So is a position below 1.
- **D2 -- the sets located from the filemark list.** One read of the file's last block, the SFMB naming every
  filemark, places every set: set *k* runs from one block after filemark 2k-2 to filemark 2k-1. Only the set read
  is walked, as one set's file is today. A container's set *k* is located and opened as a container of one set:
  its chain from its tail record, DQ-41 / spec 097's resync, its seek index.
  - **A full list** (its entries fill its room) that does not reach the head is followed back: the oldest SFMB it
    keeps lists the ones before it, one block read per ~250 sets, until the head (the review of part 1; E1's 260
    sets). A list short of the head that is not full is no list.
  - **No list in the last block** (a file cut short, or one still being written), or a list that does not ascend,
    lies off the block boundaries or past the last block: a plain file is walked from its start as far as its blocks
    read, and set *k* taken by its *k*-th SSET once the walk reached its closing SFMB (two SFMBs a set after the
    head's); a set cut short is not one of its sets, and a position in it is refused by name (oluies's review of
    #815: a log backup being appended to a NOINIT `.trn` must not drop the whole file from a history). A container is
    read at position 1 only, from its head as before, and a later position is refused by name. A history names the
    sets it could not place in its WARNING and reads the file again on refresh. A file cut at a set's end (its last
    block that set's closing SFMB) has a list, of the sets before the cut.
  - The set found is checked: its SSET's data set number (u16 at +62) must be its position.
- **D3 -- a differential in a file of several sets: both ways (owner, 2026-12-18; DQ-1 (c)).** `diff_position`
  (INTEGER, default 1) stands beside `diff :=` wherever `diff :=` is taken: the scan, the listings and ATTACH. A
  history (`ATTACH … (history true)`, `AT (VERSION => n)`) picks a base and its differential by itself, whichever
  files and positions they are in.
- **D4 -- the history takes each set as its own backup.**
  - `HistoryFamily` and `HistoryBackup` gain the set's position, and one file can be several of the history's
    backups.
  - A set of another database is left out by today's rule (`a backup of another database`), named as `path
    (position k)`.
  - `mssql_backup_snapshots` gives each version's positions beside its files: `full_position`, `diff_position`,
    `log_positions` (one beside each of `log_files`).
  - The refresh reads a file again when its size or version tag changed. An appended set changes both, so the
    refresh locates its sets again. *Amended by the follow-up of #815 (oluies's review, (4)):* a set read before
    is kept when its SSET, read where the file now places it, carries the backup set GUID it had; only the others
    are opened.
- **D5 -- the opened-file cache.** An opened backup's key is its files and its position. Two positions of one file
  are two entries; they share DuckDB's file handles and its external file cache, nothing of ours.
- **D6 -- nothing else changes.** A set's pages, log tail, recovery and columnstore are read as a file of one set's
  are: every offset in a layout is absolute, and the set's layout holds only its own blocks.

## Part 1 as built (2026-12-18)

- **Where.**
  - `backup_mtf`: `LocateMtfSets` (the last block's list), `WalkMtfSet` (TAPE, the head SFMB, then the set's own
    blocks), `DataSetNumber`.
  - `backup_container`: `LocateFilemarks(…, position)`, `ContainerFilemarks::sets`.
  - `backup_opened`: `OpenedHeaders::position`, `OpenedFamily::sets`, `CacheKey(…, position)`; `BackupAt::position` /
    `diff_position`, parsed by `BackupAtOf`; `ReadBackupHistory` opens every set of a file.
  - `backup_history`: `HistoryFamily::position`, `HistoryBackup::position`, `BackupSetName`.
  - The parameters: `AddLayoutParameter` adds `position`, `AddDiffParameter` adds `diff_position`. The change
    listings carry them (`OpenTwoStates`), with `diff :=` only.
  - ATTACH: the `position` and `diff_position` options, not beside `history`.
  - Spec 090 C2a's log versions (rebased onto it, 2026-12-19): a `LogSteps` entry is a log backup's paths and its
    position (`LogStep`), so `OpenLogOver` opens each step at its set (`ReadBackupHeaders`, `CacheKey`) and a log
    version's path can run through one `.trn` that NOINIT appends every log backup to.
  - `backup_set`: BackupSize by E1's rule.
  - The two refusals that read "not supported yet" (`backup_opened`, `backup_page_index`) are gone.
- **The review of part 1** (a fresh-context review, 2026-12-18; single-set files found to read as before):
  - A full filemark list followed back (D2, measured on 260 sets: every position checked, 1, 2, 9, 250, 259 and 260,
    against msdb's `backupset`); the fixture `sets_many` (260 log backups, not committed) in the lane.
  - A container whose last block lists no filemarks: its later sets are named in the history's WARNING, not dropped
    silently (`OpenedFamily::sets_known`, `ContainerFilemarks::listed`); a file not read whole is read again by a
    refresh (`HistoryFamily::whole_file`).
  - `position :=` / `diff_position :=` beside an attached backup's name, and `diff_position` with no `diff`, refused
    by name (they were ignored); a log version's refusal names its set by position.
- **oluies's review of #815:**
  - (1) A plain file with no list read up to its last whole set (D2), as the docs said; it was walked whole and failed
    at a set being appended.
  - (5) A list counts as full only when it fills its block (room = `(block − 72) / 8`, every entry used), so a
    crafted SFMB claiming a room of 1 cannot make every block a hop; the lists are joined once.
  - (6) The CHANGELOG's fix under `### Fixed`.
  - (2) An unnamed position over a file of several sets: both a WARNING and `backup_sets` (owner, 2026-12-18; D1).
  - (3) A history's set count when set 1 does not read, and (4) locating the list once per file and reusing a grown
    file's sets on refresh: a separate PR after this one (owner, 2026-12-18).
- **oluies's re-review of #815** (approved 2026-12-19; folded into the rebase onto C2a):
  - A plain file of one whole set, cut while a second set's SSET block is not whole yet (the first NOINIT append):
    its first set reads, as a file of several sets cut short does. It was refused as a whole, with the walk's error.
  - `backup_sets` is NULL when the count is not known: the file's last block lists no filemarks and a set may follow
    those read. It was the sets read, 1 for a container. A plain file of one set walked to its end with no closing
    SFMB reads as before, its count known: a second set's SSET would follow a closing SFMB.
  - A list counts as full only at +72, the measured start of its entries, so a crafted list starting at the block's
    last entry cannot make every block a hop.
  - `backup_sets` as `mssql_backup_info`'s second column, under `### Changed`.
  - Tests: files cut inside the second set's SSET block (512 bytes into its 1 KB), before the third set's closing SFMB
    and just after the fourth's SSET block (C++); a history and an ATTACH over cut files, made by the test from
    `sets_plain.bak` (SQL).
- **Refused by name:**
  - a position past the sets (naming their count) or below 1;
  - `position :=` / `diff_position :=` beside an attached backup's name; `diff_position` (or the ATTACH option)
    without `diff`;
  - `position :=` / `diff_position :=` beside `version :=` / `as_of :=` or `start_version` / `end_version`;
  - the ATTACH options beside `history`.
- **Measured.**
  - E1's 2022 files:
    - every set's HEADERONLY fields;
    - the rows of every set and pair (counts as the database had them).
  - The fixture `sets`, generated on 2025 and committed:
    - `compare_info.py`: 11 sets, 759 fields, 0 differences;
    - `compare_rows.sh`: 20 sets equal to `RESTORE … WITH FILE = n`, 0 differences. These are the fulls (one of
      another database, ZSTD among them), four full + differential pairs of one file, and every set's log against
      `fn_dump_dblog(…, n, …)`: two log backups of 1,173 and 705 records.
  - The SQL suite passes under both layouts and under read-ahead. The C++ suite (111 binaries) passes. The MTF and
    container fuzz corpora replay.
- **The lane.**
  - `generate.sh`'s positions.txt, and `compare_info.py`, `compare_rows.sh` / `.py`, `compare_catalog.py` and
    `compare_remote.py` read it.
  - `compare_rows.sh`'s `QUIET_SETS` / `OVERLAYS_SETS` on every version, and `sets_zstd_*` on 2025.
  - `sets_many` (260 log backups, not committed): sets 1, 9 (straddling the hop) and 260 by `compare_info.py` and
    their logs by `compare_rows.sh`, measured on 2025: 207 fields, 0 differences; 71, 19 and 19 records equal to
    `fn_dump_dblog`.
  - The oracle lane runs it on 2017-2022 on the PR.

## Follow-up of part 1 -- oluies's findings 3 and 4 on #815 (as built, 2026-12-19)

- **(3) A history's count of a file's sets is the file's.** It came from the first set's open, so a first set that
  did not read -- a damaged block -- left the count at 1 and the sets after it untried, and a history over that
  file alone found no full backup. The sets are located before any set is read (`LocateFamilySets`), and each set
  that does not read is left out by its own name, the others read. That takes the filemark list a finished file ends
  with: a file with none (cut short, or a set still being appended) is walked from its start as far as its blocks
  read, so there a set whose blocks do not read still hides the sets after it, until a refresh finds the file whole.
- **(4) A file's sets are located once, and a refresh keeps what it read.**
  - `MtfFileSets` (`LocateMtfFileSets`): a plain file's TAPE and its list's bounds, or, with no list, its walk and
    its SSETs. `WalkMtfSet(file, sets, position)` walks set `position` from them; with no list each position walked
    the whole file again.
  - A container's header, keys, media label and list (`LocateContainerSets`) are read once, and
    `LocateFilemarks(file, block, sets, position)` places a set from the list. Its count is the list's (1 and not
    known with none); no set's filemarks are probed for it, as each open checks its own set's.
  - A refresh keeps a set read before when its SSET carries the same GUID and data set number where the file now
    places it, and the file is the same family of the same media set (`SameSet`). The family check compares the
    TAPE's media family id and the RAID stream's media set GUID, family number and count (`MediaOf`): a striped
    set's families share their SSET's GUID. For a plain file that is one read of the SSET's header (`SsetHeaderOf`), from the walk
    when there is no list. For a container it is the chain's first block, decoded alone (`ReadChainHead`); its data
    set starts with its SSET. `ReadSsetIdentity` checks the block's type and its common header's checksum. A set
    whose SSET does not read or differs is opened.
  - The trade-off: a kept set is checked by its SSET's identity alone (GUID, data set number, family), not opened
    again, so damage done to it after its first read -- its VOLB, a container's last chain block, as the tests break
    them -- is not looked for at the refresh: its headers are those read before, and only what a query reads of it
    (its pages, its log) is read again. A first read opens every set, so a fresh ATTACH can list fewer versions than a
    refreshed one. The striped-family test's "as a first read reads it" is about which family a file is, which the
    identity does check.
  - With no filemark list the refresh still walks the file whole before it compares any SSET: what it saves there is
    the sets' opens, not the walk.
- **Tests.**
  - C++: each set's SSET GUID from the list, from the walk and from a container's first chain block, equal to its
    opened header's. In a history: a file whose first set's SSET is broken reads sets 2-4 and names set 1. A file of
    two sets grown to three keeps both by their GUIDs; its first set's VOLB is broken in the grown file, which an
    open would refuse. A set whose GUID changed is read again. A file of two sets that grows into one with no filemark
    list (cut inside a fourth) keeps the two from the walk's SSETs: the sets read before are marked, and the marks
    stay. A container (`sets_comp.bak`) grown from two sets
    to three keeps the first, whose last chain block is zeroed so that an open would refuse it. A striped family
    overwritten by its sibling is refreshed as a first read of the files reads it; with the family check removed,
    that test fails.
  - SQL: `mssql_backup_snapshots` over a file whose first set is broken: its version is the full at position 4,
    and set 1 is named. It ran in all three lanes.
- **A fresh-context review** of the change found no crash or parsing bug. Its four points are in the text above:
  the family check, a container's count from its list (locating its sets no longer probes set 1's filemarks; each open checks its own
  set's), the "past the
  first N" WARNING said only once a set of the file is read, and the tests of the container and no-list branches.
- **Measured against the code before:** the history tests fail on main's `backup_opened.cpp`. The broken first set
  gives "no full backup among them can be read". The grown file is refused at its refresh, its first set opened
  again.
- **oluies's review of #819 (applied):** a file with no filemark list, walked whole with one SSET, is set 1 only when
  its SSET says so, as on every other path (`WalkMtfSet`'s `CheckSetNumber`; a C++ case: a file cut after set 1's
  SSET, its number patched to 2, refused for position 1). `MtfChecksum` (backup_mtf.hpp) is the one MTF header
  checksum: `ReadSsetIdentity` and a container's `IsSfmbHeader` use it, not copies of the loop. The no-filemark-list
  caveat above is in the CHANGELOG, backups.md and `mssql_backup_info`'s row of CLAUDE_FUNCTIONS.md. A comment says
  why the walked file's blocks are copied (the located sets serve every position of the file), and a test helper
  puts its path in the SQL through `InLiteral`. roborev's review (job 3042) asked for this paragraph, the caveat in
  (3), the trade-off in (4) and the CHANGELOG's qualification. Not done: batching the per-set SSET reads of a refresh
  over remote files (one ranged read a kept set).

## Questions for the owner

- **DQ-1 -- a differential in the same file as its full: answered (c), both (owner, 2026-12-18).** The options
  were (a) `diff_position := n` beside `diff :=`, (b) a history alone, (c) both. A history is the importer's way;
  `diff_position` keeps the explicit pair the scan has today. D3.

## Testing (part 1)

- **Fixture `sets`** (generate.sh, every version):
  - plain media: a full, a differential, a log, a full, and another database's full;
  - compressed media: a full, a differential, a log;
  - striped media: a full and a differential;
  - 2022+: `ALGORITHM = MS_XPRESS`; 2025: ZSTD.

  Committed from 2025 under test/data/backup/sets/, with RESTORE HEADERONLY of every file and FILELISTONLY of every
  position as the golden.
- **Oracle lane:**
  - `compare_info.py` per position;
  - `compare_rows.sh` restores a set with `RESTORE … WITH FILE = n`, and a full and its differential in one file
    as a pair.
- **C++ unit tests:**
  - the filemark list: every set placed, each walked alone with its own header (plain), each chain located from
    its tail as walked (container);
  - a plain file cut at a set's end: the sets before the cut; a container cut short: its first set, a later one
    refused;
  - a list that does not ascend: walked whole, the set by its SSET;
  - 60 synthetic sets in 512-byte blocks (55 entries an SFMB): the full lists followed back twice to the head; a list
    short of the head that is not full places nothing;
  - a position past the end, and 0.
- **SQL tests:**
  - every function at positions 1..n;
  - the history over the fixture's files: each set a backup, the other database's set named and left out;
  - ATTACH with `position`.

## Parts 2-5 (outlines; each measured before it is specified)

- **Part 2 -- FILESTREAM, full-text and In-Memory OLTP files.** *FILESTREAM measured and built 2026-12-23 (E8). In-Memory OLTP measured 2026-12-21 (E4); step A built (such a
  database's backups read, its memory-optimized tables listed, not read), step B built (§ Part 2 step B).* The
  outline was:
  read the disk-based tables and refuse by name the tables stored in those files, after measuring the file list,
  where the files' contents are carried, and how the catalog marks those tables.
- **Part 3 -- QAT_DEFLATE.** Measure the container's flag word and a block's payload in software mode on 2022. If
  the payload is deflate (raw or zlib), decode it with DuckDB's bundled miniz; otherwise specify what it is.
  Fixture: every form of `compression_*` under QAT_DEFLATE beside MS_XPRESS. *Built 2026-12-23 from a Windows sample: E9.* *Measured 2026-12-19: no SQL Server on
  Linux writes it* (§ Part 3 measured) -- a sample needs SQL Server on Windows; the owner decides how one is made.
- **Part 4 -- a striped set's log tail** (*built 2026-12-19*: E2, § Part 4 as built) (after spec 090's C2a merges: it reads the log through `LogRuns` /
  `ReadLogBlockAt`, which this part changes). First, the experiment against fn_dump_dblog over a striped set:
  - how the families cut the tail;
  - padding sectors;
  - a block in both families.

  Then `LogTailReader` over every family, with D11's positions naming the family. Signatures go to the 090 session
  before they change. *As built: D11's positions are offsets in the striped address space, and `LogRuns` /
  `ReadLogBlockAt` did not change (§ Part 4 as built).*
- **Part 5 -- a TDE database's log** (*built 2026-12-19*: E3, § Part 5 as built) (spec 087 D9, E10; after C2a). Decrypt the log blocks under the DEK the
  container's or the database's key unwraps, measured against fn_dump_dblog over a TDE database's full and log
  backups. Recovery and log versions then work for TDE databases as for any other.

## Part 3 measured (2026-12-19): QAT_DEFLATE is not written on Linux

On a throwaway container of 2022 (16.0.4305.5) and of 2025 (17.0.5035.5), the pinned images:
- `sys.dm_server_accelerator_status`: accelerator QAT, mode NONE, `mode_reason_desc`
  `NONE_HARDWARE_OFFLOAD_LINUX_NOT_SUPPORTED`, `accelerator_hardware_detected` 0, no library version.
- `ALTER SERVER CONFIGURATION SET HARDWARE_OFFLOAD = ON (ACCELERATOR = QAT, MODE = SOFTWARE)` is taken (configuration 0x1,
  mode 0x1) and in use after a restart (`config_in_use` 1), the mode still NONE for the same reason.
- `BACKUP DATABASE … WITH COMPRESSION (ALGORITHM = QAT_DEFLATE)`: error 17441, *This operation requires Intel(R)
  QuickAssist Technology (QAT) libraries to be loaded*, before and after the restart, on both.

So a QAT_DEFLATE backup comes only from SQL Server 2022+ on Windows (its software mode needs QATzip / ISA-L, which
the Windows build loads), and no fixture can be made by generate.sh, whose servers are Linux containers. Part 3 waits
for a sample made on Windows -- synthetic, by a script of ours (T4) -- and the owner's choice of how. It stays refused
by name meanwhile.

## E2 -- a striped set's log (2026-12-19, SQL Server 2022 16.0.4305.5; 2019 15.0.4500.2 and 2025 17.0.5035.5 too)

Backups taken under a workload (the load fixture's, three sessions) and with a transaction held open (the stripe_tail
fixture), striped over one to four files, plain and compressed, with `MAXTRANSFERSIZE` 64 KB / `BUFFERCOUNT` 2 and with
the defaults, of a database with 32 MB VLFs and of one with 0.5-1 MB VLFs (so a tail crosses VLFs); the families'
sectors matched against the log file's (`sys.dm_db_log_info` gives each VLF's offset in it), and the reader's records
against `fn_dump_dblog` over the same files.
- **Each family carries one MSTL block per VLF of the log**, the same bytes in every family, then an MQTL stream. The
  MSTL's fields: u32 @56 the unit (65536 in every backup measured), u64 @60 / @68 the range's start and end as offsets in
  the log file, u32 @92 the VLF's sequence number, u64 @96 its size, u64 @104 its offset in the log file. MSTL blocks of
  VLF 0 (with no such range) describe the data files' ranges, not log. A set of one family has them too. The size is
  a u64 (roborev, job 3040, asked what bytes 100..103 hold): a log of 72 GiB in 16 VLFs of 4 831 772 672 bytes (4.5
  GiB) has 1 in them, the u64 each VLF's distance to the next (`sys.dm_db_log_info`); the 56 MSTL blocks of a VLF in
  the committed plain (not compressed) fixtures, of 16 MB at most, have 0 there.
- **The range is cut into units of that size, dealt in turn from the first family**: unit j to family j mod N (by
  FamilySequenceNumber), its (j div N)-th unit in that family's MQTL stream for the range (after the stream's 2-byte
  lead-in, 0). Each VLF starts again at the first family. The range's last unit is padded with zeros to the unit; a family
  with no unit of a range has its MSTL block and no MQTL stream (`d2_full`: a tail of one unit, the second family none;
  `stripe_log_short`: a log backup of one unit a VLF, its second file with MSTL blocks and no stream at all).
  A unit does not follow block boundaries: a log block runs on in the next family. The "padding sectors" spec 090 D11
  noted (2026-12-06) are the log's own sectors of spaces (a char(2000) row's), matched where they were not; units are
  64 KB whatever `MAXTRANSFERSIZE` is.
- **The range**: the first VLF's from the tail's first block (FirstLSN's), every later one's from sector 16 (its 8 KB
  header) to its end, the last to the block at LastLSN (excluded). A log backup is laid out the same way.
- **Put back by this rule, the log is the log file's byte for byte**: nine fulls of one to four families (a tail of 32 to
  1981 sectors over one or two VLFs), and two striped log backups of 14 and 18 VLFs whose blocks chain without a gap
  (675k and 957k records).
- **The reader before part 4** read the first family's streams alone: a tail longer than one unit failed with an error
  naming a log block (`two records at 8224`), the next family's part of a block read as the rest of it.

## Part 4 as built (2026-12-19)

- `StripedLog` (backup_log_tail, DuckDB-free): a `RandomAccess` over the families' streams (a container's data set, so
  compressed and encrypted families alike), from their MSTL blocks (`ReadLogRange`) -- every family's list the same,
  each range's stream holding exactly its share of units, else a FormatError naming the family's file. The walk keeps
  an MSTL's first 112 bytes with its header (`MSTL_HEADER_BYTES`), so the ranges cost no read of their own (a remote
  log backup of hundreds of VLFs: no read a VLF and family). An empty range (start = end: not seen, but a tail whose
  LastLSN opens a VLF could name one) is taken when no family holds a unit of it, and passed over. Its address space
  is the ranges one after another; a read of more units than families reads each family's units of a range at once
  and deals them out (one request a family, not one a unit, where nothing reads ahead); `ReadInOrder` asks each
  family to read its own parts in order (`StripedReadsAhead`) with a share of one stream's bound
  (`RandomAccess::ReadInOrderAmong`: `BoundFile`'s waves a `readers`-th as long, at least a piece), so a striped log
  holds about what one file would ahead -- more where many families share a small bound, a piece each at least. Per family the reads never go back because a unit (64 KB) is longer than
  any log block (60 KB). `LogTailReader(const StripedLog &, …)` takes its ranges as the spans. A read's errors name
  an offset in this address space (its name says so: "x_1.bak (the log of its 2 families, in log order)").
- `OpenedHeaders::LogStream()` / `LogTail()`: the first family's stream and MQTL streams for a set of one family, as
  before; the `StripedLog`, made at the first read of the log under a lock, for several. Every reader of the log goes
  through them: D11's summary (`Fuzzy`), `TailRecordsOf`, `UnitRecordsOf` (the log map's positions are offsets in
  `LogStream()`), restore mode's `RecoveryInput` (a log version's chain: a striped log backup's `ChainFile.stream`),
  and the record listing. `LogRuns`, `ReadLogBlockAt`, `LogTailCursor`, `MapRecordCursor` and `ChainFile` are
  unchanged (sent to spec 090's session first).
- A set of one family keeps its old path (its MQTL streams in file order, padding ended by a zero header): measured on
  every version by the oracle lane. The MSTL rule holds for one family too (E2), not used there.
- Tests: C++ (`test_backup_log_tail`): a synthetic striped log of three families and three ranges (one padded, one
  empty) read whole and in pieces across units, families and ranges (a few units, and more than the families), the
  ranges kept by the walk and read alike, its reads ahead per family with their share, and the refusals: a range
  that differs, a stream short, long or missing, an encrypted one, one or an MSTL past the file's end, a unit not in
  sectors, a range past its VLF, ranges out of order, none, no families or not a layout each. The fixture read
  through `StripedLog` (2650 records, `fn_dump_dblog`'s count and bounds) where the first family alone fails. SQL
  (`mssql_backup_stripe_tail.test`, three lanes): the records of the plain, compressed and log backups (fn_dump_dblog's
  counts and bounds), the transactions, D11's status, restore mode over both fulls (210 rows, the database's after the
  rollback), a log version over a striped log backup, and a family with a moved range refused by name. Fuzz
  (`fuzz_backup_log`): an MSTL block and its units as one family and as two, laid out to the shares the range gives
  so the read is reached; a seed from log.trn's.
- The review (fresh context): no correctness bug; the read-ahead bound shared, the ranges kept by the walk, reads
  coalesced, an empty range taken, the comments and the claims above corrected, the fixture's poll waiting for the
  open transaction's updates too (the committed fixture has them all: 400 inserts, 40 updates). Not changed: errors
  name the striped address space's offset, not a family's file and offset -- the cursor and `ReadLogBlockAt` compose
  them, and mapping them is a change to spec 090's functions.
- oluies's review of #821 (applied):
  - (1) A log backup too short to give every family a unit of its log -- each VLF's range one 64 KB unit at most --
    has families with MSTL blocks and no MQTL stream at all, and `ReadBackupSet` refused such a file ("neither a data
    stream nor a log stream"), so every function refused the set. With neither stream the kind is now the trailer's
    SCIN letter, and only `L` is taken (`BackupSetHeader::kind_recorded`). Measured on 2022: a full of a 386-page
    database striped over 8 and over 64 files, plain and compressed, and a differential over 8 keep an MSDA block in
    every file; a log backup over 8 files left 6 with no stream (67 records, `fn_dump_dblog`'s record for record in any
    order of the files). Fixture `stripe_log_short` (2022, run by default; generate.sh checks its second file holds no
    log stream): a log backup over two files, 49 records, its second file 45 KB with MSTL blocks and no stream; equal to
    `fn_dump_dblog`'s record for record in either order.
  - (2) `StripedReadsAhead` computes each family's bounds range by range from the unit layout, not by locating every
    unit of [from, to) (a log of a TiB is 16M units of 64 KB); a C++ check that the bounds are exactly where the
    family's parts lie.
  - (3) `StripedLog::ReadAt` reads a family's units a slab at a time, `STRIPED_READ_SCRATCH` (512 KB, 8 units) at most,
    now part of `LOG_CURSOR_BYTES` (the cursor's reservation, D17; reserved for a set of one family too, which never
    uses it); a unit longer than a slab is read straight into place. A C++ case of 128 KB units: a family's 11 read in
    three reads, none past the scratch.
  - (5) The families passed in reverse order (SQL), and encrypted striped log backups: fixture `stripe_log_enc` (2022,
    not run by default: the oracle lane holds no key), two log backups over two files WITH ENCRYPTION under the
    committed `sample_enc_cert` -- one as short (110 records, the second file's container no log stream), one with
    units in both files (2887) --, equal to `fn_dump_dblog`'s record for record.
  - (6) The comments say what the bound is: a piece a family at least, so many families under a small budget hold
    more than one file would.
  - Not done: (4) errors still name the striped address space's offset (above).
- oluies's re-review of 40450908 and roborev's review (job 3040) (applied):
  - The MSTL's VLF size is a u64 at 96 (`LogRange::vlf_size`; it was read as a u32). Measured on 2022: a database of a
    72 GiB log, 16 VLFs of 4 831 772 672 bytes, whose MSTL blocks hold 1 in bytes 100..103. Read as a u32 the size was
    536 805 376, and a log backup striped over two files whose range lies 638 MiB into VLF 42 was refused ("is not in
    sectors within the VLF's 536805376 bytes"); now it reads, 4273 records, `fn_dump_dblog`'s count and bounds in either
    order of the files. C++: the measured header with a range 600 MiB in, taken, and one past the VLF's end, refused.
    Not a committed fixture: its database needs a 72 GiB log. With the size a u64 a crafted range can be near 2^64
    bytes long, so the count of its units, the families' shares and the log's size are worked out so as not to wrap
    (the fresh-context review); C++: a range of 2^64 - 512 bytes with no stream, refused.
  - A striped differential, which the CHANGELOG, DATAMODEL and the docs named and nothing had checked. Measured on
    2022: a differential striped over two files and one compressed over three, taken while a transaction of 400 inserts
    and 40 updates stayed open (tails of 2586 and 2598 records over VLFs 42 and 43, every family holding units of
    each): `fn_dump_dblog`'s count and bounds, in either order of the files, and restore mode over its base the
    database's 410 rows after the rollback (the live database's, not a RESTORE's). Not a committed fixture: stripe_tail's would have to be generated again
    (its tests' counts, the oracle lane's copies).
  - "Encrypted" is two things. A container's encryption (`BACKUP … WITH ENCRYPTION`) is decoded below `StripedLog`,
    which reads the families' decoded data sets (fixture `stripe_log_enc`). A TDE database's log is ciphertext in its
    backup in both forms -- plain, and compressed, whose blocks the DEK decrypts and whose log blocks stay encrypted
    (087 E4c) -- and is refused by `OpenedHeaders::TdeLogRefusal`, striped or not (part 5 reads it). Its streams say
    nothing of it (encryption field 0, spec 087); an MQTL stream whose encryption field is not 0 (never seen) is
    refused by name. And the 64 KB unit's being longer than a log block (60 KB) is only what keeps a family's reads in
    order for the read-ahead: a smaller unit (none measured) would weaken the read-ahead, not what is read. *Since
    part 5: a TDE database's log is read under its DEK (`TdeLogRefusal` is gone), and a TDE database's compressed
    backup names a unit of 4096 and deals its log by whole blocks (E3), read by its own rule (§ Part 5 as built).*
  - The trailer's `L` is taken for a file with no stream only as a family of a striped set (oluies's nit): a file of a
    media set of one family (or of no RAID stream) has nowhere else to keep its log, and is refused by name as before
    the review (`RequireStripedIfStreamless`; a compressed container's family count is its header's, read after
    `ReadBackupSet`). C++: such a file of a set of one family refused.
  - Spec 090's note on D11's positions says they are offsets in the striped address space.
- oluies's re-review of cff64c5f (approved; its two nits applied in part 5's PR): the CHANGELOG names the oracle lane
  before the cases measured by hand, so it does not read as covering them; and `RequireStripedIfStreamless` is asked in
  one place, `OpenFamily`, once a plain file's or a container's media fields are read. A plain file's path is tested
  both ways through `mssql_backup_info` (`test_backup_info`: two streamless families read as a log backup, the same
  file of a set of one refused by name), beside the predicate's (`test_backup_mtf`); a container's acceptance by
  `mssql_backup_stripe_tail.test`, whose `stripe_log_enc_short_2.trn` is a streamless container family (checked: the
  call moved back into `ReadBackupSet`, before the container's label is read, finds a family count of 0, refuses it,
  and the test fails). A container of a set of one family refused is not tested: it needs a container whose media
  label is built by hand.
  Still deferred: (4), errors naming the striped offset.
- The oracle lane: the fixture is generated on every version (run by default), its fulls compared under recovery with
  RESTORE (`compare_rows.sh` RECOVERY), every set's log with `fn_dump_dblog` (LOG_SETS). Run locally on 2022: six sets
  equal. On 2019 and 2025 (throwaway containers) the three striped sets equal `fn_dump_dblog` record for record and the
  recovered table the database's; 2017's image does not start under emulation here -- the lane's.

## E3 -- a TDE database's log (2026-12-19, SQL Server 2025 17.0.5035.5; 2022 16.0.4305.5 and 2019 15.0.4500.2 too)

TDE databases under the committed TEST-ONLY sample certificate (imported into throwaway containers from its .cer and
.pvk), backed up while a transaction was held open (the tde_tail fixture's workload); a database whose log turns TDE on
midway (AES_128); AES_192. The DEK unwrapped from the backup (the boot page's FCBFileDEK, or an SFIN's), each log block
tried against `fn_dump_dblog`'s records over the same files (a scratch probe on the reader's DuckDB-free crypto).
- **A log block's header stays in clear**: its size, VLF and block id read as in a plain log. Its u16 flags (@8) are
  **0x7** where a plain block's are 0x3: **0x4 marks it encrypted**. The flag is set per VLF, as
  `sys.dm_db_log_info`'s `vlf_encryptor_thumbprint` is: a log turning TDE on has its earlier VLFs' blocks 0x3 and in
  clear, the later ones' 0x7 (`mixed_log`: VLF 45 in clear, 46 and 47 encrypted).
- **The sector parity is put back first, then the bytes are decrypted**: AES-CBC under the DEK over the bytes from the
  header's end (72) to the last whole cipher block; the IV is the header's bytes 12-23 -- the VLF, the block id, the
  u32 after them (1 in every block measured, plain or encrypted, 10158 blocks of a 2022 log) -- then four zeros. The
  bytes past the last whole cipher block, and those the sector parity saves at the block's end, lie past the records.
  The other order (decrypt, then parity) does not parse (24 of 37 blocks).
- **The records then read as a plain log's**, every block: the TDE full's tail 2596 records, its log backup 2645, the
  mixed log 2716 -- `fn_dump_dblog`'s, record for record (LSN, operation, context, transaction). The encryption scan
  logs `LOP_ENCRYPT_PAGE` (0x15) and `LOP_FORMAT_PAGE` in context `LCX_ENCRYPT_UNALLOC_PAGE` (0x1F).
- **A TDE database's compressed backup stores its log decrypted** (flags 0x3), the container encrypted under the DEK
  (E4c). 087's "its log blocks fail their checks" (E4c) was the MQTL stream's tail: in a compressed backup each stream
  holds a unit more than its range's, the bytes past the log what the buffer held before ("SPAD" and more), not zeros
  -- so the reader, which ended a stream at a zero header, read on into them. The MSTL range (E2) ends the log.
- **The DEK**: a log backup has no boot page; its file list's SFIN carries the DEK as the data backup's does (087 D10's
  form: u32 20, the certificate's thumbprint, u32 the modulus' size, the wrapped key).
- **Each encrypted VLF's MSTL block names its DEK** (E2's block, @132: u32 20, the certificate's thumbprint, u32 the
  wrapped key's length, the wrapped key -- FCBFileDEK's form, the same bytes as the SFIN's in every backup measured on
  2019, 2022 and 2025); a VLF in clear has zeros there. So each VLF's blocks decrypt under the DEK its MSTL names (a
  DEK regenerated or re-wrapped along the log, not measured, would name its own), the database's (SFIN) for one naming
  none.
- **A TDE database's compressed backup names a unit of 4096 in its MSTL blocks** (65536 in every other backup, plain or
  compressed). Striped, it deals its log **by whole blocks**, not by units: each family's stream holds whole blocks of
  the VLF in log order (as the writers took them: 16, 128, 144 … in one, 136, 224 … in the other), then leftover bytes;
  together they cover the range once. Put back so, a striped compressed TDE full and its log backup (5117 records)
  equal `fn_dump_dblog`. An uncompressed striped TDE backup deals 64 KB units as E2 (its log backup 959 records,
  equal).
- **A block's first record is not always at the header's end** (27 of 16487 blocks of two 2022 logs at 128 or 136, two
  at 64): no known-plaintext check of a decrypted block rests on it.
- **Algorithms**: AES_128, AES_192 and AES_256 alike. TRIPLE_DES_3KEY is refused for a DEK by 2022 and 2025 (a syntax
  error), so not measured; the reader takes its 8-byte block by the same rule (the IV's first 8 bytes).
- 2017 is not measured (its image does not start under emulation here, and the oracle lane holds no key): its 48-byte
  block header would put the encrypted bytes from 48 by the same rule.

## Part 5 as built (2026-12-19)

- `RandomAccess::UnsealLogBlock(block, size, header_bytes)` (default: nothing), called by `LogTailCursor` and
  `ReadLogBlockAt` right after a block's sector parity is put back -- spec 090's functions keep their signatures -- and
  then `RequireLogBlockInClear`: a block still marked 0x4 (72-byte headers, 2019 on) is refused by name, never its
  ciphertext parsed (a backup naming no DEK, a database whose TDE is off now). `TdeLog` (backup_log_tail, DuckDB-free)
  wraps the log's stream (a family's, or the `StripedLog`) and decrypts a marked block under its VLF's DEK
  (`DecryptLogBlock`, E3's rule; the mark cleared); none for its VLF is a FormatError naming the block.
- The MTF walk keeps an MSTL's block-specific part to its first stream (`MSTL_KEPT_BYTES`), so a VLF's range (E2) and
  its DEK (`ReadLogDek`, E3) cost no read.
- `OpenedHeaders`: `LogDeks()` (the first family's MSTL blocks, every family's the same), `EncryptedLog()` (a TDE
  database's backup, or VLFs naming a DEK; asked once), `LogStream()` (the `TdeLog` for an encrypted log, its keys by
  VLF and the database's for a VLF naming none), `HoldLogKeys` / `HeldLogKey` (by wrapped bytes), `TdeDek` (the
  database's DEK: a compressed backup's container header, else an SFIN).
- `OpenedBackup::RequireLogKey(context)`, once a statement (DuckDB's query number, unique within the database): each
  distinct wrapped key its VLFs and its files name gets one key -- one a previous statement held, the container's
  open selected or the pages' build unwrapped from the same bytes, its secret asked again (`RequireBackupKeySecret`:
  087 D4, and D13 for a key a secret's storage unwrapped), else selected now (`SelectContentKey`, 087 D3, through an
  `UnwrapCache`: unwrapped locally, or by the secret's storage -- tresor's `mint+unwrap://`, D11-D14 --, exactly as the
  pages' DEK is). It is not published into the pages' `tde_dek_*`, and `RequireKeysHeld` asks the held log keys
  (`HeldLogKeys`, each with its certificate's thumbprint) for a key moved only (D13: the entry of files opened by path
  dropped, an attached backup refused): a secret dropped is `RequireLogKey`'s refusal, so a log backup's header is
  described after its secret is dropped (review). `EnsureTables` takes a log key for the same
  wrapped bytes, its secret asked again: one unwrap a wrapped key and entry, whichever reads first. Asked by `Fuzzy`
  (before its lock and before its kept summary is served), `Recovered` (`RequirePathLogKeys`: every key of a log
  version's path, before its lock and before a kept state is served -- spec 090 C2b's invariant), `RecoveryInputOf`
  (every path element, before any stage), `UnitRecordsOf` / `TailRecordsOf` (at the call, not per unit), and the
  transactions function, and by `RecoverCatalog` before it serves a kept recovered state (`RecoveredIfBuilt`).
  `TailOrWarn`, `CheckStatementFuzzy` and `ThrowPendingOrFormat` take `MissingBackupKey` as they take a FormatError --
  the tail not read, said or refused as the call's `fuzzy` asks -- but not `HeldKeyMovedError` (D13's error, as for
  the pages): `mssql_backup_info` without the key gives the tail's columns NULL with a WARNING (087 D10).
- `LogTailReader(stream, layout)`: a stream's log ends at its MSTL range where the range lies within it and less than
  two 64 KB read units short of the stream's end (E2: the last unit padded; E3: a compressed TDE backup's unit more):
  never whole blocks cut; else, or with no MSTL, at a zero header as before.
- `StripedLog`: a range of 64 KB units is put back by E2's arithmetic; one of another unit (E3, 4096: a TDE database's
  compressed backup) from its blocks' headers -- each family's stream walked block by block, each block past the one
  before it in its stream (what is not -- leftover buffer bytes, which may begin with an earlier block's header of the
  VLF -- its padding), the families' blocks merged by id, required to cover the range once, block after block, else
  refused by name. A family's blocks that follow one another in the log as in its stream are one run, joined as they
  are read (`Range::blocks`: an entry a run, not a block -- the review of the rebase, then the final review of #829).
  Its cost: the first read of the log reads every block header of every family under the striped lock -- a
  compressed family's stream decompressed once for it, then again as the log is read --, with no interrupt check.
- Recovery (spec 090's `IsIgnoredOnRows`, agreed with its session): `LOP_ENCRYPT_PAGE` changes no row -- a log
  version over a base taken before TDE, across the encryption scan, recovered equal to the database (the mixed
  experiment's 400 rows; the fixture's 210). `mssql_backup_transaction_records` names 0x15 `LOP_ENCRYPT_PAGE` and
  context 0x1F `LCX_ENCRYPT_UNALLOC_PAGE`.
- Fixture `tde_tail` (generate.sh, not run by default: the lane holds no key; committed from 2025): the database backed
  up in clear (`tde_tail_base`), TDE turned on (AES_256, the committed `sample_tde_cert`), a transaction held open
  across a full, a compressed full and a log backup over the base. Its certificate and password beside it for
  `compare_info --keys` (golden).
- Tests: SQL (`mssql_backup_tde_tail.test`, three lanes): without the key the tail columns NULL and the records
  refused; with it the records of the full, the compressed full and the log backup (`fn_dump_dblog`'s counts and
  bounds, 348 ENCRYPT_PAGE), the transactions, D11's status, restore mode over both fulls (210 rows), the log version
  across TDE (210) and its base (100); after `DROP SECRET` the records and a recovered state refused (D4), the log
  backup's header still described. `mssql_backup_encryption.test`: the committed TDE samples' status `consistent`,
  their records read, recovery reads them, without the key the records refused and the info's tail columns NULL. C++
  (`test_backup_log_tail`): the log backup through `TdeLog` (3879 records, its VLF in clear and the encrypted ones,
  VLFs 46-49 naming the SFIN's DEK), the full's tail (2582), no key and another key refused, no `TdeLog` refused by
  name, an unmarked block left alone; a striped log dealt by whole blocks put back, a block missing or twice refused.
  `test_backup_computed_key` [11]: the log read through a secret whose storage unwraps (`mint+unwrap://`, the test
  provider standing for tresor): one request for the log backup, none for a second statement (D13), one for a full
  under recovery (its pages and its log one DEK), refused after `DROP SECRET` (D4). Fuzz (`fuzz_backup_log`): a block
  decrypted under a fixed key, then read. Golden: the fixture with its key.
- Measured beyond the fixture, on 2019, 2022 and 2025: the fixture's four backups equal to `fn_dump_dblog` record for
  record and recovered equal to the database; AES_128 (the mixed log) and AES_192 alike; striped, compressed and not
  (2025).
- The review (fresh context): no correctness bug in the decryption; fixed after it -- `mssql_backup_info` refused
  after `DROP SECRET` once the log's key had been published with the pages' (now kept apart, asked once a statement);
  the cut of a stream bounded; a block still marked refused; a striped compressed TDE set (measured: dealt by blocks);
  the keys asked before a kept summary or recovered state is served, and outside the recovery lock; one unwrap a wrapped
  key. Not measured, left as they are: FORMAT_PAGE in context 0x1F naming a live table's freed page (recovery would
  refuse the table by name), a DEK regenerated along the log (each VLF's MSTL names its own: read so, not measured),
  2017, 3DES (refused for a DEK by 2022 and 2025).
- The final review of #829 (fresh context, on the PR; applied):
  - A log's key held by the opened backup was not among `RequireKeysHeld`'s: once moved (D13: a secret of another
    storage, holding no key, at a longer scope) every later statement met it in `RequireLogKey` or `EnsureTables`,
    with nothing to drop the entry of files opened by path. The held log keys are now asked at the open, a moved one
    only (`test_backup_computed_key` [11b]: a log backup's log refused through the lookalike, not "which the path no
    longer selects"; failed before).
  - `MissingBackupKey` passed `CheckStatementFuzzy` and `ThrowPendingOrFormat`, which took only a FormatError: a scan
    under 'warn' of a backup whose pages need no key while its log's VLFs name a DEK no secret holds failed. Measured
    on 2022 whether such a full exists: TDE turned off ends its decryption scan only once every transaction begun
    under TDE has ended (state 5 while one is open, 1 once it rolled back), the DEK cannot be dropped before
    (33105), and the VLF after `SET ENCRYPTION OFF` is in clear -- so a full or differential with no DEK named has its
    tail in clear (`off_nodek`: read, 200 rows); one with its DEK still named needs its key for its pages (087). What
    remains is a tail across a certificate rotated (its older VLFs naming a certificate no secret holds), not measured.
  - `RecoverCatalog` served a kept recovered state with no key asked (`RecoveredIfBuilt`); it asks
    `RequirePathLogKeys` first.
  - `StripedLog`'s block mode: the runs joined as read, not after the sort; a block not past the one before it ends a
    family's blocks (`test_backup_log_tail`: an earlier block's header at the start of the leftover bytes read as
    padding -- refused before -- and a block twice, in log order in both streams, refused by name).
  - Two comments that still said a TDE database's log is never read.

## E4 -- FILESTREAM, full-text and In-Memory OLTP files (2026-12-20 / 21, SQL Server 2022 16.0 and 2025 17.0.5035.5)

**The database.** `p2_mem` had:
- FULL recovery;
- a `MEMORY_OPTIMIZED_DATA` filegroup `fg_mem` with one container;
- a disk table;
- memory-optimized tables: SCHEMA_AND_DATA, SCHEMA_ONLY, one with a column of every type such a table takes, (max)
  columns;
- inserts, updates and deletes, with and without a CHECKPOINT before the backup;
- an ALTER TABLE.

The backups were fulls, a compressed full, differentials and log backups. They were read byte by byte against
`sys.dm_db_xtp_checkpoint_files`, `sys.fn_dblog_xtp` and the C the engine generates for each table
(`/var/opt/mssql/data/xtp/<dbid>/xtp_t_<db>_<object>_*.c`). Measured on 2022, all of it.

On 2025, one full with the same tables, which gave:
- the PH6S block;
- the checkpoint files' kinds;
- `hk_all`'s struct, field for field, and its values;
- the boot page's root offset;
- the fixture below (a full, a compressed full, a log backup, a differential), generated and read.

**What could not be measured here:**
- **FILESTREAM.** Linux refuses it (5591, "FILESTREAM feature is disabled"), so a sample needs SQL Server on
  Windows, as part 3's does.
- **Full-text files.** They exist only for catalogs made before 2008 (`sys.database_files` type 4); a catalog made
  since then lives inside the database.
- **2019.** The emulated amd64 server dies initialising the XTP engine on this Mac (`HkHostDbCtxt::Initialize`).
- **2017.** Assumed the same; not run. The oracle lane's x86 runners take both.

**The file list.** The container is SFIN type 7 (FILELISTONLY `S`; `sys.database_files` calls it 2, FILESTREAM):
- file id 65537, flags 0x484;
- size 0, while `BackupSizeInBytes` gives the space allocated (985 MB for a few KB stored).

Before part 2 no backup of such a database got this far: the walk failed first, on the PH6S block below.

**The container in the media: a descriptor block of its own, PH6S.**
- It sits after a full's or a differential's data streams and before the tail's MSTL.
- Its DBLK checksum is valid. Its first_event is 64, but no stream starts there; at +60 a u32 gives where its file
  tree starts (3072).
- The tree is a run of records, each starting `01 64` and a u16 kind:
  - **1, a file's piece, and 2, a directory.** A header (+56 its size, 4096) holding:
    - +8 u64 the file's size;
    - +16 u64 this piece's offset in the file;
    - +32 a FILETIME;
    - +40 the attributes (0x10 / 0x80);
    - +44 the name's bytes;
    - +52 u32 this piece's length;
    - +60 the UTF-16 path (`/$HKv2/{guid}.hkckp`, `/$FSLOG`).

    The piece follows. The next record starts at header + piece length. In every full, a file was one piece
    (+52 = +8); a differential's large file came in pieces (0x8b000 as 0x30000 + 0x5b000, the second header's +16
    0x30000).
  - **4, a gap.** +56 gives its length, all zeros.
  - **8, the end.** The block ends +4 bytes from the end record's start (1 MB).
- **A full carries every file of the container,** whatever its state. Files PRECREATED or FREE store 0 bytes; files
  ACTIVE or WAITING FOR LOG TRUNCATION store what they use.
- **A differential carries part of the tree.** Which files, and whether the base's fill the rest, is open point 1.
- **A log backup carries the end record alone,** before the MSTL.

**A compressed backup pads to the block's tree.** A container block of kind 0x20 has:
- unit byte 0;
- u16 @2 its count;
- the next block 24 + count bytes on, at a multiple of the backup's BLOCKSIZE, counted from the file's start whatever
  set of the file it is in (measured 2026-12-27 on 2022: 512, 1024, 2048, 4096 and 65536, six sets a file). With
  exactly 24 bytes left the pad is its head alone, count 0: shorter than another block's 28-byte header (a 2019
  differential of the oracle lane, 2026-12-26, refused until then: "no block of the chain where its span goes on").
  With fewer than 24 left it goes to the next boundary (442 sets of BLOCKSIZE = 512: pads of 25 to 535 bytes, those of
  25, 26 and 27 among them, none of 24). One shorter than 28 is taken for a pad only when it ends at a multiple of 512, the
  smallest BLOCKSIZE, and is zeros;
- zeros, and no output.

The reader knew no such kind. Seen once in each compressed backup of such a database, logs included (2014 - 2025).

**The checkpoint files (`$HKv2/*.hkckp`).**
- Block 0 is the file header:
  - it starts with a u16 magic (0x0d on 2022, 0x0e on 2025);
  - `CKPT` @40, its version @44 (0x0b on 2022, 0x0c on 2025);
  - the kind @48: 1 ROOT, 2 DATA, 3 DELTA, 4 LARGE DATA.
- Segments follow. Each segment's header has:
  - the same magic;
  - its blocks and bytes;
  - u16 @30;
  - u32 @32 = the first chunk's length + 10;
  - u32 @36 = the chunk's length;
  - the chunk from @40.
- Later chunks in a segment carry the same 10 bytes before them (u16, u32, u32). Records run across 4 KB blocks.
- The file's stored size is `file_size_used_in_bytes`.

**DATA records:** u32 payload length, u32 xtp_object_id, u32 seq, u64 BeginTs, then the row.
- The xtp_object_id is `sys.memory_optimized_tables_internal_attributes`': 0x80000000 + n for a user table and its
  off-row tables. Ids ≥ 0xFFFFFF00 are the engine's own.
- (BeginTs, seq) names a row version. seq is the row's order in its transaction: 1..500 under one BeginTs. A row's
  off-row values take the numbers before it (`hk_all`: values 1-3, the row 4).
- An UPDATE writes the new version and ends the old one.

**DELTA records:** u64 EndTs, u64 BeginTs, u32 seq -- the version (BeginTs, seq) ended at EndTs (a DELETE, or an
UPDATE's old version).

**LARGE DATA records:** the (max) values, one off-row table per column (`INTERNAL OFF-ROW DATA TABLE`, minor_id = the
column id).
- Read so far:
  - u32 xtp_object_id, u64 BeginTs, u32 0, u16 1;
  - u16 8 and 8 bytes: likely a key's length and the u64 handle the row holds (1, 2, 3 seen);
  - u16 the length;
  - the value.
- Provisional: seen only with handles 1-3 and values under 64 KB (open point 2).

**ROOT records: the checkpoint's own catalog.**
- **Each table version.** A binary head with its xtp_object_id (24 bytes before the XML), then XML:
  - `HkCTableMD`: ObjectId, MdVersion, IsNonDurableTable, ...;
  - `HkCColumnMD`: ColumnId, OffRowTableId, with its `HkType` (type; precision / scale / collation / maxLength;
    nullable);
  - `HkCIndexMD`.
- **The file inventory.** Each DATA / DELTA pair: its kind, lower and upper TS, its GUID and its partner's; then ROOT
  and LARGE DATA entries.
- **A state pair per file**, two numbers not explained. Matched against the DMV: (5, -1) is exactly its ACTIVE set,
  (4, 5) WAITING FOR LOG TRUNCATION.
- **Each off-row table's xtp id** with its offsets into the LARGE DATA file.

**The current root is named by the boot page.** Its GUID is at page offset 1652 (record offset 1556), on 2022 and
2025. Three 2022 fulls named the root the DMV then called ACTIVE.

Whether a checkpoint's new root is logged as a MODIFY_ROW on 1:9, so that chain mode's redone boot page names it, is
not measured (090 C4 measured other offsets of the row): open point 7.

**ALTER TABLE rebuilds the table under a new xtp_object_id** (0x80000000 -> 0x80000007). The root keeps both
versions' metadata; the old version's rows are ended.

**The row: the struct the engine generates.** Its parts, in order:
- **The fixed columns.** Stably sorted by size (16, 8, 4, 2, 1), column id order within a size, under natural
  alignment (long = 4 bytes).
- **The null bits.** One per nullable column, in column order, least significant bit first.
- **The offsets.** `unsigned short hkvdo[n_var + 1]`: the var data's start (the struct's size, from the row's
  start), then each var column's end.
- **The var data.**

Measured on `hk_all`, a column of every type a memory-optimized table takes (`datetimeoffset` is refused, 10794).
The slot for each type:

| type | slot |
|---|---|
| decimal / numeric p > 18 | HkInt128 (low, high), two's complement |
| uniqueidentifier | 16 stored bytes |
| bigint, decimal p ≤ 18 (scaled), money (scaled), time(n), datetime, datetime2(n) | int64 |
| float | double |
| (max) | u64 handle |
| int, smallmoney (scaled), date, smalldatetime | int32 |
| real | float |
| smallint | int16 |
| tinyint, bit | one byte |
| char / varchar / nchar / nvarchar / binary / varbinary (n), sysname | var data, the fixed widths padded |

The epochs and units:
- date: days from 1900-01-01;
- smalldatetime: minutes from 1900-01-01;
- datetime: 1/300 s from 1900-01-01;
- datetime2(n): 10^-n s from 1900-01-01;
- time(n): 10^-n s from midnight.

What a value's bits say:
- A NULL's slot holds garbage; only its bit says NULL.
- A NULL var column and an empty one are both length 0, told apart by the bit.
- The log's copy of a row has other garbage in the null bits' unused bits.

**The log.** In-Memory OLTP's own records, all LCX_NULL, no allocation unit:
- `LOP_HK` (0xE6): a memory-optimized table's changes;
- `LOP_HK_DEPLOYED` (0xE9): In-Memory OLTP set up;
- `LOP_MODIFY_STREAMFILE_HDR` (0x92, LCX_FILE_HEADER): the container's header.

The names are `fn_dump_dblog`'s, matched by count over two log backups.

A transaction's `LOP_HK` is one record or more (5000 rows and a 20000-byte value: 23 records) between BEGIN_XACT and
COMMIT_XACT. `sys.fn_dblog_xtp` splits them into HK ops; the head of the first carries the commit timestamp (the new
rows' BeginTs). The ops:
- **INSERT (3):** xtp id, seq, the row;
- **UPDATE (5):** xtp id, old BeginTs, old seq, the key, new seq, the new row;
- **DELETE (4):** xtp id, old BeginTs, old seq, the key;
- **INSERT_LARGE_ROW:** a (max) value in pieces by handle (1624 + 18442 bytes);
- **COMMIT.**

So the log ends a version by (BeginTs, seq), as DELTA does, with no key matching. That the engine logs at commit
only (no In-Memory change of an open transaction in the log) is its documented behaviour, not measured here (open
point 8). Recovery classes `LOP_HK` Ignored (no page, never planned).

## Part 2 step A as built (2026-12-21): such a database's backups read, its memory-optimized tables listed

Owner, 2026-12-21: first the backups read with such tables not read, then reading them (step B). Earlier the same
day the owner had chosen reading them in this part, without a refusal and without an early PR; this order supersedes
that.

**The walk.** `ReadContainerTree` (`backup_mtf.cpp`): `WalkRange` reads a PH6S block's tree to its end record, by the
records' own lengths, and the next block starts where the end record says. Refused by name:
- a record of a kind not known;
- a record not where the one before ended;
- a header shorter than its fields;
- a record or an end past the file.

The tree's files are not kept: step B's.

**The container's pad.** Kind 0x20 (`backup_container.cpp`) is a block of no output. Every chain walk takes it as
any block: `logical += 0`, `at += 24 + count`. It is never decoded (`DecodeBlock` / `DecodeBytes` give nothing for
no output). One of 24 to 27 bytes, shorter than another block's header, is a pad under the rule above (E4).

**The file list.**
- SFIN type 7 is `DatabaseFile::type` 'S', `mssql_backup_info`'s `files.type` 'filestream' (`compare_info.py`:
  FILELISTONLY's S).
- Any other type but 1 / 2 is refused by name, as before.

**The tables.**
- **A memory-optimized table** is one whose object says so (`sysschobjs.status2` 0x8, OBJTAB2_HEKATON, what
  `sys.tables.is_memory_optimized` and `sys.index_columns` read; the bootstrap reads it at record offset 44), or one
  with a rowset in a filegroup of data-space type FX (sysclsobjs class 31): `CatalogTable::memory_optimized`. The flag
  is the rule. A clustered columnstore index on a memory-optimized table keeps its rowsets out of the FX filegroup
  (oluies's review of #845: read as 0 rows of 5000), and its columnstore description (`DescribeColumnstore`) is not
  made. Its rowsets' counts are 0, not its rows. It is listed (`mssql_backup_tables`):
  - `decodable` false, `row_count` and its partitions' `rows` NULL;
  - the reason "a memory-optimized table: its rows are in the In-Memory OLTP checkpoint files, not read yet".
  
  Read by name -- the scan, ATTACH, `table_changes` -- it is refused with it.
- **`mssql_backup_changed_tables`** lists such a table between any two versions: `row_changes` true, `est_pages`
  NULL, its reason "its pages are not listed: it is memory-optimized (...)". Its changes are no page's, so it is
  never left out as unchanged.
- **Its status is not judged by unit.** Its changes are LOP_HK records, no unit's:
  - `fuzzy_status` is 'unknown', as a TDE database's is without its key;
  - under recovery `CoverageOf` names it unrecoverable, with why -- not "as copied": it has no pages -- so every
    listing agrees with the scan's refusal (#813's rule); `changed_tables`' `status` is 'unrecoverable'.
- **Its indexes** list no included column but in index 1 (a clustered columnstore's). This is
  `sys.index_columns`' own filter (`sysschobjs.status2` 0x8, OBJTAB2_HEKATON): sysiscols holds every column of the row
  as included. Measured against the golden; `compare_catalog.py` finds 0 differences on the fixture.
- **FILESTREAM.** A table with a FILESTREAM column was not read until a sample from Windows: E8 reads it.

**The log.**
- `LogOperationName` names 0x92, 0xE6 and 0xE9.
- `log_record_kinds.txt` lists `LOP_HK` and `LOP_HK_DEPLOYED` (LCX_NULL) and `LOP_MODIFY_STREAMFILE_HDR`
  (LCX_FILE_HEADER) as ignored: none touches a page of a table recovery reads.

**Testing.**
- **Fixture `in_memory`** (generate.sh, every version; 2025's committed under test/data/backup/in_memory). It holds:
  - a disk-based clustered table and a heap;
  - memory-optimized tables: a nonclustered and a hash key, a column of most types, an nvarchar(max), SCHEMA_ONLY;
  - a CHECKPOINT, then a plain full and a compressed copy-only full;
  - changes before and after a CHECKPOINT, then a log backup and a differential over the plain full.

  On this Mac's emulation the 2025 server sometimes died running it (a communication failure at the first
  memory-optimized table); a second run went through.
- **Fixture `in_memory_cci`** (every version; 2025's committed): a memory-optimized table with a clustered
  columnstore index beside a disk-based table, a compressed full. Read by the SQL test and `compare_catalog.py`, not
  restored by the lane. In `in_memory` its RESTORE's recovery failed now and then on the lane's runners (4 of 48
  restores over three runs, on 2019 and 2022), and the server's log said why. SQL Server's XTP engine, restarting
  the database within the RESTORE, "could not clean up root row within 10 seconds", then failed compiling the tables
  ("File error during C code generation. The error code was 13", 41311), and the RESTORE ended in 3414. Without it,
  every In-Memory restore of a run passed (16 of 16).
- **Restores in the lane.** `compare_rows.sh`'s `moves_of` puts a set's container (Type S) into a directory of its
  own, and `server_log` prints the server's log after a failed RESTORE. The 41311 failure came back on 2019 with
  `in_memory_xpress`, restored right after `in_memory_full` (main's run of 077ee032): `restore_cmp` tries such a
  RESTORE once more, and says so. Any other failure, and a second one, fails the job.
- **Oracle lane.** `compare_rows.sh`'s QUIET (`in_memory_full`, `in_memory_xpress`), OVERLAYS (`in_memory_over`) and
  RECOVERY (`in_memory_full`):
  - the disk-based tables against RESTORE;
  - the memory-optimized ones skipped by name;
  - LOG_SETS' `fn_dump_dblog` over every set.

  `compare_catalog.py` skips a memory-optimized table's row counts and its partitions' filegroup (the golden's
  partitions query joins FG filegroups only).
- **SQL test** `mssql_backup_in_memory.test` (also under strict layout and read-ahead):
  - the file lists of the four backups;
  - the listing;
  - the disk-based tables plain, compressed, over the differential and recovered;
  - the refusals;
  - the log's names;
  - ATTACH;
  - the history's versions and `changed_tables` across the log backup.
- **C++ tests.**
  - `test_backup_mtf`: a synthetic PH6S block (a directory, a file in two pieces, an empty file, a gap, the end), a
    log backup's end record alone, every refusal above, and SFIN type 7 / 9.
  - `test_backup_container`: pad blocks before blocks and mid-chain (the chain, `FindBlock`, the stream), ones of
    24 to 27 bytes, and those off a boundary or not of zeros, which are no block.

## E5 -- step B's measurements (2026-12-21, SQL Server 2022 16.0, a throwaway container)

**An open transaction (open point 8).**
- A database `q3` got: 100 rows inserted (TS 3), a CHECKPOINT (its marker: an empty LOP_HK transaction, TS 4),
  then 50 rows inserted (TS 5), 10 updated (TS 6) and 5 deleted (TS 7).
- An In-Memory transaction inserting 10 rows was held open across a full backup and committed after it (TS 8).
- RESTORE of that full gave 145 rows, none of the open transaction's.

**Which of the tail's changes to apply (open point 3).**
- The backup's root, named by the boot page, is the CHECKPOINT's, upper TS 4: the BACKUP took no In-Memory checkpoint
  of its own. Its one DATA file holds TS 3's rows.
- The tail starts earlier, at the table's creation (TS 2), and holds every LOP_HK: TS 2, 3, 4, a TX_SEGMENT (TS 0, no
  transaction id), 5, 6, 7.
- So a transaction is applied when its commit TS is above the root's upper TS (5, 6, 7). Those at or below it are in
  the checkpoint files already; applying them again would double TS 3's rows.
- Every LOP_HK record carries its transaction's commit TS at record offset 44 (u64). All 23 records of one large
  transaction say the same TS.
- u16 @62 reads 1 on a transaction's first record, 3 on the next ones, and 0x0416 on its last.
- A record with no transaction id is either 88 bytes (a checkpoint marker, its TS) or 152 bytes (a TX_SEGMENT,
  TS 0).

**A differential (open point 1).** After inserts, deletes, a CHECKPOINT and an update, the differential's PH6S tree
carries every file its root names, each whole:
- the full's DATA and DELTA (the DELTA grown from 4096 to 8192 bytes);
- the new DATA / DELTA pair;
- both older roots.

So its In-Memory state reads from the differential alone. RESTORE of the pair gave 435 rows.

**The root is not logged (open point 7).** None of the three roots' GUIDs is in any record of a log backup that
spans two CHECKPOINTs (478 records), nor in the differential's tail. The checkpoint writes the boot page's root GUID
without a log record. Chain mode's redone boot page therefore keeps the base's root (B4).

**An ALTER after the last checkpoint (open point 4, partly).**
- A CHECKPOINT, then ALTER TABLE ... ADD c int NULL (xtp id 0x80000000 -> 0x80000001), then an insert and an update.
  The full was taken with no checkpoint after the ALTER; RESTORE gave 436 rows, 4 with c set.
- The root is the CHECKPOINT's.
- After its TS the tail holds:
  - one LOP_HK of 1968 bytes naming both xtp ids: the ALTER, metadata only, the rows not rebuilt;
  - the insert and the update under 0x80000001.
- So the checkpoint's rows stay under the old xtp id and layout, and the new table version is defined in the tail
  alone. Reading it needs that record decoded. Until then such a table could be named not read ("altered after the
  backup's last In-Memory checkpoint").

**The root.**
- It is a stream of records in DATA's form, each a row of a system table (an i32 id):
  - 0, a table version: the checkpoint that dropped it (~0 when live), its created TS, its xtp id, the next and the
    previous version's xtp id (0xFFFFFE0B for none), then its columns as XML;
  - -12, a file: u64 from and u64 to checkpoint (to ~0: current), u32 kind, u64 lower and upper TS, its GUID, its
    partner's.
- The root's own file entry gives its upper TS.

**LARGE DATA (open point 2).** Table L has an identity id, tag, s nvarchar(max), b varbinary(max) and twice AS
tag * 2.
- A segment is walked by its byte length (u32 @4); u32 @24 is its record count, u32 @28 is 0 in clear and 2 under TDE.
- A record of length 0 was abandoned (it did not fit, and is whole in the next segment): skipped.
- A record has an 8-byte prefix (u32 total = 8 + its length rounded up to 8, u32 its length), then:
  - u32 the off-row table's xtp id, u64 BeginTs, u32 the piece's offset in the value;
  - u16 last (1 on a value's last piece, 0 when more follow);
  - u16 8 (the key's length), u16 the piece's length;
  - u64 the handle (the u64 the row holds);
  - the piece.
- A value past about 23.5 KB is cut into pieces under one handle, contiguous bytes in order (an odd length splits a
  UTF-16 unit): 70000 bytes in 4 pieces, 200000 in 10.
- An empty value is a record of length 0. NULL has none: the row's null bit says it.
- Handles are per database and increasing; none was reused. An UPDATE writes a new handle. A DELETE leaves its values
  in LARGE DATA, only the row's version ending. So a value is read by the row's handle, never by scanning the file.
- A non-persisted computed column is not among the root's columns: it is computed, not stored.

**Encrypted and TDE backups (open point 6).**
- Step A opens a full with COMPRESSION + ENCRYPTION (AES_256, a server certificate) and a full under TDE: the file
  list with the container, the memory-optimized tables listed, not read.
- Under TDE, the checkpoint files written since TDE went on are encrypted:
  - `CKPT` and the header block are in clear;
  - u32 @48 has the kind in its low byte and other bytes above it (0x5F2201.., 0x5F21FF..);
  - the segments read as random.
- Files from before TDE stay in clear. Step B decrypts the encrypted ones under the DEK, as part 5 does the log's
  blocks; the key / IV scheme is to read.

**The tail's operations (B-1).** A LOP_HK record's ops run from its byte 62 to 44 + u32 @40; none crosses a record.
- 01 begin (16 bytes); 02 commit; 0x11 an engine's segment record.
- 03 INSERT: u32 xtp, u32 seq, u16 size, the row.
- 04 DELETE: u32 xtp, u64 old BeginTs, u32 old seq, u16 key size, the key.
- 05 UPDATE: DELETE's four fields, u32 the new seq, u16 the row's size, then the key and the row.
- 0x16 LARGE: a piece of an off-row value, by its table and handle.
- A new version's (BeginTs, seq) is (the transaction's commit TS, seq). Every LOP_HK transaction has its
  LOP_COMMIT_XACT; RESTORE takes those whose commit is before LastLSN.
- CREATE and ALTER insert the root's table row (without its next / previous) and the description's further pieces; a
  piece in the log is u32 xtp, u32 number, u32 length, text, with no TS, unlike the root's. ALTER deletes the old
  version's row too; DROP only deletes it.

**ALTER (open point 4).** An ALTER COLUMN is metadata only: the old rows stay in the old type and layout, and the server
converts them as it reads. Three rewrite the rows: a column moved off row, `ADD x NULL DEFAULT v` without WITH VALUES,
and, on 2022 and 2025, a text made a date or a time (25 pairs of types tried, any session language or DATEFORMAT). SQL
Server 2017 and 2019 leave the texts (the oracle lane, 2026-12-22), so they are read as dates here, as 2022's
`TRY_CAST` reads them under us_english: 1119 texts to eight types, every value it gives equal. A backup
of 2019 with such texts (`a_dates`) and such an ADD (`a_late`: its old rows read NULL), restored on 2022, is equal to
what is read of it, alone and with its differential;
on 2017 and 2019 themselves the lane compares well-formed ones only (`a_types`), as their RESTORE of a backup with
`a_dates` and `a_late` hung (an hour, no error; which of the two is to blame is not known): the two are made from 2022
on. A session of another language or DATEFORMAT is not measured.
- A value goes through every type its column had: decimal(9, 4) made (9, 2), then (9, 4) again, reads 1.2345 as 1.2300;
  0xFFFFFFFF made an int, then a bigint, is -1.
- A column added reads, in older rows, the default of the version that added it. Dropping or adding a constraint makes no
  version; the next ALTER's description carries the constraint of its time, which older rows do not read.
- ALTER takes the implicit conversions only: 454 of 676 type pairs tried.
- Where a value does not fit: int, smallint and tinyint become `*` in a (var)char too short; an integer or a float
  keeps its last bytes in a varbinary(n); a decimal keeps its first ones; a string or a binary loses only spaces or
  zeros (the ALTER is refused otherwise); a time or a day's last fraction stays at the day's last value.
- A default in the description is the slot's raw value (`SignedIntData`, `PalData`, `Int128Data`, ...).

**Off-row values.** One handle counter serves the whole database, almost in order. A row past 8,060 bytes keeps its
(n)varchar(n) / varbinary(n) values as DATA records of an off-row table of its own.

**A columnstore index.** The rows of a memory-optimized table with one are whole in its DATA files, the segments beside
them: equal to RESTORE under load.

**Not reached.** SQL Server refuses an UPDATE of a memory-optimized primary key (12302). The 2017, 2019 and 2025 images
crash under this Mac's x64 emulation, on CREATE TABLE and on RESTORE alike, so those versions are compared by the oracle
lane; the lane's stored 2017, 2019 and 2022 backups of `in_memory` read here to the same counts and sums.

## Part 2 step B -- reading memory-optimized tables (built, § as built)

- **B1 The checkpoint to read.**
  - The boot page names the root; in a differential, its own boot page, and its tree carries every file the root
    names (E5): no file of the full is read for it.
  - The root's inventory gives the live DATA / DELTA / LARGE DATA files (those with no end checkpoint, E5), and its metadata each
    xtp_object_id's object, MdVersion and columns.
  - A file the root names that the backup's tree lacks is a FormatError naming it (after open point 1).
  - The tree's files are kept by path, a piece at a time.
- **B2 The rows of a memory-optimized table.**
  - The DATA records of every version of the table, less those a DELTA record ends. An ALTER leaves the old rows under
    the old xtp_object_id, in the old layout; the root links the versions (next / previous id), and a column a version
    lacks is NULL or its default. Measured (E5): 432 rows under the old id and 4 under the new, RESTORE's 436.
  - Then the tail's `LOP_HK` transactions that committed after the checkpoint, in log order, inserting and ending
    versions by (BeginTs, seq), their (max) values from INSERT_LARGE_ROW.
  - A transaction's ops are taken across its records, by transaction (its commit timestamp in its first).
  - After the checkpoint: a commit TS (record offset 44, on every record of the transaction) above the root's upper
    TS (E5).
  - The current xtp_object_id is the one whose metadata names the object at its newest MdVersion. A table the tail
    ALTERs (E5) is named not read until that record is decoded.
- **B3 When it applies.**
  - Whether a scan without `recovery :=` applies the tail too, and the table's D11 status (085 D11's checks go by
    allocation unit, and LOP_HK has none), is decided before building: apply it always, since only commits are logged
    (open point 8), or mark the table stale.
  - 090 D11's log map indexes records by unit, so B2 needs the LOP_HK blocks' positions of its own.
- **B4 Chain mode.**
  - A log version's state is its base's checkpoint (the full's or the differential's root) and every LOP_HK after it
    along the path: a log backup carries no checkpoint file.
  - So the redone boot page's root, if a checkpoint moved it, is not the one to read (open point 7).
- **B5 Decoding.**
  - The struct's layout is computed from the root's columns by the measured rule.
  - The values go into the record stager's canonical forms through the existing kernels (epochs re-based, money and
    decimal scaled).
  - (max) values come from LARGE DATA and the tail by (off-row xtp id, handle), their pieces in order to the one
    marked last (E5); a value is looked up by the row's handle, never scanned for.
  - A SCHEMA_ONLY table reads empty, as RESTORE gives it.
- **B6 Exposure.**
  - `mssql_backup_tables` gets a new column `is_memory_optimized`; such a table's `shape` / `row_count` /
    `decodable` / `allocation_units` as B2 gives them.
  - The `_mssql_*` columns:
    - `_mssql_page` / `_mssql_page_lsn` NULL;
    - `_mssql_rid` the version's (BeginTs, seq) in a form of its own (0x04 + 12 bytes);
    - an UPDATE in `table_changes` a deletion and an insertion paired by (BeginTs, seq).
- **B7 Changes and recovery.**
  - `table_changes` / `changed_tables` take a memory-optimized table's changes from the checkpoints and the LOP_HK
    between them; `schema_changes` gets an ALTER as a new xtp_object_id and MdVersion. Step A's "not listed" reason
    goes.
  - The census lines stay ignored: B2 applies LOP_HK beside recovery, not in its redo.
- **B7b TDE.** Checkpoint files written under TDE are encrypted (E5): decrypted under the DEK the database's or the
  secret's key unwraps, as part 5's log blocks; the scheme measured first.
- **B8 Versions.** The oracle lane on 2017-2025: the block magic and CKPT versions it meets are added as measured, any
  other refused by name.

**Costs step A leaves, results unaffected (review of step A):**
- A compressed backup's tree is walked a record at a time through the container's stream. No seek index entry falls
  inside the tree, so opening one reads the tree's compressed bytes whole; over S3 a large container is read at
  open. A plain file reads 64 bytes a record. B1 keeps the files' places, and could keep them from this walk.
- The pass search's `Plausible` (spec 097's targeted reads) knows no pad block. A resync within a few blocks of the
  last pass's end can fail to chain four headers across the pad and fall back to mapping that pass by its headers:
  correct, slower.
- `ReadSeekIndex` (the walk) refuses a seek index entry naming a pad block, where `OpenChainFromTail` takes it as a
  checkpoint. No backup seen has such an entry.

**Open points** (E5 has what was measured, 2026-12-21, on 2022):
1. *Measured (E5):* a differential's tree carries every file its root names, whole; its In-Memory state reads from it
   alone.
2. *Measured (E5):* LARGE DATA's records and pieces; empty, NULL, past 64 KB; an UPDATE's new handle, a DELETE's
   values left; no handle reused. A handle past 65535: not reached.
3. *Measured (E5):* the tail's LOP_HK above the root's upper TS are applied, those at or below it are the checkpoint's.
4. *Measured (E5), built in B-1:* an ALTER after the last checkpoint is one LOP_HK defining the new table version over
   the old rows.
5. *Partly (E5):* a non-persisted computed column is not in the root's columns (computed); identity is a plain column.
   A columnstore index on a memory-optimized table: its rows are whole in the DATA files (E5).
6. *Measured (E5):* step A opens an encrypted and a TDE backup; under TDE the checkpoint files written since are
   encrypted (their key / IV scheme still to read).
7. *Measured (E5):* a new root's GUID is not logged: chain mode keeps the base's root (B4).
8. *Measured (E5):* an In-Memory transaction open across a backup is not in it.
9. The root states other than 4 and 5; 2017 / 2019's block magic and CKPT version.
10. *Measured (E8):* FILESTREAM: its container's SFIN type and tree, and the column bit 0x20.

**Not in part 2:** pre-2008 full-text files.

**Step B's PRs (owner, 2026-12-21):**
- **B-1.** Read memory-optimized tables from a full or a differential: the checkpoint files (root, DATA / DELTA,
  LARGE DATA) plus the tail's LOP_HK, always applied (only commits are logged, E5: exact), compared with RESTORE in the
  lane. Checkpoint files under TDE are not read yet, by name. **Built 2026-12-21** (§ as built), with the tail's ALTERs.
- **B-2.** TDE's encrypted checkpoint files, decrypted. **Built 2026-12-22** (§ as built).
- **B-3.** Chain mode (a log version: the base's root plus the LOP_HK along the path) and the change functions over
  such tables. **Built 2026-12-23** (§ as built).

**Tasks of step B (≈ 2-3 w):**
1. Open points 1-9.
2. B1 / B5: the checkpoint and the values.
3. B2 / B3: the tail, restore mode.
4. B6: exposure.
5. B4 / B7: the chain and the listings, with the 090 session.
6. The fixture's memory-optimized tables compared whole (`compare_rows.sh`'s WHOLE), B8.
7. Docs: "What is refused", the function rows, CLAUDE_FUNCTIONS.md, CHANGELOG, DATAMODEL.md where it lists the reader's
   blocks.

## Part 2 step B-1 as built (2026-12-21): memory-optimized tables read from a full or a differential

- **The checkpoint** (`backup_checkpoint`): the container's files with their places in the backup, the root the boot
  page names, its live files and its tables' versions (their XML descriptions), a file's segments, rows and pieces.
- **A row** (`backup_in_memory`, `backup_in_memory_value`): the struct's layout computed from the description; a value
  given in an uncompressed record's form, so the record stager and the codec's kernels decode it; a value of an older
  type converted as the server does.
- **A table** (`backup_in_memory_table`): `InMemoryTables` is the root with the tail's DDL, a stage of the opened
  backup; `InMemoryScan` is one table's DATA files and the tail as units, read side by side. Held are the versions the
  tail ended, a file's DELTA and where the off-row values lie, reserved in DuckDB's memory; never the rows.
- **B3, decided:** the tail is always applied, with `recovery :=` or without, since only commits are logged: the rows
  are RESTORE's, `fuzzy_status` and `raw_status` are 'consistent'. Without `recovery :=` the columns are the copied
  catalog's.
- **B6:** `mssql_backup_tables.is_memory_optimized`; `row_count` stays NULL (the catalog has none). `_mssql_rid` is
  0x04, BeginTs and seq; `_mssql_page`, `_mssql_page_lsn` and `_mssql_lob` are NULL.
- **Not read, by name, until B-3:** a log version, and the change functions' rows; `mssql_backup_apply` skipped such tables.
- **TDE (measured on 2022 and 2025, not on 2017 / 2019; the review of #863):** only a backup WITH neither COMPRESSION nor CHECKSUM carries the
  checkpoint files encrypted, as they lie on disk. One WITH either carries them decrypted and flags those the server
  decrypted in the tree: kind 0x11, a file (1) with 0x10. Step A refused such a backup whole for that kind; its
  memory-optimized tables are read. So are those of a database whose TDE was turned off, its files decrypted.
  Fixture `in_memory_tde`.
- **A conversion the reader does not have** reads as NULL with a warning naming the column, its rows read.
- **A two-digit year** in a text made a date is of 1950 to 2049, the server's default `two digit year cutoff`. The
  instance's setting is not in the backup: with another one, a row written before the `ALTER` can differ from RESTORE's.

Checked against the server, both ways: the fixtures `in_memory`, `in_memory_cci` and `in_memory_alter`; backups taken
under four writers (371,561 and 373,200 rows); a striped set; 1,739 conversions, each byte the server's
(`test/data/backup/in_memory_conversions.txt`).

## Part 2 step B-2 as built (2026-12-22): checkpoint files encrypted under TDE

Measured on 2022 and 2025 (2019's image did not survive the experiment's first statements under Rosetta, twice; 2017 does not start there):
- **A segment** is encrypted from its byte 32 to its end: CBC under the DEK, the IV 16 zero bytes, in every segment. Its
  header is in clear, u32 @28 saying it is encrypted: 2 under a database's first DEK, 1 under a regenerated one, as its
  pages' flag alternates (spec 087). A file is encrypted whole or not at all (329 files).
- **The file's header block** names its DEK as an MSTL block does: @0x66 u32 20, the certificate's thumbprint, u32 the
  wrapped key's length, the key. A file stays under the DEK and the certificate it was written with, whatever changed
  since; RESTORE asks for the older certificate too (33111).
- **The root** is in clear. So are the files of a database whose TDE was turned off: the server decrypted them.

The reader:
- `ReadCheckpointSeal` reads each live file's header; `OpenedBackup::RequireCheckpointKeys` selects one key per wrapped
  DEK, as the log's are (087 D3, D4, D13), for every statement.
- `CheckpointReader` decrypts a segment as it reads it. `ReadCheckpointChunks`, which fetches the block of an off-row
  value, decrypts only that block, the cipher block before it being its IV.
- With no key for a file, or for the log -- no secret, one that does not unwrap, a service that refuses --,
  `mssql_backup_tables` says `decodable` false and why, a SCHEMA_ONLY table's too; the disk-based tables are read.

Checked against the server: five backups each of 2022 and 2025 -- under AES_128, then a regenerated AES_256, then
another certificate, a differential over it, and a last full -- count, sums and lengths equal; two fulls after TDE was turned
off; the fixture `in_memory_tde`, its new `in_memory_tde_rotated` among them.

## Part 2 step B-3 as built (2026-12-23): log versions and what changed between two versions

- **A log version** is the data version's checkpoint (full or differential) with the LOP_HK transactions of every log
  on the path past its root, each log's records read once and a unit of its own. A transaction whose records lie in one
  log and whose commit in a later one counts from the later.
- **Measured (64 backups of 2017 to 2025):** a DATA or DELTA file's rows are of (`lower_ts`, `upper_ts`] of its entry in
  the root; a LARGE DATA file's bounds are 0 and say nothing. The reader checks it of every file it takes changes from.
- **What changed** (`InMemoryStep`) is versions of rows, (BeginTs, seq): one state's live versions the other has not.
  Over one root only the logs past the older state are read, and of its files those that hold a version ended since;
  over two, the files the states do not share, the DELTAs of those they do. The collector pairs what is left by the
  primary key (`backup_change_collector`), as rows of any table.
- **ALTER.** One that changes a column's type rewrites no row, so each row is compared as either state reads it:
  one made shorter, or changed and changed back between the two, among them (a value goes through every type). One that
  moves a column off row, or makes a text a date, rewrites every row: the values decide. A column added with a default
  gives older rows that value and is no change of theirs, as in a disk-based table -- unless an ALTER of the same step
  rewrote the rows: they are then updates, from NULL to the default.
- **`mssql_backup_changed_tables`** leaves a memory-optimized table out where the step has no file or log record of it;
  otherwise `row_changes` true, `est_pages` NULL, why in `reason`. A superset: a new checkpoint may list it unchanged.
- **`mssql_backup_apply`** applies such tables as others. No column says whether a table's changes are listed: all are.
- **A hash index** (`sys.indexes.type` 7) may be the row key: a memory-optimized table's primary key often is one.

Checked: the fixture `in_memory_chain` (a full, five logs, a differential, a second full; a transaction open across a
log backup, ALTERs, checkpoints between): every version equal to RESTORE on 2022, and for every pair of versions and
table the older state's rows with the changes equal to the newer's. The lane compares it on every version.
At a point in time (spec 090 C5) equal to `RESTORE ... WITH STOPAT` at five times of a history of its own, one of them
inside an open transaction (2022, 2026-12-24).

**After the review of #918 (2026-12-24).**
- **What a path's versions share is held once:** the checkpoint's files and its root's list; a version has of its own the
  tables a log changed, the transactions it has records of and what its log names, and reserves that alone.
- **`mssql_backup_changed_tables` reads no record for it** (`InMemoryRowsMayDiffer`): the states' descriptions of the
  table and the tables each log names, kept with the version, tell it.
- **A value that cannot be given** (of a type before an ALTER, or damaged: the server checked every row before it took
  the ALTER) is NULL with a WARNING in a scan, and an error in `mssql_backup_apply`, under every `unrecoverable`: the
  step is refused, naming the column, and the lake is not given a NULL the source has not.
- **Always Encrypted where `sysobjvalues` is not read:** a memory-optimized table has a rowset of its own that says what
  its columns are stored as, so they are marked as a disk-based table's are. Measured on 2017 and 2025 with
  `sysobjvalues` taken as unreadable: every encrypted column but 2017's `varbinary(max)`, a label alone, its bytes read
  alike. No test: no backup has that page unreadable.
- **A TDE database's log versions** (`in_memory_tde_c_full`, `_log1` as it lies on disk, `_log2` compressed, the DEK
  regenerated and wrapped by another certificate before): the last one equal to `RESTORE` (2022).
- A checkpoint file merged away between two data versions: `in_memory_chain` has them, from 3 to 4 and from 6 to 7.

## E6 -- pages under TORN_PAGE_DETECTION, as built (2026-12-22)

Found through the review of #880; no fixture had such a database, whose backups failed to open. Measured on 2022 and 2025:
- **The mark.** A page with m_flagBits 0x0100 has the low two bits of the last byte of sectors 1-15 (byte 512k + 511)
  replaced by a pattern, 01 or 10. m_tornBits (u32 @60, a checksum's place) keeps what stood there: bits 2k and 2k + 1
  sector k's, bits 0 and 1 the pattern.
- **Which backups carry it.** A plain and a compressed backup of a database in clear, and an uncompressed one under TDE.
  A compressed backup under TDE carries its pages decrypted and unmarked.
- **Under TDE** the page is marked after it is encrypted (all 604 pages looked at had one pattern in the ciphertext).
- **A page keeps what it was written with** when the option changes, so one backup holds both kinds. A database switched
  back to CHECKSUM, and one that had the option for a while only, failed to open too: their system tables' pages kept the
  mark (2022). No measured backup was read with changed values.

`PutBackTornBits` puts the bits back and clears the flag where a page is decrypted (`DecryptPage`), before its
decryption, and in what reads a page's bytes before: `FindKeyFlag`, and the pass maps built from the file headers, GAM and
DCM pages (`ReadPassGroup`, `ReadAllocationUnit`). There the mark falls on the bits of extents 6632 and 6633 (414 MB into
an interval) and every 4096 after them: a map would refuse the pass -- a differential is then read whole to be mapped, a
full searched --, or could take one of the two for the other (fresh review; a C++ test of every combination of marks). A sector whose pattern is not the page's (a write torn by a crash) is not reported.

Fixtures: `torn_page` (a heap, clustered, PAGE, columnstore and `varchar(max)` tables, pages written before and after the option
was set, an uncompressed full and a compressed one, two log backups and
a differential; compared with RESTORE in the oracle lane, and before it on 2017, 2019, 2022 and 2025: every table of
every version equal) and `torn_page_tde` (uncompressed, under the sample certificate).

## E7 -- a TDE database backed up during a key change (2026-12-23; 2019 15.0.4500.2, 2022 16.0.4305.5, 2025 17.0.5035.5)

After `ALTER DATABASE ENCRYPTION KEY REGENERATE` the server re-encrypts the pages in the background. An uncompressed
backup taken meanwhile holds pages under both DEKs, told apart by `m_flagBits` 0x0800 / 0x0400 (step B-2).

**Measured.**
- Trace flag 5004 stops the scan where it is, so a small database can be held half way (`ENCRYPTION SUSPEND` was refused
  there with 33561; an exclusive table lock does not hold the scan).
- **The boot page keeps the earlier DEK under the new one:** at 1372 64 bytes -- the IV (16), then CBC over a 44-byte
  PLAINTEXTKEYBLOB (zeros after a shorter key) and 4 bytes of padding --, at 1448 their length (64; 0 before any
  change), at 1452 the current DEK's CALG id, at 1456 its bits. The same for AES 128 -> 256, 256 -> 128, 256 -> 256 and
  192 -> 128 on the three versions, and after the DEK was wrapped by a certificate again. It stays there once the scan
  is over.
- **Never more than two:** a second `REGENERATE` before the scan ends is refused (33110). TRIPLE_DES_3KEY is a syntax
  error for a DEK on these versions; not measured.
- The copy of the old DEK B-2 found in the log's area is only the log's: with the log turned over it is gone, and the
  server still restores the backup.
- A log backup with bulk-loaded extents carries no boot page. Its file list named the DEK of its pages, but for some
  pages of the same extents still under the other one (2019: 47 beside 1,002). Newly loaded pages are under the new DEK
  once the scan passed the file's allocation pages.
- **A DEK's pages keep their flag, and the next DEK's have the other** (2019 and 2025, after four finished changes,
  PAGE_VERIFY NONE and TORN_PAGE_DETECTION): 0x08, 0x04, 0x08, and 0x08 again after two changes between two backups.
- **A log backup with bulk-loaded extents carried extent 0 of file 1**, its GAM, SGAM, DCM and BCM pages, in all 24
  looked at, with the load in another file too: its own flag is told. A compressed backup's pages carry no flag (E4c).

**As built.**
- `UnwrapEarlierDek` (`backup_crypto`) and `ApplyEarlierDek` (`backup_opened`): the current DEK gives the earlier one, so
  no other secret is asked for. Bytes that are no key blob give none, and such a page is refused as before.
- `PageIndex::DecryptPage` takes the DEK of the page's flag; where the flags are not told apart, the one whose checksum
  holds. For a log backup the earlier DEK is that of the version before it on its path, or the one before that when both
  have the same; under another DEK nothing names it, so it is used on a page with a checksum only. A page neither its flag nor a checksum
  tells the DEK of is refused. A log backup under the DEK of the version before it is as sure of the earlier one as that
  version is, and takes its flag, where known, when it told none of its own (review of #902; such a log was not seen):
  a page of its with no checksum is then read, not refused because of a change that ended long ago.

**Checked.** After finished changes and with no checksums (review of #902), every one of six versions of three databases
on 2019 and 2025 (two fulls, four bulk-logged logs, two of them after another change) has the server's count and sums. Rows equal to `RESTORE`'s, the full and the differential over it, on 2019 and 2025, and the same values from
2022's committed sample (`tde_regenerate`); a full 12 % into the scan of 1.8 million rows (2022): count and sum the
server's. A bulk load of 40,000 rows in a log backup during the change, on 2019 and 2025: count and sums the server's; the
old DEK's pages in that log (7 in 2019's) were no live table's, so a live row under a log's earlier DEK is covered by the
unit test alone. Not measured: 2017 (its image does not start under emulation here, and the oracle lane holds no key).

## E8 -- FILESTREAM, as built (2026-12-23, SQL Server 2022 16.0.4255.1 on Windows)

The sample (`test/backup/gen/filestream_windows.sql`, made by hand on a Windows server): a table with a FILESTREAM column
beside an ordinary `varbinary(max)`, a FileTable, an ordinary table; a full, plain and compressed, then changes, a log
backup and a differential, plain and compressed. Before E8 none of its backups opened, not for `mssql_backup_info` either.

**The files.** The FD filegroup's container is SFIN type 7, as an FX one's, and its files lie in the same PH6S tree (E4):
- the path is `\<rowset GUID>\<column GUID>\<LSN>`, the LSN as `00000027-000001c8-003b`. The GUIDs are the last,
  variable column of the rowset's sysrowsets row and of the column's sysrscols row;
- a file's pieces are cut where the tree passes a 1 MB boundary;
- **a file's last piece is padded to 4 KB, the padding counted in its length** (+52), where a checkpoint file's is not:
  what the walk refused;
- an empty value has a file of 0 bytes, a NULL none;
- the full and the differential of this small database each carry every file, unchanged ones too; a log backup carries
  those made since the one before it. A name in a log backup's tree has other bytes after its zero, not read;
- **a log backup can carry one file twice**: a file made through a FileTable's share, its path, size and bytes the same.

**The row.** The value is a complex variable column of 48 bytes: u32 3 first, and at +36 the LSN that names its file
(u32, u32, u16). `sys.columns.is_filestream` is syscolpars status 0x20, as assumed. An UPDATE writes a file of another
name, so the record changes with the value.

**Built.** `ReadContainerTree` keeps the FILESTREAM files apart from a checkpoint's, by the LSN of their name, 56 bytes a
piece, its path as a hash. `FileStreams` (`backup_filestream`) finds a file in the backup, else in the one under it (a
differential's full, the version before a log backup on its path). `WalkLob` reads one as `OffRowForm::File`, so the scan,
the change listing and the `_mssql_lob` map take it as any off-row value.
- A file no backup of the path carries whole, or one past 2^31 - 1 bytes, leaves its value NULL with a WARNING, its row
  read; `fuzzy := 'error'` refuses the table.
- The change listing does the same, whatever columns it is asked for: its values' files are read with the row.
- It tells a FILESTREAM value by its file's name, not its bytes. A file changed in place under its name (a FileTable's,
  through the share) is told by the row's other columns alone; its size and times changed in the measured case.
- A record that does not fit its file leaves that one value unread, not the backup; a file of another name than an LSN
  (the container's own) is passed over.
- One path carried more than once is one file: a whole copy is read, the last of its stream. Copies of two sizes are
  read as the last where they lie in one stream; in two stripes, or with the last cut short, the value is unread, nothing
  saying which is the row's. Two paths of one LSN are neither read (not seen; two empty files are an empty value).

**Compared:** every row of the three tables equal to the server's, from the full, the compressed full, the full and either
differential, and the log version of either log backup; every header field equal to RESTORE's.

**A second sample** (same server, 2026-12-23; kept out of the repository, 13 MB for the full and the log), with a full striped over
two files, two FILESTREAM filegroups, one of two containers, PAGE and ROW compressed partitioned tables with a partition
switched out, a TDE full, and between the full and the differential a value appended to through SqlFileStream (a file of
another name), a FileTable's file appended to in place and one made through the share. Six tables read as the full, the
full and the differential, the log version and the TDE full, the full and the TDE full with recovery too: all 36 equal to the server's rows, the
file carried twice being what the first reading missed. The change listing has the right numbers of each change. The server
refuses `.WRITE` on a FILESTREAM column.

**Not measured:** other server versions; how a striped log backup lays out a file carried twice; a file changed in place whose row the change listing has to tell by it alone.

**Open:** the walk reads each file's record (two small reads) and keeps 56 bytes a piece (twice), on every open: a container of
millions of files takes long over the network, `mssql_backup_info` included.

## E9 -- QAT_DEFLATE, and ZSTD of a TDE database WITH ENCRYPTION, as built (2026-12-23)

**The sample.** SQL Server 2022 (16.0.4255.1) on Windows, QATzip 2.8.0 in software mode (ISA-L 2.32), no QAT device,
`test/backup/gen/qat_windows.sql` run by hand: one database backed up under QAT_DEFLATE as a full, a full WITH CHECKSUM,
striped over two files, WITH ENCRYPTION, a log backup and a differential, plain ones beside them, and a TDE database's
full. Committed: the full, the encrypted full, the log, the differential and the TDE full;
the striped set and the CHECKSUM full were compared by hand only.

**The container** is MS_XPRESS's in every other respect: the chain, its block kinds and their units, the seek index, the
layers of encryption. Its flag word has bit 0x40: **0x43**, **0x47** WITH ENCRYPTION, **0x6B** of a TDE database.
HEADERONLY says `QAT_DEFLATE`.

**A block's payload** is one gzip member (269 looked at, each its CRC-32 and size right): `1f 8b 08 04`, an extra field `QZ` of 8 bytes
(the block's size and the deflate data's), the deflate data, CRC-32, size. Outputs were 4 to 64 KB, as the other codecs'.
QATzip cuts an input past its buffer into several members, so a block of several is read too, though none was seen.

**0xAF**, a ZSTD backup of a TDE database WITH ENCRYPTION, was refused as not seen. SQL Server 2025 on Linux writes it
(17.0.5035.5, `tde_sample_enc_zstd`): the layers are 0x2F's, the codec 0xAB's. **0x6F**, the same under QAT_DEFLATE, was
not made: that it is laid out as the two would have it is an assumption, not a measurement. It is read so, each block
checked by its own CRC.

**Built.** `GzipDecode` (`backup_deflate`) over libdeflate from vcpkg, decompression only: DuckDB's miniz is not exported by
every host, the reason zstd is linked statically too (vcpkg.json). A search that wants a block's first page decodes the
block whole, as under ZSTD.

**Compared:** the rows of every table of all the sample's sets equal to the server's (33 comparisons: each set, the
fulls under recovery, the differential, the log version), every header field of the 12 sets and of 0xAF's equal to
RESTORE's. **Not measured:** a QAT device (hardware mode), other versions, decoding speed beside MS_XPRESS.

## E10 -- columns under Always Encrypted, as built (2026-12-23)

A client encrypts such a column; the server stores the ciphertext and has no key. Measured on a sample a client wrote
(2022, `AEAD_AES_256_CBC_HMAC_SHA_256`) and on the fixture below, on 2017, 2019, 2022 and 2025.

- **What is stored.** A varbinary, whatever type the column is declared as: 0x01, a MAC (32 bytes), an IV (16), then the
  value in 16-byte blocks, padded by at least a byte. 65 bytes for an int, 81 for a decimal(18, 4), 177 at most for an
  nvarchar(60), 8065 for a varbinary(8000), which is then stored off row.
- **What the catalog says.** syscolpars has the declared type. sysrscols differs by version: from 2019 its `ti` is the
  declared type's and `status` has 0x800; on 2017 `ti` is the ciphertext's own varbinary (81 for an int) and nothing
  marks it. On every version sysobjvalues has the column as valclass 115 (objid, subobjid the column): valnum 0 an int,
  the algorithm (2) in its low byte and `sys.columns.encryption_type` above it (258 deterministic, 514 randomized),
  valnum 1 the key. sysclsobjs lists the keys: class 101 a master key, 102 an encryption key.
- **What was read before.** An uncompressed table was refused. On 2022 a compressed and a memory-optimized one were
  listed as decodable: the first failed in its scan, the second gave the ciphertext's first bytes as an int, with no
  error.

**D1.** An encrypted column reads as its ciphertext, a `BLOB`, what the server returns to a client that does not ask for
decryption. Decrypting it with a key the user gives is not done.

**D2.** The model describes the column as the varbinary it is: every type field of `CatalogColumn` is the ciphertext's,
and the declared type is kept aside (`CatalogColumn::declared`), shown by the listings only (`Declared`). So each decoder
-- records, CD records, columnstore, checkpoint files, the change listing, a key's comparison under recovery -- reads
what is stored, with no case of its own. `BootstrapTables::LayoutOf` does the same for a rowset's column marked 0x800.

**D3.** The mark is valclass 115 or 0x800, either; where sysobjvalues cannot be read, on 2017, a column of another type
that sysrscols describes as varbinary, or a varbinary one described with the length its ciphertext needs (only how it is
encrypted is then not known; nothing then tells an encrypted varbinary(max) from a plain one, and it is listed as one). sysobjvalues is read for it only in a database with a column encryption key (class 102, in a table
every open reads), and only where a table asked for has a column marked, or described as varbinary: its pages can lie deep
in the file (spec 097 task 5).

**D4.** `mssql_backup_schema_changes` ends such a column's type in ` ENCRYPTED`: turning encryption on or off leaves the
declared type as it is. `mssql_backup_apply` compares the declared and the DuckDB type, so it does not see the change on
a column declared binary / varbinary, which only an in-place `ALTER COLUMN` could make. It proposes no sort by an
encrypted key.

Fixture `always_encrypted`: no client encrypts in it. `dbo.src` holds synthetic bytes of a ciphertext's form, which bcp
loads as a user WITH ALLOW_ENCRYPTED_VALUE_MODIFICATIONS (a sysadmin is dbo, which has no such option), and T-SQL copies
from one encrypted column to the next. A heap, a clustered table, one whose key is a deterministic column, ROW, PAGE,
partitioned and columnstore tables (a compressed rowgroup and a delta store), a column added over rows and one dropped, a
memory-optimized table; then a differential. The client's sample (its compressed full, and `client/make.sql` on how it
was made) is committed beside it. Every table equals `dbo.src` on the four versions; on 2025 every table equals the
RESTOREd database's too (compare_rows.sh, which the oracle lane runs on every version). The memory-optimized table is
equal on the four versions as well, 2017's and 2019's backups made in the oracle lane (their servers die on such a table
under this Mac's emulation); 2017's is committed.

A column encrypted in place (`ALTER COLUMN` with a secure enclave) is not measured.

## E11 -- backups that leave data files out, as built (2026-12-24, SQL Server 2017, 2019, 2022, 2025)

Fixture `partial` (`test/backup/gen/partial.sql`): PRIMARY, `fg_rw` of two files, the read-only `fg_ro`; tables in each,
over all three (partitioned, rowstore and columnstore), and with their LOBs or an index in another.

**What the backup says of itself.**

- The type letter (SCIN +87): `F` / `G` a file or filegroup backup and its differential, `P` / `Q` a partial one's:
  HEADERONLY's 4, 6, 7, 8. A partial backup that names the read-only filegroups too carries every file and is still `P`.
- A file's SFIN flags (+8): 0x4 it is here (IsPresent), **0x40 it is read-only**; the LSN it is read-only since at **+274**
  (ReadOnlyLSN), 0 for a read-write file. A log backup's SFINs say every file is present.
- A differential's base: SCIN +200 is the database's (its last full's), **+272** (LSN +260) this backup's own. They
  differ for `G` and `Q`, and for an `I` whose files were backed up by themselves (not `COPY_ONLY`) after that full
  (fixture `diff_base`; `RESTORE` refuses it over the full, 3136). +272 is read for all.
- The server refuses a partial differential whose files have different bases (3006).

**Decisions.**

- A backup is refused for reading only without the primary data file: the catalog is there.
- Files left out are known to the allocation map (`AllocationMap::LeaveOut`): none of their pages is live, and a read
  of one is a `LeftOutPageError`, which the scan treats as it does a page it cannot read (passed over, one WARNING; a
  value there NULL; refused under `fuzzy := 'error'`).
- A partition's rowsets lie in one filegroup, so the file of a unit's first IAM page says whether its rows are here
  (`CatalogPartition::left_out`). A table with no partition here is listed with `decodable` false and the reason.
- A log version takes the files left out from the state it starts from, not from the log backup.
- The status of a table some of whose partitions are here is over those alone. The log's records of the others need no
  page: a backup of PRIMARY taken while a transaction was open on `fg_rw` recovers its tables.
- `mssql_backup_tables` says so for any table with rows or off-row values in such files, or that may have (another file
  of its filegroup is left out): `rows_left_out`, and the reason. `fuzzy := 'error'` refuses it whatever the query
  reads, 'ignore' reads what is here and says nothing.
- `mssql_backup_apply` does not apply such a table: named in `tables_skipped`, the lake's rows kept. Compared with the
  part a backup has, the rest would be deleted (found by review; `ducklake_apply_partial`).
- Changes: partitions either state leaves out are compared in neither, with a WARNING. They are told by rowset; with one
  left out, every rowset only one state has is passed over too, or the rows of a partition rebuilt, or merged into the
  one left out, would read as deleted (`t_moved`, `t_merged`), those of a SPLIT as inserted. A row an UPDATE of its
  partitioning column moved across that cut still does (review of #912, `t_cross`): `table_changes` says that rows may be,
  under every `fuzzy`, and `changed_tables` lists the table with `status` 'unknown' and the partitions in `reason`. Not
  where both states leave the same partitions out, read-only since one LSN: nothing moved. A value in a file either
  state leaves out is told by its pointer in both. A value changed off row in a read-write file both leave out, its row
  untouched, is not seen: said in a WARNING. A table that may have pages in a left-out file of a filegroup carried in
  part is refused by name when a listing meets one. A file both states leave out,
  read-only since one LSN, holds the same pages in both, so its tables are not listed as changed; any other file left
  out makes its tables listed with `est_pages` NULL and why. A value in such a file is compared by its pointer.
- In a history, such a backup is a version unless a full backup of the database (`D`) is before it (or other backups
  supply the files it leaves out: E12). A full that comes
  later takes no version away, nor does another database's. A partial backup of every file is no such full.

**Compared** on the four versions, every table of the fixture: the partial with all files equal to the full; each
other backup's carried tables, partitions and rows equal to the whole backup's at the same point, the partial with its
differential, the log version and the two taken under an open transaction among them; the row changes between the
three points equal in number to those between the three fulls.

**Not compared with `RESTORE … WITH PARTIAL`**, nor measured: a TDE or striped partial backup, a file of a filegroup
left out under a log version, a filegroup made read-write again between two states, a read-only FILESTREAM
filegroup left out (its tables are marked by the container's absent flag, tested on a full's copy with the flag
cleared), a SPLIT of a partition left out, a PRIMARY filegroup of several files
of which some are left out (refused by name if a catalog page is there). The oracle lane compares the whole fulls and
every set's header and log; the comparison above was made by hand, and `mssql_backup_partial.test` repeats it on 2025's.

## E12 -- a database put together from its parts, as built (2026-12-24, SQL Server 2017, 2019, 2022, 2025)

A partial backup leaves the read-only filegroups out: they did not change, so another backup of the history has them.

**Which backup supplies a file.** One that carries the same file (its id and unique id, SFIN) read-only since the same
LSN (ReadOnlyLSN, E11). A read-only file keeps both in every backup taken since, and a file made read-write and
read-only again has another LSN, so equal ones say equal pages. It may be a full, a partial, a filegroup or file
backup, or a differential over its base (the file changed between the two). **Of the same recovery fork, or read-only
since before the forks parted**: a restore goes on with the LSNs of the fork it left, and a script run again after it had
every LSN of the first run, ReadOnlyLSN too, over other rows (measured on 2017 and 2022; fixture `partial_fork`). The
backups taken on a fork name its parent and its fork point; a fork no backup of the history tells of supplies nothing to
the others. Fulls before differentials, then the one
that finished first. A backup added later may become the supplier; the pages are the same, but an attached version is
then opened again. A read-write file is never supplied so:
that needs the logs (E15), or a differential over its own base (E13).

**Decisions.**

- A partial backup all of whose missing files are supplied is a version wherever it stands in the history, after a
  full too. One that still lacks a file is as E11 has it. Its differential, the log versions and the points in them
  take its parts.
- A backup without the primary file is no version. In a history it supplies files; one no version uses is left out with
  a WARNING, as before. A supplier found by a refresh completes the versions that lacked it.
- `mssql_backup_snapshots`' `part_files` names the backups a version's files are supplied by.
- A supplier is opened as its own entry of the opened-file cache, its pages alone, so two versions share it. The
  version's page index sends the reads of a supplied file to it (`PageIndex::SetParts`), and its allocation is the
  supplier's.
- Changes: a file supplied in both states holds the same pages in both, told by its LSN; its tables are not listed.
- **A differential's files may have different bases** (measured on 2017 and 2022). A filegroup backup that is not
  copy-only becomes its files' differential base; each file's is in its SFIN at **+170** (FILELISTONLY's
  DifferentialBaseGUID), and the set then names none (SCIN +260 and +272 are zero). `RESTORE` refuses such a differential over the full
  alone. It supplies a file only when that full is the base of every file in it; else the partial backup has the file left
  out. (As a version of its own: E13.)
- **TDE.** A filegroup's backup has no boot page, where a compressed backup of encrypted pages keeps the database's DEK
  (2017; from 2019 on such a backup is decrypted before it is compressed, whatever its MAXTRANSFERSIZE, measured on
  15.0.4500.2). The supplier's pages are under the DEK its own log names (E15), else the one of the version it completes:
  for a read-only file the two are one, the server changing no DEK while it is read-only. The version passes the key
  with each read (`PageIndex::SetParts`): the supplier's entry in the opened-file cache, shared by versions, never holds
  it, so no version reads under a key its own secrets do not hold.
- A filegroup cannot be made read-only while a backup of it runs: the ALTER waits for the backup's end (measured on 2017
  and 2022), so a supplier's copy of a file with a ReadOnlyLSN is not fuzzy.

**Compared.** Fixture `partial`: the partial backup, its differential and the log version, with the missing file from
the full, the filegroup's or the partial backup of every file, equal to the whole backups at the same points, as are
the row changes between them. Fixture `partial_parts` (`partial_parts.sql`): a supplier that is a differential, a
filegroup made read-write and read-only again (the older supplier not taken), a striped supplier of two files, a log
version over the parts. Fixture `partial_parts_tde`: a TDE database's supplier and partial, each uncompressed and
compressed at 64 and 128 KB, in every pair.

**Not measured:** a FILESTREAM container supplied by another backup (built; tested on copies of a full with their trailers
changed, a filegroup backup of the container alone among them: whether the server writes a ReadOnlyLSN for a container is
not seen, and with none it is not supplied); a supplier or a partial WITH ENCRYPTION.

## E13 -- a differential whose files have different bases, as built (2026-12-25, SQL Server 2017, 2019, 2022, 2025)

The first part of the plan's 3c. A file or filegroup backup that is not `COPY_ONLY` is its files' differential base from
then on. The next differential of the whole database holds the changes of those files since it, and of the others since
the full.

**Measured** (fixture `file_diff`, `test/backup/gen/file_diff.sql`; the same on the four versions unless said):

- The set names no base: SCIN +260 and +272 are zero (HEADERONLY's DifferentialBaseLSN and GUID are NULL). Each file's is
  in its SFIN at +170. A file added since the last full has none (zero): the differential carries it whole.
- A pass may lie in **several data streams** of one MSDA block (MQDA, with APAD between them), two or three here. They are
  not one per base: with two bases the pass was one stream, and on 2017 a file's extents lay in two. No extent was in
  two of them.
- Every base may be a file or filegroup backup, that of the primary data file too: no full of the whole database is then
  needed.

**Decisions.**

- Such a differential is a version of a history when all its bases are among the files. Its full is the base of the
  primary data file; the others are its `parts` (E12's `HistoryPart`), shown in `part_files`. A file backup that is a
  version's full only so is no version itself. With a base missing it is left out with a WARNING that names the file.
- The page index has a base for each file (`PageIndex::SetFileBases`): a page the differential does not carry is read
  from its file's.
- A pass in several streams is mapped by its pages' headers, so it is read whole when opened: neither the rank from the
  DCM nor the search goes over several runs. An extent in two streams is refused.
- Changes: against a state over the same full, a page of a file with a base of its own may have changed whenever it is live
  (`MayDifferFromBase`), for the differential lists no change between the full and that base.
- Of its full only the pages are read, not the catalog: a PRIMARY filegroup of several files may have each backed up by
  itself, and then none holds the catalog alone (`bak_filediff_p`).
- TDE: a base that names no DEK is read under the one its own log's last VLF names (E15), else its version's, passed
  with each read (E12), unless its container was encrypted over pages in clear (2019 on), which need none. One base may
  be of two differentials with the DEK changed between them: each reads it under the right one, the cache or not.
  Backups that hold encrypted pages and name no DEK are 2017's compressed ones at a MAXTRANSFERSIZE up to 64 KB, its
  default.
- A file marked removed that the backup carries all the same, with a base other than the primary data file's, is refused:
  no sample has one.
- By hand (`diff :=`) it is refused, with the advice to give the files as a history.

**Compared** on the four versions: five states (two and three bases, compressed and striped, the log over it, every base a
file backup) equal to the whole backups at the same points, under both layouts; the row changes between every two of
five states equal to those between the whole backups, with and without recovery.

A TDE database's (`file_diff_tde`, 2017 and 2022; not run by default, the lane holds no key): two differentials over one
filegroup's backup, the DEK changed between them, uncompressed and compressed at 64 and 128 KB, equal to the whole
backups in either order, from the cache too.

**Not measured:** one WITH ENCRYPTION, a FILESTREAM or memory-optimized container with a base of its own,
`RESTORE` of the same sequence. Not read: such a differential as the supplier of a read-only file to a partial backup (E12).

## E14 -- a TDE database's compressed backup of SQL Server 2017 and 2016, as built (2026-12-24)

With MAXTRANSFERSIZE above 64 KB these versions compress a TDE database's pages in clear and encrypt the blocks, as 2019
does at any size (087 E4c), in a container that was refused by its flags word: **0x1B**, **0x1F** WITH ENCRYPTION (bit
0x10 where 2019 has 0x20). Up to 64 KB 2017 writes 0x3: the encrypted pages, compressed.

**Measured** on 2017 (14.0), a throwaway container, beside the same script on 2019: a full, one WITH ENCRYPTION, one of
64 KB blocks, one striped over two files, CHECKSUM and MAXTRANSFERSIZE 4 MB, a differential, a log backup, files of up
to four sets; and one full of 2016 (13.0.5026).

- **The header** keeps the wrapped DEK (0x214) and the media label (0x438) where 0x2B does; the blocks are kind 0x61, and
  0x71 WITH ENCRYPTION.
- **The end of the data is in pieces.** The data set is one chain of blocks up to the first descriptor block after the
  log's (or up to the end of the log's own); each later one (an MSTL per VLF, the MSLS: 4 to 9 pieces) is a block of its
  own on the backup's block boundary, after a filemark (SFMB) of its own, with a seek index and a tail record of its own.
  Put after one another the blocks give the data set 2019 writes in one chain.
- **Which filemark is which** is in the common header's attributes: bit 0x40000 is set in the one after a set's data in
  every container looked at (2017 to 2025), and here in each before a piece; the one that ends the data, and the closing one, are
  without it.
- **Only a file's first set is written so.** 2017 writes the sets appended to it with 0x21 blocks, a TDE database's pages
  still encrypted in them, the filemarks as anywhere; it appends other databases' too (2019 refuses, 3098). Appended to
  a container of flags 0x3, a set of that MAXTRANSFERSIZE is 0x21 as well.
- **2017's HEADERONLY WITH FILE = n** lists the first set beside the n-th in such a file; `compare_info.py` takes the row
  of the position asked for.
- **2016 differs twice.** Its seek index names an offset inside a block that is a multiple of 512 (0x332000 and 0x336000,
  both the block at 0x86CC0). Its log stream gives the length of the buffer the log was read into (131074) and stores the
  log alone (12288 bytes and the lead-in): its MSTL's range says how much.

**Built.** `LocateContainerSets` tells the first set's pieces by the filemarks' attributes (`MtfSetBounds::pieces`), only
where the flags say 0x1B / 0x1F, and only of the first set: a read of 52 bytes for each. `BlockChain::parts` holds the chain's
parts, each piece starting with a checkpoint, so no walk crosses from one part into the next. The pass search's bound is
the first part's end. `OpenFamily` clears a set's `tde` where its first block is not under the DEK, so its pages'
encryption is its boot page's to say, as in a 0x3 container. A seek index entry that names the block of the one before
it is marked `inside`: no checkpoint, and no pass's end. `WalkMtf` takes a log stream's length from the MSTL's range where the
claimed one ends past the file or where no stream starts, the range's being shorter. A file cut short after its first set (no
filemark list) has that set's pieces found one after another, so it reads, as in any container.

**Compared:** each of those backups' tables (a clustered one, a heap, `varchar(max)`) equal to an uncompressed backup of
the same state, the full with its differential and the history with the log too, on 2017 and 2019; 2016's two tables
equal to its uncompressed full; every header field of the fixture's ten sets equal to RESTORE's. Fixture `tde_2017`, not
run by default (the lane holds no key).

**Not measured:** FILESTREAM and memory-optimized filegroups in this form; 2016's other backups of it (a seek index whose
first entry for a block lies inside it would be taken for the block's start, and the read refused).

## E15 -- file and filegroup backups of different times, brought to one point by the logs, as built (2026-12-25)

**Measured** (2017, 2019, 2022, 2025; fixture `file_logs`): every file or filegroup backup carries its own log tail,
`first_lsn` the oldest transaction open or the checkpoint, `last_lsn` its end. A transaction open over several of them
gives them one `first_lsn`. `RESTORE`'s rule for the first log backup is the one that holds a file backup's `last_lsn`.

**A log version L** (`BringParts`): the base is the primary data file's backup; every file its set leaves out that no
read-only supplier gives (E12) comes from the newest backup of it, a full or a full with its file differential, that ends
by L's end, of the same family and fork. They are `HistoryPart`s with `brought` set.

- **Path** (`LogPaths`): the log backups from the one that holds the `last_lsn` of the backup that ends first, with no hole,
  though a later backup's tail may hold the same records: under BULK_LOGGED the extents a log backup carries are in it
  alone. Before them one log tail, that with the least `first_lsn` (`OpenedBackup::TailSource`). Redo skips a record by
  its page's LSN, as over any fuzzy backup, so each file takes the records after its own copy.
- A backup the log does not reach is dropped and its files stay left out (E11), a WARNING naming the backup, the files, the
  first such version and the hole. The base alone is a version, of its files.
- **Past a hole** after a full, or with no full, a version is built from the files' backups alone (`AddFromFiles`), and
  only when every file is there: with less the log backup is left out with its WARNING, as before. A file with no backup
  is there when the path's first log backup does not list it: it was added on the path, which holds all of it (E16); not one of PRIMARY, for the
  catalog is read from the copies first and they point into it. A newer backup of another file may shorten the path to log
  backups that list it: the log backup is then left out with its WARNING, though older ones would do.
- **A file added between the files' backups.** One a filegroup got since its backup is carried whole by the filegroup's
  differential, with no base GUID (2017 to 2025), and is taken from there. A log version's first log backups may not
  list a file whose own backup, taken later, is among its parts: it is not one of E16's added files, whose copies are the
  log backups' alone, and every map of the path has it, for the catalog's copies may point into it (an IAM chain of a base
  table did on the four versions, and the version was refused by name). So has one the log backup lists as removed: a point
  in time before its removal reads its tables (refused before).
- **A point in time**: the backups that end by the stop. Carried to the files read again at a refresh while each file still
  has a backup by it (`CarryPoint`).
- **TDE**: each brought backup's pages are under the DEK its own log's last VLF names (`LatestLogKey`), which may be
  another than the version's: `REGENERATE` between two of them. One wrapped by a certificate no secret has, or named by
  no log: that of the version's DEKs which opens the file's allocation pages (a changed certificate leaves the DEK as it
  was). Where none does, only pages whose checksum holds under one are read, and a table with another is refused, the
  missing key named. Those pages also tell which DEK a page's flag stands for, as E7's do for the primary file (a backup
  with that file goes by its own boot page): a file backup taken while the server re-encrypts, right after `REGENERATE`,
  has pages under both, the older one among the DEKs the version's backups were opened with. Measured on 2017 (PAGE_VERIFY
  CHECKSUM and NONE, compressed and not): every row read, but for uncompressed NONE, where the pages under the older DEK
  are passed over with a WARNING when no allocation page is still under it. A secret made or dropped since that settles another DEK has the version opened again
  (`OpenedBackup::RequireKeysHeld`).
- **Changes with no `start_version`** want the end version's full as the older state. Past a hole, and for a differential
  over the primary file's own backup (E13), that is no version: refused, asking for `start_version`.
- **The catalog's copies.** Where PRIMARY has several files, their copies are of different times, and a row a page split
  moved is in both. The copies are no state (`PageStore::LogVersionCopy`): they give recovery's first pass its plan, and the
  final catalog is read over recovered pages, with every check. So one of each repeated row is kept there. A row in neither
  copy is possible too; a base table missed so is refused by name, never read as copied. No sample gave it.

**Compared** on the four versions: every version whose files are all there equal to a whole backup at its end (10 tables:
an open transaction undone, a table dropped and one created between the files' backups, an index moved between filegroups,
a file added), over the first backups, a file differential, a second filegroup backup, and past a hole; points in time
against a whole backup and its logs, and the row changes between versions against those between whole backups (2017 and
2025); strict layout (2017). Under TDE, compressed at the default size, with `REGENERATE` between two of them too (2017 and
2022; 2017's small one committed, `ft_logs_*` of `file_diff_tde`). A two-file PRIMARY's 420 tables and their columns;
the same where PRIMARY and a filegroup each got a file between the files' backups (`fl_n_*`, the four versions). Under
accelerated database recovery (2022 and 2025, a filegroup, the primary file and another filegroup backed up in turn with
transactions of 14,000 changed rows rolled back between every two, a file added): three versions of six tables, each
equal to the whole backup's.

**Left, from the review before the PR.** The automatic sweep passes over the files another backup supplies and those with
a base of their own (E13): a large remote filegroup backup is read by its searches, not as parallel ranges.
`mssql_backup_cleanup_old_files` keeps for good a log backup that only a file backup needs, a primary file's backup that
is no version by itself, and a log backup listed with one of these: the import has not seen them as versions, and the
WARNING gives another reason ("written over the one it held, or appended"). A log backup that a point in time alone goes
through may still be named as left out. Under accelerated database recovery with BULK_LOGGED, the PFS page a log backup carries may be
older than a file's own backup: `row_count` may then be a number where it should be NULL; the rows are not affected.

**Not measured:** `RESTORE` of the same sequences (the whole backups stand for it), FILESTREAM containers. A
memory-optimized filegroup is never backed up without PRIMARY (41347).

## E16 -- files added since the base, as built (2026-12-25, SQL Server 2017, 2019, 2022, 2025)

(E12, E13 and E15 are the partial and file backups' parts.) A file added to a database between a full and the backups after
it made each of these unreadable:

- **A log version.** The log backup lists the file, no data backup holds a page of it ("the file header page is in no data pass").
- **A differential.** Its pass 1 is then **many data streams (MQDA) in one MSDA block**, refused as a layout not known.
  Measured on 2022: with a file that has no differential base, whether or not rows lie in it; not without one, nor after a new full.
  Each stream is shorter than the one before (224, 208, 192 .. 16 groups for 17,922 pages), with a CSUM of its own; the
  extents run through them nearly in order, one here and there after its place; the last is padded with zero groups. A
  striped backup's families each have their own number of them.
- **A memory-optimized filegroup.** The base's boot page names no root (as 2014's never does), and its tables were not read.

**Built.**
- `AllocationMap::AddedFiles`: a log version's files the version below does not list, by their unique id -- an id is
  given again once its file is removed --, each with the log backup it came with. Copies of their pages are only the
  extents that log backup and later ones carry (`PageIndex::InLogExtents`); an allocation page not among them says that nothing is in use. The rest
  is recovery's, which has the page from its FORMAT_PAGE.
- A pass of several streams is mapped by its headers, and with it every pass of the set: it is read once through at the open, where
  another differential's pass 1 is ranked from its DCM pages.
- A boot page that names no root, in a backup with no checkpoint file, is a checkpoint with no tables; the logs give the
  rest. 2014's stays refused by name, with a container or without: it names no root where there is one, and its log's
  records of such tables have not been measured.
- A file added under the id of an earlier one of the path: the version does not resume from a redo stage (spec 090 C2b)
  of before that log backup, whose run read the earlier file's pages.

**Found on the way, not only of added files:** the rows of a minimally logged load past the first 8,088 pages of a file
(63 MB), changed later in the log, left their table unrecovered at a log version ("changed by the tail with no copy to redo it over"). The log backup
carries the loaded extents and each file's first one, with its first PFS page; the later PFS pages it does not carry, and the older copies call
those pages free. `PageStore::FetchForRedo` gives recovery such a page as copied; the log's PFS records decide its allocation.
Nor does any backup carry that later PFS page of a file that was shorter in the full and grew past it in the log (`grown_file`,
review of #928): the load's rows were refused so, and every table with an extent that holds such a PFS page once a log
backup carried the file's grown header ("page 3:8088 is live, and the backup carries no copy of it"). Past the
end the file had in the data backup (`AllocationMap::DataEnd`: its Size, or its last allocated extent's end) a page has a
copy only in a log backup's extents or in that backup's own passes (`MayHoldCopy`): an allocation page with none says that
nothing is in use, and a reader that meets it in an extent passes it by; below that end it is still an error. What a full
under a differential holds past the differential's end is of before a shrink, and is not asked for. A page the log
changed whose PFS page is in no backup, and of which the log's PFS records say nothing, still leaves its table unrecovered.

A live file listed as removed (SFIN flag 0x20) under an id used again was looked for and not met (2017, 2022): a file
added in the same log interval takes another id, the removed one's only after the log backup, which does not list the removed
file at all; and the server refuses to empty a file with bulk-changed extents before a log backup.

**Compared** with RESTORE, every version and applied to a DuckLake: `added_files` on the four versions, `added_mem` on 2022 and
2025 (on this Mac the 2017 image's server dies making any memory-optimized table; the lane compares it there). The striped differential was
equal row by row to the plain one.

**Over a partial backup** (fixture `added_reused`, 2022): the tables in the file it leaves out stay refused by name, though the
log writes to them and a log backup carries extents of the file; a file added under its id later is read whole. The server
gave the id again only after a log backup taken since the file's removal (the script without it: another id), and that log
backup does not list the file. So one log step never both drops a left-out file and lists another under its id;
`LeftOutBelow` tells the two apart should one do it, untested.

**Not measured:** an IAM chain of a loaded heap that goes on, past 8,088
pages, in a page the log backup does not carry (it would be refused by name); a split differential of a TDE database.

## E17 -- backups in blocks of 512 bytes and 1 KB, as built (2026-12-27, SQL Server 2022; 2025 for the fixture)

A server takes the disk's sector for a backup's blocks when no BLOCKSIZE is given: 512 bytes on a disk of 512-byte
sectors. Every backup of 512-byte blocks was refused; those of 1 KB read. Measured on a loop device of such sectors:
twenty backups at each of the two sizes -- plain, compressed, encrypted, of a TDE database, striped, differentials, logs,
written over (INIT), three sets a file (NOINIT).

- **The media label takes 1 KB at least**: a block, and two at 512 bytes, in a plain file (the TAPE block) and in a
  container (its output). BackupSize counts it for the first set, whatever the layout; one written over with INIT and a
  later set leave it out.
- **The head's filemark** is at the first block past the header and the label. At 512 bytes: 1024, plain and
  compressed; 1536, a TDE database's compressed; 2048, encrypted and stored. At 1 KB: 1024, or 2048 for the last two. Media names that
  do not compress (128 and 255 CJK characters) leave the label stored: 2048, and 2560 / 3072 (at 512 / 1 KB) for a TDE
  database's, in a block of kind 0x63, or 0x73 under the backup's key too: stored, where E4c saw only compressed ones.
- The rest -- the filemark list, the chain one block after its filemark, the tail -- follows the block size as before.

**Built.** `MediaLabelBytes`, the label's size by the block's: `ContainerBlockSize`'s check and `ReadBackupSet`'s
BackupSize. `HeadFilemarks`: the boundaries up to two blocks, or 3 KB. An encrypted container's label does not say its
blocks without the key, and 1 KB of it is either size: `CheckPositionInClear` takes the one the file's last block fits.

Every one read: its BackupSize HEADERONLY's (46 sets), and the forms of one state of the database the same rows.
**Not measured:** a FILESTREAM database's, and 2016's and 2017's containers written in pieces (E14).

## Plan: what is left to read (2026-12-23)

Asked by the owner: every format and kind of backup read to the maximum. Sizes: S up to a day, M a few days, L more.

**Stage 1 -- on Linux, in the release:**

| # | what | today | to do | size |
|---|---|---|---|---|
| 1 | a TDE backup during a key change | -- | **done, E7** | S |
| 2 | ZSTD + TDE + `WITH ENCRYPTION` | refused: flags word `0xAF` not seen (087 E4c) | a sample from 2025, admit it, a fixture | S |
| 2a | a compressed TDE backup of 2017 with MAXTRANSFERSIZE above 64 KB (2016 the same, by its samples) | *built 2026-12-24*: flags word `0x1B` (E14) | | M |
| 3a | a partial backup alone | -- | **done, E11** (its differential and logs too) | M |
| 3b | a partial backup with the read-only filegroups' | -- | **done, E12** | M |
| 3c-1 | a differential whose files have different bases | -- | **done, E13** | M |
| 3c-2 | file / filegroup backups and their differentials in a history | left out with a WARNING beside a full; without the primary file refused | **done, E15** | L |
| 4 | a columnstore's log versions under ADR | -- | **done** (spec 090, *Clustered columnstores along a chain*) | M |

**Stage 2 -- proposed:**

| # | what | today | size |
|---|---|---|---|
| 5 | backups of SQL Server 2016 and older | tried, never checked (measured on database versions 869, 904, 957, 998) | S to measure, then by what it shows |
| 6 | a history across a restore's fork | the log over the fork point is left out, and those after it until a new full or differential | M |
| 7 | tables recovery calls `unrecoverable` (a deleted row put back under a string key, among others) | read as copied, with a WARNING | first a list with how often each occurs |
| 8 | a key changed along a log chain (blocks under 4 KB: E17) | read by the general rule, not measured | S |

**Stage 3 -- samples from SQL Server on Windows** (asked of the session that has the Azure lab, 2026-12-23): QAT_DEFLATE
(#822); FILESTREAM and FileTable (first the database's other tables, then the files); Always Encrypted columns; 2008 R2
to 2016 for item 5, and their full-text files. The first samples came the same day (2022, 16.0.4255.1):
- FILESTREAM: no backup of such a database opens, `mssql_backup_info` included ("a PH6S file record's piece leaves its
  1-byte file") -- before the refusal by file type this spec describes. To be read first, ahead of item 3.
- Always Encrypted: the whole table is not decodable ("stored as a variable column, which its type is not"), its plain
  columns too. First step: the ciphertext as BLOB, the other columns as they are. **Built 2026-12-23**
  (E10).

**Not planned:** other vendors' formats (LiteSpeed, Redgate). A snapshot backup (`METADATA_ONLY`, 2022 on) holds no pages
by its documentation: to be checked, then named in its error.

**Order:** 2; 3a, 3b, 3c; 4 (agreed with spec 090's session); the Windows samples as they come, with item 5; 6 to 8.
**Open for the owner:** whether item 5 is in the release (proposed: yes). A partial backup lists the tables it does not
carry (E11, as proposed).

## Tasks

1. Part 1 (≈ 4 d), **done 2026-12-18** (§ Part 1 as built):
   - D2: the filemark list, set location for plain and container families, and a set's layout;
   - D1: `position` everywhere;
   - D4: the history;
   - D5: the cache key;
   - D3 per DQ-1;
   - the `sets` fixture, the oracle lane's FILE = n, the tests, and the docs ("What is refused", the function rows).
2. Part 2: **measured 2026-12-21** (E4); step A and step B-1 **built 2026-12-21**, step
   B-2 **2026-12-22**; B-3 **2026-12-23** (their task list there).
3. Part 3: measure, then build (≈ 2-3 d). **Measured 2026-12-19**: not written on Linux (§ Part 3 measured); **built
   2026-12-23** from a sample made on Windows (E9).
4. Part 4, after C2a (≈ 1 w). **Built 2026-12-19** (E2, § Part 4 as built).
5. Part 5, after C2a (estimate after E10 is read again). **Built 2026-12-19** (E3, § Part 5 as built).
6. Always Encrypted columns as their ciphertext. **Built 2026-12-23** (E10).

## References

- website/docs/reading/backups.md, "What is refused".
- Spec 085 (MTF, the SSET / SFMB / ESET blocks; `mssql_backup_info`'s `position`).
- Spec 097 (DQ-41's chain, the resync, `LocateFilemarks`).
- Spec 090 D11 (*Storage forms*: the striped tail), D12 (the history's log versions).
- Spec 087 D9, E10 (the TDE log).
