---
title: Type Mapping
sidebar_position: 3
---

# Type Mapping

### Numeric Types

| SQL Server Type   | DuckDB Type    | Notes                        |
| ----------------- | -------------- | ---------------------------- |
| `TINYINT`         | `UTINYINT`     | Unsigned 0-255               |
| `SMALLINT`        | `SMALLINT`     | -32768 to 32767              |
| `INT`             | `INTEGER`      | Standard 32-bit integer      |
| `BIGINT`          | `BIGINT`       | 64-bit integer               |
| `BIT`             | `BOOLEAN`      | 0 or 1                       |
| `REAL`            | `FLOAT`        | 32-bit floating point        |
| `FLOAT`           | `DOUBLE`       | 64-bit floating point        |
| `DECIMAL(p,s)`    | `DECIMAL(p,s)` | Preserves precision/scale    |
| `NUMERIC(p,s)`    | `DECIMAL(p,s)` | Preserves precision/scale    |
| `MONEY`           | `DECIMAL(19,4)`| Fixed precision              |
| `SMALLMONEY`      | `DECIMAL(10,4)`| Fixed precision              |

### String Types

| SQL Server Type   | DuckDB Type    | Notes                        |
| ----------------- | -------------- | ---------------------------- |
| `CHAR(n)`         | `VARCHAR`      | Fixed-length, trailing spaces trimmed |
| `VARCHAR(n)`      | `VARCHAR`      | Variable-length              |
| `NCHAR(n)`        | `VARCHAR`      | UTF-16LE decoded             |
| `NVARCHAR(n)`     | `VARCHAR`      | UTF-16LE decoded             |

**Non-Unicode `CHAR` / `VARCHAR` carry a code page, and arrive as UTF-8.**
`CHAR`, `VARCHAR` and `TEXT` hold bytes in the *column's* code page --
`Latin1_General_CI_AS` is CP1252, `Cyrillic_General_CI_AS` is CP1251 -- while
DuckDB `VARCHAR` is UTF-8 by contract. On a single-byte page the column is read as
itself, one byte a character, and the client converts it. A catalog read of a
double-byte page, and of any `TEXT`, is cast to `NVARCHAR` on the server, so the
query's T-SQL (`EXPLAIN`) shows the cast there. A raw `mssql_scan()` has no cast to
keep, and the client converts every page. The client reads a byte exactly as the
server's `CAST` would: its tables come from a SQL Server.

