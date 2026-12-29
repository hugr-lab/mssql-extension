# Spec 103 quickstart: how to check each PR

Prerequisites: `make vcpkg-setup` once on macOS, `make` (release) and `make debug`, and for the integration steps
`cp .env.example .env`, a free `MSSQL_TEST_PORT`, and `make docker-up`.

## Every PR

```bash
make test                                   # unit tests, no server
make debug && make test-debug               # D_ASSERTs on
scripts/ci/test_db.sh run build/release/test/unittest "test/sql/insert/insert_returning*"
scripts/ci/test_db.sh run build/release/test/unittest "test/sql/rowid/composite_pk_rowid.test"
make fuzz-backup-replay                     # the corpora under ASan / UBSan, the new harnesses included
```

Expected: all pass. A RETURNING or rowid test that newly fails is a bug in D1's guard (research R2).

## PR 1: widths and types

The test tags below are the new tests each PR adds (spec § Tests).

```bash
build/release/test/unittest "[tds_column_metadata]"     # D2's table: every allowed width accepted, others Malformed
build/release/test/unittest "[returning_parser]"        # a diverging column refused before any row
build/release/test/unittest "[codec_width]"             # per-value size != declared width refused
build/release/test/unittest "[catalog_decimal]"         # (39,0) (10,11) (300,0) refused by name, instance valid
```

Performance (research R3): `make bench-materialize` and `test/bench/bench_live_server.sh`, three interleaved runs
before and after. Expected: no family's client CPU above noise.

## PR 2: frames and messages

```bash
build/release/test/unittest "[tds_socket]"   # lengths 0x8000 / 0xFFFF: invalid, disconnected, no throw, all three readers
build/release/test/unittest "[attention]"    # 10 MB remainder, ack straddling two packets: true, two packets held
```

Then run `make integration-test` and check that the cancellation tests (`test/sql/query/cancellation.test`) still reuse their
connection.

## PR 3: SQL text

```bash
build/release/test/unittest "[utf16]"        # E0 'x' ']' -> FFFD 'x' ']' ; length == encoded size
fuzz/run.sh utf16 600                        # inside fuzz/Dockerfile: length/encode agreement, ']' count never shrinks
```

Performance: `test/bench/bench_codec_e2e.sh` with `MSSQL_BENCH_ROW_COUNT=10000000`. Expected: unchanged, because
the valid path is untouched (P5).

## PR 4 to PR 7

- **PR 4:** `[instance_resolver]`, `[spn]` unit tests. The named-instance compose stack (`test/named-instance/`) still
  connects by `host\instance`.
- **PR 5:** the Windows CI job, with an `az.cmd` marker in the working directory. The marker is never written.
- **PR 6:** the platform CI jobs' trust-store tests (a temporary distrusted CA).
- **PR 7:** `cd test/kerberos && docker compose up -d --build && docker compose exec test-client /run-tests.sh`,
  first with Extended Protection `Required` (R9's measurement, then the login), then with the relay proxy, which
  must be refused.
