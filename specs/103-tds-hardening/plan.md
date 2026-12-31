# Implementation Plan: the TDS client hardened against a hostile server or path

**Branch**: `spec/103-tds-hardening` | **Date**: 2026-12-29 | **Spec**: [spec.md](spec.md) (PR #981)

**Input**: Feature specification from `specs/103-tds-hardening/spec.md`

## Summary

Close the scan's 16 findings without slowing the scan path. A value the server sends is checked where its shape is
decided: the COLMETADATA parse, the binding of a result set to its target vectors, the packet header. It is not
checked per row. Seven independent PRs. PR 1 to PR 3 (memory safety, process abort, SQL injection) depend on no
owner question and go first. DQ-1 to DQ-5 are answered (2026-12-30); PR 7 still waits on one measurement (research R9).

## Technical Context

**Language/Version**: C++ compiled as C++11 with DuckDB's standard (CLAUDE.md, "ODR errors"): no structured
bindings, no `std::optional`.

**Primary Dependencies**: DuckDB `v2.0.1` (pinned), simdutf (already linked), OpenSSL (vcpkg, static), MIT GSSAPI
through the `gssapi_runtime` shim, Windows SSPI / CryptoAPI, macOS Security.framework.

**Storage**: N/A.

**Testing**: standalone C++ test programs (`test/cpp/`, `STANDALONE_TEST_SOURCES`, `make test-cpp`; no Catch2),
SQLLogicTest (`test/sql/`, `make test`, `scripts/ci/test_db.sh`), libFuzzer / AFL++ harnesses (`fuzz/`;
`make fuzz-encode-replay` for the ones that link DuckDB), the Kerberos compose stack (`test/kerberos/`).

**Target Platform**: Linux (GCC), macOS (Clang), Windows (MSVC, MinGW).

**Project Type**: a loadable DuckDB extension (a library).

**Performance Goals**: no measurable change in client CPU on the scan path, BCP or SQL text encoding. Measured with
`make bench-materialize`, `test/bench/bench_live_server.sh` and `test/bench/bench_codec_e2e.sh`, three interleaved
runs each way (research R3).

**Constraints**: every new check is O(1) per result set, per packet or per identifier; none is per value on the
staged path (spec P1-P5). The per-value decoders keep `GetDataMutableUnsafe` (spec 069); D3 adds a size compare per
value on the per-value path only, measured. `mssql_identifier.hpp` stays header-only.

**Scale/Scope**: about 25 source files across `src/tds`, `src/codec`, `src/query`, `src/dml`, `src/catalog`,
`src/copy`, `src/azure`, `src/connection`; one new fuzz harness (`fuzz_returning_parser`); about 20 new test cases.

No NEEDS CLARIFICATION remains for PR 1 to PR 3. Research R9 (which channel binding SQL Server checks) is answered
for TLS 1.2 by the clients' sources (`tls-unique`, spec D14); TLS 1.3 is a measurement PR 7 starts with (T062), and
it blocks only PR 7.

## Constitution Check

*Gate before Phase 0, re-checked after Phase 1 (below).*

| principle | how this spec meets it | status |
|---|---|---|
| I. Native and Open | no new library; channel bindings use the GSSAPI and SSPI already loaded | pass |
| II. Streaming First | the attention drain keeps two packets, not the remainder; the control cap bounds memory per message, not per result; the scan path is untouched | pass, and it closes an unbounded buffer (F5) |
| III. Correctness over Convenience | every new outcome is an explicit, named failure in place of silent corruption or an abort (contracts/behaviour.md) | pass |
| IV. Explicit State Machines | the two new paths into `Disconnected` (frame out of range, message over cap) are drawn in data-model.md § 4 and each has a test; a cancelled connection stays reusable | pass |
| V. DuckDB-Native UX | no new SQL surface; refusals name the column / option in DuckDB terms | pass |
| VI. Incremental Delivery | seven PRs, each usable and tested alone; ordered by severity and by dependence on owner decisions | pass |
| Version baseline (2019+, UTF-16LE text) | D7 keeps UTF-16LE and fixes the ill-formed case only | pass |

No violation, so Complexity Tracking is empty.

**Post-design re-check:** the data model adds no buffering (II) and no state without a transition test (IV). The
contract adds no surface (V). All pass.

## Project Structure

### Documentation (this feature)

```text
specs/103-tds-hardening/
├── spec.md              # the decisions D1-D14, PRs, tests, questions
├── plan.md              # this file
├── research.md          # R1-R10
├── data-model.md        # validation rules, bounds, state transitions
├── quickstart.md        # how to check each PR
└── contracts/
    └── behaviour.md     # user-visible outcomes and internal signatures
```

### Source Code (repository root)

```text
src/
├── tds/
│   ├── tds_column_metadata.cpp     # PR 1: CheckDeclaration's BYTE_LENGTH widths (D2)
│   ├── tds_socket.cpp              # PR 2: BufferedPacket upper bound, ReceiveMessage cap (D4, D5)
│   ├── tds_connection.cpp          # PR 2: callers' caps, attention drain (D5); PR 4: routed IP refusal (D11)
│   ├── encoding/
│   │   ├── type_converter.cpp      # PR 1: D_ASSERT beside the dispatch (D1)
│   │   └── utf16.cpp               # PR 3: NextScalar, the three legacy functions (D7)
│   ├── tls/tds_tls_impl.cpp        # PR 6: trust import filters (D13); PR 7: peer cert hash (D14)
│   └── auth/
│       ├── auth_strategy_factory.cpp   # PR 4: forward-confirmed PTR, per-catalog cache (D11)
│       ├── krb5_authenticator.cpp      # PR 7
│       └── winsspi_authenticator.cpp   # PR 7
├── codec/
│   ├── staging/column_ops.cpp      # PR 1: RequireWritableTarget (D1)
│   ├── integer_codec.cpp, float_codec.cpp, money_codec.cpp,
│   │   datetime_codec.cpp, boolean_codec.cpp, uuid_codec.cpp   # PR 1: width branch (D3), stride guard (D2)
├── include/query/mssql_identifier.hpp  # PR 3: inline IsWellFormedUtf8, header-only (D8)
├── dml/insert/mssql_returning_parser.cpp   # PR 1: guard before decode (D1)
├── query/
│   ├── mssql_result_stream.cpp     # PR 1: guard in SetTargetVectors / before the first chunk (D1); PR 2: destructor (D6)
├── mssql_functions.cpp             # PR 2: ~MSSQLPreparedSession (D6)
├── catalog/mssql_column_info.cpp   # PR 1: MapDecimal (D9)
├── copy/target_resolver.cpp        # PR 1: FromServerColumn (D9)
├── mssql_connection_info.cpp       # PR 4: Browser host ignored (D10)
└── azure/ (cli token source, after #888)   # PR 5 (D12)

test/cpp/                           # unit tests per PR (spec § Tests)
fuzz/fuzz_returning_parser.cc       # PR 1: new
fuzz/fuzz_utf16.cc                  # PR 3: extended
Kerberos.md                         # PR 1: lines 826-828 corrected (D14's note)
```

**Structure Decision**: the existing layout. Every change sits in the file that owns the input it checks. No new
extension source file; one new fuzz harness.

## Order and dependencies

```text
PR 1 (D1 D2 D3 D9)  ─┐
PR 2 (D4 D5 D6)      ├─ before 0.4.0; PR 2 after #925; each with before/after numbers
PR 3 (D7 D8)        ─┘
PR 4 (D10 D11)      ── after the 096 stack; D10 release-blocking
PR 5 (D12)          ── after #888 merges
PR 6 (D13)          ── after 0.4.0
PR 7 (D14)          ── after 0.4.0, starts with R9's measurement
```

Each PR updates `DATAMODEL.md` where it changes an invariant: PR 2 (the connection's bounded reads), PR 1 (the
per-value path's type rule). It also adds its entry to `CHANGELOG.md`.

## Complexity Tracking

None.