`client_transcode false` on the ATTACH (or `mssql_client_transcode = false`) makes the
server convert every catalog column instead, and a raw `mssql_scan()` then returns the
bytes as they are: see
[Troubleshooting](../reference/troubleshooting.md#when-code-page-bytes-reach-you-unconverted).
Columns with a UTF-8 collation (`..._UTF8`, SQL Server 2019+) are UTF-8 already.

**`CHAR(n)` arrives without its padding, whatever the collation.** SQL Server
stores `CHAR(n)` / `NCHAR(n)` padded with spaces and compares strings ignoring
trailing spaces, so `'AB'` in a `char(4)` equals `'AB'` in a `char(6)`. DuckDB
compares bytes; the catalog scan therefore reads a fixed-length string without
the padding, so a join, `GROUP BY` or `DISTINCT` computed in DuckDB agrees with
the server. A `CHAR(n)` on a single-byte page arrives as itself and is trimmed on
read, as a UTF-8 one is with UTF8SUPPORT. One on a double-byte page is read as
`CAST(col AS NCHAR(n))` (past 4000, `RTRIM(CAST(col AS NVARCHAR(MAX)))`), and so is a
UTF-8 one on a connection the server did not grant UTF8SUPPORT
(`mssql_utf8_support = false`, or a server that does not acknowledge it). Until #405 the first two kept their padding (`'AB  '`),
and a `char(4)` joined with a `char(6)` found no rows. A raw `mssql_scan()` reads
whatever its own T-SQL returns.

**Prefer a UTF-8 collation (`*_UTF8`) for character columns read through the
extension.** The data then needs no conversion on the way, and with UTF8SUPPORT
it travels as UTF-8 bytes. What stays different whatever the collation: on the
table-scan path DuckDB compares strings byte for byte (case, and trailing
spaces in a `varchar`), while SQL Server compares them under the column's
collation; a statement the remote-pushdown rewriter sends whole is compared by
the server.

### Binary Types

| SQL Server Type   | DuckDB Type    | Notes                        |
| ----------------- | -------------- | ---------------------------- |
| `BINARY(n)`       | `BLOB`         | Fixed-length binary          |
| `VARBINARY(n)`    | `BLOB`         | Variable-length binary       |
| `ROWVERSION`      | `BLOB`         | 8 bytes; `TIMESTAMP` is its other name and has nothing to do with time |

**`ROWVERSION` / `TIMESTAMP` notes** (issue #296): the column is an 8-byte
counter, and `sys.types` calls it `timestamp`, which is why it is easy to
mistake for a date. It arrives as `binary(8)` on the wire and is read with no
conversion. Do not write it: SQL Server refuses an explicit value with error
273, so leave the column out of the `INSERT` column list and let the server
maintain it.

**It is not a time, so it is not mapped to `TIMESTAMP`.** The counter is
database-wide and advances once per write to *any* table, which is what
`@@DBTS` returns. Three rows, the second written two seconds after the first,
the third ten milliseconds after the second with three writes to another table
in between:

| row | counter | actually written at |
| --- | ------- | ------------------- |
| 1   | 8328    | 10:11:45.351        |
| 2   | 8329    | 10:11:47.351        |
| 3   | 8333    | 10:11:47.361        |

Two seconds of waiting moved it by one; ten milliseconds moved it by four.
Reported as a DuckDB `TIMESTAMP` those values would read
`1970-01-01 00:00:00.008328` and `1970-01-01 00:00:00.008333`: not a rounded
time but an invented one. Microsoft deprecates the `timestamp` spelling for
the same reason and asks for `rowversion`; both are accepted here.

`BLOB` rather than `BIGINT`, which the issue also suggested, for two reasons.
The counter is **unsigned**, so past 2^63 a `BIGINT` would report negative
values for perfectly ordinary rows. And the bytes are **big-endian**, so a
`BLOB` compares bytewise in exactly the order the counter advances: the
change-tracking query these columns exist for, `WHERE rv > <last seen>`,
orders and filters correctly with no conversion on either side, and the
comparison pushes down to the server as a `varbinary` parameter.

### Date/Time Types

| SQL Server Type     | DuckDB Type     | Notes                        |
| ------------------- | --------------- | ---------------------------- |
| `DATE`              | `DATE`          | Date only                    |
| `TIME`              | `TIME`          | Up to 100ns precision        |
| `DATETIME`          | `TIMESTAMP`     | 3.33ms precision             |
| `SMALLDATETIME`     | `TIMESTAMP`     | 1 minute precision           |
| `DATETIME2(0)`      | `TIMESTAMP_S`   | Scale-precise mapping (spec 045) |
| `DATETIME2(1-3)`    | `TIMESTAMP_MS`  | |
| `DATETIME2(4-6)`    | `TIMESTAMP`     | Microseconds |
| `DATETIME2(7)`      | `TIMESTAMP_NS`  | Every 100 ns tick, 1677–2262; or `TIMESTAMP` with `datetime2_7_as` (below) |
| `DATETIMEOFFSET`    | `TIMESTAMP_TZ`  | Timezone-aware               |

**`datetime2(7)`** (the default scale) counts 100 ns ticks over 0001–9999. DuckDB's
`TIMESTAMP_NS` keeps every tick but holds only 1677–2262, so a value outside it -- a temporal
table's `9999-12-31 23:59:59.9999999` `ValidTo`, a `0001-01-01` -- is read as NULL, and each scan
that meets one logs a `WARNING` into `duckdb_logs`, once per column. A filter SQL Server runs
answers the same way: such a value is NULL there too (`WHERE d IS NULL` finds it, `WHERE d > …` does not),
and a filter on the column alone still uses an index on it. A statement that needs such a
value as a row's key -- a row-by-row UPDATE or DELETE on a table keyed by the column, or on a table
with no key and such a column -- is refused by name, since the row cannot be found again by a NULL;
one pushed to the server whole is not affected. To read the whole range, set
`mssql_datetime2_7_as = 'timestamp'` before ATTACH, or give the connection `datetime2_7_as 'timestamp'` (an
ATTACH option, a secret parameter, `Datetime2_7_As=timestamp` in a connection string or
`datetime2_7_as=timestamp` in a URI):
the catalog then reads such a column as `TIMESTAMP`, the 100 ns digit truncated, as it reads
`time(7)` and `datetimeoffset(7)`. Read at ATTACH, for the catalog's life. A backup is read the same way
(`datetime2_7_as` on `ATTACH … (TYPE mssql_backup)` or `datetime2_7_as :=` on a call; see
[Backups](../backups/index.md)). What changes with it:

- A filter on the column decides as DuckDB does over the values it reads (`= c` matches every
  stored value from `c` to the next microsecond); against another column it runs in DuckDB.
- The column no longer identifies a row: a table whose primary key holds it uses another unique
  index; a table with no usable key and such a column -- a heap with a `datetime2(7)` column, say --
  can no longer be keyed by all its columns. Their row-by-row UPDATE / DELETE, and a MERGE whose `ON`
  compares the column, are refused by name; a statement pushed to the server whole is not affected.
- A value written through the column's type drops its seventh digit too: a table created from it
  (CTAS, COPY) gets `datetime2(6)`, and an UPDATE or INSERT that DuckDB evaluates writes microseconds.

A raw `mssql_scan` reads any `datetime2` as `TIMESTAMP`, whatever the setting.

### Special Types

| SQL Server Type     | DuckDB Type    | Notes                        |
| ------------------- | -------------- | ---------------------------- |
| `UNIQUEIDENTIFIER`  | `UUID`         | 128-bit GUID                 |
| `XML`               | `VARCHAR`      | PLP encoding, UTF-16LE decoded to UTF-8, up to 2 GB |
| `JSON`              | `JSON`         | SQL Server 2025 and later; arrives as UTF-8 `varchar(max)`, read verbatim, and writable by INSERT and COPY as a string. A raw `mssql_scan` reads it as `VARCHAR` (the server describes it so). Compared only in DuckDB: the server compares a `json` value by nothing but `IS NULL` |

**XML type notes:**
- **SELECT**: XML columns are read via the same PLP + UTF-16LE code path as NVARCHAR(MAX)
- **COPY TO (BCP)**: Supported — XML is remapped to NVARCHAR(MAX) on the wire (SQL Server auto-converts)
- **CTAS**: Supported via BCP protocol
- **INSERT/UPDATE via SQL literals**: Supported for small values (up to 4096 bytes). Larger XML values error with a recommendation to use COPY TO with BCP protocol

### Vector Type (SQL Server 2025)

| SQL Server Type          | DuckDB Type | Notes |
| ------------------------ | ----------- | ----- |
| `vector(n)`              | `FLOAT[n]`  | n from 1 to 1998; read from its bytes |
| `vector(n, float16)`     | `FLOAT[n]`  | each element widened exactly |

The extension asks the server for its vector wire form at login (`mssql_vector_support`, default
`true`, read when the database is attached). SQL Server 2025 then sends a float32 `vector(n)` as its
bytes, which read exactly. A `vector(n, float16)` still arrives as JSON text, and so does every vector
when the setting is off or the server does not grant the feature: the text is parsed on the client,
exactly for float16 and to within one unit in the last place for float32 (the server prints 8
significant digits, which do not name every float32). A `WARNING` in `duckdb_logs` says so for every
vector column read from text on a session without the feature, a float16 column included, though its
text reads exactly; with the feature only a float16 column is text, and nothing is said.

```sql
SELECT id, embedding FROM sqlserver.dbo.docs;             -- embedding: FLOAT[1536]
SELECT * FROM mssql_scan('sqlserver', 'SELECT embedding FROM dbo.docs');
```

A raw `mssql_scan()` reads a vector the server sends as bytes as `FLOAT[n]`, and one it sends as text
as `VARCHAR`, the server's own text: the text carries no dimension count to type it by.

**Writing.** `INSERT`, `UPDATE`, `MERGE`, `COPY` and CTAS take a `FLOAT[n]` value. A small `INSERT` or
`UPDATE` sends it as text with 9 significant digits, exact for float32, and the server converts it to
the column's type. COPY, a large `INSERT`, CTAS and a staged `UPDATE` / `MERGE` send its bytes, a
float16 column's elements rounded to nearest even. A CTAS or a COPY that creates its table creates
`vector(n)` from `FLOAT[n]`; a `DOUBLE[n]` is refused with the fix named (`::FLOAT[n]`), and so are a
NULL element, a NaN or an infinity, and a float16 value that rounds past 65504 (65520 or more; a
value below that is rounded to 65504). A vector column is never a row key.

**Filters on a distance.** On SQL Server 2025, a filter that compares a distance of a float32 `vector(n)`
column with a constant (`<`, `<=`, `>`, `>=`, `BETWEEN`), such as `array_cosine_distance(embedding, q) < 0.3`,
`array_distance`, `array_negative_inner_product` or `array_inner_product`, is sent to the server as
`VECTOR_DISTANCE`, so only candidate rows travel. SQL Server computes distances in float32 too, but not bit for
bit as DuckDB does, so the threshold it gets is widened by a proven bound and DuckDB applies the filter again
to the rows that come back: the answer is DuckDB's. A row whose components are too large or too small for the
server's float32 arithmetic to match DuckDB's (for a cosine at 1536 dimensions, a largest component outside about
1e-9 to 2.7e7; for the other distances, above about 1e16), and a zero vector, are always passed to DuckDB to
decide, without the server computing their distance. `=` and `<>` on a distance, a `vector(n, float16)` column,
and a distance computed over `DOUBLE[n]` run in DuckDB. `SET mssql_vector_pushdown = false` makes DuckDB compute
every distance. So does a catalog attached with `mssql_vector_support` off, or on a server that does not grant the
feature: it reads a float32 vector as text, some elements one unit in the last place from the stored value, and the
bound covers two computations over the same values only. The same holds for the nearest neighbours below.

**Nearest neighbours and distances in the result.** A query that selects a distance of a float32 `vector(n)` column
and a constant `FLOAT[n]` (or of two such columns of the table), or orders by one, such as
`SELECT id, array_cosine_distance(embedding, q) AS d FROM db.dbo.docs ORDER BY d LIMIT 10`, is sent to SQL Server
whole (remote pushdown, on by default): the server picks the k nearest rows (`TOP (k)` by `VECTOR_DISTANCE`) and
returns their distances, so the other rows do not travel, nor the vectors but for the rows below. The rows come in the server's order with
the server's distances, which can differ from DuckDB's in the last bits; which rows are the k nearest can differ
from DuckDB's own answer only where two distances lie within float32 rounding of each other. A row whose components
are too large for the server's float32 arithmetic (and, for a cosine, a zero vector or one whose components are too
small) gets DuckDB's distance, computed from its vector, and comes after every row with a distance, in either
direction, so it is not among the k unless fewer such rows remain; NULL rows come where the query puts them. The
distance must be a result column or an `ORDER BY` key of its own: inside an expression (`1 - array_cosine_distance(…)`),
a condition, `DISTINCT`, `GROUP BY` or a window, as a result column of a subquery, and with a prepared statement's
`$1` as the vector, it is computed by DuckDB (a condition goes as the filter above); a subquery ordered by one, such
as a kNN inside `IN (…)`, is sent as a query of its own.

With remote pushdown off for the catalog (`remote_pushdown false`), `SET mssql_order_pushdown = true` makes
`ORDER BY` a distance `LIMIT k` ask the server for the k nearest rows the same way, a prepared statement's vector
included, and DuckDB then orders those k by its own distances.

### Legacy LOB Types

`TEXT`, `NTEXT` and `IMAGE` columns **are readable**: `TEXT`/`NTEXT` arrive as
`VARCHAR`, `IMAGE` as `BLOB`. Both the catalog scan and raw `mssql_scan()`
decode the legacy LOB wire forms natively (issue #197).

### Spatial Types

`geometry` columns map to DuckDB `GEOMETRY`, `geography` columns to `GEOMETRY('OGC:CRS84')` (WGS 84,
longitude first, built into DuckDB: no extension needed, and Parquet writes it as it is). Both are
read as the bytes SQL Server stores and decoded on the client into ISO WKB, through an attached
catalog and a raw `mssql_scan()` alike, so they compose with the DuckDB `spatial` extension:

- **Z and M are kept** (`POINT ZM (1 2 3 4)`); until this release the server's `.STAsBinary()` dropped
  them.
- A `geography` value keeps the column's `OGC:CRS84` label whatever SRID it carries (4269, say).
- **Writing into a `geography` column** takes a `GEOMETRY` with no CRS or with `OGC:CRS84`. One labelled
  with another CRS (`GEOMETRY('OGC:CRS83')`, say) is refused when the statement is
  bound -- `Cannot cast GEOMETRY with CRS … to GEOMETRY with different CRS 'OGC:CRS84'` -- because DuckDB
  casts to the column's type and reprojects nothing. Cast it to a plain `GEOMETRY` first
  (`g::GEOMETRY`) to write its coordinates as they are, or reproject it with the `spatial` extension.
  A `geometry` column has no CRS of its own and takes any.
- **POINT EMPTY** reads as DuckDB's `POINT EMPTY`, also as a member of a `MULTIPOINT` or a collection
  (`MULTIPOINT (1 2, EMPTY)`), where the server's `STAsBinary()` writes `MULTIPOINT EMPTY` or leaves the
  member out.
- **A curve or `FullGlobe`** (`CIRCULARSTRING`, `COMPOUNDCURVE`, `CURVEPOLYGON`, `FULLGLOBE`) is no
  `GEOMETRY` DuckDB holds: it reads as **NULL**, and the scan logs one `WARNING` per column into
  `duckdb_logs` naming the column and the way out. The query does not fail. So is a value of
  collections nested deeper than 15, which DuckDB's `GEOMETRY` does not read.
- **`geometry_as`**, an ATTACH option, says what the catalog's spatial columns are instead, for the
  whole catalog (its raw scans too):

  ```sql
  ATTACH 'Server=...' AS db (TYPE mssql, geometry_as 'wkb');
  ```

  | `geometry_as` | DuckDB type | the value |
  |---|---|---|
  | `'geometry'` (default) | `GEOMETRY` / `GEOMETRY('OGC:CRS84')` | ISO WKB; a curve or FullGlobe NULL with a WARNING |
  | `'wkb'` | `BLOB` | ISO WKB, the curves included (types 8 - 10) and FullGlobe as type 126, as `AsBinaryZM()` writes them |
  | `'native'` | `BLOB` | the stored bytes, `CAST(g AS varbinary(max))`; they load back by `CAST(… AS geometry)` |

  Under `'geometry'` and `'wkb'` a stored value whose bytes cannot be read is NULL, with a WARNING of
  its own naming the column and the first one's fault (not how many: a streaming scan says it as soon
  as it meets one); the scan goes on. `'native'` reads
  such a value's bytes as they are.

  Under `'native'` an `INSERT` or `UPDATE` of a spatial column that the extension writes row by row
  is refused by name (the write path sends WKB, which these bytes are not); write through a catalog
  attached with `'geometry'`, or with `mssql_exec()`. A statement pushed to the server whole (an
  `INSERT … SELECT` between two tables of the catalog, say) copies the values there and is not refused.

- A filter that tests a spatial column against a constant shape -- `g && c`, `ST_Intersects(g, c)`,
  `ST_Within`, `ST_Contains`, `ST_Covers`, `ST_CoveredBy`, `ST_Touches`, `ST_Overlaps`, `ST_Crosses`,
  `ST_Equals`, either argument order, and `ST_DWithin(g, c, d)` -- sends the server a test of each row's
  bounding box against the constant's (grown by `d` for `ST_DWithin`), so only the rows that can match
  travel, and DuckDB applies the predicate to them: the answer is DuckDB's. A `geography` column is tested
  in the plane, longitude / latitude, as DuckDB reads it. The server's own spatial methods and indexes are
  not used. `SET mssql_spatial_pushdown = false` reads every row. `ST_Disjoint`, `NOT ST_Intersects(…)`, a
  test between two columns and an empty constant run in DuckDB.
- A join of a DuckDB table (or file) with a catalog table on such a predicate -- `ON ST_Intersects(t.g, x.g)`,
  `ON t.g && x.g` -- sends SQL Server the bounding box of the DuckDB side's shapes, so only the catalog rows
  that can match travel; the join decides as before. With the spatial extension its join provides the box;
  without it, a join on `&&` gets it from the extension (`MSSQL_SPATIAL_JOIN_HINT` in EXPLAIN). A join that
  keeps every catalog row (LEFT JOIN from the catalog table, ANTI) is not filtered.
- In a query sent to the server whole (an aggregate, a join, a `DELETE`; remote pushdown, on by default) these
  predicates, `ST_Disjoint` and a test between two spatial columns of one table are the server's own methods (`STIntersects` and
  the others), so the answer is SQL Server's: the same as DuckDB's on shapes away from each other's boundaries,
  possibly not on a boundary -- a point exactly on a line, a point within 1e-7 of a box's edge for `&&`,
  coordinates of 1e-300, an invalid shape (which the server makes valid first), a curve inside a
  `GEOMETRYCOLLECTION` (NULL in DuckDB). A `geography` is compared in the plane, as DuckDB reads it. `ST_Crosses` stays in DuckDB. `SET mssql_spatial_pushdown = false` keeps every
  spatial predicate in DuckDB.
  - Of the spatial functions, such a query sends `ST_IsEmpty` (as a value or a condition), `ST_X` / `ST_Y` as
    values, and `ST_GeometryType(g) = 'POINT'` (`<>`, `IN`, `NOT IN` with its type names) as a condition. On a
    shape that is not a point, `ST_X` / `ST_Y` are NULL there where DuckDB raises an error. `ST_NumPoints`,
    `ST_Area` and `ST_Length` run in DuckDB. A `GEOMETRYCOLLECTION` holding a curve (NULL in DuckDB) is a
    non-empty `GEOMETRYCOLLECTION` there.
  - **A `DELETE` / `UPDATE` can touch rows the `SELECT` previewing it does not show.** `SELECT … WHERE g && box`
    alone takes the scan path and gets DuckDB's answer; `DELETE … WHERE g && box` goes to the server whole and gets
    its answer. On a boundary they can differ: `POINT (10.00000005 5)` is outside the box 0..10 for DuckDB's `&&`
    and inside for the server's. Likewise with the functions: `DELETE … WHERE NOT ST_IsEmpty(g)` deletes a row
    holding a `GEOMETRYCOLLECTION` with a curve, which the `SELECT` (NULL in DuckDB) does not return.
    `SET mssql_spatial_pushdown = false` makes the `DELETE` DuckDB's too.
  - A join on a spatial predicate -- between columns of two tables, `ON ST_Intersects(a.g, b.g)`, with an equality
    beside it or not -- runs in DuckDB: the server would test it on every pair of rows, with no index. Two
    columns of one table (or view) go to the server; through a subquery or CTE, or with a subquery's shape as
    an operand, the test runs in DuckDB.
