---
description: "Task list for spec 103: the TDS client hardened against a hostile server or path"
---

# Tasks: the TDS client hardened against a hostile server or path

**Input**: `specs/103-tds-hardening/` — spec.md (D1-D14, § Tests), plan.md, research.md (R1-R10), data-model.md,
contracts/behaviour.md, quickstart.md

**Tests**: requested by spec § Tests; each story writes its tests first and sees them fail on main before the fix.

**Organization**: one user story per PR of the spec. A story is one pull request, independently mergeable.

| story | spec PR | decisions | findings | priority |
|---|---|---|---|---|
| US1 | PR 1 | D1, D2, D3, D9 | F1, F17, F14, F25, F15, F16 | P1 (MVP) |
| US2 | PR 2 | D4, D5, D6 | F4, F5 | P1 |
| US3 | PR 3 | D7, D8 | F3 | P1 |
| US4 | PR 4 | D10, D11 | F2, F8, F23 | P2, after DQ-3 |
| US5 | PR 5 | D12 | F10 | P2, after #888 merges |
| US6 | PR 6 | D13 | F6, F7 | P3, after DQ-5 |
| US7 | PR 7 | D14 | F12, F13 | P3, after DQ-4 and R9 |

## Conventions for every task

- C++ in DuckDB's standard (C++11-compatible: no structured bindings, no `std::optional`); clang-format 14
  (`/opt/homebrew/opt/llvm@14/bin/clang-format` locally).
- A new C++ test file is added to `STANDALONE_TEST_SOURCES` in `Makefile` (the list beside
  `test/cpp/test_tds_socket.cpp`); an existing one needs no registration. Tests use Catch2 `TEST_CASE("…",
  "[tag]")` with the tag quickstart.md names.
- A new extension source is added to the source list in `CMakeLists.txt` (beside `src/query/mssql_sql_params.cpp`).
- Every refusal names the column / option it is about (spec D1-D14, contracts/behaviour.md); a test pins the wording.
- Each story ends with its `CHANGELOG.md` entry under `[Unreleased]` and, where it changes an invariant, its
  `DATAMODEL.md` section (CLAUDE.md § Documentation).

---

## Phase 1: Setup

- [ ] T001 Build release on main (`make`) and record the baseline numbers of research R3 in `specs/103-tds-hardening/measured/baseline.md`: `make bench-materialize`; `test/bench/bench_live_server.sh` (fixed-width families, `nvarchar(200)`, BCP INSERT of 100,000 rows); `test/bench/bench_codec_e2e.sh` with `MSSQL_BENCH_ROW_COUNT=10000000`; three interleaved runs each, with the machine, commit and DuckDB pin
- [ ] T002 [P] Write `specs/103-tds-hardening/measured/README.md` stating how the numbers are taken (`MSSQL_COUNTERS=1`, never `MSSQL_DEBUG`; three interleaved runs; what counts as noise) so every story's T0xx "after" run is comparable

---

## Phase 2: Foundational

None. The stories touch disjoint code and can be merged in any order. US5 waits on #888 and US4, US6 and US7 on owner
answers, not on another story.

**Checkpoint**: baseline recorded — stories can start in parallel.

---

## Phase 3: User Story 1 — a value is written at its vector's width (P1) 🎯 MVP

**Goal**: no server-declared type or width can make a decoder write outside, or at the wrong type into, a DuckDB
vector; no catalog decimal can invalidate the instance (spec D1, D2, D3, D9).

**Independent test**: `build/release/test/unittest "[tds_column_metadata],[returning_parser],[result_stream_targets],[codec_width],[catalog_decimal]"`
passes; on main the same tests fail (corrupt or crash under ASan in the debug build).

### Tests for User Story 1 (write first, see them fail)

