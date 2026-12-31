---
title: Connections & Authentication
sidebar_position: 1
---

# Connection Configuration

There are three ways to tell `ATTACH` where and how to connect, and they
compose:

1. **ADO.NET connection string** — the familiar `Server=...;Database=...` form
2. **URI** — `mssql://user:pass@host:port/db?...`
3. **DuckDB secret** — credentials stored once, referenced by name

Values are resolved with a fixed precedence: **ATTACH options override
connection-string / URI values, which override secret values.** So a secret
can carry the credentials while an individual `ATTACH` overrides, say, the
filters or the application name.

### Using Connection Strings (ADO.NET style)

```sql
-- The basics: host, port, database, SQL authentication, TLS on
ATTACH 'Server=localhost,1433;Database=AdventureWorks;User Id=sa;Password=...;Encrypt=yes;TrustServerCertificate=yes'
    AS mssql (TYPE mssql);

-- Named instance: the port is resolved through SQL Server Browser (UDP 1434)
ATTACH 'Server=myhost\SQLEXPRESS;Database=mydb;User Id=app;Password=...'
    AS db (TYPE mssql);

-- Integrated authentication (Kerberos on POSIX, SSPI on Windows)
ATTACH 'Server=sql.corp.example.com;Database=Sales;Trusted_Connection=yes'
    AS sales (TYPE mssql);

-- Identify the client to the server (visible in sys.dm_exec_sessions)
ATTACH 'Server=host;Database=db;User Id=u;Password=p;Application Name=nightly-etl'
    AS etl (TYPE mssql);
```

`Server=host` defaults the port to 1433; `Server=host,port` sets it
explicitly. Keys are case-insensitive and accept the usual ADO.NET aliases
(full table below).

### Using URIs

```sql
ATTACH 'mssql://user:password@host:1433/database?encrypt=true'
    AS db (TYPE mssql);
```

Structure: `mssql://[user[:password]@]host[:port]/database[?param=value&...]`.
User and password are URL-decoded, so special characters go in %-encoded.
Recognized query parameters:

