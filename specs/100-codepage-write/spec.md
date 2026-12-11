# Spec 100: strings written in the server's code page

Status: **draft**, 2026-12-10. The owner raised it the same day: "мы теоретически можем сделать обратное кодирование
duckdb varchar utf-8 к code page сервера; кроме того, чтобы избежать MAX, можно привести к типу MSSQL_VARCHAR". Its
timing (this release or the next) is open: "спеку сделаем, но посмотрим по таймингу" (and, on DQ-2, still being weighed
against the release). The owner answered DQ-1 and DQ-3 the same day (below). It builds spec 091's deferred encode
direction (091 D7: `AsServer` / `Refuse`, its fuzz oracle) and representability (091 D8: `CodePageCanEncode` from the
server), and gives them their first caller, the bulk load. Markers as in 085.

## Problem

A DuckDB `VARCHAR` is UTF-8. A SQL Server `varchar` / `char` column stores its collation's code page, or UTF-8 under
a `_UTF8` collation. Every write path but the last sends a code-page column's values as `nvarchar` (UTF-16), and the
server converts them on the way in:

| target column | `INSERT BULK` declares (measured 2026-12-10, main) |
|---|---|
| `varchar(max)` | `nvarchar(max)` |
| `varchar(100)` | `nvarchar(100)` |
| `varchar(8000)` | `nvarchar(max)` -- 2 x 8000 bytes past `nvarchar`'s 4000 characters, so PLP |
| `char(10)` | `nvarchar(10)` |
| `varchar(100) COLLATE ..._UTF8` | `varchar(100) COLLATE ..._UTF8` -- the bytes as DuckDB holds them |
| `nvarchar(100)` | `nvarchar(100)` |

So a code-page column's ASCII text travels at twice its size. Measured on the same INSERT of 21,000 values of 19,200
ASCII characters (403 MB), SQL Server 2022 on this Mac, three runs each, interleaved:

| target | on the wire | bytes sent | time |
|---|---|---|---|
| `varchar(max)`, CP1252 | `nvarchar(max)`, converted by the server | 807 MB | 6.06-6.28 s |
| `nvarchar(max)` | `nvarchar(max)` | 807 MB | 5.82-5.88 s |
| `varchar(max)`, UTF-8 collation | `varchar(max)`, DuckDB's bytes | 404 MB | 2.91-3.11 s |

Bytes sent are both bulk-load writers' `bytes_sent` (`MSSQL_COUNTERS`), in 10^6 bytes; the first draft took one
writer's, in MiB (695 and 348; review of #775).

The server's own conversion costs 0.2-0.4 s of the 6. The rest is the second byte of every character, on the wire
and through the server's bulk-load path. A code-page column sent as its code page's bytes is expected near the UTF-8
column's 3 s (to be measured by task 3's prototype).

The second cost is `varchar(n > 4000)` going as `nvarchar(max)`: PLP framing for a bounded column. With the bytes
sent as the column's own type, `varchar(n)` up to 8000 is never MAX. That is the owner's `MSSQL_VARCHAR` point: a
source typed `MSSQL_VARCHAR(n)` (a cast, or a column read from SQL Server) is created and sent as `varchar(n)`.

## What the server does (measured 2026-12-10, SQL Server 2022)

**The conversion, code point by code point** (`measure/conversion_classes.sql`: every BMP code point but the
surrogates, `CONVERT(varchar(8), NCHAR(cp) COLLATE c)`):

