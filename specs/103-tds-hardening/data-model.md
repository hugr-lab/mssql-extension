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

The same precision / scale rule is applied where the catalog queries read `sys.columns` (D9). There it is checked on
the parsed integer, before its `uint8_t` truncation: `MapDecimal`, `BCPColumnMetadata::FromServerColumn`.

## 2. A result set bound to target vectors (D1)

```
ResultSetBinding
  columns        : vector<tds::ColumnMetadata>   from COLMETADATA
  targets        : vector<LogicalType>           the catalog's (RETURNING list / rowid STRUCT children)
  writable[i]    : bool                          RequireWritableTarget(columns[i], targets[i])
```

- Computed when COLMETADATA arrives (`MSSQLResultStream`, `target_vectors_` set) or in `TakeResult` before the first
  row (RETURNING). A column that is not writable fails the statement there; `ProcessRow` and the decode loop never
  read `writable`.
- The rule (research R2), in `ResolveAppend`'s order:
  1. a vector column (`IsVectorWire` / `IsVectorText`) into ARRAY: writable;
  2. `WireTypeDiverges(column, target)` false: writable;
  3. diverges, target VARCHAR: writable through issue #89's text fallback;
  4. otherwise: **refused**.

## 3. A per-value decode (D3)

| family | width taken from | accepted `value.size()` |
|---|---|---|
| integer | INTN `max_length`, or INT1/2/4/8's own | exactly that width |
| float | FLOATN `max_length`, or FLT4/FLT8's own | exactly that width |
| money | MONEYN `max_length`, or MONEY4/MONEY's own | exactly that width |
| datetime (DATETIMEN) | `max_length`, or DATETIM4/DATETIME's own | exactly that width |
| bit | BITN, or BIT | 1 |
| uuid | GUID | 16 |

Any other size throws `InvalidInputException` naming the column. The branch replaces the `bytes.size()` switch each
decoder has today. The staged path keeps `AppendPrefixed*<STRIDE>`'s `len == STRIDE` (P3).

## 4. Socket and message bounds (D4, D5)

| reader | bound | on breach |
|---|---|---|
| `BufferedPacket` (every reader) | `TDS_HEADER_SIZE ≤ length ≤ TDS_MAX_PACKET_SIZE` | `last_error_`, `connected_ = false`, `invalid = true` |
| `ReceiveMessage(…, max_bytes)` | sum of payloads ≤ `max_bytes`; one deadline over the message | `last_error_`, disconnected, returns false |
| `WaitForAttentionAck` | at most two packets' payloads held | as today on timeout |

`TDS_CONTROL_MESSAGE_MAX` = 1 MiB (DQ-2). Callers: PRELOGIN, LOGIN7, FEDAUTH, routing hops, Ping, BEGIN / COMMIT
(`mssql_connection_provider.cpp:315`), `load_transaction.cpp:39`, `bcp_writer.cpp:389`.

### Connection state (constitution IV)

The transitions D4 and D5 add, both into a state that already exists:

```
Executing / Cancelling --(frame length out of range | message over cap)--> Disconnected
```

A Disconnected connection is never returned to the pool (as for a short frame since issue #456). Each transition gets
a test (contracts/behaviour.md).

## 5. SQL text (D7, D8)

```
NextScalar(bytes, len, i) -> (code_point, consumed)
  valid sequence per Unicode Table 3-7 -> (scalar, 1..4)
  otherwise                            -> (U+FFFD, length of the maximal subpart, ≥ 1)
```

It is used by the three legacy functions, so the length and the encoding cannot disagree. Identifiers:
`RequireUtf8Name(name)` → throws `InvalidInputException` when `simdutf::validate_utf8` fails.

## 6. Where a login goes (D10, D11)

| input | today | after |
|---|---|---|
| Browser `ServerName` | replaces the host | ignored; only `tcp` port taken |
| user-typed IP, PTR name | SPN host = PTR name, cached per process | SPN host = PTR name only if it resolves back to the IP; cached per catalog |
| routed IP, integrated auth, no SPN | SPN host = PTR name | refused by name |

## 7. Trust and bindings (D13, D14)

- **Trust anchor import:** a certificate is added only if the platform would trust it for server authentication
  (D13's filters). Decided once per process when the store is built.
- **`ChannelBindings`** (`iauthenticator.hpp`): `{ kind: "tls-server-end-point" (or as R9 measures), data: hash }`,
  set per hop after the TLS handshake and before `InitialBytes`.
