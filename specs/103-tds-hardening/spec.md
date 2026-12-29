# Spec 103: the TDS client hardened against a hostile server or path

Status: **draft**, 2026-12-29, for review; nothing is built. Its source is a Claude Security scan of `src/tds`,
`src/azure` and their headers (78 files, main `da8fa014`, medium effort, verified by its panel). The report stays
local and is not committed; F1 to F25 below are its finding numbers. Each finding was read again against main
`5cbe38ab` before it went in here. The exploit detail is left out on purpose: this repository is public, and the
fixes are not yet built (DQ-1).

## Problem

Most of the 16 findings share one shape: a value the server sends is trusted in a place where the code that reads it
does not check it. Almost every one of them needs a hostile server, or an attacker on a path whose TLS is off or not
verified (`Encrypt=false`, `TrustServerCertificate=true`). The rest need a spoofed UDP reply, a planted file, or a
distrusted CA.

| | finding | sev. | where (main) | decision | PR |
|---|---|---|---|---|---|
| F1, F17 | a per-value decode writes at the width the wire declares into a vector the catalog typed: heap overflow, a forged `string_t` | high | `type_converter.cpp:383` `ConvertValue`; callers `mssql_returning_parser.cpp:75`, `mssql_result_stream.cpp:693` | D1, D3 | 1 |
| F14, F25 | MONEYN / DATETIMEN declared 1-3 bytes are staged at that stride and decoded as 4 bytes: read past the staging buffer | low | `tds_column_metadata.cpp:247` (`ReadByteLength`), `money_codec.cpp:71`, `datetime_codec.cpp:936` | D2 | 1 |
| F4 | a frame length of 32768-65535 throws from `TdsPacket::Parse` inside `~MSSQLResultStream`: `std::terminate` | med | `tds_packet.cpp:121`, `mssql_result_stream.cpp:130`, `mssql_functions.cpp:137` | D4, D6 | 2 |
| F5 | `ReceiveMessage` gathers packets until EOM with no cap | med | `tds_socket.cpp:1257` | D5 | 2 |
| F3 | the legacy UTF-8 fallback takes 1-3 following bytes unchecked, so a lead byte can swallow one `]` of a `]]` | high | `utf16.cpp:94` `Utf8ToUtf16LEGeneral` | D7, D8 | 3 |
| F15, F16 | decimal precision / scale from `sys.columns` become `LogicalType::DECIMAL` unchecked: an `InternalException` invalidates the instance | low | `mssql_column_info.cpp:363` `MapDecimal`, `target_resolver.cpp:1188` | D9 | 1 |
| F2 | an unauthenticated SQL Browser reply replaces the host dialled, and with it the certificate name and the SPN | high | `mssql_connection_info.cpp:928` | D10 | 4 |
| F8, F23 | the SPN of an IP literal comes from an unconfirmed PTR answer, a routed target's included | med | `auth_strategy_factory.cpp` `ResolveHostForSpn`, `tds_connection.cpp:865` | D11 | 4 |
| F10 | on Windows `az` is run by bare name through `_popen`: `cmd.exe` looks in the current directory first | med | `azure_token.cpp:359` | D12 | 5 |
| F6, F7 | the Windows and macOS trust stores are imported without their distrust (Disallowed store, EKU and disable properties; keychain trust settings) | med | `tds_tls_impl.cpp:500-556` `LoadPlatformTrustStore` | D13 | 6 |
| F12, F13 | Kerberos and SSPI send no channel bindings, so under `TrustServerCertificate=true` the login can be relayed | med | `krb5_authenticator.cpp:534`, `winsspi_authenticator.cpp:221`, `iauthenticator.hpp:89` | D14 | 7 |
| F9, F11 | the process-wide `TokenCache` keyed by the `DatabaseInstance` address | med | `azure_token.cpp:47, 421` | none: #890 removes the cache (spec 096 PR 1b) | -- |

## The performance rule