- Any other filter, an `ORDER BY` or a key on a spatial column runs in DuckDB, never on the server. `IS NULL` /
  `IS NOT NULL` and `count(g)` go to the server, which answers by the real values: under `'geometry'` a
  curve is not NULL there, so `WHERE g IS NULL` (a `DELETE` too) leaves it alone, and `count(g)` counts it.
- Under `'geometry'` DuckDB holds a curve as NULL, so anything DuckDB computes over the column sees NULL: an
  `UPDATE … SET g = <an expression over g>`, a condition such as `coalesce(g, …)`, or an `INSERT … SELECT`
  between two catalogs can write NULL over a curve on the server, or pick its row. A copy into a column of the
  same declaration that goes to the server whole stays exact. Read the column with `'wkb'` to keep the curves.

On the write side, a GEOMETRY source column lands in a `varbinary`/`binary`/`image` target as
standard WKB.

**Writing into a `geometry` or `geography` target works, with one assumption.**
The value goes as `geometry::STGeomFromWKB(0x…, srid)`, the server-side reader
for the OGC WKB a DuckDB `GEOMETRY` carries. It has to be wrapped: a bare
binary value is read as SQL Server's own Spatial Type Binary Format, which is a
different encoding — `0xe6100000 01 0c …` against WKB's `0x01 01000000 …` for
the same point — and fails with
`24210: Geometry type with an unexpected version of 0 received`.

