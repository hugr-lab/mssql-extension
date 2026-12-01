# Spec 086: compressed row formats and the remaining types

Status: **draft**, 2026-11-05. PR 1 (ROW) built 2026-11-16 from main: the CD format measured in
[E22](measured/E22-cd-records.md). Depends on spec 085. Series overview: `../README.md`.
**Amended 2026-11-13:** the types that cross the TDS wire too (`sql_variant`, `vector`, `hierarchyid`,
`geometry`, `geography`) moved to [spec 093](../093-type-kernels/spec.md), which decodes each once for
both paths (D8a). This spec keeps the storage formats, `xml` and the `json` spike.
Markers as in 085: **(2025)**, **(unverified)**. Sources cited as in 085 (R§, X§, W§, A§, E<n>§);
the owner's decisions as DQ-nn ([decisions.md](../085-backup-reader-core/decisions.md)).

## Problem

Spec 085 reads uncompressed rowstore and the common types, and refuses the rest by name. Real
databases use ROW and PAGE compression widely, and carry `sql_variant`, `xml`, spatial types,
`hierarchyid`, sparse columns, and on 2025 `vector` and the native `json` type. This spec makes them
readable, each one gated by an oracle test against the server's own conversion. The 2025 `json`
binary is undocumented; it is a research task with a gate, not a promise (R§2, X§4).

## Scope

In: ROW compression (the CD record format), PAGE compression (anchor and dictionary), sparse columns
(the column set itself is not read: D7, its sparse columns are read one by one), `xml` (MS-BINXML → text),
and the `json` research spike. The double-byte code pages
(932, 936, 949, 950) moved to 085 PR 2d (D9). `sql_variant`, `vector`, `hierarchyid`, `geometry` and
`geography` moved to spec 093 (2026-11-13).

