# Query Execution & DML

This document covers table scanning with filter/projection pushdown, the INSERT/UPDATE/DELETE pipelines, and the `mssql_scan`/`mssql_exec` utility functions.

## Table Scan

Table scans are implemented as DuckDB table functions. When a query references an attached MSSQL table, the catalog returns a scan function that generates a `SELECT` statement with pushed-down filters and projections.

### Filter Pushdown

`FilterEncoder` (`src/table_scan/filter_encoder.cpp`) converts DuckDB's `TableFilterSet` into T-SQL WHERE clauses.

**Supported filter types**:

| DuckDB Filter Type | T-SQL Output | Notes |
|---|---|---|
| CONSTANT_COMPARISON | `col OP value` | =, <>, <, >, <=, >= |
| IS_NULL | `col IS NULL` | |
| IS_NOT_NULL | `col IS NOT NULL` | |
| IN_FILTER | `col IN (v1, v2, ...)` | |
| CONJUNCTION_AND | `f1 AND f2 AND ...` | Partial pushdown: unsupported children skipped |
| CONJUNCTION_OR | `f1 OR f2 OR ...` | All-or-nothing: if any child unsupported, entire OR skipped |
| EXPRESSION_FILTER | Arbitrary expressions | Recursive encoding with depth limit (100) |

**Partial pushdown**: When a filter cannot be fully pushed down, `FilterEncoderResult.needs_duckdb_filter` is set to `true`, and DuckDB re-filters locally.

**Rowid filter pushdown**: Conditions like `rowid = value` are translated into PK column conditions (e.g., `pk_col = value` for scalar PK, or multi-column conditions for composite PK).

### Parameterised constants (spec 076)

The constants of a pushed filter do not go into the query text. Each becomes a `@pN` parameter of an `sp_executesql` call, sent as a TDS RPC request (spec 083) -- the equivalent of:

```sql
EXEC sp_executesql N'SELECT [id] FROM [dbo].[t] WHERE ([v] = @p0) AND ([id] > @p1) AND ([n] LIKE @p2)',
     N'@p0 varchar(20), @p1 int, @p2 nvarchar(10)', @p0 = N'ab', @p1 = 0, @p2 = N'x%'
```

with each value as a typed parameter, encoded by the same per-type encoders the bulk-load path uses (`BCPRowEncoder::EncodeValue`). Most go in their declared type; a string goes as `nvarchar`, a binary value as `varbinary`, a `datetime` / `smalldatetime` as `datetime2(7)` and `money` as `decimal(19,4)`, and the server converts each to the declared type, as it converted the batch's literal before. Until spec 083 this was a batch, `DECLARE @p0 ... = ...; EXEC sp_executesql ...`; its text changed with every value, so the server parsed and compiled it on every call (0.26-0.29 ms of server CPU per scan, against 0.06-0.07 ms over RPC). A declaration with no RPC encoding (a CLR type, an alias type, `sql_variant`), a value its declared type cannot take, or a value lost in a plan copy keeps that batch form for the whole call.

Each parameter is declared from the **column** it is compared with, never narrower than the constant. A string constant keeps the column's kind — `varchar` for a `varchar` column, which is what keeps an index on it seekable — with one rule for non-ASCII text (issue #361): the constant travels as `varchar` when both the column's and the database's code page can hold every character of it (a `varchar` parameter takes the *database's* page and the comparison converts it to the column's), and as `nvarchar` otherwise. The pages are the server's own answer, `COLLATIONPROPERTY(collation, 'CodePage')`, read with the column metadata and the database collation; `mssql::CodePageCanEncode` answers from tables for the single-byte pages 874 and 1250–1258, and a double-byte or unknown page keeps the `nvarchar` form. `IN` lists and `IS NULL` stay literal.

