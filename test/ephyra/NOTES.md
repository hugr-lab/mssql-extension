# Ephyra property tests for mssql-extension

Driver: each case is one script fed to the built `build/release/duckdb -unsigned`
(a fresh process: a crash or hang kills only it), against the docker SQL Server
(`make docker-up`). The driver reads `MSSQL_TEST_HOST` / `_PORT` / `_USER` / `_PASS` from the process
environment, not from `.env`; its port default is 14330, the repo's is 1433 (see "How to run").
Database `EPH_DB` (default `ephyra0`).

## Properties and where "correct" comes from

The definitions below are the current ones. Each property's variants are in "Variants" after the list, and
what is masked or left out today in "Masks in force"; the dated sections further down are a log, and a
statement there holds for its date.

1. **qdiff** — a SELECT over catalog tables returns the same rows and column types
   on each of five variants (table below): pushed whole, read through the catalog scan
   with filter pushdown, the same with ORDER BY pushdown, the same with literal filter
   constants, and run by DuckDB on a local copy. Source: CLAUDE.md, `mssql_remote_pushdown`:
   "a result column has DuckDB's type or is not pushed", every divergence is "a veto";
   filter pushdown: a filter the server would answer differently "is never pushed".
   Documented exception (not generated or masked): D4 for sets — GROUP BY / DISTINCT /
   join keys on strings follow the column collation with pushdown on.
2. **crash** — no INTERNAL / FATAL error, no signal, no hang (> 90 s, `EPH_TIMEOUT_S`) on valid input.
3. **roundtrip** — values written through DuckDB (INSERT statements, INSERT BULK,
   CTAS; not COPY) read back equal. Source: spec 045 "round-trip losslessly", the type map.
4. **dmldiff** — a sequence of UPDATE / DELETE / INSERT / MERGE applied to a catalog
   table and to a local DuckDB table leaves the same rows, on each of four setting
   variants and, in a quarter of the cases, inside one transaction (table below).
   Source: CLAUDE.md DML section (vetoes "keep the shipped path"; nothing may change the answer).
5. **spatial** — defined under "2026-12-01" below, where it was added.

### Variants

A signature carries its variant: `rows:<letter>` and `err:<letter>:…` for qdiff, `dml:<statement>:v<n>` for
dmldiff, with `:txn` appended inside a transaction.

| qdiff | Catalog | Set up as | What it isolates |
|---|---|---|---|
| `l` | `l` | `ATTACH ':memory:'`, the tables copied | DuckDB's own answer: the reference |
| `a` | `a` | `ATTACH … (TYPE mssql)` | remote pushdown: the query sent whole where the writer takes it |
| `b` | `b` | `ATTACH … (TYPE mssql, remote_pushdown false)` | the catalog scan with filter pushdown |
| `o` | `o` | `ATTACH … (TYPE mssql, remote_pushdown false, order_pushdown true)` | ORDER BY / TOP pushdown |
| `n` | `b` | `SET mssql_scan_parameterize_filters = false` around the query | the scan's filter constants as literals |

| dmldiff | Settings | What it isolates |
|---|---|---|
| `v0` | defaults | a DML pushed whole through `mssql_dml` where the rewriter takes it |
| `v1` | `mssql_dml_pushdown = false` | the row paths: VALUES joins, the stage past its threshold |
| `v2` | `v1` and `mssql_dml_stage_threshold = 0` | every UPDATE / DELETE staged |
| `v3` | `v1` and `mssql_insert_use_bcp = false`, `mssql_dml_batch_size = 2`, `mssql_insert_batch_size = 2` | statements only, in batches of two |
| `:txn` | any of the four, the statements between `BEGIN` and `COMMIT` | the pinned connection |

### Masks in force (2026-12-04)

What the generators leave out and what the properties accept without failing. Each hides a class of faults,
named in the last column, until it is lifted. This branch is at aac76d55; the issues marked closed are fixed
on main since, and their masks can go after a rebase onto a main that has the fix and a rerun.

