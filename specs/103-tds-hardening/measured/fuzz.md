# The per-value reader after `fuzz_returning_parser` (T020 to T022)

1M rows of int, uniqueidentifier, datetime2(7) and varbinary(20), median of 7 runs. "Before" is the build of PR 2.

| | before | after |
|---|---|---|
| staged | 0.275 s | 0.269 s |
| per value: beside a composite rowid | 0.317 s | 0.315 s |

The harness, 50 seconds of libFuzzer on 14 streams without AddressSanitizer (it does not start on macOS): 6.2 million
inputs, no finding. Both of its oracles were seen to fire on the streams of `gen_type_seeds.py --matrix`,
each with the check it guards turned off.
