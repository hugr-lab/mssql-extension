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
  - an insert in the middle;
  - an update of the same length, one that grows the record, one that shortens it, and one that replaces the value;
  - a delete;
  - a transaction rolled back after an update, a delete and an insert;
  - 1,500 rows appended, which fill pages and so make the server compress them;
  - 40 wide rows into the middle, which split pages;
  - a heap's insert, update and delete.

  The workload ran on `p_c` (all of it) and `r_c` (the insert, the three updates and the delete); `p_vk` and
  `p_h` took an insert, an update and a delete each. On 2022 a key collision stopped the first run's split step and
  the script went on, so the heap's step ran twice: `p_h` holds 2,001 rows there. Four further update cases,
  `m_<table>_<id>` (same length, grown, shortened, replaced on `p_c` and `r_c`), ran on 2022 only, for the modify
  check below.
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
| `0x20` | every `MODIFY_COLUMNS` of a PAGE rowset, the heap's included: ranges in ROW form | 10 | 6 |
| `0x00` | every other insert, delete and `MODIFY_ROW` of the tables' rows, and a ROW rowset's split moves | 1,579 | 1,555 |

(Counted over the data and ghost contexts, PFS and index interior records aside. 2025 ran no `m_*` update cases.)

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
- **`COMPRESSION_INFO`:** `Compress_Page` and `Copy_CompressionInfo` set the page's CI (used only to read `0x10`
  images); `Reset_PageModCnt` changes nothing a reader reads.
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
  `decimal` (vardecimal), a uniquifier. E22 / E23 measured their stored forms; their log images are taken to
  follow the same ROW-form rule. The oracle fixture of PR 4 checks them against RESTORE.
- **A PAGE heap compressed by a rebuild or a bulk load** (pages with a CI, then DML): not produced here.
- **Index interior pages** of a compressed index: their records are logged as uncompressed ones were
  (`LCX_INDEX_INTERIOR`); recovery reads leaf pages.
- **2017 and 2019**: the oracle lane's.