- [ ] T003 [P] [US1] In `test/cpp/test_column_metadata.cpp`, add `TEST_CASE("BYTE_LENGTH widths are checked", "[tds_column_metadata]")`: for INTN {1,2,4,8}, BITN {1}, FLOATN {4,8}, MONEYN {4,8}, DATETIMEN {4,8}, GUID {16} a COLMETADATA with that width parses; every other width 0..255 for each type is refused as `Malformed` naming the column and the width (data-model.md § 1)
- [ ] T004 [P] [US1] Create `test/cpp/test_returning_parser_types.cpp` (`[returning_parser]`): build an `MSSQLInsertTarget` whose RETURNING columns are BOOLEAN and BLOB, feed `MSSQLReturningParser` through its `on_metadata` / `on_row` callbacks a COLMETADATA declaring DECIMAL(38,0) and UNIQUEIDENTIFIER with 2048 rows, and assert `TakeResult` throws `IOException` naming the table, column, wire type and catalog type before any row is decoded; a matching COLMETADATA (BIT, BIGVARBINARY) decodes as today. Register it in `Makefile`
- [ ] T005 [P] [US1] Create `test/cpp/test_result_stream_targets.cpp` (`[result_stream_targets]`): an `MSSQLResultStream` with `SetTargetVectors` over INTEGER and VARCHAR children, fed a token stream whose COLMETADATA declares the INTEGER child as DECIMAL(38,0), fails at the COLMETADATA with the column named; a VARCHAR child against an INT wire type still takes issue #89's text fallback. Follow the stream fixture of `test/cpp/test_result_stream_drain.cpp`. Register it in `Makefile`
- [ ] T006 [P] [US1] In `test/cpp/codec/test_integer_codec.cpp`, `test_float_codec.cpp`, `test_money_codec.cpp`, `test_datetime_codec.cpp`, `test_boolean_codec.cpp` and a new `test/cpp/codec/test_uuid_codec_width.cpp`, add `[codec_width]` cases: the per-value `DecodeFromTds` given a value whose size differs from the column's declared width (INTN(1) with 8 bytes, FLOATN(4) with 8, MONEYN(4) with 8, DATETIMEN(4) with 8, BITN with 2, GUID with 8) throws `InvalidInputException` naming the column, and the target vector is untouched; the matching size decodes as today. Register the new file in `Makefile`
- [ ] T007 [P] [US1] Create `test/cpp/test_catalog_decimal_shape.cpp` (`[catalog_decimal]`): the column-type mapping of `src/catalog/mssql_column_info.cpp` given precision/scale (39,0), (10,11) and (300,0) as the metadata query's text throws `InvalidInputException` naming table and column; (38,38), (1,0), (18,2) map as today. In `test/cpp/test_bcp_column_metadata.cpp` add the same three cases for `BCPColumnMetadata::FromServerColumn`. Register the new file in `Makefile`
- [ ] T008 [P] [US1] In `test/cpp/codec/test_column_staging.cpp`, add `[codec_width]`: `money::DecodeChunkFromStaging` and the DATETIMEN staged kernel refuse a stride other than 4 or 8 at chunk entry (spec D2's second line)

### Implementation for User Story 1

- [ ] T009 [US1] In `src/tds/tds_column_metadata.cpp` `CheckDeclaration` (line ~409), add a `TypeInfoForm::BYTE_LENGTH` case implementing data-model.md § 1's table with `Malformed(column, …)` wording in the style of the DECIMAL case (T003 passes)
- [ ] T010 [P] [US1] In `src/codec/money_codec.cpp` `DecodeChunkFromStaging` and the DATETIMEN arm of `src/codec/datetime_codec.cpp` (around line 936), refuse a staging stride other than 4 or 8 once at the top of the chunk, before the row loop (T008 passes; no per-row work added — spec P1)
- [ ] T011 [US1] In `src/include/codec/staging/column_ops.hpp` declare and in `src/codec/staging/column_ops.cpp` define `RequireWritableTarget(const tds::ColumnMetadata &, const LogicalType &, const std::string &what)` implementing data-model.md § 2's four-step rule exactly in `ResolveAppend`'s order (vector into ARRAY; `WireTypeDiverges`; VARCHAR fallback; else throw `IOException` naming `what`, the column, `TypeConverter::GetTypeName(column.type_id)` and the target type) — research R2
- [ ] T012 [US1] In `src/dml/insert/mssql_returning_parser.cpp` `TakeResult`, after the column-count check and before `chunk->Initialize`, call `RequireWritableTarget(columns_[i], result_types_[i], "INSERT ... RETURNING on '<schema>.<table>'")` for each column (T004 passes)
- [ ] T013 [US1] In `src/query/mssql_result_stream.cpp`, where a result set's COLMETADATA is taken while `target_vectors_` is non-empty, call `RequireWritableTarget(column_metadata_[i], target_vectors_[i]->GetType(), …)` for each filled column, once per result set; `ProcessRow` (line ~655) is not changed (T005 passes)
- [ ] T014 [P] [US1] In `src/codec/integer_codec.cpp` `DecodeFromTds` (line ~186), switch on the column's declared width (INTN `max_length`, else the fixed type's width) instead of `bytes.size()`, and throw `InvalidInputException` naming the column when `bytes.size()` differs — the existing switch, not an added test (research R1)
- [ ] T015 [P] [US1] Same change as T014 in `src/codec/float_codec.cpp` (line ~101), `src/codec/money_codec.cpp` (line ~40), the per-value DATETIME / DATETIMEN decoder in `src/codec/datetime_codec.cpp`, `src/codec/boolean_codec.cpp` and `src/codec/uuid_codec.cpp` (T006 passes)
- [ ] T016 [US1] In `src/tds/encoding/type_converter.cpp` `ConvertValue` (line ~382), add a `D_ASSERT` before `type.decode(…)` that the target vector's physical type is the one `GetDuckDBType(column)` gives or an `IsSupportedRetarget` exemption; keep `GetDataMutableUnsafe` in the decoders (spec P4)
- [ ] T017 [P] [US1] In `src/catalog/mssql_column_info.cpp`, check precision 1..38 and scale ≤ precision on the parsed integers before the `uint8_t` truncation, where the metadata row is turned into the column's shape, and throw `InvalidInputException` naming table and column; `MapDecimal` (line ~363) then asserts the range (T007 passes)
- [ ] T018 [P] [US1] In `src/copy/target_resolver.cpp`, apply T017's check in `GetExistingTableColumnMetadata` / `BCPColumnMetadata::FromServerColumn` (line ~1188) before `LogicalType::DECIMAL` is built (T007's BCP cases pass)
- [ ] T019 [P] [US1] Create `fuzz/fuzz_returning_parser.cc`: random COLMETADATA plus rows driven through `MSSQLReturningParser::TakeResult` against a fixed list of catalog types (BOOLEAN, UTINYINT, INTEGER, BIGINT, DOUBLE, DECIMAL(18,2), DECIMAL(38,0), VARCHAR, BLOB, UUID, TIMESTAMP); add it to `fuzz/build.sh` (`TARGETS_EXTRA`, linked like `fuzz_row_stager`) and its seed corpus under `fuzz/corpus/returning_parser/`; add it to the replay list of `make fuzz-backup-replay` in `Makefile`
- [ ] T020 [P] [US1] Extend `fuzz/fuzz_row_stager.cc`'s and `fuzz/fuzz_tds_tokens.cc`'s seed corpora (`fuzz/corpus/…`) with COLMETADATA of every D2 width and the refused neighbours
- [ ] T021 [P] [US1] Correct `Kerberos.md` lines 826-828: without channel bindings (spec D14, PR 7), `TrustServerCertificate=yes` lets an on-path attacker relay an integrated login; say what to do instead (a verified certificate, `ServerCertificate`, or `Encrypt=Strict`)
- [ ] T022 [US1] Run `scripts/ci/test_db.sh run build/release/test/unittest "test/sql/insert/insert_returning*"` and `"test/sql/rowid/composite_pk_rowid.test"` on the integration server; any newly refused column is a bug in T011 (research R2), fixed before merge
- [ ] T023 [US1] Record the after numbers of T001's runs in `specs/103-tds-hardening/measured/pr1.md`, beside the baseline; explain any change above noise
- [ ] T024 [P] [US1] Update `DATAMODEL.md` (the codec layer: the per-value path's type rule, `RequireWritableTarget`) and `CHANGELOG.md` `[Unreleased]` (US1's rows of contracts/behaviour.md)

