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

## What PR 7 has to settle first

- **`tls-unique` or `tls-server-end-point`.** [An outside write-up][sp] of SQL Server on Windows (SensePost, July 2025,
  NTLM) concludes that TDS 7.x checks `tls-unique`: the token `sqlcmd` sends changes from login to login, which a hash of
  the certificate cannot; their client was refused with `tls-server-end-point` and logged in with `tls-unique`. It does
  not answer for TDS 8.0. Microsoft's page names neither.
- **If it is `tls-unique`,** D14 and T063 change: the value is the handshake's first Finished message, not the
  certificate's hash, and TLS 1.3 does not define it. What a TDS 8.0 server on TLS 1.3 checks is then a second question.
- **The server:** SQL Server on Windows with `Required` and Force Encryption (Microsoft's page asks for it for channel
  binding), measured with both bindings, under TDS 7.4 and TDS 8.0. The server log tells the cases apart: 19206 "do not
  match", 19207 "are missing or do not match".
  Planned as part of the final run of spec 096's Azure lab.

[ms]: https://learn.microsoft.com/en-us/sql/database-engine/configure-windows/connect-to-the-database-engine-using-extended-protection
[sp]: https://sensepost.com/blog/2025/a-journey-implementing-channel-binding-on-mssqlclient.py/
