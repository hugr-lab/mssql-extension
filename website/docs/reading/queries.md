---
title: Query Execution
sidebar_position: 2
---

# Query Execution

### Streaming SELECT

Results are streamed directly into DuckDB without buffering the entire result set:

```sql
SELECT * FROM sqlserver.dbo.large_table;
```

### Column names

A column reads under its SQL Server name, quoted in DuckDB where it needs it (`"order date"`,
`"q]t'x"`). A case-sensitive database may hold columns whose names differ only in case (`Id`, `ID`),
which no DuckDB table can: its names are case-insensitive, quoted or not. Such a column reads under the
first suffix no column of the table is named -- `Id`, `ID_1`, `id_2` -- and every statement the
extension sends (pushdown, DML, COPY, ALTER) names the server's own column; a composite rowid's fields
carry the DuckDB names (`{Id, ID_1}`). A real column keeps its own name, so a column the server adds
later (a new real `ID_2`) can move a suffix once the catalog reloads. A raw `mssql_scan` names its
result columns by the same rule, so an exact repeat (`SELECT a.id, b.id`) reads as `id`, `id_1`; an
unnamed one (`SELECT 1`) as DuckDB names it, `C0`, `C1`, … by position, but not over a real column's
name (`SELECT 1, 2 AS C0` reads as `C0_1`, `C0`); and a suffix avoids the query's own aliases
(`… AS s(x_1)`):

```sql
SELECT "Id", "ID_1" FROM sqlserver.dbo.t WHERE "ID_1" > 0;   -- sent as ... [ID] ... WHERE [ID] > ...
DESCRIBE SELECT * FROM mssql_scan('sqlserver', 'SELECT 1 AS x, 2 AS x') AS s(x_1);         -- x_1, x
DESCRIBE SELECT * FROM mssql_scan('sqlserver', 'SELECT 1 AS x, 2 AS x, 3 AS x') AS s(a);   -- a, x_1, x_2
```

Only a name equal to one of the query's aliases moves; every other keeps the name it has without
them.

### Filter and Projection Pushdown

The extension pushes filters and column selections to SQL Server:

```sql
-- Only 'id' and 'name' columns are fetched, filter applied server-side
SELECT id, name FROM sqlserver.dbo.customers WHERE status = 'active';
```

Supported filter operations for pushdown:

- Equality and comparisons: `=`, `>`, `<`, `>=`, `<=`, `<>`. A constant SQL
  Server cannot hold — `'infinity'` or a date past 9999, a `NaN` or an
  infinity against a `float` / `real` — is not sent: the predicate is
  evaluated by DuckDB
- IN clause: `column IN (val1, val2, ...)`
- NULL checks: `IS NULL`, `IS NOT NULL`
- Conjunctions: `AND`, `OR`; `CASE`, `BETWEEN`
- Date/timestamp comparisons: `date_col >= '2024-01-01'`
  - a `datetime` column stores 1/300 s ticks and is read to the microsecond
    (`.003` reads as `.003333`). A constant compared with it is sent as the
    tick that decides the comparison, in the column's own type, so a value
    read back finds its row (`WHERE dt = <a value read from dt>`) and `>`,
    `<=`, `IN` and the rest give DuckDB's answer over the values it reads.
    Compared with anything else but another `datetime` column — a
    `datetime2` column, a `CASE` over it — the predicate is evaluated by
    DuckDB: the server would compare the column's exact tick, not the value
    DuckDB reads
  - `time(7)` and `datetimeoffset(7)` (the default scales) are read with the
    100 ns digit dropped (`.1234569` reads as `.123456`). A comparison with a
    constant is sent as the range of stored values that read as it
    (`t = TIME '10:00:00.123456'` is `t >= '….1234560' AND t < '….1234570'`),
    so it gives DuckDB's answer. Against another column, even of the same
    type, the predicate is evaluated by DuckDB: two values 100 ns apart are
    two on the server and one in DuckDB
