# Spec 103 quickstart: how to check each PR

Prerequisites: `make vcpkg-setup` once on macOS, and `make` (release). For the integration steps:
`cp .env.example .env`, a free `MSSQL_TEST_PORT`, and `make docker-up`.

**The C++ tests are standalone programs, not Catch2.** A test file in `STANDALONE_TEST_SOURCES` (Makefile) is built
and run by `make test-cpp`, which leaves its binary at `build/test/<name>`; run that binary again to repeat one file.
A few files have targets of their own (`make test-instance-resolver`, `make test-login-routing-hops`,
`make test-identity-insert`). `make test` runs the SQL tests.

## Every PR

```bash
make test-cpp                               # every standalone C++ test, the new ones included
make test                                   # the SQL tests that need no server
make test-identity-insert                   # compiles mssql_identifier.hpp with no linking (PR 3 must keep it so)
scripts/ci/test_db.sh run build/release/test/unittest "test/sql/insert/insert_returning*"
scripts/ci/test_db.sh run build/release/test/unittest "test/sql/rowid/*"
```

Expected: all pass. A RETURNING or rowid test that newly fails is a bug in D1's guard (research R2).

## PR 1: widths and types

```bash
make test-cpp
build/test/test_column_metadata             # D2: every allowed width accepted, every other Malformed
build/test/test_returning_parser_types      # D1: a diverging RETURNING column refused before any row
build/test/test_result_stream_targets       # D1: SetTargetVectors with a diverging child / projected column refused
build/test/test_integer_codec               # D3 (and test_float_codec, test_money_codec, test_datetime_codec)
build/test/test_catalog_decimal_shape       # D9: (39,0) (10,11) (300,0) refused; float 53 / datetime2 27 pass
make fuzz-encode-replay                     # fuzz_returning_parser's corpus beside bcp_encode's (needs DuckDB)
```

Performance (research R3): `make bench-materialize`, `test/bench/bench_live_server.sh` with its staged steps, and the
new composite-rowid and `INSERT … RETURNING` steps. Take interleaved runs in one session, before and after, in ns/row.
Expected: the staged cases show no change above noise, and the per-value cost of D3 is reported.

## PR 2: frames and messages

```bash
make test-cpp
build/test/test_tds_socket                  # lengths 0 / 7 / 0x8000 / 0xFFFF: invalid, disconnected, no throw, all readers; the cap
build/test/test_attention_drain             # 10 MB remainder; ack in the last packet, across two, after packets < 13 bytes
build/test/test_result_stream_drain         # a throwing Close from Cancel() and from the final close: no terminate
```

Then `make integration-test`. `test/sql/query/cancellation.test` must still reuse its connection, but it reaches
`DrainAfterCancel`, not the drain D5 changes. The C++ drain test is the check for D5.

## PR 3: SQL text

```bash
make test-cpp
build/test/test_utf16_ill_formed            # E0 'x' ']' / '\'' , C0 A7, C1 9D, … -> U+FFFD; length == size; out <= 2 x in
build/test/test_identifier_utf8             # an ill-formed identifier throws; valid names unchanged
make test-identity-insert                   # the header still compiles alone
fuzz/run.sh utf16 600                       # inside fuzz/Dockerfile: length == size, out <= 2 x in, ] and ' never lost
```

Performance: `test/bench/bench_codec_e2e.sh` with `MSSQL_BENCH_ROW_COUNT=10000000`, plus one large statement with a
single ill-formed byte, and dense errors (Latin-1 bytes in a VARCHAR: `a` / `0xE9` alternating, all `0xE9`).
Expected: valid text unchanged; the one-bad-byte statement within noise of the valid one; dense errors within a small
factor of main.

## PR 4 to PR 7

- **PR 4:** the `ResolveNamedInstance` test is built with DuckDB (it needs a `ClientContext`), so it runs under
  `make test-cpp`, not `test-instance-resolver`. The SPN tests are in `test_spn_host_resolution`, and the routing test
  in `make test-login-routing-hops`. The named-instance stack (`test/named-instance/`) must still connect by
  `host\instance`.
- **PR 5:** the Windows CI job, with an `az.cmd` marker in the working directory. The marker is never written.
- **PR 6:** the platform CI jobs' trust-store tests.
- **PR 7:** `cd test/kerberos && docker compose up -d --build && docker compose exec test-client /run-tests.sh` still
  passes. The Extended Protection tests need a SQL Server on Windows.
  First comes the rest of R9's measurement: which binding a SQL Server on Windows checks (Linux has no Extended
  Protection to turn on: `measured/channel_binding.md`).
  Then a login under it, and a relay through a TLS-terminating proxy, which must be refused.