The assumption is the **SRID**, which WKB does not carry, so a
value that has been read from SQL Server has already lost it. A `geometry`
target is given **0**, the planar "undefined" SRID. A `geography` target
refuses 0 outright (error 24204) and is given **4326 / WGS 84**. If your data
is in another spatial reference system, set it server-side after the load
(`UPDATE t SET g = geometry::STGeomFromWKB(g.STAsBinary(), <srid>)`) or write
the WKB into a `varbinary(max)` column and convert it yourself.

An `INSERT` that names a spatial column always goes as statements, whatever
`mssql_insert_bcp_threshold` says: the bulk wire would declare the column as
nvarchar and send the WKB as text. So a spatial load of any size costs a
statement round trip per batch. For bulk volumes, land the WKB in a
`varbinary(max)` column with `COPY` and convert it in one server-side
statement.

A Z / M value writes back with its Z and M (`STGeomFromWKB` takes ISO WKB). A `POINT EMPTY` does
not yet: DuckDB holds it as a point of NaN coordinates, which the server refuses.

`INSERT … RETURNING` works against such a table, including when the RETURNING
list names the spatial column: the generated `OUTPUT` clause reads it bare,
exactly as a scan does.

**`COPY` into a table that has a spatial column drops that column**, silently
if it is nullable and with a misleading NULL error if it is not. Use `INSERT`
for spatial data until that is fixed.

