# Spec 098: TDS 8.0 strict encryption, and a post-quantum key exchange where the server has one

Status: **built through PR 4, not closed** (2026-12-05). `Encrypt=Strict`, the strict CI lane, the
`mssql_pool_stats` TLS columns, `TlsKeyExchange` and `ServerCertificate` are built (#726 - #734, § Plan);
what is left is under § Plan, "Remaining"; FEDAUTH, Kerberos and 2022 on Windows were run on 2026-12-28
(`measured/E4-live-logins.md`). The choices marked (proposed) were built as proposed; the
owner's answers are still to be recorded (§ Open questions). Drafted 2026-12-03, revised the same day on roborev's design review (job 2806, posted on #726)
and its review of the commit (job 2805); § Review record lists what each finding changed. Written on the maintainer's request of the same day ("do we support the
correct pq algorithms", then "create a spec as plan 98"). Line references were taken at main `c2eb4fc0`.

Markers: **[spec]** a Microsoft open specification (MS-TDS); **[doc]** Microsoft Learn or OpenSSL
documentation, to be re-read before the PR that depends on it; **[measure]** to be measured before the PR
that depends on it (§ Experiments); **[measured]** measured, recorded in `measured/<id>.md`; **(proposed)**
a choice this spec proposed. Each was BUILT as proposed (the PR is named beside it); the owner's decision
on it is not recorded yet (§ Open questions), and reversing one after a release is a breaking change.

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
   client offers it. No setting on either side changed that on the Linux containers measured; Windows
   and Azure are E3 / E4.
2. **TLS 1.3 is reached only TLS-first, and the hybrid group follows from the server's TLS library alone.**
   TLS-first does not guarantee 1.3: 2025 takes a strict connection on TLS 1.2 when the client allows no
   more (E2; § D2), which is why `TlsKeyExchange=pq` sets a minimum of its own (§ D6). With OpenSSL
   3.5 under it, SQL Server 2025 chose `X25519MLKEM768` with no SQL Server setting.
3. **A strict connection needs a certificate configured on the server.** With the self-generated one the
   server closes the connection (errorlog 17821). On 2022 on Linux a configured self-signed certificate was
   refused the same way, and so was a CA-signed one in four more variants (E2): 2022 on Linux took no
   strict connection at all.

E2 (`measured/E2-strict.md`) then made a whole strict login by hand against 2025: PRELOGIN is answered
`ENCRYPT_NOT_SUP` whatever the client sends, the LOGINACK says `0x08000000`, and a server with Force Strict
Encryption on closes every TDS 7.4 client at its PRELOGIN.

So TDS 8.0 is the whole distance between the extension and a post-quantum key exchange: R1 is the work,
and the rest of the spec is policy and reporting around it.

## What each server version can have

The extension supports SQL Server 2017 to 2025 and that does not change: `Encrypt=true` stays the default
and stays TDS 7.4. What a version can reach beyond it:

| Version | `Encrypt=true` (TDS 7.4) | `Encrypt=Strict` (TDS 8.0) | Post-quantum key exchange |
|---|---|---|---|
| 2017 | TLS 1.2 [measured] | never: the server has no TDS 8.0 and answers a ClientHello with silence [measured] | never |
| 2019 | TLS 1.2 [measured] | never, the same [measured] | never |
| 2022 | TLS 1.2 [measured] | yes [doc]; on Linux **not reached**: refused with 17821 in five certificate and configuration variants [measured: E2]. On Windows yes, a whole login on TLS 1.3 [measured: E4] | where TLS 1.3 and a library with ML-KEM meet: Windows Server 2025 [measure: E3]. On Linux unknown: no strict handshake completed there in E2, so its TLS version under strict is not measured. (`mssql-conf` on 2022 rejects `network.tlsprotocols 1.3` [measured], but 2025 reached TLS 1.3 TLS-first with that setting unset, so the setting is not shown to decide it.) |
| 2025 | TLS 1.2 [measured] | yes: a whole login measured (E2) and run by the suite (the strict lane). TLS 1.3 when the client offers it, TLS 1.2 when it allows no more [measured] | yes, as soon as the server's TLS library has ML-KEM [measured with OpenSSL 3.5] |
| Azure SQL Database | TLS 1.2 [measured: E4] | yes, TLS 1.3, across the redirect too [measured: E4] | no: the gateway closed a handshake that offered only ML-KEM groups [measured: E4] |
| Fabric (a warehouse) | TLS 1.2 [measured: E4] | yes, TLS 1.3, across the redirect too; it selects no ALPN protocol [measured: E4] | no: a handshake that offered only ML-KEM groups was refused [measured: E4] |
| Managed Instance | [measure] | [doc] yes; [measure] | [measure] |

For 2017 and 2019 no client can do more. Traffic to them is protected against a later decryption only
from outside TDS: a tunnel whose own key exchange is post-quantum (OpenSSH 9.9+, a VPN, a TLS 1.3 proxy),
or an upgrade. § D7 says so to the user.

Two rules follow for the client:

- **No fallback from strict.** `Encrypt=Strict` against 2017 / 2019 fails; it does not try TDS 7.4. A
  fallback is a downgrade anyone on the path can force by dropping the first packets.
- **The failure names the cause.** A strict handshake fails in two measured ways before any TLS byte comes
  back, and each gets its own wording:
  - *The deadline passes with zero bytes read* (2017, 2019 with `openssl s_client`'s hello: the server
    takes it for a TDS header and waits): "the server did not answer a TLS handshake; `Encrypt=Strict` needs SQL Server 2022 or later
    (TDS 8.0)". It costs the whole `mssql_connection_timeout` (as every login read since issue #302), once
    per attempt; nothing shorter tells a slow server from an old one.
  - *The peer closes with zero bytes read*: 2022, 2025 on the certificate they generate at startup
    (errorlog 17821), **and 2019 with the extension's own hello** (found in PR 1: it closed at once, where
    it waited on `s_client`'s; which of the two an old server does depends on the hello's bytes, read as a
    TDS header). So this message names both causes: a server before 2022, or no certificate configured
    for strict (`network.tlscert` / `network.tlskey` on Linux, the computer's store on Windows).
  - *The certificate does not verify*: OpenSSL's reason, with `SSL_CERT_FILE` and `HostNameInCertificate`
    as the ways out, never `TrustServerCertificate` (refused under strict).
  - Any other handshake failure keeps OpenSSL's reason, as today.

  And one for today's client, in PR 1 as well: a TDS 7.4 connection to a server with Force Strict
  Encryption on ends as "Failed to receive PRELOGIN response: Connection closed by server" [measured: E2].
  A close in answer to the first PRELOGIN gains the hint "the server may accept only `Encrypt=Strict`".

  Two of these are rows of the in-process server's table in PR 1 (`ServeStrict`): the server that stays
  silent until the deadline (2017 / 2019's shape) and the one that closes before any byte (2022+ with no
  certificate for strict). The others are wordings, tested as text.

## Scope

In scope:
- **R1:** `Encrypt=Strict`: TDS 8.0, TLS before any TDS byte, for every authentication the extension has
  (SQL, FEDAUTH, Kerberos / SSPI) and across a routing hop. **Each authentication has been run against a
  server that accepted the login:** SQL authentication (the strict lane), and since 2026-12-28
  (`measured/E4-live-logins.md`) FEDAUTH on Azure SQL Database, Kerberos from Linux and SSPI from Windows on
  SQL Server 2022. The login accepted across a hop is FEDAUTH's; Kerberos across one is run up to the
  server's answer. See § Plan's "Remaining", R1-a to R1-c.
- **R2:** what a connection negotiated is visible without `MSSQL_DEBUG`: version, cipher suite and key
  exchange group.
- **R3:** a policy option that refuses a connection whose key exchange is not post-quantum.
- **R4:** an escape hatch for the group list, for a network device that drops a large ClientHello.
- **R5:** what the extension's other TLS client, the Azure AD token requests, negotiates is measured and
  documented (E5, § D8). R3's policy covers the SQL session only and does not apply to them.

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

`Encrypt` becomes an enum, `tds::EncryptMode { Off, Mandatory, Strict }`:

| Value | Meaning | Today |
|---|---|---|
| `false` / `no` | No TLS at all: the client sends `ENCRYPT_NOT_SUP` (`tds_protocol.cpp:135`), the login is cleartext, and a server that requires encryption is refused (`tds_connection.cpp:302`). Unchanged. | `use_encrypt = false` |
| `true` / `yes` / `mandatory` | TDS 7.4, TLS inside PRELOGIN packets. The default. | `use_encrypt = true` |
| `strict` | TDS 8.0. | refused |

**Any other word is refused** (PR 5; open question 7, answered in the review of #734): an empty value, `on`, `off`
and every misspelling, in the connection string, the URI (`encrypt`, `ssl`, `use_ssl`) and the secret's
`encrypt`, when the options are parsed. Accepted: `true` / `yes` / `1` / `mandatory`, `false` / `no` / `0`,
`strict` (`optional` keeps its own refusal). Through PR 4 an unknown word was `mandatory`, the rule from
before this spec, when the only alternative to encrypted was not encrypted and an unknown word fell on the
safe side. With a third, stronger value that had a cost: `Encrypt=Strct` attached over TDS 7.4 / TLS 1.2
with no error (review 2846-2). `on` / `off` are not aliases: `off` read as Off would stop encrypting
strings that encrypt today. The message names the accepted words and does not quote the value.

The drivers' third spelling, `optional`, is **not** accepted. Their `Optional` sends `ENCRYPT_OFF`: the
login is still encrypted, and the session too when the server requires it. The extension's `false` is not
that, and a spelling that promised it would mislead. Adopting the drivers' semantics is a change of
behaviour and a decision of its own, not part of this spec; § D7 says the difference to the user.

`DecideEncryption(EncryptMode, EncryptionOption)`, in full. The first two blocks are today's code, row for
row (PR 0b changes no behaviour but one wording: the Azure AD path's refusals take the SQL path's texts,
and "Server requires encryption but TLS not requested" is translated by the `encrypt_req` arm; review of #727):

| Mode | Client sends | Server answers | Decision |
|---|---|---|---|
| Off | `ENCRYPT_NOT_SUP` | `ENCRYPT_OFF`, `ENCRYPT_NOT_SUP`, `ENCRYPT_ON` | Plain |
| Off | | `ENCRYPT_REQ` | Refuse: "Server requires encryption (ENCRYPT_REQ) but use_encrypt=false" |
| Mandatory | `ENCRYPT_ON` | `ENCRYPT_ON`, `ENCRYPT_REQ` | StartTls |
| Mandatory | | `ENCRYPT_OFF` | Refuse: "TLS requested but server declined encryption (ENCRYPT_OFF)" |
| Mandatory | | `ENCRYPT_NOT_SUP` | Refuse: "TLS requested but server does not support encryption (ENCRYPT_NOT_SUP)" |
| Strict | `ENCRYPT_ON` | any | Proceed: TLS is already on; the answer is logged and not acted on. 2025 answers `ENCRYPT_NOT_SUP` whatever is sent [measured: E2], which Mandatory's rows would refuse: strict must not pass through them |

The secret's `use_encrypt` (BOOLEAN) stays and a secret parameter `encrypt` (VARCHAR) is added beside it;
giving both with contradicting values is an error. The URI's `encrypt` takes the same spellings.
`MSSQLConnectionInfo::use_encrypt` becomes the enum, and the `bool use_encrypt` parameters below it are
removed, not retyped: the mode travels as § D2a says, by one setter.

The default stays `mandatory` **(proposed; built so in PR 1)**. A strict connection to a server older than 2022 fails, and
E1 shows that strict alone buys no post-quantum key exchange on today's servers.

### D2. The strict connection

1. TCP connect as today.
2. TLS on the socket at once, with ALPN `tds/8.0` (`SSL_set_alpn_protos`) and SNI [spec]. `TlsImpl`
   already does direct socket I/O when no BIO callbacks are set (`test_tls_verification.cpp` drives it so),
   so this is `WrapSocket` + `Handshake` with no `SetBioCallbacks`. SQL Server 2025 selects `tds/8.0`
   when offered, completes the handshake when no ALPN is offered and refuses another protocol
   [measured]. The extension always offers it. A server that selects another protocol is refused, by
   name, unconditionally. A server that completes the handshake and selects none: [measure: E4] and
   [spec: the MS-TDS section to be cited in PR 1]. When this was written ALPN was measured on 2025 only
   (E1, E2: selected when offered); 2022 on Linux completed no strict handshake and Azure's gateways were
   E4, so the rule is not fixed here. If MS-TDS requires the server to
   select it, a missing selection is refused; if not, it is accepted and logged. PR 1 ships whichever the
   text gives, and E4 is run before PR 1 merges if the Azure lane's credentials allow.
   **As built (PR 1):** a missing selection is accepted and logged, another protocol is refused
   (`TlsImpl::Handshake`, `ALPN_MISMATCH`). The MS-TDS text was NOT consulted and E4 was not run: the rule
   rests on the 2025 measurement alone, the basis review 2806-11 called insufficient. It stays open with
   E4 (§ Plan, Remaining); accepting is the side that does not lock out a server, and it weakens nothing
   the certificate check does not already settle (ALPN names the protocol, not the server).
   **E4 since run (2026-12-28):** Azure SQL Database and 2022 on Windows select `tds/8.0`.
   **A Fabric warehouse (2026-12-29) selects none** and completes the login under TDS 8.0, so accepting a
   missing selection is needed: the rule stays as built.
   Strict is not TLS 1.3: 2025 takes a strict connection on TLS 1.2 when the client allows no more
   [measured: E2]. The extension's minimum stays 1.2 under strict; only `TlsKeyExchange=pq` raises it (§ D6).
   A server before 2022 answers nothing [measured]; § What each server version can have.
3. PRELOGIN and its response inside TLS. The server's ENCRYPTION answer is `ENCRYPT_NOT_SUP` whatever the
   client sends [measured: E2] and is not acted on.
4. LOGIN7 with TDS version `0x08000000`; the LOGINACK answers `0x08000000` [measured: E2], and that is
   checked. The check proves less than it looks: the server echoes the LOGIN7's version and accepts a 7.4
   login inside a TLS-first connection, so the LOGINACK shows what the client sent, not that the transport
   is strict. What makes a connection strict is the order, which the client controls.
5. Everything after is TDS 7.4's token stream [spec]. No codec, parser or request path changes.

One function decides the order, so `DoPrelogin` and `DoPreloginWithFedAuth` do not each grow a strict arm:
`TdsConnection::EstablishSession(const PreloginRequest &)` (§ D2a) returns with the socket ready for LOGIN7
in either order.

### D2a. One path, two orders

TDS 8.0 differs from 7.4 in three places: when TLS starts, how its handshake bytes are framed, and one
integer in LOGIN7. Everything after LOGIN7 is the same bytes through the same `SendTls` / `ReceiveTls`.
The design keeps each difference in one place and removes the copies that exist today, so strict is added
to one path and not to three.

| Difference | Where it lives | What is shared |
|---|---|---|
| The mode | `tds::ConnectionSecurity { EncryptMode encrypt; TlsOptions tls; }` on the connection, set once by `TdsConnection::SetSecurity` (today's `SetTlsOptions`, widened). The mode is the connection's, not the TLS layer's: `TlsOptions` is what `TlsImpl::Initialize` acts on, and `Off` means "do not use me". The `bool use_encrypt` parameters (62 mentions in 18 files, on all three `Authenticate*` signatures and every pool factory) go: one value, one setter, as spec 074 did for the certificate options. | every caller |
| The order | `TdsConnection::EstablishSession(const PreloginRequest &)`, the mode read from the connection's `ConnectionSecurity`: strict is `StartTls(Direct)` then `ExchangePrelogin`; otherwise `ExchangePrelogin` then, if `DecideEncryption` says so, `StartTls(PreloginWrapped)`. There are three attempt lambdas, one per authentication (`tds_connection.cpp:232`, `:501`, `:827`), each handed to `RunWithRoutingHops`; each calls `EstablishSession` where it calls its PRELOGIN function today. It is not moved into `RunWithRoutingHops`: the integrated lambda builds its authenticator first and reports that failure before anything is sent (`:831-852`), and that order stays. A routing hop runs the lambda again, so it gets the same order. | routing, SNI, the deadline |
| PRELOGIN | `DoPrelogin` and `DoPreloginWithFedAuth` (`tds_connection.cpp:253`, `:522`) are copies but for `FEDAUTHREQUIRED`, the SNI override and their wording. They become `ExchangePrelogin(PreloginRequest {fedauth_required, sni_hostname})`. The two builders are **not** copies (found in PR 0b): the SQL / integrated login sends VERSION and ENCRYPTION alone, the Azure AD login go-mssqldb's layout (INSTOPT, THREADID, MARS, TRACEID, another VERSION). `BuildPrelogin(EncryptionOption, PreloginRequest)` is the one entry and keeps both layouts byte for byte (`test_encryption_decision.cpp` holds the bytes captured before the merge); making them one layout would change what a path sends and is not done. The refusals' wording is now one set, the SQL path's: the Azure AD path's three messages ("TLS required for Azure AD but …") are gone. | send, receive, parse, log |
| The answer to ENCRYPTION | a pure function, `DecideEncryption(EncryptMode, EncryptionOption) -> {StartTls, Plain, Refuse(reason)}`, DuckDB-free and socket-free, tested as a table. The four `if`s of today's two copies are its rows; strict's row is "ignore the answer". | |
| The framing | `TdsSocket::EnableTls` takes `TlsFraming { PreloginWrapped, Direct }`. Its body (context, `WrapSocket`, handshake, error wording, the success log) is shared; only the block that installs `TlsHandshakeTransport` and flushes it is under `PreloginWrapped` (`tds_socket.cpp:733-768`). | everything else in `EnableTls` |
| ALPN, groups, minimum version | plain data on `TlsOptions` (`alpn`, `groups`, `require_tls13`, `required_groups`), applied in `TlsImpl::Initialize` and checked in `TlsImpl::Handshake` before it reports success (§ D6). The TLS layer learns no TDS version and no policy name: `pq` is three values chosen where the connection string is parsed. | `TlsImpl` |
| LOGIN7's version | `TdsVersionFor(EncryptMode)`, passed to the four builders (`tds_protocol.cpp:318, 573, 1855, 2059`) in PR 1. Their fixed headers are not copies either (found in PR 0b: OptionFlags2 / 3 and TypeFlags differ by authentication), so the 94 bytes are not merged; only the first 24 (Length, TDSVersion, PacketSize, ClientProgVer, ClientPID, ConnectionID) are the same, and one `AppendLogin7Prefix` writes those. | the first 24 bytes |

Tests follow the same rule:

- `ServeTls` in `test_tds_socket.cpp` takes the framing as a parameter and the `Shape` table gains rows;
  there is no second in-process server.
- No `.test` file is copied for strict; the strict lane (below) runs the existing files.
- `DecideEncryption` and the PRELOGIN builder are tested without a socket.

The refactoring (PRELOGIN merged, `use_encrypt` into `ConnectionSecurity`, the LOGIN7 header shared)
changes no behaviour (but the Azure AD path's refusal wording, above) and goes first, as its own PR, so the strict PR is small enough to review against
MS-TDS.

#### The strict lane

"The same files under another DSN" is not enough as the tests stand: by grep at `c2eb4fc0`, 23 files
under `test/sql` spell `TrustServerCertificate` / `trust_server_certificate` themselves (an ATTACH error
under strict, § D3), 14 spell `Encrypt=` / `use_encrypt`, and 16 build a connection from
`MSSQL_TEST_HOST` / `MSSQL_TEST_URI` pieces. So the lane is defined:

- **Server:** SQL Server 2025, the digest `ci.yml` already pins for its 2025 job, with a CA-signed
  certificate (§ D3) and **Force Strict Encryption on** (`network.forcestrict = 1`; 2025's `mssql-conf` has
  the key, 2022's does not). With it on the server closes a TDS 7.4 connection at its PRELOGIN, with and
  without `Encrypt` [measured: E2], so a file that passes has connected strict: that is the lane's proof,
  per file, with no check added to any test.
- **Variables:** `MSSQL_TEST_DSN`, `MSSQL_TESTDB_DSN` and `MSSQL_TEST_URI` carry `Encrypt=Strict` and no
  `TrustServerCertificate` (the Makefile and `scripts/ci/integration_test.sh` both set them: both change);
  `SSL_CERT_FILE` names the lane's CA; a new `MSSQL_TEST_ENCRYPT` carries the mode to files that build a
  secret or a string from pieces.
- **Exclusions:** `test/strict_lane_exclusions.txt`, one path and one reason a line: the files that pin
  `Encrypt` or `TrustServerCertificate` by design (the TLS option tests), and any file not yet moved to the
  variables. On the forced-strict server an unlisted file that still connects TDS 7.4 fails, so the list
  cannot be silently incomplete.
- **Counting:** through `scripts/ci/run_sql_suite.sh`, every file counted and a run of zero files a
  failure (issue #212).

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
  with no CA. Built in PR 4 (§ PR 4 as built).

### D4. Routing, named instances, FEDAUTH

- **Routing** (spec 068): the routed connection is strict too, verified against the routed host unless
  `HostNameInCertificate` is set. Azure SQL Database's redirect is the case [measured: E4].
- **Named instance:** the Browser lookup is UDP and unchanged. The port it returns is dialled strict.
- **FEDAUTH:** `FEDAUTHREQUIRED` travels in the PRELOGIN as today, now inside TLS.
- **Kerberos / SSPI:** unchanged; the SSPI tokens ride in LOGIN7 and the 0xED continuation.

### D5. What was negotiated is reported

PR 0 (this spec's first step, done with the measurement): `TdsSocket::GetTlsKeyExchangeGroup()` and the
group in the `MSSQL_DEBUG=1` handshake line. `SSL_get0_group_name` is OpenSSL 3.2's; the Kerberos test image
(`ubuntu:24.04`, OpenSSL 3.0.13) and the Linux unit-test lane compile `tds_tls_impl.cpp` against the
distribution's OpenSSL, so `NegotiatedGroupName` falls back to `SSL_group_to_name(SSL_get_negotiated_group())`
below 3.2 (roborev 2805; checked on 24.04: the header lacks the function, the fallback gives `x25519`).

For a user, `mssql_pool_stats` gains three columns, of the pool's most recent login (built in PR 2; the
latest login's and not the first's, since a server's TLS setup can change under a long-lived pool):
`tls_version`, `tls_cipher`, `tls_key_exchange`; NULL under `Encrypt=false`. A pool's connections share one
configuration, and usually one server. (As first written this said "so one answer describes them", which
the next clause contradicts: reviews of #726 and #730. What holds is the paragraph below.)

**What the columns are, exactly:** one sample, the last successful login this pool recorded. They do not
establish what every connection now in the pool negotiated: one opened before a change on the server keeps
what it agreed on then, and among logins that complete together (Prewarm's, or a Prewarm beside an Acquire)
the one recorded is not defined (CodeRabbit's review of the stack; left so, the sample is of one
configuration against one server). Where every connection must meet a bar, the bar is `TlsKeyExchange`
(§ D6), which is checked in each handshake.

### D6. A policy for the key exchange

Connection-string key `TlsKeyExchange` (secret `tls_key_exchange`, URI `tlskeyexchange`) **(proposed; built in PR 3)**:

- `any` (default): what the server and OpenSSL's defaults agree on.
- `pq`: the connection is refused unless its key exchange used one of the hybrid or pure ML-KEM groups
  (`X25519MLKEM768`, `SecP256r1MLKEM768`, `SecP384r1MLKEM1024`, `MLKEM768`, `MLKEM1024`). Three things, all
  of them, each plain data on `TlsOptions`:
  1. `require_tls13` (a minimum of TLS 1.3, `SSL_CTX_set_min_proto_version`). Offering only those groups is **not** enough:
     a group list does not bind a TLS 1.2 key exchange that uses no named group. Measured (review finding
     1): `openssl s_client -groups X25519MLKEM768:SecP256r1MLKEM768:SecP384r1MLKEM1024` against a TLS 1.2
     server completed the handshake on `DHE-RSA-AES256-GCM-SHA384`, a key exchange weaker than today's.
  2. `groups` = that list (`SSL_set1_groups_list`), so a TLS 1.3 server without them fails the handshake.
  3. `required_groups` = the same list, asserted in `TlsImpl::Handshake` before it reports success: the
     negotiated group must be in it, and no group at all fails. The check is inside the TLS step, so
     `EnableTls` cannot return true past it and no caller can send LOGIN7 after a handshake that did not
     meet the policy. The error names the option, what was negotiated and the server's lack.
- a group list in OpenSSL's syntax (`x25519:secp384r1`): R4's escape hatch. **As built since the review of
  #732: `groups` AND `required_groups`** -- the negotiated group must be one of the list. As first built it
  asserted nothing, and a list the server shared nothing of then connected under TLS 1.2 on DHE or RSA key
  transport, weaker than the default (`Encrypt=true;TlsKeyExchange=X25519MLKEM768`). It still raises no
  minimum version: that is `pq`'s. A hybrid key share makes the
  ClientHello about 1,200 bytes larger, past one TCP segment, and some inspection devices drop it. Under
  TDS 7.4 the hello is inside TDS packets and such a device sees no TLS at all; under strict it does.

Refused when the connection string is parsed, nothing sent:
- `pq` with `Encrypt=false`: there is no key exchange to be post-quantum.
- `pq` without `Encrypt=Strict` **(proposed; built in PR 3)**: every measured server answers TDS 7.4 with TLS 1.2 and
  drops a client that insists on 1.3 (E1), so it could only fail at the handshake, later and less clearly.
  The message says `pq` needs `Encrypt=Strict`. If E4 finds a server that gives TDS 7.4 TLS 1.3, this
  becomes a handshake failure there. (Azure SQL Database gives TLS 1.2: E4, 2026-12-28.)

`TlsMinVersion` (`go-mssqldb`'s `tlsmin`) is not added as a key: the minimum is 1.2, and `pq` is the only
reason to ask for more.

### D7. Documentation

`website/docs/connection/index.md` gets a section: what `Encrypt=Strict` is, what the server needs (2022+,
a certificate the client trusts), and for a post-quantum key exchange what the server's TLS library needs
-- on Windows, Schannel's ML-KEM groups [doc: § References, 1 -- Windows Server 2025 from KB5099536 (14 July
2026, build 26100.33158), Windows 11 24H2 / 25H2 from KB5089573 and 26H1 from KB5095091; the groups
`X25519_MLKEM768`, `SecP256r1_MLKEM768`, `SecP384r1_MLKEM1024`; configured like other TLS curves by Group
Policy, MDM or the TLS PowerShell cmdlets, default state not given. The post names no cmdlet:
`Enable-TlsEccCurve -Name "X25519_MLKEM768" -Position 0` is from the maintainer's first message, not from
it]; on Linux, the OpenSSL the host provides: 3.5 or later [measured], which no SQL Server
image ships today (2025's is 3.0.13). It says plainly that the client-side Schannel setting does nothing for this extension, which
brings its own OpenSSL on every platform; that `TlsKeyExchange=pq` covers the SQL session only and not the
Azure AD token requests (§ D8); and that `Encrypt=false` is not the drivers' `Optional` (§ D1).

The part about `Encrypt=Strict` ships with PR 1, the part about `TlsKeyExchange` with its PR. The
connection-string keys get their rows in `CLAUDE.md`'s ATTACH / secret table, and the `mssql_pool_stats`
columns theirs in `CLAUDE_FUNCTIONS.md`, each in the PR that adds it.

### D8. The Azure AD token requests

`src/azure/azure_http.cpp` uses cpp-httplib with the same static OpenSSL, so its handshakes offer
`X25519MLKEM768` by default too. E5 measures what `login.microsoftonline.com` agrees on. `TlsKeyExchange
pq` is not applied to it **(proposed; built so)**: the token endpoint is not the user's server, and refusing it makes
the option unusable until Microsoft's front end moves.

What that leaves exposed depends on the flow (review 2846-8; the first text here said "the token is
short-lived", which is true of the token and not of everything the request carries):
- **Service principal** (client credentials): the request carries the client secret, a long-lived
  credential. A recording of it, decrypted later, yields a secret that may still be valid. `pq` does not
  cover it. Rotation bounds it; a certificate credential would avoid it (not implemented).
- **Azure CLI, device code:** no long-lived secret of the extension's is sent; what a recording yields is
  an expired access token.

**E5 [measured, 2026-12-05]** (`measured/E5-token-endpoint.md`): `login.microsoftonline.com` agrees on
TLS 1.3 with `secp384r1`, and completes no handshake with a client offering only post-quantum groups (each
of the five `pq` allows, tried alone and together, 2026-12-06). So on that sample -- one front end, two
days, one network path -- the token request is classical, and `pq` applied to it would have refused the
login. Microsoft's edge is not uniform; this is a measurement, not a property.

## Experiments

| Id | Question | State |
|---|---|---|
| E1 | What do SQL Server 2022 and 2025 negotiate with the extension today, under TDS 7.4? | [measured] |
| E2 | Strict against 2022 / 2025: the PRELOGIN ENCRYPTION byte, the LOGINACK's version, ALPN, Force Strict Encryption, and what certificate 2022 on Linux accepts | [measured] on 2025, `measured/E2-strict.md`: PRELOGIN answers `ENCRYPT_NOT_SUP` always; LOGINACK echoes `0x08000000`; ALPN optional; strict also on TLS 1.2; `network.forcestrict` closes TDS 7.4 clients; ODBC 18 strict as control. 2022 on Linux: refused (17821) in five variants, unresolved. 2022 on Windows [measured] with a whole login: E4 |
| E3 | Does a SQL Server agree on `X25519MLKEM768` when its TLS library has it? | Linux with OpenSSL 3.5 [measured]: yes. Windows Server 2025 with the Schannel groups enabled [measure] |
| E4 | Azure SQL Database and Fabric: TLS version and group under TDS 7.4 and under strict; strict across the redirect | Azure SQL Database [measured], `measured/E4-live-logins.md`: TLS 1.2 under TDS 7.4, TLS 1.3 with `tds/8.0` under strict on the gateway and the redirected server, `secp384r1`, no ML-KEM group. A Fabric warehouse [measured], the same but that it selects no ALPN protocol. Managed Instance [measure] |
| E5 | `login.microsoftonline.com`: the group agreed with OpenSSL's defaults | [measured] `measured/E5-token-endpoint.md`, with the `openssl` tool 3.5.10, not through the extension's cpp-httplib: TLS 1.3, `secp384r1`; no handshake when only `X25519MLKEM768` is offered |
| E6 | The cost of a strict login against a TDS 7.4 one (one round trip fewer is expected: no cleartext PRELOGIN exchange before TLS) and of the hybrid group (larger hello, ML-KEM encapsulation) | [measure], before PR 1's default is argued |

## Plan

| PR | Content |
|---|---|
| 0 | The key exchange group in the debug log and on `TdsSocket`; `TestEnableTls` asserts `X25519MLKEM768` against an in-process OpenSSL server under TLS 1.3 and a classical group under 1.2. E1. |
| 0b | D2a's refactoring: one PRELOGIN exchange (`EstablishSession`, `ExchangePrelogin`) and one builder entry, `DecideEncryption` (`tds/tds_encryption.hpp`), `ConnectionSecurity` and `SetSecurity` in place of the `use_encrypt` parameters. Nothing changes on the wire (the PRELOGIN bytes are pinned); the one visible change is the Azure AD path's refusal wording. LOGIN7's version moves to PR 1. |
| 1 | **Done** (§ PR 1 as built). D1, D2, D3 (without `ServerCertificate`), D4; D7's section on `Encrypt=Strict`; `DATAMODEL.md`'s TDS layer with both connection orders. The in-process server's strict rows in `test_tds_socket.cpp`: ALPN of another protocol, ALPN missing, silence until the deadline, a close before any byte. Not built: the "LOGINACK of another version" row (tested as a function instead). Not done: E6, E4 (both under Remaining). |
| 1b | **Done** (§ PR 1b as built). The strict lane (§ D2a) and the conversion of the files that build their own connection. |
| 2 | **Done.** D5: the `mssql_pool_stats` columns `tls_version`, `tls_cipher`, `tls_key_exchange`, the pool's most recent successful login's (Acquire's creation and Prewarm alike), NULL under `Encrypt=false` and before a first login. `pool_stats_tls.test` runs on both lanes; `pool_stats_tls_off.test` (Encrypt=false) is the strict lane's fourth exclusion. Measured on 2022, TDS 7.4: `TLSv1.2`, `ECDHE-RSA-AES128-GCM-SHA256`, `x25519`. |
| 3 | **Done** (§ PR 3 as built). D6: `TlsKeyExchange`, alone, because it is the security-sensitive part. Its in-process rows: a TLS 1.3 server without the groups; a TLS 1.2 server offering only RSA key transport or DHE suites. D7's section on it. |
| 4 | **Done** (§ PR 4 as built). `ServerCertificate`. |
| 5 | **Done.** An unrecognised `Encrypt` word is refused (§ D1; open question 7). Breaking. |
| 6 | E4 and whatever Azure's gateway needs. **Azure SQL Database measured (2026-12-28); its gateway needed no change.** |

**Remaining** (as of PR 4; an item run since says when; "blocks" = the spec is not closed without it):

| Item | What | Blocks closing |
|---|---|---|
| R1-a | A strict login through a routing hop | **Run, 2026-12-07.** In-process (`test_login_routing_hops.cpp`, three scenarios): TLS first on both servers (first byte `0x16` on each), the routed certificate checked against the ROUTED host, a certificate for another name refused before any TDS byte, no fallback to TDS 7.x on the hop. Against servers: the Kerberos stack's gateway and SQL Server 2025, both strict (`test/kerberos/docker-compose.strict.yml`, step 9) |
| R1-b | One strict FEDAUTH login (Azure lane) | **Run, 2026-12-28** (`measured/E4-live-logins.md`): accepted by Azure SQL Database, TLS 1.3 first on both the gateway and the server it redirects to |
| R1-c | One strict Kerberos login on `test/kerberos` | **Run as far as that stack goes, 2026-12-07** (`docker-compose.strict.yml`: SQL Server 2025 with a CA-signed certificate; steps 7-9 of `run-tests.sh`; CI runs it on pushes to `main` and in the release workflow, not on pull requests: `kerberos.yml`, `kerberos-strict-stack`): the session TLS 1.3 first with ALPN `tds/8.0` and the certificate verified, the Kerberos LOGIN7 (fragmented into 512-byte packets) sent inside it and answered by SQL Server's login code, the ticket for the SPN issued; without the CA the handshake refuses and no LOGIN7 is sent. The stack's server is not domain-joined and answers every Kerberos login with 18452, under TDS 7.4 as well (its steps 4 and 6 have the same limit). **A login ACCEPTED under strict: run by hand, 2026-12-28** (`measured/E4-live-logins.md`), on a domain's SQL Server 2022, from Linux (GSSAPI) and Windows (SSPI) |
| E4 | Azure SQL Database and Fabric under TDS 7.4 and strict, across the redirect; settles the ALPN rule (§ D2) | Azure SQL Database **run, 2026-12-28**; it selects `tds/8.0`. A Fabric warehouse **run, 2026-12-29**; it selects none and logs in, so the rule stays as built |
| E3, Windows half | Windows Server 2025 with Schannel's ML-KEM groups | no: the Linux half shows the mechanism |
| Acceptance 1's 2022-on-Windows run | one manual strict ATTACH, recorded under `measured/` | **Run, 2026-12-28:** 16.0.4255.1, `measured/E4-live-logins.md` |
| E6 | The cost of a strict login and of the hybrid group | no: it informs open question 1 only |
| R5 | The Azure AD token requests measured and documented: E5 is measured (§ D8); the website's post-quantum section says what `pq` does not cover | done with this revision |

### PR 1 as built

- `TlsFraming::Direct` in `TdsSocket::EnableTls`; ALPN as plain data on `TlsOptions`, set by
  `EstablishSession` (the TLS layer learns no TDS version). LOGIN7's version rides `Login7Features`, which
  every builder already takes; `AcceptAcknowledgedVersion` checks the LOGINACK at the three login sites
  (since PR 8 it only notes another version, as a warning; since the split it is `NoteAcknowledgedVersion`).
  D2a's `AppendLogin7Prefix` and `TdsVersionFor(EncryptMode)` were NOT built: the version became one more
  field of `Login7Features`, and no shared-prefix function was added.
- **ALPN:** a missing selection is accepted and logged, another protocol refused; decided on the 2025
  measurement, without the MS-TDS citation D2 promised (§ D2 step 2, "As built").
- The LOGINACK check is tested as a function, not through a server: `AcknowledgedVersionAccepted` and
  `AcknowledgedVersionError` (`tds/tds_encryption.hpp`, `test_encryption_decision.cpp`). The plan's
  "LOGINACK of another version" row of the in-process server was not built: that server ends at the TLS
  handshake and speaks no LOGIN7 (review 2815).
- `MSSQLConnectionInfo::encrypt` is the enum (`UsesTls()` for the readers of the old boolean); one parser,
  `MSSQLParseEncryptMode`, for the string, the URI and CREATE SECRET.
- The in-process strict server is a function of its own (`ServeStrict`), not a parameter of `ServeTls`:
  strict has no TDS packets around its handshake, so nothing of `ServeTls`'s body is shared.
- **A bug the silent-server test found:** the socket is a blocking one, and the direct handshake's `recv`
  waited for the server to hang up whatever the timeout said (the wrapped framing reads through a transport
  with its own deadline). The BIO's direct read now waits for the socket up to the handshake's deadline.
- Live, SQL Server 2025 on Apple `container`, CA-signed certificate, the CA in `SSL_CERT_FILE`: ATTACH by
  connection string, URI and secret; TLS 1.3, ALPN `tds/8.0` selected, `protocol_version = 0x08000000` on
  every pooled session; a 300,000-row CTAS through the bulk load, scans, INSERT / UPDATE / DELETE, a rolled
  back transaction. With `network.forcestrict = 1`: strict connects, `Encrypt=true` / `false` get the hint.
  2019: the close message, at once.
- **Not in this PR: the strict lane in CI** (acceptance 6) and acceptance 1's CI half; they are PR 1b,
  below. Not measured: Azure SQL Database, Fabric, Windows,
  Kerberos / SSPI and FEDAUTH logins under strict (the paths call the same `EstablishSession`; only SQL
  authentication was run against a server). *Measured since: `measured/E4-live-logins.md`.*

### PR 3 as built: `TlsKeyExchange`

- `tds/tds_encryption.hpp`: `ValidateKeyExchangePolicy(value, EncryptMode)` (one function for the string, the
  URI and CREATE SECRET) and `ApplyKeyExchangePolicy`, which turns the value into three plain fields of
  `TlsOptions`: `require_tls13`, `groups`, `required_groups`. `pq` sets all three; a group list sets
  `groups` alone. `TlsImpl` sets the minimum version and the group list in `Initialize` and checks the
  negotiated group in `Handshake` before `handshake_complete` (`KEY_EXCHANGE_REFUSED`).
- The proposed parse-time refusals are built as proposed: `pq` without `Encrypt=Strict`, and any value with
  `Encrypt=false`.
- **The hole of review 2806-1 is reproduced and pinned in-process** (`TestKeyExchangePolicy`, an RSA
  certificate): a client offering only the ML-KEM groups connects to a TLS 1.2 server on
  `DHE-RSA-AES256-GCM-SHA384` and on `AES256-GCM-SHA384` (RSA key transport), with no group negotiated. The
  minimum of TLS 1.3 refuses both; so does the check on the negotiated group by itself, after the TLS
  handshake has completed and before anything is sent. (A first form of the test used the suite's EC
  certificate, which serves neither cipher, and looked as if the hole did not open.)
- **Found live: a SQL Server without a shared group sends no alert, it closes.** Stock 2025 (OpenSSL
  3.0.13) answers `TlsKeyExchange=pq` by closing the connection before any TLS byte -- the shape that
  without a policy means an old server or no certificate. So a close under a policy is worded as the
  policy's failure, with the way to tell the causes apart (try once without the option).
- A name this OpenSSL does not know, and `pq` on a build against an OpenSSL below 3.5, are refused when the
  options are parsed (`MSSQLValidateTlsKeyExchange` asks OpenSSL on a throwaway context), so before anything
  is dialled. As first built they failed only in `TlsImpl::Initialize`, which is after the TCP connection
  (and under TDS 7.x after the cleartext PRELOGIN): a mistyped name was reported only against a server that
  could be reached (review 2832). `Initialize` still asks, as a backstop.

Live, Apple `container`, a CA-signed certificate:

| Server | Options | Result |
|---|---|---|
| 2025, stock (OpenSSL 3.0.13) | `Encrypt=Strict` | TLSv1.3, TLS_AES_256_GCM_SHA384, x25519 |
| same | `Encrypt=Strict;TlsKeyExchange=pq` | refused before any credential: "TLS handshake failed under TlsKeyExchange=pq: the server closed the connection before a TLS handshake. The server agreed to no post-quantum key exchange …" |
| same | `Encrypt=Strict;TlsKeyExchange=secp384r1` | TLSv1.3, secp384r1 |
| same | `Encrypt=true;TlsKeyExchange=secp384r1` | TLSv1.2, ECDHE-RSA-AES128-GCM-SHA256, secp384r1 |
| 2025 with OpenSSL 3.5.4 (E1's image) | `Encrypt=Strict` | TLSv1.3, TLS_AES_256_GCM_SHA384, X25519MLKEM768, `protocol_version = 0x08000000` |
| same | `Encrypt=Strict;TlsKeyExchange=pq` | **connects**: TLSv1.3, X25519MLKEM768, `0x08000000`; a 200,000-row CTAS (bulk load), UPDATE, DELETE and scans over it, both pooled sessions on X25519MLKEM768 |
| same | `Encrypt=Strict;TlsKeyExchange=x25519` | TLSv1.3, x25519: the escape hatch takes the classical group where the default would be the hybrid |
| same | `Encrypt=Strict;TlsKeyExchange=SecP384r1MLKEM1024` | refused, the server closing: OpenSSL 3.5's default group list on the server has X25519MLKEM768 and not this one |
| same | `Encrypt=true` (TDS 7.4) | TLSv1.2, x25519, `0x74000004`, as E1 |

This is the first post-quantum key exchange the extension itself has made with a SQL Server, end to end. The
server is a hand-patched container (not a supported configuration); Windows with Schannel's ML-KEM groups is
E3's remaining half. The `openssl` command-line tool crashes in that image under Apple `container` (it ran
under Docker Desktop for E1), so the server's certificate was made in the stock container and copied in.

### PR 4 as built: `ServerCertificate`

- The option names a file (PEM or DER) with the one certificate the server may present. `TlsOptions` carries
  its DER (`pinned_certificate_der`); `TlsImpl::Initialize` turns the chain and name checks off when it is
  set, and `TlsImpl::Handshake` compares the peer's certificate with it byte for byte before
  `handshake_complete` (`CERT_PIN_MISMATCH`), beside the key exchange check and for the same reason.
- **Decided here:** the pin replaces the chain and the name, it does not add to them (SqlClient's
  semantics: an exact match). The file is read once, when the connection info is built, not at every login:
  the pool must not go on reading a path that may since have been replaced, and a database attached before
  `enable_external_access = false` reads no file afterwards. A secret stores the path. The pin applies to
  every routing hop, so a redirected login fails it.
- Refused when parsed: with `Encrypt=false`, with `TrustServerCertificate=true`, and a file that cannot be
  opened or holds no certificate.
- **Changed by the review of #734 (`5db4ab68`):** the path must be absolute (a relative one, and `~`, are
  refused: a stored secret is read in every session); the file must hold exactly one certificate (several
  PEM blocks -- a bundle, a chain, a key beside it -- and DER followed by other bytes are refused, where
  the first block used to be taken); it is read through the C runtime with the system's reason in the
  message, capped at 1 MiB; SqlClient's `Server Certificate` and `Host Name In Certificate` are accepted
  spellings; a pinned certificate's dates are not checked (tested: expired, not yet valid); the mismatch
  message says to ATTACH again; `SSL_OP_NO_RENEGOTIATION` is set. A live test runs on the strict lane
  (`attach_server_certificate_live.test`, `MSSQL_TEST_SERVER_CERT` from `strict_server.sh`'s fourth
  argument). Known and open: the file is opened with `std::fopen`, which on Windows takes the path in the
  ANSI code page, so a non-ASCII path there may not open (it fails closed, by name).
- Tests: `TestServerCertificatePin` (PEM and DER read as one certificate; the pinned one accepted though
  self-signed and for another name; another refused with both fingerprints and nothing sent; without the
  pin the same server refused; both framings); `test_connection_string`, `attach_encrypt_strict.test`.

Live, SQL Server 2025 on Apple `container`, a self-signed certificate (`CN=internal-sql-07`) configured, no CA
anywhere:

| Options | Result |
|---|---|
| `Encrypt=Strict` | refused: "certificate verification failed for localhost: self-signed certificate …" |
| `Encrypt=Strict;ServerCertificate=<the server's>` | connects: TLSv1.3, `0x08000000`; the debug line says "peer certificate pinned (ServerCertificate)" |
| `Encrypt=Strict;ServerCertificate=<another, same subject>` | refused: "the server's certificate is not the one in ServerCertificate …" with both fingerprints |
| `Encrypt=true;ServerCertificate=<the server's>` | connects: TLSv1.2, `0x74000004` |
| `Encrypt=true;ServerCertificate=<another>` | refused the same way |

### PR 1b: the strict lane, as built

`integration-test-strict` in `ci.yml`: the 2025 image by the digest the 2025 job pins;
`scripts/ci/strict_server.sh certificate` (a CA and a certificate for `localhost` made in the container, the
CA written out for `SSL_CERT_FILE`), the seed, then `strict_server.sh force` (`network.forcestrict = 1`);
`integration_test.sh` under `MSSQL_TEST_STRICT=1` (every exported connection variable strict, no
`TrustServerCertificate`; the smoke test, whose secret trusts the certificate, is not run);
`run_sql_suite.sh` takes `MSSQL_TEST_EXCLUDE_FILE`, prints what it leaves out and fails on a listed path
that is not a file.

Measured on Apple `container`, SQL Server 2025 (17.0.5065), this branch's release build:

| Run | Files | Result |
|---|---|---|
| baseline, TDS 7.4, no forced strict | 349 | all pass, 342 cases (7 skipped for their own `require-env`) |
| strict, forced strict, no exclusions | 349 | 333 pass, 16 fail |
| strict, forced strict, with the list | 333 | all pass, 326 cases |

The 16 are what § The strict lane predicted and nothing else: `tls_server_certificate.test` (tests the
certificate options) and 15 files that build a connection of their own from `MSSQL_TEST_HOST` / `_PORT` /
`_USER` / `_PASS`. Every one of the 15 failed with "Connection closed by server. If the server accepts only
strict connections (TDS 8.0), use Encrypt=Strict": the forced-strict server refusing TDS 7.4, which is the
lane's proof working. `MSSQL_TEST_ENCRYPT` was not used for the switch: `.env.example` already has a
variable of that name with another meaning; the lane's is `MSSQL_TEST_STRICT`.

**The 15 converted (same PR).** Three more variables, exported by the Makefile and by
`integration_test.sh`, carry the TLS options of a connection a file builds itself, one spelling per form:
`MSSQL_TEST_TLS_ADO` (`TrustServerCertificate=yes` / `Encrypt=Strict`), `MSSQL_TEST_TLS_URI`
(`trustservercertificate=true` / `encrypt=strict`) and `MSSQL_TEST_TLS_SECRET`
(`trust_server_certificate true` / `encrypt 'strict'`). 13 of the 15 files now write those. Two cannot
run on a forced-strict server by their subject and stay listed: `non_ascii_connection_formats.test` and
`non_ascii_password.test` test `Encrypt=true` against `Encrypt=false` (spec 043 FR-023).

| Run, after the conversion | Files | Result |
|---|---|---|
| TDS 7.4, no forced strict | 349 | all pass, 342 cases, as before |
| strict, forced strict, the list of 3 | 346 | all pass, 339 cases |

So acceptance 6 holds for 346 of 349 files, the three left out each testing a TLS option the lane fixes,
and the bulk load, DML, transactions, pushdown and the catalog all run under TDS 8.0 as they do under
7.4. The job's floor is 335 cases.

(These figures are this PR's snapshot. Since then: `pool_stats_tls_off.test` is the lane's fourth exclusion
(PR 2), `attach_server_certificate_live.test` runs on this lane only (PR 4's review), and `ci.yml`'s floor
is 336.)

## Acceptance

1. `Encrypt=Strict` attaches to SQL Server 2025 with a CA-signed certificate, in CI on the strict lane;
   the first byte on the wire is a TLS record (asserted by the in-process server). For 2022: one manual
   run against 2022 on Windows, recorded under `measured/`; 2022 on Linux took no strict connection in E2
   and is not in CI.
2. A server with Force Strict Encryption on is reachable; today it is not.
3. `Encrypt=Strict;TrustServerCertificate=true` is an ATTACH error naming both keys. `Encrypt=Strict`
   against SQL Server 2017 and 2019 fails within `mssql_connection_timeout`, naming TDS 8.0 and 2022, and
   `Encrypt=true` against 2017 to 2025 behaves as before (the existing suite).
4. `TlsKeyExchange=pq` against a server without a post-quantum group fails before LOGIN7 is sent (asserted
   by the in-process server: no application data received). So does it against a TLS 1.2 server that offers
   only RSA key transport or DHE suites. `pq` with `Encrypt=false`, and without `Encrypt=Strict`, are
   refused when the string is parsed.
5. `mssql_pool_stats` reports the version, cipher and group of an encrypted catalog.
6. On the strict lane every `.test` file not named in `test/strict_lane_exclusions.txt` passes against a
   server with Force Strict Encryption on, counted per file (issue #212).
7. `DATAMODEL.md`'s TDS layer shows both connection orders (PR 1).

## Open questions for the owner

1 to 5 were BUILT as proposed (the PR beside each) and are in the CHANGELOG, with no answer recorded;
an answer the other way is a change to shipped behaviour once released. 6 is open and unbuilt. 7 to 13
are answered, each below.

1. D1: keep `mandatory` as the default (the drivers do), or make `strict` the default with no fallback?
   The second breaks every ATTACH to 2017 / 2019 and to any server without a configured certificate until
   the user writes `Encrypt=true`. A default that falls back is not offered: it is the downgrade the
   no-fallback rule exists to prevent, and against 2017 / 2019 it would cost the whole connection timeout
   first. *Built: `mandatory` stays the default (PR 1). E6, which was to inform this, is not measured.*
2. D3: refuse `Strict` + `TrustServerCertificate=true`, or ignore the latter as ODBC does?
   *Built: refused (PR 1).*
3. D5: columns on `mssql_pool_stats`, or a function of its own? *Built: columns (PR 2).*
4. D6: is `pq` wanted as a hard refusal, or is reporting (D5) enough until servers have the groups?
   *Built: a hard refusal (PR 3).*
5. D6: `pq` without `Encrypt=Strict` refused at parse, or left to fail at the handshake?
   *Built: refused at parse (PR 3).*
6. D1: should `Encrypt=false` move to the drivers' `Optional` (login encrypted, `ENCRYPT_OFF`)? Not part of
   this spec either way.
7. D1: refuse an unrecognised `Encrypt` word, as `TrustServerCertificate`'s are refused? **Answered
   (VGSML, review of #734, 2026-12-06): refuse**, `on` / `off` included and not as aliases, the URI's `ssl`
   / `use_ssl` and the secret's `encrypt` alike, with a Breaking line in the CHANGELOG, before the release
   that carries Strict. *Built: PR 5.*
8. D5: one sample per pool (built), or per-connection information with the WEAKEST group among the live
   connections, or a count of those not post-quantum (reviews of #726 and #730)? A pool behind an
   availability group, an Azure gateway or a name with several addresses can hold connections that agreed
   on different groups. Today the columns are documented as one sample, and `TlsKeyExchange` is the rule.
   **Answered (VGSML, review of #746, 2026-12-08): keep one sample per pool, documented as one.**
   `TlsKeyExchange` is the rule a connection must meet; the statistics only report.
9. D2: a LOGINACK that acknowledges TDS 7.4 to a strict login is REFUSED (built). The check proves nothing
   about security (the server echoes what it was sent) and is measured on SQL Server 2025 only: if Azure's
   gateway, Managed Instance or 2022 on Windows acknowledge 7.4, strict fails there for no gain. Log it
   instead until E4 is measured (review of #728)?
   **Answered (same review): a WARNING, not a refusal**, until E4 is measured on Azure SQL Database,
   Managed Instance and 2022 on Windows. *Built: PR 8* (`AcknowledgedVersionExpected`,
   `TdsConnection::TakeLoginWarning`, logged by `ConnectionProvider` once per catalog,
   `MSSQLCatalog::ClaimLoginWarning`). A connection used only by the catalog's own loads (which take pool
   connections directly) and then closed does not report it: the next statement's connection does.
   *E4, 2026-12-28 / 29:* Azure SQL Database, Fabric and 2022 on Windows acknowledge 8.0; Managed Instance is not
   measured, so the warning stays.
10. D4: SNI is always the host dialled. Through a tunnel or to an IP literal an SNI-routing proxy may
    refuse `localhost` or an IP; go-mssqldb sends `HostNameInCertificate`. Send that when it is set
    (review of #728)? This predates the spec and changes TDS 7.4 connections too.
    **Answered (same review): yes**, send `HostNameInCertificate` as the SNI when it is set, as go-mssqldb
    does, in a small PR of its own (it changes TDS 7.4 connections too). *Built: PR 9* (`TlsImpl::WrapSocket`: the
    option's name when set and not an IP literal, else the caller's; it wins over the Azure AD path's own
    SNI and applies to every hop, as the option does for verification). A wildcard pattern or a bracketed
    address in the option is not a server name either and is not sent (review of #754). *PR 11:* one rule,
    `SniHostName`, for whichever name is sent -- the option's or the host dialled -- after comparing with
    microsoft/mssql-rs's `sni_host_name`: a DNS host name only (no address, no pattern, no trailing dot,
    ASCII, no NUL), else no SNI. An address that was dialled used to be sent as the SNI.
11. D8: the Azure AD token requests stay outside `TlsKeyExchange=pq` (built; § D8 says what that leaves
    exposed). Confirm, or apply `pq` there once Microsoft's endpoint has a post-quantum group (review of
    #726)?
    **Answered (same review): confirmed**, while Microsoft's endpoints offer no post-quantum group (E5).
    Revisit when they do.
12. R4: the group list is checked since the review of #732 (the connection is made only on a listed
    group). Confirm that a list is a rule and not only an offer.
    **Answered (same review): confirmed.** A list is a rule, not only an offer.
13. The strict lane costs about 6 minutes on every pull request, with no path filter (review of #729).
    Keep, or filter by path?
    **Answered (same review): keep it on every pull request, with no path filter.** It runs in parallel,
    is not on the critical path, and a filter could miss interactions.

## Review record

roborev design review, job 2806 (posted on #726), and review of the commit, job 2805. Each finding was
checked before it changed anything. The maintainer's reviews of #726 to #732 (2026-12-04) were answered
late, in one pass (PR 7): what each point led to is in that PR's description, and what is left to decide
in § Open questions, 8 to 13.

| Finding | Checked how | Change |
|---|---|---|
| 2806-1 high: `pq` by a group list alone passes a TLS 1.2 key exchange with no group | reproduced: `s_client` restricted to the ML-KEM groups completed on `DHE-RSA-AES256-GCM-SHA384` against a TLS 1.2 server | D6: minimum TLS 1.3, the list, and an assertion inside the handshake step; parse-time refusals; acceptance 4 and PR 3's rows |
| 2806-2: `EstablishTransport` vs `EstablishSession`; "one shared place" is three lambdas | `tds_connection.cpp:232, 501, 827` | D2 / D2a: one name and signature, called from each lambda, the integrated order kept |
| 2806-3: R5 in scope, D8 against | spec | R5 reworded to D8; D7 says `pq` is the SQL session's |
| 2806-4: the strict lane does not work as "another DSN" | grep: 23 / 14 files as reported; 16 (the review said 42) build from `MSSQL_TEST_HOST` / `MSSQL_TEST_URI` | § The strict lane; acceptance 6 |
| 2806-5: `optional` contradicts itself and is not the drivers' | `tds_protocol.cpp:135` | D1: `Off`, the spelling dropped, `DecideEncryption` in full; open question 6 |
| 2806-6: 2022 in acceptance against a lane that cannot do it; E2's timing | `ci.yml:1009, 1130` | the lane is 2025 by digest; acceptance 1; E2 before PR 1 with named instruments |
| 2806-7: a default "with a fallback" against the no-fallback rule | spec | open question 1 |
| 2806-8: "2022 on Linux cannot allow TLS 1.3" overclaimed | the measurement shows only `mssql-conf`'s refusal | the matrix cell is [measure: E2] |
| 2806-9: no wording for the certificate refusal | E1's record | two failure messages, both in PR 1's table |
| 2806-10: PR 2 bundles four things; docs and `DATAMODEL.md` late | spec | the plan is PRs 1 to 5; D7 split; the `CLAUDE_*.md` rows named |
| 2806-11: ALPN refusal decided on 2025 alone | E1's record | D2 step 2: another protocol refused, a missing selection left to MS-TDS's text and E2 / E4 |
| 2806-12: `EncryptMode` on `TlsOptions` against the layering claim | spec | `ConnectionSecurity` on the connection; `TlsOptions` keeps what the TLS layer acts on |
| 2805-1: `SSL_get0_group_name` is OpenSSL 3.2's; two lanes build on 3.0 | `ubuntu:24.04`'s `ssl.h` has no such function; the fallback compiled there and gave `x25519` | `NegotiatedGroupName` with the 3.0 fallback; the test's ML-KEM assertion only from 3.5 |
| 2805-2: D1 / D2 against D2a | spec | as 2806-2 |

## References

Read 2026-12-09; what each is used for here.

1. Microsoft Security Community Blog, "New Windows Features to Secure Today's Data in a Post-Quantum World",
   2 June 2026, updated 14 July 2026 (version 3.0).
   <https://techcommunity.microsoft.com/blog/microsoft-security-blog/new-windows-features-to-secure-today%E2%80%99s-data-in-a-post-quantum-world/4523370>
   The source for the Windows half of "what the server's TLS library needs" (D7, the website): TLS hybrid
   key exchange with ML-KEM groups, the updates that carry it on Windows Server 2025 and Windows 11, the
   three group names, and that it is configured like other TLS curves. It does not mention SQL Server or
   TDS, does not say whether TLS 1.3 is required, and gives no command. So it does not replace E3's
   Windows half: whether SQL Server on such a Windows agrees on a hybrid group with this extension, under
   `Encrypt=Strict`, is still to be measured.
2. Microsoft Security Blog, "Building your cryptographic inventory: A customer strategy for cryptographic
   posture management", 16 April 2026.
   <https://www.microsoft.com/en-us/security/blog/2026/04/16/building-your-cryptographic-inventory-a-customer-strategy-for-cryptographic-posture-management/>
   Background for R2 / D5: an inventory wants the protocol versions and algorithms in actual use, from
   runtime among other places. `mssql_pool_stats`' TLS columns are this extension's runtime answer for its
   own connections. The post names network-level tools (Defender for Endpoint, Azure Network Watcher) and
   says nothing of key exchange groups, SQL Server or a client-side report.
3. Alfred Menezes, University of Waterloo, "A Gentle Introduction to Lattice-Based Cryptography", lecture
   notes, version 3.7, 7 December 2026. <https://cryptography101.ca/latticecrypto>
   Background on what the spec's "ML-KEM" is: Kyber (ML-KEM) and FrodoKEM, Dilithium (ML-DSA) and Falcon
   (FN-DSA), built up from lattices, SIS, LWE and Module-SIS / Module-LWE, with the hardness of the
   underlying problems. Read for its title page, abstract and contents only. Nothing in the design rests
   on it: the extension chooses no algorithm of its own, it offers and checks the groups OpenSSL has.
