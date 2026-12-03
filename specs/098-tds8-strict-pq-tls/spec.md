# Spec 098: TDS 8.0 strict encryption, and a post-quantum key exchange where the server has one

Status: **draft**, 2026-12-03. Written on the maintainer's request of the same day ("do we support the
correct pq algorithms", then "create a spec as plan 98"). Line references were taken at main `c2eb4fc0`.

Markers: **[spec]** a Microsoft open specification (MS-TDS); **[doc]** Microsoft Learn or OpenSSL
documentation, to be re-read before the PR that depends on it; **[measure]** to be measured before the PR
that depends on it (§ Experiments); **[measured]** measured, recorded in `measured/<id>.md`; **(proposed)**
a choice this spec proposes and the owner has not made.

## Problem

A session recorded today can be decrypted later by whoever can break its key exchange. The defence is a
key exchange that a quantum computer is not known to break: the hybrid group `X25519MLKEM768` (X25519 with
ML-KEM-768, FIPS 203), which exists in TLS 1.3 only. TLS 1.2 has no post-quantum group.

The extension's side of that is already in place and costs nothing:

- OpenSSL is 3.6.0, static, from vcpkg (`vcpkg.json`). ML-KEM, ML-DSA and SLH-DSA are in OpenSSL since 3.5.
- `TlsImpl::Initialize` (`src/tds/tls/tds_tls_impl.cpp:428-437`) sets a minimum of TLS 1.2 and nothing
  else: no maximum, no group list, no cipher list. So OpenSSL's defaults apply, and since 3.5 those offer
  `X25519MLKEM768` first, with a key share, beside `x25519` [doc].
- TLS 1.3 through the TDS 7.x PRELOGIN wrapping works on the client (`test/cpp/test_tds_socket.cpp`,
  `TestEnableTls`, the "TLS 1.3 is the regression" cases).

What decides the outcome is the server, and E1 measured it: see § Measured. In short, the client offers
the post-quantum group on every connection and no SQL Server we can run takes it.

The second problem is independent of quantum computers. Under TDS 7.x the first bytes on the wire are a
cleartext PRELOGIN, and TLS starts inside TDS packets. A TLS-inspecting or TLS-terminating device cannot
handle that, the protocol version cannot be pinned by network policy, and a server set to **Force Strict
Encryption** refuses the connection. TDS 8.0 (SQL Server 2022, Azure SQL Database, Azure SQL Managed
Instance) puts TLS first, like HTTPS [spec]. ODBC 18, `Microsoft.Data.SqlClient` 5, JDBC 11 and
`go-mssqldb` reach it with `Encrypt=Strict`. The extension has no TDS 8.0 at all: `Encrypt` is a boolean
(`TakeFlag(params, "encrypt", …)`, `src/mssql_connection_info.cpp:642`), every LOGIN7 says
`TDS_VERSION_7_4` (`src/tds/tds_protocol.cpp:318, 573, 1855, 2059`), and there is no ALPN.

## Measured

`measured/E1-negotiated.md`, 2026-12-03, on throwaway containers:

| Server | Transport | Version | Key exchange |
|---|---|---|---|
| 2017 (OpenSSL 1.1.1) | the extension, TDS 7.4 | TLS 1.2 | x25519 |
| 2019 (OpenSSL 1.1.1f) | the extension, TDS 7.4 | TLS 1.2 | x25519 |
| 2017, 2019 | TLS first (`openssl s_client`, ALPN `tds/8.0`) | no answer; the client's deadline ends it | |
| 2022 (OpenSSL 3.0.2) | the extension, TDS 7.4 | TLS 1.2 | x25519 |
| 2025 (OpenSSL 3.0.13) | the extension, TDS 7.4 | TLS 1.2 | x25519 |
| 2025, only TLS 1.3 allowed | the extension, TDS 7.4 | refused by the server | |
| 2025 with OpenSSL 3.5.4 | the extension, TDS 7.4 | TLS 1.2 | x25519 |
| 2025 (OpenSSL 3.0.13) | TLS first (`openssl s_client`, ALPN `tds/8.0`) | TLS 1.3 | X25519 |
| 2025 with OpenSSL 3.5.4 | TLS first | TLS 1.3 | **X25519MLKEM768** |

Three findings carry the spec:

1. **TDS 7.4 is TLS 1.2.** The server answers 1.2 to a TDS 7.x client even when it allows 1.3 and the
   client offers it. No setting on either side changes that.
2. **TLS first is TLS 1.3, and the hybrid group follows from the server's TLS library alone.** With OpenSSL
   3.5 under it, SQL Server 2025 chose `X25519MLKEM768` with no SQL Server setting.
