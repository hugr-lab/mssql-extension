# T061, T062: which channel binding SQL Server checks (research R9)

## Result

1. **SQL Server checks `tls-unique`, not `tls-server-end-point`**, under TDS 7.4 and TDS 8.0 alike (SQL Server 2025 on
   Windows, 2026-12-31).
2. **Under TLS 1.3 it is `tls-unique:` and the server's whole Finished message**, though RFC 5929 defines no `tls-unique` for
   TLS 1.3. Both versions follow one rule, the first Finished message of the handshake: the client's in TLS 1.2, the server's
   in TLS 1.3.
3. **A binding of the wrong kind breaks logins that work today**: at `Allowed` the server takes a client with no binding, and
   refuses a wrong one.
4. We found no way to turn Extended Protection on in SQL Server on Linux, so PR 7's server test needs one on Windows.

## On Windows

Measured 2026-12-31 in the final run of spec 096's Azure lab: SQL Server 2025 RTM (17.0.1000.7) on Windows Server 2022, the
domain controller of its own test domain, a certificate signed by the lab's CA; a client on Ubuntu 24.04 in the same subnet: a
small TDS client in Python (SPNEGO / Kerberos, OpenSSL 3). Force Encryption was on. `Encrypt=yes` is TLS 1.2 inside TDS 7.4,
strict is TDS 8.0. Yes: logged in; no: 18452, with 17806 in the server's log (at `Allowed` state 45, "The Channel Bindings from this client
do not match"; at `Required` 46, "are missing or do not match").

| binding | Off: all three | Allowed: TLS 1.2, both TDS | Allowed: strict, 1.3 | Required: TLS 1.2, both TDS | Required: strict, 1.3 |
|---|---|---|---|---|---|
| none | yes | yes | yes | no | no |
| right `tls-unique` | yes | yes | not measured | yes | yes |
| right `tls-server-end-point` | yes | no | no | no | no |
| a wrong value of either name | yes | no | no | no | no |

`tls-unique` under TLS 1.3 needed a second look, as nothing defines it. At `Required`, over strict:

| application data | login |
|---|---|
| `tls-unique:` + the server's Finished, whole (as long as the cipher suite's hash) | yes |
| `tls-unique:` + the client's Finished | no |
| `tls-unique:` + the first 12 bytes of either | no |
| `tls-exporter:` + the RFC 9266 value | no |
| `tls-unique:` + the RFC 9266 value | no |

All of them log in at `Off`, so it is the binding that is refused.

- **`Required` without Force Encryption lets a client in that uses no TLS at all** and sends no binding (measured once). It
  protects only together with Force Encryption, which Microsoft's page asks for.
- **The extension itself** logs in by Kerberos with `Off`, over `Encrypt=yes` and `Encrypt=strict`. With `Allowed` and
  `Required` it was not run; it sends no binding, and the table's first row says what such a client gets.
- Not measured: other versions than 2025, NTLM, SSPI clients, a relaying proxy.

## On Linux

Measured 2026-12-30 on `test/kerberos/`'s KDC and SQL Server images, in a throwaway stack: SQL Server 2022
(16.0.4230.2) and 2025 CU8 (17.0.4075.5) on Linux, amd64 under emulation on an arm64 Mac.

### The option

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

### Logins with the option off

A small TDS client (TLS 1.2, SPNEGO / Kerberos) logged in to 2022 with no binding, a right `tls-unique`, a right
`tls-server-end-point`, and a wrong value of each. All five got the same answer, 18452, which is what this stack answers
every Kerberos login (it is not joined to a domain). So on 2022 the binding did not change this refusal; it does
not show whether the server looks at the binding. A login that is accepted was not measured: the stack has none.

## An earlier write-up

[SensePost's][sp] (July 2025, NTLM, TDS 7.x) concluded the same for TDS 7.x: their client was refused with
`tls-server-end-point` and logged in with `tls-unique`. It does not speak of TDS 8.0. Microsoft's page names neither.

[ms]: https://learn.microsoft.com/en-us/sql/database-engine/configure-windows/connect-to-the-database-engine-using-extended-protection
[sp]: https://sensepost.com/blog/2025/a-journey-implementing-channel-binding-on-mssqlclient.py/
