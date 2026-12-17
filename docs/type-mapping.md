# SQL Server ↔ DuckDB Type Mapping

Type mapping is bidirectional: SQL Server → DuckDB for SELECT operations (via `TypeConverter`) and DuckDB → SQL Server for INSERT operations (via `MSSQLValueSerializer`).

## Complete Type Mapping Table

### Integer Types

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| TINYINT | 0x30 | 1 byte unsigned | UTINYINT | SQL Server TINYINT is unsigned (0-255) |
| SMALLINT | 0x34 | 2 bytes LE signed | SMALLINT | |
| INT | 0x38 | 4 bytes LE signed | INTEGER | |
| BIGINT | 0x7F | 8 bytes LE signed | BIGINT | |
| INTN | 0x26 | 1-byte len + value | Variable | Maps by max_length: 1→UTINYINT, 2→SMALLINT, 4→INTEGER, 8→BIGINT |

### Boolean Type

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| BIT | 0x32 | 1 byte | BOOLEAN | 0=false, non-zero=true |
| BITN | 0x68 | 1-byte len + value | BOOLEAN | Nullable variant |

### Floating-Point Types

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| REAL | 0x3B | 4 bytes IEEE 754 | FLOAT | 32-bit float |
| FLOAT | 0x3E | 8 bytes IEEE 754 | DOUBLE | 64-bit double |
| FLOATN | 0x6D | 1-byte len + value | FLOAT or DOUBLE | 4 bytes → FLOAT, 8 bytes → DOUBLE |

### Decimal and Money Types

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| DECIMAL | 0x6A | sign + LE magnitude | DECIMAL(p,s) | Precision/scale from metadata |
| NUMERIC | 0x6C | sign + LE magnitude | DECIMAL(p,s) | Same encoding as DECIMAL |
| MONEY | 0x3C | 8 bytes LE | DECIMAL(19,4) | Value × 10000 |
| SMALLMONEY | 0x7A | 4 bytes LE | DECIMAL(10,4) | Value × 10000 |
| MONEYN | 0x6E | 1-byte len + value | DECIMAL | 4 bytes → (10,4), 8 bytes → (19,4) |

**DECIMAL wire format**: `[sign_byte][magnitude_bytes]`
- sign_byte: 0 = negative, 1 = positive
- magnitude: little-endian unsigned integer (unscaled value)

**DuckDB storage optimization** based on precision:
- p ≤ 4: stored as `int16_t`
- p ≤ 9: stored as `int32_t`
- p ≤ 18: stored as `int64_t`
- p > 18: stored as `hugeint_t`

### String Types

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| CHAR | 0xAF | Fixed bytes | VARCHAR | Single-byte encoding, trailing spaces trimmed |
| VARCHAR | 0xA7 | 2-byte len LE + bytes | VARCHAR | Single-byte encoding |
| NCHAR | 0xEF | Fixed UTF-16LE | VARCHAR | UTF-16LE → UTF-8, trailing spaces trimmed |
| NVARCHAR | 0xE7 | 2-byte len LE + UTF-16LE | VARCHAR | UTF-16LE → UTF-8 |
| VARCHAR(MAX) | 0xA7 | PLP encoding | VARCHAR | max_length = 0xFFFF |
| NVARCHAR(MAX) | 0xE7 | PLP encoding | VARCHAR | max_length = 0xFFFF |

All string data in TDS uses UTF-16LE encoding. The extension decodes to UTF-8 for DuckDB storage.

### Date/Time Types

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| DATE | 0x28 | 3 bytes LE unsigned | DATE | Days since 0001-01-01 |
| TIME | 0x29 | 3-5 bytes LE | TIME | 100ns ticks since midnight |
| DATETIME | 0x3D | 4+4 bytes | TIMESTAMP | Days since 1900-01-01 + 1/300s ticks |
| DATETIME2 | 0x2A | time + 3-byte date | TIMESTAMP | 100ns time + days since 0001 |
| SMALLDATETIME | 0x3A | 2+2 bytes | TIMESTAMP | Days since 1900-01-01 + minutes |
| DATETIMEN | 0x6F | 1-byte len + value | TIMESTAMP | 4 bytes = SMALLDATETIME, 8 = DATETIME |
| DATETIMEOFFSET | 0x2B | time + date + offset | TIMESTAMP_TZ | Stored as UTC after subtracting offset |

