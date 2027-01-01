# Spec 103: measurements

How the numbers were taken: the released build before and after a PR, run in turn in one session, one DuckDB thread, on
an Apple silicon Mac against SQL Server 2025 in a local container; the wall time of a query. `MSSQL_DEBUG` was off. A difference below the spread of the runs is noise.

The baseline T001 asks for as a file of its own was not kept: each PR was measured against the build of main it
branched from, which is the "main" column of its file.

- [PR 1](pr1.md): the type check of the per-value path, the width checks
- [PR 2](pr2.md): the bounded token walk
- [PR 3](pr3.md): the UTF-16 encoder, valid and ill-formed text
- [The fuzzer's follow-up](fuzz.md): the per-value reader after `fuzz_returning_parser`
- [T061, T062](channel_binding.md): which channel binding SQL Server checks, on Windows; Extended Protection on Linux

## After PR 1 to PR 5 (T068, 2026-12-30, main 2beefcaa)

- **`make fuzz-backup-replay`** (macOS, no sanitizers): 28 harnesses, 625 inputs, clean.
- **`make fuzz-encode-replay`:** replayed clean in CI by every Linux build. The sanitized run of `fuzz_row_stager` and
  `fuzz_returning_parser` on #994's first commit (Linux, 10 minutes) found nothing.
- **The SQL tests on the debug build** (macOS, no sanitizers, SQL Server 2025, a directory a process): 442 files ran
  and 440 passed. Skipped were what the build or the machine lacks: DuckLake, spatial, a Fabric warehouse, and tests
  that ask for a server set up otherwise.
  - The two that failed, `mssql_backup_chain_feed.test` and `mssql_backup_validate_cache.test`, found one error, not of
    this spec: `mssql_backup_snapshots` compared its rows by a rule that throws on NULL, which a debug build's check of
    every plan runs. Fixed; both pass.
