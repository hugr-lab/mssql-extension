# Spec 103 data model: the rules and states the fixes add

No stored data. What follows are the validation rules, the bounds and the state changes, each with the point where it
is decided (spec § The performance rule).

## 1. A column's declared shape (`tds::ColumnMetadata`, checked by `CheckDeclaration`)

Decided once per COLMETADATA (P1). A violation is `Malformed(column, …)`, which fails the result set by name.

| type info form | wire types | rule | today |
|---|---|---|---|
| SCALE | TIME, DATETIME2, DATETIMEOFFSET | scale 0..7 | checked |
| DECIMAL | DECIMALN, NUMERICN | precision 1..38, scale ≤ precision | checked |
| VECTOR | VECTOR | `CheckVector` | checked |
| BYTE_LENGTH | INTN | `max_length` ∈ {1, 2, 4, 8} | **new** (D2) |
| BYTE_LENGTH | BITN | `max_length` = 1 | **new** |
| BYTE_LENGTH | FLOATN | `max_length` ∈ {4, 8} | **new** |
| BYTE_LENGTH | MONEYN | `max_length` ∈ {4, 8} | **new** |
| BYTE_LENGTH | DATETIMEN | `max_length` ∈ {4, 8} | **new** |
| BYTE_LENGTH | GUID | `max_length` = 16 | **new** |

At chunk entry, not per row: the staged MONEYN kernel refuses a stride other than 4 or 8. DATETIMEN joins
`FixedTemporalReadLen` (4), so `RequireStagedTemporalWidth` refuses a shorter stride.

The catalog queries (D9) apply DECIMAL's rule to `decimal` and `numeric` rows of `sys.columns` only, on the parsed
integer before its `uint8_t` truncation. `float` (precision 53) and `datetime2` (27) are not checked.

## 2. A result set bound to target vectors (D1)

```
ResultSetBinding
  columns  : vector<tds::ColumnMetadata>   from COLMETADATA (adopted in Initialize)
  targets  : vector<LogicalType>           RETURNING list, or every target vector of the rowid scan
                                           (the STRUCT's children; every projected column in pk_columns_added mode)
  checked  : once, before the first row     TakeResult; SetTargetVectors or before the first chunk
```

`RequireWritableTarget(column, target)`, in `ResolveAppend`'s order:
1. a vector column into ARRAY of FLOAT, as `StageVector` admits it: writable;
2. `ok = WireTypeDiverges(column, target, diverges)`:
   - `ok == false` (an unknown wire type): **refused**;
   - `diverges == false`: writable;
3. `diverges` and the target is VARCHAR: writable through issue #89's text fallback;
4. otherwise: **refused**, `InvalidInputException` with the staged path's wording (#554) and the context.

`ProcessRow` and the decode loop never read the result. An empty diverging result is refused, which is a change.

## 3. A per-value decode (D3)

| family | width taken from | accepted `value.size()` | change |
|---|---|---|---|
| integer | INTN `max_length`, or INT1/2/4/8's own | exactly that width | **new** |
| float | FLOATN `max_length`, or FLT4/FLT8's own | exactly that width | **new** |
| money | MONEYN `max_length`, or MONEY4/MONEY's own | exactly that width | **new** |
| DATETIMEN | `max_length`, or DATETIM4/DATETIME's own | exactly that width | **new** |
| bit | -- | any; writes a `bool` | none needed |
| uuid | -- | 16 | already refused otherwise |

A refused size throws `InvalidInputException` naming the column. The staged path keeps `AppendPrefixed*<STRIDE>`'s
`len == STRIDE` (P3).

## 4. Socket and message bounds (D4, D5)

| reader | bound | on breach |
|---|---|---|
| `BufferedPacket` (every reader) | `uint16_t(len - 8) ≤ TDS_MAX_PACKET_SIZE - 8`, one compare | `last_error_`, `connected_ = false`, `invalid = true` |
| `ReceiveMessage(…, max_bytes)` | sum of payloads ≤ `max_bytes`; per-read timeout as today | `last_error_`, disconnected, returns false |
| `WaitForAttentionAck` (the drain) | one packet plus a 13-byte rolling tail held | as today on timeout |

`TDS_CONTROL_MESSAGE_MAX` = 1 MiB (DQ-2). Its callers are PRELOGIN, LOGIN7, FEDAUTH, the routing hops, Ping,
BEGIN / COMMIT (`mssql_connection_provider.cpp:315`) and `load_transaction.cpp:39`. The drain's callers are
`TdsConnection::Close`, `mssql_simple_query.cpp` (188, 229, 294), `mssql_dml_execute.cpp:36` and `bcp_writer.cpp`'s
acknowledgement wait. `bcp_writer.cpp`'s read of the batch's answer (#982) stays a capped `ReceiveMessage`.

### Connection state (constitution IV)

D4 and D5 add two transitions, both into a state that already exists:

```
Executing / Cancelling --(frame length out of range | message over cap)--> Disconnected
```

A Disconnected connection is never returned to the pool, as for a short frame since issue #456. Each transition has a
test. A destructor that catches (D6) drops the connection.

## 5. SQL text (D7, D8)

```
NextScalar(bytes, len, i) -> (code_point, consumed)
  valid sequence per Unicode Table 3-7 -> (scalar, 1..4)
  otherwise                            -> (U+FFFD, length of the maximal subpart, ≥ 1)

encode(input):
  while not done:
    run = simdutf::validate_utf8_with_errors(rest)      # first ill-formed position
    convert_valid_utf8_to_utf16le(the run before it)
    NextScalar at the ill-formed position -> U+FFFD
```

- **Invariants:** length function == encoded size; UTF-16 code units ≤ input bytes (so bytes out ≤ 2 × bytes in);
  every ASCII byte after an ill-formed part is kept.
- **Identifiers:** `QuoteIdentifier` calls an inline `IsWellFormedUtf8` (header-only, the same table) and throws
  `std::invalid_argument` when it fails.

## 6. Where a login goes (D10, D11)

| input | today | after |
|---|---|---|
| Browser `ServerName` | replaces the host | ignored; only the `tcp` port is taken |
| user-typed IP, PTR name | SPN host = PTR name, cached per process | SPN host = PTR name only if it resolves back to the IP; cached per catalog |
| routed IP, integrated auth, no SPN | SPN host = PTR name | refused by name |

## 7. Trust and bindings (D13, D14)

- **Trust anchors:** built once per process and shared, as the Linux bundle is.
  - **Windows:** a certificate is not added if it is distrusted (in `Disallowed`, or carrying either disallowed
    property). One whose EKU lacks server auth is added with `X509_add1_reject_object(NID_server_auth)`.
  - **macOS:** a certificate is added only if its SSL-policy trust setting is `TrustRoot` or `TrustAsRoot` and no
    Admin or User domain denies it.
  - A changed platform store is seen after a restart.
- **`ChannelBindings`** (`iauthenticator.hpp`): `{ kind: "tls-server-end-point" (or as R9 measures), data: hash }`,
  set per hop after the TLS handshake and before `InitialBytes`.