SQL Server keys its plan cache on the statement text and the declarations, so every scan with the same filter *shape* reuses one plan; with literals every distinct value set compiled and cached its own. The declaration comes from the **column** the constant is compared with (`FilterEncoder::DeclarationForColumn`): the column's kind, never narrower than the constant. That is what `mssql_scan_params` cannot do — it only knows the DuckDB type — and it matters: a `varchar(20)` column compared with an `nvarchar` parameter is converted on the server and loses its index seek, and a 25-character constant declared `varchar(20)` would be truncated into a false match. Rules: integer family widened to the wider of column and constant; `decimal(p,s)` to the wider of both; `varchar(k)` / `nvarchar(k)` with `k` at least the constant's length (bytes / UTF-16 units), `max` past 8000 / 4000; a non-ASCII constant goes as `nvarchar` whatever the column's collation, as the `N'...'` literal always did (a varchar *variable* takes the database's code page, not the column's); `datetime2` / `time` / `datetimeoffset` at the wider scale; `float`, `real`, `datetime` and `smalldatetime` from the constant's type (declaring a DOUBLE as `real` would round it). `IN` lists, `IS NULL` and types with no parameter form (xml, sql_variant, UDTs) stay literal; a NULL constant stays literal. The plan-time complex filters keep their parameters on the bind data (`complex_filter_params`) and the init-time simple filters append to them, so the call is built once at init. `mssql_scan_parameterize_filters = false` restores the literal form — the escape hatch for parameter sniffing.

### Function Mapping

`FunctionMapping` (`src/table_scan/function_mapping.cpp`) maps DuckDB functions to SQL Server equivalents for filter pushdown.

**Mapped functions**:

| Category | DuckDB Functions | SQL Server Equivalent |
|---|---|---|
| String | `lower`, `upper`, `trim`, `ltrim`, `rtrim` | `LOWER`, `UPPER`, `TRIM`, `LTRIM`, `RTRIM` |
| Date extraction | `year`, `month`, `day`, `hour`, `minute`, `second` | `YEAR`, `MONTH`, `DAY`, `DATEPART(...)`; a year compared with constants as a range on the column (below) |
| Arithmetic | `+`, `-`, `*`, `%` | Same operators |
| Pattern | prefix, suffix, contains | `LIKE 'pattern%'`, `LIKE '%pattern'`, `LIKE '%pattern%'` |

**LIKE pattern escaping**: `%` → `[%]`, `_` → `[_]`, `[` → `[[]` (SQL Server bracket syntax).

