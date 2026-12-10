# Spec 094 X1c and X1d (SQL Server 2025 RTM-CU10, 17.0.5035.5, 2026-12-10)

Script: `scripts/x1c_x1d.sh`, run three times. The Docker VM had no memory left for a throwaway container: one
died at start with error 701. So the runs used a running 2025 container of the project, in a database of their
own (`x094`), dropped when each run ended. The script takes that container as its fourth argument. With none,
it makes a throwaway container, as X1b did. Vectors are written by a CTAS (`FLOAT[n]` to `vector(n)` by their
bytes) and read back through `TYPE mssql`, so both sides start from the same float32 values.

## X1c-1: how q travels

- **No varbinary form.** Every way of turning bytes into a vector, or a vector into bytes, is refused with 529
  ("Explicit conversion ... is not allowed"):
  - `CAST(varbinary AS vector(n))` from a literal;
  - the same from a `varbinary(max)` variable;
  - the same from a `varbinary(max)` parameter of `sp_executesql`;
  - `CAST(vector AS varbinary)`.

  So a varbinary RPC parameter cannot carry q.
- **The JSON text is exact.** q was sent as an nvarchar parameter under `CAST(@q AS vector(1536))`, in two forms:
  the statement path's `%.9g` form, and DuckDB's own `FLOAT[]` text. Both gave every distance bit-equal to the
  q stored by the bulk wire: 2000 of 2000 rows, for each of the three metrics.
- **Decided (owner, 2026-12-10).** q travels as a typed `@q vector(n)` RPC parameter: the 0xF5 value, the same
  header-and-elements bytes the reader decodes and the bulk wire writes (`codec/sql_vector`). The JSON text is
  the fallback when the connection was not granted VECTORSUPPORT.
- **Built in P1a, measured** on SQL Server 2025 RTM-CU8 (17.0.4075.5), the project's test server, in a database
  of its own. `mssql_scan_params` takes a `FLOAT[1536]` value as a `vector(1536)` parameter:
  - as VECTORTYPE on a session granted VECTORSUPPORT, and as the JSON text on one without it;
  - every distance in both forms was bit-equal to the stored q: 2000 of 2000 rows.

  `test/sql/types_2025/vector_params.test` adds an element-by-element check, written through the text path
  and read back as VECTORTYPE, on these elements:
  - a subnormal (`1e-40`, `1.4e-45`);
  - the smallest normal and the largest finite value;
  - a negative zero.

  Each comes back bit for bit, its sign included.
- **Server CPU per call.** The statement was `TOP (10) … ORDER BY VECTOR_DISTANCE('cosine', v, @q)` over the 2000
  rows, 20 calls of each form, one plan each:

  | form | worker time per call | bytes q takes on the wire |
  |---|---|---|
  | VECTORTYPE | 3.49 ms | about 6 KB |
  | JSON text | 3.57 ms | about 37 KB (nvarchar) |

  An earlier run of the JSON form on the other container took 6.0 ms, and 16.5 ms while the server was
  starved of memory. The time is the whole query, the distances included, so parsing q's text adds about
  2 % at this size.

## X1c-2: zero, denormal-scale and huge-component vectors (4 dimensions)

Ten rows, each one against each other as q, every metric, each pair in a TRY / CATCH:
- normal;
- zero;
- `1e-30`, `1e-40` (subnormal) and `1e-19` scale;
- `1e30` and `3e38` scale;
- a multiple of normal (x1000) and its opposite;
- NULL.

DuckDB at the pin computes in float32. Its cosine rescales both vectors when the norms' product overflows or
falls below `FLT_MIN` (`CosineSimilarityOp::ScaledSimilarity`), so it answers every non-zero, finite pair
exactly, and NaN for a zero vector. The server differs from DuckDB in every pair below, and in no other:

| metric | case | DuckDB | SQL Server |
|---|---|---|---|
| cosine | a zero vector (either side) | NaN | 1.0 |
| cosine | a `1e-30` / `1e-40` / `1e-19` vector against one whose norms' product underflows | the exact value (0.33, 1.2, ...) | 1.0 |
| cosine | a `1e30` vector against a normal one | 0.328 | 1.0 |
| cosine | a `3e38` vector against any finite one | 0.73, 1.27, 1.39, ... | 0.0 |
| euclidean | any pair where a squared difference or their sum passes `FLT_MAX` (`1e30`, `3e38`) | inf | error 8115 |
| dot | any pair whose products or sum pass `FLT_MAX` | ±inf | error 8115 |
| norm2 (`VECTOR_NORM`) | the 4-dimensional rows | computed in double (my reference) | the same value, to the last bit |

So the server computes the distances in float32 too, and:
- it fails an overflowing euclidean or dot with 8115, where DuckDB answers inf;
- its cosine answers 1.0 or 0.0, with no error, where the norms overflow or underflow.

## X1c-3: the a-priori bounds (D2)