### Other Server-Specific Types

A `SQL_VARIANT` column is a DuckDB `VARIANT`, through the catalog and a raw `mssql_scan()`
alike: each value keeps its own base type, read off the wire with no conversion on the
server.

| base type | inside the `VARIANT` |
|---|---|
| `bit` / `tinyint` / `smallint` / `int` / `bigint` | `BOOLEAN` / `UTINYINT` / `SMALLINT` / `INTEGER` / `BIGINT` |
| `real` / `float` | `FLOAT` / `DOUBLE` |
| `decimal(p,s)` / `numeric(p,s)` | `DECIMAL(p,s)` |
| `money` / `smallmoney` | `DECIMAL(19,4)` / `DECIMAL(10,4)` |
| `date` | `DATE` |
| `time(0-6)` / `time(7)` | `TIME` / `TIME_NS` (every 100 ns tick) |
| `datetime2(0)` / `(1-3)` / `(4-6)` / `(7)` | `TIMESTAMP_S` / `TIMESTAMP_MS` / `TIMESTAMP` / `TIMESTAMP_NS` (outside 1677-2262 `TIMESTAMP`, the 100 ns digit dropped) |
| `datetime` / `smalldatetime` | `TIMESTAMP` |
| `datetimeoffset(0-6)` / `(7)` | `TIMESTAMPTZ` / `TIMESTAMPTZ` in nanoseconds inside 1677-2262 -- the UTC instant; the offset is not kept |
| `uniqueidentifier` | `UUID` |
| `binary` / `varbinary` | `BLOB` (a `binary(n)` with its padding) |
| `char` / `varchar` | `VARCHAR`, converted from the value's own collation (any code page, UTF-8 included); `char(n)` trimmed of trailing spaces |
| `nchar` / `nvarchar` | `VARCHAR`; `nchar(n)` trimmed |