**Checkpoint**: US1 is a mergeable PR; F1/F17/F14/F25/F15/F16 closed.

---

## Phase 4: User Story 2 — a frame the client cannot read ends the connection, not the process (P1)

**Goal**: no frame length or message size from the server can abort the process or grow memory without bound; a
cancelled connection stays reusable (spec D4, D5, D6; constitution II, IV).

**Independent test**: `build/release/test/unittest "[tds_socket],[attention],[result_stream_drain]"` passes, and
`test/sql/query/cancellation.test` passes on the integration server.

### Tests for User Story 2

- [ ] T025 [P] [US2] In `test/cpp/test_tds_socket.cpp` (`[tds_socket]`), feed a socket frames of length 0x8000 and 0xFFFF and assert, through each of `ReceivePacket`, `ReceivePayloadView` and `ReceiveMessage`, that the call returns false, `last_error_` names the length, the socket is disconnected, and nothing throws
- [ ] T026 [P] [US2] In `test/cpp/test_tds_socket.cpp`, a message of packets totalling more than `max_bytes` without EOM makes `ReceiveMessage(…, max_bytes)` return false and disconnect; one deadline bounds a message that trickles one packet just inside each per-read timeout
- [ ] T027 [P] [US2] Create `test/cpp/test_attention_drain.cpp` (`[attention]`): `TdsConnection::WaitForAttentionAck` over a 10 MB remainder in 4 KB packets ending in a DONE(ATTN) that straddles the last two packets returns true and leaves the connection Idle; peak held bytes ≤ two packets (count through the socket test double). Register it in `Makefile`
- [ ] T028 [P] [US2] In `test/cpp/test_result_stream_drain.cpp` (`[result_stream_drain]`), a `MSSQLResultStream` destroyed over a connection whose `Close` throws does not terminate, and the connection is not returned to the pool

