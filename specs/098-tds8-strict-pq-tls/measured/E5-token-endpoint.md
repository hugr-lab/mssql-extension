# E5: the key exchange `login.microsoftonline.com` agrees on, 2026-12-05

Client: the `openssl` command-line tool, OpenSSL 3.5.10 (Homebrew, macOS arm64), its default group list
(which offers `X25519MLKEM768` first). NOT the extension's own token request (cpp-httplib on the vcpkg
OpenSSL 3.6.0): same library family and defaults, another build; the extension's request was not captured.

    echo | openssl s_client -connect login.microsoftonline.com:443 -servername login.microsoftonline.com

| Offered | Result |
|---|---|
| OpenSSL 3.5's defaults | TLSv1.3, `TLS_AES_256_GCM_SHA384`, peer temp key ECDH `secp384r1` |
| `-groups X25519MLKEM768` (nothing else) | no handshake: no cipher, no group negotiated |
| 2026-12-06, each alone: `SecP256r1MLKEM768`, `SecP384r1MLKEM1024`, `MLKEM768`, `MLKEM1024` | no handshake, each |
| 2026-12-06, the five of `TlsKeyExchange=pq` together | no handshake |

What this shows: the front end sampled agreed on a classical group with OpenSSL's defaults and completed no
handshake with any of the five groups `TlsKeyExchange=pq` allows. So `pq` applied to the token request
would have refused these logins (spec § D8). What it does not show: every front end of the endpoint, or
tomorrow. One name, two days, one network path; Microsoft's edge is not uniform and will change without
notice.