| Mask | Where | Waits on | Hides |
|---|---|---|---|
| Binary collations only, no value with trailing spaces | `src/lib.rs:85-98`, `:308` | nothing: documented behaviour (README, #272) | any fault that needs a linguistic collation or padding in a comparison |
| No `char(5)` / `nchar(5)` target column in dmldiff | `tests/dmldiff.rs:105` | #653, closed (#714, 3adc91ea) | every DML fault on a fixed-length string column |
| A LIKE on an `nchar(n)` column filed as `rows:<variant>:like_nchar` | `tests/qdiff.rs:56`, `:177` | #653, closed | another row difference in a query that has such a LIKE |
| A geography ring across the antimeridian not compared | `tests/spatial.rs:153`, `:556` | #706, closed (#720, f2a08866) | any other fault in such a ring's bytes |
| A value with no point always written without a Z / M tag | `tests/spatial.rs:285`, `:423` | #707, closed (#720) | a wrong flag on an empty value with a tag |
| The server's version 2 with flag 0x20 accepted beside the client's version 1 | `tests/spatial.rs:586-589` | #707, closed (#720) | a real difference in a geography wider than a hemisphere |
| Geography not compared on the CTAS path | `tests/spatial.rs:552` | nothing: CTAS creates `geometry` (docs) | a fault in a geography CTAS |
| Read-back not compared for a geography value holding a polygon | `tests/spatial.rs:623` | nothing: its rings are turned on the way in | a fault in reading such a value back |
| An error "Could not convert Timestamp to higher precision" on one variant only | `tests/qdiff.rs:152` | nothing: DuckDB's own, plan-dependent | a missing or extra error of that text |
| DuckDB's "Division by zero" / "Overflow in" where the server reports none | `tests/dmldiff.rs:469` | nothing: DuckDB evaluates a branch no row takes | a server error of those kinds that is really missing |
| No subnormal double, no `-0.0`, no ninth digit in a TIMESTAMP_NS | `tests/roundtrip.rs:27-42` | nothing: the server's `float` and `datetime2(7)` | a fault at those values |

Lifted: MERGE bit assignments of a boolean expression are generated again since #636 was fixed (8ca12f7b).

## Triage log

BUG n below is this file's order of discovery; REPORT.md numbers the first two the other way round. By
issue: BUG 1 = #636 (MERGE bit), BUG 2 = #635 (collation filter), BUG 3 = #637, BUG 4-6 = #653.
The reproducers the log names for BUG 1-3 were removed on 2026-12-04: their fixes are on main with tests
of their own (REPORT.md, "What becomes of a reproducer").

- `rows:a` `c3 <> 'a '` (seed 16233672520444968484:11): **intended**. README "A note on string
  comparisons" / #272: a pushed predicate follows the column's collation and padding. Excluded by
  generating binary collations only and no trailing-space values.
- `roundtrip:*:TIMESTAMP_NS` `…07.123456789`: **test bug** — datetime2(7) holds 100 ns; value removed.
- `roundtrip:*:DOUBLE` `5e-324`, `1e-310` -> 0, and `-0.0` -> `0.0` (FLOAT and DOUBLE), on the bulk and the
  statement path alike: **environment** — SQL Server's `float` flushes subnormals and negative zero
  (stored bytes are zero; `real` subnormals survive). Not refused by name the way NaN / inf are. Values removed.
- CTAS over the bulk path with a NaN: the error is the server's ("OLE DB provider 'STREAM' ... returned invalid
  data for column '[!BulkInsert].c0'") where the statement path names it ("DOUBLE NaN values cannot be
  rendered"). Error wording only; minor.
- **BUG 1** `dml:merge:*:server_error` (first seen seed of run 2, shrunk): `MERGE … WHEN MATCHED THEN UPDATE SET
  bitcol = <boolean expression>` (a comparison, AND / OR, IS NULL over a target column) fails with
  `SQL Server error 102: Incorrect syntax near '>'` — the predicate is written where T-SQL needs a value.
  Pushed (source in the catalog) and staged (`mssql_dml_pushdown = false`, local source) alike; the same
  value in an UPDATE works. Nothing is written. Masked in the generator (MERGE bit assignments: column or
  constant only) so the search goes on. (2026-12-01: fixed as #636, generated again.)
- `dml:*:missing_error:division_by_zero`: **test** — DuckDB evaluates `x % 0` for rows a false condition
  excludes, the server does not. Masked.
- `dml:*:txn:*` (first run): **test bug** — the stderr marker is an error and aborted the transaction.
- `dml:insert_select:*:violation_of_primary`: **test bug** — key offsets collided.
- `dml:merge:v0:rows` `日本` -> `??`: **environment** — a code-page varchar column cannot hold it.
- **BUG 2** `dml:delete:v3:server_error:…collation` (also a plain SELECT, default settings): a WHERE comparing
  two string columns of different collations is pushed by the catalog scan's filter and fails with error 468
  (457 through a CASE). Repro: `repro/filter_two_collations.test`. Still generated: qdiff / dmldiff will find it again.
  (2026-11-27: fixed as #635.)
- **BUG 3** `err:o:only:…column_has` : `order_pushdown true` + `ORDER BY k, k` -> error 169.
  Repro: `repro/order_pushdown_duplicate_key.test`.
- BUG 1 repro: `repro/merge_set_bit_boolean_expression.test`.
- `dml:merge:*:missing_error:overflow`: **test** — eager DuckDB evaluation of a branch no row takes. Masked.

## Runs (4128e1ac, DuckDB v2.0.0-dev89484, SQL Server 2022 container)

| property | cases | result |
|---|---|---|
| qdiff | 600 + 400 + 3x150 | clean until the pushable mode / order variant; then BUG 3 |
| roundtrip | 300 + 3000 | clean after the three exclusions above |
| dmldiff | 200 + 300 + 400 + 2500 | BUG 1, BUG 2 |

Push rate of qdiff's queries: 9 of ~525 pushed whole before the pushable mode, 36 after (still low: next step).

## How to run

    make docker-up                       # repo root
    cd test/ephyra
    export MSSQL_TEST_PORT=1433          # the port `make docker-up` publishes (the driver's default is 14330)
    EPH_DB=ephyra0 cargo test --test qdiff -- --test-threads=1
    EPH_DB=ephyra1 cargo test --test roundtrip -- --test-threads=1
    EPH_DB=ephyra2 cargo test --test dmldiff -- --test-threads=1
    EPH_DB=ephyra5 cargo test --test spatial -- --test-threads=1
    # EPHYRA_TESTS / EPHYRA_SEED / EPHYRA_REPLAY as in ephyra's README; details of each
    # failure land in .ephyra/findings/<signature>.txt, refused writes in .ephyra/refusals/

`EPHYRA_SHRINK_MAX_STEPS=300` capped the shrinker in the runs of 2026-11-27 and 2026-12-01, after one run spun
for 25 hours. The harness fix of 2026-12-02 removed that spin's likely cause (a poisoned `Once`), so the cap is
not needed for a run to end; set it if a run stops making progress while it shrinks.

## 2026-11-27: uuid / binary comparisons added; rerun on main 6ddbcea5

Generator: `varbinary(8)` and `binary(4)` columns (class Bin), uuid values the server orders the other way
round, uuid / binary comparisons, IN and BETWEEN in the pushable mode too. Row signatures are split
(`rows:<variant>:uuid` / `:blob`).

Reproducers on 6ddbcea5: `filter_two_collations` (#635) and `order_pushdown_duplicate_key` (#637) pass;
`merge_set_bit_boolean_expression` (#636) still fails.

Runs (shrink steps capped, `EPHYRA_SHRINK_MAX_STEPS=300`): qdiff 1500, roundtrip 2000 (clean), dmldiff 2000.

- `rows:a` `binary(4) = '\x02'::BLOB` matching `0x02000000` (run on 4128e1ac): issue #639's trailing-zero case.
  The uuid range case of #639 has not come out under its own signature yet.
- **BUG 4** `dml:update:*:rows` and others: after an UPDATE of every row of a table (pushed whole through
  `mssql_dml`), a UTF-8 `char(5)` column is read back as `'b    '` (length 5, `c0 = 'b'` false) for the rest of
  the session; a new session reads `'b'`. Same on 4128e1ac. `repro/char_padded_after_pushed_update.test`.
- **BUG 5** `rows:a` `nc LIKE '%b'` on `nchar(5)`: no row, with remote pushdown on and off; `LIKE 'a_'` misses
  `'ab'` and `LIKE 'ab___'` matches it. The server matches the padded value, DuckDB reads it trimmed.
  Same on 4128e1ac. `repro/like_on_nchar_padding.test`.
- **BUG 6** `err:a:only:…arithmetic_overflow`: `WHERE (sm + sm) >= c` on `smallmoney` fails with 8115; the same
  sum as a result column works (DuckDB adds DECIMAL(10,4) wider). Same on 4128e1ac.
  `repro/smallmoney_sum_in_filter.test`. `dml:insert_select:*:server_error:…overflow…money` is the DML side:
  `money + 3` at the type's maximum, where a local DECIMAL(19,4) column holds the result (model limit, not a bug).
- `err:*:could_not_convert_timestamp_to_higher`: **DuckDB's own** — whether a TIMESTAMP constant past 2262 is cast
  to TIMESTAMP_NS depends on the plan; a local table errors too. Masked.
- A 500-case qdiff run spun for 25 hours inside ephyra's runner with no property call (CPU-bound, during
  shrinking). Not reproduced; runs since cap the shrink steps.

## 2026-12-01: rerun on main aac76d55; property 5 (spatial writes)

5. **spatial** (`tests/spatial.rs`) — a GEOMETRY written through DuckDB into a `geometry` / `geography` column
   is stored as the bytes the server's own `STGeomFromText` stores for the same text, on six write paths
   (INSERT VALUES as statements, INSERT BULK a row at a time, INSERT BULK of one chunk, CTAS, UPDATE pushed
   whole, UPDATE through the VALUES join), and the bulk-written table reads back as the text written.
   Source: docs/type-mapping.md, "Writing geometry / geography (spec 093 T6)": "written as the bytes SQL
   Server stores, MS-SSCLRT, built on the client", "Bytes equal the server's own (`STGeomFromWKB`) for every
   value of the G1 corpus a `GEOMETRY` holds, but two". Documented and not failed: the valid bit set where
   the server clears it (a line's rule "is not reproduced", a polygon "anything else is marked valid"); an
   invalid geography "the server writes in version 2"; a geography polygon is "the smaller part of the
   sphere". The reference for one is `dbo.eph_pick`: per polygon, of its rings as written and reversed,
   the direction whose `STArea()` is at most half the globe, with Z / M kept. (The first reference turned a
   value when its `EnvelopeAngle()` was past 90, which is wrong for a thin triangle 179 degrees wide: see
   the triage below.)
   A geography is compared on five of the six paths: CTAS creates `geometry`, so there is no geography
   reference for it. The read-back is not compared for a geography value holding a polygon, whose rings are
   turned on the way in.
   A write refused where the server reads the text, and a value stored where the server refuses the text,
   are failures to triage.

qdiff has a fifth variant `n`: the catalog scan with `mssql_scan_parameterize_filters = false`
(CLAUDE.md: "`false` restores literals" — the same rows either way).
dmldiff generates a boolean expression into a bit column of a MERGE again (#636 fixed in 8ca12f7b).

Build: main aac76d55 (release, DuckDB v2.0.0-dev1 label, extension 0.3.0), SQL Server 2022 container.

Reproducers on aac76d55: `merge_set_bit_boolean_expression` (#636), `filter_two_collations` (#635),
`order_pushdown_duplicate_key` (#637) pass. `char_padded_after_pushed_update`, `like_on_nchar_padding`,
`smallmoney_sum_in_filter` (all #653, open) still fail. #653 is masked in dmldiff (no `char(5)` / `nchar(5)`
target columns) and has its own signature in qdiff (`rows:<variant>:like_nchar`).

### Triage, spatial

- First run: 13 signatures in 60 cases. **Test bugs**, all of them but one:
  `SET mssql_insert_bcp_threshold = 0` is refused (minimum 1), so the "bulk" path was the statement path
  (now threshold 1 and a NULL row riding along); CTAS creates `geometry`, compared with a geography reference
  (not compared for geography now); the reference turned every wide geography with `ReorientObject()`, which
  also drops Z / M and turns lines (now `dbo.eph_pick`: per polygon, the rings as written or reversed, by
  `STArea()` against half the globe -- `EnvelopeAngle() > 90` was wrong for a thin triangle 179 degrees wide).
- **FINDING 7** (#706) `spatial:*:bytes:geog:polygon` (hand-reproduced, `repro/geography_polygon_across_antimeridian.test`):
  a geography polygon whose ring crosses the antimeridian is written with the ring reversed: the whole globe
  but the polygon (area 5.1e14 m2 for a 2 x 1 degree polygon), valid, flag 0x20 clear. Statement and bulk
  paths alike; a value read from the server and written back is turned too. The user documentation says
  "every polygon is written as the smaller part of the sphere"; specs/093 knows the cause ("A ring across the
  antimeridian is oriented by its planar area, as GDAL does: documented") but no user document mentions it.
  Whether it is a bug or a limit to document is the maintainers' call; the stored value is wrong either way.
  Masked in the property (`crosses_antimeridian`: neighbours more than 180 degrees of longitude apart).
- `spatial:*:bytes:geog:line` / `:polygon` with the reference in version 2 and flag 0x20: **minor, undocumented
  exception** (#707). For a valid geography spanning more than a hemisphere (LINESTRING (10 10, 10 45, 170 10); a
  polygon of 16 % of the globe) the server writes version 2 with 0x20 set, the client version 1 without.
  STEquals is true, area / length / distance / STContains / STBuffer agree; `EnvelopeCenter()` answers
  POINT (0 90) for the server's bytes and the real centre for the client's. The docs list two byte exceptions;
  this is a third. Not failed.
- `spatial:gs:bytes:multiline` `MULTILINESTRING ZM (EMPTY)`: a value with no point and a Z / M tag is stored
  with the Z / M flags set (0x07), where the server's text for it gives 0x04 (#707). Checked by hand on
  2026-12-02: HasZ / HasM answer 1 where the server's own value answers 0; STIsValid, STIsEmpty, STEquals,
  STAsBinary agree, and DuckDB reads the tag back. Not generated.
- `LINESTRING (2 89)`: the server refuses the text (24117), the client stores it marked invalid: **intended**
  (docs: a line with fewer than two distinct points is invalid).
- `POLYGON ((170 1, 170 45, 170 0, 170 1))` as geography: the client marks it invalid (docs: an all-collinear
  ring), the server calls it valid with the globe's area: **intended** (documented rule; the server's answer
  is its own).
- Geometry: no byte difference in any run beyond the documented valid-bit cases and the Z / M tag on a value
  with no point above (#707), which is no longer generated. About 65 % of the spatial cases are geometry.

### Triage, the other properties

- qdiff 400 + 1200 with the new `n` variant: only `rows:a:like_nchar` (#653).
- roundtrip 600: clean.
- dmldiff 400 + 1500: `dml:update:v2:rows` was #653's LIKE on nchar (then masked);
  `dml:update:*:server_error` (`money + k` at the type's maximum) and `dml:txn:server_error` (`smallmoney +
  smallmoney` into a smallmoney column): **model limit** (a local DECIMAL holds the sum);
  `dml:merge:*:missing_error:type_int…` (`WHEN MATCHED AND NULL THEN UPDATE SET intcol = bigcol`): **test** --
  DuckDB casts for a branch no row takes.

### Runs (aac76d55)

| property | cases | result |
|---|---|---|
| spatial | 60 + 150 + 400 + 600 + 700 | finding 7; the last run clean with it masked |
| qdiff | 400 + 1200 | #653 only |
| roundtrip | 600 | clean |
| dmldiff | 400 + 1500 | #653, model limits |

Reach: qdiff pushed whole 18 % of its queries (label "pushed whole"), still the weak spot. Spatial: about
15 values in 16 per case compared byte for byte on six paths; 14-17 % of cases held an antimeridian ring.

## 2026-12-02: review fixes; one more finding on aac76d55

Harness fixes after review: roundtrip fails on a setup error instead of calling every write a refusal (and a
missing server ends qdiff / roundtrip / spatial at once: a panic inside the `Once` poisoned it, every later
case failed on that and the runner spun -- the likely cause of the 25-hour run above); dmldiff checks that a
failed first statement leaves the table as it was; spatial accepts a missing row on the whole-statement paths
(gm, gc) only beside an error and a value refused elsewhere; `rows:<variant>:like_nchar` is decided from the
query's own LIKE operands; the spatial shrinker cannot bring back a Z / M tag on a value with no point.

Rerun after them: qdiff 300, roundtrip 400 (clean), dmldiff 400 (the three known model / test signatures),
spatial 250 (clean).

- **BUG 8** (#710) `err:a:only:…order_by` (hand-reproduced, default settings): `SELECT DISTINCT dense_rank() OVER
  (ORDER BY v) AS c0 FROM db.dbo.t ORDER BY 1` fails with SQL Server error 145 when pushed whole; the pushed
  ORDER BY repeats the window function, which the server does not take for the select-list item. Works without
  DISTINCT, without ORDER BY, and with `remote_pushdown false`. `repro/distinct_window_order_by.test`.
  Sent directly, any window function repeated in the ORDER BY of a DISTINCT fails with 145; `ORDER BY c0` (the
  alias) works.