### Implementation for User Story 2

- [ ] T029 [US2] In `src/tds/tds_socket.cpp` `BufferedPacket` (line ~1127), refuse `expected_length > TDS_MAX_PACKET_SIZE` exactly as the short-frame case beside it (`last_error_`, `connected_ = false`, `invalid = true`) — one compare on the value already loaded (spec P2) (T025 passes)
- [ ] T030 [US2] In `src/include/tds/tds_socket.hpp` / `src/tds/tds_socket.cpp`, replace `ReceiveMessage(message, timeout_ms)` with `ReceiveMessage(message, timeout_ms, max_bytes)` (contracts/behaviour.md): a running payload total checked per packet, one deadline across the message, and on breach `last_error_` naming the cap, disconnect, return false; define `TDS_CONTROL_MESSAGE_MAX = 1u << 20` (T026 passes)
- [ ] T031 [US2] Update every caller to pass `TDS_CONTROL_MESSAGE_MAX`: `src/tds/tds_connection.cpp` (PRELOGIN ~369, LOGIN7 ~677, ~754, routing ~946, FEDAUTH ~1084, Ping ~1186), `src/connection/mssql_connection_provider.cpp` (~315), `src/copy/load_transaction.cpp` (~39)
- [ ] T032 [US2] Rewrite `TdsConnection::WaitForAttentionAck` in `src/tds/tds_connection.cpp` (~1265) as research R4's drain: read packet by packet with `ReceivePacket`, keep only the last two payloads, run `ParseDoneForAttentionAck` over them at EOM, discard otherwise; switch `src/copy/bcp_writer.cpp` (~389, ATTENTION then `ReceiveMessage`) to call the same drain (T027 passes)
- [ ] T033 [P] [US2] Wrap `connection_->Close()` in `MSSQLResultStream::~MSSQLResultStream` (`src/query/mssql_result_stream.cpp` ~130) and in `MSSQLPreparedSession::~MSSQLPreparedSession` (`src/mssql_functions.cpp` ~130) in `try { … } catch (...) {}` and drop the connection, as `~TdsConnection` does (T028 passes)
- [ ] T034 [US2] Run `make integration-test` (or `scripts/ci/test_db.sh run build/release/test/unittest test/sql/query/cancellation.test`); a cancelled connection must still be reused
- [ ] T035 [US2] Record after numbers (`bench_live_server.sh` read steps) in `specs/103-tds-hardening/measured/pr2.md`
- [ ] T036 [P] [US2] Update `DATAMODEL.md` (the TDS layer: bounded reads, the two transitions into Disconnected of data-model.md § 4) and `CHANGELOG.md`

