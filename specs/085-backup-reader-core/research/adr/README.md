# Backups of a database under accelerated database recovery (ADR)

Measured 2026-12-22 on SQL Server 2019, 2022 and 2025 (docker images of `test/backup/gen/images.txt`).
`adr_measure.sql` made the backups (run in place of `table_kinds.sql` by a scratch copy of `generate.sh`), `adr_proto.py`
is the prototype that reads them. Its paths are those of the session that wrote it.

## The bug

Under ADR a large rollback is logical: the pages keep the aborted transaction's rows and the server finds each row's
earlier version as it reads. The backup reader returns the pages' rows. No WARNING, `fuzzy_status` is `consistent`.
`recovery := true` answers the same (measured by session 090).

- A rollback of 100 rows was undone on the pages; one of 1,000 rows was not.
- `ROLLBACK TRANSACTION <savepoint>` in a transaction that commits leaves aborted rows as well.
- It lasts until the server's cleaner has gone over the pages.

## Which transactions aborted

`LOP_XACT_CKPT`, written by a checkpoint; found in the log of a full, a differential and a log backup.

| context | holds |
|---|---|
| 0x16 | transactions aborted whole: the fixed part is 24 bytes, then the elements of a row record (u16 count at 24, u16 lengths from 26, data from 28): one element of 80-byte entries, the xid first (6 bytes). 8 and 9 entries seen |
| 0x26 | transactions with an aborted part (a savepoint): the same head; the entry holds the xid and, at bytes 32 and 36, the first and last nested id (3, 6 seen). One entry seen |

The two lists together had as many entries as `current_aborted_transaction_count`, except 2019's and 2022's log backup,
whose last list is one short: a transaction aborted after that checkpoint. It is in the log's own records:

- `LOP_ABORT_XACT` in context 0x16 (`LCX_CTR_ABORTED`): a rollback left to the version store; one undone on the pages has
  no context.
- op 0xF4 (`LOP_CTR_NEST_ABORT`): a rollback to a savepoint, the first and last nested id u32 at bytes 24 and 28.

0x26 is `LCX_CTR_NEST_ABORTED`, 0x23 `LCX_OFF_ROW_PVS` (names by `fn_dblog`, 2022).

**The boot page says whether to look**: byte 1752 of its record (page offset 1848): bit 1 ADR on, 2 it was on, 0 never.

## The row's version tag

The 14 bytes statusA 0x40 announces: `u32 A, u16 F, u16 S, 6-byte xid`. It follows the record's body; in a version
ghost (0x4E) it is at byte 1. The low 5 bits of F are the kind, the
11 above them the number of bytes after the tag that are the version before (not where A's top bit is set):

| kind | the earlier version |
|---|---|
| any, A's top bit set | in `sys.persistent_version_store`: page `A & 0x7fffffff`, file F (the whole u16, no kind in it), slot `S & 0x1fff` (below). The row there has the whole earlier record in `row_version`, with a tag of its own, and the nested id that changed it in `subid_push`. A long version goes on in the row `sec_version_rid` names. A PAGE table's stored versions are in ROW form |
| 1 with S = 0xfffc | of length 0, the record itself: a delete that changed no byte. Of another length, the whole record before: a short row's, where a difference would be longer (18 tables of short rows, clustered and heaps, uncompressed, ROW and PAGE, on 2019, 2022 and 2025). A is the nested id |
| 2 | a difference after the tag: u32 count (0 to 8 seen; 0: only the tag changed), per part u32 new length and u32 old length, then per part u16 new offset and u16 old offset, 4 bytes a part not understood, the old bytes of each part: they begin at 4 + 16 * count (1,000 rows of each count from 1 to 8 on 2019, 2022 and 2025). A is the nested id |
| 3 | none, the row was inserted. A is the nested id |

**Bit 0x2000 of S is no part of the slot** (2026-12-26). It was met before in tags beside their row (0xfffc and 0xdffc),
and is set in tags that point to the version store too: those of rows a transaction loads into an empty clustered table
and then updates (of 300, 257 uncompressed, 237 ROW and 225 PAGE, the same on 2019, 2022 and 2025; none met where the
table had rows). Taken for a part of the slot, the version was not found and the aborted row was read. What the bit says
is not known.

**A difference of a heap's moved row is of its record without the back pointer** (2026-12-26): the variable column that
holds it is not counted, the ends are 2 less, and with no other variable column the section is not there. Applied to the
record as it lies, the difference is 2 bytes off. ROW and PAGE records need nothing: their back pointer is after the
values. Measured with 16 kinds of change of a heap's forwarded rows on 2019, 2022 and 2025 (`adr_versions`; the version
cleaner run before, as a row with a tag keeps its version in the version store), and a random workload of 30 rounds on
each, whose every table equals RESTORE's rows at 15 full backups.

