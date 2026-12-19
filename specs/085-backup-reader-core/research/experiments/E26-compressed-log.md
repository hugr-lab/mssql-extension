# E26 — ROW and PAGE compression in the log: what a redo of compressed rowsets reads

**Question** (spec 090 PR 4, 2026-12-10). Restore mode guards a ROW- or PAGE-compressed unit with records in
the tail and reads its table as copied. To recover it instead, redo and undo must apply the tail's records to
compressed pages. E6§5 expected that byte-range redo applies to CD records as they are, and that the page
dictionary and anchor (the compression-information record, CI) need operations of their own. Before building,
this experiment asks:
- Which log operations change compressed pages, and how is a change of a page's CI logged?
- In what form do the records' images arrive: the stored (CD / PAGE) form, or something else?
- Where do `MODIFY_ROW` / `MODIFY_COLUMNS` offsets point in a compressed record?
- What does a ghost of a CD record look like?

**Method** (2026-12-10). Two throwaway containers on the images `test/backup/gen/images.txt` pins:
SQL Server 2022 16.0.4305.5 (RTM-CU27-GDR) and 2025 17.0.5035.5 (RTM-CU10). The same script on both:
- **Database.** `e26`, FULL recovery, a full backup taken before the workload.
- **Tables, 2,000 rows each:**

  | table | form |
  |---|---|
  | `r_c` | ROW, clustered on `int` |
  | `p_c` | PAGE, clustered on `int` |
  | `p_vk` | PAGE, clustered on `varchar(20)` |
  | `p_h` | PAGE heap |
  | `r_h` | ROW heap (created; the workload did not touch it) |

  Values share prefixes and repeat, so pages get an anchor and a dictionary.
- **Workload**, each step a named transaction:
  - `b1`, an insert in the middle;
  - `b2` / `b3`, an update of the same length and one that grows the record;
  - `b4`, a delete;
  - `b5`, a transaction rolled back after an update, a delete and an insert (on `p_c` only);
  - `b6`, 1,500 rows appended, which fill pages and so make the server compress them;
  - `b7`, 40 wide rows into the middle, which split pages;
  - `b8`, a heap's insert, update and delete.

  The steps ran on `p_c` (all of them) and `r_c` (`b1` – `b4`). `p_vk` and `p_h` took an insert, an update and a
  delete each.

  On 2022, a key collision stopped the first run's split step and rolled its inserts back; the script went on. The
  heap's step then ran twice, its update and delete finding no row the second time: `p_h` holds 2,001 rows there.
  Update cases `m_<table>_<id>` ran on 2022 only, for the modify check below: same length, grown, shortened and
  replaced on `p_c` (four), and three of them on `r_c`.
- **Read back:**
  - `fn_dblog` with the raw `[Log Record]` (`sqlcmd -y 0`: without it the column is cut at 256 characters,
    which first looked like a different element layout);
  - every data page through `DBCC PAGE (…, 2)`;
  - each row's slot through `%%physloc%%`.