| code page (collation) | exact | best fit | `?` |
|---|---|---|---|
| 1252 (`SQL_Latin1_General_CP1_CI_AS`, `Latin1_General_100_CI_AS`: equal) | 256 | 441 | 62,791 |
| 437 (`SQL_Latin1_General_CP437_CI_AS`) | 256 | 472 | 62,760 |
| 850 (`SQL_Latin1_General_CP850_CI_AS`) | 256 | 468 | 62,764 |
| 1250 (`Czech_100_CI_AS`) | 256 | 435 | 62,797 |
| 1251 (`Cyrillic_General_100_CI_AS`) | 256 | 383 | 62,849 |
| 1253 (`Greek_100_CI_AS`) | 256 | 365 | 62,867 |
| 1254 (`Turkish_100_CI_AS`) | 256 | 437 | 62,795 |
| 1255 (`Hebrew_100_CI_AS`) | 256 | 95 | 63,137 |
| 1256 (`Arabic_100_CI_AS`) | 256 | 287 | 62,945 |
| 1257 (`Estonian_100_CI_AS`) | 256 | 93 | 63,139 |
| 1258 (`Vietnamese_100_CI_AS`) | 256 | 93 | 63,139 |
| 874 (`Thai_100_CI_AS`) | 256 | 137 | 63,095 |
| 932 (`Japanese_XJIS_140_CI_AS`) | 9,402 (9,206 of two bytes) | 85 | 54,001 |
| 936 (`Chinese_PRC_90_CI_AS`) | 24,070 (23,940 of two bytes) | 412 | 39,006 |
| 949 (`Korean_100_CI_AS`) | 17,366 (17,236 of two bytes) | 394 | 45,728 |
| 950 (`Chinese_Taiwan_Stroke_90_CI_AS`) | 19,840 | 480 | 43,168 |

- **Best fit, not only `?`** (091 F5): `U+0100 Ā -> A` on 1252, `U+00A5 ¥ -> 0x5C` on 932, `U+FF01 ！ -> !` on
  1255 / 1257 / 1258. The page's Windows best-fit table, as `WideCharToMultiByte` applies it.
- **By the code page, not by the collation:** the SQL and the Windows collation of 1252 give the same bytes.
- **A supplementary character** (U+1F600, two UTF-16 units) becomes `??` (0x3F3F) in a code page, one `?` per unit,
  and its four UTF-8 bytes under a UTF-8 collation.

**The bulk load stores exactly what `CONVERT` gives.** Every BMP code point (63,487 values) was loaded through
today's path (`nvarchar` on the wire, the server converting) into `varchar(4)` columns of 1252, 1251 and 932. Their
stored bytes against `CONVERT(varchar(8), NCHAR(id) COLLATE c)` gave 0 differences in each. So a table generated from
`CONVERT` reproduces what the bulk load stores today, byte for byte.

## The types and settings it follows (spec 060, 092)

A string column's wire type is decided by its **target** type: the column's own when the table exists (read from
the server by the target resolver), else the type the creating path gives it. The DuckDB side states that type
through spec 060's `MSSQL_VARCHAR(n[, 'collation'])` / `MSSQL_NVARCHAR(n)` (`{unicode, length, collation}` on the
`LogicalType`, `n` 0 or `'MAX'` for MAX), or through the settings for an unannotated `VARCHAR`:

| source and setting | the column (created or existing) | on the wire today | under spec 100 |
|---|---|---|---|
| an existing `varchar(n)` / `char(n)`, code-page collation | as it is | `nvarchar(n)` (2n bytes on the wire), `nvarchar(max)` past 4000, converted by the server | **`varchar(n)` / `char(n)` with its collation, the page's bytes (D1)** |
| an existing `varchar(n)`, UTF-8 collation | as it is | `varchar(n)` with it, UTF-8 bytes | unchanged |
| an existing `nvarchar(n)` / `nchar(n)` | as it is | `nvarchar` / `nchar` | unchanged |
| CTAS / COPY, unannotated `VARCHAR`, `mssql_ctas_text_type = 'NVARCHAR'` (the default) | `nvarchar(mssql_default_string_length)`, 0 = MAX | `nvarchar` | unchanged |
| the same, `mssql_ctas_text_type = 'VARCHAR'`, UTF8SUPPORT granted | `varchar(len) COLLATE mssql_utf8_collation` | UTF-8 bytes | unchanged |
| the same, `mssql_ctas_text_type = 'VARCHAR'`, no UTF8SUPPORT or `mssql_utf8_collation = ''` over a code-page database | `varchar(len)`, the database's code page | `nvarchar`, the server's conversion (`?` / best fit, silently: the setting's own warning) | **the page's bytes (D1); D7 decides about what does not fit** |
| `MSSQL_VARCHAR(n, 'c')`, `c` a code page | `varchar(n) COLLATE c` | `nvarchar(n)`, `nvarchar(max)` past 4000 | **`varchar(n) COLLATE c`, its bytes** |
| `MSSQL_VARCHAR(n, 'c')`, `c` UTF-8 | `varchar(n) COLLATE c` | UTF-8 bytes | unchanged |
| `MSSQL_VARCHAR(n)`, no collation | `varchar(n)`, the database's collation | as its collation's row above | as its collation's row above |
| `MSSQL_NVARCHAR(n)` | `nvarchar(n)` | `nvarchar` | unchanged |

- **A value read from SQL Server and written back.** `mssql_catalog_native_types` (default true) reports an
  attached code-page `varchar` as `MSSQL_VARCHAR(n, 'c')`. Its values are UTF-8, transcoded by the catalog (spec 092
  D7), so a CTAS or an INSERT of it into a column of the same page encodes them back.
  - **The round trip.** It gives the bytes read for every value, but for 091 F14's 932 / 950 sequences that read
    as one character, which the server's own encode writes one way. That is 091 D7's oracle:
    `decode(encode(decode(x))) == decode(x)`.
- **`n` counts what the column counts.**
  - **Today.** For a `varchar` that is bytes of its page (or of UTF-8), and today's encoder bounds it permissively
    on the wire's UTF-16 (2n, spec 060's `GetTDSMaxLength`), the server refusing what does not fit.
  - **Under spec 100.** The bound is the encoded bytes, exact, so a value past `n` is refused by name on the client
    (D4).