What lies beside a row of a PAGE page is of the row's ROW form, not of the page's bytes: the page may have been compressed
after the change (found by session 090; k_late and w_late of the adr fixture). A row that had a tag already when it was
changed keeps its version in the version store. Bytes past the length are leftovers. A CD record is padded to 9 bytes, and its difference is of the padded one. Only the
kinds above were met.

## Reading a row

1. No tag, or a transaction that did not abort: the row is as it stands (a ghost is no row).
2. Aborted: kind 3, no row; kind 2, put the old bytes back; kind 1 of length 0, the record as it is, a row again; kind 1 of another length, or the version store's, take the earlier record and start again from 1.

A forwarding stub has no tag; the forwarded record is resolved. A ghost whose transaction aborted is a row again.

**A ghost forwarded record** (FixedVar `62 01`: type 1 with bit 0 of statusB; CD type 5) has a back pointer and a tag and
no column. A heap's moved row leaves one when it is deleted, and also when it moves to a third place. The stub at the
back pointer tells them apart: it names this place, the row was deleted here, and an aborted delete is followed to its
version; it names another, the row is read there and this record is none. Under RCSI alone a committed one lies on the
pages too.

**A live forwarded record no stub names** is no row either (2026-12-25, `adr_chain` on 2019). An aborted transaction moved
two rows of `dbo.hr` a second time, and the log holds no delete of their records at the place before, where the 75
others it moved so have one. Both rows had been put back there by the version cleaner before; that this is why is not
checked. The server reads a moved row where its stub says. So under row versions a forwarded record is a row only where
the stub at its back pointer names it, or where what the stub names does not hold the row (copies of two moments, read
with no recovery). The ghosts' rule above is the same one.

**LOB fragments** have the same tag after their length (u16 at 2). A deleted one is of type 7 (the header and the tag) or
type 6, whole.

**Row counts**: a logical rollback does not put back the count of `sysrowsets` (5,334 kept for a table of 6,000 rows);
the server's `sys.partitions` says the same number. After a RESTORE on 2025 some counts change again.

**No tag means as stored**: from 2022 the server puts committed rows back on the pages by itself (ops 0x7B, 0x7D; session
090), and drops the tags.

The prototype gives the server's row count and its sums of `id`, `v` and `LEN(s)` for 7 tables on each version: updates,
deletes, inserts, several changes of a row in one transaction, a heap's forwarded rows, a savepoint, values of 3,500 bytes.

Memory: the lists and a bounded cache of version store pages. No transaction's rows are held.

## DDL rolled back: the system tables keep it too

`adr_ddl_measure.py` writes the script: each statement rolled back alone, and beside an update of 5,000 rows, whose
transaction then stays aborted. The reader's answers are the same on 2019, 2022 and 2025:

| rolled back | beside the update | alone |
|---|---|---|
| `ADD` a column | the column is listed | right |
| `DROP COLUMN` | the column is gone, the table is not read | right |
| `ALTER COLUMN` int to bigint (rewrites the rows) | listed as bigint, the table is not read | the same |
| `DROP TABLE` | the table is missing | right |
| `sp_rename` | listed under the new name only | right |
| `CREATE TABLE` | the table is listed | not made |
| `TRUNCATE`, `TRUNCATE` and a load, `REBUILD` as PAGE, `CREATE CLUSTERED COLUMNSTORE INDEX` | rows right | rows right |

So the system tables' rows have to be resolved before a table's shape is known. The version store is not in the way: a
tag of kind 1 is a physical address, and the prototype follows it without the catalog. `adr_sys_proto.py` checked it on
all three versions: rows of `sysschobjs`, `syscolpars`, `sysidxstats`, `sysiscols` and `sysobjvalues` carry the same tags,
and resolved they give every table's name and columns as the server does, none missing and none extra. The rows of
`sysrowsets`, `sysallocunits` and `sysrscols` carried no tag at all; the rolled-back TRUNCATE, REBUILD and columnstore index
read right, so these tables seem to be undone on their pages.

The tags, the lists and the version store row's columns the prototype uses are laid out alike on the three versions.

## Not measured

`persistent_version_store_long_term`; a list over several records; transactions open at the backup's end; what the version
store's reads cost on a remote backup.

The prototypes (`adr_*.py`) read their backups from `work/`, a directory of the generated fixtures' copies.
