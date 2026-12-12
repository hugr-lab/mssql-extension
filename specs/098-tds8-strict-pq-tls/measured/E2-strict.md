# E2: a strict (TDS 8.0) login, 2026-12-03

Instrument: `e2_probe.py` in this directory, run on the macOS arm64 host (Python 3.15.2, its `ssl` on
OpenSSL 4.1.1), against the containers' published ports: TLS first, then
PRELOGIN and LOGIN7 built byte by byte, so each answer is the server's to exactly those bytes. Control: ODBC
Driver 18 (`sqlcmd` 18.7.0001.1, in the 2025 container). Servers: throwaway containers on Apple `container`
1.2.2 (amd64 under Rosetta), each with a certificate for `localhost` signed by a CA made for the test
(`network.tlscert` / `network.tlskey`), the client verifying against that CA.

| Name | Image id | Version | OpenSSL |
|---|---|---|---|
| 2022 | `mssql/server:2022-latest`, `28cd424a…65f3` | 16.0.4325.4, Ubuntu 22.04 | 3.0.2 |
| 2025 | `mssql/server:2025-latest`, `ffdefed9…5a7b` | 17.0.5065, Ubuntu 24.04 | 3.0.13 |

## SQL Server 2025

| Case | Answer |
|---|---|
| handshake, ALPN `tds/8.0` | TLS 1.3, TLS_AES_256_GCM_SHA384, ALPN selected `tds/8.0` |
| handshake, no ALPN | TLS 1.3, same, nothing selected |
| handshake, ALPN `http/1.1` | closed by the server |
| handshake, ALPN `tds/8.0`, client allows TLS 1.2 at most | **TLS 1.2**, ECDHE-RSA-AES128-GCM-SHA256, ALPN `tds/8.0` |
| PRELOGIN sending `ENCRYPT_OFF`, `ENCRYPT_ON`, `ENCRYPT_NOT_SUP`, `ENCRYPT_REQ` | every time: a type 0x04 response whose ENCRYPTION is **`ENCRYPT_NOT_SUP`** (0x02) |
| LOGIN7 with version `0x08000000` | LOGINACK, `tds_version = 0x08000000` |
| LOGIN7 with version `0x74000004` (TDS 7.4), inside the TLS-first connection | LOGINACK, `tds_version = 0x74000004`: accepted |
| LOGIN7 `0x08000000`, no ALPN | LOGINACK `0x08000000` |
| LOGIN7 `0x08000000`, no PRELOGIN sent first | LOGINACK `0x08000000` |
| control: `sqlcmd -Ns` (ODBC 18, strict) | logs in; `sys.dm_exec_connections`: `encrypt_option = TRUE`, `protocol_version = 0x08000000` |

What follows:

- **Strict is not TLS 1.3.** The server takes a strict connection on TLS 1.2 when that is all the client
  allows. A post-quantum policy has to ask for 1.3 itself (D6).
- **The PRELOGIN answer under strict is `ENCRYPT_NOT_SUP`, whatever was sent.** Under TDS 7.4's rules that
  answer to a client asking for encryption is a refusal ("server does not support encryption"). A strict
  client must not run it through those rules.
- **The LOGINACK echoes the LOGIN7's version**, and the server accepts a 7.4 login inside a TLS-first
  connection. So the version in the LOGINACK shows what the client sent, not that the transport is strict.
- **ALPN:** selected when offered, not required, another protocol refused. The same as E1's transport probe.

## Force Strict Encryption (2025, `network.forcestrict = 1`)

`mssql-conf list` has `network.forcestrict` on 2025 and not on 2022.

| Client | Answer |
|---|---|
| the probe, strict | as above: TLS 1.3, LOGINACK |
| the extension, TDS 7.4, `Encrypt=true` and `Encrypt=false` | "Failed to receive PRELOGIN response: Connection closed by server"; errorlog: "The SQL Server or the endpoint is configured to accept only strict (TDS 8.0 and above) connections. The connection has been closed." |
| `sqlcmd -Nm` (ODBC 18, mandatory) | refused: "an error was encountered during handshakes before login", TCP error 0x2746 |
| `sqlcmd -Ns` | logs in |

So a TDS 7.4 client cannot connect at all, which is what the strict lane's proof rests on. The server still
accepts a LOGIN7 of version 7.4 inside TLS-first there.

## SQL Server 2022 on Linux: no strict connection in any configuration tried

Every TLS-first connection was closed before the server's first TLS byte, with errorlog 17821, "A valid TLS
certificate is not configured to accept strict (TDS 8.0 and above) connections", although the log also says
the certificate "was successfully loaded for encryption". Tried, each on top of the last, with a restart:

1. the CA-signed certificate for `localhost` (serverAuth, digitalSignature + keyEncipherment);
2. the CA added to the container's trust store (`update-ca-certificates`);
3. a certificate named for the host (`CN=e2-2022`, SAN `e2-2022`, `localhost`, `127.0.0.1`);
4. `network.forceencryption = 1`;
5. `network.tlsprotocols = 1.2`.

TDS 7.4 with TLS kept working throughout. Not tried: Windows; an ECDSA certificate; a PFX; a publicly
trusted chain. Whether 2022 on Linux supports strict at all is not settled by this; it did not here.

## The extension's own strict login (PR 1), 2026-12-03

SQL Server 2025 (17.0.5065, Apple `container`), CA-signed certificate for `localhost`, the CA in
`SSL_CERT_FILE`, `Encrypt=Strict`, read from `MSSQL_DEBUG=1`:

    [MSSQL TLS] Handshake: ALPN offered 'tds/8.0', server selected 'tds/8.0'
    [MSSQL TLS] Handshake: SUCCESS - TLSv1.3, TLS_AES_256_GCM_SHA384, key exchange x25519, peer certificate verified
    [MSSQL CONN] EstablishSession: strict (TDS 8.0), TLS on before PRELOGIN, ALPN selected 'tds/8.0'

`sys.dm_exec_connections`: `encrypt_option = TRUE`, `protocol_version = 0x08000000`, on both pooled sessions
after a 300,000-row CTAS (bulk load), scans, INSERT / UPDATE / DELETE and a rolled back transaction.

| Server | Client | Result |
|---|---|---|
| 2025, self-generated certificate | `Encrypt=Strict` | refused at once: "the server closed the connection before a TLS handshake …" |
| 2025, CA-signed | `Encrypt=Strict`, CA not trusted | "certificate verification failed for localhost: unable to get local issuer certificate …" |
| 2025, CA-signed, `network.forcestrict = 1` | `Encrypt=Strict` | connects, `0x08000000` |
| same | `Encrypt=true`, `Encrypt=false` | "Failed to receive PRELOGIN response: Connection closed by server. If the server accepts only strict connections (TDS 8.0), use Encrypt=Strict" |
| 2019 (15.0.4510.2) | `Encrypt=Strict` | **closed at once** (0 s), not silence: the same message as the first row. With `openssl s_client`'s hello (E1) this server waited instead |
| 2019 | `Encrypt=true` | connects, `0x74000004` |

The key exchange is x25519 here because the 2025 image's OpenSSL is 3.0.13; E1 has the 3.5 case.
