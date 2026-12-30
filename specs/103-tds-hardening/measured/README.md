# Spec 103: measurements

How the numbers were taken: the released build before and after a PR, run in turn in one session, one DuckDB thread, on
an Apple silicon Mac against SQL Server 2025 in a local container; the wall time of a query. `MSSQL_DEBUG` was off. A difference below the spread of the runs is noise.

The baseline T001 asks for as a file of its own was not kept: each PR was measured against the build of main it
branched from, which is the "main" column of its file.

- [PR 1](pr1.md): the type check of the per-value path, the width checks
- [PR 2](pr2.md): the bounded token walk
- [The fuzzer's follow-up](fuzz.md): the per-value reader after `fuzz_returning_parser`
- [T061](channel_binding.md): channel bindings and Extended Protection on SQL Server on Linux
