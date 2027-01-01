# Spec 103 contract: what a user and a caller see change

The extension's interfaces are SQL functions, ATTACH options, settings and error messages. This spec adds no
function, option or setting. It changes some outcomes, listed here so that a reviewer can check each against its test.

## User-visible outcomes

| situation | before | after | PR |
|---|---|---|---|
| RETURNING or rowid-scan column whose wire type the catalog's type cannot hold | heap corruption, wrong values, crash | `InvalidInputException` with the staged scan's wording for a divergence (#554), plus the RETURNING / rowid context | 1 |
| the same, in a result with no rows | accepted | refused as above (the check now precedes the rows) | 1 |
| per-value integer / float / money / DATETIMEN value whose size differs from the declared width | bytes written at the wrong width | `InvalidInputException` naming the column | 1 |
| COLMETADATA with an impossible BYTE_LENGTH width | read past the staging buffer | the result set fails: `Malformed` naming the column and the width | 1 |
| `sys.columns` decimal / numeric precision > 38 or scale > precision | `InternalException`, DuckDB instance invalidated | `InvalidInputException` naming table and column; the instance stays usable | 1 |
| frame length 0..7 or 32768..65535 | short: connection closed; long: `std::runtime_error`, or `std::terminate` in a destructor | connection closed, the query fails with "Invalid TDS packet length" | 2 |
| a control answer past 1 MiB | memory grows without bound | connection closed; the login / statement fails naming the cap | 2 |
| a cancelled query with a large remainder | the remainder held in memory | one packet plus 13 bytes held; the connection is reused as before | 2 |
| SQL text with ill-formed UTF-8 | the next 1-3 bytes taken as continuations | each ill-formed part sent as U+FFFD; every `]` and `'` kept | 3 |
| an identifier that is not valid UTF-8 | quoted, possibly broken out of | the statement fails: "identifier is not valid UTF-8"; nothing sent | 3 |
| `host\instance`, Browser reply naming another host | dialled the advertised host | dials the named host at the advertised port (CHANGELOG line) | 4 |
| integrated auth routed to an IP, no `service_principal_name` | SPN from the PTR answer | refused, naming `service_principal_name` | 4 |
| user-typed IP whose PTR name does not resolve back | SPN from the PTR answer | refused, naming `service_principal_name` | 4 |
| Windows, `az.cmd` in the working directory | it ran | `cmd.exe` runs from System32; the one on `PATH` runs | 5 |
| a CA the platform distrusts for TLS | accepted as an anchor | not an anchor; the handshake fails with OpenSSL's reason | 6 |
| Kerberos / SSPI against Extended Protection `Required` | refused by the server | accepted | 7 |
| Kerberos / SSPI behind a TLS-terminating proxy | logs in | refused where the server's Extended Protection is on, `Allowed` included (the binding is of the TLS session with the proxy); at `Off`, the default, as before; CHANGELOG and `Kerberos.md` | 7 |

Each PR fixes the exact wording and pins it with its test. The shapes above are what review holds it to.

## Internal interfaces (C++)

```cpp
// codec/staging/column_ops.hpp (PR 1)
//! Throws InvalidInputException (#554's wording + `what`) when the per-value path cannot write `column` into `target`.
void RequireWritableTarget(const tds::ColumnMetadata &column, const LogicalType &target, const std::string &what);

// tds/tds_socket.hpp (PR 2)
constexpr size_t TDS_CONTROL_MESSAGE_MAX = 1u << 20;
bool ReceiveMessage(std::vector<uint8_t> &message, int timeout_ms, size_t max_bytes);   // per-read timeout, as today

// query/mssql_identifier.hpp (PR 3), header-only, no new includes
inline bool IsWellFormedUtf8(const std::string &s);   // Unicode Table 3-7
// QuoteIdentifier throws std::invalid_argument when !IsWellFormedUtf8(name)

// tds/auth/iauthenticator.hpp (PR 7): ChannelBindings gains its data; SetChannelBinding is implemented
```

The two-argument `ReceiveMessage` is removed rather than kept with a default, so no caller is left unbounded by
accident.
