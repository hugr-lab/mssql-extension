# Spec 103 research: the unknowns behind the plan

Read on main `5cbe38ab` (2026-12-29). Each entry gives a decision, why, and what else was weighed.

## R1. Where the per-value width check goes (D3)

- **Decision:** in the per-value decoders that choose their C++ type by `bytes.size()`, not in the row reader.
  - `integer::DecodeFromTds` (`integer_codec.cpp:186`), `float::DecodeFromTds` (`float_codec.cpp:101`),
    `money::DecodeFromTds` (`money_codec.cpp:40`) and the per-value DATETIMEN decoder now switch on the column's
    declared width and refuse a value of any other size.
  - Boolean needs nothing: it writes a `bool` whatever the size (`boolean_codec.cpp:33`). Uuid needs nothing either:
    it already refuses any size other than 16 (`uuid_codec.cpp:93`).
- **Rationale:** `RowReader::ReadValue` reads the 1-byte-prefixed form before `ReadFramed`, because doing it through
  `ReadFramed` alone measured 15-17% slower (#648's A/B, `tds_row_reader.cpp:446-449`). DECIMAL, DATE, TIME and
  DATETIME2 share that arm with prefixes that vary from column to column, by precision or scale (never within one).
- **Cost:** the switch moves to the declared width, and the size is compared as well. That is one compare per value,
  on the per-value path only; the staged path is untouched. PR 1 reports it in ns/row on the composite-rowid case.
- **Alternatives:** the reader's `BYTE_PREFIX` arm (rejected: shared and measured); the checked `GetDataMutable<T>`
  (rejected by spec 069's bench; it would catch the type, not the width).

## R2. Can the type guard refuse a RETURNING or rowid column that works today? (D1)

- **Decision:** `RequireWritableTarget` follows `ResolveAppend`'s order (`column_ops.cpp:612-620`):
  1. a vector column into ARRAY of FLOAT, as `StageVector` admits it (`column_ops.cpp:372`; its JSON text form only
     when PLP);
  2. `WireTypeDiverges(column, target, diverges)`, read as **both** results. A `false` return (when `GetDuckDBType`
     throws, `column_ops.cpp:401-418`) is a refusal; `diverges == false` is writable;
  3. `diverges` into VARCHAR keeps issue #89's text fallback;
  4. anything else is refused, with the staged path's wording (`row_stager.cpp:286-300`, #554).
- **Where it runs:** in `TakeResult` before the rows, and for the rowid scan in `SetTargetVectors` or once before the
  first chunk. COLMETADATA is adopted in `Initialize` (`mssql_result_stream.cpp:198`), before the targets are set
  (`table_scan.cpp:767`).
- **Scope:** in `pk_columns_added` mode every projected column is per-value (`table_scan.cpp:1022-1047`), not only
  the STRUCT's children.
- **Rationale:** `BuildReadExpression` / `BuildReturningExpression` CAST every catalog type so that the wire brings the
  catalog's type:
  - rowversion as `binary(8)`, BLOB on both sides;
  - char(n) as a trimmed NVARCHAR, and hierarchyid as its text: VARCHAR;
  - json as NVARCHAR(max), whose id is VARCHAR;
  - money / smallmoney as DECIMAL(19,4) / (10,4) on both sides;
  - datetime2, binary and spatial through `IsSupportedRetarget`.
  An independent walk of the RETURNING and rowid types found no legitimate column the rule would refuse.
- **Check, not assumed:** PR 1 runs `test/sql/insert/insert_returning*.test` and `test/sql/rowid/*.test` before and
  after. It adds a DML test on a composite-key table with spatial, sql_variant, vector, hierarchyid and datetime2(7)
  columns (the `pk_columns_added` case). A newly refused column is a bug in the guard.
- **Behaviour change, accepted:** a diverging column in an empty result is refused now. The staged path accepts it.

## R3. The benchmarks

- **Decision:**
  - `make bench-materialize` (synthetic wire images, client CPU only) for PR 1's codec changes;
  - `test/bench/bench_live_server.sh` (process CPU beside wall clock) for the staged cases;
  - **new steps** for the paths PR 1 changes, recorded **before** the fix: a composite-rowid scan (two `int` keys,
    3 million rows) and an `INSERT … RETURNING` over the D2 families;
  - for PR 2, a wide scan at the default packet size and at the largest;
  - `test/bench/bench_codec_e2e.sh` with `MSSQL_BENCH_ROW_COUNT=10000000` for PR 3's UTF-16 path.
- **Rationale:** a fixed-width scan and a BCP INSERT never reach `ConvertValue`, so they cannot show D1 / D3.
- **Bar:** ns/row with `MSSQL_COUNTERS=1`, in interleaved runs of one session. No regression above noise on the staged
  cases; the per-value cost is reported.

## R4. The attention acknowledgement (D5)

- **Decision:** `WaitForAttentionAck` reads packet by packet and keeps a rolling tail of the last 13 bytes. At each
  EOM it tests the tail directly: a DONE / DONEPROC / DONEINPROC token byte, then a status with DONE_ATTN.
- **Rationale:**
  - After an ATTENTION, the server ends its output with a DONE that carries DONE_ATTN, the message's last token
    (13 bytes).
  - `ParseDoneForAttentionAck` walks tokens from the start of its buffer (`tds_protocol.cpp:1491`), so it cannot read
    a tail that starts mid-token.
  - A rolling tail also survives packets shorter than 13 bytes.
- **Callers:** `TdsConnection::Close`, `mssql_simple_query.cpp` (188, 229, 294), `mssql_dml_execute.cpp:36`, and
  `bcp_writer.cpp`'s acknowledgement wait. Its read of the batch's own answer, which #982 words the error from,
  stays a capped `ReceiveMessage`. The scan's own cancel is `MSSQLResultStream::DrainAfterCancel`, which is not changed, so
  `cancellation.test` alone does not exercise this.
- **Alternatives:** a full token parse of the remainder (rejected: rows need the COLMETADATA the cancelled stream
  held); a cap on the drain (rejected: a large legitimate remainder would close a reusable connection, against
  constitution IV).

## R5. The control-message cap (D5, DQ-2)

- **Decision:** `TDS_CONTROL_MESSAGE_MAX = 1 MiB` (DQ-2, confirmed by the owner).
- **Rationale:** a LOGIN7 answer is LOGINACK, ENVCHANGEs and INFOs, a few KB; a FEDAUTHINFO is under 1 KB; a
  PRELOGIN answer is under 100 bytes; DONE answers to BEGIN / COMMIT / BCP are tens of bytes. A logon trigger's
  PRINTs are the only legitimate growth, and 1 MiB is 500 PRINTs of 1 KB each.

## R6. Ill-formed UTF-8 (D7)

- **Decision:** Unicode's "U+FFFD Substitution of Maximal Subparts" (ch. 3, § 3.9), with Table 3-7's ranges per byte
  position, which rule out overlongs (`C0 80`, `C0 A7` → `'`, `C1 9D` → `]` today), surrogates and values past
  U+10FFFF.
- **Speed:** `simdutf::validate_utf8_with_errors` gives the first ill-formed position. The valid run before it goes
  through `convert_valid_utf8_to_utf16le`; `NextScalar` handles only the ill-formed bytes, then the loop resumes.
  `DecodeUtf16LeReplacing` already works this way in the other direction.
- **Agreement:** one `NextScalar` behind the three legacy functions; `fuzz_utf16` asserts length == encoded size.
  Output ≤ 2 × input holds by construction, since each input byte yields at most one UTF-16 code unit. It matters
  because `AppendNVarcharNonPlp` presizes by `input_len * 2` (`string_codec.cpp:150`).
- **Rationale:** it is every mainstream decoder's behaviour, so a value round-trips as it does through SqlClient.

## R7. Forward-confirming a PTR name, and where the cache lives (D11)

- **Decision:** `getaddrinfo(ptr_name)` must return the address that was looked up, or the login is refused. The
  cache moves from a process-wide static map to the per-catalog strategy factory built in `mssql_catalog.cpp`'s pool
  factories. It is passed through `AuthStrategyFactory::Create`, `DeriveDefaultSpn` and the two
  `mssql_kerberos_auth_test*` functions.
- **Limit:** forward confirmation stops a stale or planted PTR record, not an on-path DNS spoofer who forges both
  answers. Channel bindings (D14) answer that.
- **Rationale:** RFC 1912 § 2.1; the pool's factory dies with DETACH.

## R8. `az` on Windows (D12)

- **Decision:** `CreateProcessW` of `%SystemRoot%\System32\cmd.exe /d /c az …` (the shell by its full path) with `lpCurrentDirectory = %SystemRoot%\System32`, and the
  child's stdout read through a pipe.
- **Rationale:** this is what Azure.Identity's `AzureCliCredential` does: `cmd.exe` still searches the current
  directory first, but that directory is now System32, which a user cannot write to. Resolving `az.cmd` on `PATH`
  ourselves would duplicate `cmd`'s PATHEXT rules for no gain.

## R9. Channel bindings for TDS (D14)

- **Half answered** ([T061](measured/channel_binding.md)): SQL Server on Linux gives no way to turn Extended Protection
  on. Question 2 is answered for TLS 1.2 by the sources of every client that binds against SQL Server (go-mssqldb,
  mssql-jdbc, impacket): `tls-unique` (2026-12-31, `measured/channel_binding.md`). Under TLS 1.3 it is open and needs
  a SQL Server on Windows (T062). The questions, on the Kerberos compose stack
  (`test/kerberos/`, SQL Server on Linux):
  1. Does SQL Server on Linux support Extended Protection `Required` at all?
  2. If so, which binding does it check: `tls-server-end-point` (RFC 5929 § 4, defined for TLS 1.3 too) or
     `tls-unique` (undefined in TLS 1.3)?
  The result is recorded under `measured/`, and D14 follows it. If Linux has no EPA, PR 7's server test moves to a
  Windows SQL Server.
- **Known either way:**
  - OpenSSL gives the Finished messages (`SSL_get_finished`, `SSL_get_peer_finished`; which one is `tls-unique` by
    `SSL_session_reused`), and the peer certificate and its signature digest for `tls-server-end-point`
    (`SSL_get0_peer_certificate`, `X509_get_signature_info`); `SSL_export_keying_material` for `tls-exporter`.
  - MIT GSSAPI takes a `gss_channel_bindings_struct`; SSPI takes a `SEC_CHANNEL_BINDINGS` in a
    `SECBUFFER_CHANNEL_BINDINGS` buffer.
- **Cost to users:** a client that binds can be refused behind a TLS-terminating proxy where it logs in today.

## R10. What waits for what

- **DQ-1 to DQ-5:** VGSML answered them on #981; the owner confirmed them (2026-12-30).
- **PR 1 and PR 3:** depend on none of them.
- **PR 2:** after #925, which touches the same socket code.
- **PR 4:** after the spec 096 stack (`auth_strategy_factory`). **PR 5:** after #888.
- **PR 6 and PR 7:** after 0.4.0; PR 7 also after R9.