**TIME byte length by scale**:
- Scale 0-2: 3 bytes
- Scale 3-4: 4 bytes
- Scale 5-7: 5 bytes

**Epoch conversions**:
- DATE/DATETIME2: 0001-01-01 epoch (719,162 days to 1970-01-01)
- DATETIME/SMALLDATETIME: 1900-01-01 epoch (25,567 days to 1970-01-01)
- DATETIME tick: 1/300 second → multiply by 10000/3 for microseconds

### Binary Types

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| BINARY | 0xAD | Fixed bytes | BLOB | |
| VARBINARY | 0xA5 | 2-byte len LE + bytes | BLOB | |
| VARBINARY(MAX) | 0xA5 | PLP encoding | BLOB | max_length = 0xFFFF |

### UUID Type

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| UNIQUEIDENTIFIER | 0x24 | 16 bytes mixed-endian | UUID | Byte reordering required |

**SQL Server GUID wire format (mixed-endian)**:

```
Bytes 0-3:  Data1 (little-endian uint32)
Bytes 4-5:  Data2 (little-endian uint16)
Bytes 6-7:  Data3 (little-endian uint16)
Bytes 8-15: Data4 (big-endian, as-is)
```

`GuidEncoding::ReorderGuidBytes()` converts to standard big-endian format before creating the DuckDB `hugeint_t` UUID representation.

### XML and JSON Types

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| XML | 0xF1 | PLP encoding (UTF-16LE) | VARCHAR | UTF-16LE → UTF-8, up to 2 GB |
| JSON (2025) | 0xA7 | `varchar(max)` PLP, UTF-8 BIN2 collation | JSON | read verbatim; JSONSUPPORT (0x0D) is not requested, so the server sends it as `varchar(max)` (spec 093 D7) |

XML uses PLP (Partially Length-Prefixed) wire encoding with UTF-16LE data, identical to NVARCHAR(MAX). The column metadata includes a SCHEMA_PRESENT flag byte (and optional XML schema info if schema-bound).

**Read path**: XML columns are decoded via the same `ReadPLPType()` + `Utf16LEDecode()` code path as NVARCHAR(MAX).

**Write path (BCP/COPY TO)**: SQL Server rejects the native XML type (0xF1) in INSERT BULK / BCP COLMETADATA. The extension remaps XML columns to NVARCHAR(MAX) in the BCP wire format — SQL Server auto-converts NVARCHAR data to XML on the target column. No practical length limitation: NVARCHAR(MAX) supports up to 2 GB, same as XML.

**DML (INSERT/UPDATE via SQL literals)**: Small XML values (up to 4096 bytes serialized) are allowed. Larger values are rejected with an error recommending COPY TO with BCP protocol, since SQL literal serialization has size limits while XML documents can be up to 2 GB.

### SQL_VARIANT Type

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| SQL_VARIANT | 0x62 | 4-byte len + base type, property bytes, value | VARIANT | Each value keeps its base type (spec 093 T1) |

Read the same way by an attached catalog and by a raw `mssql_scan` / `mssql_scan_params`, with no
conversion on the server: the envelope's base type picks the family codec that decodes the value. See
the types page for each base type's DuckDB type.

