# Property-based testing of mssql-extension with Ephyra: report

Tested: `main` at 4128e1ac (release build of 2026-11-20, DuckDB `v2.0.0-dev89484`,
extension 0.3.0) against the repo's docker SQL Server 2022 (`make docker-up`).
Reruns on later commits are in the update sections at the end (6ddbcea5, aac76d55).

## What this is

[Ephyra](https://github.com/datadog-labs/ephyra) is a property-based testing
library: a generator builds random but valid inputs, a property says what must
hold for all of them, and a failure is shrunk to a small input that replays from
a seed. This directory is a small Rust crate that applies it to the extension.
It is not part of the build or of CI, and nothing in the extension depends on it.

Each generated case becomes one SQL script fed to `build/release/duckdb` in a
fresh process (so a crash or a hang ends only that case), and the outputs of the
variants are compared.

| Property | File | What must hold |
|---|---|---|
| `qdiff` | `tests/qdiff.rs` | A SELECT over catalog tables returns the same rows and column types on five variants: remote pushdown, the catalog scan, ORDER BY pushdown, literal filter constants, and DuckDB on a local copy. |
| `roundtrip` | `tests/roundtrip.rs` | Values written through DuckDB (CTAS and INSERT, bulk and statement paths) read back equal, or the write is refused by name. |
| `dmldiff` | `tests/dmldiff.rs` | A sequence of UPDATE / DELETE / INSERT / MERGE leaves a catalog table and a local DuckDB table with the same rows, under four setting variants, and inside a transaction in a quarter of the cases. |
| `spatial` | `tests/spatial.rs` | Added 2026-12-01 (see the last update): a geometry / geography written through DuckDB is stored as the server's own bytes. |
| crash | all four | No INTERNAL / FATAL error, no signal, no hang. |

`NOTES.md` has the source of each expectation, the variants of each property (what each letter and
number in a signature stands for), the masks in force, the full triage log and the run commands.

## Bugs found

Each had a sqllogictest in `repro/` that states the expected behaviour and failed
on 4128e1ac. They are outside `test/sql` on purpose, so the suite stays green.

**What becomes of a reproducer.** It stays in `repro/` while its bug is open. When the fix is on main with
a test of its own under `test/sql`, and a rerun here has seen the reproducer pass, the reproducer is
removed and the table below names the test that replaced it. Whoever fixes a bug writes that test in
`test/sql`; the file in `repro/` is not moved.

| Bug | Issue | Reproducer | Test on main |
|---|---|---|---|
| 1 | #635, fixed | removed (passed on 6ddbcea5) | `test/sql/catalog/filter_two_collations.test` |
| 2 | #636, fixed | removed (passed on aac76d55) | `test/sql/dml/merge_set_bit_boolean.test` |
| 3 | #637, fixed | removed (passed on 6ddbcea5) | `test/sql/catalog/order_pushdown_repeated_key.test` |
| 4-6 | #653, closed (#714) | kept: fails on aac76d55, not rerun on a main with the fix | `test/sql/catalog/char_repeated_value_trimmed.test`, `like_fixed_length_string.test`, `money_arithmetic_filter.test` |
| 7 | #706, closed (#720) | kept: fails on aac76d55, not rerun since | `test/sql/insert/insert_geography_antimeridian.test` |
| 8 | #710, closed (#718) | kept: fails on aac76d55, not rerun since | `test/sql/pushdown/remote_pushdown_distinct_window_order.test` |

1. **A WHERE comparing two string columns of different collations fails with
   error 468, on default settings** (#635; its reproducer was `repro/filter_two_collations.test`).
   `SELECT k FROM db.dbo.t WHERE v < u` gives `Cannot resolve the collation
   conflict …`; the same WHERE in a DELETE fails too. The catalog scan pushes the
   filter. The remote-pushdown writer already vetoes this case.
2. **`MERGE … WHEN MATCHED THEN UPDATE SET bitcol = <boolean expression>` fails
   with `SQL Server error 102: Incorrect syntax near '>'`**
   (#636; its reproducer was `repro/merge_set_bit_boolean_expression.test`). A comparison, AND / OR, or
   IS NULL (error 156); pushed and staged MERGE alike. The same value in an
   UPDATE works. Nothing is written.
3. **With `order_pushdown true`, `ORDER BY k, k` fails with error 169**
   (#637; its reproducer was `repro/order_pushdown_duplicate_key.test`). Opt-in setting only.

No existing issue was found for any of them, and none was filed at the time. They were filed later as
#635, #636 and #637.

## Looked like bugs, triaged as not

- Pushed string comparisons follow the column's collation and pad trailing
  spaces: documented (README, #272). The generator uses binary collations and no
  trailing spaces.
- Subnormal doubles and `-0.0` are stored as `0`, and a code-page `varchar` turns
  `日本` into `??`: SQL Server's own behaviour. Unlike NaN and infinity, neither
  is refused by name.
- A CTAS over the bulk path with a NaN reports the server's raw `OLE DB provider
  'STREAM' …` message where the statement path names the value: wording only.

## Runs

| Property | Cases | Result |
|---|---|---|
| `qdiff` | about 1,600 | bug 3 |
| `roundtrip` | 3,300 | clean after the exclusions above |
| `dmldiff` | 3,400 | bugs 1 and 2 |

## Limits

As of 4128e1ac, all four points; the later updates have their own.

- `qdiff` is weaker than its case count suggests: in the last measured run about
  36 of 525 generated queries were pushed whole to the server; the rest were
  vetoed and ran through the catalog scan. Raising that share is the next step.
- (As of 4128e1ac.) Bug 1 was still generated and bug 2 masked in the MERGE generator. Both are
  fixed since (#635, #636) and generated; see the updates below for what is masked now.
- Not covered yet: COPY, larger row counts, window functions and set operations
  under pushdown, the backup reader. (Window functions are generated since; finding 8 came from one.)
- Ephyra is a git dependency with no pinned revision beyond `Cargo.lock`, and
  its API is not frozen.

## Update, 2026-11-27: rerun on main 6ddbcea5

The generator now has `varbinary` / `binary` columns and uuid / binary comparisons (issue #639's
shapes); its binary trailing-zero case comes out of `qdiff`, its uuid range case has not yet.

Status of the first three bugs on 6ddbcea5: the collation filter (#635) and the duplicate ORDER BY
key (#637) are fixed, their reproducers pass. The MERGE bit assignment (#636) still fails.

Three more, each with a reproducer in `repro/` that fails on 6ddbcea5 and behaves the same on 4128e1ac:

4. **After an UPDATE of every row, a UTF-8 `char(n)` column is read back padded with spaces for the
   rest of the session** (`char_padded_after_pushed_update.test`): `'b    '`, length 5, and
   `c0 = 'b'` is false. A new session reads `'b'`.
5. **LIKE on an `nchar(n)` column matches the padded value** (`like_on_nchar_padding.test`):
   `nc LIKE '%b'` finds no row for `'ab'`, with remote pushdown on and off.
6. **A filter adding two `smallmoney` columns fails with error 8115** (`smallmoney_sum_in_filter.test`),
   where the same sum as a result column works.

No issue was found or filed for these three at the time. They were filed later as #653.

## Update, 2026-12-01: rerun on main aac76d55, and a new property for spatial writes

Build: `main` at aac76d55 (release), SQL Server 2022 container.

Status of the earlier bugs: #635, #636 and #637 are fixed (their reproducers pass). The three of #653 --
`char_padded_after_pushed_update`, `like_on_nchar_padding`, `smallmoney_sum_in_filter` -- still fail.

New property `spatial` (`tests/spatial.rs`), for spec 093 T6 (#698, merged the same day): a generated
geometry or geography (points, lines, polygons with holes, multi-types, nested collections, empties, Z / M)
is written through DuckDB on six paths -- INSERT VALUES as statements, INSERT BULK a row at a time, INSERT
BULK of one chunk, CTAS, an UPDATE pushed whole, an UPDATE through the VALUES join -- and the stored bytes
are compared with what the server's own `STGeomFromText` stores for the same text; the bulk-written table is
then read back and compared with the text written. Expectation: docs/type-mapping.md, "written as the bytes
SQL Server stores", "Bytes equal the server's own".

`qdiff` gained a variant with `mssql_scan_parameterize_filters = false`; `dmldiff` generates #636's shape again.

### Found

7. **A geography polygon across the antimeridian is written as the rest of the globe**
   (`repro/geography_polygon_across_antimeridian.test`, fails on aac76d55). `POLYGON ((179 0, -179 0, -179 1,
   179 1, 179 0))`, read from one table and inserted into another through DuckDB, is stored with its ring
   reversed: area 5.1e14 m2 instead of 24 619 km2, valid, the larger-than-a-hemisphere flag clear, and it no
   longer holds (180, 0.5). Statement and bulk paths alike. The user documentation says every polygon is
   written as the smaller part of the sphere; specs/093 records the cause as a choice ("oriented by its
   planar area, as GDAL does: documented"), but nothing a user reads mentions it. Filed as #706.

Minor, not failed: for a valid geography spanning more than a hemisphere (a long line, a wide polygon) the
server writes version 2 with flag 0x20, the client version 1 without it. Every method tried agrees except
`EnvelopeCenter()`. The docs name two byte exceptions; this is a third.

A geometry byte difference, failed once and then left out of the generator: a value with no points written
with a Z / M tag keeps the tag as flags (`HasZ` / `HasM` answer 1), which the server's own values never carry.
Both filed as #707.

Geometry (about 1,200 of the 1,900 cases; the rest are geography): no other difference from the server's
bytes beyond the documented valid-bit cases.

### Runs

| Property | Cases | Result |
|---|---|---|
| `spatial` | about 1,900 | finding 7; clean (700 cases) with it masked |
| `qdiff` | 1,600 | #653 only |
| `roundtrip` | 600 | clean |
| `dmldiff` | 1,900 | #653 and model limits (NOTES.md) |

### Limits

- `spatial` compares a geography on five of the six paths: CTAS creates `geometry`, so a geography has no
  reference there. The read-back is not compared for a geography value that holds a polygon, whose rings are
  turned on the way in. About a third of the cases are geography, so a fault in a geography CTAS or in
  reading such a polygon back would not show.
- `spatial` does not cover COPY, a staged MERGE / `#stage`, `geometry_as 'wkb'` / `'native'`,
  `spatial_validate`, SRIDs other than 0 / 4326, or `-0` and non-finite coordinates. Geography rings across
  the antimeridian are not compared (finding 7), so another fault there would be hidden. A value with no
  point is always written without a Z / M tag (#707).
- `dmldiff` no longer has `char(5)` / `nchar(5)` target columns (#653); `qdiff` files #653's LIKE under its
  own signature. Bugs 4-6 (#653) are otherwise still generated.
- `qdiff` still pushes only 18 % of its queries whole.
- Not covered: the backup reader, sql_variant / vector / hierarchyid reads.

## Update, 2026-12-02: one more on aac76d55

8. **`SELECT DISTINCT` of a window function with `ORDER BY` on it fails with SQL Server error 145**
   (`repro/distinct_window_order_by.test`), on default settings: `SELECT DISTINCT dense_rank() OVER (ORDER BY v)
   AS c0 FROM db.dbo.t ORDER BY 1`. The pushed statement repeats the window function as the ORDER BY key, which
   the server does not take for the select-list item under DISTINCT. Filed as #710.

It came out of a 300-case `qdiff` rerun after harness fixes made in review (NOTES.md); `roundtrip` (400) and
`spatial` (250) were clean, `dmldiff` (400) showed only its known model limits.