**Checkpoint**: US2 mergeable; F4/F5 closed.

---

## Phase 5: User Story 3 — SQL text that is not valid UTF-8 cannot change the statement (P1)

**Goal**: an ill-formed UTF-8 sequence becomes U+FFFD and consumes only itself; an identifier that is not valid UTF-8
is refused before anything is sent (spec D7, D8).

**Independent test**: `build/release/test/unittest "[utf16],[identifier]"` passes; `fuzz_utf16` replays clean.

### Tests for User Story 3

- [ ] T037 [P] [US3] Create `test/cpp/test_utf16_ill_formed.cpp` (`[utf16]`): for `E0 'x' ']'`, `C0 80`, `ED A0 80`, `F4 90 80 80`, `F0 9F 98` at end of input, and `C2` alone, `Utf16LEEncode` and `Utf16LEEncodeDirect` give U+FFFD per maximal subpart (research R6) with every following ASCII byte kept, and `LegacyUtf16LEByteLength` equals the encoded size; valid inputs give the same bytes as before. Register it in `Makefile` with `src/tds/encoding/utf16.cpp` and simdutf as `bench_utf16` links them
- [ ] T038 [P] [US3] Create `test/cpp/test_identifier_utf8.cpp` (`[identifier]`): `QuoteIdentifier` of a valid name is unchanged; of a name with an ill-formed byte throws `InvalidInputException` saying the name is not valid UTF-8. Register it in `Makefile`
- [ ] T039 [P] [US3] In `fuzz/fuzz_utf16.cc`, assert on every input that the legacy length equals the encoded size and that the output holds no fewer U+005D code units than the input has `]` bytes

### Implementation for User Story 3

- [ ] T040 [US3] In `src/tds/encoding/utf16.cpp`, add `NextScalar(const uint8_t *in, size_t len, size_t i, uint32_t &cp) -> size_t consumed` implementing Unicode Table 3-7 and maximal-subpart U+FFFD (data-model.md § 5); rewrite `Utf8ToUtf16LEGeneral` (~94), `LegacyUtf16LEByteLength` and `LegacyUtf16LEEncodeDirect` (~193) over it **in one commit**; leave the `simdutf` path of `Utf16LEEncode` / `Utf16LEEncodeDirect` untouched (spec P5) (T037, T039 pass)
- [ ] T041 [US3] Create `src/query/mssql_identifier.cpp` defining `RequireUtf8Name(const std::string &)` over `simdutf::validate_utf8`; declare it in `src/include/query/mssql_identifier.hpp` without new includes and call it at the top of `QuoteIdentifier`; add the file to `CMakeLists.txt`'s source list and to the `Makefile` source lists of standalone tests that compile `mssql_identifier.hpp` users (T038 passes)
- [ ] T042 [US3] Try to build a Parquet fixture whose column name is not valid UTF-8 (`test/data/invalid_utf8_name.parquet`); if DuckDB reads it, add `test/sql/ctas/ctas_invalid_utf8_name.test` asserting the CTAS fails at bind naming the column and nothing reaches the server; if no tool can write it or DuckDB refuses it, record that in `specs/103-tds-hardening/measured/pr3.md` and rely on T037/T038
- [ ] T043 [US3] Record after numbers (`bench_codec_e2e.sh`, 10M rows) in `specs/103-tds-hardening/measured/pr3.md`; the valid path must be unchanged
- [ ] T044 [P] [US3] Update `CHANGELOG.md`

**Checkpoint**: US3 mergeable; F3 closed. US1-US3 together are the release-blocking set.

---

## Phase 6: User Story 4 — where the client connects (P2, after DQ-3)