- Boolean comparisons: `is_active = true` (converted to `= 1`)
- **Mapped functions** inside predicates:
  - dates: `year`, `month`, `day`, `hour`, `minute`, `second` — not over a
    `datetimeoffset`, whose date parts the server takes in the value's own
    offset and DuckDB in the session time zone (its year compared with
    constants aside, below). A **year compared with
    constants** (`year(d) = 2026`, `extract(year FROM d) >= 2020`,
    `BETWEEN`, `IN`, `NOT IN`) is sent as a range on the column,
    `d >= '2026-01-01' AND d < '2027-01-01'`, so an index on `d` is sought;
    `YEAR(d) = 2026` reads every row. The bounds are midnight on 1 January in
    the column's own type (`date`, `datetime`, `smalldatetime`,
    `datetime2(n)`), where midnight is exact; a year the type cannot hold
    (`datetime` before 1753) is sent as `YEAR(…)`. DuckDB already turns
    `year(d) = c` into such a range itself for a `date`, `datetime`,
    `smalldatetime` or `datetime2(4..6)` column; the extension adds
    `extract(year …)` and `datetime2(0..3)` / `datetime2(7)`. A
    `datetime2(7)` read as `TIMESTAMP_NS` (the default) is rounded to the
    microsecond by DuckDB's `year`, `month` and `day`, so its year turns half
    a microsecond before midnight, and the bounds follow it; its `month` and
    `day` are evaluated by DuckDB, since the server would take them from the
    unrounded value. `hour`, `minute`, `second` and `extract(…)` truncate in
    DuckDB as on the server, and are pushed. A `datetimeoffset`'s **year
    compared with constants** is sent as a range too, its bounds the instants
    at which the year begins in the session time zone (`SET TimeZone`),
    computed by DuckDB's ICU extension as DuckDB's own `year()` is:
    `year(dto) = 2026` under `Europe/Berlin` is
    `dto >= '2025-12-31 23:00 +00:00' AND dto < '2026-12-31 23:00 +00:00'`.
    An `UPDATE`, `DELETE`, `MERGE` or `INSERT … SELECT` with such a condition
    is not sent to the server whole; the range still goes: in the `UPDATE` /
    `DELETE`'s table scan, in the `MERGE`'s own statement, in the `INSERT`'s
    `SELECT` sent alone.
    DuckDB evaluates it instead under a `Calendar` other than `gregorian`,
    under `disable_timestamptz_casts`, and for a year whose start is not one
    instant: where the zone's offset goes back within a day of it. Querying a
    table with a `datetimeoffset` column loads ICU, as DuckDB does for a
    `TIMESTAMP WITH TIME ZONE` function (a query sent whole loads it to write
    the range); where it cannot be loaded, reading such a table is refused,
    naming `icu`
    ([#809](https://github.com/hugr-lab/mssql-extension/issues/809) would read
    the column as a `TIMESTAMP` instead)
  - arithmetic: `+ - * %`, negation — over **exact numeric** operands whose
    result both sides compute identically. Left to DuckDB otherwise, so the
    answer is the one you would get without an attached server: a non-numeric
    operand (`date_col + 1` is a date in DuckDB, error 206 in T-SQL); `+ - *`
    on a `float`/`real` (SQL Server has no infinity, so it raises where DuckDB
    returns `inf`); a `decimal` product past 38 digits with more than 6 digits
    of scale (the server rounds the scale, DuckDB keeps it exact; at most 6,
    a constant counted with its own digits, it is sent, and so are `+` / `-`
    and comparisons past 38 digits, with DuckDB's casts of the operands); and `%` under `SET error_on_division_by_zero = false` (DuckDB
    answers `NULL` for `x % 0`, the server raises 8134). A `money` / `smallmoney`
    operand is sent as the `DECIMAL(19,4)` / `DECIMAL(10,4)` DuckDB reads it as:
    the server's `money` arithmetic stays `money` and overflows where DuckDB's
    decimal does not. Operands of **different exact types** — an integer
    beside a `decimal`, `decimal`s of two widths, integers of two widths — are
    computed in DuckDB's type: the server's is the same for `+` / `-`, and a
    `decimal` product is sent as `CAST(a * b AS decimal(w, s))`, DuckDB's type
    (the server's would be one digit wider, and DuckDB caps a product of two
    18-digit decimals at `DECIMAL(18, s)`). Where the value does not fit that
    type both sides raise an overflow; the server may raise it for a row
    DuckDB would have filtered out before computing it. A constant beside
    them is typed as DuckDB types it (`1 - d` is `DECIMAL(16,2)` for a
    `decimal(15,2)` `d`). Comparisons of two exact types are sent too
  - substring matching: a simple `LIKE` or `GLOB` (which DuckDB rewrites into
    `prefix`/`suffix`/`contains`) translates to T-SQL `LIKE` with a constant
    pattern, including leading-wildcard forms. SQL Server evaluates it under
    the **column's collation**, exactly as it does `=`: on a case-insensitive
    collation (the installation default `SQL_Latin1_General_CP1_CI_AS`)
    `name LIKE '%abc%'` also returns `'ABC'`, where DuckDB alone would not.
    A `char(n)` / `nchar(n)` column is matched as it is read, its padding
    trimmed (`RTRIM(col) LIKE …`; the server would match the stored, padded
    value), so such a filter no longer seeks an index by its prefix. A `LIKE`
    over a value computed from such a column (a `CASE` over it) is evaluated
    by DuckDB: the server's value keeps the padding there.
    `ILIKE` is not pushed: the server's `LOWER` does not fold case as DuckDB's
    `lower` does (`LOWER(N'ẞ')` stays `ẞ`), so DuckDB evaluates it
- Rowid equality (expands to the primary-key columns)

**Not pushed down** (applied locally by DuckDB): unmapped functions —
`list_contains()`, `regexp_matches()`, and anything else without a T-SQL
mapping. That includes the string functions `lower`, `upper`, `trim`, `ltrim`,
`rtrim` and `length`: SQL Server's versions do not return DuckDB's results
(`UPPER('ß')` stays `ß`, DuckDB's `upper` gives `ẞ`), and a pushed
`upper(name) = 'STRAẞE'` would have lost the row. An expression the encoder cannot translate stays in DuckDB; results
are unchanged either way.

Some functions are unmapped **on purpose**, because the T-SQL form would
return different rows than DuckDB does (issue #242):

- `length`/`len` — `LEN` drops trailing spaces and counts UTF-16 code units;
  `length()` counts code points including them.
- `/` — SQL Server does integer division on integer operands (`5/2 = 2`);
  DuckDB's `/` is always floating (`5/2 = 2.5`).
- `date_diff`, `date_add`, `date_part` — their date-part argument is a T-SQL
  keyword, not a string literal. Write `year(col)` instead; DuckDB rewrites
  `date_part('year', col)` (`extract(year FROM col)`) to it anyway, and that
  form does push.
- `dayofweek`, `week` — `@@DATEFIRST`-dependent / non-ISO week numbering.
- `%` on a `FLOAT`/`REAL` column — the operator itself maps, but T-SQL's
  modulo rejects approximate-numeric operands.

> Pushed string predicates follow the **server's comparison semantics**: on a
> case-insensitive collation, `WHERE name = 'abc'` matches `'ABC'` — exactly
> what the same query returns in SSMS. See the collation notes under
> [Target Column Types](../writing/table-options.md).
>
> **This applies to `UPDATE` and `DELETE` too**, where it is not merely a
> different answer but a different set of rows modified — see
> [String comparisons and collation](../writing/dml.md#collation).

### Join Filters

When a SQL Server table is joined with a table from elsewhere (a DuckDB
table, a file, another database), DuckDB reads the other side first and
pushes filters into the SQL Server scan: the keys it holds, or their range.
The extension sends them to the server, so only rows the join can match come
back:

```sql
-- the server returns the orders of these 3 customers, not the whole table
SELECT o.* FROM sqlserver.dbo.orders o JOIN my_customers c ON o.customer_id = c.id;
```

- Up to 50 keys go as `IN (…)`; more, or consecutive integer keys, as
  `>= lowest AND <= highest`.
- A join filter is a hint: the join checks every row again, so the server may
  return more rows than match, never fewer. Equality on a string follows the
  column's collation (`'B'` also returns `'b'`), and the join drops the extra
  rows. A range on a string (`o.code < c.code`) is sent in DuckDB's order, as
  the value's UTF-8 bytes (SQL Server 2019 and later, Azure SQL, Fabric); it
  cannot use an index.
- A filter that keeps nearly every row can make the scan slower: a `WHERE`
  makes SQL Server choose a parallel plan, which returns millions of rows more
  slowly than a plain scan (measured up to 2x on 2M rows). An index on the key
  column helps the server; `SET mssql_join_filter_pushdown = false` stops
  sending join filters.
- When both tables are in the same attached database, the whole join goes to
  the server instead (see Remote Pushdown below), and no join filter is
  involved.

### Remote Pushdown (whole statements)

A SELECT that reads only one attached SQL Server database and has something
for the server to do — a join, an aggregate, `DISTINCT`, `ORDER BY` or `LIMIT`
— is sent to the server **as one T-SQL statement**: the server joins,
aggregates, sorts and filters, and only the result crosses the wire. A plain
filter-and-columns SELECT stays on the table scan, which already sends its
`WHERE`. On by default (`mssql_remote_pushdown`), decided for every statement:
this session's `SET`, else the database's ATTACH option `remote_pushdown`, else
`SET GLOBAL`. `EXPLAIN` shows the T-SQL that is sent:

```sql
EXPLAIN SELECT c.region, count(*) AS orders, sum(o.total) AS revenue
FROM sqlserver.dbo.orders o JOIN sqlserver.dbo.customers c ON o.customer_id = c.id
WHERE o.placed >= DATE '2026-01-01'
GROUP BY c.region ORDER BY revenue DESC LIMIT 10;
-- (o.total is a decimal column, so every result type is known: no describe)
-- Mssql Scan Params Unsafe: SELECT TOP (10) [r2].[region] AS [region], COUNT_BIG(*) AS [orders], ...
```

What goes to the server:

- joins (`INNER` / `LEFT` / `RIGHT` / `FULL` / `CROSS`, `USING`, SEMI / ANTI),
  `WHERE`, `GROUP BY`, `HAVING`, `DISTINCT`, `ORDER BY`, `LIMIT` / `OFFSET`;
- aggregates: `count`, `sum`, `avg`, `min` / `max` (not of strings), `stddev`
  / `variance`, `string_agg`, and `FILTER (WHERE …)` on any of them;
- window functions: `row_number`, `rank`, `dense_rank`, `ntile`, `lag` /
  `lead`, `first_value` / `last_value`, aggregates `OVER (…)` with `ROWS`
  frames; and `QUALIFY`;
- subqueries in `FROM` (their column aliases, `AS s(a, b)`, too), `IN` /
  `EXISTS` / scalar subqueries (correlated too),
  `WITH` (CTEs), and set operations nested in a subquery or a CTE (at a
  statement's top level each side is pushed and DuckDB combines them);
- date parts of a `date`, `datetime`, `smalldatetime` or `datetime2` column:
  `year`, `month`, `day`, `hour`, `minute`, `second` (and `date_part` /
  `extract` with one of them), as values `CAST(YEAR(d) AS bigint)` — DuckDB's
  `BIGINT` —, and a year compared with constants as a range on the column, as
  in a filter above (a `datetimeoffset`'s year compared with constants too, its
  bounds the session time zone's). Not a `datetimeoffset`'s part as a value
  (the session time zone's in DuckDB), of a `datetime2(7)` read as
  `TIMESTAMP_NS` (DuckDB rounds its `year` /
  `month` / `day`, and reads a value past 2262 as `NULL`), or a
  time part of a `date` (the server refuses it). DuckDB's `hour` / `minute` /
  `second` / `date_part` of a `datetime2(0..3)` value outside 1677–2262 raise
  an error (they go through `TIMESTAMP_NS`); sent whole, the server answers
  them;
- `substring` / `substr` with a constant start of 1 or more and, if given, a
  constant length of 0 or more, over a column whose characters SQL Server
  counts as DuckDB does: a `char` / `varchar` under a UTF-8 collation, or under
  a single-byte code page with `mssql_client_transcode` on (the default); an
  `nchar` / `nvarchar` under a supplementary-character collation (`_SC`,
  version 140). Under any other the server counts UTF-16 code units and would
  cut an emoji in two, so the call stays in DuckDB. A `char(n)` / `nchar(n)` is
  trimmed first, as DuckDB reads it.

Anything without an exact T-SQL equivalent is left to DuckDB, and a
statement that cannot go whole is split: each part that can is pushed on its
own, and DuckDB does the rest. `EXPLAIN` shows which path a statement took.
The rows and the column types are DuckDB's either way, with the exceptions
below.

**ORDER BY.** An `ORDER BY` goes to the server wherever the server orders its
keys as DuckDB does — numbers, dates, a nullable key (its `NULL`s placed by an
extra key), a bounded UTF-8 `varchar` (as its bytes), on SQL Server 2019 and
later any other bounded string as its UTF-8 bytes where that sends more to the
server (below) — at the top and inside a
subquery, a CTE or a set operation's member alike (there written
`ORDER BY … OFFSET 0 ROWS`, which T-SQL requires). The server sorts even where
nothing outside needs the order: a query asked for it. When a key is one the
server orders differently (a string under its collation, a `uniqueidentifier`)
and every key is a column of the result, the statement goes without its
`ORDER BY`, and with it its `LIMIT` / `OFFSET`; DuckDB sorts the rows the
server returns and cuts them. Nested, that subquery goes without its
`ORDER BY` and the query around it runs in DuckDB. An `ORDER BY` on a column
the result does not include keeps the statement in DuckDB, and so does one on
a column whose value can differ on the server — a division or a
floating-point aggregate, computed there or in a subquery it reads (see the
other differences below) — and, on Azure Synapse (which has no `OFFSET`), an `OFFSET`
or a nested `ORDER BY` without a `LIMIT`. A nested `ORDER BY` without a
`LIMIT` orders the rows of its subquery and no more: neither T-SQL nor DuckDB
promises that order outside it, so a query that needs its rows in order says
so in its outermost `ORDER BY`.

:::warning String equality is the server's — including GROUP BY, DISTINCT and joins

A pushed statement compares strings under the **column's collation**. For
`WHERE` this is nothing new (filter pushdown already sends it). But **GROUP
BY, DISTINCT, `count(DISTINCT …)`, join keys, `PARTITION BY` and a nested
`UNION`'s deduplication** used to run in DuckDB and now run on the server. On a
case-insensitive collation — `SQL_Latin1_General_CP1_CI_AS` is SQL Server's
installation default — `'a'` and `'A'` become **one** group, one distinct
value, one partition:

```sql
-- legacy holds 'a', 'A', 'b', 'B' in a _CI_ collation
SELECT count(DISTINCT legacy) FROM sqlserver.dbo.t;   -- 2 pushed, 4 in DuckDB
```

Orders stay DuckDB's: a string `ORDER BY` is sent only as the value's UTF-8
bytes, which order as DuckDB orders strings, and DuckDB sorts every other string
key (see ORDER BY above); `min` / `max` of a string is never pushed. A `GROUP BY` or
`DISTINCT` on a string with an `ORDER BY` on it groups on the server too, as
the same query without the `ORDER BY` does; a group's value is then the
spelling the server picks among its members (`'a'` or `'A'`), and under a
`LIMIT` which groups are kept can turn on that choice.

Which path a statement takes can depend on table sizes
(`mssql_pushdown_join_rows_threshold`, `mssql_pushdown_min_rows`), and so can
these answers. To keep DuckDB's byte equality, attach with pushdown off —
`ATTACH '…' AS db (TYPE mssql, remote_pushdown false)`, or
`SET mssql_remote_pushdown = false;` for the session's statements — or
attach the same database a second time with it off for the statements that
need it.

Two more things hold for every attached database, also one attached with pushdown off: its schema
`main`, when the server has no schema of that name, stands for the default
schema — for reads **and DDL** (`DROP TABLE db.main.x` drops `dbo.x`) — and
DuckDB skips its check for a name that could be either a catalog or a schema
of it. A real schema called `main` on the server is used as it is.
:::

The other differences: a **division by zero** in a computed column is `NULL`
on the server where DuckDB returns `inf` / `NaN` (SQL Server's float has no
infinity), and a floating-point `sum` / `avg` / `stddev` / `variance` can
differ in its last bits (the two add in different orders). Neither is ever
pushed inside a condition, an `ORDER BY` or a `DISTINCT`, nor sorted by in
DuckDB above the server's rows; a division is not pushed inside an aggregate
either, also when a subquery computes it. An `avg` of integers or of decimals
of up to 18 digits is not one of them: it is sent as DuckDB computes it (the
exact sum divided by the count, as doubles), equal to DuckDB's bit for bit, so
a condition and an `ORDER BY` take it — but not where a correlated subquery
computes it (SQL Server runs such a subquery row by row: TPC-H q17 took 15 s
sent whole, 2 s in DuckDB), nor compared with a `bigint` or a decimal of more
than 15 digits; those stay in DuckDB. Where DuckDB's `long double` is wider
than a double (Linux, MinGW), its own result can rarely be one unit in the
last place from the server's, as it already is from DuckDB on macOS or MSVC.

Not pushed (they run in DuckDB): `SELECT * EXCLUDE / REPLACE / COLUMNS(…)`,
`GROUP BY ALL` / `ROLLUP` / `CUBE`, `IGNORE NULLS`, `percent_rank` /
`cume_dist` / `nth_value`, `RANGE` frames with offsets, recursive CTEs,
`$n` parameters, statements that also read a local table or another catalog
(their single-catalog parts still go). To run such a statement on the server,
write the T-SQL yourself with [`mssql_scan`](../reference/functions.md):

```sql
SELECT * FROM mssql_scan('sqlserver', 'SELECT id, name FROM dbo.customers WHERE region = ''EU''');
```

**Cost.** A pushed statement whose every result column has a type the
extension knows — columns, `count`, an exact `sum` of decimals, `avg`, window
ranks, and most others — is planned with no round trip at all: it runs through
[`mssql_scan_unsafe` / `mssql_scan_params_unsafe`](../reference/functions.md),
its shape taken from the catalog. A statement with a column the server types (arithmetic such as
`g + 1`, an integer `sum`) asks the server for its result shape
(`sp_describe_first_result_set`, one round trip). That shape is cached per
statement form — constants are sent as parameters
(`mssql_scan_parameterize_filters`, on by default), so `WHERE id = 1` and
`WHERE id = 2` share it — until the catalog's metadata is invalidated
(`mssql_invalidate_cache()`, DDL through the catalog, `mssql_refresh_cache()`,
`mssql_preload_catalog()`, or `mssql_catalog_cache_ttl`). Inside an explicit
transaction the cached shapes are used too, as long as the transaction has
not changed a schema itself; pushed statements there run on the
transaction's connection.

If a table changes **outside this catalog** — another client, a migration,
SSMS, or `mssql_exec` with `mssql_exec_invalidate_cache = false` — the next
pushed statement over it fails once with *"the statement's result shape
changed since it was cached … Run the statement again"*: running it again
describes it anew. A column whose type the statement takes from the catalog
(including every column of a statement planned without a round trip, which
then fails naming the statement) stays wrong until the catalog is
invalidated; call
`mssql_invalidate_cache()` after such DDL (or set a
`mssql_catalog_cache_ttl`). A plain read of a table whose column, or the
table itself, is gone on the server fails once with the server's error and
*"its cached metadata is dropped now, run the statement again"* (#570).

On very small tables a pushed aggregate can be a few milliseconds slower than
reading the rows; `mssql_pushdown_min_rows` sets a floor below which
statements are left to the table scan.

See [Remote Pushdown Settings](../reference/settings.md#remote-pushdown-settings).

### ORDER BY Pushdown (Experimental)

This setting governs the **table-scan** path only; a statement taken by [remote pushdown](#remote-pushdown-whole-statements) sends its `ORDER BY` / `TOP` regardless of it.

When enabled, ORDER BY clauses on simple column references and supported functions are pushed to SQL Server, avoiding a local sort in DuckDB. Combined ORDER BY + LIMIT is pushed as `SELECT TOP N ... ORDER BY ...`.

This feature is **disabled by default** and must be explicitly enabled:

```sql
-- Enable globally
SET mssql_order_pushdown = true;

-- Or per-database via ATTACH option
ATTACH 'Server=...' AS db (TYPE mssql, order_pushdown true);
```

**Setting precedence:** The global setting is checked first; if `true`, pushdown is enabled. The ATTACH option is checked second; `true` enables pushdown, `false` is a no-op (does not override global `true`).

**Supported expressions:**
- Simple column references: `ORDER BY id DESC`, `ORDER BY created_at`
- Single-argument functions with a non-string result: `ORDER BY year(date_col)`
- Multi-column: `ORDER BY region_id ASC, created_at DESC`
- Combined with LIMIT: `ORDER BY id ASC LIMIT 10` on a `NOT NULL` key →
  `SELECT TOP 10 ... ORDER BY [id] ASC`

**Which keys.** A pushed ORDER BY removes DuckDB's own sort, so a key is pushed
only when SQL Server sorts it the way DuckDB would:

- numeric, `bit` and date/time keys — except `datetime2(7)`, the default
  `datetime2`, which DuckDB reads as nanosecond timestamps and whose values
  outside 1677–2262 (the `9999-12-31` end of a temporal table's period) it
  reads as NULL;
- a bounded `varchar(n)` under a **UTF-8** collation (any: `_BIN2_UTF8`, such
  as the extension's CTAS default, or a case-insensitive `_UTF8` one), and only
  **under a LIMIT**: it is ordered by its bytes, `CAST(col AS varbinary(n))`,
  which is DuckDB's order. A `char(n)`, stored blank-padded and read trimmed,
  goes trimmed (next item); not `varchar(max)`. A trailing NUL character, which the server's
  comparison ignores (`ab` and `ab` + NUL tie), is ordered by the value's length.
  Ordered as text the server would pad with spaces — `ab` equal to `ab `, and
  `ab` + TAB before `ab` — hence the bytes; and since a key over bytes cannot
  use an index, a plain ORDER BY on the column is left to DuckDB;
- on SQL Server 2019 and later (and Azure SQL, Fabric), under a LIMIT, any other
  bounded `char`, `varchar`, `nchar` or `nvarchar`, whatever its collation, by
  the UTF-8 bytes of the value DuckDB reads: a `char(n)` / `nchar(n)` trimmed,
  converted to `nvarchar` and then to UTF-8 on the server (a code page as the
  extension reads it, a lone surrogate as U+FFFD). In a statement sent whole the
  same key goes inside a subquery, a CTE, a window or an aggregate's `ORDER BY`;
  a statement's own `ORDER BY` with no `LIMIT` is sorted by DuckDB, since every
  row comes back anyway and the conversion costs the server CPU. An aggregate,
  `first_value` or `last_value` window over a `RANGE` frame (the default) stays in
  DuckDB when its `ORDER BY` keys pass 900 bytes, which the server refuses: an
  `nvarchar` of about 300 characters or more;
- never a `varchar(max)` / `nvarchar(max)`, a string before SQL Server 2019
  other than a UTF-8 `varchar` (a code page's bytes are its own; UTF-16 order
  puts a character above the BMP, an emoji, before U+E000–U+FFFF; DuckDB after),
  a string-valued function of a key
  (`upper(name)`), a date part of a `datetimeoffset` (the server takes it in
  the value's own offset, DuckDB in the session time zone), a
  `uniqueidentifier` (SQL Server compares its last six bytes first),
  `binary` / `varbinary` (compared zero-padded: `0x01` = `0x0100`), `json` or
  `sql_variant`.

**NULL placement.** SQL Server sorts NULL lowest (ASC → first, DESC → last) and
has no `NULLS FIRST` / `LAST`. When a nullable key asks for the other placement —
including DuckDB's default `NULLS LAST` on an ascending key — an ORDER BY with a
LIMIT is pushed with a leading `CASE WHEN key IS NULL THEN … END` key
(`ORDER BY id LIMIT 10` on a nullable `id` → `SELECT TOP 10 ... ORDER BY CASE
WHEN [id] IS NULL THEN 1 ELSE 0 END, [id] ASC`), and one without a LIMIT is left
to DuckDB: the leading key defeats any index, so the server would sort the
whole table instead. Asking for the server's own placement (`ASC NULLS FIRST`,
`DESC NULLS LAST`) pushes either way.

**Filters.** A TOP N is pushed only when every filter of the scan is on the
server too. A filter the extension cannot translate runs on the rows that come
back, and would otherwise be applied after the server had already cut them to N.

**Limitations:**
- Only prefix pushdown: stops at first non-pushable column, and under a LIMIT
  nothing is pushed unless every key is (the TOP N needs them all)
- Expressions like `ORDER BY col * 2` are not pushed

### Row Identity (rowid)

Tables with primary keys expose a virtual `rowid` column that provides stable row identification:

```sql
-- Query rowid alongside other columns
SELECT rowid, name, value FROM sqlserver.dbo.products LIMIT 5;
```

**rowid Type Mapping:**

| Primary Key Type | rowid Type | Example |
|------------------|------------|---------|
| Single column (INT) | `INTEGER` | `42` |
| Single column (BIGINT) | `BIGINT` | `9223372036854775807` |
| Single column (VARCHAR) | `VARCHAR` | `'ABC-001'` |
| Single column (UNIQUEIDENTIFIER) | `UUID` | `a1b2c3d4-e5f6-...` |
| Composite (multiple columns) | `STRUCT` | `{'region_id': 1, 'product_id': 100}` |

**Usage Examples:**

```sql
-- Scalar primary key (INT)
SELECT rowid, name FROM sqlserver.dbo.customers;
-- rowid: 1, 2, 3, ...

-- Composite primary key (VARCHAR + INT)
SELECT rowid, quantity FROM sqlserver.dbo.order_items;
-- rowid: {'tenant_code': 'ACME', 'item_id': 1}, ...

-- Filter using rowid (composite key)
SELECT * FROM sqlserver.dbo.order_items
WHERE rowid = {'tenant_code': 'ACME', 'item_id': 1};
```

**Limitations:**

- Tables without primary keys do not expose `rowid`
- Views do not support `rowid`
- `rowid` is read-only (cannot be used in INSERT/UPDATE)

