# E1 / E3 (Linux half): what a connection negotiates, 2026-12-03

Client: this branch's release build on macOS arm64, OpenSSL 3.6.0 (vcpkg, static), no group list set.
Servers: throwaway containers (amd64 under Rosetta), `sa` login, nothing else changed unless the row says so.

| Name | Image | TLS library in the container |
|---|---|---|
| 2017 | `mcr.microsoft.com/mssql/server@sha256:5f6fd78f…0c52`, 14.0.3570.2, Ubuntu 18.04 | OpenSSL 1.1.1 |
| 2019 | `mcr.microsoft.com/mssql/server@sha256:debdc216…b10d`, 15.0.4510.2, Ubuntu 20.04 | OpenSSL 1.1.1f |
| 2022 | `mcr.microsoft.com/mssql/server@sha256:4402d880…a090`, 16.0.4295.3, Ubuntu 22.04 | OpenSSL 3.0.2 |
| 2025 | `mcr.microsoft.com/mssql/server@sha256:05644dad…a9d9`, 17.0.5065.9, Ubuntu 24.04 | OpenSSL 3.0.13 |
| 2025 + 3.5 | the 2025 image with `libssl.so.3` / `libcrypto.so.3` replaced by OpenSSL 3.5.4 built on Ubuntu 24.04 (`E3-openssl35.Dockerfile`; not a supported configuration) | OpenSSL 3.5.4 |

## 1. The extension, TDS 7.4 (`Encrypt=true;TrustServerCertificate=yes`)

Read from the new handshake line under `MSSQL_DEBUG=1`:

    [MSSQL TLS] Handshake: SUCCESS - TLSv1.2, ECDHE-RSA-AES128-GCM-SHA256, key exchange x25519, …

| Server | Server setting | Result |
|---|---|---|
| 2017 | default | TLS 1.2, ECDHE-RSA-AES128-GCM-SHA256, x25519 |
| 2019 | default | TLS 1.2, ECDHE-RSA-AES128-GCM-SHA256, x25519 |
| 2022 | default | TLS 1.2, ECDHE-RSA-AES128-GCM-SHA256, x25519 |
| 2025 | default | TLS 1.2, ECDHE-RSA-AES128-GCM-SHA256, x25519 |
| 2025 | `network.tlsprotocols = 1.2,1.3` | TLS 1.2, same |
| 2025 | `network.tlsprotocols = 1.3` | handshake dropped by the server (`ssl_error=5`); the ATTACH fails |
| 2025 + 3.5 | default, and with a configured certificate | TLS 1.2, same |

`sys.dm_exec_connections` on these sessions: `encrypt_option = TRUE`, `protocol_version = 0x74000004`.

So under TDS 7.4 the server answers TLS 1.2 whatever it allows and whatever its library can do. A server
that allows only 1.3 cannot be reached by a TDS 7.4 client at all. The client offered 1.3 and
`X25519MLKEM768` every time (section 3).

`mssql-conf` on 2022 refuses `network.tlsprotocols 1.3` ("Valid values are ['1.0', '1.1', '1.2']"); on 2025
it is accepted.

## 2. TLS first, as TDS 8.0 does it

No TDS 8.0 client exists in the extension yet, so the transport alone was probed: `openssl s_client`
(OpenSSL 3.5.10, `alpine:latest`) straight at the port, default groups.

| Server | Certificate | ALPN offered | Result |
|---|---|---|---|
| 2017, 2019 | self-generated | `tds/8.0` | **no answer at all**: 0 bytes read. The server takes the ClientHello for a TDS header and waits for the rest of a packet. The probe ended when the client gave up (12 s) or, left alone, when the server closed after about 120 s. Nothing in the errorlog |
| 2022, 2025 | self-generated (the default) | any | connection closed; errorlog 17821, "A valid TLS certificate is not configured to accept strict (TDS 8.0 and above) connections" |
| 2022 | `network.tlscert` / `tlskey`, self-signed | any | closed, 17821 again (not resolved: what 2022 on Linux wants of the certificate) |
| 2025 | `network.tlscert` / `tlskey`, self-signed | `tds/8.0` | TLS 1.3, TLS_AES_256_GCM_SHA384, **X25519**, ALPN `tds/8.0` selected |
| 2025 | same | none | TLS 1.3, same, no ALPN |
| 2025 | same | `http/1.1` | handshake refused |
| 2025 + 3.5 | same | `tds/8.0` | TLS 1.3, TLS_AES_256_GCM_SHA384, **X25519MLKEM768**, ALPN `tds/8.0` selected |
| 2025 + 3.5 | same | none | TLS 1.3, X25519MLKEM768, no ALPN |

