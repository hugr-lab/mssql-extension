# Spec 103: the TDS client hardened against a hostile server or path

Status: **draft, second revision**, 2026-12-29; nothing is built.
- **Source:** a Claude Security scan of `src/tds`, `src/azure` and their headers (78 files, main `da8fa014`, medium
  effort, verified by its panel). The report stays local; F1 to F25 below are its finding numbers. Each finding was
  read again against main `5cbe38ab`.
- **This revision** answers VGSML's review on #981 and an independent read of the first revision (§ Revisions).
- **The split** (settled on #981, 2026-12-30):
  - VGSML built every PR before 0.4.0, all merged: PR 1 (#984), PR 2 (#989), PR 3 (#988), PR 4 (#993), PR 5 (#992,
    #995), the `Kerberos.md` correction (T003, #991) and the RETURNING fuzzer (T020-T023, #994);
  - PR 6 and PR 7 come after 0.4.0;
  - the owner reviews each of them.

## Problem

The scan reported 16 findings. Three more numbers (F17, F23, F25) are reports it joined to another. Most share one
shape: a value the server sends is trusted in a place where the code that reads it does not check it. Almost every
one needs a hostile server, or an attacker on a path whose TLS is off or not verified (`Encrypt=false`,
`TrustServerCertificate=true`). F2 is the exception: it works under the default TLS settings. The rest need a planted
file or a distrusted CA.

| | finding | sev. | where (main) | decision | PR |
|---|---|---|---|---|---|
| F1, F17 | a per-value decode writes at the width the wire declares into a vector the catalog typed: heap overflow, a forged `string_t` | high | `type_converter.cpp:383` `ConvertValue`; callers `mssql_returning_parser.cpp:78`, `mssql_result_stream.cpp:693` | D1, D3 | 1 |
| F14, F25 | MONEYN / DATETIMEN declared 1-3 bytes are staged at that stride and decoded as 4 bytes: read past the staging buffer | low | `tds_column_metadata.cpp:247` (`ReadByteLength`), `money_codec.cpp:71`, `datetime_codec.cpp:936` | D2 | 1 |
| F15, F16 | decimal precision / scale from `sys.columns` become `LogicalType::DECIMAL` unchecked: an `InternalException` invalidates the instance | low | `mssql_column_info.cpp:363` `MapDecimal`, `target_resolver.cpp:1188` | D9 | 1 |
| F4 | a frame length of 32768-65535 throws from `TdsPacket::Parse` inside `~MSSQLResultStream`: `std::terminate` | med | `tds_packet.cpp:121`, `mssql_result_stream.cpp:130`, `mssql_functions.cpp:130` | D4, D6 | 2 |
| F5 | `ReceiveMessage` gathers packets until EOM with no cap | med | `tds_socket.cpp:1257` | D5 | 2 |
| F3 | the legacy UTF-8 fallback takes 1-3 following bytes unchecked, so a lead byte can swallow a `]` of a `]]` or a `'` of a `''` | high | `utf16.cpp:94` `Utf8ToUtf16LEGeneral` | D7, D8 | 3 |
| F2 | an unauthenticated SQL Browser reply replaces the host dialled, and with it the certificate name and the SPN | high | `mssql_connection_info.cpp:928` | D10 | 4 |
| F8, F23 | the SPN of an IP literal comes from an unconfirmed PTR answer, a routed target's included | med | `auth_strategy_factory.cpp` `ResolveHostForSpn`, `tds_connection.cpp:865` | D11 | 4 |
| F10 | on Windows `az` is run by bare name through `_popen`: `cmd.exe` looks in the current directory first | med | `azure_token.cpp:359` | D12 | 5 |
| F6, F7 | the Windows and macOS trust stores are imported without their distrust (Disallowed store, EKU and disable properties; keychain trust settings) | med | `tds_tls_impl.cpp:500-556` `LoadPlatformTrustStore` | D13 | 6 |
| F12, F13 | Kerberos and SSPI send no channel bindings, so under `TrustServerCertificate=true` the login can be relayed | med | `krb5_authenticator.cpp:534`, `winsspi_authenticator.cpp:221`, `iauthenticator.hpp:89` | D14 | 7 |
| F9, F11 | the process-wide `TokenCache` keyed by the `DatabaseInstance` address | med | `azure_token.cpp:47, 421` | none: #890 removes the cache (spec 096 PR 1b, merged with the stack) | -- |

**Release-blocking for 0.4.0:** PR 1, PR 2, PR 3 and D10 of PR 4. D10 belongs there because F2 needs no weakened TLS
setting.

## The performance rule

The scan path is vectorized: the stager copies a chunk's values at a fixed stride, and the codec's kernels decode a
whole column at once (spec 055, spec 069's bench). Nothing in this spec adds work per value on that path. Every check
goes where its input is decided:

- **P1. Per result set, not per row.** A column's width, precision and wire type are fixed by COLMETADATA. A check on
  them belongs to the metadata parse (`CheckDeclaration`), or to the place a result set is bound to its target
  vectors. Rows run as today.
- **P2. Per packet, in the compare that is already there.** `BufferedPacket` compares a frame's length once per
  packet. Both bounds fit one unsigned compare (D4), so the scan path ends with fewer compares per packet than today.
- **P3. The staged path keeps its fast compare.** `AppendPrefixedFixed<STRIDE>` tests `len == STRIDE` first, and that
  one compare already refuses a wrong width (`row_stager.cpp:101-129`). It does not change. D2 only makes sure that
  `STRIDE` is never a width the kernel misreads.
- **P4. The per-value path keeps `GetDataMutableUnsafe`.** Spec 069 measured the checked form in the per-value
  `DecodeFromTds` bodies and kept the unchecked one (`specs/069-duckdb-v2-migration/bench-results.md`). D1 makes the
  unchecked write sound by proving the vector's type once per result set, and a `D_ASSERT` keeps debug builds honest.
  D3 adds a size compare per value on this path only. It is not on the staged path, and PR 1 measures it.
- **P5. Slow paths stay slow paths, and valid runs stay fast.** The UTF-16 fallback runs only after
  `simdutf::validate_utf8` has failed. D7 finds the ill-formed place and converts the valid run before it with
  simdutf, so a large statement with one bad byte stays fast.

**Benchmarks.** PR 1 to PR 3 record before / after numbers in ns/row, with `MSSQL_COUNTERS=1` (not `MSSQL_DEBUG`, see
CLAUDE.md), in interleaved runs of one session. The cases are:
- the staged cases: a scan of fixed-width columns (int, bigint, money, datetime, uniqueidentifier, decimal(18,2)),
  a scan of `nvarchar(200)`, and a BCP INSERT of 100,000 rows;
- **the paths PR 1 changes**: a composite-rowid scan (two `int` keys, 3 million rows) and an `INSERT … RETURNING` of
  the D2 families. A fixed-width scan never reaches `ConvertValue`;
- for PR 2, a wide scan at the default packet size and at the largest;
- for PR 3, besides valid text and one bad byte in a large statement, **dense errors**: Latin-1 bytes in a VARCHAR
  value (`a` / `0xE9` alternating, and all `0xE9`), which must stay within a small factor of main (#988's review
  measured 10-18× with a simdutf call per ill-formed sequence).

**Acceptance:** no regression above noise in ns/row on the staged cases. On the per-value path, the cost of D3 is
reported, not hidden.

## Decisions

### PR 1: a value is written at its vector's width

- **D1. The per-value path proves its targets before its first row.** Today `ConvertValue` checks the target type only
  for VARCHAR, VARIANT and ARRAY targets; any other target takes whatever width the wire implies. The staged path
  asks `WireTypeDiverges` (`column_ops.cpp:401`) once per column. The per-value path has two callers, and both now ask
  the same question:
  - **`INSERT … RETURNING`** (`MSSQLReturningParser::TakeResult`): after the column-count check and before any row is
    decoded. The checks run in this order: undecodable code page, count, types, then the rows.
  - **The rowid scan** (`MSSQLResultStream` with `target_vectors_`): **in `SetTargetVectors`, or once before the
    first chunk is filled.** It cannot be done when COLMETADATA arrives: COLMETADATA is adopted in `Initialize`
    (`mssql_result_stream.cpp:198`), before `BindRowIdTargetVectors` sets the targets (`table_scan.cpp:767`), and a
    second result set is refused anyway (`RefuseSecondResultSet`).
    - In `pk_columns_added` mode every projected column goes through the per-value path, not only the STRUCT's
      children (`table_scan.cpp:1022-1047`). So the check covers every target vector.
    - `ProcessRow` does not look at the result.
  - **The rule** is one function, `RequireWritableTarget(column, target_type, what)` in `column_ops.hpp`, in
    `ResolveAppend`'s order (data-model.md § 2):
    1. A vector column into ARRAY of FLOAT, as `StageVector` admits it (its JSON text form only when PLP).
    2. `WireTypeDiverges(column, target, diverges)`: **a `false` return is a refusal** (a wire type nobody knows,
       which `ResolveAppend` leaves `Unsupported`). A `true` return with `diverges == false` is writable.
    3. `diverges` with a VARCHAR target keeps issue #89's text fallback.
    4. Anything else is refused.
  - **The refusal has the scan's wording:** the staged path's `InvalidInputException` and its remedy text
    (`FinalizeFallbackColumn`, `row_stager.cpp:286-300`, issue #554), with the RETURNING or rowid context added. One
    text for both paths.
  - **One behaviour change:** a diverging column in an *empty* result is now refused too. The staged path accepts it,
    because it never reaches a value. The per-value path refuses it, because the check now comes before the rows.
  - **Postponed past 0.4.0** (VGSML on #981): moving `INSERT … RETURNING` and the composite rowid onto `RowStager`,
    which would retire the per-value path. VGSML measured parse + process at about 44 ns/row on the per-value path and
    36 ns/row staged (two `int` keys, 3 million rows), with the same wall time. Before that move, two things need
    settling: `TryEmitConstant` must not leave a STRUCT child CONSTANT, and `BeginStagedChunk` keeps target vectors
    out because of the caller's validity masks. The guard is the fix; the move is its own PR, with its own numbers.
- **D2. A byte-length type's width is checked when it is declared.** `CheckDeclaration` (`tds_column_metadata.cpp:409`)
  checks SCALE, DECIMAL and VECTOR. It now also checks the `BYTE_LENGTH` form, with the widths MS-TDS allows:
  INTN 1 / 2 / 4 / 8, BITN 1, FLOATN 4 / 8, MONEYN 4 / 8, DATETIMEN 4 / 8, GUID 16. Exactly these six types use the
  form. Anything else is `Malformed`, as a precision of 39 is today. This runs once per COLMETADATA (P1).
  - As a second line, at chunk entry and not per row: `money::DecodeChunkFromStaging` and the DATETIMEN arm of the
    datetime kernel each refuse a stride other than 4 or 8. DATETIMEN's check is written inline in the kernel
    (#984). Going through `FixedTemporalReadLen` would compare the column with its own `max_length`, which is a
    weaker test.
- **D3. On the per-value path, a value's length is its column's.** `ReadBytePrefixed` (`tds_row_reader.cpp:116`)
  takes any length, and the integer, float, money and DATETIMEN decoders choose the C++ type by `value.size()`
  (`integer_codec.cpp:186-210` writes `int64_t` for 8 bytes into whatever vector it was given).
  - **The change:** those four decoders switch on the column's declared width (`max_length`, or a fixed type's own
    width) and refuse a value of any other size, naming the column.
  - **The other two families need nothing:** the boolean decoder writes a `bool` whatever the size
    (`boolean_codec.cpp:33`), and the uuid decoder already refuses any size other than 16 (`uuid_codec.cpp:93`).
  - **The check is not in the row reader:** its 1-byte-prefix arm was measured (#648), and DECIMAL, DATE, TIME and
    DATETIME2 share it with prefixes that vary from column to column, by precision or scale (research R1).
  - **What the fuzzer added** (`fuzz_returning_parser`, T020), where the two paths read one stream differently: a ROW's
    UNIQUEIDENTIFIER is read by its prefix, not as 16 bytes; a 1-byte length of 0 is NULL in an NBCROW too; a temporal
    value longer than its column's is refused, not only a shorter one. In the staged path: a varbinary behind a
    VARCHAR catalog column is rendered as text, and a column it has no decoder for is NULL where the bitmap says so.
  - **Not free:** the switch moves to the declared width, and the size is compared as well. That is a compare per
    value on the per-value path only (P4), and PR 1's numbers show it.
  - With D1 and D2 this closes F17: the vector is the type `GetDuckDBType(column)` gives for `max_length`, and the
    value is `max_length` bytes.
- **D9. Decimal precision and scale from the catalog queries are checked before they become a type**, for `decimal`
  and `numeric` only. `sys.columns` reports precision 53 for `float` and 27 for `datetime2`, which must pass as today.
  - **Where:** `MapDecimal` (`mssql_column_info.cpp:363`), `GetExistingTableColumnMetadata` /
    `BCPColumnMetadata::FromServerColumn` (`target_resolver.cpp:1188`), and the describe behind `mssql_scan`
    (`DescribeFirstResultSet`), which #984 found reads the same shape.
  - **The rule:** precision 1..38 and scale at most precision, checked on the parsed integer before its `uint8_t`
    truncation (where 300 would become 44).
  - **The failure:** an `InvalidInputException` naming the table and column, never DuckDB's `InternalException`,
    which invalidates the whole instance.

### PR 2: a frame the client cannot read ends the connection, not the process

- **D4. `BufferedPacket` refuses a frame outside `[TDS_HEADER_SIZE, TDS_MAX_PACKET_SIZE]` in one unsigned compare:**
  `uint16_t(len - TDS_HEADER_SIZE) > TDS_MAX_PACKET_SIZE - TDS_HEADER_SIZE`. It refuses as the short-frame case does
  today: `last_error_`, `connected_ = false`, `invalid = true`.
  - All three readers (`ReceivePacket`, `ReceivePayloadView`, `ReceiveMessage`) go through it, so `TdsPacket::Parse`
    no longer throws for a length any reader can reach. Its throw stays for direct callers (the fuzz harnesses).
  - The separate length check in `ReceivePayloadView` becomes dead and is removed (P2).
- **D5. `ReceiveMessage` takes a cap.** `ReceiveMessage(message, timeout_ms, max_bytes)`: past `max_bytes` it sets
  `last_error_`, marks the socket disconnected and returns false. It costs one add and one compare per packet (P2).
  - **Timeouts are not changed:** each read keeps the caller's timeout. A message trickled to the cap is bounded by
    the cap; a single deadline across the message would change when a slow login fails, which this spec does not.
  - **The callers** take `TDS_CONTROL_MESSAGE_MAX` (1 MiB, DQ-2): PRELOGIN, LOGIN7, FEDAUTH, the routing hops, Ping,
    BEGIN / COMMIT (`mssql_connection_provider.cpp:315`) and the load-transaction answer (`load_transaction.cpp:39`).
  - **The attention wait is a drain, not a message.** `WaitForAttentionAck` (`tds_connection.cpp:1266`) may
    legitimately read a large remainder of the cancelled result. It now reads packet by packet and keeps a rolling
    tail of the last 13 bytes. At each EOM it tests that tail directly as a DONE / DONEPROC / DONEINPROC token whose
    status carries DONE_ATTN, which is the message's last token.
    - It cannot reuse `ParseDoneForAttentionAck` on a partial buffer: that function walks tokens from the start of
      its buffer (`tds_protocol.cpp:1491`), and a tail starts mid-token.
    - A rolling tail also survives packets shorter than 13 bytes.
    - Its memory is one packet plus 13 bytes, whatever the remainder.
  - **The drain's callers** are `TdsConnection::Close`, `mssql_simple_query.cpp` (188, 229, 294),
    `mssql_dml_execute.cpp:36`, and `bcp_writer.cpp`'s `WaitForAttentionAck`. `bcp_writer.cpp` first reads the
    batch's own answer with `ReceiveMessage` and words its error from it (#982). That read stays a message, with
    the control cap, and only the wait for the acknowledgement after it is the drain.
  - The scan's own cancel goes through `MSSQLResultStream::DrainAfterCancel`, which this spec does not change.
- **D6. No destructor lets anything throw.** The whole body of `~MSSQLResultStream` (`mssql_result_stream.cpp`, from
  its `Cancel()` at line 108, which reaches unguarded `Close()` calls at 1021, 1034 and 1080) and of
  `~MSSQLPreparedSession` (`mssql_functions.cpp:130`) runs inside `try { … } catch (...) {}`. On a catch the
  connection is dropped, not pooled, as `~TdsConnection`, `~MSSQLTransaction` and `LoadTransaction::Rollback` already
  do. With D4 the known throw is gone; this guards against the next one.

### PR 3: SQL text that is not valid UTF-8 cannot change the statement

- **D7. The fallback replaces each ill-formed sequence with U+FFFD and consumes only that sequence.** This is
  Unicode's "maximal subpart" rule (ch. 3, § 3.9): a lead byte followed by a byte outside its position's range (Table
  3-7) ends there. The byte after it is read as itself, a `]` or a `'` included.
  - **Every ill-formed form counts:** a surrogate (`ED A0 80`), an overlong form (`C0 80`, and `C0 A7` / `C1 9D`,
    which decode to `'` / `]` today: a second injection form), and a value above U+10FFFF.
  - **One state machine:** `NextScalar(in, len, i, cp) -> consumed` is used by `Utf8ToUtf16LEGeneral`,
    `LegacyUtf16LEByteLength` and `LegacyUtf16LEEncodeDirect`, **in one commit**, so the length and the encoding cannot
    disagree.
  - **The output bound is pinned:** UTF-16 output ≤ 2 × input bytes, because `AppendNVarcharNonPlp` presizes by
    `input_len * 2` (`string_codec.cpp:150`), not by the length function.
  - **Speed (P5):** valid runs are converted by simdutf. `validate_utf8_with_errors` finds the ill-formed place, the
    run before it goes through `convert_valid_utf8_to_utf16le`, and `NextScalar` handles only the bad bytes. This is
    the shape of `DecodeUtf16LeReplacing` in the other direction.
  - **Valid input on misaligned output:** `Utf16LEEncodeDirect` sends it down the legacy path today. It must give
    byte-identical output to the valid path; a test pins it.
  - `Utf16FallbackCount` still counts the fallbacks.
- **D8. An identifier that is not valid UTF-8 is refused where it is quoted.** `mssql::QuoteIdentifier`
  (`query/mssql_identifier.hpp`) stays header-only and self-contained: `test_ddl_translator.cpp` and
  `test-identity-insert` compile it without linking anything.
  - It gains an inline scalar validator (`IsWellFormedUtf8`, the same Table 3-7 rule), and refuses an ill-formed name
    with `std::invalid_argument` ("identifier is not valid UTF-8"). DuckDB reports that as the statement's error.
  - It runs once per identifier per statement built, on short names, never per row.
  - D7 makes the text safe; D8 makes the failure legible. A CTAS from a file whose column name is not UTF-8 fails
    before anything is sent.

### PR 4: where the client connects

- **D10. The Browser's reply gives a port, not a host.** `ResolveNamedInstance` (`mssql_connection_info.cpp:928`)
  keeps the host the user named and takes only `resolved.port`, as Microsoft.Data.SqlClient and the ODBC driver do.
  - There is no opt-in (DQ-3). A layout that needs the advertised host names it in the connection string
    (`Server=host2,port`).
  - The advertised `ServerName` is a NetBIOS name on a real Browser, so honouring it was fragile even unattacked.
  - A CHANGELOG line states the change.
  - Release-blocking.
- **D11. A PTR answer becomes an SPN only for an address the user typed, and only if it is confirmed.**
  `ResolveHostForSpn`:
  - **forward-confirms** the PTR name: that very name, not one a search list makes of it, must resolve back to the
    same address, or the login is refused, naming `service_principal_name`, as it is for an address with no PTR
    record (#259). Decided by VGSML on 2026-12-30, instead of the IP as the SPN with a WARNING: AD rarely has an SPN
    for an address. A login whose lookup failed is refused too, with the cause; no refusal is held. This stops a
    stale or planted PTR record. It does not stop an on-path DNS spoofer, who can forge both answers; channel
    bindings (D14) are the answer to that;
  - **is not used for a routed hop**: an IP-literal routing target under integrated authentication with no explicit
    `service_principal_name` is refused by name. A routed name is used as sent, as today;
  - **caches a confirmed answer per catalog** for at most the ATTACH's life, not per process. The cache has to be
    passed through the static `AuthStrategyFactory::Create` / `DeriveDefaultSpn` and the two test functions
    (`mssql_kerberos_auth_test*`).

  Issue #259's case, an IP typed in a connection string to a host with a correct PTR, keeps working.

### PR 5: `az` on Windows

- **D12. The CLI runs from System32, by a shell named by its full path.** On Windows the `cli` source starts
  `%SystemRoot%\System32\cmd.exe /d /c az …` with `CreateProcessW`, with `lpCurrentDirectory` set to
  `%SystemRoot%\System32`, and reads stdout through a pipe.
  - `cmd.exe` still searches the current directory first, but that directory is now one a user cannot write to.
    This is Azure.Identity's `AzureCliCredential` (research R8).
  - POSIX keeps `popen` with `PATH`, which never searches the working directory.
  - It changes the `cli` `TokenSource` that #888 introduced (`src/azure/azure_token_source.cpp`).

### The answers of simple queries (before 0.4.0, added 2026-12-30)

- **D15. What `MSSQLSimpleQuery` keeps of an answer is bounded.** D4 to D6 bounded the messages read whole; COMMIT,
  ROLLBACK, DDL, the catalog reads and `mssql_exec` read a packet at a time but kept every row, column description and
  message, with no limit.
  - **`mssql_exec` keeps nothing.** It returns a count, so rows are passed over by their lengths and each message is
    logged as it comes. This one needed no hostile server: a `SELECT` of 1M rows of 80 bytes held 272 MB outside
    `memory_limit`, and now 46 MB, the process itself. A row that has not ended is held in DuckDB's memory.
  - **Control statements** (COMMIT, ROLLBACK, `SET`, `SELECT @@TRANCOUNT`): 1 MiB for the whole answer
    (`TDS_CONTROL_MESSAGE_MAX`), as BEGIN and the login have.
  - **Everything else:** 64 MiB of what is kept (`TDS_HELD_ANSWER_MAX`): rows, descriptions, a token that has not
    ended. The catalog reads take their rows one at a time and keep none here, so a large catalog is not refused.
  - **Past a limit** the statement fails by name and the connection is disconnected, not drained. A COMMIT then says
    that the server may or may not have committed, also when an error came before the limit.
  - **After the review of #1000:** DDL, COPY's and CTAS's own statements and the staged UPDATE / DELETE / MERGE pass
    over rows as `mssql_exec` does: only a trigger returns any. `mssql_exec` and the staged statements wait in slices
    of a second and stop when the query is interrupted. A scan holds at most 64 MiB of messages between two chunks; more are counted, not kept.

### PR 6: the platform's distrust is kept (after 0.4.0)

- **D13.** `LoadPlatformTrustStore` (`tds_tls_impl.cpp:500`) builds the filtered anchor list **once per process** and
  shares it, as the Linux bundle is shared (`BundleCertificates`). Today it is called for every `SSL_CTX`, so for
  every connection that verifies (`ApplyCertificatePolicy`, `tds_tls_impl.cpp:610`). Once per process also makes
  opening a connection cheaper than now. A changed platform store is seen after a restart, which is accepted.
  - **How it is refused** (changed while it was built, 2026-12-30). The first design left a distrusted certificate out
    of the anchors, or added it with a reject object. Neither holds. Left out, it comes back from OpenSSL's own paths
    (macOS keeps `/etc/ssl/cert.pem`) or from the server. With a reject object it hides a trusted certificate of the
    same name and key, since OpenSSL takes the first issuer it finds: measured, a distrusted cross-certificate made
    the servers under its trusted root fail, and US government machines are told to keep such a one in `Disallowed`.
    So OpenSSL gets the trusted anchors, and the platform's rules are asked of the chain it has built and accepted
    (`tls_platform_trust`, a certificate verify callback): the root, the intermediates and the server's own certificate.
  - **Windows** refuses a certificate in `Disallowed`; one whose `CERT_ENHKEY_USAGE_PROP_ID` lacks server
    authentication; one disabled (`CERT_DISALLOWED_FILETIME_PROP_ID`, `CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID`), unless
    for other usages alone, as Microsoft disables some roots for code signing, and from its date on, also one that comes
    while the process runs; and what a root issued after
    `CERT_NOT_BEFORE_FILETIME_PROP_ID`. A property that cannot be read counts against the certificate.
    A self-signed certificate that is only in `CA` is no root, as for Windows; `mssql_windows_roots_only = false`
    brings it back (owner, 2026-12-30).
  - **macOS** reads `SecTrustSettingsCopyTrustSettings` for the User and Admin domains. A denial for SSL in either
    refuses, also for a root of the System domain. A self-signed certificate trusted for one
    host name is an anchor for that host.
  - A rule is found by the SHA-256 of the certificate's signed part: of the whole it would miss a certificate whose
    ECDSA signature was rewritten, which needs no key.
  - **Not covered:** see the header of `tls_platform_trust.hpp`.
  - The Azure token requests use httplib's own import. On Windows it also has the system check the chain
    (`CertGetCertificateChain`), so nothing is missing there. On macOS DuckDB's copy (0.53.1) ignores a denial; httplib
    0.73.0 reads the trust settings (checked 2026-12-30), so there is nothing to report upstream, and it comes when
    DuckDB updates its copy.

### PR 7: channel bindings (after 0.4.0)

- **D14. Integrated authentication carries channel bindings: `tls-unique` (RFC 5929 § 3) over TLS 1.2, none yet over
  TLS 1.3.** Revised 2026-12-31 from the sources of the clients that bind against SQL Server
  ([measured/channel_binding.md](measured/channel_binding.md)); it said `tls-server-end-point` before.
  - **The binding:** after the TLS handshake, `TlsImpl` exposes the first Finished message of the latest handshake:
    the client's on a full handshake (`SSL_get_finished`), the server's on a resumed one (`SSL_get_peer_finished`,
    when `SSL_session_reused`). The application data is `tls-unique:` followed by those bytes, 12 under TLS 1.2.
    `IAuthenticator::SetChannelBinding` (a no-op today, `iauthenticator.hpp:89`) is given it before `InitialBytes`,
    on every routing hop.
  - **Over TLS 1.3 nothing is sent** until T062 measures what SQL Server on Windows takes there (`tls-exporter`, RFC
    9266; `tls-server-end-point`). TLS 1.3 removed `tls-unique`, and no client sends SQL Server a binding there:
    go-mssqldb sends none, mssql-jdbc stops at TLS 1.2, impacket caps strict encryption at TLS 1.2. Capping is not
    done here, because it would break `TlsKeyExchange=pq`, which requires TLS 1.3. So under TDS 8.0 on TLS 1.3 a
    server with Extended Protection `Required` refuses the login; `Kerberos.md` says so.
  - **Krb5** passes a `gss_channel_bindings_struct`: both address types `GSS_C_AF_UNSPEC`, the addresses empty, the
    application data as above. No other client sends one over Kerberos to SQL Server (go-mssqldb's krb5 path sends
    none; mssql-jdbc does through Java GSS), so T062 measures it.
  - **SSPI** passes a `SEC_CHANNEL_BINDINGS`: the 32-byte header (address types and lengths 0, offsets 32,
    `cbApplicationDataLength`, `dwApplicationDataOffset` = 32) and then the application data, in a
    `SECBUFFER_CHANNEL_BINDINGS` buffer on every `InitializeSecurityContextW` call, the first included. It is the
    struct Schannel's `SECPKG_ATTR_UNIQUE_BINDINGS` gives, built here because the TLS is OpenSSL's.
  - **Effect:** a server with Extended Protection `Required` accepts the client over TLS 1.2, and a relayed login is
    refused.
  - **A new refusal:** a client that sends bindings can be refused behind a proxy that terminates TLS, where it logs in
    today. The CHANGELOG and `Kerberos.md` say so.
  - **Measured:** SQL Server on Linux gives no way to turn Extended Protection on ([T061](measured/channel_binding.md)).
    Over TLS 1.2 the binding is the one every client that works with Extended Protection sends; T062 confirms it on a
    SQL Server on Windows, for Kerberos and SSPI, and settles TLS 1.3.
  - **Done apart from PR 7:** `Kerberos.md:826-828` corrected (#991). It said that `TrustServerCertificate=yes` "does
    not weaken Kerberos", and without channel bindings it does.

## PRs

| PR | decisions | findings | touches | who | needs | built |
|---|---|---|---|---|---|---|
| 1 | D1, D2, D3, D9 | F1, F17, F14, F25, F15, F16 | `type_converter`, `mssql_returning_parser`, `mssql_result_stream`, `column_ops`, `row_stager` (wording), `tds_column_metadata`, the integer / float / money / datetime codecs, `mssql_column_info`, `target_resolver` | VGSML | -- | #984 |
| 2 | D4, D5, D6 | F4, F5 | `tds_socket`, `tds_connection`, `mssql_result_stream`, `mssql_functions`, `bcp_writer`, the callers of `ReceiveMessage` | VGSML | #925 (same files) | #989 |
| 3 | D7, D8 | F3 | `utf16`, `mssql_identifier.hpp` | VGSML | -- | #988 |
| 4 | D10, D11 | F2, F8, F23 | `mssql_connection_info`, `auth_strategy_factory`, `tds_connection`, the pool factories | VGSML | the 096 stack | #993, #999 |
| 5 | D12 | F10 | `azure_token_source.cpp` | VGSML | #888 | #992, #995 |
| 6 | D13 | F6, F7 | `tds_tls_impl`, `tls_platform_trust` | VGSML | -- | #1001, #1005, #1007 |
| 7 | D14 | F12, F13 | `tds_tls_impl`, `krb5_authenticator`, `winsspi_authenticator`, `Kerberos.md` | VGSML | R9's binding, measured on a SQL Server on Windows (T062) | not yet |
| docs | -- | F12, F13 (the claim) | `Kerberos.md:826-828` | VGSML | -- | #991 |

F9 and F11 close with #890, which removes the `TokenCache`. D15, beyond the scan's findings, is #1000 and #1003.

## Tests

None of them needs a SQL Server unless it says so; the hostile server is bytes in a test. The C++ tests are the
repository's standalone programs (`STANDALONE_TEST_SOURCES`, run by `make test-cpp`), not Catch2.

- **PR 1**
  - (C++) `CheckDeclaration`: every width D2 allows is accepted, and every other one is `Malformed`, for each family.
  - (C++) `MSSQLReturningParser`: a RETURNING result set whose COLMETADATA declares DECIMAL(38,0) for a BOOLEAN
    target, or UNIQUEIDENTIFIER for a BLOB target, is refused before any row is decoded, with the scan's wording. A
    matching one decodes as before.
  - (C++) the rowid stream: `SetTargetVectors` with a diverging child, and in `pk_columns_added` mode with a diverging
    projected column, is refused before the first chunk.
  - (C++) the integer, float, money and DATETIMEN per-value decoders refuse a size other than the declared width (for
    example INTN(1) carrying 8 bytes). The staged path's `ThrowBadPrefix` case stays as it is.
  - (C++) the staged MONEYN / DATETIMEN kernels refuse strides 1-3 at chunk entry.
  - (C++) `MapDecimal` / `FromServerColumn`: (39, 0), (10, 11) and (300, 0) are `InvalidInputException`s naming the
    column; `float` (53) and `datetime2` (27) map as today.
  - (SQL, the integration server) every `test/sql/insert/insert_returning*.test` and `test/sql/rowid/*.test`, plus a
    new DML test on a composite-key table with spatial, sql_variant, vector, hierarchyid and datetime2(7) columns, pass
    unchanged.
  - **Fuzz:** `fuzz_row_stager` and `fuzz_tds_tokens` gain seeds of the D2 widths. A new `fuzz_returning_parser`
    drives `TakeResult` with random COLMETADATA against a fixed set of catalog types. It needs DuckDB, so it replays
    in `make fuzz-encode-replay`.
- **PR 2**
  - (C++) `BufferedPacket` with lengths 0, 7, 0x8000 and 0xFFFF: `invalid`, socket disconnected, no throw, through each
    of the three readers.
  - (C++) `ReceiveMessage` past its cap returns false and disconnects.
  - (C++) the attention drain over a 10 MB remainder returns true, holding at most one packet plus 13 bytes, for an
    ack inside the last packet, across the last two, and after packets shorter than 13 bytes. Run through
    `TdsConnection::Close` and the simple-query cancel.
  - (C++) `~MSSQLResultStream` over a connection whose `Close` throws, from `Cancel()` and from the final close, does
    not terminate.
- **PR 3**
  - (C++) the three legacy functions over `E0 'x' ']'`, `E0 'x' '\''`, `C0 80`, `C0 A7`, `C1 9D`, `ED A0 80`,
    `F4 90 80 80`, a truncated lead at the end, and `C2` alone give U+FFFD for each ill-formed part, with every
    following `]` and `'` kept. The length equals the encoded size, and the output is ≤ 2 × the input.
  - (C++) `Utf16LEEncodeDirect` of valid input into a misaligned buffer is byte-identical to the valid path.
  - (C++) `QuoteIdentifier` of an ill-formed name throws; a valid name is unchanged.
  - **Fuzz:** `fuzz_utf16` asserts length == encoded size, output ≤ 2 × input, and that no output holds fewer `]` or
    `'` code units than the input has bytes of them.
- **PR 4**
  - (C++, with DuckDB) `ResolveNamedInstance` with a Browser reply naming another host dials the named host at the
    reply's port. It needs a `ClientContext`, so it is not in the DuckDB-free `test-instance-resolver`.
  - (C++) `ResolveHostForSpn` with a stub resolver: an unconfirmed PTR gives the IP SPN and a WARNING; two catalogs
    share no cache entry; a routed IP target under krb5 with no SPN is refused.
- **PR 5:** (Windows CI) with an `az.cmd` that writes a marker file in the working directory, the `cli` source runs and
  the marker is never written.
- **PR 6:** (`test_tls_platform_trust`) a server under a test CA in `Disallowed`, one with a restricting property (Windows,
  stores in memory), or one denied by trust settings (macOS, made in memory) is refused. The store is read once.
- **PR 7:** (a SQL Server on Windows: T061) with Extended Protection `Required`, a krb5 login succeeds and a relayed
  one through a TLS-terminating proxy is refused.

## Questions

VGSML answered all five on #981 (2026-12-29). The owner confirmed all five as answered (2026-12-30).

- **DQ-1. Disclosure.** The spec is already public, so time to the fixes matters more than order. VGSML proposes a
  private GitHub security advisory for F1 / F17, F2 and F3 now, published with the release that has the fixes.
  F1's reach is wider than the table says (VGSML); PR 1 covers it.
- **DQ-2. The control-message cap.** 1 MiB, a constant. VGSML agrees.
- **DQ-3. The Browser's advertised host.** Dropped, with no opt-in, and a CHANGELOG line. VGSML agrees.
- **DQ-4. Channel bindings, or a refusal.** D14, not a refusal. VGSML agrees.
- **DQ-5. Windows trust.** Filter the import (D13), built once and shared. VGSML agrees, with the reject object and
  the per-process build.

## Not in this spec

- **The 16 places that researchers noted and no follow-up researcher was sent to.** A scan of that code alone is the
  next step.
- **The parts of the codecs the scan read only as background:** the string, binary, decimal, variant, spatial,
  hierarchyid and vector decoders, and `src/codec/code_page`. A scan of `src/codec` is a follow-up.
- **`src/backup`**, which reads files, not a server, was not in the scan.
- **The per-value path onto `RowStager`** (D1, postponed past 0.4.0).

## Revisions

**Third.** 2026-12-31. D14's binding is `tls-unique` over TLS 1.2 and none yet over TLS 1.3, from the
sources of go-mssqldb, mssql-jdbc and impacket (`measured/channel_binding.md`); it said `tls-server-end-point`. T062 and
T063 follow.

**Second.** VGSML's review on #981 and an independent read of the first revision.
- **D1:** the rowid check moves to `SetTargetVectors` / before the first chunk, and covers `pk_columns_added`'s
  projected columns. `WireTypeDiverges`' `false` return is a refusal. The wording is the scan's (#554). The empty
  result's change is stated. Moving to `RowStager` is postponed.
- **D2:** DATETIMEN's stride check (as built in #984: inline, 4 or 8).
- **D3:** only the four families that choose by size; its cost is stated and measured.
- **D4:** one unsigned compare, and `ReceivePayloadView`'s check is removed.
- **D5:** per-read timeouts kept; the drain tests a rolling 13-byte tail, not `ParseDoneForAttentionAck`; its
  callers are named.
- **D6:** the whole destructor body.
- **D7:** `'` and the overlong forms, the 2 × bound, simdutf for valid runs, misaligned valid output.
- **D8:** header-only kept.
- **D9:** decimal / numeric only.
- **D11:** what forward confirmation does not stop.
- **D12:** one way, `cmd.exe` by full path from System32.
- **D13:** reject, not omit; once per process. (Changed when built: the rules are asked of the built chain.)
- **D14:** the proxy refusal stated; R9 checks the Linux server first.
- **Also:** benchmarks for the changed paths; the C++ test runner corrected; the split, the release-blocking set and
  VGSML's answers to DQ-1 to DQ-5.

**First.** 2026-12-29, from the scan.