**Goal**: a Browser reply cannot move the connection; a PTR answer cannot pick the Kerberos service (spec D10, D11).

**Independent test**: `make test-instance-resolver` and
`build/release/test/unittest "[spn]"` pass; `test/named-instance/` still connects by `host\instance`.

- [ ] T045 [P] [US4] In `test/cpp/test_instance_resolver.cpp`, a Browser reply naming another `ServerName` leaves the host the user named, with the reply's TCP port
- [ ] T046 [P] [US4] In `test/cpp/test_spn_host_resolution.cpp` (`[spn]`), with a stub resolver: a PTR name that resolves back to the IP gives `MSSQLSvc/<name>:<port>`; one that does not gives `MSSQLSvc/<ip>:<port>` and a WARNING naming `service_principal_name`; two catalogs do not share a cache entry
- [ ] T047 [P] [US4] In `test/cpp/test_login_routing_hops.cpp`, a routed IP-literal target under krb5 with no `service_principal_name` is refused by name before any authenticator is built
- [ ] T048 [US4] In `src/mssql_connection_info.cpp` `ResolveNamedInstance` (~928), stop assigning `resolved.host`; keep `port = resolved.port`; if DQ-3 keeps an opt-in, gate the advertised host behind it and still set the expected certificate name and SPN host from the named host (T045 passes)
- [ ] T049 [US4] In `src/tds/auth/auth_strategy_factory.cpp` `ResolveHostForSpn`, forward-confirm the PTR name with `getaddrinfo` (research R7), and move the cache from the function's static map into the per-catalog strategy factory built in `src/catalog/mssql_catalog.cpp`'s pool factories (T046 passes)
- [ ] T050 [US4] In `src/tds/tds_connection.cpp` (`RunWithRoutingHops`, ~860), refuse an IP-literal routed host for integrated auth with no explicit SPN, naming `service_principal_name` (T047 passes)
- [ ] T051 [P] [US4] Update `Kerberos.md` (the SPN of an IP) and `CHANGELOG.md`

---

## Phase 7: User Story 5 — `az` on Windows (P2, after #888 merges)

**Goal**: an `az.cmd` in the working directory is never run (spec D12).

**Independent test**: the Windows CI job's marker test passes.

