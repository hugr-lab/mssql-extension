# Spec 103 research: the unknowns behind the plan

Read on main `5cbe38ab` (2026-12-29). Each entry gives a decision, why, and what else was weighed.

## R1. Where the per-value width check goes (D3)

- **Decision:** in the per-value family decoders, not in the row reader. `integer::DecodeFromTds`
  (`integer_codec.cpp:186`), `float::DecodeFromTds` (`float_codec.cpp:101`), `money::DecodeFromTds`
  (`money_codec.cpp:40`) and the DATETIMEN, BITN and GUID arms already branch on `bytes.size()`. Each now branches
  on the column's declared width (`column.max_length` for the nullable forms, the type's own width for the fixed
  ones), and refuses `bytes.size() != width` in that same branch.
- **Rationale:** `RowReader::ReadValue` reads the 1-byte-prefixed form before `ReadFramed` because doing it through
  `ReadFramed` alone measured 15-17% slower (#648's A/B, `tds_row_reader.cpp:446-449`). A conditional width compare
  there would sit on every per-value read of DECIMAL, DATE, TIME and DATETIME2, whose prefixes legitimately vary. In
  the decoder the compare replaces the `size()` test it already makes, so it costs nothing.
- **Alternatives:** the reader's `BYTE_PREFIX` arm (rejected: it is shared and measured); the checked
  `GetDataMutable<T>` (rejected by spec 069's bench, and it would catch the type, not the width).
- The spec's D3 is reworded to match.

## R2. Can the type guard refuse a RETURNING or rowid column that works today? (D1)

- **Decision:** `RequireWritableTarget` follows `ResolveAppend`'s order exactly (`column_ops.cpp:612-620`). First,
  a vector column into an ARRAY is accepted (`StageVector`). Then `WireTypeDiverges`: same type, two VARCHARs, or an
  `IsSupportedRetarget` exemption (datetime2 into any TIMESTAMP, binary into any `string_t` target, spatial UDT into
  GEOMETRY, a backup's json / xml disk form) is accepted. A diverging column whose target is VARCHAR keeps issue
  #89's text fallback; any other diverging column is refused.
- **Rationale:** the staged scan already refuses nothing that this would refuse. Every catalog type is read by
  `BuildReadExpression` / `BuildReturningExpression`, whose CASTs give the wire the catalog's type: rowversion as
  `binary(8)` (BLOB both sides), char(n) as a trimmed NVARCHAR (VARCHAR), hierarchyid as its text (VARCHAR), json as
  NVARCHAR(max) (VARCHAR id), money / smallmoney (DECIMAL(19,4) / (10,4) both sides).
- **Check, not assumed:** PR 1 runs `test/sql/insert/insert_returning*.test` (the UDT columns' file included) and `test/sql/rowid/composite_pk_rowid.test` on the integration server
  before and after. Any newly refused column is a bug in the guard, not a new refusal to accept.
- **Alternatives:** a second, per-value-path rule (rejected: two rules drift, which is how F1 arose).

## R3. The benchmarks for P1-P5

- **Decision:**
  - `make bench-materialize` (synthetic wire images, client CPU only) for PR 1's codec changes;
  - `test/bench/bench_live_server.sh` (process CPU beside wall clock, one step per type family) for PR 1 and PR 2;
  - `test/bench/bench_codec_e2e.sh` with `MSSQL_BENCH_ROW_COUNT=10000000` for PR 3's UTF-16 path.
- **Rationale:** `bench_live_server.sh` separates the client's cost from the server's. A per-value or per-packet
  cost shows there, where wall clock alone (`bench_tpch_e2e.sh`) drowns it.
- **Bar:** a change above run-to-run noise (three runs each way, interleaved) is reported with its cause in the PR.

## R4. The attention acknowledgement (D5)

- **Decision:** `WaitForAttentionAck` reads packet by packet and keeps the payloads of the last two packets. At EOM
  it runs `ParseDoneForAttentionAck` over them, then discards the message if the ack was not in it and reads the
  next.
- **Rationale:** MS-TDS, the attention signal: after an ATTENTION the server ends its output with a DONE whose status carries
  DONE_ATTN, and that DONE is the last token of the message. It is 13 bytes, so it lies in the last packet, or across
  the last two when the final packet's payload is shorter than 13 bytes. The current code gathers the whole remainder
  of a cancelled result in one vector (`tds_connection.cpp:1285`).
- **Alternatives:** a full token parse of the remainder (rejected: the remainder may be rows whose framing needs the
  COLMETADATA the cancelled stream held); a cap on the drain (rejected: a large legitimate remainder would close a
  connection that could be reused, against constitution IV).

## R5. The control-message cap (D5, DQ-2)

- **Decision:** `TDS_CONTROL_MESSAGE_MAX = 1 MiB` (proposed; DQ-2 is the owner's).
- **Rationale:** a LOGIN7 answer is LOGINACK, ENVCHANGEs and INFOs, a few KB; a FEDAUTHINFO is under 1 KB; a
  PRELOGIN answer is under 100 bytes; DONE answers to BEGIN / COMMIT / BCP are tens of bytes. A logon trigger's
  PRINTs are the only legitimate growth, and 1 MiB is 500 PRINTs of 1 KB each.

## R6. Ill-formed UTF-8 (D7)

- **Decision:** the Unicode "maximal subpart" substitution (The Unicode Standard, ch. 3, § 3.9, "U+FFFD Substitution
  of Maximal Subparts"; the same as the WHATWG encoding standard). The valid lead / continuation ranges come from
  Table 3-7, which also rules out overlongs, surrogates and values past U+10FFFF.
- **Rationale:** it is the behaviour of every mainstream decoder, so a value round-trips the same as through
  SqlClient. A continuation byte is consumed only if it is in its position's range.
- **Length and encode agree by construction:** one state machine, `NextScalar(input, len, i) -> (code_point,
  consumed)`, is used by `Utf8ToUtf16LEGeneral`, `LegacyUtf16LEByteLength` and `LegacyUtf16LEEncodeDirect`.
  `fuzz_utf16` asserts that the length equals the encoded size.

## R7. Forward-confirming a PTR name, and where the cache lives (D11)

- **Decision:** `getaddrinfo(ptr_name)` must return the address that was looked up, or the IP is used as given.
  The cache moves from a process-wide static map to the strategy factory that the catalog's pool owns (built in
  `mssql_catalog.cpp`'s pool factories), so it lives as long as the ATTACH.
- **Rationale:** forward-confirmed reverse DNS is the usual guard (RFC 1912 § 2.1); the pool's factory already
  outlives each login and dies with DETACH.

## R8. `az` on Windows (D12)

- **Decision:** `CreateProcessW` of `cmd.exe /d /c az …` with `lpCurrentDirectory = %SystemRoot%\System32`, and the
  child's stdout read through a pipe.
- **Rationale:** this is what Azure.Identity's `AzureCliCredential` does: `cmd.exe` still searches the current
  directory first, but that directory is now System32, which a user cannot write to. Resolving `az.cmd` on `PATH`
  ourselves would duplicate `cmd`'s PATHEXT rules for no gain.

## R9. Channel bindings for TDS (D14)

- **Open, measured first.** Which binding SQL Server's Extended Protection checks over TDS is to be **measured on the
  Kerberos compose stack** (`test/kerberos/`), with Extended Protection `Required`, before PR 7 is written. The
  candidates are `tls-server-end-point` (RFC 5929 § 4, defined for TLS 1.3 as well) and `tls-unique`, which TLS 1.3
  does not define. The documentation names "channel binding" without saying which. PR 7 starts with that
  measurement, recorded under `measured/`, and the spec's D14 follows it.
- **Known either way:** OpenSSL gives the peer certificate (`SSL_get0_peer_certificate`) and its signature digest
  (`X509_get_signature_info`). MIT GSSAPI takes a `gss_channel_bindings_struct` whose `application_data` is the
  binding; SSPI takes a `SEC_CHANNEL_BINDINGS` in a `SECBUFFER_CHANNEL_BINDINGS` buffer.

## R10. What PR 1 to 3 do not wait for

DQ-1 to DQ-5 are the owner's. PR 1 to PR 3 depend on none of them (DQ-2's value is a constant, easy to change). PR 4
waits for DQ-3, PR 6 for DQ-5, and PR 7 for DQ-4 and R9.