3. **A strict connection needs a certificate configured on the server.** With the self-generated one the
   server closes the connection (errorlog 17821). On 2022 on Linux a configured self-signed certificate was
   refused the same way; what it wants is E2's.

So TDS 8.0 is the whole distance between the extension and a post-quantum key exchange: R1 is the work,
and the rest of the spec is policy and reporting around it.

## What each server version can have

The extension supports SQL Server 2017 to 2025 and that does not change: `Encrypt=true` stays the default
and stays TDS 7.4. What a version can reach beyond it:

| Version | `Encrypt=true` (TDS 7.4) | `Encrypt=Strict` (TDS 8.0) | Post-quantum key exchange |
|---|---|---|---|
| 2017 | TLS 1.2 [measured] | never: the server has no TDS 8.0 and answers a ClientHello with silence [measured] | never |
| 2019 | TLS 1.2 [measured] | never, the same [measured] | never |
| 2022 | TLS 1.2 [measured] | yes [doc]; on Linux refused so far for its certificate [measured], E2 | where TLS 1.3 and a library with ML-KEM meet: Windows Server 2025 [measure: E3]; not on Linux, whose 2022 cannot allow TLS 1.3 [measured] |
| 2025 | TLS 1.2 [measured] | TLS 1.3 [measured, transport only] | yes, as soon as the server's TLS library has ML-KEM [measured with OpenSSL 3.5] |
| Azure SQL Database, Managed Instance, Fabric | [measure: E4] | [doc] yes; [measure: E4] | [measure: E4] |

For 2017 and 2019 no client can do more. Traffic to them is protected against a later decryption only
from outside TDS: a tunnel whose own key exchange is post-quantum (OpenSSH 9.9+, a VPN, a TLS 1.3 proxy),
or an upgrade. § D7 says so to the user.

Two rules follow for the client:

- **No fallback from strict.** `Encrypt=Strict` against 2017 / 2019 fails; it does not try TDS 7.4. A
  fallback is a downgrade anyone on the path can force by dropping the first packets.