- **`mssql_client_transcode` (the catalog's `client_transcode`) governs both directions (D6).** On, the default, a
  code-page column is read by spec 092's kernels and written by D1's. Off, reads take the server's conversion as
  before 092 and writes stay `nvarchar`, as today. One switch for "the client does the code-page work", fixed at
  ATTACH. A catalog never mixes the two forms of one direction.
- **`mssql_utf8_support`** decides only the UTF-8 rows above, as today. A code-page `varchar` needs no login
  feature: TDS 7.x always carries a `varchar` with its 5-byte collation.

## Decisions (proposed)

- **D1 -- the bytes the server would store, made on the client.** A `varchar` / `char` target of a code-page
  collation is declared in `INSERT BULK` as its own type with its collation. Its values are encoded on the client
  into the code page as the server's conversion would: exact, best fit and `?` alike (091 D7 `AsServer`). What lands
  is what lands today, without the second byte on the wire and without the server's conversion.
  - **Taken, then tested: the server converts each UTF-16 unit alone.** The measurement loaded one code point a
    row. A letter beside a combining mark, a surrogate pair between other characters, ASCII and double-byte runs
    mixed, and a value of exactly `n` encoded bytes are testing 2's string-level check (review of #775).
- **D2 -- the tables from the server, as 091's.** `tools/code_pages/generate.py` asks the server for every BMP code
  point of every page: the bytes `CONVERT` gives and whether they round-trip (091 D8's representability). The data
  is committed beside 091's, and `emit_tables.py` emits:
  - per page, an encode table. Single-byte pages need a byte per code point, stored sparse: the `?` default and
    the exact and best-fit entries (at most 24,500 on a page). Double-byte pages need one or two bytes.
  - a representability bitset (8 KB a page, 091 D8). `CodePageCanEncode` then answers from it for every page, and
    `src/catalog/mssql_code_page.cpp` goes (091 Follow-ups 3).
  - and it asserts, for every entry of every page, best fit and `?` included, that the encoded length is at most
    the character's UTF-8 length (D3's bound).
- **D3 -- the kernel: columnar and vectorized, as fast as the hardware allows (the owner, 2026-12-10); the
  compiler's vectorization first, intrinsics where measured to be needed.**
  - **A column at a time.** One call a column a chunk (or a slice of one, spec 099 D7), as every BCP kernel
    (`PlanColumn` / `ScatterBlock`) and 091 / 092's decode kernels: no per-value path, no per-row dispatch (the
    project's rule), the page's table resolved once a column.
  - **Step 1, portable C++ written for the compiler's vectorizer.**
    - **What it vectorizes.** Uniform loops with no data-dependent stride, which clang and GCC vectorize at the
      baseline ISA (SSE2 on x86-64, NEON on arm64):
      - an ASCII run's copy and its test (every page maps U+0000-U+007F to itself, which the generator asserts);
      - a value's code points (the bytes that are not `10xxxxxx`) and its 4-byte leads, which give a single-byte
        page's output length.
      The codec does this already where it suffices (`WidenAscii`, `string_codec.cpp`, a plain loop vectorized at its
      call site).
    - **Checked, not assumed.** `-Rpass=loop-vectorize` on clang, `-fopt-info-vec` on GCC; the build fails the
      kernel's test if a loop it relies on stops vectorizing.
    - **What it cannot vectorize, scalar in the same loop.** A non-ASCII UTF-8 sequence is decoded to its code
      point and looked up: a direct 2048-entry table for two-byte UTF-8 on a single-byte page, a sparse one for
      three-byte, 091 follow-up 2's lead / trail table on a double-byte page. A supplementary character gives `??`.
  - **Step 2, measured as a gate (testing 3).** GB/s per class of text -- ASCII, Latin-1-heavy, Cyrillic, Thai,
    CJK -- against today's path, simdutf's UTF-8 -> UTF-16 on the same data. The kernel is to be no slower per input
    byte.
  - **Step 3, intrinsics only where step 2 fails.**
    - **Why the compiler is not enough there.** The variable-length decode has a data-dependent stride; table
      lookups are byte shuffles (`vqtbx` on NEON, `pshufb` on x86) that no vectorizer emits from an indexed array;
      the output's compaction needs shuffle tables. AVX2 needs runtime dispatch: the build's baseline is SSE2, and
      MSVC has no `target_clones`.
    - **What 091 measured for the decode direction.** Its single-byte pages run hand-written NEON at 0.74-0.98x
      simdutf, and 874 went from 20 ns to 7.5 ns a value once specialised (D5a). Its double-byte decode, scalar, is
      11.6x simdutf.
    - **So the expectation.** Intrinsics for the non-ASCII text of single-byte pages (091's `vqtbx` planes and their
      per-page specialisation, reversed); the double-byte pages possibly scalar, since there the wire saves least.
      The numbers decide.
    - **The rule.** A class that still misses the gate keeps `nvarchar`, as today, until it passes.
  - **Lengths before bytes, without a second encode.** BCP needs each value's length ahead of its bytes (a 2-byte
    prefix, or PLP's 8).
    - On a single-byte page the length is step 1's count: code points plus one for each supplementary character.
    - On a double-byte page the column is encoded once into the column's staging with its lengths, then scattered
      into the rows: a copy, not a second encode.
  - **Output never longer than input.** A character's encoding is at most its UTF-8 length:
    - on a single-byte page, 1 byte for a BMP character (1-3 bytes of UTF-8) and `??` for a supplementary one (4);
    - on a double-byte page, at most 2 bytes, and a character of 2 UTF-8 bytes can take both (Cyrillic, Greek, `§`
      on 932 / 936).

    So the column's staging is bounded by its input, with no sizing pass (spec 099 D2's concern does not arise).
    The bound holds for best fit and `?` too, which 091 D8 does not cover: D2's emitter asserts it.