**A year compared with constants** (#515; `pushdown/mssql_year_range`, shared with the remote-pushdown writer): `year(x)` (or `date_part('year', x)`) `=` / `<>` / `<` / `<=` / `>` / `>=` a constant, `BETWEEN`, `IN` and `NOT IN` go as a half-open range on the column, `x >= @lo AND x < @hi`, its bounds midnight on 1 January declared in the column's own type (`date`, `datetime`, `smalldatetime`, `datetime2(n)`: midnight is exact in each, where a closed `'…-12-31 23:59:59.999'` rounds into the next day in `datetime` / `smalldatetime`), so the server seeks an index on x; `YEAR(x)` reads every row. A side past the type's years is dropped (`x = x` if both are: UNKNOWN for NULL as the comparison is, where `IS NOT NULL` is FALSE and a NOT -- NOT BETWEEN, a MERGE action -- would make it TRUE), and a year no value of the type can have keeps the function form (exact, where the function itself is pushed). DuckDB's own `MonotonePreimageRule` already gives a range for `year(x)` of a DATE / TIMESTAMP column; this covers what it leaves (`extract(year …)`, which reaches the scan as `year` after it ran; a `datetime2(0..3)` read as TIMESTAMP_S / TIMESTAMP_MS, under a cast). A `datetime2(7)` read as TIMESTAMP_NS (1677-09-21 to 2262-04-11) keeps the server's years, 1 to 9999: a value outside TIMESTAMP_NS is NULL to DuckDB, so the range keeps out every stored value `YEAR(x)` keeps out (a side dropped at 1677 / 2262 let the server's 3000-01-01 through `year(x) = 2262`; review of #807), a bound outside it midnight; spans wholly outside 1677 - 2262 stay in DuckDB (`YearColumn::reads_nanoseconds`), and a span running on past them, or a NOT of one, returns such rows as the server's `YEAR()` did (#806). DuckDB's `year()` / `month()` / `day()` bind TIMESTAMP through a cast that rounds (half away from the epoch), so under `year()` its year turns 500 ns before midnight (400 ns at or before the epoch) and the bounds are there (`YearColumn::rounds_from_nanoseconds`), and `month()` / `day()` are not pushed (the cast is no longer stripped: `IsNaiveTimestampCast` takes a cast to a finer unit only). `hour` / `minute` / `second` and `date_part` / `extract` bind TIMESTAMP_NS and truncate as the server does: pushed as before, and `extract(year …)` has midnight bounds. A `datetimeoffset` (DuckDB's TIMESTAMP WITH TIME ZONE, whose year is ICU's in the session TimeZone, where the server's `YEAR()` is the stored offset's) has its bounds from ICU in the query's context (`pushdown/mssql_session_zone`): the instant local midnight on 1 January casts to, its years 1 to 9999 (10000 east of UTC; 0001-01-01 UTC west of it is 1 BC, which ICU's `year()` calls 1); no range under a `Calendar` other than gregorian or `disable_timestamptz_casts` (the bounds are ICU's casts, which it refuses), nor for a year whose start is not one instant (a backward offset change within a day of it). `ExpressionEncodeContext::client_context` and `SQLWriterOptions::context` carry the context; a year as a value stays DuckDB's, and so does one in a DML sent whole (`SQLWriterOptions::session_zone_dates` false: the kept run writes the DML again and cannot hand it back, so a TimeZone changed between the runs would fail it; the shipped path sends the range -- an UPDATE / DELETE's scan, a staged MERGE's condition (`MergeRewriter` gives FilterEncoder its context), an INSERT's SELECT pushed alone); the offset must not fall across the start (a day before, at it, a day after). Binding a table with such a column loads ICU (`RequireIcuForTimestampTz`, `MSSQLTableEntry::GetScanFunction`), as DuckDB does for an ICU function, so every expression DuckDB binds over the column is bound with ICU's casts; where it cannot be loaded the table is refused naming icu (#809, a TIMESTAMP fallback, deferred). A statement sent whole binds no table: `SessionZoneYears` loads ICU itself, or, where it cannot, leaves the year to DuckDB, whose binding of `year()` asks for ICU.

**Deliberately NOT mapped** (issue #242, spec 070 W1) — these are applied
client-side by DuckDB, which is the correct answer, not a missing feature:

| DuckDB Function | Why it is not pushed |
|---|---|
| `length` / `len` | `LEN` drops trailing spaces and counts UTF-16 code units; `length()` counts code points including them. No exact T-SQL form on non-`_SC` collations. |
| `/` | T-SQL does INTEGER division on integer operands (`5/2 = 2`); DuckDB `/` is always floating (`5/2 = 2.5`). |
| `date_diff`, `date_add`, `date_part` | Their date-part argument is a T-SQL *keyword*, but arrives as a VARCHAR constant that would encode as a literal (`DATEPART(N'year', x)`), which SQL Server rejects. DuckDB rewrites `date_part('year', x)` to `year(x)`, which is mapped. |
| `dayofweek`, `week` | `@@DATEFIRST`-dependent / non-ISO week numbering. |
| `%` on `FLOAT`/`REAL` | The operator maps, but T-SQL's modulo rejects approximate-numeric operands; float operands fall to the client filter net. |

### Projection Pushdown

Only requested columns are included in the generated SELECT statement. The column list is determined during the bind phase from DuckDB's column requirements.

### ORDER BY Pushdown (Experimental)

`MSSQLOptimizer` (`src/table_scan/mssql_optimizer.cpp`) is a custom `OptimizerExtension` that detects ORDER BY and TOP N patterns above MSSQL catalog scans and pushes them down to SQL Server.

**Controlled by:**
- Global setting `mssql_order_pushdown` (default: `false`) — checked first; if `true`, pushdown is enabled
- ATTACH option `order_pushdown` — checked second; `true` enables pushdown, `false` is a no-op

**Supported patterns:**

| DuckDB Plan Pattern | SQL Server Output | Notes |
|---|---|---|
| `LogicalOrder → LogicalGet` | `SELECT ... ORDER BY col ASC/DESC` | Simple ORDER BY |
| `LogicalTopN → LogicalGet` | `SELECT TOP N ... ORDER BY col` | Merged ORDER BY + LIMIT |
| `LogicalLimit → LogicalOrder → LogicalGet` | `SELECT TOP N ... ORDER BY col` | Separate LIMIT + ORDER |

Projections between ORDER BY and GET are handled transparently (column references are resolved through the projection).

**Supported ORDER BY expressions:**
- Simple column references (e.g., `ORDER BY name`)
- Single-argument function expressions with known mappings (e.g., `ORDER BY year(created_date)`)

**NULL ordering validation:** SQL Server defaults to NULLS FIRST for ASC and NULLS LAST for DESC. If the DuckDB query requests a different null ordering on a nullable column, pushdown is skipped for that column and all subsequent columns (prefix-only pushdown).

**Partial pushdown:** When only a prefix of ORDER BY columns can be pushed, the extension pushes the prefix to SQL Server and keeps the full ORDER BY in DuckDB for correctness.

### Scan Execution Flow

```
DuckDB query: SELECT a, b FROM mydb.dbo.users WHERE age > 30
  │
  ▼
Bind phase (table_scan_bind.cpp)
  ├─ Resolve table in MSSQLCatalog
  ├─ Determine projected columns (a, b)
  └─ Return TableScanBindData

Init phase (table_scan_execute.cpp)
  ├─ Encode filters → WHERE clause
  ├─ Build: SELECT [a], [b] FROM [dbo].[users] WHERE [age] > 30
  ├─ Acquire connection
  ├─ Execute SQL_BATCH
  └─ Create MSSQLResultStream

Execute phase (table_scan_execute.cpp)
  ├─ Stream rows via MSSQLResultStream::FillChunk()
  ├─ TypeConverter converts TDS values → DuckDB vectors
  └─ Return DataChunks until DONE token
```

## MSSQLResultStream

**Files**: `src/query/mssql_result_stream.cpp`, `src/include/query/mssql_result_stream.hpp`

Streams query results from SQL Server into DuckDB DataChunks.

**State machine**:
- `Initializing` → `Streaming` → `Complete`
- `Initializing` → `Complete` (DML-only batch, no result set)
- `Initializing` → `Streaming` → `Draining` (on cancel) → `Complete`
- `Initializing` → `Streaming` → `Error` (multiple result sets detected)

**Key methods**:

| Method | Purpose |
|---|---|
| `Initialize()` | Send query, wait for COLMETADATA token. Skips non-final DONE tokens (DONE_MORE flag) to support multi-statement batches where intermediate statements don't return results |
| `FillChunk()` | Read rows into DataChunk, return row count. Detects second COLMETADATA token (multiple result sets) and throws a clear error |
| `Cancel()` | Send ATTENTION, drain remaining data |
| `DrainRemainingTokens()` | Drain remaining TDS tokens after error (e.g., multiple result sets). Similar to cancel drain but without ATTENTION signal |
| `SetColumnsToFill()` | Partial column filling (e.g., skip virtual columns) |
| `SetOutputColumnMapping()` | Map SQL result indices to output chunk indices |

### Multi-Statement Batch Support

`mssql_scan()` supports multi-statement SQL batches where intermediate statements don't return result sets. For example:

```sql
-- Create temp table, then query it
FROM mssql_scan('db', 'SELECT * INTO #t FROM dbo.test; SELECT * FROM #t');
```

`Initialize()` handles this by checking the `DONE_MORE` flag on DONE tokens. Non-final DONE tokens (from intermediate DML/DDL statements) are skipped, and the parser continues looking for COLMETADATA from the next result-producing statement.

**Constraint**: Only one statement in the batch may produce a result set. If a second COLMETADATA token is encountered during `FillChunk()`, the system throws a clear error:

```
MSSQL Error: The SQL batch produced multiple result sets.
Only one result-producing statement is allowed per mssql_scan() call.
```

The connection is left in a clean state after this error (remaining tokens are drained).

## INSERT Workflow

INSERT is implemented as a DuckDB `PhysicalOperator` (sink pattern).

### Pipeline

```
DuckDB INSERT plan
  │
  ▼
MSSQLPhysicalInsert (PhysicalOperator)
  ├─ Sink(chunk) → MSSQLInsertExecutor::Execute(chunk)
  │     ├─ MSSQLBatchBuilder::AddRow()
  │     │     └─ MSSQLValueSerializer::Serialize(value) per column
  │     ├─ Batch full? → FlushBatch()
  │     │     ├─ MSSQLInsertStatement::Build() → SQL
  │     │     │   INSERT INTO [schema].[table] ([col1], [col2])
  │     │     │   OUTPUT INSERTED.[col1], ...  -- if RETURNING (… INTO a session table after a 334, #471)
  │     │     │   VALUES (lit1, lit2), (lit3, lit4);
  │     │     └─ ExecuteBatch(sql) via TDS layer
  │     └─ With RETURNING: mssql::ExecuteDmlBatch hands OUTPUT rows to MSSQLReturningParser
  ├─ Finalize() → Flush remaining batch
  └─ GetData() → Return row count or RETURNING chunks
```

### Batching Strategy

- **Max rows per statement**: 1000 (SQL Server VALUES clause limit)
- **Max SQL bytes**: 8MB (configurable via `mssql_insert_max_sql_bytes`)
- **Batch size**: configurable via `mssql_insert_batch_size`

### INSERT with RETURNING (OUTPUT INSERTED)

When `INSERT ... RETURNING` is used, the generated SQL includes an `OUTPUT INSERTED` clause. The response is read by `mssql::ExecuteDmlBatch` (`dml/mssql_dml_execute.hpp`), the one function the row-by-row DML batches and the pushed DML read their response through (spec 080 acceptance 7); it hands each ROW token to `MSSQLReturningParser`, which converts the values with `TypeConverter`.

### INSERT Configuration

```sql
SET mssql_insert_batch_size = 1000;
SET mssql_insert_max_rows_per_statement = 1000;
SET mssql_insert_max_sql_bytes = 8388608;
```

## UPDATE Workflow

UPDATE uses a rowid-based approach: DuckDB scans the table to get rowid values, then the extension generates batch UPDATE statements using a VALUES join pattern.

### Pipeline

```
DuckDB UPDATE plan
  ├─ Scan table → get [rowid, update_col1, update_col2, ...]
  │
  ▼
MSSQLPhysicalUpdate (PhysicalOperator)
  ├─ Sink(chunk)
  │     ├─ ExtractPKFromRowid(rowid_vector) → PK values
  │     ├─ Extract update values from remaining columns
  │     └─ Accumulate in executor
  ├─ Finalize() → FlushBatch()
  │     └─ MSSQLUpdateStatement::Build() → SQL
  │         UPDATE t
  │         SET t.[col1] = v.[col1], t.[col2] = v.[col2]
  │         FROM [schema].[table] AS t
  │         JOIN (VALUES
  │           (pk1, val1, val2),
  │           (pk2, val3, val4)
  │         ) AS v([pk], [col1], [col2])
  │         ON t.[pk] = v.[pk]
  └─ GetData() → Return row count
```

### In a transaction

Batches are sent as the rows arrive, in a transaction too. The optimizer counts an UPDATE (and a DELETE or a staged MERGE) as a sink of its catalog, so the scan feeding it is materialised at init and the pinned connection is idle when the first batch goes out. Each batch on the pinned connection holds the transaction's materialize lock from its send to the end of its response (spec 080 PR 1). Until then the executor deferred every batch to `Finalize()` with all rows buffered.

### Batch Size Calculation

```
effective_batch_size = min(
    mssql_dml_batch_size,
    mssql_dml_max_parameters / params_per_row
)
```

Where `params_per_row = pk_column_count + update_column_count`. This respects SQL Server's ~2100 parameter limit.

## DELETE Workflow

DELETE follows the same pattern as UPDATE but only needs PK values (no update columns).

### Pipeline

```
DuckDB DELETE plan
  ├─ Scan table → get [...filter_cols, rowid]
  │
  ▼
MSSQLPhysicalDelete (PhysicalOperator)
  ├─ Sink(chunk)
  │     ├─ ExtractPKFromRowid(rowid_vector) → PK values
  │     └─ Accumulate in executor
  ├─ Finalize() → FlushBatch()
  │     └─ MSSQLDeleteStatement::Build() → SQL
  │         DELETE t FROM [schema].[table] AS t
  │         JOIN (VALUES
  │           (pk1),
  │           (pk2)
  │         ) AS v([pk])
  │         ON t.[pk] = v.[pk]
  └─ GetData() → Return row count
```

DELETE sends its batches as the rows arrive, as UPDATE does.

## Rowid Extraction

`MSSQLRowidExtractor` (`src/dml/mssql_rowid_extractor.cpp`) converts DuckDB rowid values back to PK values for UPDATE/DELETE.

- **Scalar PK** (single column): rowid is the PK value directly
- **Composite PK** (multiple columns): rowid is a STRUCT with fields matching PK columns in key_ordinal order

`GetPKValueAsString()` converts PK values to T-SQL literals using `MSSQLValueSerializer::Serialize()`.

## mssql_scan Function

`mssql_scan(context_name, query)` executes raw T-SQL and streams results as a DuckDB table function.

```sql
SELECT * FROM mssql_scan('mydb', 'SELECT TOP 10 * FROM users');
```

**Implementation** (`src/mssql_functions.cpp`, spec 075):
1. **Bind**: asks the server for the shape without running the statement — `EXEC sp_describe_first_result_set N'<query>', NULL, 0` — and turns each row's `system_type_name` / `max_length` / `precision` / `scale` into the COLMETADATA the server would send, mapped by the stream's own `TypeConverter::GetDuckDBType` — so the described type is the executed type by construction, and a type the stream refuses (`sql_variant`, a UDT) is refused at bind with the same message as before. With `prepared := true` it sends `sp_prepare` instead: the server compiles once, answers with the statement's COLMETADATA, and the handle is kept for execution (on a pooled connection held from bind to init in autocommit; on the pinned connection in a transaction). A statement the server cannot describe — a batch that reads a `#temp` table it creates, a procedure — falls back to what Bind always did: run it, read COLMETADATA, and register the live stream on the catalog (`MSSQLCatalog::RegisterStream`) for InitGlobal to pick up.
2. **InitGlobal**: runs the query (an `sp_execute` RPC call with the handle and the values when prepared; `sp_prepare` itself stays a batch, run once at bind) and checks the stream's COLMETADATA against the bound types — a shape that changed between bind and execution is an error, never a silent wrong answer. Inside a transaction the rows are drained into a `ColumnDataCollection` under the pinned connection's materialize lock (`MSSQLCatalog::MaterializeMutexFor`: the transaction's own mutex, so transactions of other DuckDB connections never wait for it -- issue #409; the catalog's in autocommit on a pool of one), so the pinned connection is Idle again before the next scan or sink of the plan initializes.
3. **Execute**: `MSSQLResultStream::FillChunk()` streams rows, or the materialised collection is scanned.

A `DESCRIBE` or `EXPLAIN` therefore no longer executes the statement (it did until spec 075: a batch with an INSERT ahead of its SELECT inserted at bind), and a query with a side effect runs once.

### mssql_scan_params

`mssql_scan_params(context_name, statement, {name: value, ...} [, declarations] [, prepared := false])` is `mssql_scan` with parameters. Each STRUCT key becomes `@name`; its declaration is derived from the DuckDB type (`INTEGER` → `int`, `VARCHAR` → `nvarchar(4000)` or `nvarchar(max)` past 4000 bytes, `MSSQL_VARCHAR(20)` → `varchar(20)`, `TIMESTAMP` → `datetime2(6)`, `DECIMAL(10,2)` → `decimal(10,2)`, …) or taken from the caller's list (`'@ts datetime, @c varchar(8)'`, every key declared and every declaration supplied). The call is an `sp_executesql` RPC request (spec 083), the equivalent of:

```sql
EXEC sp_executesql N'SELECT id, name FROM dbo.users WHERE id > @id AND created > @since',
     N'@id int, @since datetime2(6)', @id = 42, @since = '2024-01-02T00:00:00.000000'
```

with the values as typed parameters. The text and declarations are what the server keys its plan on, so every call with the same statement — from any session — reuses one plan, and there is no outer batch to compile per call. A declaration the encoder does not know (`'@g geometry'`) keeps the batch form, `DECLARE @g geometry = N'...'; EXEC sp_executesql ...`. A bare `NULL` (no type), a LIST/STRUCT (table-valued parameters are not supported) and a key that is not a T-SQL identifier are refused at bind with the fix named.

### mssql_scan_unsafe / mssql_scan_params_unsafe

`mssql_scan_unsafe(context, query, columns := {...})` and `mssql_scan_params_unsafe(context, statement, params [, declarations], columns := {...})` (spec 081) skip step 1: Bind takes `columns` (a STRUCT of type names, parsed by `TransformStringToLogicalType`, so the `MSSQL_VARCHAR` / `MSSQL_NVARCHAR` labels work) as the shape and touches no connection; `trusted_function` on the bind data says so. A type `TypeConverter` never produces and `ColumnTypeFits` never reads into is refused there (`StreamCanProduce`). InitGlobal runs the batch as for `mssql_scan` and checks the stream with `StreamFitsTrustedShape`: the column count, then per column `ColumnTypeFits(stream type, declared, stream column is datetime2)` -- the predicate `column_types` is held to against a describe, here held against the stream. A mismatch names the statement (its first 200 characters) and clears the catalog's describe cache. `MSSQLOptimizer` counts both as raw scans of their catalog, so a catalog scan beside one in a transaction materialises. `MSSQLCatalog::VehicleFor` uses them for a pushed statement whose `WrittenQuery::column_types` has no INVALID entry.

## mssql_exec Function

`mssql_exec(context, sql)` executes a T-SQL statement and returns the affected row count.

```sql
SELECT mssql_exec('mydb', 'DELETE FROM users WHERE id = 1');
-- Returns: 1
```

**Implementation**:
1. Acquire connection from pool
2. Execute SQL_BATCH
3. Parse response for DONE token with DONE_COUNT flag
4. Return row count (0 for DDL/SELECT)

`mssql_exec_params(context, statement, params [, declarations])` takes the same parameter contract as `mssql_scan_params` and makes one `sp_executesql` RPC call per row, so a statement executed for many rows compiles once on the server:

```sql
SELECT mssql_exec_params('mydb', 'UPDATE dbo.users SET name = @n WHERE id = @id', {'n': name, 'id': id})
FROM changes;
```

## DML Configuration Summary

| Setting | Default | Applies To |
|---|---|---|
| `mssql_insert_batch_size` | 1000 | INSERT row batching |
| `mssql_insert_max_rows_per_statement` | 1000 | INSERT VALUES clause limit |
| `mssql_insert_max_sql_bytes` | 8MB | INSERT SQL size limit |
| `mssql_insert_use_returning_output` | true | Deprecated, no effect: an INSERT … RETURNING always uses OUTPUT (removed in the next release) |
| `mssql_dml_batch_size` | 500 | UPDATE/DELETE row batching |
| `mssql_dml_max_parameters` | 2000 | UPDATE/DELETE parameter limit |

## Key Design Decisions

1. **VALUES join pattern** for UPDATE/DELETE: efficient batch matching without temp tables
2. **Multi-row VALUES** for INSERT: reduces round-trips to SQL Server
3. **Deferred execution in transactions**: avoids conflict with pinned connection streaming state
4. **Partial filter pushdown**: maximizes server-side filtering while maintaining correctness
5. **LIKE pattern encoding**: uses SQL Server's bracket escaping syntax (`[%]`, `[_]`, `[[]`)
6. **Multi-statement batch support**: `Initialize()` skips non-final DONE tokens to reach COLMETADATA from later statements
7. **Single result set enforcement**: `FillChunk()` detects second COLMETADATA and throws clear error instead of crashing