A smaller hello (`-groups x25519`) changed nothing in the refused rows: the refusals are the certificate's,
not the hello's size.

So: a server before 2022 answers a strict connection with silence, and only the client's handshake
deadline ends it; TLS 1.3 is reached only TLS-first; the server takes the hybrid group as soon as its TLS library has it,
with no SQL Server setting; a server needs a configured certificate before it accepts a strict connection
at all; ALPN may be absent but not wrong.

Not measured here: the TDS exchange after the handshake (PRELOGIN, LOGIN7 at version 8), Windows
(Schannel), Azure SQL Database, Fabric.

## 3. The client's own offer

`test/cpp/test_tds_socket.cpp`, `TestEnableTls`: the extension's `TdsSocket` against an in-process OpenSSL
server through the PRELOGIN wrapping. TLS 1.3: `X25519MLKEM768`. TLS 1.2: `x25519`.

## 4. A group list alone is no policy (review finding 2806-1)

`openssl s_server -tls1_2` (OpenSSL 3.5.10, an RSA certificate) against
`openssl s_client -groups X25519MLKEM768:SecP256r1MLKEM768:SecP384r1MLKEM1024`: the handshake completes,
TLS 1.2, `DHE-RSA-AES256-GCM-SHA384`, "Peer Temp Key: DH, 2048 bits". A client restricted to post-quantum
groups still agrees on a finite-field key exchange under TLS 1.2, which names no group. Hence D6's minimum
of TLS 1.3 and its assertion on the negotiated group.

## 5. `SSL_get0_group_name` and OpenSSL 3.0 (review finding 2805-1)

`ubuntu:24.04`, `libssl-dev` 3.0.13: `ssl.h` does not declare `SSL_get0_group_name`.
`SSL_group_to_name(ssl, NID_X25519)` there gives `x25519`, `NID_X9_62_prime256v1` gives `secp256r1`; the
group's TLS number (29) gives NULL, so the fallback passes what `SSL_get_negotiated_group` returns, a NID.

## 6. The extension's own post-quantum login (PR 3), 2026-12-04

SQL Server 2025 with OpenSSL 3.5.4 (`E3-openssl35.Dockerfile`, built with Apple `container`), a CA-signed
certificate for `localhost`, the CA in `SSL_CERT_FILE`. From `mssql_pool_stats` and `sys.dm_exec_connections`:

| Options | tls_version | tls_cipher | tls_key_exchange | protocol_version |
|---|---|---|---|---|
| `Encrypt=Strict` | TLSv1.3 | TLS_AES_256_GCM_SHA384 | X25519MLKEM768 | 0x08000000 |
| `Encrypt=Strict;TlsKeyExchange=pq` | TLSv1.3 | TLS_AES_256_GCM_SHA384 | X25519MLKEM768 | 0x08000000 |
| `Encrypt=Strict;TlsKeyExchange=x25519` | TLSv1.3 | TLS_AES_256_GCM_SHA384 | x25519 | 0x08000000 |
| `Encrypt=true` | TLSv1.2 | ECDHE-RSA-AES128-GCM-SHA256 | x25519 | 0x74000004 |

Under `TlsKeyExchange=pq`: a 200,000-row CTAS through the bulk load, UPDATE, DELETE and scans; two pooled
sessions, both on X25519MLKEM768.

The same options against the stock 2025 image (OpenSSL 3.0.13): `Encrypt=Strict` gives TLSv1.3 on x25519,
and `TlsKeyExchange=pq` is refused before any credential is sent -- the server closes the connection, with no
TLS alert.