- **D4 -- `varchar(n)` stays `varchar(n)`** (the table of types above).
  - **The inline limit.** TDS has one inline limit for a value, 8000 bytes, with a 2-byte length; past it a type is
    MAX and its values PLP (8 bytes of total length, 4 a chunk, 4 of terminator).
    - **`varchar(n)` in its page's bytes** fits the limit for every `n` up to 8000, so it is never PLP.
    - **As `nvarchar` (UTF-16)** the limit holds 4000 characters. So today a `varchar(n)` with `4000 < n <= 8000`
      goes as `nvarchar(max)`, PLP, for a bounded column.
    - **Under D1** only a true `varchar(max)` is PLP. A `varchar(n <= 8000)` also saves PLP's framing, about 14 bytes
      a value.
  - **Bounded targets.** A bounded target up to 8000 is declared `varchar(n)`, not `nvarchar(max)`, and a `char(n)`
    as `char(n)`.
  - **The `MSSQL_VARCHAR(n)` source.** It carries its code page through CTAS and COPY into a new table: the table is
    created `varchar(n)` with the database's collation, as today, and now sent as such.
  - **A value past n** is refused by name. The bound is checked on the encoded bytes, which the server counts, not on
    UTF-8; today the server refuses it, the client's bound on the wire's UTF-16 (2n) being permissive.
  - **`mssql_default_string_length`** keeps its rule: an unannotated column past the inline limit is MAX (4000 for
    `nvarchar`, 8000 for `varchar`).
