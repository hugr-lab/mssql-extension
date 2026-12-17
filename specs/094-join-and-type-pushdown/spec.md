# Spec 094: pushdown for joins and the new types

Status: draft, 2026-11-24, revised 2026-11-26 on the third review of #622 (D0, the superset mechanism; float32
only; the TOP N path's parameters; the EMPTY / degenerate spatial constants; off switches) and 2026-11-28 on
the fourth (P0 without D0, an optional wrapper anywhere in a conjunction, #642 merged, D0's allow-list, a distance
as an approximate value, NULL shapes). DQ-1 and DQ-2
were decided by the owner on 2026-11-24 for cosine, revisited after X1b (euclidean and dot are not exact
either) and confirmed for all three on 2026-12-10, with X1c / X1d measured (`measured/X1c-X1d.md`): the guard,
the server's order with no UNION ALL, and P1 split into P1a and P1b (below). DQ-2's 079 path (no TopN: the
server's order and values) is the owner's of 2026-11-25. DQ-3 was decided on 2026-12-17: the envelope form only, no index (D3); the same day the owner split P2 -- a scan's spatial filter as that superset (P2a), the 079 writer's `ST_*` as the server's native methods (P2b, DQ-1's kind of recorded difference). From #515 (the umbrella): its runtime join filters (level 0),
the vector pushdown (#363) and the spatial items, with the owner's direction of 2026-11-20 ("research
what can be pushed, and filter hints such as a bbox to help spatial joins"). Measured: `measured/X1-X3.md`
and `measured/X1b-X3b.md` (SQL Server 2025, a throwaway container) and `research/duckdb-side.md` (DuckDB at
the pin, `4569c0a1eeb`).

The rule every decision below keeps:
- **A filter pushed into a scan is DuckDB's answer or a superset of it**, and DuckDB re-checks it. A
  narrower one loses rows silently, because the rows it drops never reach the re-check. A superset is
  its own kind of encoded filter (D0), never one taken as exact. The one exception is under an `optional` /
  `selectivity_optional` wrapper, a join's filter that the join re-checks on every row: there a plain
  comparison may be wider than the filter it stands for, with no D0 (D1's dense bounds, P0).
- **A value or a condition in a statement pushed whole** (079's writer) has no re-check, so it must be
  DuckDB's.

The one exception is DQ-1: a vector distance as a result column and as a kNN's ORDER BY key differs from
DuckDB's in its last bits, recorded.

## Why

- A join of a DuckDB / Parquet / DuckLake table with an SQL Server table goes through the catalog scan,
  which drops the keys DuckDB hands it: with 3 or 40 build keys the scan streams all 150k rows; only a
  one-key join reaches the server (#515, measured 2026-10-23).
- `ORDER BY array_cosine_distance(v, [0.1, 0.2, …]::FLOAT[n]) LIMIT k`, with a constant q, reads the whole table into DuckDB; SQL Server 2025
  answers the same kNN from `TOP (k) … ORDER BY VECTOR_DISTANCE(…)`.
- A spatial filter or join reads the whole table: only `IS NULL` of a spatial column is pushed.

## Scope

In:
- P0: level-0 join filters;
- P1: vector distances of float32 columns (ORDER BY … LIMIT, projections, conditions);
- P2: spatial predicates with a constant (`geometry`, and `geography` in its planar form);
- P3: a bbox hint for spatial joins;
- P4: spatial functions in the 079 writer, where the server's answer is DuckDB's.

Out: `VECTOR_SEARCH` (a DiskANN index: no DuckDB query shape; an `mssql_vector_search` table function,
its own task if wanted); more than 50 join keys (`mssql_keyed_scan` via `#keys`, its own spec after P0
is measured); the server's geodesic geography methods (X3b: not DuckDB's answer; geography is pushed in
DuckDB's planar form, D3); any DuckDB patch.

## Decisions

### D0 (P1, P2, P3): a superset is its own kind of encoded filter (review of #622, N1)

Today encoding a filter is erasing it. `ComplexFilterPushdown` (`table_scan_pushdown.cpp`) moves every
expression `FilterEncoder` renders into `encoded_conditions` and removes it from the plan. Other callers
also take an encoded filter as exact:
- `MSSQLPushdownExpression`: DuckDB then makes the predicate a TableFilter and never checks it again;
- the staged MERGE's `ON` / `WHEN` conditions (`FilterEncoder::EncodeSearchCondition`);
- `BuildWhereClause` at init, for the TableFilters, the dynamic ones a join pushes included.

So the "superset, re-checked by DuckDB" rule needs a mechanism of its own. It is relied on by D2's
distance conditions, D3's spatial predicates and D4's hint.

D1's `LookupRange` bounds (P0) do not need it (fourth review of #622). They are rendered only under an
optional wrapper, a join's filter that the join re-checks on every row. There a plain comparison may be wider
than the filter it stands for and lose nothing: DuckDB evaluates `optional` as all-true and may skip
`selectivity_optional`. So P0 renders them as ordinary comparisons, with no superset kind, and lands before D0.

- **A third encode result, `superset`,** next to exact and refused. Only the D2 / D3 arms return it.
- **How it combines** (`FilterEncoder`'s arms; today a partial AND already returns its rendered part
  with `supported = false`, and every caller drops it):
  - an AND of exact and superset children is a superset;
  - an OR with a superset child is a superset (an OR with a refused child stays refused);
  - **only AND and OR propagate a superset; every other parent refuses it** (an allow-list, fourth review of
    #622). That covers NOT (NOT of a superset is narrower and loses rows), a CASE, a comparison of a boolean,
    `IS NULL`, `IS DISTINCT FROM`, a cast to boolean and any function over the predicate;
  - the partial-AND shape stays as it is: refused for the expression paths, its conjuncts taken one by
    one where the caller splits them.
- **Where a superset is rendered:**
  - **In `ComplexFilterPushdown`, the expression stays in the plan,** so DuckDB applies it again.
    DuckDB calls `ComplexFilterPushdown` more than once per scan, each time with the filters left.
    Since #623 the extension appends each pass to `complex_filter_where_clause` instead of replacing it.
    Supersets therefore go in a bind-data slot of their own (`superset_where_clause` and its parameters),
    de-duplicated by the bound expression (`Expression::Equals`), not by its rendered text, whose `@pN`
    renumber between passes, so a second pass does not add them again. The slot is serialised with
    the rest of the bind data, as `complex_filter_where_clause` is (load-bearing, `table_scan.cpp`).
    - The cardinality callback's `DEFAULT_SELECTIVITY` is not applied to that slot, because DuckDB
      applies its own selectivity to the kept filter.
  - **In `BuildWhereClause`** (the TableFilter path), only under an `optional` /
    `selectivity_optional` wrapper, **wherever it sits in a conjunction**: a column's static filter and the
    join's arrive as one `AND(static, optional(…))` (D1), whose root is the AND. The wrapped part is a join's
    filter (D4's hint), which the join re-checks. A superset anywhere else there is unhandled and armed in the
    client-side net.
    - A P3 test puts a static filter and D4's hint on one column.
- **Every caller that takes a result as exact treats a superset as refused:**
  - `MSSQLPushdownExpression` answers no, so a superset never becomes a mandatory TableFilter;
  - the staged MERGE refuses the condition by name.
- **Consequence:** a superset kept by `ComplexFilterPushdown` stays in the plan as a filter above the Get.
  - That already blocks TOP N: `FindMSSQLScan` matches only `[Projection ->] Get`.
  - It already fails the keyless-DML check (`KeylessPlanRefusal`: "selected on the client").
  - `ScanHasClientSideFilters` reads only `table_filters`, where no mandatory superset can be, so neither
    check needs a change.
  - So `WHERE <distance or spatial predicate> … ORDER BY … LIMIT k` never pushes TOP. A kNN with a
    distance condition is pushed as a filter only.
- **Tests (P1 and P2 each):**
  - the predicate as a MERGE condition (refused) and in a keyless DELETE (refused);
  - a materialised CTE read twice, whose scan's pushdown runs twice (the superset is sent once);
  - EXPLAIN shows the kept filter above the scan;
  - NOT over the predicate, and an OR with an unencodable child: not pushed.
- **It lands with whichever of P1 / P2 goes first;** the other builds on it.
- **As built (P1a).** `ExpressionEncodeResult::superset`; `ExpressionEncodeContext::allow_superset` (not
  inherited; AND / OR hand it to their children) and `FilterEncoder::EncodeExpression`'s refusal without it.
  The scan's slot is `superset_where_clause` with `superset_expressions` (serialised, 111 / 112), its
  parameters in the complex clause's set. The de-duplication misses when DuckDB rewrites a kept expression
  between passes (`0.5 > d` into `d < 0.5`, a BETWEEN split): the superset is then sent twice, sound but
  redundant. A keyless DELETE over a vector column is refused before any filter (a vector is never a row
  key), so that test is a DELETE over a keyed table, which deletes exactly DuckDB's rows.

### D1 (P0): DuckDB's join filters rendered, never a narrower answer

What a hash join pushes into the probe scan at the pin (`JoinFilterPushdownInfo::FinalizeFilters`,
research Q1, `physical_hash_join.cpp`): min == max as a plain comparison; an IN list (an equality, 1 < build
rows ≤ `dynamic_or_filter_threshold`, 50, and the values neither holding a NULL nor a dense integer range:
`PushInFilter`, `FilterCombiner::IsDenseRange`) wrapped `__internal_tablefilter_optional`; a prefix-range
filter when the key's span is small (then no min/max for the key); min/max (only with no IN and no prefix
range) wrapped `optional` (equality joins) or `selectivity_optional`; a bloom filter, deferred,
`selectivity_optional`. The build side always finishes
before the probe Get's `init_global`, where the catalog scan sends its SQL (the pipeline schedule; the
scan keeps `INITIALIZE_ON_EXECUTE`).

- FilterEncoder unwraps the two optional wrappers (`ExpressionFilter::GetOptionalFilterChild`, already
  used in `mssql_entry_name_filter.cpp`) in its BOUND_FUNCTION arm and renders the child through the
  existing encoder: the per-type rules (datetime ticks, the truncated reads, parameters typed from the
  column) apply as to a written filter.
- An IN list on any type the encoder takes: it can only widen the result, and the join re-checks every
  match. A `>=` / `<=` bound only where `OrdersLikeDuckDB()` holds.
- **A non-equality filter from a join is rendered only where `OrdersLikeDuckDB()` holds,** wrapped or
  not (review of #622). `FilterEncoder` renders `<` / `<=` / `>` / `>=` for any column that is not
  `comparison_differs` or one of #642's types (`ServerComparesLike`, below). `OrdersLikeDuckDB()`
  excludes more than strings under a non-binary collation: uniqueidentifier, binary / varbinary and
  datetime2(7) as well.
  - The unwrapped min == max filter a range join pushes is such a filter.
  - The static case, a written `WHERE`, was #639: uniqueidentifier ranges and binary comparisons returned
    other rows than DuckDB, and DML on a keyless table touched extra rows. #642 (merged 2026-11-27) fixed
    it in `FilterEncoder` itself (`ServerComparesLike`):
    - a uniqueidentifier sends equality only, and its ranges run in DuckDB;
    - a binary's comparisons are length-pinned, the lengths deciding a tie.

    A join's filter goes through the same arms, so for those two types the join gate adds nothing. It is
    left with the strings under a non-binary collation and `datetime2(7)`.
  - X6's uniqueidentifier and binary cases are now regression tests of #642. If X6 shows rows lost on the
    remaining types today, that is shipped code and gets its own issue ahead of P0.
- Anything the encoder does not take (bloom, prefix range, a string range, an IN of an unencodable
  type) is dropped, never armed client-side. Dropping is correct for both wrappers: DuckDB evaluates
  `optional` as all-true, and `selectivity_optional` it may skip itself.
- **The drop works per conjunct.** `GetFinalTableFilters` puts a column's static filter and the join's
  dynamic one into one ExpressionFilter, `AND(static, optional(…))` (`physical_table_scan.cpp`,
  `table_filter_set.cpp`).
  - The encoder does not unwrap `optional` today. So that AND comes back partial (`supported = false`),
    and `Encode` arms the whole AND client-side.
  - That is likely a shipped loss of pushdown, read from the code and not run: a written
    `WHERE t.id > 100` on a join key stops reaching the server once the join pushes min/max. X6 measures
    it, and a confirmed loss gets its own issue.
  - In P0 an AND whose only refused children are optional is fully supported: its required children are
    rendered and its optional ones dropped. A test covers a static filter and a join filter on one column.
- **Dense keys.** A build of consecutive integers (3 or 40 ids, a `range(n)`), or one holding a NULL (a
  RIGHT join keeps them), gets no IN list.
  - **When the prefix-range filter is chosen.** `CanUsePrefixRangeFilter` (`physical_hash_join.cpp`)
    needs three things: a small span, exactly one equality condition, and a build-to-probe ratio of at
    most 1.0, taken from the probe's estimated cardinality. Then there is no min/max, so nothing the
    encoder takes, and the probe scan streams the whole table.
  - **Otherwise** -- a view, an unknown count, `mssql_enable_statistics = false` (no estimate), or a
    composite key -- the dense keys fall through to the optional min/max, which the encoder takes.
    P0's tests pin which branch each case exercises, with one test per branch and a two-key case.
  - **The bounds.** `PrefixRangeFilter` has no accessor for them, but `LookupRange(lo, hi)` answers
    `FILTER_ALWAYS_FALSE` when no key can lie in `[lo, hi]`. A binary search over the key type's range
    (about 64 calls a bound) gives a lower and an upper bound, rendered where `OrdersLikeDuckDB()` holds. They
    are plain comparisons under the optional wrapper, which the join re-checks, not a D0 superset.
  - **The key type.** `LookupRange` reads its values as the filter's key type, which is the build-side
    condition's type. After an integral cast that type can be wider than the column. So the probes are
    built in that key type, and the bounds are clamped to the column's range before they are rendered.
  - Taken once X6 shows `LookupRange` never answers false for a range holding a key; else the gap is
    documented. A pin bump re-runs X6.
- An IN list stays literal (spec 076: IN lists are not parameters), so each key set compiles a plan of
  its own.
- **The range join's filter (research Q1).** The unwrapped min == max comparison a range join (NLJ,
  IEJoin, PWMJ) pushes -- `s < 'b'` from a one-row build -- is rendered today like a user's filter. On a
  key that does not order like DuckDB (above), a row the join matches can be dropped.
  - P0 renders a non-equality filter from a join (`input.op` tells static from dynamic) only where
    `OrdersLikeDuckDB()` holds, whatever X6 shows. X6 measures the rows lost today.

#### D1 as built (P0, 2026-12-09; measured in `measured/X6.md`)

X6 ran first. Its range-join loss was shipped code and was fixed ahead of P0 (#758, #759), which also split the
scan's filters by the operator: `BuildWhereClause` encodes the query's own (`op.table_filters`) as before and a
join's (`op.dynamic_filters`) apart, through `FilterEncoder::EncodeJoinFilters` (`join_filter_encoder.cpp`). So
the per-conjunct AND handling above is not needed: a join's filter never reaches `Encode`, and what it cannot send
is dropped, never armed client-side. Per column, under `mssql_join_filter_pushdown` (GLOBAL, default true):
- `optional` / `selectivity_optional` unwrapped; an AND keeps the conjuncts it can send, an OR all or none; a
  bloom filter and any unknown shape dropped;
- an equality and an IN list as a written filter is sent (the server's answer only wider: a CI collation, trailing
  spaces; or exact by #642's arms). The IN list's values are parameters (spec 083's RPC);
- a range as written where the column orders as DuckDB's or is a binary (`SendsJoinRange`, #639's length-pinned
  form);
- **a string's range as its UTF-8 bytes** (where the server has the _UTF8 collations: 2019+, Azure SQL Database /
  Managed Instance, Fabric; `DmlCapabilities::utf8_collations`): `CAST(CAST(CAST(col AS nvarchar(n)) COLLATE
  Latin1_General_100_BIN2_UTF8 AS varchar(3n)) AS varbinary(3n))`, a `char(n)` trimmed first, the bound made
  non-strict (varbinary pads with zero bytes) and declared `varbinary(8000)`. Not sargable, so it costs a scan;
  sized rather than `(max)`, which cost the server three times the CPU. This replaces "a string range ... dropped"
  above: the join re-checks, so a superset in DuckDB's order is enough;
- **a datetime2(7) read as TIMESTAMP_NS**: the bound moved outward onto the 100 ns step and made non-strict (a
  parameter would round a bound between two steps to the nearer one); ±infinity dropped (rounded, it would
  wrap: the first review found `-infinity` sent as 2262-04-11 and every row lost);
- **an equality / IN on a string whose constant holds U+FFFD dropped**: the reader decodes an nvarchar's lone
  surrogate as U+FFFD, and under a _100_ / BIN2 / _SC collation the server does not take the stored value as
  equal to it (measured on 2025: `N'a' + NCHAR(0xD800) + N'b' = N'a' + NCHAR(0xFFFD) + N'b'` is false there,
  true under SQL_ and the 80-version collations, where the surrogate is ignorable). The UTF-8 range form needs
  no such care: the server converts the surrogate to U+FFFD too;
- **a prefix range over an integer key**: its lowest and highest key by `LookupRange`, clamped to the column; the
  probe may be the column under a lossless integer cast (`CAST(k AS BIGINT)` for BIGINT build keys), which the
  first build of P0 missed.

`false` restores #758's rule: a one-value build's comparison only, where `SendsJoinRange` holds.

**The cost of a filter that cuts little.** Measured (X6.md): 13-23x faster when the filter is selective, up to
2x slower when it keeps nearly every row (100 keys spread over the whole column, a string range keeping all of
them), because any `WHERE` turns the server's serial trivial scan into a parallel plan that hands rows over more
slowly (`MAXDOP 1`: 0.38 s against 0.34 s with no `WHERE`; DOP 12: 0.63 s). The extension cannot tell the two
apart: it reads no column statistics. The owner's decision (2026-12-09): every filter is sent by default; the
setting turns it off, an index on the key column is the server's answer, and a join of two tables of one catalog
goes whole through the remote-pushdown rewriter, with no join filter.

### D2 (P1): vector distances by VECTOR_DISTANCE (SQL Server 2025)

**Measured** on random float32 vectors (X1b: 2000 of 384 and of 1536 dimensions, three runs). X1's vectors
were multiples of 1/64, which made every sum exact and so hid the summation order.

The numbers below are **this data's**, not properties of the functions. The components are iid uniform
in [-1, 1], so every vector is nearly orthogonal to q and the distances concentrate. Normalised or
clustered embeddings and near-duplicates, where a top-k boundary is contested, are not represented. The
equal top-10 / top-100 sets come from two unseeded runs of 2000 rows on one CPU pairing. No decision
rests on these maxima: the bounds below are a priori, and the TopN is kept. X8 uses real embeddings and
reports the top-k overlap.

| DuckDB | SQL Server | values |
|---|---|---|
| `array_distance(v, q)` | `VECTOR_DISTANCE('euclidean', v, q)` | 12-26% bit-equal; max relative error 1.1e-6 (5-9 float32 ulps) |
| `array_negative_inner_product(v, q)` | `VECTOR_DISTANCE('dot', v, q)` | 3-9% bit-equal; max absolute error 1.1e-5 (384) and 5.7e-5 (1536), about 15-30 ulps at the typical magnitudes, with no relative bound near 0 |
| `array_cosine_distance(v, q)` | `VECTOR_DISTANCE('cosine', v, q)` | 79-82% bit-equal (values near 1.0, where an ulp is coarse); max absolute error 1.2e-7 |

**Order.** The rows ordered by a distance disagree only between distances that close: 0-32 rank
disagreements of 2000, the most for euclidean at 1536 dimensions. The top-10 and top-100 sets were the same in
the two runs that measured them.

**Types and edge cases.**
- The server returns `float`, a float32 widened in every row (X1b); DuckDB returns `FLOAT`.
  - `column_types` cannot narrow it today: `ColumnTypeFits` (`mssql_functions.cpp`) refuses a described
    `float` (DOUBLE) read as FLOAT, in the unsafe vehicle too (review of #622, N5).
  - So the T-SQL sends `CAST(VECTOR_DISTANCE(…) AS real)`, and the column describes as `real` = FLOAT.
    On X1b's data every value was a widened float32, which the cast keeps exactly. Where the server
    computes wider, the cast is one more rounding (half a float32 ulp), within DQ-1's last bits. This is
    P1 work, with a test that a distance column types as FLOAT on both paths.
  - T-SQL `float` holds no infinity: a huge-component vector's distance is an error or an unknown on the
    server, where DuckDB answers inf. X1c covers it.
- **float32 columns only.** The catalog reads `vector(n, float16)` as `FLOAT[n]` too
  (`mssql_column_info.cpp`), and the server refuses to assign a float32 vector to a float16 one (42238,
  measured in the MERGE rewrite). So `VECTOR_DISTANCE(…, v16, CAST(@q AS vector(n)))` may fail (not
  run), and a q cast to float16 moves by about 1e-3 relative, which breaks the float32 bounds below and
  DQ-1's "last bits".
  - A float16 column is not pushed until X1d measures it and gives it a rule of its own.
- Cosine distance lies in [0, 2] (2 for opposite vectors). A zero vector: NaN in DuckDB (the largest
  value in its order, `NaN > 2` is true) and 1.0 on the server.
- NULL sorts first on the server and last in DuckDB, ascending or descending.
- `VECTOR_NORM(v, 'norm2')` tells a zero vector on the server.

- **What is pushed.** A distance of a float32 `vector(n)` column and a constant `FLOAT[n]`, or of two
  columns of one table. A binder-cast `CAST(v AS DOUBLE[n])` against a `DOUBLE[]` constant is refused:
  its result is DOUBLE, and DQ-1's "last bits" no longer applies. It is pushed in three places:
  - as a result column;
  - as an ORDER BY key, with `TOP`;
  - as a condition, in the catalog scan only (below).
  
  `array_inner_product` is pushed as `-VECTOR_DISTANCE('dot', …)`.
- **Only where DuckDB reads the stored floats (review of #770).** A session without VECTORSUPPORT reads a
  float32 vector as JSON text of 8 significant digits, about 1.5 % of its elements one ulp from the stored
  value (spec 093 V2), and the bounds below cover two computations over the same float32 values only. So no
  distance is pushed, condition or kNN, on a catalog whose logins were not all granted the feature, or before
  any login (`MSSQLCatalog::ReadsVectorBytes`, seen by the factory every login goes through;
  `VectorDistancePushdown`, the scan's and the TOP N path's one predicate). P1b's writer must ask it too.
  The answer is read when the plan is made and the scan's connection is taken at init: a login in between
  that is not granted the feature (one catalog's logins differ only if the address leads to another server
  build, an availability-group failover, say) would still run a plan that pushed. Accepted, not checked again
  at init: a server with `vector(n)` columns is 2025, which grants it.
- **How q travels (measured X1c, built in P1a).**
  - Not as varbinary: SQL Server converts neither way between `varbinary` and `vector` (529), from a
    literal, a variable or an `sp_executesql` parameter alike.
  - A typed `@q vector(n)` parameter (owner, 2026-12-10): VECTORTYPE (0xF5), the header-and-elements bytes
    the reader decodes and the bulk wire writes, on a session the server acknowledged VECTORSUPPORT on; its
    JSON text as `nvarchar` otherwise, which the server converts to the declared type exactly (2000 of 2000
    distances bit-equal, subnormals and a negative zero kept). `tds::Request::rpc_body_vector`, picked per
    session by `Request::BodyFor`. float16 always as text (the server acknowledges version 1). The server
    CPU of the two forms is alike (3.49 against 3.57 ms per kNN over 2000 rows of 1536); the bytes, 6 KB
    against 37 KB.
  - The TOP N path's parameters are numbered in the scan's complex-clause set at the optimizer (after the
    filters' and before the simple filters' of init), and serialised with it; the TopN is kept over
    `TOP (k)` (DQ-2).
- **A prepared kNN is pushed** (measured in P1a; review of #622, N6 expected otherwise). DuckDB plans a
  prepared statement at EXECUTE with the value bound, so the scan's filter and TOP N arms see a constant:
  `vector_pushdown.test` and `vector_knn.test` pin it, the latter executing one prepared kNN with two q.
  The 079 writer's `$n` parameters: not pushed whole, the scan path takes them (P1b, as built below).
- **The guard (measured X1c; owner, 2026-12-10).** The server computes in float32 too, but outside the
  normal range it is not DuckDB: an overflowing euclidean or dot is error 8115 (DuckDB: inf); a cosine whose
  norms overflow or underflow is 1.0 or 0.0 (DuckDB rescales and answers exactly); a zero vector's cosine is
  1.0 (DuckDB: NaN); `VECTOR_NORM(v, 'norm2')` can fail with 8115 too. `VECTOR_NORM(v, 'norminf')` never
  fails, so a row is left to the server only where its largest magnitude lies in a range
  (`VectorGuardFor`, `pushdown/mssql_vector_distance`) inside which every float32 square, product and sum
  stays within 2^-120 .. 2^120: cosine 2^-30 .. 2^30 / sqrt(n) (a zero vector falls below); euclidean up to
  2^60 / sqrt(n) - |q|inf (2^59 / sqrt(n) between two columns); dot up to 2^60 / sqrt(n). A constant outside
  its range is not pushed. Outside the range, without the distance being computed (a CASE, which the server
  evaluates in order; AND / OR it does not promise to short-circuit):
  - **a condition** keeps the row: `CASE WHEN v IS NULL THEN 0 WHEN NOT (<range>) THEN 1 WHEN <widened
    comparison> THEN 1 ELSE 0 END = 1`, a superset DuckDB applies again;
  - **an ORDER BY** puts the row after every row with a distance, in either direction, and NULL where the
    query says: the server's order, no UNION ALL (owner). Such a row does not reach `TOP (k)` unless fewer
    rows with a distance exist; `vector_knn.test` pins a q whose own DuckDB top 2 are such rows;
  - **a result column** (the 079 writer, P1b) gets its value from DuckDB, over a hidden copy of the vector.
  - **Only ordered comparisons are pushed as a condition:** `<`, `<=`, `>`, `>=`, and BETWEEN as two of
    them. `=` and `<>` never are: `<> 1.0` is true for DuckDB's NaN and false for the server's 1.0, and no
    superset form exists for them. DuckDB's own rewriter turns `NOT (d < r)` into `d >= r` (the same rows in
    its order, NaN its largest value), which is pushed as such.
- **A condition (`array_distance(v, q) < r`) is a superset in the catalog scan (D0), never consumed.** The
  threshold is widened by an a-priori float32 rounding bound, doubled for the two implementations, with
  γ_k = k·2^-24 / (1 - k·2^-24) and n the dimension:
  - euclidean: on the squared distance, absolute 2γ_(n+2)·(‖v‖ + ‖q‖)². This holds however the server
    sums: by differences, or as ‖v‖² + ‖q‖² − 2v·q. A relative bound would fail near zero distance for
    the second form, which is exactly near-duplicates and small-r conditions. X1c includes near-duplicate
    rows;
  - dot: absolute 2γ_(n+1)·‖v‖·‖q‖ (Cauchy-Schwarz bounds the sum of |products|);
  - cosine: absolute 4γ_(n+3) (4γ_(n+2), the first figure, left half an ulp short of the two formulas dot /
    sqrt(nl · nr) and dot / (sqrt(nl) · sqrt(nr)): review of P1a).

  As built (P1a): ‖v‖ of a column is bounded by sqrt(n) · `VECTOR_NORM(v, 'norminf')`, exact on the server and
  never failing (its norm2 can overflow, and may underflow, which would shrink the bound); each bound carries
  an absolute term for products and squares below the normal range (6n · 2^-149), and the threshold of a
  euclidean condition is compared on the squares with each side's float32 square root undone; a bound that
  is not finite is not sent. At 1536 dimensions the bounds are 1.8e-4·(‖v‖ + ‖q‖)², 1.8e-4·‖v‖·‖q‖ and
  3.7e-4: X1c measured at most 0.02 of them on random, near-duplicate and near-parallel vectors of 384 and
  1536 dimensions. In a statement pushed whole a distance condition is vetoed: there is no re-check.
- **Where.**
  - The catalog-scan TOP N path (`MSSQLOptimizer::TryPushTopN`: a two-argument key over the column and a
    constant). It is behind `mssql_order_pushdown`, which is opt-in. A distance condition on the same
    scan keeps TOP off (D0).
  - The catalog scan's filters.
  - The 079 writer's vocabulary (the default path), for result columns and ORDER BY keys.
- **DQ-1 (owner, 2026-11-24, for cosine; extended to euclidean and dot after X1b, confirmed 2026-12-10): a
  distance is pushed as a result column and a kNN's ORDER BY key**, though it differs in its
  last bits. Under the floating-point aggregates' rule (recorded, vetoed in a condition / ORDER BY) a
  distance would never be pushed in a kNN, the case it is for.
  - The difference is recorded in `docs/type-mapping.md`.
  - A kNN's membership can change only where two distances at its boundary are within the a-priori bounds
    above (the γ terms). X1b's measured maxima only illustrate them on its data.
- **DQ-2, revisited after X1b (owner, confirmed 2026-12-10; was: TopN removed for euclidean / dot).** With ORDER BY …
  LIMIT k pushed, DuckDB's TopN is kept for all three, over `TOP (k)`: DuckDB orders the k rows the
  server chose by its own floats. The server's order is not DuckDB's (X1b: up to 32 rank disagreements
  in 2000).
  - That is the catalog scan's TOP N path. In the 079 writer (a statement pushed whole) there is no
    TopN: the rows come in the server's order with the server's distances, so the result is ordered by
    the values it returns (owner, 2026-11-25). The writer's veto of an approximate ORDER BY key is lifted
    for a distance by DQ-1.
- **A distance is an `approximate` value in the 079 writer** (fourth review of #622). So its existing vetoes
  apply unchanged:
  - a pushed DML's SET / INSERT value (`mssql_node_writer_dml.cpp`);
  - DISTINCT, GROUP BY and set operations;
  - a predicate.

  DQ-1 lifts the veto for two places only: the top-level ORDER BY key and a result column. It follows that:
  - **A window's `ORDER BY distance`** (a kNN per group through QUALIFY) stays vetoed, and DuckDB runs the
    window.
  - **Cosine's NULL-plus-hidden-bit result** (restored over the vehicle) cannot be built inside a pushed
    `INSERT … SELECT`, which has no vehicle projection. There the approximate veto keeps the distance off
    the server.
- **As built (P1b, 2026-12-11).** `mssql_node_writer_vectors.cpp`; the SQL of the guard, the distance and the ORDER BY
  terms shared with the scan's TOP N (`BuildVectorDistanceSql`, `VectorDistanceOrderTerms`).
  - The gate: `SQLWriterOptions::vector_distances`, the scan's answer (`mssql_vector_pushdown` and
    `ReadsVectorBytes`), set by the catalog for a SELECT, read per rewrite.
  - Where: the statement's own node only (no `cte_parent_` / `outer_`, not under QUALIFY, not in an aggregate's
    argument or a predicate), as a whole select-list item or an ORDER BY key -- by its expression, a result column's
    name or position. An operand of anything (`1 - array_cosine_distance(…)`, owner 2026-12-11: whole items only)
    is vetoed by name in `WriteFunctionValue`. A nested part with a distance as a result column is refused by
    `value_divergence` (its values would feed DuckDB), so the restore never has to cross a node; one ordered by a
    distance only (a kNN feeding `IN`) goes as its own statement, its k rows the server's (DQ-2).
  - The constant: the rewriter leaves `[0.5, …]::FLOAT[n]` as `CAST(array_value(CAST(0.5 AS FLOAT), …) AS FLOAT[n])`;
    each element is cast to FLOAT as DuckDB casts it (`Literal::ToValue`, then the cast), any other form vetoed (a
    `DOUBLE[n]`, an expression, a `$n`). q is a `vector(n)` parameter, the guard's ends `float` ones.
  - A result column: `CASE WHEN <guard> THEN CAST(<distance> AS real) END`, typed FLOAT on both paths; after every
    result column, per vector argument, `CASE WHEN NOT (<guard>) THEN <its read> END AS [__mssql_vector_<i>]` (a
    float32 vector streams its bytes under the gate, so a hidden vector is DuckDB's exact value). `VehicleFor`'s
    projection computes `CASE WHEN <hidden> IS NOT NULL [AND …] THEN <the query's call over them> ELSE <column> END`
    and leaves the hidden columns out (`WrittenQuery::restored`, `visible_columns`).
  - An ORDER BY key: `VectorDistanceOrderTerms`, the server's order with or without a LIMIT (owner, 2026-12-11), no
    TopN and no sort in DuckDB above the vehicle. The ORDER BY rule never takes the key to DuckDB.
  - The gain: a select list with a distance gains over the scan (`PushesMoreThanScan`), a float a row against the
    vector.
  - The cost is the guard (X8: `VECTOR_NORM(v, 'norminf')` 2.5 times the distance, evaluated where used, a
    `CROSS APPLY` inlined again). A distance result column orders by its name, and a kNN whose one ORDER BY key is
    one computes its hidden vectors over its k rows (`WriteKnnOverTop`: `TOP (k)` inside, the CASE and the order
    over `[__mssql_knn]`): on a par with the scan's TOP N.
  - **The `$n` question:** the writer has no form for a parameter, so a prepared kNN is not pushed whole; the scan
    path takes it, which sees the value bound (with `mssql_order_pushdown`, its TOP N). Pinned in
    `vector_writer.test`.
  - `vector_knn.test` attaches with `remote_pushdown false`: the writer now takes its statements first.

### D3 (P2): spatial predicates with a constant, a superset DuckDB re-checks

**Measured** (X2: 100k points and other shapes, a GEOMETRY_AUTO_GRID index; X2b, X3b).

*The spatial index:*
- Used by `g.STIntersects(@c) = 1` (either operand order), `STWithin`, `STDistance(@c) <= d`,
  `g.Filter(@c) = 1` (an index-only superset of the server's STIntersects) and
  `g.STIntersects(@c1.STUnion(@c2)) = 1`.
- Not used by an OR with anything, nor by `g.STEnvelope().STIntersects(@c)`, nor under a `CASE`.

*An invalid geometry (a bow tie):*
- It fails every exact method, `STEnvelope` included -- error 6522 / 24144, the statement ended -- when it
  is a candidate. `STIsValid()` does not fail.
- A row the index drops is never evaluated.

*`&&` (bbox meets bbox):*
- It is `g.STEnvelope().STIntersects(@c.STEnvelope())`: 441 / 441 against DuckDB on a diagonal line's box
  (X2b).
- Against the constant itself the form is narrower: 21 of 441 rows (the first draft's form, wrong).
- `Filter` is a superset of the server's `STIntersects`, not of `&&`: the index holds a geometry's cells,
  not its envelope.

*SRIDs (X2b):*
- A method over two SRIDs returns NULL, so a constant of SRID 0 drops every row of SRID 4326: 0 of their
  43 matches.
- DuckDB reads no SRID (spec 093 DQ-45), so its answer is SRID-blind.
- A constant rebuilt in each row's SRID (`geometry::STGeomFromWKB(@wkb, g.STSrid)`) is exact (4048 /
  4048), but it uses no index, and neither does an OR with `g.STSrid <> @s`.

*Not measured:* the server's exact methods (`STIntersects`, `STWithin`, `STContains`) on boundary cases
against DuckDB's spatial extension. X3 saw the server round a boundary point.

So every spatial predicate with a constant has **one form, the envelopes'**. It is a superset of every
predicate that implies the two shapes meet, and it does not depend on the server's exact methods or on
the constant being valid:

```
g IS NOT NULL AND
CASE WHEN G.STIsValid() = 1
     THEN G.STEnvelope().STIntersects(geometry::STGeomFromWKB(@env, G.STSrid)) ELSE 1 END = 1
```

`g IS NOT NULL` first (fourth review of #622, run on 2022): `STIsValid()` of a NULL is NULL, so the ELSE arm
let every NULL row through. That was still a superset, since DuckDB drops those rows, but a sparse spatial
column then streamed all its NULL rows. Every predicate in the list below is NULL for a NULL shape, so the test
is exact for each of them.

- **`G`** is the row's geometry:
  - for a `geometry` column, `g` itself;
  - for a `geography` one, `geometry::STGeomFromWKB(g.STAsBinary(), g.STSrid)` (below).
  
  The guard tests `G`, the value the methods run on.
  - **A geography that cannot become a planar geometry is let through (1), not converted.** That covers
    a FullGlobe, which has no WKB, and an invalid instance: `g.STAsBinary()` runs before the guard. So
    for a geography the CASE first tests `g.STIsValid() = 1 AND g.STGeometryType() <> 'FullGlobe'`.
    Only then is `G` built and tested.
  - D5 NULLs a FullGlobe in a value. Here it is kept for DuckDB to judge.
  - X4 runs a FullGlobe and an invalid geography through the whole form.
- **`@env`** is the constant's extent, computed on the client (`Geometry::GetExtent`) and sent as the WKB
  of a 2D POLYGON. It is widened on each side by a margin m, so:
  - a rounding at the rectangle's edge never drops a row;
  - the constant's own validity, Z and M do not matter.

  It is rebuilt in each row's SRID: SRID-blind, as DuckDB is.
  - **The margin is X4's output, not a guess** (review of #622, N4). A margin that scales with the
    constant's coordinates alone is too small for rows far from it. A point at the origin would get a
    2e-9 square against rows spanning 1e6, and X3 saw the server round a boundary point.
  - **No margin ships before X4 sets it.** The same rounding argument applies to every extent: the
    server plausibly snaps to a grid sized by both operands' extents (not checked). X4 is part of P2, so
    P2's envelope form takes the margin X4 gives, whether from the constant's and the rows' magnitudes or
    from the column's extent.
  - A degenerate extent (a POINT, an axis-parallel LINESTRING) is a polygon only through that margin. The
    server's exact `STIntersects` is no superset either (X3 saw it round a boundary point). So it is
    pushed only if X4's margin makes it one, and not otherwise.
- **Never pushed** (nothing is sent; DuckDB filters):
  - a constant that is EMPTY, or whose extent is not finite. It has no extent, and "each implies the
    envelopes meet" fails for `ST_Equals(g, EMPTY)` if the spatial extension follows GEOS (not checked);
  - `ST_DWithin` with a negative, NaN or infinite `d`.
- **The whole form is run as one statement by X4:** the CASE guard, the per-row
  `STGeomFromWKB(@env, G.STSrid)`, the widening, and the geography conversion. X2b and X3b ran its parts
  with literals.
- **The predicates:**
  - `&&` / `ST_Intersects_Extent` (core), and from the spatial extension `ST_Intersects`, `ST_Within`,
    `ST_Contains`, `ST_Covers`, `ST_CoveredBy`, `ST_Touches`, `ST_Overlaps`, `ST_Crosses` and `ST_Equals`,
    in either argument order: each implies the envelopes meet.
  - `ST_DWithin(g, c, d)`: the same form with `@env` grown by `d` (+ m). The distance between two shapes is
    at least the distance between their envelopes, which is at least the L∞ gap.
  - Never `ST_Disjoint` or a negation: their superset is everything.
- **Never consumed: a superset (D0).** DuckDB keeps its own filter. The envelope test, an invalid
  geometry let through and a curve the server sees are the server's; DuckDB decides the rest.
- **A scan filter only.** In a statement pushed whole (079) a spatial condition is vetoed: the form is a
  superset, and there is no re-check.
- **The index: DQ-3, decided (owner, 2026-12-17): (a), the envelope form alone.** His words: «в любом случае
  меньший объем передачи от сервера к duckdb выигрывает по сравнению со сканом. То есть предлагаю все внутри,
  отдельно нам не нужно читать spatial_indexes», then, the options laid out again, «тогда давай a - только
  прямоугольник - то есть bbox», and in this session «разобрались - прямоугольник», «делаем BBOX», «совсем не
  обращаем внимание на индексы в sql server». Either way the filter runs on the server and DuckDB receives the
  candidates only; the envelope form ships the boundary band more and spends a cheap comparison instead of an
  exact method per row. No `Filter`, no exact method, no `sys.spatial_indexes`; spec 084's metadata batch is
  unchanged. (The options were: (a) the envelope form alone; (b) an indexed branch -- the exact predicate or
  `Filter` against the constant in its SRID, `UNION ALL` the envelope form for `g.STSrid <> @s`.)
- **geography (owner, 2026-11-24): DuckDB's answer.** DuckDB reads a geography as `GEOMETRY('OGC:CRS84')`
  and compares it in the plane, so `G` converts the value to a planar geometry, longitude / latitude as
  DuckDB's (X3b: the server's planar form answers ids 1, 3, 5 as DuckDB, where its geodesic
  `STIntersects` answers 2, 3). A geography's spatial index is geodesic, so none is used. The encoder sees
  through the CRS-only cast DuckDB plans (research Q5).

- **As built (P2a, 2026-12-17; X4, `measured/X4.md`).** `FilterEncoder::EncodeSpatialPredicate` (`table_scan/
  filter_encoder.cpp`), dispatched from the function encoder; `mssql_spatial_pushdown`. The form changed from the one
  above on X4's numbers:
  - **The envelope compared as numbers, not as a geometry.** Building the constant per row
    (`STGeomFromWKB(@env, G.STSrid)`) dominated: 21.8 s of CPU for 1M points (X4 section 4). The row's envelope's corner points 1 and 3 (opposite corners) are compared with the constant's extent,
    four `float` parameters: SRID-blind with no geometry built. Which corner is the lower one is not documented
    (3993 shapes: always point 1), so each bound is compared through both (`p1 <= x1 OR p3 <= x1`, ...): 1.7x the CPU of
    trusting the order, never a lost row if it changes.
  - **No margin.** With the exact extent the server's envelope test lost no row of 372 on and a hair outside the
    extent's edges and corners, at magnitudes 0 - 1e15 and widths 1e-12 - 1e3; through the envelope it keeps points
    one ulp outside (it pads a point's or an axis-parallel line's envelope by 1e-7), and the point path below, which
    compares coordinates, keeps none (review of #794). DuckDB's predicate never held where its
    extent test did not. A degenerate constant (a point, an axis-parallel line) needs no special form: its extent's
    bounds are four numbers like any other. ST_DWithin's extent is grown by d and by 2^-40 of the coordinates'
    magnitude (DuckDB's distance in doubles: a row it keeps at d by a rounding must not fall outside the box).
  - **A point by its coordinates:** `STX` / `STY`, a geography's `Long` / `Lat` (the stored doubles DuckDB reads), 8x
    cheaper than an envelope for a geometry point, 4x for a geography one; NULL for any other shape, which takes the
    envelope.
  - **The envelope in a scalar subquery** -- computed once (a geography's planar conversion 3x cheaper so), and the
    only place a method that refuses an invalid shape is called. Measured: in a WHERE the server evaluated
    `STGeometryType()` of an invalid geography in a CASE's later WHEN although an earlier WHEN (`STIsValid() = 0`)
    decided the row (24144); a subquery in a WHEN is evaluated only for the rows that reach it (a bow tie, an invalid
    geography passed). `STIsValid`, `STX` / `STY` and `Long` / `Lat` refuse no shape.
  - **A FullGlobe is not sent** (its planar conversion fails, 24303): DuckDB reads it as NULL, so no predicate holds.
    NULL and EMPTY rows have no envelope corners and are not sent either.
  - **A geography valid on the sphere and invalid in the plane** -- a multipolygon across the antimeridian, whose parts
    overlap there (24409) -- is let through: its planar form's validity is tested in the subquery and its envelope a
    subquery deeper, where STEnvelope would fail (24144) (review of P2a).
  - **Cost** (local server, the DuckDB CLI over loopback, pushdown off -> on): 1M points 0.33 -> 0.20 s, 100k polygons
    1.0 -> 0.15 s, 100k geography points 0.04 -> 0.11 s; the server's CPU for the test over 1M points 0.95 s, over
    100k polygons 1.4 s, over 100k geography points 0.10 s. Over a network the transfer saved counts for more (the owner's
    priority, DQ-3).
  - **The exact methods against DuckDB (X4, for P2b):** on 35 boundary rows and 6 constants, `STIntersects` missed 4 of
    DuckDB's matches (a point on a line, a line along an edge, a collection's point on an edge) and added 2;
    `STWithin` / `STTouches` differ on boundary points and 1e-300 coordinates; `STCrosses` is defined otherwise for an
    area and a line (5); `STOverlaps`, `STEquals`, `STDistance <= d` agreed. Each fails on an invalid shape (6522).

- **As built (P2b, 2026-12-17; owner the same day: "нативные методы" in the writer).** `mssql_node_writer_spatial.cpp`:
  `NodeWriter::WriteSpatialPredicate`, dispatched from `WriteFunctionPredicate`; `SQLWriterOptions::spatial_predicates`
  (`mssql_spatial_pushdown`, SELECT and DML). A condition only (WHERE, ON, HAVING, a CASE's WHEN; a spatial value is
  P4's). The method's operand is always the column (`within` / `contains` and `covers` / `coveredby` swapped when
  the constant comes first); the other shape is a `geometry` parameter (spec 093 T6's bytes, SRID 0) or a second
  column. Each shape computed once, in derived tables of one row -- a method is called on a column, never on an
  expression -- both operands read in the first, which has no FROM, so no alias of the chain captures a column
  named like it (review of P2b); a curve (WKB 8 / 9 / 10) and a FullGlobe (126) NULL, as DuckDB reads them, told by
  their WKB (`STGeometryType()` refuses an invalid instance; a curve inside a collection is not caught, recorded); a
  geography's planar form (`geometry::STGeomFromWKB(y.STAsBinary(), 0)`), `MakeValid()` where `STIsValid()` is 0, the
  second rebuilt in the first's SRID where they differ. Vetoed in an aggregate's argument (T-SQL refuses its
  subquery, 130) and in a MERGE; a constant the write kernel refuses (a non-finite coordinate) vetoes the statement. The predicate's subquery returns the method's bit (NULL for a NULL
  shape), compared with 1, so `NOT` is three-valued as in DuckDB. `ST_Crosses` vetoed. Measured: on shapes away from
  each other's boundaries every predicate, either order, two columns of SRID 0 and 4326 in one table, a geography and a DELETE
  answer as DuckDB; on X4's boundary rows the server's answer, recorded in `test/sql/spatial/spatial_writer.test`.
  A plain filtered scan does not gain from going whole (`SelectGains`), so it keeps P2a's superset and DuckDB's answer.
- **Review of P2b (oluies; owner, 2026-12-17).**
  - **A join's spatial predicate is not sent** (owner: "не отправлять предикаты пространственные в join"): two
    columns of two relations -- ON, WHERE, a SEMI / ANTI join, a correlated EXISTS -- or of a derived table, which
    can be a join inside. The server tests it on every pair of rows the join forms, and with no index (D3) 20,000 x
    20,000 rows are 400M method calls, about two hours of CPU by X4, where DuckDB's spatial join takes a fraction
    of a second (and, with P3, sends the build side's box with the probe scan). The gain check cannot catch it:
    `mssql_pushdown_join_rows_threshold` compares the largest input, and an aggregate counts as reducing. An
    equality beside it bounds the pairs only when it covers a key (a `region` leaves every pair within a region),
    so it does not let the predicate go either. A correlated column or a subquery's value as an operand is
    vetoed alike. Two columns of one table or view are one test a row, and go (a view's rows may be a join's
    pairs, but DuckDB would read them all as well).
  - DML stays native: a DELETE / UPDATE pushed whole gets the server's answer, which on a boundary can differ from
    the SELECT that previews it (that SELECT, a plain filter, takes the scan path and DuckDB's answer: a point
    within 1e-7 of a box's edge is outside for DuckDB's `&&`, inside for the server's). Stated in the docs.

### D4 (P3): a bbox hint for a spatial join

A join on `&&` / `ST_Intersects` binds as a LogicalAnyJoin, planned as a blockwise nested loop, and
DuckDB pushes nothing into the probe scan (research Q2). The extension adds the hint itself in
MSSQLOptimizer's post-optimize pass, which runs after DuckDB's join-order optimizer has fixed each join's
sides (research Q3, option B). Not in `PreOptimizeRoot`, where spec 080's staged MERGE goes: the sides are
not fixed there.

- MSSQLOptimizer recognises `X ⋈ Get(mssql catalog table)` on a spatial predicate of a `geometry` or
  `geography` column and puts an extension operator on X's side. It is a pass-through sink that computes
  X's extent and, at Finalize, pushes into the probe Get's `DynamicTableFilterSet` an optional-wrapped
  `st_intersects_extent(column, envelope)`.
  - `LogicalGet::dynamic_filters` is copied to the physical scan (`plan_get.cpp`), and the schedule
    orders the build before the probe's init.
  - The scan renders it by D3's envelope form (a superset; the join re-checks), and P3 ships **one box**: the
    union extent of X's rows.
- **The predicates** are the ones whose matches imply the boxes meet (D3's list). For `ST_DWithin` X's
  extent is grown by `d`. No `ST_Disjoint` and no negation.
- **The operator's lifecycle.** `DynamicTableFilterSet::PushFilter` ANDs into what is already stored for
  the operator, and DuckDB's joins call `ClearFilters(op)` at the start of each execution.
  - The hint operator clears its filter at the start of each execution too. Otherwise a prepared plan
    run again with another X would AND the previous execution's box with the new one, and lose rows. X7
    covers EXECUTE twice with different parameters.
  - An empty X, or one of only NULL / EMPTY geometries, has no extent: nothing is pushed.
  - No gain rule: the table's own extent is unknown at plan time, so a box covering the table is pushed
    all the same. Its cost is one envelope test a row, which X7 measures.
- **The join types** are as DuckDB's own join filters allow: the Get is the probe child of an INNER,
  SEMI or RIGHT join. Not LEFT, OUTER, ANTI, MARK or SINGLE, where a probe row the hint removes is one
  the join must return (as unmatched, or for NOT EXISTS).
  - The check is made on the plan as DuckDB's join-order optimizer leaves it, which may flip a join's
    sides.
  - A Get on the build side gets no hint: its scan initialises before X's extent is known.
- **Between the join and the Get** only operators that commute with a filter: projections and filters.
  No LIMIT / TOP_N, aggregate or window.
- Not taken:
  - rewriting the join into range joins on extent columns (option A): it needs virtual extent columns
    and functions core lacks, and it has no path to several boxes, where the dynamic filter can later
    carry an OR of them;
  - an in-out table function staging the build in `#stage` (option C): the right shape for many boxes or
    exact matches, later, as tier 1 of the keys;
  - several boxes in P3: they would travel as one `ExpressionFilter`, an OR of N `st_intersects_extent`
    calls rendered as an OR of envelope tests. N and the rule that groups X's rows into boxes are not
    decided, and with no index either way each box is one more envelope test a row on a full scan. A
    later step, once the cost of one box against N is measured.

#### D4 as built (P3, 2026-12-17; measured in `measured/X7.md`)

- **Two sources of the box, one renderer.** The spatial extension's own spatial join (INNER / RIGHT, every spatial
  predicate) already pushes an optional `st_intersects_extent(column, <extent>)` into the probe scan, `ST_DWithin`'s
  grown by `d`: research Q2 holds for core only. `EncodeJoinFilters` dropped it until P3. Now a spatial predicate in
  the scan's dynamic filters goes through D3's arm (`JoinFilterOptions::spatial`, `ctx.allow_superset`), and a
  spatial column takes nothing else from a join.
- **The hint operator serves core only.** `MSSQL_SPATIAL_JOIN_HINT` (`table_scan/mssql_spatial_join_hint.cpp`,
  `mssql::InsertSpatialJoinHints` from `MSSQLOptimizer::OptimizeRoot`) goes on a LogicalAnyJoin's build side when
  the spatial extension is not loaded (`ExtensionIsLoaded("spatial")`). With it loaded, both would push the same
  box and the scan would send two envelope tests.
  - The predicates: D3's superset list (`FilterEncoder::IsSpatialSupersetPredicate`), the condition itself or a
    conjunct of an AND. Only `&&` / `ST_Intersects_Extent` reach a blockwise join without the extension. One side a
    `GEOMETRY` column of a `geometry` / `geography` catalog column (under DuckDB's CRS casts), the other over the
    build side.
  - The template is bound at planning (`Optimizer::BindScalarFunction`), its constant replaced at Finalize by a
    LINESTRING of the extent's two corners (P2a reads only its extent).
  - The operator is a pass-through sink: it folds each chunk's extent (`Geometry::GetExtent`; a value it cannot
    read pushes nothing), keeps the rows in a `ColumnDataCollection`, and returns them as its source.
- As D4 planned: INNER / SEMI / RIGHT / RIGHT_SEMI, the probe reached through projections and filters, one box, the
  filter cleared at `GetGlobalSinkState`, nothing pushed for an empty / all-NULL build or with
  `mssql_spatial_pushdown` off. A LEFT join from the DuckDB table is planned as a RIGHT join with the catalog table
  probing, and is hinted.
- **Review of P3** (a fresh reader, before the PR):
  - no join filter at all goes to a scan MSSQLOptimizer pushed a TOP into (`BuildWhereClause`): the server would
    pick the first N rows that pass it -- DuckDB's own join-filter pass stops at a LIMIT, but a filter pushed after
    it (the hint, the spatial extension's) can reach such a scan; nor is the hint placed there;
  - a spatial column renders spatial predicates only: a hash join on a geometry key pushes `=` / IN, which the
    server has no operator for (403) -- dropped, as before P3;
  - no hint past a volatile expression between the join and the scan, as DuckDB's pushdown refuses;
  - the sink is parallel (each thread its own extent and rows).
- **Gaps and costs (review of #798, oluies).**
  - With the spatial extension loaded the hint stays out, and that extension's own join covers INNER and RIGHT only:
    an `EXISTS` on a spatial predicate (a SEMI join) sends no box then, where without the extension it does. A
    missed gain, not a wrong answer.
  - The hint keeps the build side in its own `ColumnDataCollection` and the nested loop join stores it again: twice
    the build side's memory while the query runs (buffer-managed, so it spills rather than fails). A large polygon
    layer pays it.
- **Cost (X7).** A 1% box over 1M points: 0.34 s -> 0.19 s. A box covering the table: 0.4 s -> 11 - 14.5 s, because
  the test's CPU cost makes the server pick a parallel plan, and a parallel plan returning many geometry values is
  slow on this Mac's emulated server even with no CLR filter (12 s). Owner, 2026-12-17: left as it is, no gain rule;
  a `mssql_maxdop` setting instead, its own PR.

### D5 (P4): spatial functions in the 079 writer

A function's value in a statement pushed whole has no re-check, and D3's superset does not carry over.
So a function maps only where X5 shows the server's value equals DuckDB's on every shape it runs: X2's
shapes, multi-segment ones with random coordinates, and an EMPTY one of each type. DuckDB reads POINT
EMPTY as a NaN point (`geometry_as`), so `ST_X` / `ST_Y` give NaN where `.STX` gives NULL; such a case
does not map, and `ST_IsEmpty` is the candidate to test it with.
- **Invalid geometries.** The mapped form is guarded on `G.STIsValid()`, and a guard that answers NULL
  where DuckDB answers a value is a different column: such a function does not map.
- **Curves and FullGlobe**, which DuckDB reads as NULL under `geometry_as 'geometry'`. The mapped form
  NULLs them (`CASE WHEN G.STGeometryType() IN ('CircularString', 'CompoundCurve', 'CurvePolygon',
  'FullGlobe') THEN NULL ELSE … END`), and maps only under that read.
- **Planar only.** A geography goes through `G` as in D3, and its geodesic methods never map.

The candidates are `ST_X` / `ST_Y` (`.STX` / `.STY`), `ST_NumPoints`, `ST_IsEmpty` and `ST_GeometryType`
(whose names differ: mapped). `ST_SRID` never maps: DuckDB reads no SRID. What does not map is listed in
`docs/type-mapping.md`.

- **`ST_Area` and `ST_Length` are not candidates** (review of #622, N3). They fail D5's own rule:
  - X1-X3.md shows an invalid geometry fails `STArea`, so it would need the guard, which answers NULL
    where DuckDB answers a value;
  - they are floating-point sums whose order is the implementation's, so they would fall under the
    float-aggregate rule anyway (recorded; vetoed in a condition, ORDER BY and DISTINCT).
  
  X2's shapes cannot show otherwise: integer coordinates, one segment or a square, exact in any summation
  order. They return to the list only if X5 compares them on multi-segment shapes with random
  coordinates, and DQ-1's kind of recorded difference is accepted for them.

#### D5 as built (P4, 2026-12-17; measured in `measured/X5.md`, owner's calls the same day)

X5 ran each candidate on every shape kind -- EMPTY ones, Z / M, invalid shapes, curves, geography -- against the
spatial extension at the pin. What it decided (`mssql_node_writer_spatial.cpp`: `WriteSpatialFunction`,
`WriteGeometryTypeTest`; `mssql_spatial_pushdown`):
- **`ST_IsEmpty` maps**, as a value (a `bit`, DuckDB's BOOLEAN) and as a condition (`(… = 1)`): equal on every
  shape, an invalid one included (`STIsEmpty()` takes it); a geography by its own method.
- **`ST_X` / `ST_Y` map as values** (`.STX` / `.STY`, a geography's `.Long` / `.Lat`): equal on points, Z / M and
  POINT EMPTY included. On a non-point DuckDB raises (`ST_X only supports POINT geometries`) and the server gives
  NULL -- owner: recorded, as a division's NULL is (the `division` flag: not in a condition, not under COALESCE,
  not in a part DuckDB computes over, nor in an UPDATE's SET or an INSERT … SELECT -- tested, review of P4). X5 also showed a raise in a CASE branch is not folded at compile time (Msg 245
  only for a row reaching it); the owner chose the NULL.
- **`ST_GeometryType` only compared with its type names** (`=`, `<>`, `IN`, `NOT IN`; the exact labels, anything
  else not sent -- DuckDB answers): its value is the spatial extension's `GEOMETRY_TYPE`, which a vehicle cannot
  declare. The type is read from the stored value's WKB (`SUBSTRING(c.STAsBinary(), 2, 4)`), which every shape has:
  `STGeometryType()` refuses an invalid shape (6522) that DuckDB names. A POINT EMPTY's WKB is a MULTIPOINT's (both
  types, measured), so an empty type-4 value is a POINT when its stored first shape is one (byte 27 = 0x01; not the
  last byte, which a MULTIPOINT(EMPTY)'s empty member makes 0x01 -- review of P4).
- **Not mapped** (owner): `ST_NumPoints` and `ST_Area` -- the server refuses an invalid shape (6522) DuckDB answers
  for; `ST_Length` -- a polygon's perimeter there, 0 in DuckDB.
- A curve / FullGlobe is NULL (its WKB type); a curve inside a collection is not caught (P2b's caveat, recorded).
  The functions take a column, never a constant (DuckDB folds those), and only a builtin call -- unqualified or
  `system.main` (`IsBuiltinCall`, shared with P1b; P2b's predicates check it too) -- never a schema's function of
  the same name. A property (`.STX`, no parentheses) of an unaliased single table's column is qualified by the
  table's name (`[t].STX` is table t's column STX to T-SQL).

## Experiments still to run

| # | for | what |
|---|---|---|
| X4 | D3 | **Measured** 2026-12-17 (`measured/X4.md`; P2a built on it). The whole envelope form as one statement (guard, per-row `STGeomFromWKB(@env, G.STSrid)`, widening, the geography conversion) against DuckDB's spatial extension on boundary cases (points on a box's edges and corners, on a diagonal edge, touching shapes), rows far from the constant (the margin against the rows' magnitude), a FullGlobe and an invalid geography; its cost (plans, logical reads, 100k / 1M rows); for DQ-3 (b): the exact methods and `Filter` on the same cases, whether `WITH (INDEX(six))` ever evaluates `Filter` exactly, whether the `UNION ALL`'s first branch keeps the index, the parameterised `@wkb` form's plan |
| X5 | D5 | **Measured** 2026-12-17 (`measured/X5.md`; P4 built on it). Each mapped function against DuckDB's (spatial extension) on X2's shapes and on multi-segment shapes with random coordinates, invalid ones and curves included |
| X1c | D2 | how q travels (a `varbinary` parameter under `CAST(@q AS vector(n))`, else JSON text or 0xF5); cosine with zero-vector rows (the column, the constant, two columns), denormal-scale and huge-component rows, near-duplicate and near-parallel vectors (the euclidean and cosine bounds), under `<`, `>`, BETWEEN, ASC, DESC and NULLS FIRST, against DuckDB |
| X1d | D2 | a float16 `vector(n)` column: `VECTOR_DISTANCE` against a float32 and a float16 q, the error against DuckDB's float32 over the read values |
| X6 | D1 | run 2026-12-08 / 09: `measured/X6.md` |
| X7 | D4 | **Measured** 2026-12-17 (`measured/X7.md`; P3 built on it). DuckDB at the pin: a `LogicalExtensionOperator` pass-through sink before a blockwise NL join; the dynamic filter reaching the catalog scan's `init_global`; EXECUTE twice with different parameters, and an empty build; a LEFT and an ANTI spatial join left without a hint, their answers equal to the unhinted plan's; the cost of a box covering the table |
| X8 | D2 | kNN on 100k / 1M `vector(1536)` real embeddings: wire, server CPU, wall against today's full read, the top-k overlap with DuckDB's; the prepared `$q` form's cost. **Measured** on 100k (`measured/X8.md`): the top 100 DuckDB's for all 100 queries; the writer 0.21 s and 1 KB against the full read's 0.93 s and 615 MB |

## PRs (each from main; P3 after P2, whose encoder arm for `st_intersects_extent` it renders through)

| PR | content |
|---|---|
| P0 | D1 as built: `FilterEncoder::EncodeJoinFilters` over the scan's dynamic filters (unwrapped; IN and equality as written; ranges where the server orders as DuckDB, a string's as UTF-8 bytes, a datetime2(7) bound rounded outward; a prefix range's bounds); `mssql_join_filter_pushdown`; X6; `test/sql/catalog/join_filter_pushdown.test` |
| P1a | D0 and D2's scan path (owner, 2026-12-10: P1 split): the `vector(n)` parameter (VECTORTYPE or JSON); the superset result; the distance conditions in the scan's filters; the TOP N path with its parameters, DuckDB's TopN kept; the guard; float32 only; `mssql_vector_pushdown`; X1c, X1d |
| P1b | D2 in the 079 vocabulary (cast to `real`): a result column (DuckDB's value over a hidden vector outside the guard) and an ORDER BY key in the server's order; X8. From main after P1a merges |
| P2a | D3: spatial predicates with a constant as supersets (D0) in the scan's filters, SRID-blind, geography in its planar form, the EMPTY / non-finite cases not pushed; X4; DQ-3 (a), no index. As built above |
| P2b | As built above. Owner, 2026-12-17: the 079 writer's `ST_*` predicates as the server's native methods (`STIntersects`, `STWithin`, `STContains`, `STTouches`, `STOverlaps`, `STEquals`, `STDisjoint`, `STDistance`, `STRelate` for covers), the constant rebuilt in the row's SRID, an invalid shape through `MakeValid()`, `ST_Crosses` not sent where its definition differs; X4's boundary differences recorded, as DQ-1. From main after P2a |
| P3 | D4: the bbox hint operator (one box, the union extent), cleared each execution; X7, with a LEFT and an ANTI spatial join left unhinted. As built above: the spatial extension's own box rendered too, the operator for core `&&` only |
| P4 | D5: the writer's spatial functions; X5. As built above: `ST_IsEmpty`, `ST_X` / `ST_Y` as values, `ST_GeometryType` in conditions |

**Off switches.** Every shipped pushdown has one (`mssql_order_pushdown`, `mssql_remote_pushdown`,
`mssql_dml_pushdown`, `mssql_scan_parameterize_filters`), and so does each part here. The neighbours are
read three ways, so each switch states its own:

| Setting | Scope | Read | Notes |
|---|---|---|---|
| `mssql_join_filter_pushdown` (P0) | GLOBAL | per statement, at the scan's init, as `mssql_scan_parameterize_filters` is | — |
| `mssql_vector_pushdown` (P1) | GLOBAL | per statement | both paths: the 079 writer reads it in the dry run, through the context that resolved the tables, as `mssql_dml_pushdown` is (the hooks get none); the scan path at optimize, as `mssql_order_pushdown` is |
| `mssql_spatial_pushdown` (P2, P3, P4) | GLOBAL | per statement | the same two reads |

None has an ATTACH option in the first cut. One is added, as for `remote_pushdown`, if DuckLake's
`METADATA_PARAMETERS` needs to turn a part off per catalog. All default true. P1 on the 079 path changes
result values (DQ-1's last bits), so its switch is the way back to DuckDB's own floats.

**The spatial extension at the pin** (review of #622, N9). The pin is past v2.0.0 and builds as `-dev`.
A `-dev` build looks for extensions under its source id, where nothing is published for a release
(CLAUDE.md, Versioning). So whether a `spatial` binary exists for the pin is not known, and nothing in
#622 loaded one (X2b: "no spatial extension: core && only"). This is settled before P2 is scheduled:
- either the spatial extension is built from source in CI against the pin (a download the owner
  approves), and skipped by `require spatial` locally where it is absent;
- or P2 ships core `&&` / `ST_Intersects_Extent` alone, tested without the extension. Its `ST_*` forms,
  X4's spatial-extension comparisons, X5 and P4 then wait for the pin to be a release tag.