- **Prototypes** (Python, kept out of the repository, as E22 / E23's):
  - one rebuilt every record of every page from the row's values and, on a PAGE page, its CI;
  - one applied the logged modifies to before-images taken by `DBCC PAGE` and compared them with the after-images;
  - for a ghost, trace flag 661 kept the ghost of a deleted row.

## The operations

The row operations are the uncompressed ones: `INSERT_ROWS`, `DELETE_ROWS` (`LCX_MARK_AS_GHOST`, `LCX_HEAP`),
`EXPUNGE_ROWS`, a split's `DELETE_SPLIT` and `MODIFY_HEADER`, `FORMAT_PAGE`. An update writes:

| rowset | update logged as |
|---|---|
| ROW | `MODIFY_ROW`, its offsets into the stored CD record |
| PAGE (clustered or heap) | `MODIFY_COLUMNS`, its offsets into the record's **ROW form** (below) |

PAGE compression adds one operation of its own: **`LOP_COMPRESSION_INFO`**, context `LCX_CLUSTERED`. It belongs to
no transaction (transaction id 0, so no BEGIN), has slot −1, and comes in three kinds (fn_dblog's
`Description`), measured the same on both versions:

| kind | when | payload after the 52-byte fixed part |
|---|---|---|
| `Compress_Page` | a page of a PAGE rowset fills and the server compresses it, or compresses it again with a new CI | `u16` 1, `u16` length, the new CI record (header, anchor record, dictionary: E23's layout), padding to 4 |
| `Copy_CompressionInfo` | a split copies a page's CI to the new page, before the moved rows | the same: the CI copied |
| `Reset_PageModCnt` | the CI's modification count reset | 4 bytes, zero |

**A `Compress_Page` logs the CI only.** The page's records, re-encoded against it, are not logged. On page
`(1:370)`:
- 227 rows were inserted one by one;
- then came `Compress_Page`, 180 bytes;
- then the next `INSERT_ROWS` into slot 227.

The server's own redo re-encodes the page.

**The CI the log carries equals the page's CI**, except for bytes 1–2. Those hold the modification count, which
the server raises without logging; `Reset_PageModCnt` sets it back to 0, after which the bytes were equal. No
reader decodes by the count.

## The images: ROW form, but a split's moves

A row image is in **ROW form** (E22's CD record, no prefix, no dictionary symbol) in every record but a split's
moves:
- **Inserts.** A user insert into a PAGE page logs the ROW-form record. On page `(1:370)` it did so before and
  after the page was compressed, and the page then stored the row in PAGE form.
- **`MODIFY_COLUMNS`.** On a PAGE rowset it carries its ranges as (offset, length) in the ROW form.
  - `p_c` id 510, `n` 51 → 52: the range is offset 6, length 1, `b3` → `b4`. That is the byte of `n` in the
    ROW form; in the stored PAGE form, offset 6 holds the dictionary symbol of `v`.
  - A grown `v`: the range starts at offset 10, the ROW form's long region. The server changes the row in ROW
    form and compresses it again.
- **A split's moves.** The multi-row `INSERT_ROWS` that follows a `Copy_CompressionInfo` carries the moved records
  as they were stored, in **PAGE form**: dictionary symbols (CD code 12), prefix-coded values. They are encoded
  against the CI just copied.

The **last byte of these records' 62-byte fixed part (offset 61)** tells the forms apart. The fixed length is the
record's own (a `COMPRESSION_INFO`'s is 52); the byte was read only on the five compressed tables here:

| byte 61 | records | 2022 | 2025 |
|---|---|---|---|
| `0x10` | a split's moves into a page of a PAGE rowset that has a CI: images in PAGE form | 3 | 3 |
| `0x20` | every `MODIFY_COLUMNS` of a PAGE rowset, the heap's included: ranges in ROW form (the follow-up below found it on a PAGE heap's `MODIFY_ROW` too, on a page with a CI; spec 090 PR 4c's `page_window`, on pages with none as well) | 10 | 6 |
| `0x00` | every other insert, delete and `MODIFY_ROW` of the tables' rows, and a ROW rowset's split moves | 1,579 | 1,555 |

(Counted over the data and ghost contexts, PFS and index interior records aside.) By table, operation and whether a
compensation record (review of #771):

| table | operation | byte 61 | compensation | 2022 | 2025 |
|---|---|---|---|---|---|
| `p_c` | INSERT_ROWS | 00 | – | 1,551 | 1,542 |
| `p_c` | INSERT_ROWS | 00 | yes | 1 | 1 |
| `p_c` | INSERT_ROWS | 10 | – | 2 | 2 |
| `p_c` | DELETE_ROWS | 00 | – | 3 | 2 |
| `p_c` | DELETE_ROWS | 00 | yes | 10 | 1 |
| `p_c` | MODIFY_COLUMNS | 20 | – | 7 | 3 |
| `p_c` | MODIFY_COLUMNS | 20 | yes | 1 | 1 |
| `p_vk` | INSERT_ROWS | 00 / 10 | – | 1 / 1 | 1 / 1 |
| `p_vk` | DELETE_ROWS, MODIFY_COLUMNS | 00, 20 | – | 1, 1 | 1, 1 |
| `p_h` | INSERT_ROWS | 00 | – | 2 | 1 |
| `p_h` | DELETE_ROWS, MODIFY_COLUMNS | 00, 20 | – | 1, 1 | 1, 1 |
| `r_c` | INSERT_ROWS | 00 | – | 2 | 2 |
| `r_c` | DELETE_ROWS | 00 | – | 2 | 1 |
| `r_c` | MODIFY_ROW | 00 | – | 5 | 2 |

2022's extra records are, by their transactions:
- the `m_*` cases: `p_c`'s four `MODIFY_COLUMNS`, `r_c`'s three `MODIFY_ROW`;
- the first run's split step (`b7_split`), whose collision rolled back the rows it had inserted: `p_c`'s nine inserts
  and nine compensating deletes;
- the ghost check below (a `DELETE` of id 550 on `p_c` and on `r_c`, run on 2022 only);
- the heap's step run twice: `p_h`'s second insert (its update and delete found no row).

The rolled-back transaction (`b5`, on `p_c`) gave one compensation per change: a `MODIFY_COLUMNS` 0x20, a
`DELETE_ROWS` 00 for the insert, and an `INSERT_ROWS` 00 for the delete.

A PAGE heap's pages had no CI. The server page-compresses a heap only on a rebuild or a bulk load, so DML
leaves it ROW-form. Its `MODIFY_COLUMNS` still carries `0x20`; there the ROW form is the stored form.

## A page's encoding is a function of its CI

For every page, every record was rebuilt from its row's values (ROW form, E22) by one rule, and compared with
the stored bytes. The rule, per column value V:
- a column with an anchor value A: V equal to A is EMPTY (code 1); otherwise the value is the length of V's
  common prefix with A (one byte, or two with the top bit set) followed by the rest of V;
- a column with no anchor value: V as it is;
- then, if those bytes equal a dictionary entry, code 12 with the entry's index.

The record is then laid out as E22 says. One detail E22 did not state: with an odd column count, the CD array's
unused high nibble is **1**. "Byte for byte" is up to the record's structural end: a record padded to E22's 9
bytes keeps whatever its padding held, which was not compared.

| table | pages (CI / none) | values agreeing | records equal byte for byte |
|---|---|---|---|
| `p_c` | 7 / 1 | 10,620 of 10,620 | 3,540 of 3,540 |
| `p_vk` | 4 / 0 | 4,000 of 4,000 | 2,000 of 2,000 |
| `p_h` | 0 / 7 | 4,002 of 4,002 | 2,001 of 2,001 |
| `r_c` | 0 / 10 | 6,000 of 6,000 | 2,000 of 2,000 |

2022 above; 2025 the same, but `p_h` has one row fewer (its insert of the workload ran once there). Rows inserted
after a `Compress_Page` agree too: the server encodes them against the page's CI at the insert.

## The modifies on the stored and ROW forms

The prototype applied each update's logged modify to the before-image and compared the result with the after-image:
- **ROW rowset.** `MODIFY_ROW` (offset at +56, size at +58, the after-image in element 1) on the stored CD record
  gives the after-image for an update of the same length, one that grows, and one that shortens. The shortened
  record ends where its own structure says; the page keeps the old bytes beyond it.
- **PAGE rowset.** `MODIFY_COLUMNS` ranges applied to the stored PAGE form do **not** give the after-image. They
  apply to the ROW form, as above; the server re-encodes after.

## A ghost

A deleted row of a clustered CD rowset, kept by trace flag 661, is the record with header type bits 2–4 = 3
(`0x0d`, or `0x2d` with a long region), its columns kept. This is E22's ghost type. It looks the same in a PAGE
record (`0d03c3…`, its dictionary symbol kept) and a ROW one.

## What this means for spec 090 PR 4

A redo that keeps a compressed page's records in **ROW form** reads the log as the log is written, and the page is
**rendered in PAGE form again** against its current CI by the rule above. A page in ROW form does not fit: `p_c`
holds about 440 records a page compressed, `r_c` about 200 in ROW form, and the recovered page must fit the 8 KB
the server's did (review of the write-up). The server encodes the same records against the same CI, so the
rendered page fits where the server's did:
- **A copy.** Its PAGE records are turned into ROW form against the copy's CI. 086's decoder gives each value's
  ROW form; a CD writer lays the record out.
- **Images:** ROW form; byte 61 `0x10`: PAGE form, turned into ROW form against the page's current CI.
- **`MODIFY_ROW`** (ROW rowset) and **`MODIFY_COLUMNS`** (PAGE rowset): byte ranges on the ROW form, as on an
  uncompressed record.
- **`COMPRESSION_INFO`:** `Compress_Page` and `Copy_CompressionInfo` set the page's CI, and the latest CI stays in the
  page's state through to the render. It has two uses: a `0x10` image is decoded against it, and every record of the
  page is encoded against it at the render (review of #771: a CI kept only for the `0x10` images would leave a page
  compressed after its copy, and with no split, rendered against a stale CI or none, and overflowing).
  `Reset_PageModCnt` changes nothing a reader reads.
- **A ghost:** CD type bits 3, and back to 0 when undone.
- **A rendered page with a CI** carries it at offset 96 (typeFlagBits `0x80`) and each record in PAGE form,
  encoded by the rule above; one with none (a ROW rowset, a PAGE heap under DML, a page never compressed) is
  rendered in ROW form. Records are byte-equal to the server's per record; the page's layout (record order on the
  page, free space) is the renderer's own, as for uncompressed pages.
- **New code**: a CD record writer (E22's layout, the unused nibble, clusters, the long region, a version tag, a
  back pointer, the 9-byte minimum) and the PAGE encoder; 086's `CdRow` gives a value's ROW form today only inside
  its read (`RebuildFromPage`), so that step is to be exposed.
- **Undo** works on the same ROW-form images. A key is read from a record's ROW form.

## Not covered here

- **Rows** of more than 30 columns (cluster arrays), version tags (row versioning), LOB columns, `nchar` (SCSU),
  `decimal` (vardecimal). E22 / E23 measured their stored forms; their log images are taken to follow the same
  ROW-form rule. The oracle fixture of PR 4 checks them against RESTORE. A uniquifier was not covered here; the
  follow-up below measured it, a column of the key element (`r_u`).
- **A PAGE heap compressed by a rebuild or a bulk load** (pages with a CI, then DML): not produced here; measured
  below.
- **Index interior pages** of a compressed index: their records are logged as uncompressed ones were
  (`LCX_INDEX_INTERIOR`); recovery reads leaf pages.
- **2017 and 2019**: the oracle lane's.
- **Whether a `Compress_Page` can take a page's CI away** (a page compressed again for no gain): not seen.

## Follow-up: the combinations E26 did not produce (review of #771)

**Method** (2026-12-10, SQL Server 2022 16.0.4305.5 and 2025 17.0.5035.5, the same containers):
- **Database.** `e26b`, FULL recovery, a full backup taken before the workload.
- **Tables:**

  | table | form |
  |---|---|
  | `r_c` | ROW, clustered on `int` (`k`, `a`, `s varchar(40)`, `n int NULL`) |
  | `p_c` | PAGE, clustered on `int` (the same columns) |
  | `r_vk` | ROW, clustered on `varchar(20)` |
  | `p_vk` | PAGE, clustered on `varchar(20)` |
  | `r_u` | ROW, a non-unique clustered index (a uniquifier) |
  | `r_h` | ROW heap |
  | `p_hci` | PAGE heap, rebuilt after its rows were loaded, so its pages hold a CI |

- **Workload**, each step a named transaction:
  - one-column and three-column updates;
  - an update to NULL;
  - a rolled-back transaction (two updates, a delete, an insert) on `r_c` and on `p_c`;
  - on `r_h`, a row grown past its page (forwarded), a delete, the forwarded row grown again, an insert and a
    shortening;
  - on `p_hci`, an insert, a one-column update, a two-column update that grows the row (forwarded), a delete, and
    241 rows grown at once.

**The record kinds are identical on 2022 and 2025** (operation, context, byte 61, compensation, fixed length,
opcode):

| records | byte 61 | form of the images or ranges |
|---|---|---|
| ROW clustered: `MODIFY_ROW`. A three-column update is still one `MODIFY_ROW` (26 bytes at @58), and so is its compensation | 00 | the stored record, which is the ROW form |
| PAGE clustered: `MODIFY_COLUMNS` and its compensation. The compensation has no key element: element 2 is empty, with no locks | 20 | ROW form |
| inserts, deletes and their compensations, on both rowsets | 00 | ROW form (a compensation insert over its ghost carries E27's @58 = 0x0002) |
| ROW heap: an update growing a row writes the forwarded record as an `INSERT_ROWS` (CD type 4, its back pointer at its end) on another page, a `MODIFY_ROW` of it, and a `MODIFY_ROW` turning the row into a stub (CD type 2: `09`, page, file, slot) | 00 | the stored record |
| PAGE heap with a CI: an `INSERT_ROWS` | 00 | ROW form. The server stores it in PAGE form against the page's CI (slot 540: dictionary symbol `0c`) |
| PAGE heap with a CI: a one-column update, `MODIFY_COLUMNS` | 20 | ROW form |
| PAGE heap with a CI: a row grown past its page | `INSERT_ROWS` 00, then two `MODIFY_ROW` 20 | ROW form. The forwarded record is stored in PAGE form (a prefix of the anchor). The second `MODIFY_ROW` replaces the whole row by the stub |
| PAGE heap with a CI: 241 rows grown at once | 241 `INSERT_ROWS` 00, 482 `MODIFY_ROW` 20 | as the one row above, for each |
| ROW heap: a delete; the forwarded row grown again; an insert and a shortening | `DELETE_ROWS` 00 (the slot freed), `MODIFY_ROW` 00 (the forwarded record replaced whole, 3,017 bytes), `INSERT_ROWS` 00 and `MODIFY_ROW` 00 | the stored record |
| `EXPUNGE_ROWS` (`e26b` and E26's ghost cleanup) | 00 | by slot |
| `DELETE_SPLIT` | — | its fixed part is shorter than 62 bytes |

So byte 61 `0x20` marks ranges in the ROW form on `MODIFY_ROW` too (a PAGE heap's, which replaces the whole record).
`0x10` was seen only on a split's moves. No other value of byte 61 appeared: 761 row records on each version.

**`LOP_COMPRESSION_INFO`.** Opcode 0x14 (the record's byte 22), context 0x02 (`LCX_CLUSTERED`), fixed part 52 bytes,
transaction id `0000:00000000`: it belongs to no transaction.
- Its page and unit sit where every record has them: page u32 @24, file u16 @28, unit u32 @32 and u16 @46. The reader
  takes the unit from a fixed part of 48 bytes or more. The slot @30 is −1.
- u32 @48 is its kind: 1 `Compress_Page`, 3 `Copy_CompressionInfo`, 0 `Reset_PageModCnt`. All 8 of E26's records and
  `e26b`'s 1 agree, on both versions.
- `e26b` logged one, a `Copy_CompressionInfo` for `p_c`'s new last page.
- No `COMPRESSION_INFO` on a heap's page was seen: a heap's CI came from its rebuild.

**Element 2 of a modify on a compressed clustered rowset is a CD record of the key**, in ROW form, the same for ROW and
PAGE:

| table | key | element 2 |
|---|---|---|
| `r_c`, `p_c` | 101 | `19 01 12 e5`: header 0x19 (CD, type 6), one column, CD code 2 (high nibble 1), the int's short form `e5` |
| `r_c`, `p_c` | 102 | `19 01 12 e6` |
| `r_vk`, `p_vk` | `'key-0101'` | `19 01 19 6b65792d30313031`: CD code 9, eight bytes |
| `r_u` | 100, uniquifier 2 | `19 02 22 e4 82`: the uniquifier a column of it, CD code 2, `82` |

So undo matches a compressed rowset's rows by the CD-decoded values of its key's columns. 086's decoder is to read both
this element and a record's ROW form, giving each value in its uncompressed form. E27's comparison then holds as it
does for an uncompressed rowset. The decoder does not read the element today: `ReadCdKind` refuses CD type 6, and
`ReadCdRecord` reads a record on a page only. PR 4b extends it.

**Not produced**:
- a transaction open at the backup's end on a compressed table (the reader's undo is not run here): PR 4b's and 4c's
  fixtures;
- byte 61 values other than 00, 10 and 20;
- a `0x10` image into a page with no CI;
- `0x20` on a ROW rowset.

Spec 090 names each of these unrecoverable (D7).