The scan path is vectorized: the stager copies a chunk's values at a fixed stride and the codec's kernels decode a
whole column at once (spec 055, spec 069's bench). Nothing in this spec may add work per value on that path. Every
check goes where its input is decided:

- **P1. Per result set, not per row.** A value's shape is fixed by COLMETADATA, which is read once per result set. A
  check on a column's width, precision or wire type belongs to the metadata parse (`CheckDeclaration`) or to the place
  that binds the result set to its target vectors. Rows then run as today.
- **P2. Per packet, only beside a compare that is already there.** A frame's length is loaded and compared once per
  packet today (`BufferedPacket`). A second bound on the same value costs nothing measurable next to a 4-32 KB copy.
- **P3. The staged path keeps its fast compare.** `AppendPrefixedFixed<STRIDE>` tests `len == STRIDE` first, and that
  one compare already refuses a wrong width (`row_stager.cpp:101-129`). It does not change. D2 only makes sure that
  `STRIDE` is never a width the kernel misreads.
- **P4. The per-value path keeps `GetDataMutableUnsafe`.** Spec 069 measured the checked form in the per-value
  `DecodeFromTds` bodies and kept the unchecked one (`specs/069-duckdb-v2-migration/bench-results.md`). D1 makes the
  unchecked write sound by proving the vector's type once per result set. It does not switch to the checked form per
  value, which is what the scan suggested. A `D_ASSERT` beside each write keeps debug builds honest.
- **P5. Slow paths stay slow paths.** The UTF-16 fallback runs only after `simdutf::validate_utf8` has failed on the
  vectorized path. D7 changes what that fallback does and leaves the valid path alone.

Each of PR 1 to PR 3 states its before / after numbers in its description, taken with `MSSQL_COUNTERS=1` (not
`MSSQL_DEBUG`, see CLAUDE.md). The cases are a 10-million-row scan of fixed-width columns (int, bigint, money,
datetime, uniqueidentifier, decimal(18,2)), a scan of `nvarchar(200)`, and an INSERT of 100,000 rows through BCP. A
change above noise is a review point, not a footnote.

## Decisions

### PR 1: a value is written at its vector's width

- **D1. The per-value path proves its targets once per result set.** Today `ConvertValue` checks the target type only
  for VARCHAR, VARIANT and ARRAY targets; any other target takes whatever width the wire implies. The staged path
  already asks `WireTypeDiverges` (`column_ops.cpp:401`) once per column. The per-value path is used by `INSERT …
  RETURNING` (`MSSQLReturningParser::TakeResult`) and by the STRUCT children of a composite rowid
  (`MSSQLResultStream` with `target_vectors_`). It now asks the same question at the same moment:
  - **in `TakeResult`**, after the column count is compared and before any row is decoded: for each column,
    `WireTypeDiverges(columns_[i], result_types_[i], diverges)`. A diverging column whose target is not VARCHAR (which
    keeps issue #89's text fallback) fails the statement by name, naming the table, the column, the type the wire
    declares and the type the catalog has. It is an `IOException` like the column-count check beside it. The columns
    stay in this order: undecodable code page, count, types, then the rows.
  - **in `MSSQLResultStream`**, when a result set's COLMETADATA arrives and `target_vectors_` is set, the same loop
    over `target_vectors_[i]->GetType()`, held in a `std::vector<bool>` beside the existing per-column state.
    `ProcessRow` does not look at it. A diverging column has already failed the stream before its first row.
  - One function, `mssql::codec::RequireWritableTarget(column, target_type, context_label)` in `column_ops.hpp`, so
    that the staged and per-value paths cannot drift apart. `WireTypeDiverges` stays the rule, and the new function
    only words the refusal.
- **D2. A byte-length type's width is checked when it is declared.** `CheckDeclaration` (`tds_column_metadata.cpp:409`)
  checks SCALE, DECIMAL and VECTOR. It now also checks the `BYTE_LENGTH` form, with the widths the server can send:
  INTN 1 / 2 / 4 / 8, BITN 1, FLOATN 4 / 8, MONEYN 4 / 8, DATETIMEN 4 / 8, GUID 16. Anything else is `Malformed`, as a
  precision of 39 is today. This runs once per COLMETADATA (P1). After it, `FixedWireWidth`, `IsStageableFixedWidth`
  and the kernels can only see a width they decode right. The two kernels the scan names also refuse a stride other
  than 4 or 8 once per chunk at their entry (`money::DecodeChunkFromStaging`, the DATETIMEN arm), as a second line, not
  per row.
- **D3. On the per-value path a value's length is its column's.** `ReadBytePrefixed` (`tds_row_reader.cpp:116`) takes
  any length and leaves the width to the decoder, and the decoders choose the C++ type by `value.size()`
  (`integer_codec.cpp:186-210` writes `int64_t` for 8 bytes into whatever vector it was given). The per-value
  decoders of D2's families now branch on the column's declared width (INTN / FLOATN / MONEYN / DATETIMEN
  `max_length`, or the fixed type's own width) and refuse a value of any other size, naming the column. That branch
  replaces the `size()` switch each one makes today, so it costs nothing. The row reader is not touched: its
  1-byte-prefix arm was measured on the per-value path (#648), and DECIMAL, DATE, TIME and DATETIME2 share it with
  prefixes that legitimately vary (research R1). The staged path is unchanged (P3). With D1 and D2 this closes F17:
  the vector is the type `GetDuckDBType(column)` gives for `max_length`, and the value is `max_length` bytes.
- **D9. Decimal precision and scale from the catalog queries are checked before they become a type.** `MapDecimal`
  (`mssql_column_info.cpp:363`) and `BCPColumnMetadata::FromServerColumn` (`target_resolver.cpp:1188`) apply the rule
  `CheckDeclaration` applies to COLMETADATA: precision 1..38, scale at most precision. They check the parsed integer
  before its `uint8_t` truncation, where 300 would become 44. A violation is an `InvalidInputException` naming the
  table and column, never DuckDB's `InternalException`, which invalidates the whole instance. This happens once per
  column at metadata load, which is cold.

### PR 2: a frame the client cannot read ends the connection, not the process

- **D4. `BufferedPacket` refuses a frame longer than `TDS_MAX_PACKET_SIZE`** as it refuses one shorter than its header:
  `last_error_`, `connected_ = false`, `invalid = true`. All three readers (`ReceivePacket`, `ReceivePayloadView`,
  `ReceiveMessage`) go through it, so `TdsPacket::Parse` no longer throws for a length any reader can reach. Its throw
  stays for direct callers (the fuzz harnesses). This is one more compare on a value already loaded (P2).
- **D5. `ReceiveMessage` takes a cap.** `ReceiveMessage(message, timeout_ms, max_bytes)`: past `max_bytes` it sets
  `last_error_`, marks the socket disconnected and returns false. The callers and their caps:
  - PRELOGIN, LOGIN7, FEDAUTH, the routing hops, Ping, BEGIN / COMMIT, the BCP and load-transaction answers:
    `TDS_CONTROL_MESSAGE_MAX` (1 MiB, DQ-2). Each of these answers is a few hundred bytes to a few KB.
  - **The attention wait is a drain, not a message.** `WaitForAttentionAck` (`tds_connection.cpp:1265`) may legitimately
    read a large remainder of the cancelled result. It now reads packet by packet, keeps only the last two packets'
    payloads (the ack's DONE is the message's last token, 13 bytes, which can straddle two packets), and runs
    `ParseDoneForAttentionAck` over those at EOM. Its memory is bounded by 64 KB, whatever the remainder.
  - One running total per packet (an add and a compare: P2), and one deadline across the message, as
    `TlsHandshakeTransport` already keeps, instead of a timeout per read.
- **D6. No destructor lets a close throw.** `~MSSQLResultStream` (`mssql_result_stream.cpp:130`) and
  `~MSSQLPreparedSession` (`mssql_functions.cpp:130`) wrap `connection_->Close()` in `try { … } catch (...) {}` and
  drop the connection, as `~TdsConnection`, `~MSSQLTransaction` and `LoadTransaction::Rollback` already do. With D4 the
  known throw is gone, so this guards against the next one.

### PR 3: SQL text that is not valid UTF-8 cannot change the statement

- **D7. The fallback replaces each ill-formed sequence with U+FFFD and consumes only that sequence.** This is
  Unicode's "maximal subpart" rule (Unicode 15, § 3.9, U+FFFD substitution): a lead byte followed by a byte that is not
  `10xxxxxx` ends there. The `]` after it is read as `]`. This applies to `Utf8ToUtf16LEGeneral`,
  `LegacyUtf16LEByteLength` and `LegacyUtf16LEEncodeDirect`, **in one commit**, because `Utf16LEEncodeDirect` writes
  into a buffer presized by the length function: an encoder and a length that disagree are an overflow of their own. A
  surrogate code point (`ED A0 80`), an overlong form (`C0 80`) and a value above U+10FFFF are ill-formed too. The
  vectorized path (`simdutf::validate_utf8`, then `convert_valid_utf8_to_utf16le`) does not change (P5), and
  `Utf16FallbackCount` still counts the fallbacks.
- **D8. An identifier that is not valid UTF-8 is refused where it is quoted.** `mssql::QuoteIdentifier`
  (`query/mssql_identifier.hpp`) refuses a name that `simdutf::validate_utf8` rejects, by name ("column name is not
  valid UTF-8"), before any statement is built. The header stays free of other includes: it declares
  `RequireUtf8Name`, which a new `src/query/mssql_identifier.cpp` defines over simdutf. It runs once per identifier per statement built, at simdutf's speed,
  and never per row. D7 makes the text safe; D8 makes the failure legible. A CTAS from a Parquet file whose column
  name is not UTF-8 fails at bind, not on the server.

### PR 4: where the client connects

- **D10. The Browser's reply gives a port, not a host.** `ResolveNamedInstance` (`mssql_connection_info.cpp:928`)
  keeps the host the user named and takes only `resolved.port`, as Microsoft.Data.SqlClient and the ODBC driver do. The
  advertised `ServerName` is a NetBIOS name on a real Browser, so honouring it was fragile even unattacked. A layout
  that needs the advertised host names it in the connection string (`Server=host2,port`). Whether to keep an opt-in
  for the advertised host is DQ-3. If one is kept, it still verifies the certificate against, and derives the SPN
  from, the host the user named.
- **D11. A PTR answer becomes an SPN only for an address the user typed, and only if it is confirmed.**
  `ResolveHostForSpn`:
  - **forward-confirms** the PTR name: it must resolve back to the same address, or the IP is used as given (the
    pre-#259 SPN), with a WARNING naming `service_principal_name`;
  - **is not used for a routed hop**: an IP-literal routing target under integrated authentication with no explicit
    `service_principal_name` is refused by name. A routed name is used as sent, as today;
  - **caches a confirmed answer for at most the ATTACH's life** (keyed per catalog, not per process), so a poisoned
    answer is not kept for every later catalog.

  Issue #259's case, an IP typed in a connection string to a host with a correct PTR, keeps working.

### PR 5: `az` on Windows

- **D12. The CLI is started by its full path, without a shell.** On Windows, `az.cmd` is looked up on `PATH` only,
  skipping the current directory, and started with `CreateProcessW` (`cmd.exe /d /c "<full path>" …`, its working
  directory `%SystemRoot%\System32`), as Azure.Identity's `AzureCliCredential` does. POSIX keeps `popen` with
  `PATH`, which never searches the working directory. This PR follows #888, where the `cli` source moves into its
  `TokenSource`. It changes that source, not today's `azure_token.cpp`.

### PR 6: the platform's distrust is kept

- **D13.** In `LoadPlatformTrustStore` (`tds_tls_impl.cpp:500`):
  - **Windows** skips a certificate that is also in the `Disallowed` store, or that carries
    `CERT_DISALLOWED_FILETIME_PROP_ID` or `CERT_DISALLOWED_ENHKEY_USAGE_PROP_ID`. A certificate whose
    `CERT_ENHKEY_USAGE_PROP_ID` lacks server authentication is added with `X509_add1_trust_object(NID_server_auth)`
    left out, so OpenSSL does not trust it for TLS. The other way, a verify callback through
    `CertGetCertificateChain` / `CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL)`, is DQ-5.
  - **macOS** reads `SecTrustSettingsCopyTrustSettings` for each certificate. It adds only those whose effective result
    for the SSL policy is `TrustRoot` or `TrustAsRoot`, and leaves out every certificate that the Admin or User domain
    denies, even when the System domain lists it, as Go's `crypto/x509` did.
  - Both run once per process when the store is built. The Azure token requests use httplib's own import, whose same
    gap is reported upstream, not patched here.

### PR 7: channel bindings

- **D14. Integrated authentication carries `tls-server-end-point` channel bindings** (RFC 5929). After the TLS
  handshake, `TlsImpl` exposes the peer certificate's hash: its signature algorithm's hash, SHA-256 for MD5 / SHA-1.
  `IAuthenticator::SetChannelBinding` (a no-op today, `iauthenticator.hpp:89`) is given it before `InitialBytes`, on
  every routing hop. Krb5 passes a `gss_channel_bindings_struct` whose application data is
  `"tls-server-end-point:" + hash`. SSPI passes a `SECBUFFER_CHANNEL_BINDINGS` buffer on every
  `InitializeSecurityContextW` call, the first included. A server with Extended Protection `Required` then accepts the
  client, and one with `Allowed` refuses a relayed login.
  - Whatever DQ-4 decides, `Kerberos.md:826-828` is corrected in this spec's first PR. It says that
    `TrustServerCertificate=yes` "does not weaken Kerberos", and without channel bindings it does.

## PRs

Independent unless noted; each is small enough to review in one sitting.

| PR | decisions | findings | touches | needs |
|---|---|---|---|---|
| 1 | D1, D2, D3, D9 | F1, F17, F14, F25, F15, F16 | `type_converter`, `mssql_returning_parser`, `mssql_result_stream`, `column_ops`, `tds_column_metadata`, the integer / float / money / datetime / boolean / uuid codecs, `mssql_column_info`, `target_resolver` | -- |
| 2 | D4, D5, D6 | F4, F5 | `tds_socket`, `tds_connection`, `mssql_result_stream`, `mssql_functions`, the callers of `ReceiveMessage` | -- |
| 3 | D7, D8 | F3 | `utf16`, `mssql_identifier` | -- |
| 4 | D10, D11 | F2, F8, F23 | `mssql_connection_info`, `instance_resolver`, `auth_strategy_factory`, `tds_connection` | DQ-3 |
| 5 | D12 | F10 | the `cli` token source | #888 merged |
| 6 | D13 | F6, F7 | `tds_tls_impl` | DQ-5 |
| 7 | D14 | F12, F13 | `tds_tls_impl`, `krb5_authenticator`, `winsspi_authenticator`, `Kerberos.md` | DQ-4 |

F9 and F11 close with #890 (spec 096 PR 1b), which removes the `TokenCache`. PR 1b's tests already cover a catalog
that holds its own token, and nothing more is needed here.

## Tests

None of them needs a SQL Server unless it says so; the hostile server is bytes in a test.

- **PR 1**
  - (C++) `CheckDeclaration`: every width D2 allows is accepted and every other one is `Malformed`, for each family.
  - (C++) `MSSQLReturningParser`: a RETURNING result set whose COLMETADATA declares DECIMAL(38,0) for a BOOLEAN target,
    and UNIQUEIDENTIFIER for a BLOB target, is refused before any row is decoded. A matching one decodes as before.
  - (C++) the composite-rowid stream with a diverging child is refused at its COLMETADATA.
  - (C++) the per-value decoder refuses INTN(1) carrying 8 bytes, for each D2 family. The staged path's `ThrowBadPrefix` case stays as it is.
  - (C++) `MapDecimal` / `FromServerColumn`: (39, 0), (10, 11) and (300, 0) are `InvalidInputException`s naming the
    column, and the instance stays valid.
  - **Fuzz:** `fuzz_row_stager` and `fuzz_tds_tokens` take COLMETADATA of the D2 widths. A new
    `fuzz_returning_parser` drives `TakeResult` with random COLMETADATA against a fixed set of catalog types, under
    ASan / UBSan, in `make fuzz-backup-replay`'s replay lane.
- **PR 2**
  - (C++) `BufferedPacket` with a length of 0x8000 and of 0xFFFF: `invalid`, socket disconnected, no throw, through
    each of the three readers.
  - (C++) `ReceiveMessage` past its cap returns false. The attention drain over a 10 MB remainder ending in a DONE ATTN
    that straddles two packets returns true and holds at most two packets.
  - (C++) `~MSSQLResultStream` over a connection whose `Close` throws does not terminate.
- **PR 3**
  - (C++) `Utf8ToUtf16LEGeneral` over `E0 'x' ']'`, `C0 80`, `ED A0 80`, `F4 90 80 80` and a truncated lead at the end
    gives U+FFFD for each ill-formed part, and the `]` survives. `LegacyUtf16LEByteLength` equals the encoded length
    for every case.
  - **Fuzz:** `fuzz_utf16` asserts that length and encode agree on random bytes, and that no output holds fewer `]`
    than the input.
  - (SQL) a CTAS whose source column name is not valid UTF-8 fails at bind by name, and nothing reaches the server.
- **PR 4**
  - (C++) `ResolveNamedInstance` with a Browser reply naming another host dials the named host at the reply's port.
  - (C++) `ResolveHostForSpn`: an unconfirmed PTR gives the IP SPN and a WARNING. A routed IP target under krb5 with no
    SPN is refused.
- **PR 5:** (Windows CI) with an `az.cmd` in the working directory that writes a marker file, the `cli` source runs the
  real CLI (or fails to find one) and the marker is never written.
- **PR 6:** (C++, each platform's CI) a test CA added to `Disallowed` (Windows) or set to Deny (macOS keychain, a
  temporary one) is not in the store `LoadPlatformTrustStore` builds.
- **PR 7:** (the Kerberos compose stack, `test/kerberos/`) with SQL Server's Extended Protection `Required`, a krb5
  login succeeds. A test proxy that terminates TLS and relays the AP-REQ is refused.

## Questions

- **DQ-1. Disclosure.** The repository is public. Proposed: this spec and PR 1 to PR 3 go up after a private GitHub
  security advisory is opened for F1 / F17 and F3, and the PRs reference it. Or: the advisory first, the spec after the
  fixes are released.
- **DQ-2. The control-message cap.** Proposed: 1 MiB, a constant, not a setting. A logon trigger that PRINTs more
  than that would fail the login, by name.
- **DQ-3. The Browser's advertised host.** Proposed: dropped, with no opt-in (D10). Or: an opt-in setting
  `mssql_named_instance_follow_host`, off by default, which keeps the named host for TLS and the SPN.
- **DQ-4. Channel bindings, or a refusal.** Proposed: D14. The cheaper alternative refuses integrated authentication
  beside `TrustServerCertificate=true` without a `ServerCertificate` pin, which breaks the setup `Kerberos.md`
  recommends today.
- **DQ-5. Windows trust.** Proposed: filter the import (D13), one code path with macOS and Linux. Or: let Windows
  decide in a verify callback (`CertVerifyCertificateChainPolicy`), which also brings revocation and the
  automatic-root update, at a network call per handshake.

## Not in this spec

- **The 16 places that researchers noted and no follow-up researcher was sent to.** They are listed in the report's
  Coverage section; a scan of that code alone is the next step, not a guess here.
- **The parts of the codecs the scan read only as background:** the string, binary, decimal, variant, spatial,
  hierarchyid and vector decoders, and `src/codec/code_page`. D1 and D2 bound what reaches them on the TDS path; a
  scan of `src/codec` is a follow-up.
- **`src/backup`**, which reads files, not a server, was not in the scan.