Out: user CLR types (opaque bytes, W§7: their stored bytes, 085 D13), columnstore (088), the redo of CD
and page-dictionary records (090's follow-up).

## What is known

| item | state | source |
|---|---|---|
| CD record: header, column count, 4-bit CD array, short and long data regions | decoded for integers and strings, verified at every E1 step (2,000–2,199 rows, sign flips, NULL / empty / long, ghosts) **(2025)** | E1§4.9, `experiments/E1/pages_ext.py` `parse_cd` |
| CD integers: big-endian, minimal length, top bit flipped (`0x81` = 1, `0x68` = −24) | verified **(2025)** | E1§4.9, X§4 |
| CD codes 11 (bit = 1), 12 (page-dictionary symbol), clusters of 30 columns, decimals as vardecimal, Unicode compression (SCSU), key columns first | documented by DbReader (MIT, sourced in its PROVENANCE.md); not decoded by us | W§6 |
| PAGE: `typeFlagBits` 0x80, a compression-info record at offset 96 (flags 0x06, anchor record, a dictionary of 4 entries seen), CD records with prefix references | recognised, not decoded **(2025)** | X§4 |
| sparse vector: complex column `0x0005`: u16 kind, u16 n, n × u16 column id, n × u16 end offset, values | decoded **(2025)** | X§4, `tools/pages.py` `sparse_vector` |
| `sql_variant`: `[base type][version 1][properties][value]` | decoded for nvarchar, int, datetime, decimal **(2025)** | X§4, `pages.py` `sql_variant`, E1§6 (defaults: int and varchar only) |
| `vector(n)`: varbinary, utype 255: `a9 01`, u16 dims, u32 element type (0 = float32), dims × float32 | decoded (`[1.5, -2.25, 3.0]`) **(2025)** | X§4 |
| `xml`: MS-BINXML (signature `df ff 01 b0 04`), names in UTF-16 | names and text extracted, not rendered | X§4 |
| `geometry` / `geography`: MS-SSCLRT (SRID i32, version, properties byte, doubles) | SRID 0 / 4326 and points visible | X§4 |
| `json` (xtype 244): a binary tree; keys and strings UTF-8 with length prefixes `(len << 1) \| 1`; integers u32 with bit 31 set | **undocumented**; only E5's two-key objects were read | X§4, E5§6.2 |
| PAGE compressed pages on 2025 and later builds (ROW: E1's subset above) | not tested | X§10 |

## Decisions

- **D1 — clean room, as E5.** The CD and page-dictionary decoders are written from DbReader's
  documented facts (MIT; facts adapted with attribution, R§7) and our own measurements, recorded in a
  `PROVENANCE.md` next to the code as E5 §8 does. No GPL or AGPL decoder source (OrcaMDF, Internals
  Viewer, mdf-rs) is opened. MS-BINXML and MS-SSCLRT are Microsoft open specifications.

- **D2 — output types.** *Superseded 2026-11-13 by spec 093: `TYPE mssql` now reads the same types
  as the backup (`VARIANT`, `FLOAT[n]`, a CRS-labelled `GEOMETRY` for geography, `JSON`), so the only divergence
  left is `xml` and `json` in a backup, its stored bytes until this spec's PR 4 and E9. The table is kept for the record.* As 085's map (`MapSQLServerTypeToDuckDB`), except
  where the backup can return what the wire cannot:

  | SQL Server | `TYPE mssql` today | backup reader | reason |
  |---|---|---|---|
  | `sql_variant` | `VARCHAR` (server-side NVARCHAR cast, A§1) | **`VARIANT`** holding the base type's DuckDB value | the base type and its precision survive; DuckLake stores `VARIANT` (A§1, `ducklake_types.cpp:171`) |
  | `vector(n)` | `VARCHAR` (JSON text) | **`FLOAT[n]`** | the exact type, and DuckDB's array functions take it. DuckLake has no `ARRAY` (`ducklake_types.cpp`), so the importer casts to `FLOAT[]`, a core cast with no dependency |
  | `json` | `VARCHAR` | `JSON` (once the spike passes) | DuckLake accepts the `json` alias |
  | `xml` | `VARCHAR` | `VARCHAR` | the server's text form |
  | `geometry`, `geography` | `GEOMETRY` (from `.STAsBinary()`) | `GEOMETRY`, the same WKB | parity |
  | `hierarchyid` | `VARCHAR` (`ToString()` through the NVARCHAR cast) | `VARCHAR`, the same text | parity |

  The two divergences from `TYPE mssql` (`VARIANT`, `FLOAT[n]`) are accepted (DQ-19); the live
  catalog could follow later, outside this series.

- **D3 — every decoder ships behind an oracle test.** The expected value is the server's own
  conversion of the restored column, read through `mssql_scan`: `CAST(x AS nvarchar(max))` for xml,
  hierarchyid and json; `x.STAsBinary()` for spatial; `SQL_VARIANT_PROPERTY(v, 'BaseType' /
  'Precision' / 'Scale' / 'Collation')` plus the cast value for `sql_variant` -- on READ; spec 093
  D3 owns `sql_variant` now and a `VARIANT` does not carry the collation or the declared length, so
  the full round-trip promise is replaced there by the narrower check of 093's acceptance 1; the
  plain column for the rest. A value the oracle does not confirm keeps the 085 refusal (by name, when projected).

- **D4 — CD values are batch-decoded like FixedVar ones.** The CD walk writes each value's bytes and
  its CD code into the codec staging; per-column kernels convert the CD encodings (big-endian
  sign-flipped integers, trimmed floats, vardecimal, SCSU, …) in one call per column (085 D7). The
  column's CD index is `−offset − 1` from its `sysrscols` row (every physical column of a compressed
  rowset has a negative offset, E1 `_decode_cd`) **(2025)**. *As built (PR 1, 2026-11-16):* the walk
  puts each value in the form the uncompressed record holds it (`CdRow`), so the stager's arms and
  the family kernels -- the batch calls per column -- are the uncompressed path's, unchanged, and
  `_mssql_rid`'s key bytes are the uncompressed form's (acceptance 2) by construction. A per-value
  step remains in the walk (the integers' widening, vardecimal, SCSU), as the uncompressed path's
  copy of a datetime's halves; CD-specific kernels would add a second form to every kernel for no
  measured gain.

- **D5 — compression is per rowset.** `sysrowsets.cmprlevel` (0 none, 1 ROW, 2 PAGE, 3 COLUMNSTORE,
  4 COLUMNSTORE_ARCHIVE; E5§3.1) decides the decoder of each rowset. Partitions of one table may
  differ (085 `TableLayout`).

- **D6 — spatial is 2D WKB, as `STAsBinary()`.** *Superseded 2026-11-13 by spec 093 D6 (DQ-45): both
  paths read the stored MS-SSCLRT bytes, Z / M are kept, geography is `GEOMETRY('OGC:CRS84')`, a curve
  or FullGlobe is an error naming `geometry_as := 'blob'`. Kept for the record:* The live catalog reads spatial columns through
  `.STAsBinary()` (`mssql_column_info.cpp:532-534`), which emits 2D OGC WKB; the reader emits the
  same bytes, so the two agree. Z and M values are dropped as `STAsBinary()` drops them, and that is
  documented. Curves (MS-SSCLRT version 2 segments: CircularString, CompoundCurve, CurvePolygon) are
  refused by name. The column type is `GEOMETRY` with no CRS, as the live catalog: SQL Server keeps the
  SRID per value, DuckDB's CRS is per column. A per-column `crs := MAP {'dbo.t.geo': 'EPSG:4326'}`
  option is offered, with values of another SRID refused by name. Z/M and CRS handling are accepted
  as stated (DQ-20).

- **D7 — the column set.** Sparse columns are decoded individually. A `COLUMN_SET` column (an `xml`
  computed over the sparse values, not stored) is read as a computed column that is not persisted:
  `not_stored`, left out of `SELECT *`, refused by name when named (owner, 2026-11-24: decision A; the
  server's text form, with its XML serialisation of every type, is not generated).

- **D8 — `json` is a research task with a gate.** A spike (E9, below) decodes controlled values and
  compares them with `CAST(j AS nvarchar(max))`. The decoder ships only when every value of the
  corpus (every JSON type, nesting to the server's limit, Unicode, escapes, numbers at every edge,
  large documents that go off-row) equals the server's text. Until then the column is its stored
  bytes (085 D13, owner 2026-11-11: no refusal by type; the earlier "no raw-bytes escape hatch" is
  overturned).
- **D8a — one decoder for both paths (owner, 2026-11-11).** `sql_variant`, `vector`, `hierarchyid`,
  `json`, `xml` and the spatial types are converted by codec kernels the TDS read path uses too, so
  each lands for a backup and for TYPE mssql together; until then 085 returns their stored bytes.
  Spec 093 carries this out for every type but `xml` and `json`, whose wire form is text and whose
  disk form is not (they stay here, backup-only).

- **D9 — the double-byte code pages: moved to 085 PR 2d (owner, 2026-11-11).** A backup has no server
  to convert a varchar, so 085 decodes every page on the client; the TDS path keeps the server's cast
  for a double-byte page only because it is faster there (092 D10). What follows is kept for the
  record. The pages (932, 936, 949, 950: 206 + 172 + 86 + 274 collations of 5,540)
  go through spec 091's kernel, one call per column per chunk: ASCII a block at a time, then a pass
  indexed by lead byte. The tables come from SQL Server itself: spec 091 (SQL Server code pages,
  generated tables and vectorized kernels, PR #527) reads every lead / trail pair in a scratch
  database whose default collation has the page, checks 400 random strings per page and a second
  collation, and commits the output, so an unmapped or invalid sequence comes out as the server
  makes it. Spec 091
  builds the tables and kernels; 086 reuses them and adds the backup-specific oracle fixtures: the
  restored column's `CAST(c AS nvarchar(max))` against the reader's text, per code page (task 11).

## Design

### The CD record (ROW compression)

Facts marked E1 are verified **(2025)**; the others come from DbReader and are verified by the
oracle before they ship.

- Header byte: bit 0 = CD format, bits 1–3 = record type (as FixedVar: 0 primary, 1 forwarded,
  2 stub, 5 / 6 / 7 ghosts), 0x20 = a long data region follows (E1).
- Column count: 1 byte; with its high bit set, 2 bytes (E1 refused `≥ 128` columns; the 2-byte form
  is DbReader's).
- CD array: 4 bits per column, low nibble first (E1). Codes: 0 NULL, 1 EMPTY (integers: 0), 2–9 = 1–8
  bytes in the short data region, 10 long (E1); 11 = bit 1, 12 = page-dictionary symbol (W§6).
- More than 30 columns: the CD array is cut in clusters of 30 with a cluster array (W§6). E1 did not
  meet one; fixtures with 31, 60 and 300 columns are in the matrix.
- Short data region: the 1–8-byte values back to back, in CD order (E1).
- Long data region: u8 flags, u16 count, count × u16 end offsets relative to its data start; bit 15
  of an end offset marks a complex column (row-overflow or LOB pointer, decoded by 085's `LobReader`);
  E1 refused the complex case, this spec decodes it.
- Value encodings by family (DbReader, to verify): integers big-endian sign-flipped and trimmed (E1);
  `bit` through codes 1 / 11; `decimal` / `numeric` in the vardecimal form; `money` / `smallmoney` as
  integers; `float` / `real` with trailing zero bytes trimmed; `date`, `time`, `datetime2`,
  `datetimeoffset`, `datetime`, `smalldatetime` in their trimmed forms; `uniqueidentifier` not
  compressed; `char` / `binary` trimmed of trailing spaces / zeros and padded back to the column
  length; `nchar` / `nvarchar` in SQL Server's Unicode compression (an SCSU implementation).
- Record forms to cover: forwarded and stub CD records in a ROW-compressed heap; a uniquifier in a CD
  record (E1 refused it); ghosts (E1§4.10: 21 CD ghosts in D7, skipped); columns added after the
  record (the record's column count is smaller: the `sysseobjvalues` default or NULL, as 085).

### PAGE compression

- A page with `typeFlagBits` 0x80 carries a compression-information record at offset 96 (X§4):
  flags (0x06 seen: anchor present, dictionary present), an **anchor record** (a CD record holding a
  prefix value per column), and a **dictionary** of entries. The records that follow are CD records
  whose values reference the anchor (a prefix length plus the suffix) and the dictionary (code 12, an
  index into it).
- The order of application (dictionary entry, then prefix, or the other way round) and the entry
  format come from DbReader and are fixed by fixtures before code is written: values with a common
  prefix, repeated values, NULLs, and all three on one page.
- A page without the 0x80 flag in a PAGE-compressed rowset is a ROW-compressed page (DbReader); a
  fixture produces one (a page under the compression threshold).

### Types

*`sql_variant`, `geometry` / `geography`, `hierarchyid` and `vector` moved to spec 093 (D1, D3 – D6,
D9); their facts below are kept for the record and are 093's starting point.*

- **`sql_variant`** (X§4): byte 0 = base type (xtype), byte 1 = version (1), then the properties and
  the value. Properties: strings (167, 175, 231, 239) u16 maximum length + u32 collation id (header 8
  bytes); `decimal` / `numeric` u8 precision + u8 scale (4); `binary` / `varbinary` u16 maximum length
  (4); `time` / `datetime2` / `datetimeoffset` u8 scale (3); every other base type none (2). The value
  is the base type's on-disk form, decoded by the 085 kernel of that type and stored into the
  `VARIANT`. Fixtures: every base type a `sql_variant` accepts.
- **`xml`**: MS-BINXML tokens (element and attribute starts, text, CDATA, comments, processing
  instructions, namespace declarations, typed values of typed xml) rendered to the text the server
  returns for `CAST(x AS nvarchar(max))`: its attribute quoting, entity escaping, empty-element form
  and namespace placement. Typed xml (a schema collection) stores typed atomic values; those render
  through the type's canonical XSD text form. Large documents are LOBs (085).
- **`geometry` / `geography`** (MS-SSCLRT): SRID i32, version u8, a properties byte (Z, M, valid,
  single point, single line segment, larger than a hemisphere), the point count and points (x, y as
  doubles), the Z and M arrays, the figures (attribute, first point), the shapes (parent, first
  figure, OGC type), and in version 2 the segments. The single-point and single-segment forms carry
  no figures or shapes. Output: 2D WKB equal to `STAsBinary()` (D6), including empty shapes and
  geometry collections. Geography's coordinate order on disk (latitude first or longitude first) is
  **to verify** against `STAsBinary()`, which writes longitude, latitude.
- **`hierarchyid`** (MS-SSCLRT): the compressed bit string of ordinal labels, rendered as
  `ToString()` (`/1/2.5/`, `/` for the root).
- **`vector(n)`** (X§4): `0xA9`, version `0x01`, u16 dims, u32 element type (0 = float32), dims ×
  float32, into `FLOAT[n]`. Another element type (float16 is announced for 2025 previews) is refused
  by name.

### Sparse columns

The sparse vector is the trailing complex variable column whose first u16 is 5 (X§4): u16 kind, u16
n, n × u16 column id (`sysrscols.hbcolid`, E24: not `syscolpars.colid`), n × u16 end offset, then the
values in their FixedVar on-disk form. A sparse column absent from the vector is NULL. Sparse columns are
never data-compressed (W§6; E24: refused, 10622 / 11418), so a sparse table is FixedVar. E24
(`measured/E24-sparse.md`) has the rest: where the vector lies, bit 15 of an entry's end, and what ALTER
leaves in rows written before.

### `json`: the research spike (E9)

1. On a 2025 container: a table with a `json` column filled with a controlled corpus (every JSON
   value type; objects and arrays nested to the server's limit; empty object, array, string; Unicode
   in keys and values, surrogate pairs, escapes; integers and decimals at every width and sign edge,
   exponents; documents that go off-row).
2. Capture the stored bytes (the backup, DBCC PAGE) and the server's text for each value.
3. Write the decoder clean-room from the bytes (E5's method and PROVENANCE discipline).
4. Gate: every value equal to the server's text. Report what was learnt in
   `experiments/E9-json.md`, as E1–E6 do.

Timebox: 2 weeks. If it fails, the refusal stays and the spec records why.

## Security and hardening

- The CD walk is bounded like 085's FixedVar walk: column count against the layout, CD array and
  cluster array within the record, short values within the short region, long end offsets monotonic
  and within the record.
- PAGE: the compression-info record within the page; anchor and dictionary counts against the page;
  a dictionary reference past the dictionary, or a prefix longer than the anchor value, is a named
  error.
- MS-BINXML: a token stream with a depth limit and a size limit; names and namespace tables bounded;
  no entity expansion (MS-BINXML has no DTD expansion, but the renderer still caps output at
  2^31 − 1 bytes).
- MS-SSCLRT and `sql_variant`: spec 093 § Security and hardening.
- SCSU and the code-page decoders (091's): invalid sequences take the oracle's behaviour (D9), never
  a read past the value.
- Resources (085 D17): the CD walk, the anchor and the dictionary are bounded by their page; an `xml`
  value renders into a buffer reserved as it grows, capped at 2^31 − 1 bytes like a LOB
  value, waiting or refused by name by 085 D17's rule (085 § Resources).
- Fuzz harnesses, seeded from the fixtures: `fuzz_backup_cd` (CD record and value kernels),
  `fuzz_backup_page_ci` (compression-info record and reconstruction), `fuzz_backup_binxml`,
  `fuzz_backup_json` (when it exists); the type harnesses are spec 093's. DuckDB-free (085 D15) except the kernels' final vector writes.

## Testing and acceptance

Oracle lane (085): each fixture is backed up (uncompressed and ZSTD), restored, and compared through
`TYPE mssql` for the parity types and through the D3 server-side conversions for the others.

Fixtures (`test/backup/gen/cd.sql` for PR 1: the sets `cd_full` and `cd_xpress`):
- ROW and PAGE versions of one wide table with every type 085 decodes, plus NULL / empty / maximum /
  minimum / negative values, trailing spaces and zeros, Unicode strings with and without non-BMP
  characters; 31, 60, 129 and 300 columns; LOB and row-overflow columns in compressed rows; a
  ROW-compressed heap with forwarded rows; a non-unique clustered index (uniquifier); ghosts left by
  deletes in the backup's batch; metadata-only ADD COLUMN after the data; per-partition compression
  (the partition metadata is 085's, from E7; E7 decoded a ROW-compressed partition beside plain ones,
  PAGE per partition was not covered, E7§7).
- typed and untyped xml (elements, attributes, namespaces, comments, CDATA, processing
  instructions, entities, large documents); sparse tables with and without a column set. The
  fixtures of `sql_variant`, spatial, `hierarchyid` and `vector` are spec 093's (T8).

Version matrix: 2017 / 2019 / 2022 / 2025 for everything but `json` (2025). The CD
format dates from 2008, so a 2017 failure points at a layout difference, not a new format.

Acceptance:
1. Every fixture column of every version in the matrix equals the oracle, or is refused by name with
   the reason the oracle found. A column set is outside the comparison: it is not read, by D7.
2. ROW and PAGE versions of a table equal its uncompressed version, `_mssql_rid` included (085 D8's
   uncompressed key bytes).
3. (Moved to spec 093: `sql_variant`.)
4. (Moved to spec 093: spatial.)
5. The fuzz harnesses replay their corpora clean under ASan and UBSan.
6. `json`: D8's gate passes, or the spike report records why not and the refusal stays.

## Tasks

Order is the PR order.

**PR 1 — ROW**
1. CD record parser: header, column counts, CD array, clusters, short and long regions, complex long
   columns — 3 d
2. CD value kernels per family, SCSU included — 5 d
3. CD forms: forwarded, stub, uniquifier, ghosts, added and dropped columns — 1.5 d
4. ROW fixtures, version matrix; `fuzz_backup_cd` — 2 d

*PR 1 as built (2026-11-16).* E22 first: every type's compressed form and the record's layout
measured on SQL Server 2022's pages (DBCC PAGE), D1's clean room (no decoder source opened), where
the facts above said "to verify" -- among them several the design did not have: the header's record
type in bits 2-4 (CD's own numbering) and bit 1 a 14-byte version tag (row versioning), a version
ghost of a heap (header and tag only), every record padded to 9 bytes, a forwarded record's back
pointer after its data and a forwarding stub of header `0x09`, the long region's per-cluster counts
past 30 columns, rowversion big-endian without its leading zeros, a nullable char / binary under
ANSI_PADDING OFF read as stored (and, found by the same fixture, read padded on the uncompressed path
since 085: fixed here), a CLR column described as varbinary (also an uncompressed one SELECT INTO
makes, which 085 refused: fixed); and in `sysrscols.ti` of a compressed rowset, a decimal's precision
carrying `0x80` above 18. `backup_cd_record` (DuckDB-free):
`ReadCdRecord` (every part bounded, the cluster array and the long counts checked against the CD
array) and `CdRow` (D4 as built). The scan takes either record through a `RowRecord`; the model reads
ROW rowsets, PAGE stays refused by name. Tests: `test_backup_cd` (E22's records and every family's
value against its uncompressed form, the malformed records named), `fuzz_backup_cd` (E22 seeds; the
replay and leak-check lanes, the weekly run), the fixture `cd.sql` (every type at its edges in a ROW
table and an uncompressed twin, 31 / 60 / 129 / 300 columns, off-row and row-overflow values, a ROW
heap with forwarded rows, the uniquifier, ghosts, added columns, keys of a bit, a datetime, a
decimal and an nvarchar, a ROW partition beside plain ones, a PAGE partition refused, nullable char /
binary under ANSI_PADDING OFF, rowversion, sql_variant / xml / hierarchyid / geometry, text / ntext /
image, and row versioning -- tagged rows, ghosts, version ghosts, a forwarded heap) compared with RESTORE on 2022
(`compare_rows`: 23 tables, 1,768 rows, 0 failures, plain and MS_XPRESS; the five twins equal,
`_mssql_rid` included, and each column projected alone, the `needed` path) and the catalog
(`compare_catalog`: 9,690 fields, 0 differences).
`partition.sql`'s ROW partition is read since (33 tables, 0 failures). Measured on 1M rows of six
columns, one thread: a ROW table's scan 0.27 s against 0.10 s uncompressed, one bigint of it 0.11 s
against 0.04 s (only the columns a scan reads are put in their uncompressed form).

**PR 2 — PAGE**

5. Compression-info record, anchor, dictionary, reconstruction; fixtures first — 4 d
6. `fuzz_backup_page_ci`; PAGE fixtures — 1 d

*PR 2 as built (2026-11-20).*

**E23 first** (`measured/E23-page-compression.md`): 25 pages of six PAGE tables on SQL Server 2025, read by
DBCC PAGE, D1's clean room. A prototype rebuilt 30,204 values from the bytes alone, each equal to the server's
text. What it found:
- **The record's header:** flags, a modification count, the dictionary's offset when there is one, the size.
- **The anchor record:** a CD record, not padded to 9 bytes.
- **The dictionary:** a count, the end offsets, the entries in their CD form.
- **Code 12:** one byte, a symbol.
- **A prefix length:** one byte, or two with `0x80`, taken over the compressed bytes.
- **EMPTY beside an anchor:** the anchor's value.
- **The order:** a dictionary entry first, then its prefix.
- **A page without `0x80`:** a ROW page of the rowset.
- **Not in E22:** a ghost forwarded record, type 5, met by the fixture's differential (a forwarded heap row
  deleted under row versioning). Measured in a throwaway container: under ROW too.

**`backup_cd_record`:**
- `ReadPageCompression`: every part bounded, an unknown flag refused.
- `ReadCdRecord`: code 12's byte placed; type 5 read as a ghost; the anchor read unpadded.
- `CdRow::Read` with a page's compression information: the symbol, prefix and EMPTY rules, the rebuilt bytes
  kept in the row's buffer.

**The scan and the model:**
- Both take PAGE rowsets: the layout is a CD layout, and the refusal is gone.
- A page's record is read once per page, and a record inside it is refused (the scan, the collector and
  `table_changes`' second read alike).

**`table_changes`:**
- A PAGE row is compared, paired and digested by its values in the uncompressed form (`PageRow::bytes`), so a
  page rebuilt with another anchor and dictionary is no change. The form is built as `masked` is: by column id,
  the newer state's columns only, NULL and a default of a column the older state lacked as no value, a stored
  default and a default alike (review: by the layout's positions, a column added between the states made every
  row of a recompressed page an update). Every row of a table is compared so when a rowset of either state is
  PAGE (`ValueForm::by_value`): a rebuild from ROW or none into PAGE is no change either. A value of a column the
  older state lacked that equals the column's default is no value too (`IsColumnDefault`, in `masked` as well).
  Measured on the fixture: a rebuild clears a metadata-only default from `sysrscols` (status 640 to 128), so a
  column added *with a default* between the states and then rebuilt reports every row as an update, under any
  compression, the preimage reading the column as absent: more rows than changed, none missed. Its default is
  then only the constraint's expression, which the reader does not evaluate.
- A page's unchanged records are passed over only when both versions' compression information is the same
  (`SameCompressionInfo`).

**Tests:**
- `test_backup_page_ci`: E23's bytes, the two-byte prefix, the ghost forwarded record, the refusals.
- `fuzz_backup_page_ci`: E23 seeds; the replay and leak-check lanes, the weekly run.
- The fixture `page.sql`: cd.sql's shapes under PAGE, filled so pages hold the record, and an uncompressed twin
  where cd.sql has one; then changes and a differential (`page_over`).
- Against RESTORE on 2025:
  - `compare_rows`: 21 tables, 32,636 rows, 0 failures, plain and MS_XPRESS; the overlay 33,066 rows.
  - `table_changes` against the two scans' differences: 500 inserts, 61 deletes, 58 updates of
    `types_page`; 16 updates of `uniq_page`; 9 deletes of the heap; 0 of a table rebuilt whole, and 0 of
    `added_page`, a nullable column added and then rebuilt (its four defaults stored by the rebuild).

**PR 3 — sparse**

7. Sparse vector (the column set decided as not read: D7, decision A) — 1.5 d
8. – 10., 12. (Moved to spec 093, 2026-11-13: `sql_variant`, `vector`, `hierarchyid` and their fuzz
    harnesses and fixtures.)
11. (Moved to 085 PR 2d: the double-byte code pages, D9.)

*PR 3 as built (2026-11-24).* E24 first (`measured/E24-sparse.md`): nine tables on SQL Server 2019 and 2025,
DBCC PAGE, D1's clean room; every sparse value of every record placed where the server says. What it found
beyond X§4:
- **Where:** the last variable column, after the regular ones stored (their NULL and empty trailing ones are
  left out first, so it can be variable column 0), or before a forwarded record's back pointer; a uniquifier of
  0 is not stored either, so the vector can take its index. Its tag decides where the null bitmap says no
  regular column is stored at that index; where the bitmap says one is (an empty value's null bit is clear:
  review of #626), a tagged column is the vector only if every id is a sparse column's of the layout and its
  last value ends at its end; one that fails is read as that regular column only when it is a LOB root pointer's
  16 bytes, and refused by name at any other size (E24, "What the reader does").
- **The ids** are `sysrscols.hbcolid`: after `ALTER COLUMN … ADD SPARSE` a column's value is under a new one,
  and after `DROP SPARSE` or a dropped column the old entries stay under the dropped column's.
- **Bit 15** of an entry's end marks an off-row value: an in-row LOB root, a row-overflow pointer.
- **A sparse column** has status `0x100`, offset 0 and no null bit in `sysrscols`, and no bit in the record's
  null bitmap; it takes no DEFAULT (1791).

`backup_system_tables`: `IndexSparse` (the layout's `sparse` flag, the null bit at each variable index, the
sorted `sparse_hbcolids` of its live and dropped sparse columns), `FindSparseVector` (every part bounded, and the
two stricter checks above where the bitmap says a regular column is stored there; once per record, in
`RowRecord::Fixed`, which then counts the vector out of the regular columns), `SparseVector::Find` (a binary search on the ids) and `LocateValue`'s sparse arm (a
fixed type's entry checked to be its width). The stager maps a sparse column of any type that is not fixed into
`_mssql_lob` (as `LocateValue` reads it); the change listing compares a sparse table's rows by their values (`ValueForm::by_value`), so a
rewrite by `ALTER` is no change. Also found and fixed: a nullable char / binary under ANSI_PADDING OFF holding
`''` / `0x` is one pad byte (DATALENGTH 1), which the reader trimmed to none. Tests: `test_backup_rows` (E24's
records, the refusals), `fuzz_backup_record` (a sparse bit in the layout, E24's seed), the fixture `sparse.sql`
(+ `sparse_changes.sql`, committed under `test/data/backup/sparse`, `mssql_backup_sparse.test`); against
RESTORE on 2025: `compare_rows` 10 tables, 5,648 rows, the overlay 5,907, 0 failures; `compare_catalog` 17,599
fields, 0 differences; the change listing equal to the two scans' differences on every table. Those counts are
the first fixture's: the review of #626 added 46 rows (4 in `types_sparse`, 40 in `heap_sparse`, 2 in
`uniq_sparse`) and the committed fixture was regenerated; `compare_rows` was run again on it against RESTORE on
2019, 2022 and 2025, 0 failures for the full backup and the overlay (PR #626's review reply). The second
review fix regenerated it once more on 2025: 13 tables, 0 failures against RESTORE (commit `cad9e6e2`). The row
counts of the two later runs were not recorded.

**PR 4 — `xml`** (built 2026-11-30: `src/codec/xml/binxml`, the Xml kernel; fixture `test/backup/gen/xml.sql`)

13. MS-BINXML reader and text renderer, typed values — 5 d. **Done.** [MS-BINXML] 9.0 for the grammar; the
    server's text measured on SQL Server 2022 against `CAST(x AS nvarchar(max))` of the restored fixture, every
    value equal (6516, a differential's too). Measured: an untyped column stores every value as text
    (`SQL-NVARCHAR`), whatever made it (FOR XML … TYPE over every SQL type, `sql:variable` / `sql:column`,
    `.modify()`, `xs:` constructors); a typed one stores `XSD-DECIMAL` (every integer and decimal type), `SQL-FLOAT`
    / `SQL-REAL`, `XSD-BOOLEAN`, `XSD-BASE64` / `XSD-BINHEX` and version 2's dates (`0x7A`-`0x7F`, the time stored
    in UTC: a date with an offset keeps it, [MS-BINXML] 2.4.3 notwithstanding). Forms: `<a/>`; text escapes
    `&amp; &lt; &gt; &#x0D;`, attribute escapes also `&quot; &#x09; &#x0A;`; a whitespace-only text node's last
    character a reference; a PI written `<?t data?>` even with no data; a double / float as XQuery casts it
    (between 1e-6 and 1e6 a decimal of 15 / 7 digits, else `m.mE±x`, `0.0E0`), the range decided on the value
    rounded to those digits; an empty string leaves its element empty, an empty base64 does not. Every other
    token of the grammar (the SQL-typed ones, DOCTYPE) is refused as a form not seen: NULL with a WARNING.
14. `fuzz_backup_binxml`; fixtures — 1 d. **Done** as `fuzz_binxml` (DuckDB-free), `test/data/backup/xml`.

**PR 5 — spatial** (moved to spec 093 T5 / T8, 2026-11-13)

15. – 16. (Moved.)

**PR 6 — `json` (only if the spike passes)**

17. E9 spike — 5–10 d (timeboxed, not in the total)
18. Decoder, `fuzz_backup_json`, fixtures — 3 d (only after the gate)

*PR 6 as built (2026-11-27).* E9's gate passed (432 / 432); E9b (`measured/E9-json.md`) measured the rest
-- a node's flag byte its spare slots, the key and decimal forms, the defaulted column, and (J1) that the
server sends the text over the wire, JSONSUPPORT granted or not, so the binary form is a backup's alone.
The decoder is a codec family (owner: the type's code belongs in `src/codec`), `src/codec/json/`:
`json_binary` (DuckDB-free: `JsonDocument`, `RenderJsonText`, `UnescapeJsonKey`; `fuzz_json_binary`,
`test_json_binary`) and `json_codec` (the staged kernel `FinalizeKernel::Json` and the per-value
`DecodeFromTds`, as every family's), reached by `ColumnMetadata::json_disk_form`, which the backup
reader sets. A column reads as `JSON` (its server's text, TYPE mssql's D7) or, under `json_as
'variant'` (a call parameter and an ATTACH option, like `geometry_as`), a `VARIANT` built in one pass the
way DuckDB's JSON -> VARIANT builds it from that text (owner, 2026-11-27: DuckDB's semantics -- an integer
UINT64 / INT64, any other number DOUBLE, keys unescaped and sorted). A value no document is NULL with one
WARNING per column. Fixture `json` (2025 only); the oracle lane compares it with RESTORE through TYPE
mssql (`json_full`, `json_over` on 2025).

**Across PRs**

19. Docs per PR (README type table, `DATAMODEL.md` row-engine section, CLAUDE.md, CHANGELOG) — 1 d

**Total ≈ 25 days, 5 weeks** (35.5 before tasks 8 – 10, 12, 15 and 16 moved to spec 093 on
2026-11-13; 37.5 before spec 091 took the double-byte tables out of task 11, 36 before task 11 moved
to 085 PR 2d),
plus the `json` spike (1–2 weeks) and its decoder (~3 days) if the gate passes. R§8 phase 1 gave
5–6 weeks for ROW / PAGE, sparse, `sql_variant`, xml, spatial and vector together with the overlay,
locators and parallel scan (which moved to 085), and the shared types (moved to spec 093). The difference was `hierarchyid` and the per-type oracle
tests and fuzz harnesses.

## Risks

- **ROW / PAGE are known to us only through DbReader's facts and E1's integer-and-string subset.**
  The page dictionary and SCSU in particular have never been decoded here. PAGE compression on
  2025 was not tested (X§10).
- **xml text exactness**: the server's serialisation choices (whitespace, entity escaping,
  namespace placement, typed-value formatting) must be matched exactly or the oracle rejects them.
- (Geography's coordinate order and Z / M / CRS moved to spec 093 with the spatial types.)
- **`json` may not be decodable** in the timebox; then 2025 tables with `json` columns import without
  that column only if the user projects it away.
- Decided ([decisions.md](../085-backup-reader-core/decisions.md)): the `VARIANT` / `FLOAT[n]`
  divergences (D2; DQ-19, accepted, then made moot by spec 093); 2D WKB without Z / M (D6; DQ-20,
  superseded by DQ-45).

## References

- RESEARCH.md §1 (goal 4), §3 ("Rows", "Types vs the TDS wire"), §7 (prior art and licences).
- research-experiment.md §4 ("Other types" table), §10.
- research-web.md §6 (ROW, PAGE, sparse, LOB), §7 (types).
- research-architecture.md §1 (on disk ≠ wire; `sql_variant` → VARIANT; geometry has no parser).
- E1 §4.9 (ROW decoder), §4.10 (ghosts), §6 (`sql_variant` defaults); `experiments/E1/pages_ext.py`.
- E5 §3.3 (canonical values per type, incl. vector and json bytes), §6.2 (json observations), §8
  (the provenance discipline to copy).
- [MS-BINXML], [MS-SSCLRT] (Microsoft open specifications).