Written from a `VARIANT` (spec 093 T2): each value's base type is the narrowest SQL Server type that
holds every value of its VARIANT tag (spec 093 D3's write table, `codec/variant/variant_write`). On the
statement path the value is `CAST(CAST(<literal> AS <base type>) AS sql_variant)` -- the outer cast
keeps a multi-row `VALUES` list from folding its rows to one type by data type precedence; on the bulk
wire (INSERT BULK, COPY, CTAS, a staged UPDATE / DELETE's `#stage`, a staged MERGE's `#src`) the
column is declared `0x62` with a LONGLEN maximum of 8009 and each value is its envelope (measured to
be taken: `specs/093-type-kernels/measured/S2.md`), a string base value under the database's default
collation on every path (the literal by T-SQL's rule; the envelope from the catalog's database
collation, or the COPY probe's for an existing table). A database collation this build's table lacks
is written on the bulk path as `Latin1_General_100_BIN2_UTF8`, so such a value compares and sorts by
BIN2_UTF8 rather than the database's collation. A subnormal `DOUBLE` (a `float` base value) written by the
statement path is stored as 0 -- the server's parse of the literal flushes it, as it does for a plain
`float` column's literal --, while the bulk paths keep its bits; native RPC parameters (#515) are what
would remove the difference. A plain `float` column's statement path also stores -0.0 as +0 (its
literal `-0.0` is a decimal literal to T-SQL; the float codec's behaviour before T2); a `VARIANT`'s
literal is a float literal and keeps the sign. A CTAS creates the column as `sql_variant`.

### Spatial Types (GEOMETRY, GEOGRAPHY)

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| GEOMETRY | 0xF0 (UDT `sys.geometry`) | PLP, the stored MS-SSCLRT bytes | GEOMETRY | decoded on the client into ISO WKB, Z and M kept (spec 093 T5) |
| GEOGRAPHY | 0xF0 (UDT `sys.geography`) | PLP, the stored MS-SSCLRT bytes, latitude first | GEOMETRY('OGC:CRS84') | the same, longitude first; the label is the column's whatever SRID a value carries |

Both are read bare, as an attached catalog and a raw `mssql_scan` / `mssql_scan_params` alike: the
server sends the bytes it stores (`CAST(g AS varbinary(max))`), and a DuckDB-free kernel
(`src/codec/clr/ssclrt_wkb.cpp`) writes the little-endian ISO WKB DuckDB's `GEOMETRY` holds. Until spec
093 T5 the catalog read them through `.STAsBinary()`, which cost server CPU and dropped Z and M; a raw
scan refused them.

- **Z / M**: ISO type codes (the type + 1000 for Z, 2000 for M, 3000 for ZM). A missing Z or M of one
  point (`LINESTRING(0 0 1, 1 1 NULL)`) is NaN.
- **geography**: stored latitude first, written longitude first. The column is
  `GEOMETRY('OGC:CRS84')` -- WGS 84, built into DuckDB, written by Parquet with no conversion. A value in
  another SRID (4269, 104001, ...) keeps the column's label; the SRID is read, not checked.
- **geometry**: a `GEOMETRY` with no CRS (a column declares no SRID).
- **POINT EMPTY** is DuckDB's POINT EMPTY, a point of NaN coordinates, wherever it is stored: the value,
  a member of a `MULTIPOINT` (`MULTIPOINT (1 2, EMPTY)`) or of a collection. The server's own
  `STAsBinary()` / `AsBinaryZM()` write MULTIPOINT EMPTY for the value and leave a MULTIPOINT's member
  out; every other value is `AsBinaryZM()` byte for byte (G1: 64 values, SQL Server 2019, 2022, 2025).
- **Curves and FullGlobe** (`CIRCULARSTRING`, `COMPOUNDCURVE`, `CURVEPOLYGON`, `FULLGLOBE`) are no
  `GEOMETRY` DuckDB holds: such a value reads as **NULL**, and the scan logs one `WARNING` per column
  into `duckdb_logs` as it meets one:

  ```
  mssql: column "g" (geometry) holds values a GEOMETRY cannot hold (a CircularString, CompoundCurve,
  CurvePolygon or FullGlobe, or collections nested deeper than 15), read as NULL; attach with
  geometry_as 'wkb' (ISO WKB, the curves included) or 'native' (the stored bytes), and drop any
  column_types override to GEOMETRY (it still decodes into one), to read them
  ```

  Collections nested deeper than 15, which DuckDB's `GEOMETRY` does not read, are NULL the same way.

- **A value whose bytes are not MS-SSCLRT** (truncated, a figure, shape or segment out of place) is
  NULL too, under `'geometry'` and `'wkb'` alike, never an error: one value does not fail the scan of
  its table. Its own `WARNING`, once per column, names the first value's fault (not how many: a
  streaming scan says it as soon as it meets one):

  ```
  mssql: column "g" (geometry) holds values whose stored bytes cannot be read as geometry (the first:
  ...), read as NULL; attach with geometry_as 'native', and drop any column_types override to
  GEOMETRY (it still decodes into one), to read the stored bytes
  ```

  A compound curve's segments are checked before it is answered a curve, so corrupt segments are this
  case under `'geometry'` as well.

  The query is not failed. `IS NULL` / `IS NOT NULL` and `count(g)` go to the server, which answers by the
  real values: `WHERE g IS NULL` matches true NULLs only, so a `DELETE … WHERE g IS NULL` leaves the curves
  alone, and `count(g)` counts them where DuckDB read NULL (owner, 2026-11-20). Under `'geometry'` DuckDB holds a curve as NULL, so anything DuckDB computes over the column sees NULL: an
  `UPDATE … SET g = <an expression over g>`, a condition such as `coalesce(g, …)`, or an `INSERT … SELECT`
  between two catalogs can write NULL over a curve on the server, or pick its row. A copy into a column of the
  same declaration that goes to the server whole stays exact. Read the column with `'wkb'` to keep the curves.
- **`geometry_as`** (an ATTACH option of `TYPE mssql`, read once per catalog; raw scans follow it):
  - `'geometry'` (the default): the types above;
  - `'wkb'`: `BLOB`, the ISO WKB, the curves in their ISO forms (8 CircularString, 9 CompoundCurve, 10
    CurvePolygon) and FullGlobe as type 126, as `AsBinaryZM()` writes them;
  - `'native'`: `BLOB`, the stored MS-SSCLRT bytes. Written back as they are, on every path (see the
    write below): bytes read from the server carry its own flags; a BLOB made elsewhere is the writer's to
    vouch for.
- ORDER BY and keys on a spatial column are never pushed to the server; `IS NULL` / `IS NOT NULL` and
  `count(g)` are, in every `geometry_as`. Under `geometry_as 'geometry'` (spec 094, `mssql_spatial_pushdown`):
  - a filter on a spatial predicate with a constant goes with the scan as a bounding-box test DuckDB checks
    again (P2a), and a join's box with the probe scan (P3);
  - in a statement sent whole, the predicates are the server's methods (P2b; not `ST_Crosses`, not between two
    tables), and of the functions (P4, X5) `ST_IsEmpty` maps, `ST_X` / `ST_Y` as values (NULL on a non-point,
    where DuckDB raises; not in a condition, an UPDATE's SET or an INSERT … SELECT), `ST_GeometryType` only compared with its type names;
    `ST_NumPoints`, `ST_Area` (the server refuses an invalid shape DuckDB answers for), `ST_Length` (a polygon's
    perimeter there, 0 here) and `ST_SRID` (DuckDB reads none) do not. A curve / FullGlobe is NULL, as DuckDB
    reads it; a curve inside a collection is not caught (recorded).

#### Writing geometry / geography (spec 093 T6)

A `GEOMETRY` (or a `BLOB` of WKB under `geometry_as 'wkb'`) is written as the bytes SQL Server stores,
MS-SSCLRT, built on the client by a vectorized kernel (`src/codec/clr/ssclrt_write.cpp`), as GDAL's
MSSQLSpatial driver builds them. The server converts nothing:

| path | how the value travels |
|---|---|
| COPY, CTAS, an INSERT past `mssql_insert_bcp_threshold` | INSERT BULK straight into the target, the column declared `varbinary(max)` in the bulk metadata under the statement's declared `geometry` / `geography` (the server refuses the UDT itself there); parallel writers, TABLOCK and minimal logging as for any type |
| a staged UPDATE / DELETE, a staged MERGE | the same bytes into `#stage` / `#src`, on the same wire |
| INSERT … VALUES below the threshold, the UPDATE VALUES join | `CAST(0x<bytes> AS geometry)` (`geography`), until row DML moves to RPC parameters (#515) |
| a DML pushed to the server whole | a constant as a `geometry` / `geography` RPC parameter; a column copied on the server |

- **SRID**: SQL Server keeps one per value, DuckDB a CRS per column type. A `geography` target is 4326
  (DuckDB's binder refuses another CRS for `GEOMETRY('OGC:CRS84')`). A `geometry` target takes the source's
  CRS where the plan shows it: `EPSG:n` is n, `OGC:CRS84` 4326, `OGC:CRS83` 4269, `OGC:CRS27` 4267, else
  the EPSG code DuckDB identifies; no CRS is 0. A CRS that names no EPSG code is refused by name before
  anything is sent:

  ```
  MSSQL: column "g": the CRS ... names no SRID SQL Server stores; cast the value to GEOMETRY('EPSG:<srid>')
  ```

- **The valid flag (V)**: the server takes it as given on client bytes and never recomputes it. A value
  marked valid that is not answers wrongly (a bowtie has area 0); one marked invalid fails every method
  until `MakeValid()`. The kernel sets it by simple checks, as GDAL does without GEOS:
  - a point or a multipoint: valid (a non-finite X / Y other than POINT EMPTY's NaN is refused by name);
  - a line: invalid only when it has fewer than two points differing in X / Y (the server agrees on every
    such line; its own rule runs on a snapped grid and is not reproduced);
  - a polygon: a ring not closed in X / Y, or of fewer than four points, is **refused by name**; a ring with
    fewer than three distinct points, or all collinear, makes it invalid; anything else is marked valid.
    **A self-intersecting polygon (a bowtie, a hole outside its shell) is stored as valid and answers
    wrongly on the server.** Run `ST_MakeValid` in DuckDB before the write, or set `spatial_validate`.
- **`spatial_validate`** (the setting `mssql_spatial_validate`, default false; the ATTACH option
  `spatial_validate` over it; COPY's `SPATIAL_VALIDATE` over both): the valid flag is also the `spatial`
  extension's `ST_IsValid` (GEOS), once per chunk's column, on every path. Set while `spatial` is not
  loaded, a write of a spatial column is refused before anything is sent:

  ```
  MSSQL: spatial_validate checks each geometry / geography value written with the spatial extension's
  ST_IsValid, which is not loaded: INSTALL spatial; LOAD spatial -- or SET mssql_spatial_validate = false
  (the ATTACH / COPY option spatial_validate likewise)
  ```

  A `BLOB` source (`geometry_as 'wkb'` / `'native'`) is not checked: `ST_IsValid` takes a `GEOMETRY`.
- **`geography`**: every polygon is written as the smaller part of the sphere -- an exterior ring turned
  counterclockwise, a hole clockwise, in longitude / latitude, as GDAL's `isClockwise` decides it (the turn
  at the ring's lowest-rightmost vertex; its signed area where that turn is straight or the vertex repeats;
  both exact) -- so a polygon larger than a hemisphere cannot be written, and the larger-than-a-hemisphere
  flag is never set. A ring with no area keeps its direction. A ring across the antimeridian (an edge more
  than 180 degrees of longitude long) is decided with each edge taken the short way round, as the server
  draws it: `POLYGON ((179 0, -179 0, -179 1, 179 1, 179 0))` is the 24,619 km2 strip it reads as, not the
  rest of the globe (#706). A ring round a pole once, or on a pole (a vertex on it, whose longitude means
  nothing there, or an edge of exactly 180 degrees, which runs over the pole its latitudes lean to), is decided
  on the sphere: the side of smaller area, from the great-circle edges as the server draws them --
  `POLYGON ((0 80, 90 85, 180 80, -90 85, 0 80))` is the 1,251,381 km2 cap whichever way it runs, and
  `POLYGON ((0 90, 0 -80, 120 -80, -120 -80, 0 90))` the third of the globe on its right. Such a ring is valid
  though its points line up in longitude / latitude (`STIsValid` answers 1 for
  `POLYGON ((0 80, 120 80, -120 80, 0 80))`); a ring round a pole more than once crosses itself and is not, nor is
  a spike through a pole. A ring of about a hemisphere's area (one round the equator) may be written either way
  round, and one of exactly a hemisphere's keeps the direction it was given; it is valid either way. A longitude
  past a turn is taken the short way, as the server draws it (0 to 600 is the edge 0 to -120). The
  larger-than-a-hemisphere flag is still never set: the server reads such a ring's bytes as it reads its own,
  which carry the flag (`STEquals` 1).
- **A limit, by decision:** a `geography` ring that neither crosses the antimeridian nor touches a pole is decided
  in longitude / latitude, as GDAL decides it. Where a great-circle edge bulges toward the pole past the ring's
  other vertices, that is the larger side, written silently. This is not a rare shape: at high latitudes a 60
  degree edge is enough. `POLYGON ((0 60, 90 60, 45 65, 0 60))` is written as 99.86 % of the sphere, either way
  round (the edge from `0 60` to `90 60` passes latitude 67.8 at its middle, north of `45 65`), and
  `POLYGON ((0 0, 170 10, 85 30, 0 0))` as 490,881,194 km2. Deciding every ring on the sphere would cost about ten
  times the orientation step. For such a polygon, build the value on the server, where the ring's direction is
  taken as given (the left-hand rule): `geography::STGeomFromText(…)` through `mssql_exec`, with the text from
  the spatial extension's `ST_AsText`.
  An edge between antipodal points and a latitude beyond ±90 are refused by name (the server refuses them).
- **POINT EMPTY** is written as the server stores it (a point shape with no figure), the value or a member.
- **A value with no point carries no Z / M flag**, as the server stores the same WKB (`STGeomFromWKB` of a
  `MULTILINESTRING ZM EMPTY` keeps none): `HasZ` / `HasM` answer 0, and the value reads back untagged
  (`MULTILINESTRING EMPTY`), as one the server wrote does (#707).
- **CTAS and COPY create `geometry`** from a `GEOMETRY` source of any CRS (a `geography` table is created
  first by the user).
- Bytes equal the server's own (`STGeomFromWKB`) for every value of the G1 corpus a `GEOMETRY` holds, but
  three: a `geography` polygon larger than a hemisphere, an invalid `geography` line, and a valid `geography`
  whose envelope the server finds larger than a hemisphere (a wide line, or a wide polygon that is still the
  smaller part: `LINESTRING (10 10, 10 45, 170 10)`), all of which the server writes in version 2 -- the last
  with its larger-than-a-hemisphere flag (0x20). The kernel writes version 1 without the flag, which the
  server takes: the value equals the server's (`STEquals`, `STArea`, `STLength`, `STDistance`, the
  relations, the set operations), but `EnvelopeCenter()` answers differently (the server's envelope
  rule is not reproduced; #707).

### HIERARCHYID and user CLR types

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| HIERARCHYID | 0xF0 (UDT `sys.hierarchyid`) | PLP, the MS-SSCLRT 2.2.2 bit string (at most 892 bytes) | VARCHAR | Decoded on the client into its `ToString()` text, `/1/2.5/-3/` (spec 093 T4) |
| user CLR type | 0xF0 (UDT `schema.name`) | PLP, the type's own serialized bytes | BLOB (raw scan) / VARCHAR (catalog) | A raw scan reads the bytes, as `CAST(x AS varbinary(max))` gives them; the catalog reads `CAST(x AS NVARCHAR(MAX))`, the type's `ToString()` |

A `hierarchyid` is read bare by the catalog and a raw `mssql_scan` / `mssql_scan_params` alike, with
no conversion on the server. Its text does not compare or sort like the tree (`/10/` comes after `/2/`
in the tree, before it as text), so a filter or an ORDER BY on the column runs in DuckDB, over the text,
and the column is never a row key; `IS NULL` is pushed. A value is written as a string literal the
server parses (`INSERT … VALUES ('/1/2/')`). A user CLR type's bytes mean nothing without its
assembly, so a raw scan gives them as they are; the describe names it by `user_type_schema` /
`user_type_name` (its `system_type_name` is NULL).

### VECTOR Type (SQL Server 2025)

| SQL Server Type | TDS Type ID | Wire Format | DuckDB Type | Notes |
|---|---|---|---|---|
| vector(n), vector(n, float16) | 0xF5 VECTORTYPE (with VECTORSUPPORT) | u16 length (0xFFFF NULL): an 8-byte header (`A9 01`, n as u16, the element type, 3 zero bytes) and the little-endian elements | FLOAT[n] | spec 093 T3 (D4); float16 widened exactly |
| the same, as text | 0xA7 varchar(max) PLP under UserType 255 | `[e1,...]`, each element `%.7e` | FLOAT[n] through the catalog; VARCHAR by a raw scan | a float16 column under VECTORSUPPORT version 1, any vector without the feature |

**Negotiation.** LOGIN7 asks for VECTORSUPPORT (feature 0x0E) version 2 while `mssql_vector_support` is
true (read at ATTACH); SQL Server 2025 grants version 1 (measured V1), so a float32 column streams its
bytes and a float16 column its text. A session without the feature receives every vector as text. The
catalog names the column `vector` from `sys.columns.user_type_id` 255, its element type from `scale`, n
from `(max_length - 8) / element size`.

**Read path.** `codec/sql_vector`: the header checked against the column (dimensions, element type,
reserved bytes), then a copy (float32) or a widening loop (float16) into the array's child; the text
parsed locale-free (DuckDB's fast_float), exact for float16, within one ulp for float32 (V2: 8 digits
do not identify every float32), which a `WARNING` says once per column of a statement on a connection
without the feature. A raw scan types VECTORTYPE as FLOAT[n] and the text as VARCHAR (no n on the wire).

**In a backup** (spec 093 T8d). A vector is stored as `varbinary`, xtype 165 and utype 255, with its element
type in `scale` and its length `8 + n × element size`. Its bytes are the VECTORTYPE value's (measured V4), so the
same code reads them into FLOAT[n]. A value that is no vector of the column's declared shape (a damaged page)
is NULL with one `WARNING` per column, where a connection's is an error. A declaration no vector has stays its
stored bytes (BLOB).

Filters on a vector run in DuckDB, it is never a key, and a pushed SELECT does not carry one in its
result (its wire form follows the session).

**Write path.** The statement path sends `N'[e1,...]'` with 9 significant digits (exact for float32),
which the server converts to the column's type, rounding to float16 itself. COPY, INSERT BULK, `#stage`
and a staged MERGE's `#src` declare `vector(n)` / `vector(n, float16)` in INSERT BULK and send each value's
bytes as `varbinary(8 + n x size)` -- taken with the feature and without it (measured V6) -- float16
rounded to nearest even on the client. A NULL element, a NaN / infinity and a float16 value that rounds past
65504 (a magnitude of 65520 or more; below that it rounds to 65504) are refused by name. A CTAS or COPY that creates the table creates `vector(n)` from FLOAT[n]
(n up to 1998); a server without the type refuses it (error 2715), and a DOUBLE[n] is refused with the
cast `::FLOAT[n]` named.

## NULL Handling

| Type Category | NULL Indicator |
|---|---|
| Fixed non-nullable (INT, BIT, etc.) | Cannot be NULL in wire format |
| Nullable variant (INTN, FLOATN, BITN) | Length byte = 0 |
| Variable-length (VARCHAR, VARBINARY) | Length = 0xFFFF |
| DECIMAL/NUMERIC | Length byte = 0 |
| PLP types (MAX, XML) | Total length = 0xFFFFFFFFFFFFFFFF |

SQL Server uses nullable variant types (INTN, FLOATN, etc.) for columns declared as nullable. Fixed types like INT/BIT are only used when the column is NOT NULL.

## Value Serialization (DuckDB → T-SQL)

`MSSQLValueSerializer` (`src/dml/insert/mssql_value_serializer.cpp`) converts DuckDB values to T-SQL literal strings for INSERT statements.

### Serialization Rules

| DuckDB Type | T-SQL Output | Example |
|---|---|---|
| BOOLEAN | `0` or `1` | `1` |
| TINYINT..BIGINT | Decimal string | `42` |
| UBIGINT | `CAST(n AS DECIMAL(20,0))` | `CAST(18446744073709551615 AS DECIMAL(20,0))` |
| FLOAT | 9-digit precision | `3.14159274` |
| DOUBLE | 17-digit precision | `3.1415926535897931` |
| DECIMAL(p,s) | Scaled decimal string | `123.45` |
| VARCHAR | `N'escaped'` | `N'O''Brien'` |
| BLOB | `0xhex` | `0x48656C6C6F` |
| UUID | `'guid-string'` | `'a1b2c3d4-...'` |
| DATE | `'YYYY-MM-DD'` | `'2024-01-15'` |
| TIME | `'HH:MM:SS.fffffff'` | `'12:30:45.1234567'` |
| TIMESTAMP | `CAST('...' AS DATETIME2(7))` | `CAST('2024-01-15T12:30:45.1234567' AS DATETIME2(7))` |
| TIMESTAMP_TZ | `CAST('...' AS DATETIMEOFFSET(7))` | `CAST('2024-01-15T12:30:45.1234567+00:00' AS DATETIMEOFFSET(7))` |
| NULL | `NULL` | `NULL` |

### String Escaping

- **Values**: Single quotes doubled (`'` → `''`), wrapped in `N'...'` for Unicode
- **Identifiers**: Bracket-quoted (`[name]`), right brackets doubled (`]` → `]]`)

### Float/Double Validation

NaN and Infinity are rejected with an error, since SQL Server does not support these IEEE 754 special values.

## Encoding Implementation Files

| File | Purpose |
|---|---|
| `src/tds/encoding/type_converter.cpp` | Main type dispatch (GetDuckDBType, ConvertValue) |
| `src/tds/encoding/datetime_encoding.cpp` | Date/time wire format parsing |
| `src/tds/encoding/decimal_encoding.cpp` | DECIMAL/MONEY wire format parsing |
| `src/tds/encoding/guid_encoding.cpp` | GUID mixed-endian handling |
| `src/tds/encoding/utf16.cpp` | UTF-16LE ↔ UTF-8 conversion |
| `src/dml/insert/mssql_value_serializer.cpp` | DuckDB Value → T-SQL literal |