`variant_typeof(v)` names a value's type (`INT32`, `DECIMAL(9, 2)`, `TIME_NANOS`, ...), and
`v::INTEGER`, `v::VARCHAR` and the like convert it. A `varchar` under a collation this build has no
code page for -- one newer than the extension --, or under a UTF-8 collation with bytes that are not
UTF-8, is the value's bytes, a `BLOB` inside the `VARIANT`, with a `WARNING` in `duckdb_logs`
naming the column. What a `VARIANT` cannot say -- decimal
vs numeric, money vs decimal, the datetime types apart, varchar vs nvarchar, the collation, the
declared length -- is not kept.

A filter on the column runs in DuckDB, over the `VARIANT`: SQL Server compares a `sql_variant` by its
base type in an order of its own, so `WHERE v = 5` finds the `int` 5 and `WHERE v = '5'` the string
`'5'`, in DuckDB as on the server. Such a column is never a row key.

A `VARIANT` is written into a `sql_variant` column -- `INSERT`, `UPDATE`, `MERGE`, `COPY`, and a
CTAS, which creates the column as `sql_variant` -- each value under the narrowest SQL Server type that
holds every value of its DuckDB type:

| inside the `VARIANT` | written as |
|---|---|
| `BOOLEAN` | `bit` |
| `TINYINT` / `SMALLINT` / `UTINYINT` | `smallint` / `smallint` / `tinyint` |
| `INTEGER` / `USMALLINT` / `BIGINT` / `UINTEGER` | `int` / `int` / `bigint` / `bigint` |
| `UBIGINT` / `HUGEINT` / `UHUGEINT` | `decimal(38,0)` when it has 38 digits or fewer |
| `FLOAT` / `DOUBLE` | `real` / `float` |
| `DECIMAL(w,s)` | `decimal(w,s)` |
| `DATE` / `TIME` / `TIME_NS` | `date` / `time(6)` / `time(7)` |
| `TIMESTAMP_S` / `_MS` / `TIMESTAMP` / `_NS` | `datetime2(0)` / `(3)` / `(6)` / `(7)` (nanoseconds rounded to 100 ns) |
| `TIMESTAMPTZ` (microseconds / nanoseconds) | `datetimeoffset(6)` / `(7)` at `+00:00` |
| `UUID` | `uniqueidentifier` |
| `BLOB` | `varbinary(n)`, up to 8000 bytes |
| `VARCHAR` | `nvarchar(n)`, up to 4000 UTF-16 units; longer, `varchar(n)` when it is all ASCII (up to 8000) |