- [ ] T052 [US5] Add a Windows-only test to `test/cpp/test_token_sources.cpp` (added by #888): with an `az.cmd` writing a marker file in the current directory, the `cli` source runs and the marker is never written
- [ ] T053 [US5] In `src/azure/azure_token_source.cpp` (the `cli` source #888 introduces), on `_WIN32` replace `_popen` with `CreateProcessW` of `cmd.exe /d /c az …`, `lpCurrentDirectory` = `%SystemRoot%\System32`, stdout through an anonymous pipe (research R8); POSIX unchanged (T052 passes)
- [ ] T054 [P] [US5] Update `AZURE.md` (the `cli` step on Windows) and `CHANGELOG.md`

---

## Phase 8: User Story 6 — the platform's distrust is kept (P3, after DQ-5)

**Goal**: a CA that Windows or macOS distrusts for TLS is not an OpenSSL anchor (spec D13).

**Independent test**: the platform CI jobs' `[tls_trust_store]` tests pass.

- [ ] T055 [P] [US6] In `test/cpp/test_tls_verification.cpp` (`[tls_trust_store]`, Windows): a test CA added to `CurrentUser\Disallowed` (and, separately, one with `CERT_DISALLOWED_FILETIME_PROP_ID`) is absent from the store `LoadPlatformTrustStore` builds; cleanup removes it
- [ ] T056 [P] [US6] Same file (macOS): a test CA in a temporary keychain set to Deny for SSL is absent; one set to TrustRoot for SSL is present
- [ ] T057 [US6] In `src/tds/tls/tds_tls_impl.cpp` `LoadPlatformTrustStore` (~500), Windows branch: skip certificates in `Disallowed` or carrying the two disallowed properties; add one whose `CERT_ENHKEY_USAGE_PROP_ID` lacks server auth without server-auth trust (spec D13) (T055 passes)
- [ ] T058 [US6] Same function, macOS branch (~524): read `SecTrustSettingsCopyTrustSettings`, add only SSL-policy `TrustRoot` / `TrustAsRoot`, and drop any certificate the Admin or User domain denies even if System lists it (T056 passes)
- [ ] T059 [P] [US6] Update `CHANGELOG.md`; file the matching gap upstream for httplib's import (not patched here)

---

## Phase 9: User Story 7 — channel bindings (P3, after DQ-4 and R9)

**Goal**: an integrated login is bound to its TLS channel, so it cannot be relayed (spec D14).

**Independent test**: the Kerberos compose stack's EPA tests pass.

- [ ] T060 [US7] Measure research R9 on `test/kerberos/` with SQL Server Extended Protection `Required`: which binding (`tls-server-end-point` or `tls-unique`) a login must carry; record it in `specs/103-tds-hardening/measured/channel_binding.md` and amend spec D14 if it is not `tls-server-end-point`
- [ ] T061 [US7] Add to `test/kerberos/` a login under EPA `Required` and a TLS-terminating relay proxy; the login succeeds, the relayed one is refused (fails on main for the first)
- [ ] T062 [US7] In `src/tds/tls/tds_tls_impl.cpp`, expose the peer certificate's binding hash (`SSL_get0_peer_certificate`, `X509_get_signature_info`; SHA-256 for MD5 / SHA-1) after the handshake
- [ ] T063 [US7] In `src/include/tds/auth/iauthenticator.hpp` give `ChannelBindings` its data, and in `src/tds/tds_connection.cpp` call `SetChannelBinding` on every hop after TLS and before `InitialBytes`
- [ ] T064 [P] [US7] In `src/tds/auth/krb5_authenticator.cpp` (~534) pass a `gss_channel_bindings_struct` (through the `gssapi_runtime` shim) instead of `GSS_C_NO_CHANNEL_BINDINGS`
- [ ] T065 [P] [US7] In `src/tds/auth/winsspi_authenticator.cpp` (~221) pass a `SEC_CHANNEL_BINDINGS` in a `SECBUFFER_CHANNEL_BINDINGS` buffer on every `InitializeSecurityContextW` call, the first included
- [ ] T066 [US7] Run T061 on the compose stack and on Windows CI (SSPI); update `Kerberos.md` (EPA supported) and `CHANGELOG.md`

---

## Phase 10: Polish & cross-cutting

- [ ] T067 [P] Run `make fuzz-backup-replay` and `make test-debug` once all of US1-US3 are merged; record in `specs/103-tds-hardening/measured/README.md`
- [ ] T068 [P] Add spec 103's summary to `CLAUDE_HISTORY.md` when the last story merges, and mark the spec's Status done
- [ ] T069 Run a new Claude Security scan of `src/codec` (spec § Not in this spec) and of the 16 unfollowed leads, as a follow-up issue

---

## Dependencies & execution order

- **Setup (T001-T002)** before any story's after-numbers (T023, T035, T043).
- **US1, US2, US3**: independent of each other; any order, in parallel.
- **US4** after DQ-3; **US5** after #888 merges; **US6** after DQ-5; **US7** after DQ-4, and T060 before T061-T066.
- **Within a story**: tests → implementation → integration / numbers → docs. In US1, T011 before T012-T013. In US3,
  T040 is one commit.

## Parallel examples

```text
US1 tests together:   T003, T004, T005, T006, T007, T008
US1 decoders:         T014, T015 (different files)
US1 side work:        T017, T018, T019, T020, T021 alongside T009-T013
US2 tests:            T025, T026, T027, T028
US3 tests:            T037, T038, T039
Across stories:       US1, US2 and US3 by three people at once
```

## Implementation strategy

1. **MVP = US1**: the heap overflow (high) and its relatives, with benchmarks that show the scan path did not move.
2. **US2 and US3** next or in parallel: these are the process abort and the injection. US1 to US3 need no owner
   decision and close every finding that needs only a hostile server.
3. **US4 to US7** as their questions are answered. Each one is independent and small.