- **The failure names the cause.** The server sends nothing, so the handshake ends on its deadline
  (`mssql_connection_timeout`, as every login read since issue #302). A strict handshake that read zero
  bytes says: "the server did not answer a TLS handshake; `Encrypt=Strict` needs SQL Server 2022 or later
  (TDS 8.0)". It costs the whole timeout, once per attempt; nothing shorter tells a slow server from an
  old one.

## Scope

In scope:
- **R1:** `Encrypt=Strict`: TDS 8.0, TLS before any TDS byte, for every authentication the extension has
  (SQL, FEDAUTH, Kerberos / SSPI) and across a routing hop.
- **R2:** what a connection negotiated is visible without `MSSQL_DEBUG`: version, cipher suite and key
  exchange group.
- **R3:** a policy option that refuses a connection whose key exchange is not post-quantum.
- **R4:** an escape hatch for the group list, for a network device that drops a large ClientHello.
- **R5:** the same policy for the extension's other TLS client, the Azure AD token requests.

Out of scope:
- **Post-quantum authentication.** The server proves its identity with an RSA or ECDSA certificate. That is
  no "record now, decrypt later" risk: forging it needs the quantum computer at the time of the
  connection. OpenSSL 3.5+ verifies an ML-DSA chain already, so nothing is to be built when servers present
  one.
- **Kerberos and SSPI.** The system's libraries, not ours.
- **`https://` and `s3://` reads of backup files.** DuckDB's httpfs makes those connections.
- **Encrypted backups** (spec 087). Their key is wrapped by the server's certificate; a file format, not
  a session.
- **Always Encrypted.** Not supported by the extension at all.
- **The server's configuration.** Documented for the user (§ D7), not done by the extension.

## Design

### D1. `Encrypt` takes three values

`Encrypt` becomes an enum, `tds::EncryptMode { Optional, Mandatory, Strict }`, with the drivers' spellings:

| Value | Meaning | Today |
|---|---|---|
| `false` / `no` / `optional` | No TLS unless the server requires it. Today a server answering `ENCRYPT_REQ` is refused (`tds_connection.cpp:302`); that stays. | `use_encrypt = false` |
| `true` / `yes` / `mandatory` | TDS 7.4, TLS inside PRELOGIN packets. The default. | `use_encrypt = true` |
| `strict` | TDS 8.0. | refused |

The secret's `use_encrypt` (BOOLEAN) stays and a secret parameter `encrypt` (VARCHAR) is added beside it;
giving both with contradicting values is an error. The URI's `encrypt` takes the same three spellings.
`MSSQLConnectionInfo::use_encrypt` and the `bool use_encrypt` parameters down to
`TdsProtocol::BuildPrelogin` become the enum, so a new caller cannot pass a boolean by habit.

The default stays `mandatory` **(proposed)**. A strict connection to a server older than 2022 fails, and
E1 shows that strict alone buys no post-quantum key exchange on today's servers.

### D2. The strict connection

1. TCP connect as today.
2. TLS on the socket at once, with ALPN `tds/8.0` (`SSL_set_alpn_protos`) and SNI [spec]. `TlsImpl`
   already does direct socket I/O when no BIO callbacks are set (`test_tls_verification.cpp` drives it so),
   so this is `WrapSocket` + `Handshake` with no `SetBioCallbacks`. SQL Server 2025 selects `tds/8.0`
   when offered, completes the handshake when no ALPN is offered and refuses another protocol
   [measured]. The extension always offers it and refuses a server that does not select it, by name.
   A server before 2022 answers nothing [measured]; § What each server version can have.
3. PRELOGIN and its response inside TLS. The ENCRYPTION option is sent as the drivers send it and the
   server's answer is not acted on [spec] [measure: E2].
4. LOGIN7 with TDS version `0x08000000` [spec]; the LOGINACK's version checked against it.
5. Everything after is TDS 7.4's token stream [spec]. No codec, parser or request path changes.

One function decides the order, so `DoPrelogin` and `DoPreloginWithFedAuth` do not each grow a strict arm:
`TdsConnection::EstablishTransport(EncryptMode)` returns with the socket ready for LOGIN7 in either order.

### D2a. One path, two orders

TDS 8.0 differs from 7.4 in three places: when TLS starts, how its handshake bytes are framed, and one
integer in LOGIN7. Everything after LOGIN7 is the same bytes through the same `SendTls` / `ReceiveTls`.
The design keeps each difference in one place and removes the copies that exist today, so strict is added
to one path and not to three.

| Difference | Where it lives | What is shared |
|---|---|---|
| The mode | `TlsOptions::encrypt` (`EncryptMode`), beside `verify_certificate` and `expected_host`, set once through `TdsConnection::SetTlsOptions`. The `bool use_encrypt` parameters (62 mentions in 18 files, on all three `Authenticate*` signatures and every pool factory) go: one value, one setter, as spec 074 did for the certificate options. | every caller |
| The order | `TdsConnection::EstablishSession(const PreloginRequest &)`: strict is `StartTls(Direct)` then `ExchangePrelogin`; otherwise `ExchangePrelogin` then, if the answer says so, `StartTls(PreloginWrapped)`. Called from the one place all three authentications already share, the attempt inside `RunWithRoutingHops`, so a routing hop gets the same order. | routing, SNI, the deadline |
| PRELOGIN | `DoPrelogin` and `DoPreloginWithFedAuth` (`tds_connection.cpp:253`, `:522`) are copies but for `FEDAUTHREQUIRED`, the SNI override and their wording; so are `BuildPrelogin` and `BuildPreloginWithFedAuth`. They become `ExchangePrelogin(PreloginRequest {fedauth_required, sni_hostname})` and `BuildPrelogin(PreloginOptions)`. | send, receive, parse, log |
| The answer to ENCRYPTION | a pure function, `DecideEncryption(EncryptMode, EncryptionOption) -> {StartTls, Plain, Refuse(reason)}`, DuckDB-free and socket-free, tested as a table. The four `if`s of today's two copies are its rows; strict's row is "ignore the answer". | |
| The framing | `TdsSocket::EnableTls` takes `TlsFraming { PreloginWrapped, Direct }`. Its body (context, `WrapSocket`, handshake, error wording, the success log) is shared; only the block that installs `TlsHandshakeTransport` and flushes it is under `PreloginWrapped` (`tds_socket.cpp:733-768`). | everything else in `EnableTls` |
| ALPN and groups | plain data on `TlsOptions` (`alpn`, `groups`), applied in `TlsImpl::Initialize` when not empty and, for ALPN, checked after the handshake. The TLS layer learns no TDS version and no policy name: `pq` is a constant group string chosen where the connection string is parsed. | `TlsImpl` |
| LOGIN7's version | `TdsVersionFor(EncryptMode)`, written by one `AppendLogin7Header` that the four builders call in place of their own copy of the fixed header (`tds_protocol.cpp:318, 573, 1855, 2059`). | the 94-byte header |

Tests follow the same rule:

- `ServeTls` in `test_tds_socket.cpp` takes the framing as a parameter and the `Shape` table gains rows;
  there is no second in-process server.
- No `.test` file is copied for strict. The suite takes its DSN from the environment already, so the strict
  lane is the same files under another DSN (acceptance 6).
- `DecideEncryption` and the PRELOGIN builder are tested without a socket.

The refactoring (PRELOGIN merged, `use_encrypt` into `TlsOptions`, the LOGIN7 header shared) changes no
behaviour and goes first, as its own PR, so the strict PR is small enough to review against MS-TDS.

### D3. The certificate under strict

The drivers ignore `TrustServerCertificate` under `Encrypt=Strict` and always validate [doc]. The
extension follows: `strict` with `TrustServerCertificate=true` is refused at ATTACH, naming both keys
**(proposed; the alternative is to ignore it silently as ODBC does)**. `HostNameInCertificate` applies as
in spec 074.

The server side has a rule of its own [measured]: it accepts a strict connection only with a certificate
configured (`network.tlscert` / `network.tlskey` on Linux), never with the one it generates at startup.

Two things follow:
- The docker server's self-generated certificate cannot be used for strict tests. The strict lane generates
  a CA and a server certificate, mounts them (`network.tlscert` / `network.tlskey` in `mssql.conf`) and
  gives the client the CA through `SSL_CERT_FILE`, which `LoadPlatformTrustStore` already honours.
- `ServerCertificate` (pinning one certificate file, SqlClient 5.1) is the drivers' answer for a server
  with no CA. It is a small addition to `TlsOptions` and belongs here **(proposed: PR 2)**.

### D4. Routing, named instances, FEDAUTH

- **Routing** (spec 068): the routed connection is strict too, verified against the routed host unless
  `HostNameInCertificate` is set. Azure SQL Database's redirect is the case [measure: E4].
- **Named instance:** the Browser lookup is UDP and unchanged. The port it returns is dialled strict.
- **FEDAUTH:** `FEDAUTHREQUIRED` travels in the PRELOGIN as today, now inside TLS.
- **Kerberos / SSPI:** unchanged; the SSPI tokens ride in LOGIN7 and the 0xED continuation.

### D5. What was negotiated is reported

PR 0 (this spec's first step, done with the measurement): `TdsSocket::GetTlsKeyExchangeGroup()` and the
group in the `MSSQL_DEBUG=1` handshake line, `SSL_get0_group_name`.

For a user, `mssql_pool_stats` gains three columns, of the pool's most recent login **(proposed)**:
`tls_version`, `tls_cipher`, `tls_key_exchange`; NULL under `Encrypt=false`. A pool's connections share one
configuration and one server, so one answer describes them. A function over live connections is not
needed for the question "is this catalog's traffic post-quantum".

### D6. A policy for the key exchange

Connection-string key `TlsKeyExchange` (secret `tls_key_exchange`, URI `tlskeyexchange`) **(proposed)**:

- `any` (default): what the server and OpenSSL's defaults agree on.
- `pq`: the handshake is refused unless the negotiated group is one of the hybrid or pure ML-KEM groups
  (`X25519MLKEM768`, `SecP256r1MLKEM768`, `SecP384r1MLKEM1024`, `MLKEM768`, `MLKEM1024`). Implemented by
  offering only those groups (`SSL_set1_groups_list`), so a server without them fails the handshake before
  any credential is sent, and the error names the option and the server's lack. Not by checking after the
  handshake: by then the LOGIN7 is the next packet, and a policy that fails after the fact invites a bug
  that sends it.
- a group list in OpenSSL's syntax (`x25519:secp384r1`): R4's escape hatch. A hybrid key share makes the
  ClientHello about 1,200 bytes larger, past one TCP segment, and some inspection devices drop it. Under
  TDS 7.4 the hello is inside TDS packets and such a device sees no TLS at all; under strict it does.

`pq` requires TLS 1.3, so on SQL Server it requires `Encrypt=Strict` wherever E1's finding holds; the two
together given against a server that cannot do it fail with one message that says which half is missing.

`TlsMinVersion` (`go-mssqldb`'s `tlsmin`) is not added: the minimum is 1.2, and `pq` is the only reason to
ask for more.

### D7. Documentation

`website/docs/connection/index.md` gets a section: what `Encrypt=Strict` is, what the server needs (2022+,
a certificate the client trusts), and for a post-quantum key exchange what the server's TLS library needs
-- on Windows, Schannel's ML-KEM groups (Windows Server 2025 / Windows 11 24H2 with the 2026 updates,
`Enable-TlsEccCurve -Name "X25519_MLKEM768" -Position 0`) [doc]; on Linux, the OpenSSL the host provides: 3.5 or later [measured], which no SQL Server
image ships today (2025's is 3.0.13). It says plainly that the client-side Schannel setting does nothing for this extension, which
brings its own OpenSSL on every platform.

### D8. The Azure AD token requests

`src/azure/azure_http.cpp` uses cpp-httplib with the same static OpenSSL, so its handshakes offer
`X25519MLKEM768` by default too. E5 measures what `login.microsoftonline.com` agrees on. `TlsKeyExchange
pq` is not applied to it **(proposed)**: the token endpoint is not the user's server, and refusing it makes
the option unusable until Microsoft's front end moves. The token is short-lived; the session is what a
recording is worth.

## Experiments

| Id | Question | State |
|---|---|---|
| E1 | What do SQL Server 2022 and 2025 negotiate with the extension today, under TDS 7.4? | [measured] |
| E2 | Strict against 2022 / 2025: the PRELOGIN ENCRYPTION byte the server expects, the LOGINACK's version, and what certificate 2022 on Linux accepts for strict (a configured self-signed one was refused, 17821). [measured]: ALPN is optional, `tds/8.0` selected when offered, another protocol refused; 2017 and 2019 answer a ClientHello with nothing | rest [measure], before PR 1 |
| E3 | Does a SQL Server agree on `X25519MLKEM768` when its TLS library has it? | Linux with OpenSSL 3.5 [measured]: yes. Windows Server 2025 with the Schannel groups enabled [measure] |
| E4 | Azure SQL Database and Fabric: TLS version and group under TDS 7.4 and under strict; strict across the redirect | [measure], needs the Azure lane's credentials |
| E5 | `login.microsoftonline.com`: the group agreed with OpenSSL 3.6's defaults | [measure] |
| E6 | The cost of a strict login against a TDS 7.4 one (one round trip fewer is expected: no cleartext PRELOGIN exchange before TLS) and of the hybrid group (larger hello, ML-KEM encapsulation) | [measure], before PR 1's default is argued |

## Plan

| PR | Content |
|---|---|
| 0 | The key exchange group in the debug log and on `TdsSocket`; `TestEnableTls` asserts `X25519MLKEM768` against an in-process OpenSSL server under TLS 1.3 and a classical group under 1.2. E1. |
| 0b | D2a's refactoring with no change of behaviour: one PRELOGIN exchange and builder, `DecideEncryption`, `EncryptMode` on `TlsOptions` in place of `use_encrypt`, one LOGIN7 header. |
| 1 | D1, D2, D3 (without `ServerCertificate`), D4. The strict lane: a CA-signed server in docker, `test/sql/tds_connection/strict_*.test`, an in-process TDS 8.0 server in `test_tds_socket.cpp` (ALPN refused, ALPN missing, LOGINACK of another version). E2, E6. |
| 2 | D5's columns, D6, `ServerCertificate`, D7. E3 on Windows, E5. |
| 3 | E4 and whatever Azure's gateway needs. |

## Acceptance

1. `Encrypt=Strict` attaches to SQL Server 2022 and 2025 with a CA-signed certificate; the first byte on
   the wire is a TLS record (asserted by the in-process server).
2. A server with Force Strict Encryption on is reachable; today it is not.
3. `Encrypt=Strict;TrustServerCertificate=true` is an ATTACH error naming both keys. `Encrypt=Strict`
   against SQL Server 2017 and 2019 fails within `mssql_connection_timeout`, naming TDS 8.0 and 2022, and
   `Encrypt=true` against 2017 to 2025 behaves as before (the existing suite).
4. `TlsKeyExchange=pq` against a server without a post-quantum group fails before LOGIN7 is sent (asserted
   by the in-process server: no application data received).
5. `mssql_pool_stats` reports the version, cipher and group of an encrypted catalog.
6. The full `.test` suite passes under `Encrypt=Strict` on the strict lane.
7. `DATAMODEL.md`'s TDS layer shows both connection orders.

## Open questions for the owner

1. D1: keep `mandatory` as the default, or move to `strict` with a fallback? (The drivers keep `mandatory`.)
2. D3: refuse `Strict` + `TrustServerCertificate=true`, or ignore the latter as ODBC does?
3. D5: columns on `mssql_pool_stats`, or a function of its own?
4. D6: is `pq` wanted as a hard refusal, or is reporting (D5) enough until servers have the groups?