An `INSERT ... SELECT` from a table of the same attached database is sent to the server whole by default
(`mssql_dml_pushdown`), and the server copies each `sql_variant` value as it is -- its base type,
precision, scale, length and collation unchanged. The table above is what a `VARIANT` that comes
through DuckDB is written as. So a value read and written back keeps its value and its `VARIANT` type,
while its SQL Server type may change: a `numeric` returns as a `decimal`, `money` as `decimal(19,4)`, `smallmoney` as `decimal(10,4)`, a `time(0)`-`(5)` as `time(6)`, a `datetime2(1)` / `(2)` as `datetime2(3)` and `(4)` / `(5)` as `datetime2(6)`, a `datetime` / `smalldatetime` as `datetime2(6)`, a `datetime2(7)` / `datetimeoffset(7)` outside 1677-2262 at scale 6, a `datetimeoffset` at `+00:00` (scale 6 below 7), a `char` / `varchar` / `nchar` as `nvarchar`, a `binary` as `varbinary`. A string value is written under the
database's default collation -- except, on the bulk path (COPY, a large INSERT, CTAS, a staged UPDATE
or MERGE), a database collation this version does not know, which is written as
`Latin1_General_100_BIN2_UTF8`: such a value then compares and sorts by that collation rather than the
database's. A value `sql_variant` cannot hold -- a list or struct, an `INTERVAL`, a
`TIMETZ`, `NaN` or an infinity, a date outside 0001-9999, a number past 38 digits, a longer string or
blob, a `VARCHAR` whose bytes are not valid UTF-8 -- is refused, the column and the value's type named;
write such values with `mssql_exec()`. A subnormal `DOUBLE` (below about 2.2e-308) written as a
literal -- an INSERT of up to `mssql_insert_bcp_threshold` rows, an UPDATE of up to
`mssql_dml_stage_threshold` rows -- is stored as 0, as it is for a plain `float` column; the bulk paths (COPY, a large INSERT, CTAS, a staged UPDATE / DELETE / MERGE)
keep it (an UPDATE past its threshold stages). A plain `float` column written as a literal also
stores -0.0 as 0; a `VARIANT` keeps its sign.