The rows were:
- near-duplicates `q + eps * noise`, for eps in 1e-2, 1e-4, 1e-6, 1e-7 and 0;
- near-parallel `c * q + c * eps * noise`, for c in 0.001, 0.5, 3, 1000, -1 and eps in 1e-4, 1e-6, 0;
- random rows.

For each, the measured difference was divided by D2's bound:
- euclidean: on the squared distance, `2γ_(n+2)(‖v‖ + ‖q‖)²`;
- dot: `2γ_(n+1)‖v‖‖q‖`;
- cosine: `4γ_(n+2)`.

| dims | rows | euclidean² ratio | dot ratio | cosine ratio |
|---|---|---|---|---|
| 384 | near-duplicate | 4.4e-7 | 0.014 | 0.0091 |
| 384 | near-parallel | 0.019 | 0.019 | 0.0058 |
| 384 | random | 0.0083 | 0.0013 | 0.0013 |
| 1536 | near-duplicate | 2.5e-7 | 0.0089 | 0.0042 |
| 1536 | near-parallel | 0.0056 | 0.0078 | 0.0041 |
| 1536 | random | 0.0040 | 0.00045 | 0.00033 |

Every ratio is at most 0.02: the bounds are sound on this data, with a margin of 50 or more. The near-duplicates'
euclidean distance never disagrees about zero, and its relative error stays at or below 1.25e-6 down to
distances of 1e-6.

## X1c-4: widened conditions against DuckDB's rows (384 dimensions)

The X1c-3 rows were run with four more: a zero vector, a `1e-30`-scale one, a `1e30`-scale one and NULL. Each
condition was widened by its bound, with a cosine `>` / `>=` adding `OR VECTOR_NORM(v, …) = 0`. Each
condition's server rows were checked against DuckDB's.

- **cosine** `< 0.5`, `> 0.5`, `> 1.0`, `>= 1.5`: no row lost.
  - The rescue must test `norminf`. Under `norm2`, `>= 1.5` failed with 8115 on the `1e30` row.
  - On that row:
    - `VECTOR_NORM(norm2)` fails with 8115;
    - `norm1` and `norminf` answer;
    - `VECTOR_DISTANCE('euclidean')` fails with 8115;
    - `'dot'` answers;
    - `'cosine'` answers 1.0.
- **euclidean** `< 5`, `> 5` and **dot** `< -50`, `> 0`: the statement failed with 8115 on the `1e30` row, so it
  returned nothing.

## X1c-5: NULL and NaN placement under ORDER BY (cosine, 4 dimensions)

The emulated keys were:
- ASC: `CASE WHEN v IS NULL THEN 1 ELSE 0 END, CASE WHEN <zero> THEN 1 ELSE 0 END, distance`;
- DESC: the zero key reversed.

They put the classes where DuckDB does:
- ASC: the numbers, then the zero vector (NaN), then NULL;
- DESC: the zero vector first and NULL last.

Within the numbers the order differs only on the rows of X1c-2's table, whose server values are not DuckDB's.

## X1d: a float16 `vector(n)` column (384 dimensions, 200 rows)

- **Against a float32 q, or a float32 column:** error 42243, "VECTOR_DISTANCE function does not support
  different base types for vector arguments".
- **Against q cast to `vector(384, float16)`:** the server answers, but q is rounded to float16. Against
  DuckDB's float32 distances over the same column values and the float32 q:
  - the euclidean's relative error reaches 1.8e-5;
  - the dot's absolute error reaches 4.2e-3;
  - the cosine's absolute error reaches 3.3e-5.
  
  None of these is "the last bits".

A float16 column stays unpushed, as D2 says.

## What P1 takes from this (owner, 2026-12-10)

- **q travels as `@q vector(n)`.** It is sent as 0xF5 under VECTORSUPPORT, and as the JSON text otherwise.
- **A guard decides where the server answers as DuckDB.**
  - It is a range on `VECTOR_NORM(v, 'norminf')`, which never fails. The range is computed from q and n, so
    that inside it no square, product or sum overflows and no norms' product underflows.
  - Outside the range:
    - **a condition** is a superset that keeps the row, written as `CASE WHEN <outside> THEN 1 WHEN <widened
      condition> THEN 1 ELSE 0 END = 1`. A CASE, not an AND / OR, because the server does not promise to
      short-circuit those.
    - **an ORDER BY** puts the row after every row with a distance, in either direction, and NULL where the
      query puts it. This is the server's order: no UNION ALL, owner. Such a row does not reach `TOP (k)` unless
      fewer rows with a distance exist.
    - **a result column** (079 writer, P1b) gets its value from DuckDB, over a hidden copy of the vector.
- **The zero test is `VECTOR_NORM(v, 'norminf') = 0`.** For a cosine it falls outside the range too (its lower
  end is 2^-30); a euclidean or dot range has no lower end, and a zero vector is computed there as DuckDB does.
- **float16 is not pushed.**
