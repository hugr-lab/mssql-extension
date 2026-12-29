# Spec 103 contract: what a user and a caller see change

The extension's interfaces are SQL functions, ATTACH options, settings and error messages. This spec adds no
function, option or setting. It changes some outcomes, listed here so that a reviewer can check each against its test.

## User-visible outcomes

| situation | before | after | PR |
|---|---|---|---|
| RETURNING / composite-rowid column whose wire type the catalog's type cannot hold | heap corruption, wrong values, crash | `IOException`: `INSERT ... RETURNING on '<schema>.<table>': column '<c>' arrives as <wire type>, the catalog reads <duckdb type>` | 1 |
| per-value width differs from the declared width | bytes written at the wrong width | `InvalidInputException` naming the column | 1 |
| COLMETADATA with an impossible BYTE_LENGTH width | read past the staging buffer (staged) | the result set fails: `Malformed` naming the column and the width | 1 |
| `sys.columns` precision > 38 or scale > precision | `InternalException`, the DuckDB instance invalidated | `InvalidInputException` naming the table and column; the instance stays usable | 1 |
| frame length 32768..65535 | `std::runtime_error`, or `std::terminate` in a destructor | the connection is closed, the query fails with "Invalid TDS packet length" | 2 |
| a control answer past 1 MiB | memory grows without bound | the connection is closed, the login / statement fails naming the cap | 2 |
| a cancelled query with a large remainder | the remainder held in memory | at most two packets held; the connection is reused as before | 2 |
| SQL text with ill-formed UTF-8 (values) | the next 1-3 bytes taken as continuations | each ill-formed part sent as U+FFFD | 3 |
| an identifier that is not valid UTF-8 | quoted, possibly broken out of | `InvalidInputException`: "… name is not valid UTF-8", nothing sent | 3 |
| `host\instance`, Browser reply naming another host | dialled the advertised host | dials the named host at the advertised port | 4 |
| integrated auth, routed to an IP, no `service_principal_name` | SPN from the PTR answer | refused, naming `service_principal_name` | 4 |
| user-typed IP whose PTR name does not resolve back | SPN from the PTR answer | SPN `MSSQLSvc/<ip>:<port>`, a WARNING naming `service_principal_name` | 4 |
| Windows, `az.cmd` in the working directory | it ran | the CLI on `PATH` runs | 5 |
| a CA the platform distrusts for TLS | accepted as an anchor | not an anchor; the handshake fails with OpenSSL's reason | 6 |
| Kerberos / SSPI against Extended Protection `Required` | refused by the server | accepted | 7 |

Exact wording is fixed in each PR and pinned by its test. The shapes above are what review holds it to.

## Internal interfaces (C++)

```cpp
// codec/staging/column_ops.hpp (PR 1)
//! Throws IOException naming `what` and the column when the per-value path cannot write `column` into `target`.
void RequireWritableTarget(const tds::ColumnMetadata &column, const LogicalType &target, const std::string &what);

// tds/tds_socket.hpp (PR 2)
constexpr size_t TDS_CONTROL_MESSAGE_MAX = 1u << 20;
bool ReceiveMessage(std::vector<uint8_t> &message, int timeout_ms, size_t max_bytes);

// query/mssql_identifier.hpp (PR 3); defined in src/query/mssql_identifier.cpp
void RequireUtf8Name(const std::string &name);	// throws InvalidInputException

// tds/auth/iauthenticator.hpp (PR 7): ChannelBindings gains its data; SetChannelBinding is implemented
```

The two-argument `ReceiveMessage` is removed rather than kept with a default, so no caller is left unbounded by
accident.
