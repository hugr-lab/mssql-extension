# Spec 093: one decoder per type, for the TDS stream and for backups

Status: **draft**, 2026-11-13. In progress: T0 (#557) and T9 (#560) are merged, with the `measured/`
records; T1 is in review (#564); T7 is built from main. The owner's decisions are recorded as DQ-42 – DQ-45 in
[085's decisions.md](../085-backup-reader-core/decisions.md) and quoted where they apply; geography's CRS label was amended
the same day (§ Why `OGC:CRS84`). Line references were taken at main `96ecf7e`.

This spec is the "types track". It runs in parallel with spec 085 PR 3 (off-row values). It takes
over the type half of spec 086 (D2, D6, D8a and tasks 8 – 10, 12, 15, 16), because a type is
decoded once for both read paths (086 D8a, owner 2026-11-11). 086 keeps the storage formats:
ROW / PAGE compression, sparse columns, MS-BINXML and the `json` spike.

Markers: **[spec]** a Microsoft open specification (MS-TDS, MS-SSCLRT, MS-BCP); **[doc]** Microsoft
Learn product documentation; **[measure]** to be measured on a throwaway container before the PR that
depends on it (§ Experiments); **[measured]** measured on one, recorded in `measured/<id>.md`;
**(derived)** a rule this spec derives from an owner decision rather than one the owner stated, open
to review.

## Problem

Today, by type:

| SQL Server | `TYPE mssql` read | raw `mssql_scan` | write | backup (085) |
|---|---|---|---|---|
| `sql_variant` | `VARCHAR`, through a `CASE` over `SQL_VARIANT_PROPERTY(…, 'BaseType')` with CONVERT styles (#542, `src/catalog/mssql_column_info.cpp:589-598`); the base type is lost, and the server spends 8.8× the CPU of a plain cast | **refused**: COLMETADATA type `0x62` is not parsed (`src/tds/tds_column_metadata.cpp:438`) and the describe refuses it at bind | statement path only, as a string literal, so the server stores an `nvarchar` base type; BCP refused | `BLOB`, its stored bytes |
| `vector(n)` (2025) | **unreadable** (#363): `sys.columns` says `varbinary`, so the catalog declares `BLOB`; the server sends `varchar(max)` JSON, and the stream fails its shape check | `VARCHAR`, the JSON text | none (`src/codec/type_family.cpp:127` throws for `ARRAY`) | `BLOB` labelled `converted`: the reader takes the system type from the xtype, `varbinary`, so its `vector` test never fires (finding of the recon, measured in V4) |
| `geometry` | `GEOMETRY`, no CRS, through `.STAsBinary()` (`mssql_column_info.cpp:561-563`): 2D only, Z and M dropped, server CPU per value | **refused** (UDT `0xF0` not parsed) | statement path: `geometry::STGeomFromWKB(0x…, 0)`, SRID fixed at 0 (`WrapSpatialLiteral`, `src/dml/insert/mssql_value_serializer.cpp:92-112`); COPY / INSERT BULK / staged DML refused (`BulkWireCanCarry`); CTAS creates `VARBINARY(MAX)` (`type_family.cpp:108-113`) | `BLOB` |
| `geography` | as geometry, indistinguishable from it | **refused** | as geometry, SRID fixed at 4326 | `BLOB` |
| `hierarchyid` | `VARCHAR` through `CAST(… AS NVARCHAR(MAX))` | **refused** | string literal (the server parses it); BCP refused | `BLOB` |
| user CLR types | `VARCHAR` through the same cast | **refused** | string literal | `BLOB` |
| `json` (2025) | `VARCHAR` (UTF-8 `varchar(max)` on the wire) | `VARCHAR` | literal; BCP as a string | `BLOB` (undocumented binary: 086 E9) |
| `datetime2(7)` | `TIMESTAMP_NS`; a value outside 1677 – 2262 is a **silent NULL** (`src/codec/datetime_codec.cpp:807-811, 922`; the range check `Datetime2WireToNativeUnit`, `:670-720`; #168). The common case is a temporal table's `ValidTo = 9999-12-31 23:59:59.9999999`: every current row reads NULL, and `= '9999-12-31'` finds nothing | same | refused outside the server's range (#447) | same kernel, same NULL |

Three consequences:
- Six types are read through server-side rewrites (`.STAsBinary()`, `CASE … CONVERT`, `CAST … NVARCHAR`).
  They cost server CPU, lose information, and do not exist on a backup, where there is no server.
- A raw `mssql_scan` cannot read a table holding any CLR type or a `sql_variant`.
- `datetime2(7)` loses the most common far-future value without a word.

## Scope

In:
- `sql_variant` → DuckDB `VARIANT`, read and write.
- `vector(n)` → `FLOAT[n]`, read and write (#363).
- `hierarchyid` → its `ToString()` text, decoded on the client.
- `geometry` / `geography` → `GEOMETRY` from the stored MS-SSCLRT bytes, Z / M kept, with a CRS for
  geography; bulk writes.
- `json` → DuckDB `JSON` in `TYPE mssql`.
- `datetime2(7)`: a warning for out-of-range values, and a setting to read the column as `TIMESTAMP`.
- The `0x62` / `0xF0` / `0xF5` COLMETADATA and row framing, so a raw `mssql_scan` reads every one of
  these types; a user CLR type reads as `BLOB`.
- **A user CLR type through the catalog (`TYPE mssql`) keeps today's `VARCHAR` through
  `CAST(… AS NVARCHAR(MAX))`** (T4) **(derived)**. It is the one type here that stays on a
  server-side rewrite: its bytes are opaque by design, so the cast is what makes it readable at all.
  A raw scan and a backup have no server to cast on and hand the bytes over as `BLOB`, so the three
  paths differ for this one type, deliberately -- and the backup oracle's typed comparison skips it.
- The backup reader's use of the same kernels (085 D13's stored bytes give way to the real types).

Out:
- Spatial predicate pushdown (`ST_Intersects` …) and `VECTOR_DISTANCE` / `mssql_vector_search`
  pushdown. They are writer work in spec 079's line, filed under #515 / #363 as their own tasks.
- MS-BINXML (`xml` in a backup) and the `json` binary in a backup: these formats never cross the wire
  (the server sends text), so there is no shared kernel; they stay in 086 (PR 4, E9).
- Decoding user CLR types: opaque bytes by design (`BLOB`).
- Two DuckDB functions over the MS-SSCLRT bytes, possible later, once T5's kernel has the format
  (owner, 2026-11-14), not here:
  - from bytes: `BLOB` → `GEOMETRY`, for bytes read with `geometry_as 'native'` or kept elsewhere
    (`geography` latitude-first, as D1's kernel reads it);
  - to bytes: `GEOMETRY` → `BLOB`, so such bytes can be written back (an SRID, and whether the
    target is `geometry` or `geography`, as parameters: the bytes carry both).
  The names are to be settled then (`mssql_geom_from_bytes` / `mssql_geom_to_bytes`, say).
- Types `MSSQL_GEOMETRY` / `MSSQL_GEOGRAPHY` over the same bytes, as `MSSQL_VARCHAR(n)` is over
  `VARCHAR`, with the two functions above as their casts to and from `GEOMETRY` (owner, 2026-11-14,
  to be thought over after T5 / T6):
  - nothing lost: the SRID, geometry vs geography, curves and `FullGlobe` stay in the bytes, and a
    curve fails only when cast to `GEOMETRY`, not when read;
  - an exact write back, as bytes, with no `STGeomFromWKB` and no SRID guessed;
  - `ST_*` through the implicit cast, at the cost of decoding MS-SSCLRT on every call;
  - one form for the catalog, a raw scan and the backup scan;
  - to settle then: the type agreeing on every path (the `MSSQL_VARCHAR` lesson: `ReinterpretCast`,
    one shared predicate), what Parquet / DuckLake get (a `BLOB` unless cast), and which type the
    catalog reads by default (`GEOMETRY('OGC:CRS84')`, or the `MSSQL_*` type as an option, or the
    reverse).
- Storage formats (ROW / PAGE, sparse, columnstore): 086 and 088. The owner's "no refusals after PR 3"
  covers types and off-row values, not storage formats (DQ-42).

## The owner's decisions

- **DQ-42: no refusals by type after 085 PR 3** (owner, 2026-11-13). Every type in a backup reads as
  its DuckDB type once its kernel lands, and as its stored bytes before (085 D13). ROW / PAGE
  compression, sparse columns and columnstore are storage formats and are not covered.
- **DQ-43: `sql_variant` is read as `VARIANT`** (owner, 2026-11-13; breaking accepted). The base value
  is kept in its own type. `time(7)` inside keeps its nanoseconds (`TIME_NANOS`). A write of a value
  that SQL Server's `sql_variant` cannot hold is refused by name. There is no setting back to
  `VARCHAR` (owner, 2026-11-14, on #555's review): a reader who wants the text casts the `VARIANT`.
- **DQ-44: `datetime2(7)`** (owner, 2026-11-13):
  - inside a `VARIANT`, per value: `TIMESTAMP_NANOS` inside 1677 – 2262, otherwise `TIMESTAMP_MICROS`
    (the 100 ns digit dropped); never NULL;
  - a plain column keeps `TIMESTAMP_NS` by default, and an out-of-range value logs one `WARNING` per
    column into `duckdb_logs`;
  - a setting `mssql_datetime2_7_as = 'timestamp_ns' | 'timestamp'`, with the ATTACH option
    `datetime2_7_as` beside it -- the house form, as `client_transcode` is to
    `mssql_client_transcode` and `remote_pushdown` to `mssql_remote_pushdown` -- read at ATTACH. `'timestamp'` reads the column in microseconds over the whole
    0001 – 9999 range, as `time(7)` and `datetimeoffset(7)` are read already;
  - the backup scan follows the same setting (one kernel).
- **DQ-45: spatial** (owner, 2026-11-13):
  - `geography` → `GEOMETRY('OGC:CRS84')` for the whole column (first decided as `EPSG:4326`,
    amended the same day: § Why `OGC:CRS84`);
  - `geometry` → `GEOMETRY` with no CRS. A SQL Server column declares no SRID and the bind sees no
    values, so the type cannot follow them;
  - a CTAS from a `GEOMETRY` creates a `geometry` column;
  - a curve or `FullGlobe` value read into a `GEOMETRY` column is NULL with a WARNING naming the
    column and `geometry_as`, an ATTACH option and a `mssql_backup_scan` parameter that reads the
    whole column as WKB (`'wkb'`) or its stored bytes (`'native'`). Curves are not linearised
    (amended 2026-11-20: first an error);
  - full support, both paths ("Если можем то и геометрию сделать", 2026-11-12).
- **One decoder per type for both paths** (086 D8a, owner 2026-11-11). Restated here because this
  spec carries it out.
- **DQ-51: the spatial write** (owner, 2026-11-30, after G4 and G8): MS-SSCLRT built on the client by a
  vectorized kernel on every path, polygons included, as GDAL's driver does -- the bulk wire as varbinary(max),
  the statement path as `CAST(0x… AS geometry)` until #515's RPC parameters (a UDT parameter, no cast); V by
  simple checks, H 0 with geography rings oriented to the smaller polygon;
  `spatial_validate` adds the `spatial` extension's GEOS `ST_IsValid` to V, and is refused while `spatial` is not
  loaded. The SRID from the plan's CRS, else 0 (`geography` 4326). D6 § Write.

The WKB the kernel emits is longitude, latitude, as `STAsBinary()` and GeoParquet write it.

### Why `OGC:CRS84`, not `EPSG:4326` (owner, 2026-11-13)

The owner first chose `EPSG:4326`. The review of this draft read the pinned DuckDB (no server
needed):
- the extension can build `LogicalType::GEOMETRY("EPSG:4326")`: the definition parses as an
  authority code (`duckdb/src/common/types.cpp:2057-2070`);
- a user cannot write that type in SQL without the spatial extension. `BindGeometryType` asks
  `CoordinateReferenceSystem::TryIdentify` (`duckdb/src/catalog/default/default_types.cpp:337-361`),
  the built-in definitions are only `OGC:CRS84` and `OGC:CRS83`
  (`default_coordinate_systems.cpp:36-37`), and an authority code is not complete on its own
  (`geometry_crs.hpp:62-69`). So `x::GEOMETRY('EPSG:4326')`, a `CREATE TABLE` naming the type, or
  a cast to the column's type fails with a binder error unless spatial is loaded or
  `ignore_unknown_crs` is set;
- `COPY … TO 'x.parquet'` writes GeoParquet V1 by default, which needs PROJJSON; a CRS it cannot
  convert raises an error (`duckdb/extension/parquet/parquet_geometry.cpp:180-198`). `OGC:CRS84` is
  GeoParquet's default and is written as no CRS (`:175`).

So a `geography` column labelled `EPSG:4326` could not be copied to Parquet without the spatial
extension. **The owner amended it to `OGC:CRS84`** (2026-11-13: "это одно и то же"), #515's first
proposal: the same WGS 84 datum, with the axis order longitude, latitude that the WKB holds; it is
built in, and Parquet writes it with no conversion. K1 still checks the DuckLake write.

## Design

### D1: the kernels live in `src/codec`, DuckDB-free up to the vector write

| piece | file | fed by |
|---|---|---|
| `sql_variant` envelopes: `ParseVariantWire` (MS-TDS 2.2.5.5.4: BASETYPE, PROPBYTES, a 5-byte TDS collation for strings) and `ParseVariantDisk` (base xtype, version 1, a u32 CollationId; datetime / smalldatetime / money halves in record order, `backup_sql_variant.hpp`) → one `(base type, properties, value bytes, code page)` form | `codec/variant/variant_envelope.{hpp,cpp}` | TDS row stager; backup record stager |
| base values → `VARIANT`, through DuckDB's batch builder (`BuildVariant` + `EmitPrimitiveNode` over a cursor on the staged bytes, `duckdb/.../variant/variant_builder.hpp:351`); no `Value` per row | `codec/variant/variant_codec.cpp`, `FinalizeKernel::Variant` | the envelope's output |
| `vector`: header check (`A9`, `01`, dims equal to the column's n, element type 0 / 1, reserved bytes zero), then a copy (float32) or a widening loop (float16) into the `ARRAY` child | `codec/vector_codec.cpp`, `FinalizeKernel::Vector` | the `0xF5` wire value; the stored bytes |
| `hierarchyid`: MS-SSCLRT 2.2.2 bit string → `/a/b.c/` text | `codec/clr/hierarchyid.cpp`, `FinalizeKernel::HierarchyId` | the UDT value; the stored bytes |
| MS-SSCLRT → little-endian ISO WKB: versions 1 and 2, the single-point and single-segment forms, Z / M (ISO +1000 / +2000 / +3000 codes), empty shapes, collections (depth 16, as DuckDB), geography's latitude-first points swapped; a curve or `FullGlobe` reported as a status, not written | `codec/clr/ssclrt_wkb.cpp`, `FinalizeKernel::Spatial` | the UDT value; the stored bytes |
| WKB → MS-SSCLRT for `geometry` writes, if G4 shows the server accepts client bytes | `codec/clr/wkb_ssclrt.cpp` | the write path |

Each kernel runs once per column per chunk (`FinalizeStagedColumn`, shared by `RowStager` and
`RecordStager`); the per-value work inside it is the envelope parse, which a variable format makes
inherent. No per-value path enters the row walk. `sql_variant` is the one documented exception to
"one type per column": the base type lives in each value, so the kernel switches on it per value.

`tds::ColumnMetadata` gains what a kernel needs: `udt_kind` (geometry, geography, hierarchyid,
other) from COLMETADATA's UDT_INFO type name or from the catalog; the variant envelope (wire or disk);
the vector's element type. `ResolveColumnOps` picks the kernel from them.

### D2: the `is_cast_required` flag is split before any type moves

The flag means two things today: "read through a server cast" and "the server compares or keys it
unlike DuckDB". It is read in the filter encoder (`filter_encoder.cpp:330, 667, 1436, 1495`), the
rowid key choice (`mssql_table_entry.cpp:477`), MERGE (`mssql_merge_rewrite.cpp:393, 510`), the 079
writer (`mssql_node_writer.cpp:42, 150`, `mssql_expression_vocabulary.cpp:191`), the INSERT plan
(`mssql_catalog_plan.cpp:203`) and `mssql_column_info.cpp` itself. Two neighbours answer the same
questions and move with it:
- `is_geometry`, spatial's own flag (12 uses), which the read form replaces;
- `IsKnownSQLServerType`, which also gates the bulk wire (`BulkWireCanCarry`,
  `target_resolver.cpp:1105-1114`, the #296 trap), the CTAS executor, primary key discovery
  (`mssql_primary_key.cpp:228`) and the writer. Once `sql_variant` or `hierarchyid` became "known",
  the bulk wire would accept them silently.

Once `sql_variant` is decoded natively the first meaning goes, and the second must not go with it: a
pushed filter on a `sql_variant` drops rows (#514).

T0 replaces it with three answers, without changing behaviour:
- the **read form**: bare, server cast, or CLR rewrite. Each later PR moves its type to bare;
- the **comparison fidelity**: a type-level predicate that the filter encoder, the rowid key choice,
  MERGE and the writer ask. `sql_variant`, `vector`, `hierarchyid`, `json` (the 2025 type compares by
  `IS NULL` alone: 402 / 13636 / 421 for everything else, and no index holds it **[measured]** J1),
  spatial and CLR types stay out of pushed comparisons and keys whatever their read form. Each answer
  names its own types, so a type moved to bare moves nothing else (review of #557);
- the **bulk wire**: a per-type answer, so a type joins COPY / INSERT BULK only in its own write PR.

### D3: `sql_variant` → `VARIANT`

**Read.** The catalog column is `VARIANT`. The read expression is the bare column: the `CASE` of
#542 goes, and so does its server CPU. The wire value is `0x62`, LONGLEN (0 = NULL). A raw
`mssql_scan` and `mssql_scan_params` type such a column `VARIANT` too, and `StreamCanProduce`,
`ColumnTypeFits` and `column_types` accept it.

| base type | `VARIANT` tag | note |
|---|---|---|
| bit | BOOL_TRUE / BOOL_FALSE | |
| tinyint, smallint, int, bigint | UINT8, INT16, INT32, INT64 | |
| real, float | FLOAT, DOUBLE | |
| decimal(p,s), numeric(p,s) | DECIMAL(p,s) | decimal and numeric not told apart |
| money, smallmoney | DECIMAL(19,4), DECIMAL(10,4) | as the column map |
| date | DATE | |
| time(0–6) | TIME_MICROS | |
| time(7) | **TIME_NANOS** | DQ-43 |
| datetime2(0), (1–3), (4–6) | TIMESTAMP_SEC, TIMESTAMP_MILIS, TIMESTAMP_MICROS | as the column map |
| datetime2(7) | **TIMESTAMP_NANOS** inside 1677 – 2262, else TIMESTAMP_MICROS | DQ-44 |
| datetime, smalldatetime | TIMESTAMP_MICROS | as the column map |
| datetimeoffset(0–6) | TIMESTAMP_MICROS_TZ | the UTC instant; the offset is lost, as the column map loses it |
| datetimeoffset(7) | TIMESTAMP_NANOS_TZ inside 1677 – 2262, else TIMESTAMP_MICROS_TZ | **(derived)** from DQ-44 |
| uniqueidentifier | UUID | |
| binary(n), varbinary(n) | BLOB | as stored, padding included |
| char(n), varchar(n) | VARCHAR | transcoded by the value's own collation (spec 091's kernels, any page, double-byte included); `char(n)` trimmed as the column codec trims it (#405) **(derived)**, **[measure]** S1. A collation with no table (newer than the extension) gives a BLOB inside the `VARIANT`, its bytes, and one `WARNING` per column **(derived)** |
| nchar(n), nvarchar(n) | VARCHAR | `nchar(n)` trimmed likewise **(derived)** |

What a `VARIANT` cannot say: decimal vs numeric, money vs decimal(19,4), datetime vs datetime2 vs
smalldatetime, varchar vs nvarchar, the collation, the declared length. So a `sql_variant` column
stays out of rowid keys, keyless DML and MERGE ON (D2's comparison fidelity), as #515 records.

**Write** (T2). A `VARIANT` value is written as `CAST(CAST(<typed literal> AS <base type>) AS
sql_variant)`, the base type chosen from its tag (as built, T2: the outer cast keeps a multi-row
`VALUES` from converting its rows to one type by data type precedence). The table is **(derived)**: the
narrowest base type that holds every value of the tag.

| `VARIANT` tag | base type written |
|---|---|
| BOOL | bit |
| INT8, INT16 | smallint |
| UINT8 | tinyint |
| INT32, UINT16 | int |
| INT64, UINT32 | bigint |
| UINT64, INT128, UINT128 | decimal(38,0) when it fits, else refused |
| FLOAT, DOUBLE | real, float |
| DECIMAL(w,s) | decimal(w,s) |
| DATE, TIME_MICROS, TIME_NANOS | date, time(6), time(7) |
| TIMESTAMP_SEC / _MILIS / _MICROS / _NANOS | datetime2(0) / (3) / (6) / (7); nanoseconds rounded to 100 ns, as today's TIMESTAMP_NS literal rounds (`ComputeDatetime2Components`); TIME_NANOS → time(7) likewise |
| TIMESTAMP_MICROS_TZ, TIMESTAMP_NANOS_TZ | datetimeoffset(6), datetimeoffset(7) at +00:00 |
| UUID | uniqueidentifier |
| BLOB | varbinary(n), n ≤ 8000 |
| VARCHAR | nvarchar(n), n ≤ 4000 UTF-16 code units; past that, varchar(n) when every character is ASCII and n ≤ 8000 |
| SQL NULL / VARIANT NULL | NULL |

Refused by name (DQ-43), the column and the value's tag in the message: OBJECT, ARRAY, BIGNUM,
BITSTRING, GEOMETRY, INTERVAL, TIME_MICROS_TZ, a FLOAT / DOUBLE NaN or ±infinity (real and float
hold neither), an integer past decimal(38,0), a string that fits neither form above or whose bytes
are not valid UTF-8, a blob past 8000 bytes, a date or timestamp the server cannot hold
(`ServerHoldsTemporal`). As built (T2), the literal is `codec/variant/variant_write`'s own, from the
value's VARIANT bytes -- one write form serves the literal and the bulk envelope --, not
`FormatSqlLiteral` of the base type's family: a real or float as its double in 17 significant
digits (duckdb_fmt, whatever the host's locale), a decimal by `Decimal::ToString`. A subnormal
DOUBLE written as a literal is stored as 0 (measured: the server's parse of `4.9406564584124654E-324`
flushes it to zero), while the bulk paths keep its bits; a plain `float` column's statement path
(`FormatSqlLiteral`, the same 17 digits) does the same, so this is the literal's behaviour, not new
with VARIANT, and no workaround is attempted (T-SQL converts no `varbinary` to `float`). A plain
`float` column's literal also stores -0.0 as +0 (measured; the float codec's behaviour before T2:
`RenderFloatLiteral` writes `-0.0`, which T-SQL types as a decimal literal, and a decimal has no
negative zero); the VARIANT literal (`-0.0000000000000000E+00`, a float literal) keeps the sign. The
plain codec is left as it is, for the RPC-parameter spec (#515). The literal is the
statement path's form until the spec that moves row-path DML to native RPC parameters (a
`sql_variant` as `0x62` with the same envelope; #515) replaces it.

A string value carries the database's default collation on both paths: the literal by T-SQL's own
rule, the envelope through the collation the catalog read at ATTACH (`GetDatabaseCollation`) or, for
COPY into an existing table, the probe's `DATABASEPROPERTYEX(DB_NAME(), 'Collation')`, its bytes
from the build's collation table (`code_page::WireCollationForName`). A collation the table lacks is
written on the bulk path as `Latin1_General_100_BIN2_UTF8` (`mssql_utf8_collation`'s default; UTF-8
collations exist on every target with `sql_variant`: SQL Server 2019+, Azure SQL -- Fabric has no
`sql_variant`), with no warning (owner, 2026-11-19): such a value then compares and sorts by
BIN2_UTF8 rather than the database's collation, while the statement path's literal takes the
database's. The catalog's collation can be empty -- `catalog false` skips the ATTACH query, and a
server error in it leaves none --; a COPY that creates a table with a `VARIANT` column then reads
`DATABASEPROPERTYEX(DB_NAME(), 'Collation')` on its own connection (once, only then), and only where
that read fails too are the string values written as `Latin1_General_100_BIN2_UTF8`.

COPY, INSERT BULK, `#stage` and a staged MERGE's `#src`: the SSVARIANT bulk encoder (`0x62` in
INSERT BULK's COLMETADATA, LONGLEN maximum 8009; each value its envelope, a NULL a length of 0),
which S2 measured the server to take (`measured/S2.md`). A CTAS from a `VARIANT` creates a
`sql_variant` column.

### D4: `vector(n)` → `FLOAT[n]`

- **Negotiation.** LOGIN7 FeatureExt `0x0E` VECTORSUPPORT, requesting version 2 (float32 and
  float16) **[spec]** (MS-TDS 2.2.6.4, 2.2.7.11). The ack parser already skips unknown ids by length,
  so the request is safe on every server.
  - A setting `mssql_vector_support` (default `true`) turns the request off, as
    `mssql_utf8_support` does **(derived)**.
  - It is read once per catalog at ATTACH, as `mssql_client_transcode` is **(derived)**, so the
    logins of one catalog's pool ask alike.
  - SQL Server 2025 17.0.5035.5 acknowledges a request for version 1, 2 or 3 with **version 1**. A
    login that requests version 0 is dropped with no error token **[measured]** V1.
  - The acknowledged version is kept per connection.
- **Wire.** The type is VECTORTYPE `0xF5`, and its TYPE_INFO is `<USHORT max length> <BYTE element
  type>` (0 = float32, 1 = float16) **[measured]** V1.
  - A value is a USHORT length and exactly the column's number of bytes **[measured]** V1. A NULL
    is `0xFFFF` **[spec]**, which the bulk path takes **[measured]** V6.
  - Those bytes are an 8-byte header and the little-endian elements: `A9 01`, the dims as a u16, the
    element type as a u8, three zero bytes. They are the same bytes a backup stores **[measured]** V4.
- **Form per column.** COLMETADATA decides, column by column.
  - Under version 1, a float32 column streams `0xF5`, and a float16 column streams the JSON form
    below **[measured]** V1. The float16 `0xF5` read form was not seen: no version above 1 was
    acknowledged.
  - Every form carries UserType 255: a column, an alias, a `CAST(… AS vector(n))` and an `ISNULL`
    over it **[measured]** V1. A raw scan therefore recognises a vector from COLMETADATA alone.
  - n is `(max length − 8) / element size`, **for the `0xF5` form only**: the JSON form arrives as
    `varchar(max)`, whose max length says nothing about n.
  - **A raw scan of a vector in the JSON form reads `VARCHAR`**, the server's own text -- the one
    exception to acceptance 2 **(derived)**. The describe says `varchar(max)` for such a column (V3),
    so there is no n on the wire, and a raw scan has no catalog to take one from; binding `FLOAT[n]`
    would fail the init-time shape check. Through the catalog the column is `FLOAT[n]` in both forms,
    the JSON parsed on the client, because the catalog knows n. The 2025 CI job covers the raw-scan
    float16 and no-feature cases.
- **Catalog type.** `ARRAY(FLOAT, n)`. The metadata queries name a column's type by
  `ISNULL(TYPE_NAME(c.system_type_id), …)` (`mssql_metadata_cache.cpp:205, 237`,
  `mssql_primary_key.cpp:61`), which says `varbinary` for a vector. They gain the user type's name
  when it is `vector` (`user_type_id` 255).
  - The element type is `sys.columns.scale` (0 or 1). n is `(max_length − 8) / (scale = 1 ? 2 :
    4)` **[measured]** V5.
  - 2025's `vector_dimensions` / `vector_base_type_desc` say the same, but the queries do not name
    them, because the query text must also compile on 2017–2022.
  - An alias type over `vector` cannot exist: Msg 42212 **[measured]** V5.
  - A float16 vector widens to `FLOAT` exactly.
- **Without the feature, and for float16 under version 1,** the column is still declared `FLOAT[n]`.
  - It arrives as `varchar(max)` PLP text under `Latin1_General_100_BIN2_UTF8`, as `[e1,…]` with each
    element printed `%.7e`. It is parsed on the client.
  - **float32 is inexact** **[measured]** V2. 8 significant digits do not identify every float32.
    Two neighbouring values print as the same text, and about 1.5 % of float32 values read back as a
    neighbour, one ulp (unit in the last place) away.
  - **float16 is exact** **(derived)**: 8 digits are more than float16 needs, and the values V2
    tried print exactly.
  - A one-line `WARNING` per catalog says so the first time a float32 vector is read this way.
- **The describe.** **[doc]** says `sp_describe_first_result_set` "doesn't correctly return the
  vector data type".
  - The procedure and `sys.dm_exec_describe_first_result_set` follow the session **[measured]** V3.
    On a session that acknowledged the feature, a float32 column is `vector(n)` (165 / 255, max
    length 20 for n = 3). A float16 column is `varchar(max)` on every session, as is any vector on
    a session without the feature.
  - In each case it names the form that session streams. With the setting fixed per catalog, one
    catalog's describe and stream agree. A stream that still differs is the existing shape-check
    error (for example, after a failover to another build).
- **Write.** The statement path sends `CAST(N'[…]' AS vector(n))` with 9 significant digits
  (`%.9g`), which is exact for float32 **(derived)** from V2.
  - COPY, INSERT BULK and `#stage` declare `vector(n)` / `vector(n, float16)` in the INSERT BULK
    statement. They send each value's bytes, the header and the elements, as `varbinary(length)`
    (`0xA5`) on every session **(derived)**. No JSON is needed.
  - The server takes `0xA5` with the feature and without it, float32 and float16 alike, and stores
    the bytes as sent **[measured]** V6.
  - `0xF5` would work only on a session that acknowledged the feature (4816 otherwise), so one
    form covers both.
  - A wrong length is the server's 7347, and a bad header its 42206 **[measured]** V6.
- **CTAS.** A CTAS or COPY creates `vector(n)` from `FLOAT[n]` (n ≤ 1998) on a server
  that has the type (2025, Azure SQL), and refuses by name elsewhere. `DOUBLE[n]` is refused with the
  fix named (`::FLOAT[n]`) **(derived)**: a narrowing the user should write.
- Filters on a vector are never pushed, and it is never a key (D2).
- **As built (T3).** `codec/sql_vector` (`vector_bytes`, DuckDB-free and fuzzed by `fuzz_vector`;
  `vector_codec`, the vectors). Where it departs from the text above:
  - The statement path's literal is `N'[e1,...]'` (`%.9g`), not `CAST(N'[…]' AS vector(n))`. The
    server converts a string to the column's own vector type, float16 included. A CAST would need
    the element type, which an UPDATE's VALUES-join rows do not carry, and a `vector(n)` cast into a
    float16 column is a conversion nobody measured. Accepted by the owner, 2026-11-20: the literal
    stays until the RPC-parameter spec (#515) replaces it.
  - The fallback's `WARNING` is said once per column per statement, as D8's is, not once per catalog:
    the stream holds no catalog. It is said when a vector column was read into FLOAT[n] from its text
    on a connection that was not granted VECTORSUPPORT. Under a grant only a float16 column is text,
    and that text is exact. Accepted by the owner, 2026-11-20.
  - A CTAS / COPY into a server without the type is refused by the server itself (Msg 2715, "Cannot
    find data type vector"); no version check runs on the client. Accepted by the owner, 2026-11-20.
  - The remote-pushdown writer vetoes a vector column in a pushed result. A pushed statement's types
    are fixed before it runs, and a vector's wire form follows the session (V3: varchar(max) for
    float16). A pushed INSERT ... SELECT, which copies its columns as written, is not vetoed.
  - The JSON text may also arrive as nvarchar(max), on a session without UTF8SUPPORT; it is parsed
    from UTF-16 then.
  - A staged MERGE stages every value assigned to a vector column as that column (like-target), not
    CTAS-typed from FLOAT[n]: a float32 vector(n) in #src is not assigned to a float16 column (42238,
    measured on 2025).

### D5: `hierarchyid`

The column is read bare (UDT `0xF0`) and decoded on the client into the `ToString()` text, so its
type stays `VARCHAR`. It is non-breaking, and the server's `CAST … NVARCHAR(MAX)` goes. The text does
not sort like the tree, so it stays out of ORDER BY pushdown, and filters stay in DuckDB (D2). Writes
are unchanged (a string literal the server parses).

**As built (T4).** `codec/clr/hierarchyid` decodes the bit string (13 label ranges, a level bit, a
continuing label stored as its value + 1, zero padding shorter than a byte) and encodes it back, for
the tests and the fuzz harness: one encoding per value, so `fuzz_hierarchyid` asserts a decoded value
encodes to its own bytes. Checked against G2's server bytes (the root, `/1/2/`, `/1.5/-2/`) and each
range's bit layout at its ends (`test/cpp/codec/test_hierarchyid.cpp`). H1 is run against the server
by `test/sql/types/hierarchyid_read.test`, not recorded in `measured/`: every range's first and last
value at a level's end and inside one, negative and fractional labels, depth 20, an 885-byte path
and 200 values `GetDescendant` made, each compared with `ToString()` through the catalog and a raw scan.
`MSSQLColumnInfo::ReadFormFor` answers Bare; `comparison_differs` stays true. A user CLR type is a
`BLOB` in a raw scan (`ColumnMetadata::IsUserClrUdt`; the describe names it by `system_type_id` 240
and `user_type_schema` / `user_type_name`, its `system_type_name` NULL -- from the documentation,
checked by `test/sql/types/clr_udt_raw_scan.test`, whose assembly `test/clr/build.sh` builds in a .NET
SDK container); through the catalog it keeps `CAST(… AS NVARCHAR(MAX))`.

### D6: `geometry` / `geography`

**Read.** The column is read bare: UDT `0xF0`, PLP, the MS-SSCLRT value **[spec]** (MS-TDS
2.2.5.5.2). `.STAsBinary()` goes, and so does its server CPU. The kernel writes ISO WKB: Z and M are
kept (a change for data that has them), the SRID of each value is read but not checked (DQ-45). The
types:
- `geography` → `GEOMETRY('OGC:CRS84')`, whatever SRID a value
  carries. A value in another SRID
  (4120 – 4999 are allowed) keeps the label; this is documented;
- `geometry` → `GEOMETRY`;
- `geometry_as` (ATTACH option of `TYPE mssql` and `TYPE mssql_backup`, a `mssql_backup_scan` parameter;
  the whole column) says what the column is instead (owner, 2026-11-20):
  - `'geometry'` (the default): the types above;
  - `'wkb'`: `BLOB`, the ISO WKB the kernel writes, the curves included (8 – 10, G1's forms), which
    other tools read;
  - `'native'` (D6's first `'blob'`): `BLOB`, the MS-SSCLRT bytes, read bare (the UDT `0xF0` value as
    it arrives, no server cast). They are the bytes `CAST(g AS varbinary(max))` returns (G2: 15 of 15,
    NULLs included) and a backup stores, so the catalog, a raw scan and the backup scan agree; a
    server cast would have made the TDS path differ from the backup, which has no server (owner,
    2026-11-14, on #555's review). They load back by `CAST(… AS geometry)` (G7).

A curve (version 2 shape types 8 – 10, figure attributes 2 / 3) or a `FullGlobe` (shape type 11)
under `'geometry'` is **NULL, and one WARNING per column per scan** as it meets one, as D8's
datetime2(7) out of range: `column "dbo"."t"."g": 3 values a GEOMETRY cannot hold (a CircularString,
…) read as NULL; geometry_as 'wkb' or 'native' reads them` (owner, 2026-11-20: a query is not failed
for a value; first decided as an error, DQ-45). DuckDB's GEOMETRY holds types 1 – 7 only
(`FromBinary`; K1: the curve codes and 126 refused), so writing the bytes unchecked could let an
invalid value in. A stored POINT EMPTY is read as DuckDB's POINT EMPTY, not the server's MULTIPOINT
EMPTY (owner, 2026-11-20; G1).

A raw `mssql_scan` takes the type from UDT_INFO's type name (geometry, geography, hierarchyid, else
`BLOB`) and the catalog's `geometry_as`.

**Measured** (2026-11-20: G1, G3 and K1 for the read; G7 for the write; `measured/`).
- **The decoder.** A prototype of the kernel's mapping gave `AsBinaryZM()` and `STAsBinary()` byte for
  byte for every one of 65 values: every OGC type, EMPTY of each, holes, collections, Z / M / ZM, the
  curves and FullGlobe. It did so on 2019, 2022 and 2025, which store every value alike. The only
  conversions are:
  - `geography` stores latitude first (G3), and WKB gives longitude first;
  - a missing Z / M is stored as NaN `0xFFF8…`, and WKB gives `0x7FF8…`.
- **What `AsBinaryZM()` does with EMPTY and FullGlobe.** POINT EMPTY becomes MULTIPOINT EMPTY, an
  EMPTY member of a MULTIPOINT is left out, and FullGlobe is type 126.
- **What DuckDB takes.** `GEOMETRY('OGC:CRS84')` needs no extension, and DuckDB takes ISO Z / M / ZM
  and MULTIPOINT EMPTY. It refuses the curve codes and 126, as this section says. A POINT EMPTY of its
  own is a point of NaN coordinates (K1).
- **The write** (as T5 left it; T6 replaces it, § Write below: the client's MS-SSCLRT on every path).
  `STGeomFromWKB` takes ISO Z / M / ZM, so the write keeps them. The server refuses a
  NaN point, which is DuckDB's POINT EMPTY: the writer sends `POINT EMPTY` (G7).
  A NaN in Z is taken: a value with Z on some points only (read with NaN for the missing ones)
  writes back as the stored value, byte for byte, its NaNs the server's NULL (measured 2026-11-23 on
  the row path, `spatial_read.test` `line_zpartial`; review of #594).
- **POINT EMPTY** is read as POINT EMPTY, the value as stored (owner, 2026-11-20).

**Write** (T6; DQ-51, owner 2026-11-30, after G4 and G8).

- **Why the flags decide the design** (G4). INSERT BULK computes nothing on the server: a spatial column
  takes the value already in its MS-SSCLRT form. The server checks that form's structure (a value cut short,
  garbage, an SRID `geography` does not know, an unclosed ring: 6522) but takes two property bits as given and
  never recomputes them: V (valid) and, for `geography`, H (larger than a hemisphere). A V of 1 on an invalid
  shape makes the server answer wrongly (a bowtie has area 0); a V of 0 makes every method fail (24144) until
  `MakeValid()`; a missing H makes a geography that answers for two shapes. GDAL's MSSQLSpatial driver builds the
  bytes on the client: V set outright for a point or one segment, by `OGRGeometry::IsValid` (GEOS) for the rest,
  H never, the rings of a geography reoriented.
- **One encoding on every path** (owner, 2026-11-30): the value's MS-SSCLRT bytes built on the client by the kernel
  (below), so a value is stored alike whichever path its statement takes. No server conversion anywhere, no
  `STGeomFromWKB`.
  - **The bulk wire, `geometry` and `geography` alike** (BCP only on the wire, no staging through temporary
    tables for a load): COPY, CTAS and an INSERT past the threshold load the bytes straight into the target table,
    with the parallel writers, TABLOCK and minimal logging every other type has. COLMETADATA declares the column
    `varbinary(max)` under the INSERT BULK's declared `geometry` / `geography`: the server refuses the UDT itself
    there in every form, its own COLMETADATA bytes for the column replayed verbatim included, and a
    `varbinary(8000)` (G4), so each value carries the PLP frame. The staged UPDATE / DELETE and the staged MERGE
    keep spec 080's own `#stage` / `#src` (a DML's rows joined to its target, whatever their types): their spatial
    columns are filled by the same bytes on the same wire.
  - **The statement path** (INSERT … VALUES below `mssql_insert_bcp_threshold`, the UPDATE VALUES join,
    RETURNING): the bytes as a literal, `CAST(0x<bytes> AS geometry | geography)` -- the server takes its own form
    so (G7), checking the structure as on the bulk wire. Until row DML moves to RPC parameters (#515; owner,
    2026-11-30): an RPC parameter typed as the UDT itself (0xF0, UDT_INFO_IN_RPC) is taken with no cast,
    `INSERT … VALUES (@g)` (measured, G4), and replaces the literal then.
- **The kernel** (owner 2026-11-20: vectorized, a chunk's column at a time, no allocation per value, as T5's read
  kernel): ISO WKB → MS-SSCLRT version 1, the inverse of T5's `ToWkb`, DuckDB-free (`codec/clr/ssclrt_write`),
  its arrays reused across the column, writing into the BCP buffer. G1: its bytes equal the server's for every
  value a GEOMETRY holds but the two named below (`test_ssclrt_write`).
  - Points as stored: a `geography` point latitude first (G3); a missing Z / M (NaN in the WKB) as the server's
    NaN `0xFFF8…`; -0 as 0; Z and M blocks after the points.
  - Properties: Z / M from the WKB type; P for a lone non-empty POINT; L for a lone LINESTRING of two points (the
    server sets L on a degenerate one too, G8); V by the checks below; H never.
  - Figures and shapes as the server writes them (G1's forms: ring attributes 2 exterior / 0 interior, 1 a line
    or a point; a POINT EMPTY a POINT shape with no figure); no curves (a DuckDB GEOMETRY holds none).
  - **`geography` rings, as GDAL orients them:** an exterior ring counterclockwise and a hole clockwise, in
    longitude / latitude, decided as `OGRLinearRing::isClockwise` decides it -- the turn at the ring's
    lowest-rightmost vertex (a vertex of its hull), else, the vertex repeated or the turn straight, its signed area
    -- both exact here (Shewchuk's `orient2d`, the area an exact expansion), and the reversed ring's answer the
    exact opposite: a ring written backwards and read back is written again alike (`fuzz_ssclrt_write`). A ring
    with no area keeps its direction. So every polygon is the smaller part of the sphere and H is 0.
    DuckDB has no geography type and its sources (GeoParquet, GeoPackage) carry no larger-than-a-hemisphere
    meaning. A polygon meant to be larger than a hemisphere cannot be written (documented; G1's `g_poly_big` /
    `g_mpoly_big` are the kernel's two exceptions). A ring across the antimeridian (an edge more than 180 degrees of
    longitude long, or exactly 180: over a pole) is decided with its longitudes unwrapped from its first point, each edge the short way round as
    the server draws it (#706: oriented by its planar area, as GDAL does, the 24,619 km2 strip
    `POLYGON ((179 0, -179 0, -179 1, 179 1, 179 0))` was written as the rest of the globe). A ring round a pole once,
    or on one (a vertex on it, an edge of exactly 180 degrees), is decided on the sphere (the review of #720: a north
    cap of 0.25 % was written as 99.75 % both ways round, and a wedge to the pole by its pole vertex's longitude): the
    solid angles of the triangles its great-circle edges make with a point c (Van Oosterom and Strackee), summed
    exactly, are the area on its left when -c is on its right, else minus the area on its right, so the smaller side is
    on its left when the sum is in (0, 2 pi) or below -2 pi. Each angle is computed with its edge's ends in one order by
    value and negated for the other, so the reversed ring gets exactly the opposite answer whatever point it starts at
    and however products are fused into multiply-adds (arm64 builds contract them); c is the one of four fixed points
    whose antipode, where the formula is singular, is farthest from the ring; a vertex on a pole is the pole. Decided so
    with a smaller side above the sum's error, the ring holds (V) though its points line up in the plane (`STIsValid` 1
    for (0 80, 120 80, -120 80); a V 0 made the server refuse `STArea`); a spike through a pole does not, and a ring round
    a pole twice crosses itself: both keep the plane's V. Longitudes are reduced by `remainder(x, 360)` and steps are
    `remainder(difference, 360)`, so a longitude past a turn is taken the short way, as the server does, and the whole
    turns stay exact for any stored longitude. A ring that neither crosses nor touches a pole keeps GDAL's decision in the plane: its side on the sphere can be the
    larger when its great-circle edges bulge past its other vertices (`POLYGON ((0 0, 170 10, 85 30, 0 0))` is kept, the
    server reading 490,881,194 km2), and one that lines up in the plane keeps V 0 and its direction, though `STIsValid`
    answers 1 for (0 0, 1 1, 2 2). Deciding every ring on the sphere costs about ten times the orientation step (26 ms
    against 2.2 ms for a ring of a million points): a documented limit, by the owner's decision (2026-12-03), though
    not a rare shape (the review of #720: `POLYGON ((0 60, 90 60, 45 65, 0 60))`, a 90-degree edge at 60 N, is written
    as 99.86 % of the sphere; 237 of 3,000 random rings at high latitude); a polygon that needs the sphere is built on
    the server (`geography::STGeomFromText` through `mssql_exec`, the text from the spatial extension). A ring of
    exactly a hemisphere's area (the angles' sum 2 pi, a ring on the equator) keeps its direction and holds (V); a
    ring round a pole more than once crosses itself, V 0 at any latitudes. Detected beside the extremes (the longest
    longitude step, a max a point: +7 % on the geography encoder, nothing measurable on a bulk insert of 100,000
    polygons), unwrapped only for such a ring. A value with no point carries no Z / M flag, as `STGeomFromWKB` stores
    the same WKB (#707), and a valid geography whose envelope the server finds wider than a hemisphere is the third
    byte exception (the server's version 2 with 0x20; `EnvelopeCenter()` alone differs; documented, #707).
  - **V: simple checks, as GDAL's driver sets it without GEOS** (owner, 2026-11-30; G8's oracle and polygon
    loads):
    - POINT, MULTIPOINT: 1 (duplicates, EMPTY members and 1e308 are valid; a non-finite X / Y other than an
      EMPTY point's NaN is refused by name).
    - LINESTRING, MULTILINESTRING: 0 when a line has fewer than two points differing in X / Y (Z does not count:
      the server agrees on all of G8's 15 700 lines), else 1. The server's own line rule is not reproducible on
      the client -- it computes on a snapped grid with a tolerance and has its own outcomes (`(0 0, 1 1, 1 1)`
      invalid, `(0 0, 0 0, 1 1)` valid; a non-adjacent retrace valid): an exact overlap test disagreed with it
      both ways on 1 980 lines, so the kernel claims invalidity only where the server is certain to.
    - POLYGON, MULTIPOLYGON, a collection holding one: a ring not closed in X / Y, or of fewer than four points,
      is **refused by name** before anything is sent (the bulk load would fail on the unclosed one, 6522;
      `STGeomFromWKB` refuses both, 24119 / 24118); a ring with fewer than three distinct points, or all of them
      collinear (an exact orientation predicate, Shewchuk's `orient2d`), gives V 0 (the server's own answer,
      G8); else 1. A bowtie, a hole outside its shell, a ring that touches itself are written with V 1 and answer
      wrongly on the server: the docs say so beside the ways out -- `ST_MakeValid` in DuckDB before the write,
      or `spatial_validate`.
  - **`spatial_validate`** (BOOLEAN, default false; the setting `mssql_spatial_validate`, the ATTACH option
    `spatial_validate` over it, COPY's option over both; owner, 2026-11-30): V is the simple checks AND the
    `spatial` extension's `ST_IsValid` (GEOS), as GDAL sets it -- bound from DuckDB's catalog when a statement
    writing a spatial column is planned and run once per chunk on the column (a `BLOB` source -- `geometry_as
    'wkb'` / `'native'` -- is not checked: `ST_IsValid` takes a `GEOMETRY`). Set while `spatial` is not loaded,
    the write is refused by name at planning (`LOAD spatial`; a pushed constant, whose UDT parameter carries no
    verdict, goes as the literal). GEOS's rules are not the server's (G8): a value it
    calls invalid is stored with V 0 and fails the server's methods until `MakeValid()`; that is what the setting
    asks for. GEOS is not linked into the extension (LGPL; `spatial` carries it). Every path applies it, the
    statement path's literal included.
- **SRID.** SQL Server keeps one per value (a column declares none; one column held 0 and 4326, and an
  operation between two SRIDs is NULL); DuckDB keeps a CRS per column type. A `geography` target is 4326: the
  binder's cast to `GEOMETRY('OGC:CRS84')` refuses any other CRS before the sink. A `geometry` target takes the
  source's CRS where the plan shows it -- COPY and CTAS from the source's column type; INSERT, UPDATE and MERGE
  from the expression under the binder's cast to the column's `GEOMETRY` (owner, 2026-11-30: from the plan, else
  0), one CRS for every row of a VALUES list -- else 0. A CRS becomes an SRID through `CoordinateReferenceSystem`:
  `EPSG:n` → n, `OGC:CRS84` → 4326, `OGC:CRS83` → 4269, `OGC:CRS27` → 4267, an SRID-typed one its number, a full
  definition identified by `TryIdentify`; one that names no EPSG code is refused by name before anything is
  sent. `geometry` takes any SRID (G4: 0 and 12345).
- **A CTAS or COPY from `GEOMETRY`, any CRS, creates `geometry`** (DQ-45); today it creates `VARBINARY(MAX)`. A
  `GEOMETRY('OGC:CRS84')` source creates `geometry` too (its values SRID 4326): a `geography` table is created by
  the user first.
- **`geometry_as 'native'` writes** (T5 refused them by name): the BLOB is the server's own bytes, sent as they
  are (the statement path `CAST(0x… AS geometry)`, G7; the bulk wire the bytes), its flags the server's. A BLOB
  not read from the server is the writer's to vouch for: documented. `geometry_as 'wkb'`'s BLOB is WKB and goes
  through the kernel as a GEOMETRY does.

**T5 as built** (2026-11-20).
- **The kernel**: `codec/clr/ssclrt_wkb.{hpp,cpp}` (`ToWkb`), DuckDB-free, G1's prototype in C++. It
  checks everything the writer relies on and refuses by name (`SpatialStatus`): a value cut short or with
  bytes after it, a version other than 1 / 2, an undefined property bit or P with L, a figure out of
  order or past the points or with an attribute past 3, a shape whose parent is not a collection before
  it or not on the depth-first path, a MULTI* member of another type, a leaf with the wrong number of
  figures or points, a curve in version 1, a FullGlobe anywhere but alone, segments that do not cut a
  compound's points or are left over, collections nested past 64. Past DuckDB's 15 (its
  `MAX_RECURSION_DEPTH`) a value is `NotGeometry`, as a curve is. Every prefix of every G1 value is
  refused (`test_ssclrt`).
- **POINT EMPTY, decided where the owner left room**: DuckDB's POINT EMPTY (a point of NaN in every
  dimension, Z / M included) wherever a POINT is stored with no figure -- the value, a GEOMETRYCOLLECTION
  member, **and a MULTIPOINT member**, which the server leaves out. One rule: the value as stored, and
  what DuckDB itself makes of `MULTIPOINT(1 2, EMPTY)` (a NaN member). The other EMPTY members (a
  LINESTRING, POLYGON or collection EMPTY in a MULTI* or a collection) are the server's form. Five G1
  values differ from `AsBinaryZM()` for it: `point_empty`, `g_point_empty`, `mpoint_with_empty`,
  `mpoint_z_empty`, `gc_with_empty`; the other 60 are its bytes. (T6: the server refuses a NaN point, so
  each of these writes back only once the writer rewrites it.)
- **The codec**: `codec/clr/spatial_codec` (`FinalizeKernel::Spatial`, the per-value and constant
  paths). A GEOMETRY target is decoded whatever `geometry_as` says (a raw scan's `column_types :=
  ['GEOMETRY']` under `'native'`); a BLOB target is the WKB under `'wkb'`, the binary kernel's bytes
  under `'native'`. A malformed value (bytes that are not MS-SSCLRT) is NULL too, with a `WARNING` of its own naming the column and the first value's fault, in every mode that decodes: one value that cannot be read never fails the scan of its table (owner, 2026-11-20). A compound curve's segments are checked before a curve is answered NULL, so corrupt segments are a malformed value, not a curve (review of T5).
- **`geometry_as`**: an ATTACH option of `TYPE mssql` only (no setting: DQ-45 names an ATTACH option),
  parsed before the network (`ParseGeometryAs`), held in `MSSQLCatalogStartup::geometry_as` and set on
  `tds::ColumnMetadata::geometry_as` by every reader of a catalog's COLMETADATA -- the stream after
  COLMETADATA, the describe, sp_prepare's answer, the RETURNING parser -- before its type is asked; the
  column type follows it in `MSSQLColumnInfo` (`'wkb'` / `'native'`: BLOB). **Not registered on the
  backup side**: there a spatial column is its stored bytes until T8 hooks the kernel, and a
  `geometry_as` defaulting to `'geometry'` would have named bytes; a TODO in `TypeReading` says so.
- **The warning**: one per column per stream, as D8's, but not counted through D8's `ChunkOutOfRange`
  (0 for anything but a datetime2 read as TIMESTAMP_NS): the kernel counts its NULLs in
  `SpatialColumnNotes` (`not_geometry`; `malformed` and the first one's status for a value that is not
  MS-SSCLRT, NULL too since the owner's 2026-11-20 rule, with a WARNING of its own), the stager's
  `SpatialNotes` and the per-value path's, and `mssql::LogSpatialNotes` words them by the column's type
  -- for the stream (`SurfaceSpatialWarnings`) and for INSERT … RETURNING (`MSSQLReturningParser`) alike,
  with no count, as a streaming scan says it at the first chunk that meets one: `mssql: column "g"
  (geometry) holds values a GEOMETRY cannot hold (a CircularString, CompoundCurve, CurvePolygon or
  FullGlobe, or collections nested deeper than 15), read as NULL; attach with geometry_as 'wkb' (ISO WKB,
  the curves included) or 'native' (the stored bytes), and drop any column_types override to GEOMETRY
  (it still decodes into one), to read them`. The stream knows the column, not its table, so the table is not named (D8's form).
- **Comparisons**: `ComparisonDiffersFor` now names geometry / geography (D2's third answer: under
  `'wkb'` / `'native'` a `BLOB` filter would otherwise have been pushed against the column), so a
  filter on one runs in DuckDB; `IsSpatial()` asks the type name now that the read form is `Bare` (the
  `SpatialBinary` form is gone). `IS NULL` / `IS NOT NULL` and `COUNT(col)` are pushed, in every
  `geometry_as` (owner, 2026-11-20, on the review of T5, which had them vetoed): the server answers by the
  real values, so a `DELETE … WHERE g IS NULL` cannot take a curve's row, which DuckDB reads as NULL; the
  server's `IS NOT NULL` / `COUNT` count the curves, documented. What DuckDB computes over the column does
  see NULL (`SET g = <expr over g>`, `coalesce(g, …)`, a cross-catalog `INSERT … SELECT`): documented,
  with `'wkb'` the way to keep curves. The same divergence exists for a `datetime2(7)` read as NULL under
  D8's default, unchanged here.
- **Writes** untouched: `BulkWireTakesType` still refuses spatial, the statement path still wraps the
  WKB in `STGeomFromWKB` (which takes ISO Z / M, G7). Under `'native'` the values are the stored bytes,
  which `STGeomFromWKB` would refuse with an opaque 24xxx error: an INSERT naming such a column, or an
  UPDATE setting one, is refused by name at planning (`RefuseNativeSpatialWrite`, review of T5); a DML
  pushed whole copies on the server and is not affected.
- **Cost** (review of T5, after G6's first measure, 163 ns a value end to end): the decoder
  (`WkbDecoder`) is kept for the column-chunk, its arrays cleared but not freed, so a column allocates
  nothing per value once it has met its widest; a single point or line (P / L) takes a path that
  checks the length and writes the header and the points, with no arrays and no shape walk; the WKB is
  sized first (a walk counting lengths, which also checks the segments) and written straight into the
  vector's string heap, no buffer copied after; coordinates are copied eight bytes at a time. Measured
  on the M-series laptop, kernel alone: a geography point 150 -> 7.5 ns, a polygon of two rings 44 ns;
  staged and decoded, 18.5 ns a point (`test_ssclrt`'s printed throughput). A WKB past 4 GiB (a DuckDB
  string's length is 32 bits) is refused by name (`TooLarge`).
- **Tests**: `test/cpp/codec/test_ssclrt.cpp` (G1's 65 stored values with their expected WKB, the
  server's `AsBinaryZM()` but for the five above; both modes; DuckDB's `Geometry::FromBinary` takes every
  non-curve output unchanged; every prefix refused; malformed values by status; the stager, constant and
  per-value paths under each `geometry_as`); `test/sql/types/spatial_read.test` (the G1 values on a
  server: every value against `AsBinaryZM()` / `CAST(g AS varbinary(max))`, the curves NULL with the
  warning, the raw scan in its three binds, the 079 vehicle, RETURNING, a Z / M value written back);
  `fuzz_ssclrt`, seeded from G1's stored bytes.

**T6 as built** (2026-12-01).
- **The kernel**: `codec/clr/ssclrt_write.{hpp,cpp}` (`SsclrtEncoder`), DuckDB-free. Two passes per column, as
  the string kernels: `Add` reads a value's structure only (types, counts, figures and shapes, the size it will
  take; a lone point or line of two points by a path with no arrays), `Write` copies the coordinates from the
  WKB straight into the wire buffer (a little-endian 2D geometry figure by `CopyPlanar`, a loop the compiler
  vectorizes, finiteness ORed over the exponent bits) and makes every check that needs them on the way: V's,
  finiteness, latitude, antipodal edges, the ring's closure. V is patched into the properties byte at the end.
  Orientation and collinearity are exact (`Orient2D`, Shewchuk's adaptive predicate; the fallback area an exact
  expansion). G1's bytes equal the server's but for the two named (`test_ssclrt_write`). Measured on the M-series
  laptop (`make bench-spatial-write`, plan + scatter): a point 14.6 ns (a varbinary of the same bytes 7.5), a line
  of 10 points 28, a polygon of 5 points 30, of 100 points 115 (varbinary 47).
- **The column**: `codec/clr/spatial_codec` -- `PlanColumn` (the column's records and wire lengths, a `thread_local`
  plan per column kept across chunks), `ScatterBlock` (the PLP frame, the record written in place, its verdict),
  `EncodeToBcp` (the row path), `SpatialLiteral` (`MSSQLValueSerializer`, the statement path's `CAST(0x… AS …)`).
  The BCP column is `BIGVARBINARY` 0xFFFF in COLMETADATA (`BCPColumnMetadata::FromServerColumn`) and `geometry` /
  `geography` in INSERT BULK's declaration; `BulkWireTakesType` takes them, so an INSERT past the threshold, a
  staged UPDATE / DELETE's `#stage` and a staged MERGE's `#src` load them like any type. `geometry_as 'native'`'s
  BLOB is copied as it is (`SpatialColumnPlan::native`); `RefuseNativeSpatialWrite` is gone.
- **SRID**: `SridOfType` / `SridOfCrs` (`spatial_codec`): the column's DuckDB type's CRS, `ColumnSridOf` the one
  refusal of a CRS naming no SRID (at COPY's bind, before a CTAS's CREATE, at an INSERT's / UPDATE's planning).
  The binder's cast to the column's bare GEOMETRY drops the CRS, and the optimizer folds it into a VALUES list's
  constants and a constant SET, so the plan no longer showed it (they were written with SRID 0): MSSQLOptimizer's
  pre-optimize hook (`KeepSpatialCrsUnderDml`) leaves that cast out under an INSERT / UPDATE of a catalog table --
  in the projection feeding it, and in a VALUES list under it when every row's cast drops one CRS -- and retypes
  the references to it, so the column's type carries the CRS to the sink; `SourceSrid` (`mssql_catalog_plan`) reads
  the plan's type, else (the optimizer off) the cast in the projection. COPY takes each spatial load column's SRID
  from the source column of its name, whichever way its load columns came (a table it created had them from the
  new table, SRID 0: found writing the tests); CTAS from the source column's type. A staged MERGE strips a GEOMETRY cast over a source with a CRS when it stages
  (`mssql_merge_rewrite`), so `#src` keeps the CRS. An RPC parameter's from the value's type
  (`mssql_sql_params`, a UDT parameter: 0xF0, UDT_INFO_IN_RPC `sys.geometry` / `sys.geography`).
- **A DML pushed whole** (`mssql_node_writer_dml`): a spatial constant -- a GEOMETRY constant, a cast of a string /
  BLOB constant, `st_geomfromwkb(X'…')` / `st_setcrs(…)`, whatever the rewriter folded it to -- is read into a
  GEOMETRY value (`ReadSpatialConstant`) and sent as a UDT parameter (`WriteSpatialConstant`), or as the literal
  under `spatial_validate`; a constant in a CRS that names no SRID, or a `geography` one not 4326, is vetoed (the
  binder would refuse it unpushed). So an UPDATE of a table with no usable key goes to the server whole.
- **`spatial_validate`**: `codec/clr/spatial_validate.{hpp,cpp}` (`SpatialValidator`: `st_isvalid(GEOMETRY)` bound
  through `FunctionBinder`, DuckDB's catalog error for a missing function turned into ours; `Validate` one
  `ExpressionExecutor` call per chunk's column; `ValidatorFor`: COPY's option, then the ATTACH option, then the
  setting). Held on `BCPColumnMetadata::validator`, `MSSQLInsertColumn` / `MSSQLUpdateColumn::validator`,
  `MSSQLStagedDml::spatial_validator`; `SpatialColumnPlan::verdicts` ANDed into V by `ScatterBlock`.
- **Found building it**: the UPDATE VALUES join's alias `v` was ambiguous beside a CLR-typed column named `v`,
  whose `v.[v]` the server also reads as the column's member (now `mssql_v`); `fuzz_ssclrt_write` found that the ring checks answered by the points' order (an exterior ring of
  near-subnormal coordinates read as collinear one way, its orient2d products underflowing, and not the other
  -- a geography ring the kernel reverses was then written with another V when read back and written again):
  geography's collinearity is decided against the ring's extreme vertices and its orientation by an exact
  predicate whose reversed answer is the exact opposite; the Z / M block asked a ring's orientation once per
  point (now written with each figure's points, the orientation decided once); a VALUES list's constants and a COPY
  into a table it created were written with SRID 0, and a CRS naming no SRID passed there (and a CTAS refused it
  after its CREATE): the SRID bullet above.
- **Tests**: `test/cpp/codec/test_ssclrt_write.cpp` (G1 byte for byte, G8's line rule, the polygon checks,
  geography's refusals and orientation, a ring and its reverse written alike, every prefix refused),
  `test_spatial_validate.cpp` (a stand-in `st_isvalid`: the spatial extension has no build for the development
  pin), `test/sql/insert/insert_geometry.test` (every path on a server, SRIDs, refusals, `spatial_validate`'s
  refusal and precedence), `fuzz_ssclrt_write` (G1's WKB and the two regressions; checked against the read
  kernel: what it writes reads back and writes again alike).

### D7: `json` → `JSON`

`TYPE mssql` reports `LogicalType::JSON()` for a `json` column (the recon's T7, accepted with the PR
split). The wire form is unchanged
(`varchar(max)` UTF-8). JSONSUPPORT (`0x0D`) is not requested: it changes nothing but the describe.
Slightly breaking: a `DESCRIBE` says `JSON`. A raw scan keeps `VARCHAR`, the describe's type. `JSON` is
the core's type, but its name resolves only through the json extension's catalog entry, and a pushed
statement names its result types as text (`columns :=` / `column_types :=`): the name `JSON` is
mapped to the core's type there, so a pushed query binds without the extension (found building T7: a
pushed `ORDER BY` over a `json` column failed with `Type with name "JSON" is not in the catalog`).

### D8: `datetime2(7)`

- **The warning.** The kernel counts the values it cannot hold as `TIMESTAMP_NS`. The stream (TDS) or
  the scan (backup) logs one `WARNING` per column per statement, the first time it sees one: `mssql: column
  "ValidTo" holds datetime2(7) values outside 1677-2262 (e.g. 9999-12-31), read as NULL; attach with
  datetime2_7_as 'timestamp' (or SET mssql_datetime2_7_as before ATTACH) to read them`. The NULL
  itself is unchanged by default. The ATTACH form comes FIRST on purpose: the setting is read at
  ATTACH, and whoever reads this warning has an attached catalog by definition, so a bare `SET`
  would change nothing and the next scan would log the same line. A test asserts the message an
  already-attached catalog gets.
- **The setting.** `mssql_datetime2_7_as`, `'timestamp_ns'` (default) or `'timestamp'`, read once per
  catalog at ATTACH like `mssql_client_transcode`, with the ATTACH option `datetime2_7_as` winning.
  Under `'timestamp'` the column is `TIMESTAMP`, the 100 ns digit truncated; filters are rewritten
  over the range of stored values as `time(7)`'s are (`TruncatedReadComparison`), and the column is
  no longer a lossless key (`IsRoundTripExactForKey`: `NotRoundTrip`, as `time(7)`). `column_types`
  and the 079 vehicle follow the catalog's answer.
- **What the key rule costs.** A primary key holding a `datetime2(7)` column then falls through to
  another unique index; a table with no usable key and a `datetime2(7)` column (the default scale)
  cannot be keyed by all its columns either (`mssql_table_entry.cpp:476-486`), so its UPDATE / DELETE
  are refused by name. That is today's behaviour for `time(7)`, documented beside the setting.
- **Plumbing.** The key and filter checks see only the type name and scale today
  (`IsRoundTripExactForKey`, `IsLiteralMismatch`, `mssql_rowid_key_choice.hpp:110-131`;
  `IsTruncatedReadColumn`, `filter_encoder.cpp:329`; `IsGroupable`, `mssql_node_writer.cpp:149-157`;
  primary key discovery, `mssql_primary_key.cpp:228`, has no catalog). They take the column's read
  type instead (`TIMESTAMP` vs `TIMESTAMP_NS`), which the catalog's answer already fixes at ATTACH.
- **ORDER BY** is not pushed for the column, as today. A truncated read keeps the order of one key,
  but not of a key list: two values 100 ns apart tie in DuckDB, which then orders by the next key,
  where the server does not. (`time(7)` and `datetimeoffset(7)` are pushed as any key today,
  `mssql_column_info.cpp:359-361`: that is a bug in its own right, to be filed as its own issue.)
- **The backup scan** reads the setting at bind (it has no ATTACH yet; 085 task 23's ATTACH reads it
  there). That part lands with T8, so T9 itself touches no backup file before 085 PR 3.

### D9: the backup's use of the kernels

`TypeReading` and `MetadataOf` gain one call into a new `src/backup/backup_type_forms.cpp`, which
maps a catalog column to its kernel:
- the disk envelope for `sql_variant`;
- `vector`, detected by its user type (255) and `type_name`, not the xtype. In `syscolpars` it has
  xtype 165 and utype 255, `scale` is the element type and `length` is `8 + n × element size`. The
  stored bytes are the `0xF5` wire value's **[measured]** V4;
- the CLR system types, by name;
- a user CLR type, which stays `BLOB`.

The stager keeps its `Bytes` arm, so no new staging arm is needed. A spatial or `sql_variant` value
that went off row is assembled by PR 3 before the kernel sees it. The state column of
`mssql_backup_columns` says `converted` for each type once its kernel is hooked.

Until 085 PR 3 merges, T1 – T7 touch no backup file. T8 hooks every kernel merged by then; after it,
each later type PR hooks its own kernel.

## What changes for a user

| change | PR | breaking? |
|---|---|---|
| `sql_variant` reads as `VARIANT`, base types kept; raw scans read it | T1 | **yes**: VARCHAR → VARIANT in DESCRIBE, CTAS, Parquet / DuckLake output |
| `VARIANT` values write into `sql_variant` in their own base types | T2 | no (was a string base type) |
| `vector(n)` tables are readable, as `FLOAT[n]`; writes and CTAS `vector(n)` | T3 | no (was unreadable) |
| `hierarchyid` decoded on the client, raw scans read it | T4 | no (same text) |
| `geography` is `GEOMETRY('OGC:CRS84')`; Z / M kept; curves / FullGlobe NULL with a WARNING, `geometry_as` | T5 | **yes**: the type of geography columns; the WKB of values with Z / M; POINT EMPTY; a curve that read before (as whatever `STAsBinary()` emitted) now reads NULL |
| spatial COPY / INSERT BULK / staged DML / MERGE on the bulk wire (client-built bytes), `spatial_validate`; SRID from the CRS; CTAS creates `geometry` | T6 | **yes**: CTAS from GEOMETRY creates geometry, not VARBINARY(MAX); a `geography` polygon whose exterior ring is clockwise is written as the smaller polygon (today's `STGeomFromWKB` reads it as the complement); a `geometry` value takes its source's SRID, not 0 |
| `json` is `JSON` | T7 | slightly: the type name |
| the backup reads the types above instead of their bytes | T8 | yes for backup users of PR 2's `BLOB`s; the backup reader is unreleased |
| `datetime2(7)`: a warning, and `mssql_datetime2_7_as` | T9 | no |

Each breaking row gets a CHANGELOG entry under "Changed", and `docs/type-mapping.md` is updated in the
PR that changes it.

## Experiments

Run on throwaway containers, 2022 and 2025, from the images pinned in `test/backup/gen/images.txt`.
The captured bytes are committed as test vectors (synthetic values only). Each experiment runs before
the PR it decides.

| # | for | what | decides |
|---|---|---|---|
| V1 | T3 | LOGIN7 with VECTORSUPPORT v0 – v3; `SELECT v` from `vector(3)` and `vector(3, float16)`, and expressions over it | the acknowledged version; the `0xF5` TYPE_INFO byte order; the float16 form; UserType |
| V2 | T3 | the same without the feature: the text of 1.0, 0.1, 3.4028235e38, denormals, −0.0 | whether the JSON fallback is exact |
| V3 | T3 | `sp_describe_first_result_set` on `SELECT v`, float32 and float16, with and without the feature | whether the describe and the stream agree |
| V4 | T8 | a backup of `vector(3)` and `vector(3, float16)`: syscolpars xtype / utype / length, the stored bytes | u32 vs u8 + reserved element type on disk; the backup's vector detection |
| V5 | T3 | `sys.columns` and `sys.types` for vector columns on 2025 | how the element type is known |
| V6 | T3 | INSERT BULK into a vector column with `0xF5`, `varbinary` and JSON text, with and without the feature | the bulk form |
| S1 | T1 | `sql_variant` over TDS: one row per base type, char padding, code-page / UTF-8 / SC collations, decimal(38,x), datetime2(7) 9999-12-31, time(7) with a 100 ns digit, datetimeoffset +14:00 | envelope test vectors; the char trim |
| S2 | T2 | INSERT BULK with `0x62` in COLMETADATA | the bulk encoder for `VARIANT` |
| G1 | T5 | every OGC type, EMPTY of each, holes, collections, Z, M, ZM, CircularString, CompoundCurve, CurvePolygon, `FullGlobe`, as `CAST(g AS varbinary(max))`, `STAsBinary()`, `AsBinaryZM()`, `STAsText()` | kernel output equal to `AsBinaryZM()` byte for byte (to `STAsBinary()` without Z / M); the curve and FullGlobe bytes |
| G2 | T0 | a raw `SELECT g, h` with `MSSQL_DEBUG=3` | UDT_INFO layout; MAX_BYTE_SIZE of geometry, geography, hierarchyid; PLP framing of a small UDT |
| G3 | T5 | `geography::Point(50, 10, 4326)` stored | latitude first on disk and on the wire |
| G4 | T6 | INSERT BULK of client-built MS-SSCLRT into geometry / geography columns (`measured/G4.md`, 2026-11-30): valid, a wrong ring orientation, no H bit on a polygon larger than a hemisphere, V forced either way | whether `geometry` skips the stage |
| G5 | — | (dropped: the mixed-SRID rule, settled by DQ-45) | |
| G6 | T5 | bare UDT read vs `AsBinaryZM()`, 1M points: server CPU, wire bytes (`MSSQL_COUNTERS=1`), interleaved A/B | the read's gain, for the PR body |
| G7 | T6 | `STGeomFromWKB` with ISO Z / M codes, and `STGeomFromText` with `POINT(x y z m)` | how a Z / M value is written |
| G8 | T6 | the server's V (and its version / property byte) for points, multipoints, lines and multilines: degenerate, retracing, crossing, closed, overlapping members; geography alike (`measured/G8.md`, 2026-11-30) | the kernel's V rules for points and lines |
| H1 | T4 | `hierarchyid` from the root to depth 20, negative and fractional labels (`/-1/`, `/1.5/`, `/1.-2/`), every Li range boundary, against `ToString()` | the kernel's test vectors |
| J1 | T0 | comparisons, `GROUP BY` and `ORDER BY` on a 2025 `json` column | whether `json` is comparable on the server |
| K1 | T5 | DuckDB at the pin, no server: `GEOMETRY('OGC:CRS84')` cast to and from `GEOMETRY`, with and without the spatial extension; Parquet and DuckLake writes | the label works downstream |
| C1 | T8 | a user CLR type with `IsFixedLength = true`, `Format.Native`, in a backup | where the record holds it |

## Security and hardening

- Every envelope is checked against its value's length: `sql_variant`'s header per base type (S1's
  lengths), the vector header and `8 + dims × element size`, MS-SSCLRT's point, figure, shape and
  segment counts and offsets (a shape's parent before it, figure and point offsets within their
  arrays), hierarchyid's bit string within 892 bytes. A violation is a named error with the column,
  never a read past the value.
- The WKB output of one value is bounded by its input (16 bytes a point plus headers), so it needs no
  growth beyond what 085 D17 reserves.
- Fuzz harnesses, DuckDB-free, seeded from the experiments' vectors: `fuzz_variant_envelope` (both
  envelopes), `fuzz_vector`, `fuzz_hierarchyid`, `fuzz_ssclrt` (registered in `build.sh`
  KNOWN_TARGETS, the Makefile, `cflite-pr.yml` and the README, as the backup harnesses are).
- Writes: literals go through the existing formatters; nothing a value holds is spliced into SQL text
  unescaped.

## Tests and acceptance

- **Integration (CI, 2022)**: every base type in `sql_variant` read through the catalog and a raw
  scan; written back, the base type checked with `SQL_VARIANT_PROPERTY` against **D3's write table
  applied to the tag the read produced**, not against the base type it started as -- D3 lists what a
  `VARIANT` cannot carry, so these round trips CHANGE type and are expected, not failures. The list
  is **D3's write table composed with D3's read table**, not a hand-written one -- composed, sixteen
  base types come back as something else:

  | base type | read tag | returns as |
  |---|---|---|
  | `numeric(p,s)` | DECIMAL(p,s) | `decimal(p,s)` |
  | `money` / `smallmoney` | DECIMAL(19,4) / (10,4) | `decimal(19,4)` / `decimal(10,4)` |
  | `time(0-5)` | TIME_MICROS | `time(6)` |
  | `datetime2(1,2)` | TIMESTAMP_MILIS | `datetime2(3)` |
  | `datetime2(4,5)` | TIMESTAMP_MICROS | `datetime2(6)` |
  | `datetime2(7)` outside 1677-2262 | TIMESTAMP_MICROS | `datetime2(6)` (DQ-44) |
  | `datetime` / `smalldatetime` | TIMESTAMP_MICROS | `datetime2(6)` |
  | `datetimeoffset(0-6)` | TIMESTAMP_MICROS_TZ | `datetimeoffset(6)` at `+00:00` |
  | `datetimeoffset(7)` | TIMESTAMP_NANOS_TZ / _MICROS_TZ | `datetimeoffset(7)` / `(6)`, at `+00:00` |
  | `binary(n)` | BLOB | `varbinary(n)` |
  | `char(n)` / `varchar(n)` | VARCHAR | `nvarchar(n)` |
  | `nchar(n)` | VARCHAR | `nvarchar(n)` |

  The collation and the declared length are not kept either. A base type whose read tag writes back
  to itself -- `bit`, the integers, `real` / `float`, `decimal`, `date`, `time(6)` / `time(7)`,
  `datetime2(0,3,6)`, an in-range `datetime2(7)`, `uniqueidentifier`, `varbinary(n)`, `nvarchar(n)`
  -- returns as itself. The test composes the two tables rather than repeating this one, so a change
  to either cannot leave it stale; every spatial form of G1
  read and compared with `AsBinaryZM()` on the server; geography's CRS; the curves' and malformed values' NULLs and
  WARNINGs, `geometry_as`; spatial COPY / INSERT / UPDATE / DELETE / MERGE round trips with SRIDs 0, 4326 and
  3857; `hierarchyid` against `ToString()`; `datetime2(7)` 9999-12-31 under both settings, with the
  warning in `duckdb_logs` and filters `=`, `<`, `>=` on the sentinel. Two obligations the design
  sections add, named here so this list stands on its own: the warning's **text** asserted for an
  **already-attached** catalog, so it cannot drift back to naming a bare `SET` (D8), and a
  **Z / M row** in the spatial COPY round trip, so the staged path's Z / M rule is exercised and not
  only the statement path's (D6).
- **The spatial write (T6, DQ-51)**:
  - the kernel's bytes equal the server's (`CAST(STGeomFromWKB(w, srid) AS varbinary(max))`) byte for byte for
    every value of G1's corpus that a GEOMETRY holds, `geometry` and `geography`, Z / M / ZM, POINT EMPTY
    anywhere, but the two named (C++, `test_ssclrt_write`);
  - the kernel's V 0 is always the server's 0: G8's 15 700 lines and the polygon loads re-run on CI's server;
  - COPY, CTAS, INSERT on both sides of the threshold, the staged UPDATE / DELETE, the staged and the pushed
    MERGE, round trips, the SRID asserted (0, 4326, 3857 into `geometry`; 4326 into `geography`; an
    unidentifiable CRS refused by name), a `geography` polygon with a clockwise exterior ring stored as the same
    smaller polygon on both paths, the refused rings named, and `spatial_validate` with and without `spatial`
    loaded;
  - measured, interleaved A/B: COPY of 1M points and of 1M polygons on the bulk wire against today's statement
    path, one and four writers, heap and clustered; `spatial_validate`'s cost.
- **Integration (CI, 2025)**: a new job on the 2025 image pinned by digest in
  `test/backup/gen/images.txt` for the 2025 types, `vector` (float32, float16, 1 / 3 / 1998 dims, NULL, with and without the feature) and
  `json`. It runs only the `test/sql/types_2025/` files.
- **C++ tests**: each kernel against the committed vectors.
- **The backup oracle lane** (T8): each type's fixture on 2017 – 2025 (`vector`, `json` on 2025),
  compared with the restored database through `TYPE mssql`, which now uses the same kernels; the
  `geometry_as` and `datetime2_7_as` forms included.

Acceptance:
1. Every value of every fixture equals the server's own conversion ON READ (`SQL_VARIANT_PROPERTY`
   + the cast value, a `char` / `nchar` base value trimmed as the column codec trims it;
   `AsBinaryZM()`; `ToString()`; the float32 bits) on both paths. A `sql_variant` value WRITTEN back
   equals it through D3's write table, whose type changes (the table above) are expected. The VALUE
   survives a round trip with **two stated exceptions**, which are losses rather than spellings: a
   `datetimeoffset`'s offset (the UTC instant is kept, the zone is not -- D3's read table loses it
   too) and a `char` / `nchar` value's trailing padding (trimmed on read, as this acceptance itself
   says). Otherwise the value returns as it went in; only the base type's spelling need not match.
2. A raw `mssql_scan` reads a table of every type in this spec -- with the one exception D4
   states: a `vector` that arrives in the JSON form (float16 under version 1, any vector on a
   session without the feature) reads as `VARCHAR`, the server's text, there being no n on the wire.
3. No type this spec DECODES is read through a server-side rewrite. A user CLR type is not
   decoded -- it keeps its cast through the catalog and its bytes everywhere else (§ Scope).
4. The fuzz harnesses replay clean under ASan and UBSan.
5. `mssql_backup_columns` reports `converted` for every type in this spec (T8 on).

## Tasks

All PRs from main, never stacked. T0 first; T9 at any time (its backup part with T8); then T1 → T2,
T3, T4, T5 → T6 and T7 in any order. T8 after 085 PR 3. T9 is outside the recon's T0 – T8 list:
it carries DQ-44, decided after the split.

| PR | content | days |
|---|---|---|
| **T0** | D2's split of `is_cast_required` (no behaviour change); TYPE_INFO and row framing for `0x62` and `0xF0`, the raw-scan refusal naming the type; experiments G2 (`measured/G2.md`) and J1 (`measured/J1.md`: D2's comparison rule for `json` needs it). #557 | 2–3 |
| **T1** | `sql_variant` read as `VARIANT` (D3): both envelopes, the kernel, catalog / raw scan / describe / `column_types` / RETURNING; S1; `fuzz_variant_envelope` | 5–6 |
| **T2** | `sql_variant` write (D3): literals, refusals, the bulk encoder (S2: INSERT BULK takes `0x62` with the row envelope); CTAS | 3–4 |
| **T3** | `vector(n)` as `FLOAT[n]` (D4): the `0xF5` TYPE_INFO and row framing (moved from T0: the server sends it only under VECTORSUPPORT), VECTORSUPPORT, `mssql_vector_support`, the kernel, the JSON fallback (float16 under version 1, every vector without the feature), writes (the bytes as `varbinary` on the bulk path), CTAS / COPY; V1–V6 (measured); the 2025 CI job; `fuzz_vector` | 4.5–5.5 |
| **T4** | `hierarchyid` on the client (D5); H1; `fuzz_hierarchyid`; a user CLR type read as `BLOB` in a raw scan (moved from T0: testing how the describe reports one needs a CLR assembly, built in a .NET SDK container) | 2–3 |
| **T5** | spatial read (D6): the MS-SSCLRT kernel, bare read, `GEOMETRY('OGC:CRS84')`, curves and malformed values NULL with a WARNING, `geometry_as`; G1, G3, G6, K1; `fuzz_ssclrt` | 5–7 |
| **T6** | spatial write (D6, DQ-51): the client kernel (WKB → MS-SSCLRT, V's simple checks, geography rings) on the bulk wire; `CAST(0x… AS geometry)` on the statement path, a UDT parameter for a pushed constant; `spatial_validate` (`spatial`'s `ST_IsValid`); SRID from the plan's CRS; CTAS / COPY create `geometry`; native writes; G4, G7, G8; `fuzz_ssclrt_write` | 7–9 |
| **T7** | `json` as `JSON` (D7) | 0.5 |
| **T8** | the backup hookup (D9): `backup_type_forms.cpp`, the vector detection fixed, fixtures per type on 2017–2025; C1. Split (owner, 2026-11-24) into **T8a** the CLR system types (hierarchyid, geometry / geography, `geometry_as` as an ATTACH option and a call parameter; fixture `clr_types`), **T8b** `sql_variant` (its disk form measured, `measured/S1d.md`: `SplitDiskVariant` puts it in the TDS form, T1's `EncodeVariant` reads it; fixture `variant`), **T8c** `datetime2_7_as`, **T8d** `vector` (V4 first). C1 was measured in #616 (fixture `clr`) | 2–3 |
| **T9** | `datetime2(7)` (D8): the warning, `mssql_datetime2_7_as` and its ATTACH option, the read type through the key / filter / writer checks, the rewritten filters | 3–4 |

**Total ≈ 31–41 days**, docs per PR included (README type table, `docs/type-mapping.md`,
`DATAMODEL.md`'s codec section, CLAUDE.md's settings table, CHANGELOG). Spec 086 drops tasks 8 – 10,
12, 15 and 16 (10.5 days) to this spec.

## Risks

- **The geography CRS downstream** (K1, measured): `OGC:CRS84` is built in, and Parquet keeps it.
  **DuckLake does not**: the column created as `GEOMETRY('OGC:CRS84')` describes as `GEOMETRY`, and its
  data file says `crs=<null>`. So a lake does not tell `geography` from `geometry` by type, and the
  importer (mssql-ducklake) must carry it some other way. The owner's direction (2026-11-20): an
  explicit import parameter says whether a spatial column's CRS is kept; by default it is not. A
  column's values rarely mix SRIDs, so the importer can take the column's CRS from its values' SRID
  (the reader's kernel reads it per value, D6) and say when another one appears. A COPY TO Parquet under GeoParquet 1.0, the
  default, reads a `GEOMETRY` with no CRS back as CRS84, and one with M as `BLOB`; `GEOPARQUET_VERSION
  'V2'` keeps both.
- **Z / M values change** for anyone who reads them today (they were dropped). Documented as breaking.
- **The vector JSON fallback** is inexact for float32 (V2: about 1.5 % of values a neighbour away).
  A server without VECTORSUPPORT reads them so, and the warning says so. On 2025 that takes
  `mssql_vector_support = false`: 2025 acknowledges the feature (V1), so a float32 vector streams
  `0xF5`; what Azure SQL answers is not measured. The bulk write sends the bytes and is exact either
  way (V6).
- **MS-SSCLRT version 2 details** (FullGlobe's bytes, segment forms) are known only from the spec
  until G1; the kernel refuses what G1 did not show.
- **`datetime2_7_as = 'timestamp'`** makes a datetime2(7) key lossy, as `time(7)` is: such a key
  falls through to another unique index, and a table with none loses UPDATE / DELETE (D8). The
  setting is opt-in for that reason.

## References

- The recon behind this spec (2026-11-13, not committed): its facts are carried into the sections
  above with their sources.
- Spec 086 D2, D6, D8a; spec 085 D13, D17; spec 091 / 092 (code pages); spec 079 (the writer); spec 080
  D3 (`#stage`).
- Issues #354, #363, #515 (Types), #168, #514; PR #542.
- [MS-TDS] 2.2.5.4.3, 2.2.5.5.2 (UDT), 2.2.5.5.4 (SSVARIANT), 2.2.5.5.6 (JSON), 2.2.5.5.7 (vector),
  2.2.5.6, 2.2.6.4, 2.2.7.11; [MS-SSCLRT] 2.1.1 – 2.1.7, 2.2.2, 3.1; [MS-BCP] 2.1.5.
- Microsoft Learn: the vector data type, `STAsBinary`, `AsBinaryZM`, the json data type.
- MIT drivers for cross-checks only: dotnet/SqlClient `SqlVector.cs`, microsoft/mssql-jdbc PRs #2868,
  #2853.