A `hierarchyid` column is a `VARCHAR` of its `ToString()` text (`/1/2.5/-3/`), through the catalog
and a raw `mssql_scan()` alike: the value comes as the server stores it and is decoded on the client.
The text does not sort or compare like the tree -- `/10/` follows `/2/` in the tree and precedes it as
text --, so a filter or `ORDER BY` on the column runs in DuckDB, over the text, and the column is never
a row key. Write one as its text: `INSERT INTO db.dbo.t (h) VALUES ('/1/2/')`. To order by the tree,
order in the T-SQL of an `mssql_scan()` (`ORDER BY h`).

A column of a user CLR type is read through the catalog as its `ToString()` text (a `VARCHAR`), and by
a raw `mssql_scan()` as its bytes, a `BLOB` -- what `CAST(x AS varbinary(max))` returns.

### Catalog-Reported String Types

With `mssql_catalog_native_types = true` (the default, spec 060), bounded
string columns of attached tables report as `MSSQL_VARCHAR(n)` /
`MSSQL_NVARCHAR(n)` in `DESCRIBE` and `duckdb_columns()` rather than bare
`VARCHAR` — this is what lets a target created from an MSSQL source inherit
declared lengths and collations with no explicit casts. The columns of an
`mssql_scan()` / `mssql_scan_params()` result are reported the same way (so
`typeof()` over one says `MSSQL_VARCHAR(20)`, not `VARCHAR`), except a `varchar(max)`, a
`text`, a statement the server cannot describe, and a code-page `char` / `varchar` under
`client_transcode false`, whose bytes arrive unconverted. A CTAS into DuckLake refuses these
types: cast to `VARCHAR`, or attach the source with `native_types false`. Set the option to `false` to
restore plain `VARCHAR` reporting everywhere -- for tables already read, after
`mssql_invalidate_cache()`: a loaded table keeps the types it was read with.

