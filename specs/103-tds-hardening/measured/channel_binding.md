# T061: channel bindings and SQL Server on Linux (research R9)

Measured 2026-12-30 on `test/kerberos/`'s KDC and SQL Server images, in a throwaway stack: SQL Server 2022
(16.0.4230.2) and 2025 CU8 (17.0.4075.5) on Linux, amd64 under emulation on an arm64 Mac.

## Result

1. **We found no way to turn Extended Protection on in SQL Server on Linux.** PR 7's server test needs a SQL Server on
   Windows.
2. **Which binding the server checks is not measured**: no Linux server can be made to check one. It stays open for the
   Windows server, and D14's `tls-server-end-point` is not confirmed (see below).

## The option on Linux

The engine has the code (`sys.messages` 19151 - 19153, 19205 - 19211, 26065), and its registry key reads
`ExtendedProtection = 0`. Nothing tried changes it:

| way | 2022 | 2025 |
|---|---|---|
| `mssql-conf list` | no such setting | no such setting |
| `mssql-conf set network.extendedprotection 2` | "is not supported" | not tried |
| `extendedprotection = 2` under `[network]` in `mssql.conf`, before the first start | the key stays 0 | not tried |
| `xp_instance_regwrite` / `xp_regwrite` as sysadmin | returns 1, the key stays 0 | returns 1, the key stays 0 |

Control: `forceencryption = 1` in the same `mssql.conf` did reach the registry (`ForceEncryption = 1`). The registry
writes of two other values (`BackupDirectory`, a new one) did not take effect either, so it is not this key alone.

[Microsoft's page on Extended Protection][ms] says it "is supported in Windows" and configures it with SQL Server
Configuration Manager; it says nothing of SQL Server on Linux.

Not tried: changing the registry inside the server's own packages. It would not be a server anybody runs.

## Logins with the option off

A small TDS client (TLS 1.2, SPNEGO / Kerberos) logged in to 2022 with no binding, a right `tls-unique`, a right
`tls-server-end-point`, and a wrong value of each. All five got the same answer, 18452, which is what this stack answers
every Kerberos login (it is not joined to a domain). So on 2022 the binding did not change this refusal; it does
not show whether the server looks at the binding. A login that is accepted was not measured: the stack has none.

## What the clients send (read 2026-12-31)

Read in their source, not measured here. Every client that implements Extended Protection against SQL Server sends
`tls-unique` over TLS 1.2, under TDS 7.x and TDS 8.0 alike, and none sends a binding that works over TLS 1.3.

| client | binding | TLS 1.3 | over |
|---|---|---|---|
| [go-mssqldb][go] (#295, merged 2025-11-01; opt-in: `epa enabled` / `MSSQL_USE_EPA`) | `tls-unique` (`integratedauth/channel_binding.go`, `GenerateCBTFromTLSConnState`) | none: `case tls.VersionTLS13: // We don't support generating Channel Bindings from TLS 1.3 yet` | NTLM (`MsvAvChannelBindings`), SSPI (`SEC_CHANNEL_BINDINGS`); not Kerberos (gokrb5), an unticked TODO |
| [mssql-jdbc][jdbc] (#2977, merged 2026-06-30) | `tls-unique` (`IOBuffer.createChannelBindingInfo`, the JDK's `getTlsUnique…FinishedVerifyData`) | none: "The latest TLS version used for channel bindings ... is TLS 1.2" ([wiki][jdbcw]) | Kerberos (`GSSContext.setChannelBinding`), NTLM |
| [impacket][imp] (`tds.py`) | `tls-unique` | caps strict encryption at TLS 1.2 when binding: "EPA channel binding requires tls-unique, which TLS 1.3 removed (RFC 8446), SQL Server's SChannel does not appear to accept tls-server-end-point as a substitute" | NTLM |
| Microsoft.Data.SqlClient | native SNI on Windows takes "the Channel Bindings from the SSL context" (closed source: which attribute is not shown) | -- | Windows only; the managed SNI (Linux, macOS) binds nothing ([ms]: "The only drivers that support Extended Protection are Windows-based") |

- **Measured elsewhere:** [autheris#230][au] logged in with the real `tls-unique` (impacket) and was refused, 18452,
  with 16 zero bytes. Its claim that TDS 8.0 on TLS 1.3 takes `tls-server-end-point` is marked untested. The
  [SensePost write-up][sp] saw the token change from login to login, which a certificate hash cannot.
- **Not found:** what SQL Server takes over TLS 1.3, what Schannel's `SECPKG_ATTR_UNIQUE_BINDINGS` returns on a TLS 1.3
  context, and any client binding over Kerberos to SQL Server but mssql-jdbc's.
- **The format** (RFC 5929, RFC 5056): the application data is `tls-unique:` followed by the first Finished message of
  the latest handshake, 12 bytes under TLS 1.2 (the client's on a full handshake, the server's on a resumed one). GSSAPI
  takes it in a `gss_channel_bindings_struct` with both address types `GSS_C_AF_UNSPEC`; SSPI in a
  `SEC_CHANNEL_BINDINGS` whose header is 32 bytes (address types and lengths 0, offsets 32, the data's length, its
  offset 32). NTLM carries the MD5 of that struct as `MsvAvChannelBindings`.

## What PR 7 has to settle first

- **TLS 1.3.** On a SQL Server on Windows with `Required` and Force Encryption, under TDS 8.0 on TLS 1.3: `tls-exporter`
  (RFC 9266: label `EXPORTER-Channel-Binding`, empty context, 32 bytes), then `tls-server-end-point`, then a TLS 1.3
  Finished passed as `tls-unique`. The server log tells the cases apart: 19206 "do not match", 19207 "are missing or do
  not match". Until then D14 sends nothing over TLS 1.3.
- **TLS 1.2, confirmed:** `tls-unique` for Kerberos and for SSPI, under TDS 7.4 and TDS 8.0.
- Planned as part of a run on Windows like spec 096's Azure lab (T062).

[go]: https://github.com/microsoft/go-mssqldb/pull/295
[jdbc]: https://github.com/microsoft/mssql-jdbc/pull/2977
[jdbcw]: https://github.com/microsoft/mssql-jdbc/wiki/Channel-Binding-Feature-Summary
[imp]: https://github.com/fortra/impacket/blob/master/impacket/tds.py
[au]: https://github.com/themulle/autheris/issues/230
[ms]: https://learn.microsoft.com/en-us/sql/database-engine/configure-windows/connect-to-the-database-engine-using-extended-protection
[sp]: https://sensepost.com/blog/2025/a-journey-implementing-channel-binding-on-mssqlclient.py/
