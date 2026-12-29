# E4, R1-b, R1-c: strict logins that a server accepted, 2026-12-28

What the spec had open: an Azure AD login under `Encrypt=Strict` (R1-b) with Azure SQL Database's TLS and
redirect (E4), a Kerberos login **accepted** under strict (R1-c), and the manual run against SQL Server 2022
on Windows (acceptance 1).

## Setup

- **Client on Linux:** Ubuntu 24.04 VM in Azure (northeurope), the extension and the DuckDB 2.0.1 CLI built by
  CI on `main` c13cfce2.
- **Client on Windows:** the MSVC build of c52fe9e6, run on the server's own machine.
- **Azure SQL Database:** the test lane's serverless database, read only. The token is the lane's service
  principal's, given as `ACCESS_TOKEN`. The client dials the public name; from inside Azure the gateway
  redirects it to a worker on port 11004.
- **SQL Server 2022 on Windows:** 16.0.4255.1 (RTM-CU25), Developer Edition, on Windows Server 2022, made for
  this and deleted afterwards. The machine was the domain controller of a domain of its own (`lab098.test`).
  The service ran as LocalSystem and registered its SPN itself. Its certificate, for `dc1.lab098.test`, was
  signed by a CA made for the test, which the clients trusted (`SSL_CERT_FILE` on Linux, the machine's root
  store on Windows). `TrustServerCertificate` was not used anywhere.

`edition`, `tds`, `auth` and `enc` below are the server's: `SERVERPROPERTY('EngineEdition')` and the session's
row of `sys.dm_exec_connections`. The TLS columns are `mssql_pool_stats`'.

## Azure SQL Database, Azure AD (FEDAUTH)

| `Encrypt` | `edition` | `auth` | `tds` | TLS | Cipher | Group | ALPN |
|---|---|---|---|---|---|---|---|
| `true` | 5 | FEDERATED | `0x74000004` | 1.2 | ECDHE-RSA-AES256-GCM-SHA384 | secp384r1 | - |
| `strict` | 5 | FEDERATED | `0x08000000` | 1.3 | TLS_AES_256_GCM_SHA384 | secp384r1 | `tds/8.0` selected |
| `strict` + `TlsKeyExchange=pq` | refused | | | | | | |

- **Across the redirect:** strict holds on both servers. The gateway and the worker each answered a TLS-first
  handshake with TLS 1.3 and `tds/8.0`, each certificate was verified, and the login succeeded after one hop.
- **The PRELOGIN answer under strict is `ENCRYPT_NOT_SUP`** on both, as on SQL Server 2025 (E2). Under
  `Encrypt=true` it is `ENCRYPT_ON`.
- **No post-quantum group:** the gateway closed the connection when only the ML-KEM groups were offered. The
  extension's error names `TlsKeyExchange=pq`; the handshake failed, so no LOGIN7 was sent. The worker was
  not reached, so its groups are not known.
- The catalog listed its tables under both.

## Microsoft Fabric warehouse, Azure AD (FEDAUTH)

Run 2026-12-29 from macOS with a build of `main`'s 0.4.0-rc1, against an empty warehouse made for this on an F0
capacity (Sweden Central) and deleted afterwards. The token is a service principal's, given as `ACCESS_TOKEN`.

| `Encrypt` | `edition` | `auth` | `tds` | TLS | Cipher | Group | ALPN |
|---|---|---|---|---|---|---|---|
| `true` | 11 | SQL | `0x74000004` | 1.2 | ECDHE-RSA-AES256-GCM-SHA384 | secp384r1 | - |
| `strict` | 11 | SQL | `0x08000000` | 1.3 | TLS_AES_256_GCM_SHA384 | secp384r1 | offered, **none selected** |
| `strict` + `TlsKeyExchange=pq` | refused | | | | | | |

- **Across the redirect:** strict holds on both servers, TLS 1.3 first on each, and the login succeeded after one
  hop.
- **Fabric selects no ALPN protocol**, on either server, though `tds/8.0` is offered. It is the first server met
  that does so; the rule as built accepts it (§ D2), and refusing would have locked Fabric out.
- `auth_scheme` is `SQL` in Fabric's `sys.dm_exec_connections` though the login was by token.
- **No post-quantum group:** the handshake was refused ("tlsv1 alert protocol version"), so no LOGIN7 was sent.
- Under `true` and `strict` alike: a CTAS of 20,000 rows with non-ASCII text, read back, and a filtered scan.
- No warning about the acknowledged version was logged under strict.

## SQL Server 2022 on Windows, Kerberos

| Client | `Encrypt` | Login | `auth` | `tds` | TLS | Cipher | Group |
|---|---|---|---|---|---|---|---|
| Linux, GSSAPI, `kinit` ticket | `true` | `LAB098\testuser` | KERBEROS | `0x74000004` | 1.2 | ECDHE-RSA-AES256-GCM-SHA384 | secp384r1 |
| Linux, GSSAPI, `kinit` ticket | `strict` | `LAB098\testuser` | KERBEROS | `0x08000000` | 1.3 | TLS_AES_256_GCM_SHA384 | secp384r1 |
| Windows, SSPI | `true` | `NT AUTHORITY\SYSTEM` | KERBEROS | `0x74000004` | 1.2 | ECDHE-RSA-AES256-GCM-SHA384 | secp384r1 |
| Windows, SSPI | `strict` | `NT AUTHORITY\SYSTEM` | KERBEROS | `0x08000000` | 1.3 | TLS_AES_256_GCM_SHA384 | secp384r1 |

- **So 2022 takes strict connections on Windows,** with TLS 1.3 and `tds/8.0` selected. On Linux it took none
  (E2).
- On Linux, under both modes: a scan, and a CTAS of 20,000 rows read back.
- **Strict without the CA:** refused, "certificate verification failed for dc1.lab098.test: unable to get
  local issuer certificate". **Strict without a ticket:** refused by GSSAPI, "No credentials were supplied".

## The acknowledged version (open question 9)

Neither Azure SQL Database nor 2022 on Windows acknowledged another version than TDS 8.0 to a strict login:
the Linux client's log (`duckdb_logs`) held no warning after either login, and a run with `MSSQL_DEBUG=3`,
which prints that warning, showed none.

## Not measured

- Managed Instance.
- A Fabric SQL analytics endpoint and a SQL database in Fabric: only a warehouse was tried.
- SSPI from another machine than the server's, and as a domain user.
- Kerberos under strict across a redirect with the login accepted; the test stack shows it up to the server's
  answer (R1-a, R1-c).
