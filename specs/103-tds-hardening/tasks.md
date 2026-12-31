---
description: "Task list for spec 103: the TDS client hardened against a hostile server or path (second revision)"
---

# Tasks: the TDS client hardened against a hostile server or path

**Input**: `specs/103-tds-hardening/`: spec.md (D1-D14, § Tests, second revision), plan.md, research.md (R1-R10),
data-model.md, contracts/behaviour.md, quickstart.md

**Tests**: requested by spec § Tests. Each story writes its tests first and sees them fail on main before the fix,
except where a task says the case already holds on main.

**Organization**: one user story per PR of the spec. A story is one pull request, independently mergeable.

| story | spec PR | decisions | findings | who | when |
|---|---|---|---|---|---|
| US1 | PR 1 | D1, D2, D3, D9 | F1, F17, F14, F25, F15, F16 | VGSML (#984) | before 0.4.0, first |
| US2 | PR 2 | D4, D5, D6 | F4, F5 | VGSML (#989) | before 0.4.0, after #925 |
| US3 | PR 3 | D7, D8 | F3 | VGSML (#988) | before 0.4.0 |
| US4 | PR 4 | D10, D11 | F2, F8, F23 | VGSML (#993) | before 0.4.0 (D10 release-blocking), after the 096 stack |
| US5 | PR 5 | D12 | F10 | VGSML (#992) | after #888; before 0.4.0 if it fits |
| US6 | PR 6 | D13 | F6, F7 | VGSML (#1001) | before 0.4.0 |
| US7 | PR 7 | D14 | F12, F13 | VGSML (session 097) | after 0.4.0, after R9 |
| docs | -- | D14's note | the `Kerberos.md` claim | VGSML (#991) | now |

## Conventions for every task

- **Language:** C++ in DuckDB's standard, C++11-compatible (no structured bindings, no `std::optional`). Format with
  clang-format 14 (`/opt/homebrew/opt/llvm@14/bin/clang-format` locally).
- **C++ tests:** standalone programs with their own `main()`; there is no Catch2. A new test file is added to
  `STANDALONE_TEST_SOURCES` in `Makefile` (the list beside `test/cpp/test_tds_socket.cpp`). `make test-cpp` builds and
  runs them all and leaves each binary at `build/test/<name>`. An existing file needs no registration.
- **Sources:** a new extension source is added to `CMakeLists.txt`'s source list. PR 3 adds none: D8 keeps
  `mssql_identifier.hpp` header-only.
- **Refusals:** every refusal names the column or option it is about (contracts/behaviour.md), and a test pins the
  wording.
- **Docs:** each story ends with its `CHANGELOG.md` entry under `[Unreleased]` and, where it changes an invariant, its
  `DATAMODEL.md` section.

---

## Built otherwise than written (2026-12-30)

- **T001:** no `baseline.md`: each PR was measured against the build of main it branched from (`measured/`).
- **T005, T006, T008:** `test/cpp/test_value_widths.cpp` holds what these tasks give files of their own (the targets, the
  RETURNING parser, the decimal shapes), with a stream of target vectors in `test_result_stream_drain.cpp`.
- **T020:** the harness links the library through the list `fuzz_row_stager` uses, and `ci.yml` replays its corpus.
- **T046, T049:** a PTR name that does not resolve back is refused, not replaced by the address (D11 as amended).

## Phase 1: Setup

- [x] T001 On main, before any fix, record the baseline of research R3 in `specs/103-tds-hardening/measured/baseline.md`, in ns/row with `MSSQL_COUNTERS=1`, interleaved runs in one session:
  - `make bench-materialize`;
  - `test/bench/bench_live_server.sh`'s staged steps (fixed-width families, `nvarchar(200)`, BCP INSERT of 100,000 rows);
  - a composite-rowid scan (two `int` keys, 3 million rows) and an `INSERT … RETURNING` over INTN / FLOATN / MONEYN / DATETIMEN columns, added as new steps of `bench_live_server.sh`;
  - a wide scan at the default and at the largest packet size;
  - `test/bench/bench_codec_e2e.sh` with `MSSQL_BENCH_ROW_COUNT=10000000`.
- [x] T002 [P] Write `specs/103-tds-hardening/measured/README.md`: how the numbers are taken (`MSSQL_COUNTERS=1`, never `MSSQL_DEBUG`; interleaved runs; what counts as noise), so every story's after run compares with T001

## Phase 2: Foundational

None. The stories touch disjoint code. The waits in the table are for other PRs and owner answers, not for another
story.

## Phase 3: Docs now

- [x] T003 [P] Correct `Kerberos.md` lines 826-828 in a small docs PR: without channel bindings, `TrustServerCertificate=yes` lets an on-path attacker relay an integrated login; say what to use instead (a verified certificate, `ServerCertificate`, or `Encrypt=Strict`)

---

## Phase 4: User Story 1, a value is written at its vector's width (P1) 🎯 MVP

**Goal**: no server-declared type or width can make a decoder write outside a DuckDB vector, or at the wrong type into
one; no catalog decimal can invalidate the instance (spec D1, D2, D3, D9).

**Independent test**: `make test-cpp` passes with `test_column_metadata`, `test_returning_parser_types`,
`test_result_stream_targets`, the four codec tests and `test_catalog_decimal_shape`. On main, the new cases fail
(corrupt memory or crash under ASan in the debug build).

### Tests for User Story 1 (write first, see them fail)

- [x] T004 [P] [US1] In `test/cpp/test_column_metadata.cpp`: for INTN {1,2,4,8}, BITN {1}, FLOATN {4,8}, MONEYN {4,8}, DATETIMEN {4,8}, GUID {16} a COLMETADATA with that width parses; every other width 0..255 per type is `Malformed`, naming the column and the width (data-model.md § 1)
- [x] T005 [P] [US1] Create `test/cpp/test_returning_parser_types.cpp` (add to `STANDALONE_TEST_SOURCES`). Build an `MSSQLInsertTarget` whose RETURNING columns are BOOLEAN and BLOB, and feed `MSSQLReturningParser` (through `on_metadata` / `on_row`) COLMETADATA declaring DECIMAL(38,0) and UNIQUEIDENTIFIER with 2048 rows. Assert that `TakeResult` throws `InvalidInputException` with the staged path's divergence wording (`row_stager.cpp:286-300`) and the RETURNING context before any row is decoded. Also assert that a matching COLMETADATA (BIT, BIGVARBINARY) decodes as today, and that an empty diverging result is refused
- [x] T006 [P] [US1] Create `test/cpp/test_result_stream_targets.cpp` (add to `STANDALONE_TEST_SOURCES`), on the fixture of `test/cpp/test_result_stream_drain.cpp`: call `SetTargetVectors` after `Initialize`, as `BindRowIdTargetVectors` does (`table_scan.cpp:767`). Then:
  - INTEGER and VARCHAR STRUCT children against a COLMETADATA declaring the INTEGER one DECIMAL(38,0) are refused before the first chunk;
  - in `pk_columns_added` mode, a diverging projected user column is refused the same way;
  - a VARCHAR target against an INT wire type keeps issue #89's text fallback.
- [x] T007 [P] [US1] In `test/cpp/codec/test_integer_codec.cpp`, `test_float_codec.cpp`, `test_money_codec.cpp` and `test_datetime_codec.cpp`: the per-value `DecodeFromTds` given a size other than the declared width (INTN(1) with 8 bytes, FLOATN(4) with 8, MONEYN(4) with 8, DATETIMEN(4) with 8) throws `InvalidInputException` naming the column and leaves the vector untouched; the declared size decodes as today. BITN and GUID need no case (research R1: already safe on main)
- [x] T008 [P] [US1] Create `test/cpp/test_catalog_decimal_shape.cpp` (add to `STANDALONE_TEST_SOURCES`): the type mapping of `src/catalog/mssql_column_info.cpp` given `decimal` / `numeric` precision-scale text of (39,0), (10,11) and (300,0) throws `InvalidInputException` naming table and column; (38,38), (1,0), (18,2) map as today; a `float` row with precision 53 and a `datetime2` row with 27 map as today. In `test/cpp/test_bcp_column_metadata.cpp`, add the same cases for `BCPColumnMetadata::FromServerColumn`
- [x] T009 [P] [US1] In `test/cpp/codec/test_column_staging.cpp`: the staged MONEYN kernel (`money::DecodeChunkFromStaging`) refuses strides 1-3 at chunk entry, and the DATETIMEN staged kernel refuses strides 1-3

### Implementation for User Story 1

- [x] T010 [US1] In `src/tds/tds_column_metadata.cpp` `CheckDeclaration` (~409), add a `TypeInfoForm::BYTE_LENGTH` case for data-model.md § 1's table, worded like the DECIMAL case (T004 passes)
- [x] T011 [P] [US1] Refuse a stride other than 4 or 8 once at the top of `money::DecodeChunkFromStaging` (`src/codec/money_codec.cpp`). Refuse the same in the DATETIMEN arm of the staged datetime kernel in `src/codec/datetime_codec.cpp`, inline (as #984 built it; `FixedTemporalReadLen` would compare the column with itself) (T009 passes)
- [x] T012 [US1] Declare `RequireWritableTarget(const tds::ColumnMetadata &, const LogicalType &, const std::string &what)` in `src/include/codec/staging/column_ops.hpp` and define it in `src/codec/staging/column_ops.cpp` with data-model.md § 2's four steps:
  - a vector column into ARRAY of FLOAT as `StageVector` admits it;
  - `WireTypeDiverges`' `false` return refused, `diverges == false` writable;
  - VARCHAR fallback;
  - otherwise throw.

  Move the divergence text of `FinalizeFallbackColumn` (`src/codec/staging/row_stager.cpp` ~286-300) into a shared helper that both paths call, so the wording is one.
- [x] T013 [US1] In `src/dml/insert/mssql_returning_parser.cpp` `TakeResult`, after the column-count check and before `chunk->Initialize`, call `RequireWritableTarget` for each column with the context "INSERT ... RETURNING on '<schema>.<table>'" (T005 passes)
- [x] T014 [US1] In `src/query/mssql_result_stream.cpp`, check every target vector once, in `SetTargetVectors` or before the first chunk is filled, against `column_metadata_` (adopted in `Initialize`). This covers the STRUCT's children and, in `pk_columns_added` mode, every projected column. `ProcessRow` is not changed (T006 passes)
- [x] T015 [P] [US1] In `src/codec/integer_codec.cpp` `DecodeFromTds` (~186), switch on the declared width (INTN `max_length`, else the fixed type's width) instead of `bytes.size()`, and throw `InvalidInputException` naming the column when the size differs (research R1)
- [x] T016 [P] [US1] Same change as T015 in `src/codec/float_codec.cpp` (~101), `src/codec/money_codec.cpp` (~40) and the per-value DATETIME / DATETIMEN decoder in `src/codec/datetime_codec.cpp`. Leave `boolean_codec.cpp` and `uuid_codec.cpp` as they are (T007 passes)
- [x] T017 [US1] In `src/tds/encoding/type_converter.cpp` `ConvertValue` (~382), add a `D_ASSERT` before `type.decode(…)` that the target's type is writable by the rule of T012; keep `GetDataMutableUnsafe` in the decoders (spec P4)
- [x] T018 [P] [US1] In `src/catalog/mssql_column_info.cpp`, for `decimal` / `numeric` rows only, check precision 1..38 and scale ≤ precision on the parsed integers before the `uint8_t` truncation, and throw `InvalidInputException` naming table and column. `MapDecimal` (~363) then asserts the range (T008 passes)
- [x] T019 [P] [US1] In `src/copy/target_resolver.cpp`, apply T018's check for `decimal` / `numeric` in `GetExistingTableColumnMetadata` / `BCPColumnMetadata::FromServerColumn` (~1188), before `LogicalType::DECIMAL` is built (T008's BCP cases pass)
- [x] T020 [P] [US1] Create `fuzz/fuzz_returning_parser.cc`: random COLMETADATA plus rows through `MSSQLReturningParser::TakeResult`, against BOOLEAN, UTINYINT, INTEGER, BIGINT, DOUBLE, DECIMAL(18,2), DECIMAL(38,0), VARCHAR, BLOB, UUID and TIMESTAMP targets.
  - Build it in `fuzz/build.sh` as `fuzz_bcp_encode` is built (it links DuckDB), with seeds under `fuzz/corpus/returning_parser/`.
  - In `Makefile` `fuzz-encode-replay`, set `TARGETS="bcp_encode returning_parser"` and replay its corpus after `bcp_encode`'s.
- [x] T021 [P] [US1] Add seeds of every D2 width and its refused neighbours to `fuzz/corpus/` for `fuzz_row_stager` and `fuzz_tds_tokens`
- [x] T022 [US1] Create `test/sql/dml/composite_key_types.test` (integration server): a table with a composite key of two `int`s and geometry, sql_variant, `vector(3)`, hierarchyid and datetime2(7) columns, read through UPDATE / DELETE so that `pk_columns_added` takes the per-value path. Then run it, plus `test/sql/insert/insert_returning*.test` and `test/sql/rowid/*.test`, with `scripts/ci/test_db.sh`. A newly refused column is a bug in T012, fixed before merge
- [x] T023 [US1] Record the after numbers of T001's runs in `specs/103-tds-hardening/measured/pr1.md`. The staged cases must show no change above noise; report D3's per-value cost on the composite-rowid and RETURNING steps
- [x] T024 [P] [US1] Update `DATAMODEL.md` (the codec layer: the per-value path's type rule, `RequireWritableTarget`) and `CHANGELOG.md` (US1's rows of contracts/behaviour.md, the empty-result change included)

**Checkpoint**: US1 is mergeable; F1, F17, F14, F25, F15 and F16 are closed.

---

## Phase 5: User Story 2, a frame the client cannot read ends the connection, not the process (P1)

**Goal**: no frame length or message size from the server can abort the process or grow memory without bound, and a
cancelled connection stays reusable (spec D4, D5, D6; constitution II, IV).

**Independent test**: `make test-cpp` passes with `test_tds_socket`, `test_attention_drain` and
`test_result_stream_drain`.

### Tests for User Story 2

- [x] T025 [P] [US2] In `test/cpp/test_tds_socket.cpp`, frames of length 0, 7, 0x8000 and 0xFFFF make each of `ReceivePacket`, `ReceivePayloadView` and `ReceiveMessage` return false. In every case `last_error_` names the length, the socket is disconnected, and nothing throws
- [x] T026 [P] [US2] In `test/cpp/test_tds_socket.cpp`, a message whose packets pass `max_bytes` without EOM makes `ReceiveMessage(…, max_bytes)` return false and disconnect; one just under the cap is read whole; each read keeps the caller's timeout
- [x] T027 [P] [US2] Create `test/cpp/test_attention_drain.cpp` (add to `STANDALONE_TEST_SOURCES`). The drain over a 10 MB remainder returns true and leaves the connection Idle in three cases: the DONE(ATTN) inside the last packet, across the last two, and after packets shorter than 13 bytes. Peak held bytes are at most one packet plus 13, counted through the socket double. Drive it through `TdsConnection::Close` and through the simple-query cancel (`mssql_simple_query.cpp`), not through `cancellation.test`
- [x] T028 [P] [US2] In `test/cpp/test_result_stream_drain.cpp`, a `MSSQLResultStream` destroyed while its connection's `Close` throws, reached from the destructor's `Cancel()` and from the final close, does not terminate, and the connection is not pooled

### Implementation for User Story 2

- [x] T029 [US2] Bound frames in `src/tds/tds_socket.cpp` (T025 passes):
  - in `BufferedPacket` (~1127), replace the short-frame test with one unsigned compare, `uint16_t(len - TDS_HEADER_SIZE) > TDS_MAX_PACKET_SIZE - TDS_HEADER_SIZE`, keeping its failure handling;
  - remove the now-dead length check in `ReceivePayloadView`.
- [x] T030 [US2] In `src/include/tds/tds_socket.hpp` / `src/tds/tds_socket.cpp`, replace `ReceiveMessage(message, timeout_ms)` with `ReceiveMessage(message, timeout_ms, max_bytes)` (contracts/behaviour.md):
  - a running payload total checked per packet;
  - on breach, `last_error_` naming the cap, disconnect, return false;
  - per-read timeouts unchanged;
  - define `TDS_CONTROL_MESSAGE_MAX = 1u << 20` (T026 passes).
- [x] T031 [US2] Pass `TDS_CONTROL_MESSAGE_MAX` in every caller:
  - `src/tds/tds_connection.cpp`: PRELOGIN ~369, LOGIN7 ~677 and ~754, routing ~946, FEDAUTH ~1084, Ping ~1186;
  - `src/connection/mssql_connection_provider.cpp` ~315;
  - `src/copy/load_transaction.cpp` ~39.
- [x] T032 [US2] Rewrite `TdsConnection::WaitForAttentionAck` (`src/tds/tds_connection.cpp` ~1266) as research R4's drain (T027 passes):
  - read with `ReceivePacket`, keeping a rolling 13-byte tail;
  - at EOM, test the tail for a DONE / DONEPROC / DONEINPROC with DONE_ATTN;
  - do not reuse `ParseDoneForAttentionAck` on it.

  In `src/copy/bcp_writer.cpp` (~389), keep the read of the batch's own answer as a `ReceiveMessage` (#982 words its error from it) and give it `TDS_CONTROL_MESSAGE_MAX`; only its `WaitForAttentionAck` after it becomes the drain.
- [x] T033 [P] [US2] Wrap the whole body of `MSSQLResultStream::~MSSQLResultStream` (`src/query/mssql_result_stream.cpp`, from its `Cancel()` at ~108) and of `MSSQLPreparedSession::~MSSQLPreparedSession` (`src/mssql_functions.cpp` ~130) in `try { … } catch (...) {}`. On a catch, drop the connection instead of pooling it (T028 passes)
- [x] T034 [US2] Run `make integration-test`; `test/sql/query/cancellation.test` must still reuse its connection
- [x] T035 [US2] Record the after numbers in `specs/103-tds-hardening/measured/pr2.md` (the wide scan at both packet sizes, ns/row)
- [x] T036 [P] [US2] Update `DATAMODEL.md` (the TDS layer: bounded reads, the drain, data-model.md § 4's two transitions into Disconnected) and `CHANGELOG.md`

**Checkpoint**: US2 is mergeable; F4 and F5 are closed.

---

## Phase 6: User Story 3, SQL text that is not valid UTF-8 cannot change the statement (P1)

**Goal**: each ill-formed UTF-8 sequence becomes U+FFFD and consumes only itself, and an identifier that is not valid
UTF-8 is refused before anything is sent (spec D7, D8).

**Independent test**: `make test-cpp` passes with `test_utf16_ill_formed` and `test_identifier_utf8`; `make
test-identity-insert` still builds with no linking; `fuzz_utf16` replays clean.

### Tests for User Story 3

- [x] T037 [P] [US3] Create `test/cpp/test_utf16_ill_formed.cpp` (add to `STANDALONE_TEST_SOURCES`). Check `Utf16LEEncode`, `Utf16LEEncodeDirect` and `LegacyUtf16LEByteLength` against these inputs: `E0 'x' ']'`, `E0 'x' '\''`, `C0 80`, `C0 A7`, `C1 9D`, `ED A0 80`, `F4 90 80 80`, `F0 9F 98` at the end of input, and `C2` alone. Assert:
  - U+FFFD for each maximal subpart (research R6), with every following `]` and `'` kept;
  - the length equals the encoded size;
  - the output is at most 2 × the input;
  - valid input into a misaligned `Utf16LEEncodeDirect` buffer is byte-identical to the aligned valid path.
- [x] T038 [P] [US3] Create `test/cpp/test_identifier_utf8.cpp` (add to `STANDALONE_TEST_SOURCES`): `QuoteIdentifier` of a valid name is unchanged; an ill-formed name throws `std::invalid_argument` saying the identifier is not valid UTF-8
- [x] T039 [P] [US3] In `fuzz/fuzz_utf16.cc`, assert on every input: length == encoded size, output ≤ 2 × input, and no fewer U+005D / U+0027 code units out than `]` / `'` bytes in

### Implementation for User Story 3

- [x] T040 [US3] In `src/tds/encoding/utf16.cpp`, **in one commit** (T037, T039 pass):
  - add `NextScalar(const uint8_t *in, size_t len, size_t i, uint32_t &cp) -> size_t consumed`, implementing Table 3-7 with maximal-subpart U+FFFD;
  - rebuild `Utf8ToUtf16LEGeneral` (~94), `LegacyUtf16LEByteLength` and `LegacyUtf16LEEncodeDirect` (~193) on it;
  - convert each valid run with `simdutf::validate_utf8_with_errors` and `convert_valid_utf8_to_utf16le`, using `NextScalar` only at the ill-formed position;
  - leave the valid fast path of `Utf16LEEncode` / `Utf16LEEncodeDirect` untouched (spec P5).
- [x] T041 [US3] In `src/include/query/mssql_identifier.hpp`, add an inline `IsWellFormedUtf8(const std::string &)` (Table 3-7, no new includes beyond the standard library), and make `QuoteIdentifier` throw `std::invalid_argument` when it fails. The header stays header-only, so keep its "Self-contained" comment true (T038 passes; `make test-identity-insert` builds)
- [x] T042 [US3] Try to build a Parquet fixture whose column name is not valid UTF-8 (`test/data/invalid_utf8_name.parquet`):
  - if DuckDB reads it, add `test/sql/ctas/ctas_invalid_utf8_name.test`, asserting that the CTAS fails naming the identifier and that nothing reaches the server;
  - if no tool writes it or DuckDB refuses it, record that in `specs/103-tds-hardening/measured/pr3.md` and rely on T037 and T038.
- [x] T043 [US3] Record the after numbers in `specs/103-tds-hardening/measured/pr3.md`: `bench_codec_e2e.sh` with 10M rows, one large statement with a single ill-formed byte against the same statement valid, and dense errors (Latin-1 bytes in VARCHAR values) against main
- [x] T044 [P] [US3] Update `CHANGELOG.md`

**Checkpoint**: US3 is mergeable; F3 is closed.

---

## Phase 7: User Story 4, where the client connects (P2; D10 release-blocking)

**Goal**: a Browser reply cannot move the connection, and a PTR answer cannot pick the Kerberos service (spec D10,
D11).

**Independent test**: `make test-cpp` (`test_named_instance_host`, `test_spn_host_resolution`) and `make
test-login-routing-hops` pass; `test/named-instance/` still connects by `host\instance`.

- [x] T045 [P] [US4] Create `test/cpp/test_named_instance_host.cpp` (built with DuckDB, add to `STANDALONE_TEST_SOURCES`): `ResolveNamedInstance` with a stubbed Browser reply naming another `ServerName` keeps the host the user named and takes the reply's TCP port. It needs a `ClientContext`, so it is not part of the DuckDB-free `test-instance-resolver`
- [x] T046 [P] [US4] In `test/cpp/test_spn_host_resolution.cpp`, with a stub resolver:
  - a PTR name that resolves back to the IP gives `MSSQLSvc/<name>:<port>`;
  - one that does not is refused, naming `service_principal_name`;
  - two catalogs share no cache entry.
- [x] T047 [P] [US4] In `test/cpp/test_login_routing_hops.cpp`, a routed IP-literal target under krb5 with no `service_principal_name` is refused by name before any authenticator is built
- [x] T048 [US4] In `src/mssql_connection_info.cpp` `ResolveNamedInstance` (~928), stop assigning `resolved.host` and keep `port = resolved.port`, with no opt-in (DQ-3) (T045 passes)
- [x] T049 [US4] In `src/tds/auth/auth_strategy_factory.cpp` `ResolveHostForSpn`, forward-confirm the PTR name with `getaddrinfo` (research R7). Replace the function's static cache with one owned by the per-catalog factory built in `src/catalog/mssql_catalog.cpp`'s pool factories, and pass it through `AuthStrategyFactory::Create`, `DeriveDefaultSpn` and the two `mssql_kerberos_auth_test*` functions (T046 passes)
- [x] T050 [US4] In `src/tds/tds_connection.cpp` (`RunWithRoutingHops`, ~860), refuse an IP-literal routed host for integrated authentication with no explicit SPN, naming `service_principal_name` (T047 passes)
- [x] T051 [P] [US4] Update `Kerberos.md` (the SPN of an IP, and what forward confirmation does not stop) and `CHANGELOG.md` (D10's changed behaviour, one line)

---

## Phase 8: User Story 5, `az` on Windows (P2, after #888)

**Goal**: an `az.cmd` in the working directory is never run (spec D12).

**Independent test**: the Windows CI job's marker test passes.

- [x] T052 [US5] In `test/cpp/test_token_sources.cpp` (added by #888), add a Windows-only case: with an `az.cmd` that writes a marker file in the current directory, the `cli` source runs and the marker is never written
- [x] T053 [US5] In `src/azure/azure_token_source.cpp` (the `cli` source of #888), on `_WIN32` replace `_popen` with `CreateProcessW` of `%SystemRoot%\System32\cmd.exe /d /c az …`, with `lpCurrentDirectory` = `%SystemRoot%\System32` and stdout through an anonymous pipe (research R8). POSIX is unchanged (T052 passes)
- [x] T054 [P] [US5] Update `AZURE.md` (the `cli` step on Windows) and `CHANGELOG.md`

---

## Phase 9: User Story 6, the platform's distrust is kept (P3, after 0.4.0)

**Goal**: a certificate that Windows or macOS distrusts for TLS is refused, and the platform's trust is read once per
process (spec D13).

**As built**: in `src/tds/tls/tls_platform_trust.cpp`, with its own `test/cpp/test_tls_platform_trust.cpp` (settings and
stores made in memory, so no trust setting of the machine is changed), and by the chain, not by the anchor list: see
D13. The user's real Windows stores are used by the hand-started MSVC build alone.

**Independent test**: `test_tls_platform_trust` passes on macOS, Linux and, in the hand-started build, Windows.

- [x] T055 [P] [US6] In `test/cpp/test_tls_platform_trust.cpp` (Windows, stores in memory; the user's real ones in CI, with cleanup), a server is refused under each of these test CAs:
  - one in `Disallowed`;
  - one carrying `CERT_DISALLOWED_FILETIME_PROP_ID`;
  - one whose `CERT_ENHKEY_USAGE_PROP_ID` lacks server authentication.
- [x] T056 [P] [US6] Same file (macOS, trust settings made in memory): a server under a CA denied for SSL is refused; one under a CA set to TrustRoot for SSL is not
- [x] T057 [P] [US6] Same file: two connections share one anchor list (it is built once per process, not per `SSL_CTX`)
- [x] T058 [US6] In `src/tds/tls/tls_platform_trust.cpp`, read the platform's trust once per process and ask its rules of the verified chain (D13), the Windows stores and properties (T055, T057 pass); `mssql_windows_roots_only`
- [x] T059 [US6] The same for macOS, from `SecTrustSettingsCopyTrustSettings` of the User and Admin domains (T056 passes)
- [x] T060 [P] [US6] Update `CHANGELOG.md` (a changed platform store is seen after a restart); ~~file the matching gap upstream for httplib's import~~ (fixed there by 0.73.0, D13)

---

## Phase 10: User Story 7, channel bindings (P3, after 0.4.0 and R9)

**Goal**: an integrated login is bound to its TLS channel, so it cannot be relayed (spec D14).

**Independent test**: the Extended Protection tests pass against a SQL Server on Windows (T061: Linux has no way to turn it on).

- [x] T061 [US7] Measure research R9 on `test/kerberos/` and record it in `specs/103-tds-hardening/measured/channel_binding.md`. If the Linux server has no EPA, move PR 7's server test to a Windows SQL Server; amend spec D14 if the binding is not `tls-server-end-point`:
  - does SQL Server on Linux support Extended Protection `Required`?
  - if so, which binding does it check?
- [ ] T062 [US7] On a SQL Server on Windows (T061), confirm `tls-unique` over TLS 1.2 for Kerberos and for SSPI, and under TLS 1.3 try `tls-exporter` (RFC 9266: label `EXPORTER-Channel-Binding`, empty context, 32 bytes) and `tls-server-end-point`; amend D14 and T063 for TLS 1.3 by what it takes. Add there a login under Extended Protection `Required` and a TLS-terminating relay proxy. The login must succeed and the relayed one be refused; on main the first fails
- [ ] T063 [US7] In `src/tds/tls/tds_tls_impl.cpp`, expose `tls-unique` after the handshake under TLS 1.2: `SSL_session_reused` ? `SSL_get_peer_finished` : `SSL_get_finished`. None under TLS 1.3 (spec D14)
- [ ] T064 [US7] In `src/include/tds/auth/iauthenticator.hpp`, give `ChannelBindings` its data, and in `src/tds/tds_connection.cpp` call `SetChannelBinding` on every hop, after TLS and before `InitialBytes`
- [ ] T065 [P] [US7] In `src/tds/auth/krb5_authenticator.cpp` (~534), pass a `gss_channel_bindings_struct` through the `gssapi_runtime` shim instead of `GSS_C_NO_CHANNEL_BINDINGS`
- [ ] T066 [P] [US7] In `src/tds/auth/winsspi_authenticator.cpp` (~221), pass a `SEC_CHANNEL_BINDINGS` in a `SECBUFFER_CHANNEL_BINDINGS` buffer on every `InitializeSecurityContextW` call, the first included
- [ ] T067 [US7] Run T062 on the Windows server and the SSPI case on Windows CI. In `Kerberos.md` and `CHANGELOG.md`, record that EPA is supported and that a login behind a TLS-terminating proxy may now be refused

---

## Phase 11: Polish & cross-cutting

- [x] T068 [P] Once US1 to US3 are merged, run `make fuzz-backup-replay`, `make fuzz-encode-replay` and `make test-debug`, and record the results in `specs/103-tds-hardening/measured/README.md`
- [ ] T069 [P] Add spec 103's summary to `CLAUDE_HISTORY.md` when the last story merges, and mark the spec's Status done
- [x] T071 The answers of simple queries bounded, `mssql_exec` without rows (spec D15): `mssql_simple_query`, tests in `test_attention_drain.cpp` and `mssql_exec_keeps_no_rows.test`
- [ ] T070 Open a follow-up issue: a security scan of `src/codec`, of the 16 unfollowed leads, and the move of the per-value path onto `RowStager` (spec D1, postponed past 0.4.0)

---

## Dependencies & execution order

- **Setup:** T001 and T002 come before any story's after numbers (T023, T035, T043).
- **Docs:** T003 is independent; do it now.
- **US1 and US3:** independent, now (VGSML).
- **US2:** after #925. **US4:** after the spec 096 stack. **US5:** after #888.
- **US6 and US7:** after 0.4.0; in US7, T061 comes before T062 to T067.
- **Within a story:** tests, then implementation, then integration and numbers, then docs. In US1, T012 comes before
  T013 and T014. In US3, T040 is one commit.

## Parallel examples

```text
US1 tests together:   T004, T005, T006, T007, T008, T009
US1 decoders:         T015, T016 (different files)
US1 side work:        T018, T019, T020, T021 alongside T010-T014
US2 tests:            T025, T026, T027, T028
US3 tests:            T037, T038, T039
Across stories:       US1 to US5 (VGSML), each on its own branch from main
```

## Implementation strategy

1. **MVP = US1:** the heap overflow and its relatives, with numbers showing that the staged path did not move.
2. **US2, US3 and D10 of US4:** the rest of the release-blocking set for 0.4.0.
3. **US5** if it fits before 0.4.0; **US6 and US7** after it.
