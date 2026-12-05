# E5: the key exchange `login.microsoftonline.com` agrees on, 2026-12-05

Client: the `openssl` command-line tool, OpenSSL 3.5.10 (Homebrew, macOS arm64), its default group list
(which offers `X25519MLKEM768` first). NOT the extension's own token request (cpp-httplib on the vcpkg
OpenSSL 3.6.0): same library family and defaults, another build; the extension's request was not captured.

    echo | openssl s_client -connect login.microsoftonline.com:443 -servername login.microsoftonline.com

| Offered | Result |
|---|---|
| OpenSSL 3.5's defaults | TLSv1.3, `TLS_AES_256_GCM_SHA384`, peer temp key ECDH `secp384r1` |
| `-groups X25519MLKEM768` (nothing else) | no handshake: no cipher, no group negotiated |

So the endpoint has no ML-KEM group today: the token request is classical whatever the client offers, and
`TlsKeyExchange=pq` applied to it would refuse every Azure AD login (spec § D8). One front end, one day, one
network path; Microsoft's edge is not uniform and this will change without notice.