| Parameter | Values | Description |
|---|---|---|
| `encrypt` (also `ssl`, `use_ssl`) | `true`/`false`/`strict` | TLS (default: true). `strict` is TDS 8.0, see [Strict encryption](#strict-encryption-tds-80) |
| `trustservercertificate` | `true`/`false` | Accept the server certificate without verifying it (default: `false`, verify) |
| `hostnameincertificate` (also `host_name_in_certificate`) | host name | Name the certificate must carry, when it differs from the host connected to |
| `servercertificate` (also `server_certificate`) | file path | The one certificate the server may present, see [Pinning the server's certificate](#pinning-the-servers-certificate) |
| `tlskeyexchange` (also `tls_key_exchange`) | `any`/`pq`/a colon-separated group list | The TLS key exchange policy, see [Post-quantum key exchange](#post-quantum-key-exchange) |
| `catalog` | `true`/`false` | Catalog integration (default: true) |
| `schema_filter` / `table_filter` | regex | Limit visible schemas / tables |
| `datetime2_7_as` | `timestamp_ns`/`timestamp` | The type a `datetime2(7)` column is read as -- see [Types](../reading/types.md#datetime-types) |
| `applicationname` | string | LOGIN7 `program_name` (spaceless form in URIs) |

### Using Secrets

Create a secret to store connection credentials securely:

```sql
CREATE SECRET secret_name (
    TYPE mssql,
    host 'hostname',
    port 1433,
    database 'database_name',
    user 'username',
    password 'password',
    use_encrypt true  -- TLS enabled by default
);
```

#### Secret Fields

| Field         | Type    | Required | Description                          |
| ------------- | ------- | -------- | ------------------------------------ |
| `host`        | VARCHAR | Yes      | SQL Server hostname or IP address    |
| `port`        | INTEGER | Yes      | TCP port (1-65535, default: 1433)    |
| `database`    | VARCHAR | Yes      | Database name                        |
| `user`        | VARCHAR | Yes\*    | SQL Server username (\*not required for `authenticator='krb5'` ccache mode or Azure AD) |
| `password`    | VARCHAR | Yes\*    | Password (hidden in `duckdb_secrets()`; required only for SQL auth + Kerberos raw mode) |
| `use_encrypt` | BOOLEAN | No       | Enable TLS encryption (default: true) |
| `encrypt`     | VARCHAR | No       | `'false'`, `'true'` or `'strict'` (TDS 8.0, see [Strict encryption](#strict-encryption-tds-80)). The only way to ask for strict from a secret. Decides over `use_encrypt` when given; the two contradicting each other is refused at `CREATE SECRET` |
| `trust_server_certificate` | BOOLEAN | No | Accept the server certificate without verifying it (default: false, verify) |
| `host_name_in_certificate` | VARCHAR | No | Name the certificate must carry, when it differs from `host` |
| `server_certificate` | VARCHAR | No | Path of a file holding the one certificate the server may present; see [Pinning the server's certificate](#pinning-the-servers-certificate) |
| `tls_key_exchange` | VARCHAR | No | `'any'` (default), `'pq'` (needs `encrypt 'strict'`) or a key exchange group list; see [Post-quantum key exchange](#post-quantum-key-exchange) |
| `catalog`     | BOOLEAN | No       | Enable catalog integration (default: true). Set to false for serverless/restricted databases that don't support catalog queries |
| `schema_filter` | VARCHAR | No     | Regex pattern to filter visible schemas (case-insensitive partial match) |
| `table_filter`  | VARCHAR | No     | Regex pattern to filter visible tables/views (case-insensitive partial match) |
| `datetime2_7_as` | VARCHAR | No    | `'timestamp_ns'` (default) or `'timestamp'`: the type a `datetime2(7)` column is read as -- see [Types](../reading/types.md#datetime-types) |
| `azure_secret`  | VARCHAR | No     | Name of an Azure secret (DuckDB Azure extension) for Azure AD auth — see [AZURE.md](./azure.md) |
| `access_token`  | VARCHAR | No     | Pre-acquired Azure AD JWT (hidden in `duckdb_secrets()`) — see [AZURE.md](./azure.md) |
| `authenticator` | VARCHAR | No     | `krb5` (POSIX) or `winsspi` (Windows SSPI) — Kerberos / SSPI integrated auth, see [Kerberos.md](./kerberos.md) |
| `krb5_configfile`    | VARCHAR | No | Per-secret `/etc/krb5.conf` override (Linux only) |
| `krb5_keytabfile`    | VARCHAR | No | Path to a keytab — selects keytab credential mode (Linux only) |
| `krb5_credcachefile` | VARCHAR | No | ccache path override (Linux only) |
| `krb5_realm`         | VARCHAR | No | AD realm (UPPERCASE) — required for keytab and raw modes |
| `service_principal_name` | VARCHAR | No | SPN override, e.g. `MSSQLSvc/sqlhost.example.com:1433` |
| `application_name`   | VARCHAR | No | LOGIN7 `program_name` propagated to SQL Server (visible via `APP_NAME()` / `sys.dm_exec_sessions.program_name`). Empty → `"DuckDB MSSQL Extension"` default. Clamped client-side to 128 UTF-16 code units. Fallback secret key: `applicationname`. |

Attach using the secret:

```sql
ATTACH '' AS context_name (TYPE mssql, SECRET secret_name);
```

### Connection String Key Aliases (case-insensitive)

| Key                         | Aliases                              |
| --------------------------- | ------------------------------------ |
| `Server`                    | `Data Source`                        |
| `Database`                  | `Initial Catalog`                    |
| `User Id`                   | `Uid`, `User`                        |
| `Password`                  | `Pwd`                                |
| `Encrypt`                   | `Use Encryption for Data`            |
| `TrustServerCertificate`    | (no alias; see TLS/SSL Configuration) |
| `HostNameInCertificate`     | `HostnameInCertificate` (ODBC spelling), `Host Name In Certificate` (SqlClient) |
| `ServerCertificate`         | `Server Certificate` (SqlClient) |
| `TlsKeyExchange`            | `TLS Key Exchange` |
| `Trusted_Connection`        | `Trusted Connection`, `TrustedConnection` (yes/true/SSPI/1 -> Kerberos on POSIX, SSPI on Windows; see [Kerberos.md](./kerberos.md)) |
| `Integrated Security`       | `IntegratedSecurity`, `Integrated_Security` (same resolution as `Trusted_Connection`) |
| `authenticator`             | `krb5` or `winsspi` (see [Kerberos.md](./kerberos.md)) |
| `krb5-keytabfile`           | `krb5_keytabfile` (path to keytab; selects keytab mode, Linux only) |
| `krb5-configfile`           | `krb5_configfile` (per-connection `/etc/krb5.conf` override, Linux only) |
| `krb5-credcachefile`        | `krb5_credcachefile` (ccache path override, Linux only) |
| `krb5-realm`                | `krb5_realm` (AD realm, UPPERCASE) |
| `service_principal_name`    | `service-principal-name`, `serviceprincipalname` (SPN override) |
| `Application Name`          | `ApplicationName`, `App Name`, `application_name` (LOGIN7 `program_name`; visible as `APP_NAME()`. URI query form: `applicationname`. Empty → `"DuckDB MSSQL Extension"`. Clamped to 128 UTF-16 code units.) |

### Integrated Authentication (Kerberos / SSPI)

POSIX users with an Active-Directory-joined SQL Server can authenticate via
Kerberos after running `kinit`. The simplest form (pyodbc-compatible alias):

```sql
ATTACH 'Server=sqlhost.corp.example.com;Database=YourDB;Trusted_Connection=yes;Encrypt=yes'
    AS db (TYPE mssql);
```

Or the explicit `microsoft/go-mssqldb` form:

```sql
ATTACH 'Server=sqlhost.corp.example.com;Database=YourDB;authenticator=krb5;Encrypt=yes'
    AS db (TYPE mssql);
```

Three credential modes are supported on POSIX:

- **Credential cache** (default) — uses a `kinit` ticket. Works on Linux and macOS.
- **Keytab** — `krb5-keytabfile=/path` + `User Id=svc@REALM`. Linux only.
- **Raw credentials** — username + password + realm via `CREATE SECRET` only (not connection string, to keep cleartext out of logs). Linux only.

On Windows, **SSPI** (`authenticator=winsspi` or `Trusted_Connection=yes`) authenticates with the current Windows logon session via `secur32.dll`'s Negotiate package — no `kinit` needed. The connection-string surface is identical to POSIX; `Trusted_Connection=yes` / `Integrated Security=SSPI` resolve to `winsspi` automatically on Windows hosts.

See [Kerberos.md](./kerberos.md) for prerequisites, full connection-string
reference, the bundled docker-compose test stack (no real AD required),
troubleshooting (including WSL2 specifics), and SPN verification.

### TLS/SSL Configuration

Five options. `Encrypt`, `TrustServerCertificate` and `HostNameInCertificate` have the meanings and
defaults of the Microsoft drivers (ODBC 18, `Microsoft.Data.SqlClient` 4.0, JDBC 10.2, `go-mssqldb`),
except where the table says otherwise; `ServerCertificate` is SqlClient 5.1's; `TlsKeyExchange` is this
extension's own:

| ADO.NET key / URI parameter / secret field | Default | Meaning |
|---|---|---|
| `Encrypt` / `encrypt` / `encrypt` (or the boolean `use_encrypt`) | `true` | `true` (also `yes`, `1`, `mandatory`): encrypt the session, TDS 7.4. `strict`: TDS 8.0, TLS before anything else is sent; see [Strict encryption](#strict-encryption-tds-80). `false` (also `no`, `0`): no TLS at all, the login packet included; `TrustServerCertificate` and `HostNameInCertificate` are then ignored, and `TlsKeyExchange` and `ServerCertificate` are refused. `optional` is refused: the Microsoft drivers' `Optional` still encrypts the login, and this extension's `false` does not. Any other value, an empty one, `on` and `off` included, is refused with the accepted words named; a typo no longer connects as `true`. |
| `TrustServerCertificate` / `trustservercertificate` / `trust_server_certificate` | `false` | `false`: the server's certificate chain must validate against the platform trust store, and its subject must match the host connected to. `true`: any certificate is accepted; the channel is still encrypted, what is given up is knowing who is at the other end. In a connection string or URI the value is `yes` / `no` (also `true` / `false`, `1` / `0`); any other value is refused. `true` is refused beside `Encrypt=Strict`, which always verifies, and beside `ServerCertificate`. |
| `TlsKeyExchange` / `tlskeyexchange` / `tls_key_exchange` | `any` | The TLS key exchange. `any`: what the server and OpenSSL agree on. `pq`: a post-quantum key exchange or no connection (needs `Encrypt=Strict`), see [Post-quantum key exchange](#post-quantum-key-exchange). A colon-separated list of group names (`x25519:secp384r1`): only these are offered, and the connection is made only on one of them. It is for a network device that drops a large TLS hello; unlike `pq` it does not require TLS 1.3. Refused with `Encrypt=false`. |
| `ServerCertificate` / `servercertificate` / `server_certificate` | none | An absolute path to a file (PEM, or DER / `.cer`) holding the one certificate the server may present, and nothing else. In a connection string also `Server Certificate`, as SqlClient spells it. The path must be absolute, the file a regular file of at most 1 MiB holding exactly one certificate, and it is read once, at ATTACH. It replaces the chain, name and date checks; see [Pinning the server's certificate](#pinning-the-servers-certificate). Refused with `Encrypt=false` and with `TrustServerCertificate=true`. |
| `HostNameInCertificate` / `hostnameincertificate` / `host_name_in_certificate` | the host connected to | The name the certificate must carry when it differs from the address you connect to: an IP, an SSH tunnel to `localhost`, an alias the certificate was not issued for. After a login-time routing hop (Azure SQL redirect, Fabric) the routed host is checked, unless this is set, in which case it applies to every hop. When set, it is also the name sent to the server in the TLS handshake (SNI), so a proxy that routes by server name sees the server's name and not `localhost` or an address; only a DNS host name is ever sent as a server name: an IP address, a wildcard pattern (`*.example.com`) or a name that is not plain ASCII given here is not sent, and the host you connect to is used instead when it is a name. When you connect to an IP address and give no usable name here, no server name is sent at all. |

```sql
-- Production: encrypted and verified (both are the defaults)
ATTACH 'Server=sql.example.com,1433;Database=Sales;User Id=app;Password=...' AS db (TYPE mssql);

-- Through an SSH tunnel: the certificate says sql.example.com, the socket says localhost
ATTACH 'Server=localhost,14330;Database=Sales;User Id=app;Password=...;HostNameInCertificate=sql.example.com' AS db (TYPE mssql);

-- A self-signed certificate (docker, an on-prem instance with none installed)
ATTACH 'Server=localhost,1433;Database=master;User Id=sa;Password=...;TrustServerCertificate=yes' AS db (TYPE mssql);

-- URI and secret spellings
ATTACH 'mssql://app:...@localhost:14330/Sales?hostnameincertificate=sql.example.com' AS db (TYPE mssql);
CREATE SECRET dev (TYPE mssql, host 'localhost', port 1433, database 'master', user 'sa', password '...',
                   trust_server_certificate true);
```

#### Self-signed certificates

Every SQL Server without an installed certificate, the docker image included,
runs on a self-generated one. The default rejects it and says so:

```text
TLS handshake failed: certificate verification failed for localhost: self-signed certificate. Set TrustServerCertificate=yes to accept this server's certificate without verification, or HostNameInCertificate=<name> if the certificate is valid but issued for a different name
```

Add `TrustServerCertificate=yes`, which is what `sqlcmd -C` does. The reason in
the message is OpenSSL's own (`self-signed certificate`, `unable to get local
issuer certificate`, `hostname mismatch`, `certificate has expired`), so it can
be searched for.

Not with Kerberos or SSPI: without the check, somebody on the network path can
pass your login on ([why](./kerberos.md#security-notes)). Install a certificate
on the server and [name it](#pinning-the-servers-certificate) instead.

#### Strict encryption (TDS 8.0)

`Encrypt=Strict` starts TLS before any other byte is sent, as HTTPS does, where `Encrypt=true` first
exchanges a cleartext PRELOGIN and then runs the TLS handshake inside TDS packets. It needs SQL Server 2022
or later (Azure SQL Database, Azure SQL Managed Instance), and it is the only way to reach a server set to
**Force Strict Encryption**.

```sql
ATTACH 'Server=sql.example.com,1433;Database=Sales;User Id=app;Password=...;Encrypt=Strict' AS db (TYPE mssql);
ATTACH 'mssql://app:...@sql.example.com:1433/Sales?encrypt=strict' AS db (TYPE mssql);
CREATE SECRET prod (TYPE mssql, host 'sql.example.com', port 1433, database 'Sales', user 'app', password '...',
                    encrypt 'strict');
```

What it asks of the server and of you:

- **A certificate configured on the server.** SQL Server refuses a strict connection on the certificate it
  generates at startup (its errorlog says 17821). On Linux set `network.tlscert` and `network.tlskey` in
  `mssql.conf`; on Windows install a certificate in the computer's store.
- **The certificate is always verified.** `TrustServerCertificate=true` beside `Encrypt=Strict` is an
  error. For a private CA, put it in the system's trust store or name it in `SSL_CERT_FILE`;
  `HostNameInCertificate` works as above. For a certificate with no CA at all, give the certificate
  itself in [`ServerCertificate`](#pinning-the-servers-certificate).
- **No fallback.** A strict connection that fails is not retried with `Encrypt=true`: anyone on the
  network path could force that retry.

What you see when it cannot work:

| Message | Cause |
|---|---|
| `the server did not answer a TLS handshake …` | An older server takes the TLS hello for a TDS packet and waits; or something on the network path dropped the handshake. The attempt costs the whole connection timeout. Before falling back to `Encrypt=true`, check which it is: the server's version, and whether a TLS-first connection reaches it at all. |
| `the server closed the connection before a TLS handshake` | Either an older server, or a 2022+ server with no certificate configured for strict connections. |
| `Connection closed by server. If the server accepts only strict connections (TDS 8.0), use Encrypt=Strict` | You used `Encrypt=true` or `false` against a server with Force Strict Encryption on. |

Which servers: SQL Server 2025 on Linux, SQL Server 2022 on Windows, Azure SQL Database and a Microsoft Fabric
warehouse are tested. SQL Server 2022 on Linux did not accept a strict connection in any configuration we
tried; Managed Instance is not yet tested with this extension. SQL Server 2017 and 2019 have no TDS 8.0.

Which logins: SQL authentication is tested against a server, a login-time redirect too (against a test
gateway). Azure AD authentication is tested against Azure SQL Database and Fabric, across their redirects. Kerberos is
tested against SQL Server 2022 in a domain, from Linux and, on the server's own machine, from Windows
(SSPI); a redirect is followed with a certificate and a ticket for each host (tested against a test gateway,
up to the server's answer). All of them go through the same code as SQL authentication.

Strict is not the same as TLS 1.3: a server may still agree on TLS 1.2. `mssql_pool_stats()`
shows what a catalog's connections negotiated (`tls_version`, `tls_cipher`, `tls_key_exchange`), and with
`MSSQL_DEBUG=1` the handshake line also shows the ALPN protocol the server selected.

#### Post-quantum key exchange

The extension brings its own OpenSSL (3.5 or later) on every platform and offers the hybrid group
`X25519MLKEM768` in every TLS 1.3 handshake. Whether a connection uses it is the server's side:

- Under `Encrypt=true` SQL Server answers with TLS 1.2, which has no post-quantum group. This is so for
  2017 to 2025, whatever the server allows.
- Under `Encrypt=Strict` SQL Server 2025 reaches TLS 1.3, and agrees on `X25519MLKEM768` once the TLS
  library under it has ML-KEM: on Linux OpenSSL 3.5 or later (no SQL Server image ships it today; 2025's
  has 3.0), on Windows the TLS hybrid key exchange Microsoft shipped in July 2026: Windows Server 2025
  from KB5099536 (OS build 26100.33158), Windows 11 24H2 / 25H2 from KB5089573 and 26H1 from KB5095091
  [[1]](#post-quantum-references). Windows names the groups `X25519_MLKEM768`, `SecP256r1_MLKEM768` and
  `SecP384r1_MLKEM1024`; they are the groups OpenSSL calls `X25519MLKEM768`, `SecP256r1MLKEM768` and
  `SecP384r1MLKEM1024`. An administrator enables them like any other TLS curve (Group Policy, MDM, the
  TLS PowerShell cmdlets); the post does not say they are on by default. Not measured with this
  extension: a SQL Server on Windows agreeing on one of them is still to be run.
- "OpenSSL's defaults" can be changed by the machine. The extension's OpenSSL reads `/etc/ssl/openssl.cnf`
  (or the file `OPENSSL_CONF` names), and a `Groups` line under `system_default` there changes which groups
  it offers. On RHEL, its rebuilds and Fedora that file is a link to `/etc/pki/tls/openssl.cnf`, which
  includes the system's crypto-policy, so the policy decides. **RHEL 9's default policy lists no ML-KEM
  group** (9.9, December 2026), so there a strict connection offers none and stays classical; AlmaLinux
  10's and Fedora's defaults list `X25519MLKEM768` first. `TlsKeyExchange` overrides the file:
  `TlsKeyExchange=pq` (or a list) offers its groups whatever the policy says. Measured with the Linux
  build against a server that accepts `X25519MLKEM768` only: AlmaLinux 10 and Fedora connected on it;
  RHEL 9's `Groups` line, written into AlmaLinux 10's policy (the CI build's DuckDB CLI needs glibc 2.35,
  RHEL 9 has 2.34), made the handshake fail, and `pq` connected under it.
- The Schannel settings on the **client** machine (`Enable-TlsEccCurve`) do nothing for this extension.
- For a server that cannot do this (2017, 2019), the traffic can only be protected from outside TDS: a
  tunnel whose own key exchange is post-quantum, or an upgrade.

**Requiring it.** By default a connection uses the best key exchange the server has, which today is
usually a classical one. `TlsKeyExchange=pq` turns that into a rule: the connection is made on a
post-quantum key exchange or not at all.

```sql
ATTACH 'Server=sql.example.com,1433;Database=Sales;User Id=app;Password=...;Encrypt=Strict;TlsKeyExchange=pq' AS db (TYPE mssql);
CREATE SECRET prod (TYPE mssql, host 'sql.example.com', port 1433, database 'Sales', user 'app', password '...',
                    encrypt 'strict', tls_key_exchange 'pq');

SELECT tls_version, tls_key_exchange FROM mssql_pool_stats('db');   -- TLSv1.3, X25519MLKEM768
```

- It offers only the hybrid and pure ML-KEM groups (`X25519MLKEM768`, `SecP256r1MLKEM768`,
  `SecP384r1MLKEM1024`, `MLKEM768`, `MLKEM1024`), accepts nothing below TLS 1.3, and checks the group the
  handshake agreed on before the login is sent. All three matter: offering only those groups does not by
  itself stop a TLS 1.2 handshake, which can use a key exchange that names no group.
- It needs `Encrypt=Strict` and is refused without it when the options are read, because SQL Server answers
  `Encrypt=true` with TLS 1.2.
- Against a server without such a group the handshake fails, before any credential is sent, with
  `TLS handshake failed under TlsKeyExchange=pq: … The server agreed to no post-quantum key exchange`.
- It covers the SQL session. The Azure AD token request is a separate HTTPS connection to Microsoft's
  endpoint and is not subject to it; that endpoint agreed on a classical group (`secp384r1`) when measured
  in December 2026. With a **service principal** that request carries the client secret, a long-lived
  credential, so `pq` does not protect it against a recording decrypted later: rotate the secret, or use a
  flow that sends none (Azure CLI, device code).
- A build of the extension against an OpenSSL older than 3.5 (not the released binaries) has no ML-KEM
  and refuses `pq` with `were not accepted by this build's OpenSSL`.

**Taking stock.** Microsoft's guidance on a cryptographic inventory [[2]](#post-quantum-references) asks
what protocol versions and algorithms your connections actually use, collected from code, runtime,
network and storage. For the connections this extension makes, `mssql_pool_stats()` is the runtime
answer, per attached database:

```sql
SELECT db, tls_version, tls_cipher, tls_key_exchange FROM mssql_pool_stats();
```

`TLSv1.2` there means no post-quantum key exchange is possible on that connection; a `tls_key_exchange`
without `MLKEM` in it is a classical one. The row is the pool's last successful login, not every
connection in it.

##### Post-quantum references

1. Microsoft Security Community Blog, [New Windows Features to Secure Today's Data in a Post-Quantum
   World](https://techcommunity.microsoft.com/blog/microsoft-security-blog/new-windows-features-to-secure-today%E2%80%99s-data-in-a-post-quantum-world/4523370) (2 June 2026, updated 14 July 2026): TLS hybrid key exchange with ML-KEM groups in
   Windows, the updates that carry it, and how it is configured.
2. Microsoft Security Blog, [Building your cryptographic inventory: A customer strategy for cryptographic
   posture management](https://www.microsoft.com/en-us/security/blog/2026/04/16/building-your-cryptographic-inventory-a-customer-strategy-for-cryptographic-posture-management/) (16 April 2026): what to inventory and from where, before migrating.
3. Alfred Menezes (University of Waterloo), [A Gentle Introduction to Lattice-Based
   Cryptography](https://cryptography101.ca/latticecrypto) (lecture notes, version 3.7, 7 December 2026): what ML-KEM is and why it is
   believed hard to break. ML-KEM (Kyber) is the post-quantum half of `X25519MLKEM768`; the notes build up
   to it from lattices, the SIS and LWE problems and their module forms, and also cover ML-DSA
   (Dilithium), FN-DSA (Falcon) and FrodoKEM. Written for senior undergraduates; background reading,
   nothing in it is needed to use the options above.

#### Pinning the server's certificate

`ServerCertificate` names a file with the server's own certificate, and the connection is made only if the
server presents exactly that certificate. It is the way to a server whose certificate has no CA you can
trust -- a self-signed one on an internal host -- without giving up knowing who is at the other end, which
`TrustServerCertificate=yes` does. Under `Encrypt=Strict`, where `TrustServerCertificate` is refused, it is
the only way to such a server.

```sql
-- Take the certificate from the server once, over a channel you trust (its administrator, the file it was
-- installed from), then:
ATTACH 'Server=internal-sql-07,1433;Database=Sales;User Id=app;Password=...;Encrypt=Strict;ServerCertificate=/etc/mssql/internal-sql-07.pem' AS db (TYPE mssql);
CREATE SECRET internal (TYPE mssql, host 'internal-sql-07', port 1433, database 'Sales', user 'app', password '...',
                        encrypt 'strict', server_certificate '/etc/mssql/internal-sql-07.pem');
```

- **What is checked:** the certificate the server sends is compared with the file's, byte for byte, before the
  login is sent. The chain to a CA and the name in the certificate are not checked, so `HostNameInCertificate`
  has no effect beside it and the certificate may be issued for any name.
- **Its dates are not checked either.** A pinned certificate that has expired, or is not valid yet, is
  accepted: the file says which certificate to accept, and that is the whole check (SqlClient's
  `ServerCertificate` does the same). Replace the certificate on the server, and the file, before you rely
  on its dates.
- **The file:** an absolute path (a relative one, and `~`, are refused: a stored secret is read in every
  session, from whatever directory that session runs in), holding the server's own certificate alone. A
  file of several PEM blocks, such as a bundle with the CA first, a chain, or a certificate with its private
  key, is refused; so is one that cannot be read, with the system's reason.
- **When the file is read:** once, at `ATTACH`. Later connections of that catalog compare against what was
  read then; replacing the file takes effect at the next `ATTACH`. A secret stores the path, not the
  certificate.
- **When the server's certificate is replaced** every new connection fails until the file holds the new one:
  `the server's certificate is not the one in ServerCertificate (…): the server presented SHA-256 …, the file
  holds SHA-256 …`. The two fingerprints are what `openssl x509 -noout -fingerprint -sha256` prints, less
  the colons.
  Put the new certificate in the file **and `ATTACH` again**: the file is read once.
- **Do not pin SQL Server's self-generated certificate.** A server with no certificate configured makes
  one at every start of the service (the one `Encrypt=true` meets by default), so a pin on it breaks at the
  next restart. Configure a certificate on the server first, then pin that.
- **After a login-time redirect** (Azure SQL, Fabric) the routed server must present the same certificate,
  which it normally does not. Pinning is for a server you connect to directly.
- It works with `Encrypt=true` as well, and beside `TlsKeyExchange`.

#### Where the trusted roots come from

The platform's store, as for the Azure AD token request: on Windows
the `ROOT` and `CA` system stores; on macOS the keychain trust settings plus
OpenSSL's default paths; on Linux OpenSSL's default paths (`/etc/ssl/certs`,
package `ca-certificates`) and the distribution's CA bundle file, the first of
those Go reads (`/etc/ssl/certs/ca-certificates.crt`,
`/etc/pki/tls/certs/ca-bundle.crt`, `/etc/ssl/ca-bundle.pem`,
`/etc/pki/tls/cacert.pem`, `/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem`,
`/etc/ssl/cert.pem`), so Azure Linux and the RHEL family, which keep no
hashed links there, verify too. `SSL_CERT_FILE` / `SSL_CERT_DIR` override the
paths on every platform (no bundle is looked for then). A private CA goes into the platform store or into
`SSL_CERT_FILE`; there is no per-connection CA-file option.

On Windows a self-signed certificate that is only in the `CA` store (intermediate certificates) is not a root,
as for Windows itself. Move it to `ROOT`, or bring back the earlier behaviour with
`SET GLOBAL mssql_windows_roots_only = false` before `ATTACH`.

What the platform distrusts is refused, wherever the certificate comes from (the server and `SSL_CERT_FILE`
included). The error is `certificate rejected`, or, for a root that only the platform's store has, that of an
unknown issuer (`unable to get local issuer certificate`): on Windows the `Disallowed` store and certificates disabled for server
authentication or for what they issue after a date, on macOS "Never Trust" for SSL. A self-signed
certificate that macOS trusts for one host name is trusted for that host only. Not read: Microsoft's
automatic list of disallowed certificates, what Apple blocks inside macOS, macOS settings for one
application, and a Windows `ROOT` or `CA` store that does not open; if `Disallowed` does not open, a
connection to SQL Server trusts none of the platform's certificates. A rule is about one certificate: the same authority with a
reissued certificate needs its own. On macOS "Never Trust" wins over any other setting of the same certificate.
With `TrustServerCertificate=true` or `ServerCertificate` none of this is checked.

The platform's store is read once per process, so restart the process after a change to it. The Azure AD
token request on macOS does not check this distrust yet; on Windows it does, and the system itself checks its
certificates too.

> **Changed in spec 074**: `TrustServerCertificate` used to be an alias of
> `Encrypt` and nothing verified the server certificate. It is now its own
> option, `false` by default. A connection string that reached a self-signed
> server without it needs `TrustServerCertificate=yes` added.

### Catalog-Free Mode

For serverless databases (like Azure SQL Serverless) or databases with restricted permissions where catalog queries fail, disable catalog integration:

#### Using Secret

```sql
CREATE SECRET serverless_db (
    TYPE mssql,
    host 'myserver.database.windows.net',
    port 1433,
    database 'mydb',
    user 'sa',
    password 'Password123',
    catalog false  -- Disable catalog integration
);

ATTACH '' AS serverless (TYPE mssql, SECRET serverless_db);
```

#### Using Connection String

```sql
ATTACH 'Server=myserver.database.windows.net,1433;Database=mydb;User Id=sa;Password=Password123;Catalog=false'
    AS serverless (TYPE mssql);
```

With catalog disabled:
- `mssql_scan()` and `mssql_exec()` work normally for raw SQL queries
- Schema browsing via `duckdb_schemas()`, `duckdb_tables()` is not available
- Three-part naming (`db.schema.table`) is not available
- Use `mssql_scan()` for all queries instead

### Catalog Filters

For large databases with thousands of schemas or tables, you can filter which objects are visible to DuckDB using regex patterns. This significantly reduces metadata loading time and memory usage.

#### Using Secret

```sql
CREATE SECRET erp_db (
    TYPE mssql,
    host 'erp-server.example.com',
    port 1433,
    database 'ERP',
    user 'readonly',
    password 'Password123',
    schema_filter '^(dbo|sales|inventory)$',  -- Only these schemas
    table_filter '^(Order|Product|Customer)'   -- Tables starting with these prefixes
);

ATTACH '' AS erp (TYPE mssql, SECRET erp_db);
```

#### Using Connection String

```sql
ATTACH 'Server=erp-server,1433;Database=ERP;User Id=sa;Password=pass;SchemaFilter=^dbo$;TableFilter=^Order'
    AS erp (TYPE mssql);
```

#### Filter Behavior

- Filters use case-insensitive regex partial match (C++ `std::regex_search`)
- Use `^` and `$` anchors for exact matching: `^dbo$` matches only "dbo"
- Without anchors, `dbo` matches "dbo", "dbo_archive", "test_dbo", etc.
- Filters apply to catalog browsing, schema scans, and metadata loading
- On a database whose collation is case-insensitive and folds ASCII letters in `LIKE` -- SQL Server's
  default, and most languages' (measured on SQL Server 2022 and 2025) -- a simple filter also narrows what the
  server lists. On a case-sensitive or binary collation, a Turkish or Azeri one (`i` / `I`), or one with
  digraphs (Danish `aa`, Hungarian `cs`, Czech `ch`, Croatian `lj`, …), the server lists the whole catalog and
  the filter is applied on the client alone, so the match stays case-insensitive everywhere
- `mssql_scan()` and `mssql_exec()` bypass filters (raw SQL access)

### Connection Validation

The extension validates connections at ATTACH time, providing immediate feedback on configuration errors:

```sql
-- Invalid hostname - fails immediately with clear error
ATTACH 'Server=nonexistent.host,1433;Database=master;User Id=sa;Password=pass'
    AS db (TYPE mssql);
-- Error: MSSQL connection validation failed: Cannot resolve hostname 'nonexistent.host'

-- Invalid credentials - fails immediately
ATTACH 'Server=localhost,1433;Database=master;User Id=wrong;Password=wrong;TrustServerCertificate=yes'
    AS db (TYPE mssql);
-- Error: MSSQL connection validation failed: Authentication failed for user 'wrong'
```

This fail-fast behavior ensures that:

1. **No orphaned catalogs**: Failed ATTACH operations do not create catalog entries
2. **Clear error messages**: Connection errors are reported immediately with specific details
3. **Faster debugging**: Invalid configurations are caught at ATTACH time, not during first query
4. **Password never leaks**: error messages never include the password (audited)

**Opt out per-ATTACH** for container/orchestrator startup where the SQL Server may not yet be reachable:

```sql
ATTACH 'Server=...' AS db (TYPE mssql, lazy_validation true);
```

With `lazy_validation true`, ATTACH succeeds without the TCP+LOGIN7 round trip; the first query then pays the connection-establishment cost (pre-spec-047 behaviour). With an Azure secret that cannot prompt (`service_principal`, `access_token`, a `credential_chain` without `interactive`), ATTACH does not validate the token either: the catalog's first login acquires it. With the catalog enabled (the default) that is a query the ATTACH itself runs, so the ATTACH can wait for the token request (up to `mssql_connection_timeout`, at least 10 s; `cli` waits for `az` without a limit), but a failure there is silent: a wrong client secret is reported by the first query. A chain holding `interactive` still acquires its token at ATTACH. The eager-validation ceiling is bounded by `mssql_attach_validation_timeout` (default `0` inherits `mssql_connection_timeout`).

### External access (`enable_external_access`)

An MSSQL database is attached the way DuckDB attaches any database it reaches over the network. After `SET enable_external_access = false`, a new `ATTACH ... (TYPE mssql)` is refused by name, `lazy_validation` included. So are `mssql_azure_auth_test`, `mssql_azure_renew_token`, and `mssql_kerberos_auth_test(_secret)` / `mssql_winsspi_auth_test(_spn)` in builds with Kerberos / SSPI support; they ask Azure AD or a KDC for a token. (With external access disabled at startup, DuckDB does not load a loadable extension at all.)

```sql
SET enable_external_access = false;
ATTACH 'Server=...' AS db (TYPE mssql);
-- Permission Error: MSSQL: ATTACH of 'db' (TYPE mssql) is refused: it connects to SQL Server,
-- and external access is disabled (enable_external_access = false). ...
```

A database attached **before** external access was disabled stays usable. Its catalog, `mssql_scan`, `mssql_exec`, DML and CTAS keep working, and its pool keeps opening connections. For an Azure AD catalog that includes new tokens, acquired through the secret the ATTACH named and read again by that name, so replacing that secret changes how they are acquired. This is the same rule DuckDB applies to its own attached databases. The exception is `COPY … TO 'db.schema.table' (FORMAT 'bcp')`: DuckDB itself refuses it ("Cannot access file … disabled by configuration") before the extension sees it, because a COPY target is a path. `INSERT INTO db.schema.table SELECT …` takes the same `INSERT BULK` wire past `mssql_insert_bcp_threshold` rows. So the lock-down pattern is to attach what the session needs, then disable external access:

```sql
ATTACH 'Server=...' AS db (TYPE mssql);
SET enable_external_access = false;
SET lock_configuration = true;
```

### ATTACH Options Reference

In addition to options propagated from the secret / connection string, the following ATTACH options are accepted directly:

| Option              | Type    | Description                                                                  |
| ------------------- | ------- | ---------------------------------------------------------------------------- |
| `SECRET`            | VARCHAR | Name of an MSSQL secret holding connection parameters                        |
| `azure_secret`      | VARCHAR | Override / supply Azure secret name for Azure AD auth                        |
| `access_token`      | VARCHAR | Pre-acquired Azure AD JWT (see [AZURE.md](./azure.md))                         |
| `catalog`           | BOOLEAN | Enable catalog integration (default `true`)                                  |
| `schema_filter`     | VARCHAR | Override secret schema_filter for this ATTACH                                |
| `table_filter`      | VARCHAR | Override secret table_filter for this ATTACH                                 |
| `order_pushdown`    | BOOLEAN | Per-ATTACH ORDER BY pushdown override (overrides `mssql_order_pushdown` setting) |
| `remote_pushdown`   | BOOLEAN | Per-ATTACH remote pushdown, over `SET GLOBAL mssql_remote_pushdown`; a session's own `SET mssql_remote_pushdown` wins over it. `false` keeps DuckDB's string equality for GROUP BY / DISTINCT / joins — see [Remote Pushdown](../reading/queries.md#remote-pushdown-whole-statements) |
| `maxdop`            | BIGINT  | Per-ATTACH `mssql_maxdop`: `OPTION (MAXDOP n)` on the statements the extension writes for this database, over `SET GLOBAL mssql_maxdop`; a session's own `SET` wins over it. Sent only to SQL Server, Azure SQL Database, Managed Instance and a SQL database in Fabric (a WARNING otherwise: see `mssql_maxdop` in [Settings](../reference/settings.md)) |
| `client_transcode`  | BOOLEAN | Per-ATTACH `mssql_client_transcode` (overrides the setting): read code-page text as bytes and convert it on the client |
| `datetime2_7_as`    | VARCHAR | Per-ATTACH `mssql_datetime2_7_as` (overrides the setting, and the secret's / connection string's / URI's `datetime2_7_as`): `'timestamp_ns'` or `'timestamp'`, the type a `datetime2(7)` column is read as -- see [Types](../reading/types.md#datetime-types) |
| `geometry_as`       | VARCHAR | What the catalog's `geometry` / `geography` columns are read as: `'geometry'` (default: `GEOMETRY` / `GEOMETRY('OGC:CRS84')`), `'wkb'` (a `BLOB` of ISO WKB, curves included) or `'native'` (a `BLOB` of the stored bytes). An ATTACH option only: no setting, secret or connection-string key — see [Spatial Types](../reading/types.md#spatial-types) |
| `native_types`      | BOOLEAN | Per-ATTACH `mssql_catalog_native_types` (overrides the setting for this catalog): `false` reports bounded string columns as plain `VARCHAR` instead of `MSSQL_VARCHAR(n)` / `MSSQL_NVARCHAR(n)` |
| `lazy_validation`   | BOOLEAN | Skip the eager ATTACH-time credential check (default `false`)                |
| `min_connections`   | BIGINT  | Connections to open at ATTACH, their logins in parallel (overrides `mssql_min_connections`). Refused beside `lazy_validation true`. Fewer than asked is logged as a WARNING, not an error |
| `preload`           | BOOLEAN | Load the whole catalog's metadata at ATTACH, as `mssql_preload_catalog()` would (default `false`). Refused beside `lazy_validation true` or `catalog false`, and inside a transaction that has already used an MSSQL catalog |
| `skip_on_error`     | BOOLEAN | When the catalog's metadata cannot be read (the server out of reach, a lost connection, a failed metadata query), a listing of every catalog (`duckdb_tables()`, `SHOW ALL TABLES`, `information_schema`) goes on without this one and logs a WARNING, instead of failing (default `false`: the listing fails, naming `DETACH` and this option). `SHOW TABLES FROM`, `EXPORT DATABASE` and `COPY FROM DATABASE` of this catalog are listings too: with the option they list or copy what could be read. A query of one of its tables still fails with the server's error |
| `application_name`  | VARCHAR | Override LOGIN7 `program_name` for this ATTACH (also accepts `applicationname`) |

### Named Instances

`Server=host\instance` resolves the instance's dynamic TCP port through the
SQL Server Browser (UDP 1434) at ATTACH time:

```sql
ATTACH 'Server=myhost\SQLEXPRESS;Database=mydb;User Id=sa;Password=...' AS db (TYPE mssql);
```

A secret takes the instance in its `host`, with no `port`:

```sql
CREATE SECRET express (TYPE mssql, host 'myhost\SQLEXPRESS', database 'mydb', user 'sa', password '...');
ATTACH '' AS db (TYPE mssql, SECRET express);
```

**An explicit port wins over the instance name**, as in SqlClient: with `Server=myhost\SQLEXPRESS,1433`, or a
secret's `port` beside such a `host`, the Browser is not asked and the connection goes to that port (1433 is the
default instance, not `SQLEXPRESS`). The ATTACH logs a WARNING naming the instance and the port; leave the port out
to reach the instance by its name. Named-instance resolution is available since v0.2.2 (DuckDB 1.5.5 and later);
DuckDB 1.5.4 and older get mssql 0.2.1 or older from the community repository.

Only the port is taken from the Browser's answer; the connection goes to the host you named, and its certificate
and Kerberos SPN are checked against that name. If the instance runs on another host than its Browser, name that
host: `Server=host2,port`.

In environments that strip outbound UDP 1434, set
`mssql_named_instance_resolution = false` — a named instance then errors
instead of silently trying port 1433 — and connect with an explicit
`Server=host,port`. The Browser query timeout is
`mssql_browser_timeout_seconds` (default 3 s, one retry).