- **D5 -- the paths.**
  - **Every bulk load:** COPY, CTAS, an INSERT past its threshold, the `#stage` fill (spec 080 D3) and a staged
    MERGE's `#src` (080 PR 4b). The staged tables take the target's type and collation too (DQ-3, the owner: "нет
    смысла оставлять" `nvarchar`):
    - `#stage`'s keys are the target's own values, read through the catalog and encoded back. They are the stored
      bytes for every value but 091 F14's sequences: on 932, 396 characters read from two or more byte sequences,
      on 950, 10, and the encode writes one. The staged join matches string keys by bytes, so a key stored in the
      other sequence misses its row. Today's path is expected to miss it too, since the server's conversion writes
      the same one sequence: parity, not a round trip (testing 2 checks it, before and after). Its SET values are
      written as any column's.
    - **`#src`, by use, not by clause** (review of #775). A `#src` column is written in a target column's type and
      page only where its sole use is the value assigned (SET / INSERT) to that column, or to several of the same type
      and collation. Any other stays as today:
      - **compared by the server**, in `ON`, a `WHEN ... AND` condition or a `CASE` in `SET`
        (`MergeRewriter::Split` declares a source value like-target wherever it meets a target column directly):
        `nvarchar`, `LikeTargetOf`'s form. A source value best-fitted into the page would match a target value
        DuckDB's comparison does not (091 F5: `'Łukasz'` would match `'Lukasz'`), and `#src` exists so that the
        server compares as DuckDB does (confirmed by the owner for `ON`; the same reason holds for every
        comparison);
      - **read inside a T-SQL expression, or feeding columns of two pages** (a deduplicated expression):
        CTAS-typed (`TypeSrcColumns`), with no one target column to take a page from.
  - **Not the VALUES statements.** A batch's text is UTF-16. A non-`N` literal in it is converted by the database's
    collation, not the column's, so the statements keep `N'...'`.
  - **RPC parameters, later.** A parameter can be `varchar` with a collation; it is spec 083's encoder's to take
    when the filters' constants want it (091 D8 already decides which ones can).
- **D6 -- when the client does not encode.** A column is sent as `nvarchar`, as today, when:
  - its catalog's `client_transcode` is off;
  - its code page has no table (a collation whose page the generator does not cover);
  - its collation is one the wire key does not map (spec 092 D1).

  The decision is made once per column at bind. The UTF-8 collations are already bytes, and stay so.
- **D7 -- lossy characters: as today (DQ-1, the owner).** A character the page cannot hold is best-fitted or made
  `?`, as the server does today: silently, the same bytes (D1). No setting. 091 D7's `Refuse` mode stays the
  generator's and the tests' (representability), not a write mode.

## Questions, answered by the owner (2026-12-10)

- **DQ-1.** Lossy characters: parity only, or a setting (`'allow' | 'warn' | 'error'`)? **As today** (D7).
- **DQ-2.** Timing: this release, or after it? **Open:** the owner is weighing the release.
- **DQ-3.** Should the staged `#stage` / `#src` keep `nvarchar` in the first step? **No: no reason to keep it** (D5),
  with the exception of a `#src` column the MERGE's `ON` compares, which stays `nvarchar` (confirmed). The review of
  #775 widened the exception to every use the server compares or computes with, for the same reason (D5).
- **The kernel's speed (the owner):** as fast as possible, vectorized and by column. The compiler's vectorization
  first, intrinsics only where the gate measures them needed (D3, testing 3).

## Testing and acceptance

1. **The tables against the server, offline.** For every page, every BMP code point through the kernel equals the
   generator's recorded `CONVERT` bytes (`make test-code-page`, extended), and the fuzz oracle of 091 D7 holds:
   `decode(encode(decode(x))) == decode(x)`.
2. **The bulk load against the server, live.**
   - The measurement above becomes a test: every BMP code point loaded into a `varchar` column of each page, now as
     the page's bytes, its stored bytes equal to `CONVERT`'s (0 differences).
   - The same with a column of each kind: `char(n)`, `varchar(n)`, `varchar(max)`, `varchar(8000)`.
   - **Strings, not only code points.** Seeded multi-character values a page -- a letter and a combining mark, a
     surrogate pair between other characters, ASCII and double-byte runs mixed, values of exactly `n` and `n + 1`
     encoded bytes -- loaded through today's `nvarchar` path and as the page's bytes, their stored bytes equal (and
     `n + 1` refused by name, D4).
   - **The staged tables.** A staged UPDATE / DELETE over a 932 key stored in its other byte sequence (091 F14),
     before and after: the same rows matched. A staged MERGE with a conditional `WHEN MATCHED AND s.name = t.name
     THEN DELETE` on a 1250 column, `'Łukasz'` against `'Lukasz'`: no row deleted, as in DuckDB.
   - The oracle lane on 2017-2025, since a page's best-fit table could differ by version: the generator's data per
     version, diffed.
3. **The speed, as a gate.**
   - **The kernel** (`make bench-code-page-encode`, beside 091's `bench-code-page`): GB/s for ASCII, Latin-1-heavy,
     Cyrillic and CJK text, a column of 2048 values of 16 B / 1 KB / 64 KB each, on M4 (NEON) and on x86-64 in CI
     (SSE2 / AVX2). Against simdutf's UTF-8 -> UTF-16 on the same data: no slower per input byte.
   - **The load, A/B against main,** interleaved as spec 099 measured: the INSERT above (CP1252 `varchar(max)`,
     expected near the UTF-8 column's 3 s from 6), a table of narrow code-page columns, and a CJK table on 932.
4. **The fallback.** A collation with no table loads as `nvarchar`, its rows as today.

## Tasks

1. **The generator's encode answers and representability, every page, and their data committed** (D2, 091 D8).
   2 d.
2. **The emitter's encode tables and bitsets, the kernel and its tests, `CodePageCanEncode` over the bitsets**
   (D2, D3; the #361 answer diff of 091 D8).
   - D3's steps 1-2: the portable kernel, its vectorization checked, and its benchmark against the gate. 3 d.
   - Step 3, intrinsics for the classes that miss it, as measured: 0-2 d.
3. **The bulk load.** The target resolver declares a code-page column as its own type with its collation; the BCP
   encoder takes the kernel; D4's bounds; D6's fallback (`client_transcode` among it); the A/B. 2.5 d.
4. **The staged tables** (D5): `#stage` and `#src` in the target's types, a `#src` column only by its use (one the
   server compares or computes with as today); their tests (the staged UPDATE / DELETE / MERGE suites over code-page
   columns, testing 2's staged cases). 1 d.
5. **Tests, the oracle lane's per-version data, docs** (DATAMODEL, CHANGELOG). 1.5 d.

About 10-12 days, in two PRs: 1-2 (tables and kernel, no caller but `CodePageCanEncode`), 3-5 (the write path).

## Risks

- **A page's best fit differing by server version or OS.** The tables are generated per version (the oracle lane),
  and a difference fails the lane.
- **A collation's code page mapped wrong.** That would write wrong bytes silently. The mapping is spec 092 D1's,
  checked against a live server (`make code-pages-check-wire`). The live test of every code point per page (testing
  2) is what catches a wrong one.
- **A target's collation unknown at bind** (a column of a table created in the same transaction, a remote-pushdown
  vehicle) falls back to `nvarchar` (D6): never a guess.

## References

- Spec 091 D7 / D8, F5, F14, Follow-ups 3 and 5; spec 092 D1 (wire keys), D4 (`client_transcode`); spec 060 (target
  string types, `MSSQL_VARCHAR`); spec 080 D3 (`#stage`), 080 PR 4b (`#src`); spec 083 (RPC parameters); spec 099
  (the write path's memory, where the doubled bytes were measured).
- `measure/conversion_classes.sql`: the conversion table above.
