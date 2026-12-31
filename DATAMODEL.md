# Data model

How the extension is structured inside the process. Five layers, each owned by the one above it, with the DuckDB `DatabaseInstance` at the top and a TCP socket at the bottom.

Layers 1–5 describe **reading**. The write path (`COPY … TO`, `CREATE TABLE … AS SELECT`) reuses layers 1, 2 and 5 but owns connections and threads differently enough to need [its own section](#the-write-path-spec-057) — read that before changing anything in it, because the read-path picture is actively misleading about connection ownership there.

## Primer (user perspective)

Each `ATTACH '…' AS db (TYPE mssql)` creates exactly one `MSSQLCatalog` inside DuckDB. That catalog owns **everything** related to that connection: its own connection pool, its own metadata cache, its own statistics, its own per-catalog result-stream registry. Two ATTACHes against the same DSN under different aliases get fully independent state — there is no process-wide singleton. `DETACH` runs `~MSSQLCatalog` deterministically via RAII and tears the whole stack down.

Connections inside the pool are reused across queries; the pool factory builds a fresh `TdsConnection` (with TLS, integrated auth, FEDAUTH, or SQL auth as configured) on each miss — resolving credentials **at creation time** (a Kerberos ticket, an Azure AD token) rather than holding what ATTACH had. Metadata is loaded lazily, then cached; a per-table **singleflight** coordinates concurrent first-loads so one round trip serves all waiting binders. Bind data holds **anchors** (shared_ptr) to the catalog entries it touched; they release at `QueryEnd`, so a concurrent `mssql_refresh_cache` can't pull an entry out from under an executing query.

## Architecture stack

```mermaid
flowchart TD
    subgraph L5["Layer 5 — Codec (spec 045)"]
        codec["TypeFamily dispatcher<br/>9 family modules<br/>(EncodeToBcp / DecodeFromTds /<br/>FormatSqlLiteral / FormatDdlTypeName)"]
    end
    subgraph L4["Layer 4 — Cache & registries"]
        meta[MSSQLMetadataCache]
        stats[MSSQLStatisticsProvider]
        token["CatalogToken (Azure)<br/>one per catalog (spec 096)"]
        streams["active_streams_<br/>(per-catalog)"]
    end
    subgraph L3["Layer 3 — Catalog (spec 052)"]
        cat[MSSQLCatalog]
        sch["MSSQLSchemaEntry<br/>shared_ptr"]
        tbl["MSSQLTableEntry<br/>shared_ptr"]
        tset["MSSQLTableSet<br/>(singleflight)"]
        anchors["MSSQLBindAnchors<br/>(ClientContextState)"]
        tx[MSSQLTransaction]
    end
    subgraph L2["Layer 2 — Pool (spec 047)"]
        pool["ConnectionPool<br/>(per-catalog; sole strong ref,<br/>streams hold weak_ptr)"]
    end
    subgraph L1["Layer 1 — Protocol (TDS)"]
        conn[TdsConnection]
        sock[TdsSocket]
        tls[TlsTdsContext]
        auth["AuthenticationStrategy /<br/>IAuthenticator"]
    end
    subgraph LW["Write path (spec 057) — see its own section"]
        sinks["COPY / CTAS sinks<br/>ParallelSink, N writers"]
        ops["ResolveWriteColumnOps<br/>one ScatterArm per column"]
        bcp["BCPWriter<br/>frames + streaming drain"]
    end
    L3 --> L4
    L3 --> L2
    L3 --> L5
    L2 --> L1
    sinks --> ops
    ops --> bcp
    ops -.reuses.-> codec
    sinks -.one pooled connection<br/>per writer.-> pool
    bcp --> conn
    cat --- pool
    cat --- meta
    cat --- stats
    cat --- streams
    cat --- sch
    sch --- tbl
    tset --- tbl
    anchors -.holds.-> tbl
    anchors -.holds.-> sch
    pool --- conn
    conn --- sock
    conn --- tls
    conn --- auth
```

---

## Layer 1 — Protocol (TDS)

Custom TDS 7.4 implementation, no FreeTDS or ODBC. All protocol code lives under `src/tds/` in `namespace duckdb::tds`.

```mermaid
classDiagram
    class TdsConnection {
        +Connect()
        +ExecuteBatch(sql)
        +Cancel()
        -socket : TdsSocket
        -tls : TlsTdsContext?
        -auth : AuthenticationStrategy
    }
    class TdsSocket {
        +Read(buf, n)
        +Write(buf, n)
        +Close() noexcept
    }
    class TlsTdsContext {
        -impl : TlsImpl
    }
    class TlsImpl {
        OpenSSL BIO + custom callbacks
    }
    class AuthenticationStrategy {
        <<interface>>
        +BuildLogin7(packet)
        +HandleSSPIToken(token)
    }
    class IAuthenticator {
        <<interface>>
        +InitialBytes()
        +NextBytes(input)
        +Free()
    }
    TdsConnection o-- TdsSocket
    TdsConnection o-- TlsTdsContext
    TdsConnection o-- AuthenticationStrategy
    TlsTdsContext *-- TlsImpl
    AuthenticationStrategy <|.. IAuthenticator : adapter (Krb5/WinSSPI)
```

- `TdsConnection` owns the socket and (unless `Encrypt=false`) the TLS context. It exposes the packet-level operations the rest of the extension uses: PRELOGIN, LOGIN7, SQL_BATCH, RPC, ATTENTION. A request above this layer is a `tds::Request` -- batch text, or an RPC body built by `tds::RpcRequestBuilder` (spec 083) -- and `ExecuteRequest` sends either through the same path: the transaction descriptor in ALL_HEADERS, RESET_CONNECTION on the first packet, fragmentation at the negotiated packet size. The response is the same token stream, so the result stream and the simple-query reader read both.
- **What a server sends is bounded where it is read** (spec 103 PR 2). `TdsSocket::BufferedPacket`, under all three readers, refuses a packet length outside 8 - 32767 (`last_error_`, `connected_ = false`), so `TdsPacket::Parse`, which throws, is never given one. `ReceiveMessage`, which holds an answer whole, takes a cap: `TDS_CONTROL_MESSAGE_MAX` (1 MiB) for PRELOGIN, LOGIN7, FEDAUTH, Ping, BEGIN (COMMIT and ROLLBACK are read as a statement, a packet at a time); past it the socket is disconnected. A bulk load's own answer has 64 MiB (`BATCH_ANSWER_MAX`: under FIRE_TRIGGERS it carries what the triggers print). `WaitForAttentionAck` is a drain, not a message: it keeps the last 13 bytes and asks at each end of message whether they are the DONE that acknowledges (`TdsProtocol::EndsInAttentionAck`), within one deadline for the whole wait; a scan's own cancel is `MSSQLResultStream::DrainAfterCancel`, which parses what it skips. `TdsConnection::Close` cancels an Executing connection first and lets nothing that throws leave it, so what closes one -- `~MSSQLResultStream`, `~MSSQLPreparedSession`, the pool under its lock -- goes on; a connection that is not Idle is still given to the pool, which drops it and frees its slot.
- **The TLS context verifies the server certificate unless told not to, or given the certificate itself** (spec 074; a pinned certificate, spec 098, replaces this check with a byte comparison that looks at no chain, name or date -- next point): chain against the platform trust store (read once per process, `tls::ReadPlatformTrust`; what Windows or macOS says against a certificate is asked of the chain OpenSSL built, spec 103 D13, which the Azure OAuth client's own import does not do on macOS), and subject against the host the socket dialled -- which after a routing hop is the routed host, so the expected name follows the hop with no code of its own. `TlsOptions` (`verify_certificate`, `expected_host` = `HostNameInCertificate`) travel inside `ConnectionSecurity` (spec 098: with the encryption mode) `MSSQLConnectionInfo::GetSecurity` -> `TdsConnection::SetSecurity` -> `TdsSocket::EnableTls` -> `TlsImpl::Initialize`; a rejected certificate surfaces as `TlsErrorCode::CERT_VERIFY_FAILED` with OpenSSL's reason.
- **Three checks sit inside `TlsImpl::Handshake`, before it reports success, so no LOGIN7 can follow a handshake that failed one** (spec 098): the ALPN selection (`ALPN_MISMATCH`), the pinned certificate (`ServerCertificate`: `TlsOptions::pinned_certificate_der` REPLACES the chain and name checks -- `Initialize` turns `verify_certificate` off when it is set -- and the peer's DER must equal it byte for byte, `CERT_PIN_MISMATCH`), and the key exchange policy (`TlsKeyExchange`: `require_tls13`, `groups`, and `required_groups` checked against the negotiated group, `KEY_EXCHANGE_REFUSED`). The pinned certificate's file is read once, when the connection info is built at ATTACH (`MSSQLLoadServerCertificate`), never by the pool's later logins. The options are plain data on `TlsOptions`; the TLS layer knows no policy name and no TDS version.
- **One rule for the name sent in the handshake (SNI)** (spec 098, question 10; `SniHostName` in `tds_tls_impl.cpp`, RFC 6066): `HostNameInCertificate` when set, else the name the caller passes (the host dialled, the routed host after a hop, the Azure AD path's own), and only a DNS host name -- no literal address (the one dialled included), no `*` pattern, ASCII, no NUL, a trailing dot dropped. A name that fails it is not sent and the next is tried; with none there is no SNI.
- **Two connection orders, one path** (spec 098). `TdsConnection::EstablishSession` is the one place that decides when TLS starts, and each authentication's login attempt calls it (a routing hop runs the attempt again, so the hop gets the same order). `Encrypt=true` (`EncryptMode::Mandatory`, TDS 7.4): PRELOGIN in the clear, `DecideEncryption` on the server's ENCRYPTION answer, then the TLS handshake inside PRELOGIN packets (`TlsFraming::PreloginWrapped`). `Encrypt=Strict` (TDS 8.0): the TLS handshake on the socket before any TDS byte (`TlsFraming::Direct`, ALPN `tds/8.0`), then PRELOGIN inside it, whose ENCRYPTION answer is not acted on (SQL Server answers `ENCRYPT_NOT_SUP` there), then LOGIN7 with version `0x08000000`, which the LOGINACK is expected to echo: another acknowledged version is a WARNING in `duckdb_logs`, once per catalog, not a refusal (`TdsConnection::TakeLoginWarning`, taken by `ConnectionProvider::GetConnection`, `MSSQLCatalog::ClaimLoginWarning`; the order of TLS and PRELOGIN is what makes the session strict, and the handshake has settled it). After LOGIN7 the two are the same bytes through the same `SendTls` / `ReceiveTls`. **Invariants:** there is no fallback from strict to TDS 7.4 (it would be a downgrade a network attacker could force); strict never accepts an unidentified server -- `TrustServerCertificate=true` beside it is refused when the options are parsed, and the server is identified either by chain and name verification or by an exact match with the pinned certificate (`ServerCertificate`), both settled in `TlsImpl::Handshake` before it reports success; the direct handshake's reads wait on the socket up to the handshake's one deadline, because the socket is a blocking one.

```mermaid
sequenceDiagram
    participant C as TdsConnection
    participant S as SQL Server
    Note over C,S: Encrypt=true (TDS 7.4)
    C->>S: PRELOGIN (cleartext, ENCRYPT_ON)
    S-->>C: PRELOGIN response (ENCRYPT_ON / REQ)
    C->>S: TLS handshake inside PRELOGIN packets
    C->>S: LOGIN7 0x74000004 (inside TLS)
    Note over C,S: Encrypt=Strict (TDS 8.0)
    C->>S: TLS handshake on the socket, ALPN tds/8.0
    C->>S: PRELOGIN (inside TLS)
    S-->>C: PRELOGIN response (ENCRYPT_NOT_SUP, ignored)
    C->>S: LOGIN7 0x08000000 (inside TLS)
    S-->>C: LOGINACK 0x08000000
```
- Auth strategies cover SQL auth, FEDAUTH (Azure AD), Kerberos (POSIX), and Windows SSPI. `IAuthenticator` is the SPNEGO continuation interface for integrated auth (spec 042).
- All destructors in this layer are `noexcept` (spec 047 T046k) — the teardown chain has no place to swallow errors except via `MSSQL_POOL_DEBUG_LOG`.

### Login is a loop, not a step (spec 068)

A login is not one handshake against one host. Any of these endpoints may answer
LOGIN7 with a ROUTING ENVCHANGE (type 20) meaning "not here, log in over there":
Azure SQL Managed Instance, Azure SQL under the Redirect connection policy
(the default from inside Azure), Fabric/Synapse gateways, on-prem AlwaysOn
read-only routing. So the connection's login step is:

```mermaid
stateDiagram-v2
    [*] --> Authenticating: Connect()
    Authenticating --> Attempt: PRELOGIN + LOGIN7
    Attempt --> Idle: Success (LOGINACK, no ROUTING)
    Attempt --> Authenticating: Route (close, retarget, reconnect) — max 5
    Attempt --> Disconnected: Failure (neither)
    Attempt --> Disconnected: hop limit / reconnect failed
```

Invariants that make this safe, all owned by `TdsConnection::RunWithRoutingHops`
and none by the callbacks:

- **ROUTING outranks LOGINACK.** A routed response is a hop even when a LOGINACK
  came with it — [MS-TDS] says a routed session is unusable. The per-attempt
  callback therefore returns `LoginAttemptOutcome::{Success, Route, Failure}`; a
  bool cannot express the routed-without-LOGINACK case, and mis-expressing it is
  the bug spec 068 fixed.
- **The state machine stays in `Authenticating` across a hop.** The loop calls
  `socket_->Connect()`, not `TdsConnection::Connect()`, and no callback touches
  `state_` or closes the socket.
- **Per-hop reset**: packet id → 1, TLS off, FEDAUTH echo off, routing fields
  cleared (also *before* the first attempt, so a reused connection cannot
  inherit a stale route). `tds_server_name_` is deliberately kept — it is the
  hop's output, and carries the `hostname\instance` form into LOGIN7.
- **Bounded**: 5 hops, then an error naming the count and the last routed target.
- **Credential per target**: `AuthenticateIntegrated` takes an
  `AuthenticatorFactory` rather than an authenticator, because a Kerberos/SSPI
  ticket is bound to the target's SPN; each hop builds a new one for the routed
  host and frees the previous context first.

---

## Layer 2 — Connection pool (spec 047)

```mermaid
classDiagram
    class ConnectionPool {
        +Acquire(timeout) shared_ptr~TdsConnection~
        +TryAcquire() shared_ptr~TdsConnection~
        +Release(handle)
        +Prewarm(target) count
        +Shutdown() noexcept
        -factory : function~TdsConnection()~
        -idle_connections_ : queue
        -active_connections_ : map
        -cleanup_thread_ : thread
        -pool_mutex_ : mutex
        -available_cv_ : condition_variable
        -cleanup_cv_ : condition_variable
    }
    class PoolConfiguration {
        +connection_limit
        +acquire_timeout
        +idle_timeout
        +min_connections
    }
    ConnectionPool *-- PoolConfiguration
    ConnectionPool *-- "0..*" TdsConnection : owns idle + active
```

- **A failed creation is not a full pool (issue #302, spec 073).** The factory THROWS with the reason (the server's login error, a refused dial, an expired token — `ConnectionException`); `CreateNewConnection` catches, records `last_create_error_` with the time it was recorded (`mssql_pool_stats.last_create_error_age_ms`), returns nullptr. A creation success clears it; a reuse clears neither it nor the backoff, because a warm connection says nothing about whether login works — the age is how a reader tells a live failure from an outlived one. `Acquire` then: nothing active → return at once (a `Release` cannot come); others active → keep waiting for the caller's budget but retry creation on a backoff (250 ms → 4 s), never on every wakeup. `ConnectionProvider` renders `GetLastCreateError()` into the exception. Before this, a factory failure fell through to the exhausted-pool wait and reported "(timeout)" after `acquire_timeout`.
- **The Azure AD factory holds the catalog's `CatalogToken`, never a token's bytes** (spec 096 § D0b). A token lives 60 minutes; the factory once captured the ATTACH-time bytes and presented them for every refill, and Azure SQL drops such a connection without an error token. Every login calls `CatalogToken::Get(budget)` — no `ClientContext` (the ATTACH context is gone; issue #178's constraint), so no interrupt and no prompt; an acquisition reads the secret through its `DatabaseInstance` forms (`SecretManager`, the system transaction). Fixed tokens and interactive chains fail by name from the token's own `exp`, before dialing.
- **A login holds its slot (issue #461).** `Acquire` / `TryAcquire` take the slot in `total_connections` under the lock BEFORE the login, which runs without it, and give it back -- `notify_all` on `available_cv_`, waking a caller that waited on a pool full only of it -- if the login fails or anything throws before the connection is in the pool. So `total_connections` = idle + active + logins in flight, and concurrent callers never take the pool past `connection_limit` (it used to grow only after the login: 21 connections on a limit of 8, measured). An exhaustion timeout names the logins in flight (`…, K logging in`).
- **`min_connections` are opened at ATTACH, concurrently (issue #324).** `Prewarm(target)` reserves the missing slots in `total_connections` under the lock so a concurrent `Acquire` cannot overshoot the limit, then runs one login per thread outside it, and parks what succeeded as idle. The bookkeeping is `Acquire`'s own (`RecordCreateSuccessLocked` / `RecordCreateFailureLocked`): every failed login counts in `creation_failures`; when NOTHING opened the failure is also the pool's state -- backoff armed, `last_create_error` kept -- and beside connections that did open it is not, because `mssql_pool_stats` would otherwise report a transient refusal on a healthy pool (spec 073's rule). A throw from a login, `std::exception` or not, is a failed login; everything is allocated before the slots are reserved, the logins' threads are joined whatever happens, and slots reserved for failures are given back. `MSSQLCatalog::Initialize` calls it right after the validation, before the collation query, so that query runs on a warm connection; a shortfall is logged by the ATTACH as a WARNING, never fails it. Skipped under `lazy_validation`.
- **ATTACH validates THROUGH the pool (review of #386).** With eager validation (spec 047 FR-011) `Initialize` takes the pool's first connection (`ValidateThroughPool`): the factory's own login is the check, so the connection that proved the credentials simply stays in the pool, and a plain ATTACH is one login. That login runs under `mssql_attach_validation_timeout` (the factories read their dial and login-read timeout from a shared value, set for that one login); under TLS a `SELECT 1` proves the data path. The factories classify their failures through `MSSQLTranslateConnectionError` (server error number and state included -- the 40613 serverless hint, the 18456 state), which every pool refill now reports too, and the ATTACH reports the factory's reason under "MSSQL connection validation failed". An Azure AD secret's token is the catalog's own `CatalogToken` (spec 096 § D0b): ATTACH makes its first acquisition, where a `ClientContext` can prompt (deferred to the first login under `lazy_validation` for a secret that cannot), and the factory, which never prompts, asks it at every login. This replaced four stand-alone validators and the adoption of their connection. Before #324, `min_connections` only kept idle connections from being reaped; it still only keeps them after ATTACH: a connection lost later is re-opened on demand, not by the cleanup thread, which would otherwise dial a dead server every few seconds and keep DETACH waiting on the attempt.
- **The catalog's factory reads EngineEdition once, after the ATTACH (review of #818).** When the ATTACH's collation query did not read SERVERPROPERTY('EngineEdition') / ProductMajorVersion (no connection then, or the query failed), the first connection the pool opens after the ATTACH runs that one SELECT before it is handed out (5 s deadline) and stores them in `MSSQLServerProperties`, shared by the catalog and the factory as `vector_support_seen_` is; never again after that attempt, and nothing reads them at a statement. A connection the read left unusable is closed and the creation fails, so the pool counts it.
- **The pool keeps the TLS parameters of its most recent successful login** (spec 098 D5): `RecordCreateSuccessLocked(login_tls)` stores the new connection's `TlsSessionInfo` (version, cipher, key exchange group), on `Acquire`'s path and `Prewarm`'s alike, and `GetLastLoginTls` hands it to `mssql_pool_stats` (`tls_version`, `tls_cipher`, `tls_key_exchange`): NULL before the first login and under `Encrypt=false`, an empty group when the key exchange named none. One record per pool, not per connection: the connections of one pool share their options, so what differs between them is only the server's answer over time.
- **A session the server ended while it sat idle is not handed out (issue #752).** A KILL, a restart or a failover ends the session; the idle socket then holds the server's close (FIN, RST, a TLS close_notify), and the next `Acquire` handed the connection out, whose first request failed with "Connection closed by server" -- a catalog listing with it. The server sends an idle TDS session nothing, so `ValidateConnection` takes anything readable on its socket (`TdsSocket::HasPendingInput`: one `poll()` that does not wait) as a reason to ping it, as it pings one idle past `LONG_IDLE_THRESHOLD`; a closed one fails the ping, is closed, and the caller gets the next idle one or a new one. A drop with no close on the wire (a cable) is still found only by a long-idle ping or by the request it fails.
- **One way into the idle queue.** `Release` and `Prewarm` both go through `PoolIfReusableLocked`: Idle, alive, caching on, pool up — else closed. `mssql_connection_cache = false` therefore means no idle connection from any path (review of #386: `Prewarm` had bypassed it).
- One pool **per `MSSQLCatalog`** (no process-wide singleton — that was spec 047's headline fix). Lifetime is bounded by catalog lifetime.
- Background `cleanup_thread_` reaps idle connections past `idle_timeout`. It parks on its **own** `cleanup_cv_` (notified only by `Shutdown()`, so DETACH doesn't wait out a blind 1-second sleep); `available_cv_` is reserved for `Acquire()` waiters — the invariant is that `Release()`'s `notify_one` (and a failed login's `notify_all`, #461) always reaches a thread blocked on pool exhaustion, never the cleanup thread (spec 054 review).
- DuckDB's quiescence contract requires every connection be released before `~MSSQLCatalog` runs; the pool's `Shutdown()` emits a warning + assertion if `active_connections_` is non-empty at teardown.
- **A bulk load's encoded rows are held within `memory_limit`** (spec 099 D7).
  - **The writer's share.** Every session's parameters carry the buffer manager and the writer's share of the limit,
    set on the client thread (`AccountBulkLoadMemory`: COPY, CTAS, INSERT, the `#stage` fill), with the same formula
    as a stream's.
  - **Slices.** `BCPWriter` encodes a chunk a slice of rows at a time within the share. The estimate counts a
    string at twice its UTF-8 bytes plus its PLP framing, in UTF-16 for every string target but a UTF-8 varchar
    (xml goes as nvarchar(max)), and a geometry's MS-SSCLRT at half again its WKB; a row past the share is a slice of
    its own.
  - **The accumulator.** It and the frame buffer are `HookedBuffer`s over `BulkLoadMemory`, DuckDB's buffer allocator (spec 102
    D5): counted as they grow, under `ALLOCATOR`. It is drained after every slice, so it holds one. Its first
    reserve, when the writer is built, is capped at the share and a frame too. The encoders take a `HookedBuffer`; with
    no hook, as an RPC parameter's, it is `operator new`.
  - **Refusal.** A load the limit cannot hold is refused by the allocator, and an INSERT rolls back.
- **What one statement holds is sized by DuckDB's operator budget** (spec 099's amendment, D9-D11). The budget is
  `mssql::OperatorBudget(context)`, the client buffer manager's `GetOperatorMemoryLimit()`: the connection's
  `operator_memory_limit` within `memory_limit`, or `memory_limit` when the setting is unset (so unset, a stream's,
  a bulk load's and the backup reader's sizes are what they were; the VALUES batches' bound is new either way).
  - **What it sizes.** Every share of `memory_limit` this document names for one statement reads it:
    - a stream's chunk and a bulk load's writer (`InFlightShare`, DuckDB's GetMaxThreadMemory);
    - a VALUES batch's text (`BatchTextMemory`: an INSERT's and an UPDATE's, reserved at four copies and closed at the
      share);
    - the backup reader's read waves, read-ahead and warm-ups;
    - recovery's by-page threshold and its spill's buckets;
    - the change listing's tasks and partitions;
    - a backup scan's chunk reservation and off-row extents.
  - **Past the budget, nothing is refused.** A statement closes a chunk or batch earlier, or spills. What is refused
    is refused against `memory_limit` alone: one value or row it cannot hold (D4), and D17's gate of a backup scan and
    a change listing, whose budget stays half of `memory_limit` (of a scan's `max_memory` within it).
  - **Shared stays on `memory_limit`.** An opened backup's search samples are kept in the instance's ObjectCache for
    every connection.
  - **Reservations that outlive the statement** go through the instance's buffer manager (`GetBufferManager(*context.db)`),
    never a connection's: an opened backup's stages, a recovered table, its spill.
  - **Seen in the log.** Each statement logs the size it closes at, at debug level (`mssql::LogInFlightBudget`).
- COPY/CTAS bulk loads that die mid-BCP-stream must not return the connection as-is (the server still awaits bulk data). Both paths share one release protocol — `mssql::ReleaseBcpConnectionOnError` (`src/connection/mssql_connection_provider.cpp`): close if mid-stream, then `SetNeedsReset` + `Release` through the catalog's `weak_ptr` pool handle (a failed `lock()` = catalog torn down → drop). Worker-thread safe (issue #178); called from `~MSSQLCopyGlobalState` (issue #191), `CTASExecutionState::ReleaseBCPConnectionOnError` and `BulkLoadSession`.
- **A statement connection that turned `IDENTITY_INSERT` on either turns it off before release or is discarded** (spec 077 W2). `SET IDENTITY_INSERT` is session state, not transaction state: SQL Server never clears it, the pool's session reset clears it only in autocommit with `mssql_reset_connection = true`, and on a pinned transaction connection the next statement runs on the same session (measured: with the OFF leaked, the next plain INSERT fails with 545). So `MSSQLStatementConnection` sends OFF before COMMIT, after ROLLBACK in Fail, and from its destructor bounded by a timeout (no `ClientContext` there, issue #178), and closes a connection on which OFF was not confirmed. A pinned connection cannot be closed; there the attempt is what there is, it is logged under `MSSQL_DML_DEBUG`, and the transaction's end resets the session under the default `mssql_reset_connection` (with it off, the rest of that transaction runs with the setting on).

### Session reset, and who decides it (issue #189)

A connection going back to the pool is flagged for **session reset** — the TDS
`RESET_CONNECTION` header bit, what `sp_reset_connection` does. That is why a
`##global` temp table does not survive between statements: it lives exactly as
long as the session that created it, and the reset ends that session on the same
physical connection (`@@SPID` unchanged).

There is no selective form to ask for instead — one bit, two variants, and
`RESET_CONNECTION_SKIP_TRAN` drops `##g` and a local `#loc` identically. So
`mssql_reset_connection = false` turns it off wholesale, and what the user takes
on is not "temp tables" but **all** session state the reset clears: `SET` options,
session variables, `CONTEXT_INFO`, cursors — and an open transaction that then
keeps its locks until that connection is used again. The transaction **isolation
level** is not in that list, reset or not. SQL Server keeps it across
`RESET_CONNECTION`: SNAPSHOT was still in force after a reset that had dropped the
session's `#temp` table (measured, issue #331). A transaction that sets a level
through `transaction_isolation` therefore puts READ COMMITTED back itself, as its
own statement after COMMIT / ROLLBACK, before the connection returns to the pool.
A connection whose level could not be put back is closed.

Four release paths honour it, and each learns the answer on the CLIENT thread
because none of them can ask a `ClientContext` where they run:

| path | how it knows |
|---|---|
| autocommit release (`ConnectionProvider::ReleaseConnection` — what `mssql_exec` uses) | read per release, so `SET` applies to the next statement |
| result-stream close (**every** `mssql_scan` and table scan) | captured at construction (issue #178: the destructor may be on a worker thread) |
| COMMIT / ROLLBACK | captured at BEGIN — `TransactionManager::RollbackTransaction` receives no `ClientContext`, and a rule holding on COMMIT but not ROLLBACK would be worse than either answer |
| `ReleaseBcpConnectionOnError` | passed in by the caller; the parameter has **no default**, so a new caller cannot silently skip the question |

The prerequisite is on the write side: with the reset off, a `#temp` COPY outside
a transaction becomes meaningful and therefore unpinned, and without the target
predicate above it would open N writers against N pooled sessions — some holding
a **stale same-named** temp table, whose writes succeed against the wrong one
silently.

---

## Layer 3 — Catalog (spec 052)

The big one. Concurrency safety here is the whole point of spec 052.

```mermaid
classDiagram
    class MSSQLCatalog {
        +CreateSchema()
        +LookupSchema()
        +RegisterStream(stream) uuid
        +RetrieveStream(uuid) stream
        -connection_pool_ : shared_ptr~ConnectionPool~ (sole strong ref)
        -metadata_cache_ : unique_ptr~MSSQLMetadataCache~
        -statistics_provider_ : unique_ptr~MSSQLStatisticsProvider~
        -schema_entries_ : map~string,shared_ptr~MSSQLSchemaEntry~~
        -active_streams_ : map~string,unique_ptr~MSSQLResultStream~~
        -schema_mutex_ : mutex
        -streams_mutex_ : mutex
    }
    class MSSQLSchemaEntry {
        +LookupEntry() optional_ptr~CatalogEntry~
        -tables : MSSQLTableSet
    }
    class MSSQLTableSet {
        +GetEntry(name) MSSQLTableEntry*
        +Invalidate()
        -entries_ : map~string,EntrySlot~ (kept entry, oid, loaded at)
        -loads_in_progress_ : set~string~
        -load_cv_ : condition_variable
        -entry_mutex_ : mutex
    }
    class MSSQLTableEntry {
        +GetScanFunction() TableFunction
        -pk_info_ : RowIdKeyInfo
        -pk_loaded_ : atomic~bool~
    }
    class MSSQLBindAnchors {
        <<ClientContextState>>
        +AnchorTable(shared_ptr~entry~)
        +AnchorSchema(shared_ptr~entry~)
        +QueryEnd(context)
        -table_anchors_ : vector~shared_ptr~
        -schema_anchors_ : vector~shared_ptr~
    }
    class MSSQLTransaction {
        +Pin(conn)
        -descriptor : [8 bytes]
    }
    MSSQLCatalog *-- MSSQLSchemaEntry
    MSSQLSchemaEntry *-- MSSQLTableSet
    MSSQLTableSet *-- MSSQLTableEntry
    MSSQLBindAnchors ..> MSSQLTableEntry : holds shared_ptr
    MSSQLBindAnchors ..> MSSQLSchemaEntry : holds shared_ptr
    MSSQLCatalog ..> MSSQLTransaction
    MSSQLTableEntry --|> enable_shared_from_this
    MSSQLSchemaEntry --|> enable_shared_from_this
```

### Key invariants

- **shared_ptr ownership** for schema and table entries. Both inherit `enable_shared_from_this<>` so the catalog can hand out keep-alive references at `LookupEntry` time without copying the entry.
- **Singleflight load** in `MSSQLTableSet`: only one thread issues the SQL Server round trip per unloaded table; siblings wait on `load_cv_` and re-check `entries_` when notified. Emplace-only insertion guarantees the winner's entry wins; the losing thread's local `shared_ptr` is discarded harmlessly.
- **First, the statement whole** (spec 080 D1, PR 3c; INSERT … SELECT within one database since PR 3d, its SELECT's columns written as themselves; a MERGE whose source is in the catalog since PR 4a, `NodeWriter::WriteMerge`, in T-SQL's WHEN shape only). An UPDATE / DELETE whose WHERE and SET the writer renders (`pushdown/mssql_node_writer_dml.cpp`; the catalog's dry run `WriteDmlPushdown` decides everything, RemoteExecute cannot hand a DML back) is replaced by the rewriter with `mssql_dml` (`dml/mssql_dml_function.cpp`, PR 3b), and only what it vetoes takes the two ways below: `SELECT * FROM mssql_dml(...)` runs the T-SQL once at InitGlobal on a `MSSQLStatementConnection`, no rowids travel, and the result is the native `Count`. Its bind keeps what a SELECT would lose: `CHANGED_ROWS`, and DuckDB's write rules through `RegisterDBModify`, so its handle reads like a native UPDATE's (`StreamsByDefault` answers no). Since DuckDB #26880 the planner decides no consumption mode (the `ResultEagerness::FORCED` this bind set is gone): a submitted write, native or the vehicle, runs and waits at its count until its consumer settles it, and a dropped one is rolled back when it joined the statement's transaction (#451: UPDATE / DELETE always, an INSERT under `mssql_insert_use_bcp = false`; by default an INSERT commits on its own and stays) -- `test/cpp/test_dml_vehicle.cpp`. A run-once latch shared by the bind data's copies, a bind data that never serves a prepared statement twice and a function the common-subplan optimizer never folds keep it to one execution per execution; a source initialised again (a recursive CTE) is refused by name. A statement that may change the schema is refused (`mssql_exec` is for those).
- **Otherwise, UPDATE / DELETE reach the server one of two ways** (spec 080 D3). With a rowid key, up to `mssql_dml_stage_threshold` rows as VALUES-JOIN statements (`MSSQLStageSwitch` holds the rows in a spilling `ColumnDataCollection` until the count decides); past it, and always for a table with **no** usable key, through a session `#stage_<uuid>`: created by `SELECT … INTO … UNION ALL` from the target (its types and collations, no IDENTITY; rowversion as `binary(8)`), filled by INSERT BULK on the statement's own connection (`BulkLoadSession` adopted as pinned, so it never releases it), then ONE `UPDATE/DELETE … JOIN #stage` and a DROP, inside the statement's server transaction, whose ROLLBACK also drops the stage on failure. A table with no key is keyed by every column (rung 3): DuckDB's binder appends `GetRowIdColumns()` ids that must be virtual (≥ `VIRTUAL_COLUMN_START`), so the entry exposes one hidden virtual column per physical column at `MSSQL_KEYLESS_KEY_START + i`, named like it (a name resolves to the physical column first, so they cannot be referenced), and the scan maps them back. Rung 3 is planned only when the plan under the DML is projections over the table's own catalog scan whose every filter encodes server-side and nothing volatile is computed — the server then selects the same rows as DuckDB — and its join matches string columns by bytes as well, so rows equal only under the collation keep their own values.
- **A MERGE runs on the server, always, or is refused by name** (spec 080 D4). One whose source is in the catalog is pushed whole by the rewriter (PR 4a). Every other one is **staged** (PR 4b, `dml/merge/`): `MSSQLOptimizer::PreOptimizeRoot`, registered as the optimizer extension's *pre*-optimize hook, replaces the binder's `LogicalMergeInto` before DuckDB's own optimizers reorder the join or push its conditions into the target's scan. `mssql::RewriteMerge` keeps the source subtree and drops the join and the target's scan; the ON condition is the join's conditions plus the filters the binder pushed onto the target's side. Each action expression is inlined through the binder's projection and split. A largest part over the source alone becomes a `#src` column computed by a projection over the source, a part over no column is folded, and what touches the target is written by `FilterEncoder` through a two-relation `ColumnResolver` (`[t].[col]`, `[s].[cN]`). `MSSQLLogicalStagedMerge` → `MSSQLPhysicalStagedMerge` → `MSSQLStagedMerge` then creates `#src_<uuid>` by `SELECT … INTO … UNION ALL` (no IDENTITY, every column nullable), fills it through `MSSQLSessionStage` (the D3 stage's connection / bulk-load / failure handling, shared with `MSSQLStagedDml`), runs one MERGE through `ExecuteDmlBatch`, and drops `#src`, all inside the statement's server transaction. A source value compared directly with a target column is staged in that column's type and collation (a code-page `char` / `varchar` as `nvarchar(max)`, so it compares in Unicode); any other in its CTAS type. With DuckDB's optimizer off the hook never runs, and `MSSQLCatalog::PlanMergeInto` refuses: there is no client-side MERGE for a catalog table.

- **The rowid key is chosen, not assumed** (spec 077 W1). The discovery statement returns every unique index on the table — the primary key is one of them — filtering in SQL on nothing but `is_unique`; `ChooseRowIdKey` (`catalog/mssql_rowid_key_choice.hpp`, header-only, unit-tested) takes the primary key if usable, else a usable unique index in a documented order (single-column identity key, fewest key columns, narrowest, lowest `index_id`). Usable: not filtered, not disabled, every key column NOT NULL, and no key column whose value cannot be matched — the lossy-read types (`sql_variant`, `hierarchyid`, #354) and `time(7)`/`datetimeoffset(7)`, whose read keeps microseconds (`IsRoundTripExactForKey`, which rung 3 asks too). `datetime` is usable since spec 080 W3 (#358): `KeyComparand` converts the VALUES side through `datetime2(7)` to `datetime`, and a `#stage` column is `datetime`, so the value lands on the stored 1/300 s tick. An unusable primary key falls through; a rejected candidate is kept with its reason and the refusal names it. The UPDATE/DELETE key join compares a `char`/`varchar` key column under a `SQL_` collation against its value converted back to the column's own type and collation (`PKColumnInfo::KeyComparand`): the value travels as `N'…'`, and compared as nvarchar such a column follows Unicode rules (`'Straße'` = `'Strasse'`) that its unique index, under the non-Unicode sort order, does not — so the join would match rows the index holds apart. Cost measured server-side: cheaper than the old primary-key-only query on the test database (38 vs 151 µs — two joins gone), 6 µs (14%) more than a join-less primary-key-only form on a 3000-table catalog.
- **A column has two names** (issue #572). `MSSQLColumnInfo::name` is the server's and is what every statement the extension sends names; `duckdb_name` (`mssql::DuckDBColumnNames`, `catalog/mssql_column_names.hpp`) is what the entry's `ColumnList` holds -- the server's but for a case-sensitive table's columns that differ only in case, which take the first `_N` no column of the table is named (DuckDB's names are case-insensitive). The scan's read paths go by position, so they never meet the DuckDB name (the whole-statement SELECT writer does: it sends a suffixed column's DuckDB name as its result alias); what matches a written name -- the 079 writer's `FindColumn` / `TargetColumn`, ALTER TABLE, COPY's column mapping -- matches `DuckDBName()` and renders `name`.
- **Bind anchors** are the lifetime mechanism. DuckDB's catalog API returns `optional_ptr<CatalogEntry>` (non-owning). Between `LookupEntry` returning that raw pointer and our extension code running, a concurrent `Invalidate()` could drop the entry. `MSSQLBindAnchors` stashes the `shared_ptr` into a per-ClientContext list at lookup time; DuckDB calls `QueryEnd()` after the query, dropping the anchors. While the query runs, the entry survives any concurrent invalidate.

### Staged MERGE (spec 080 PR 4b)

```mermaid
flowchart LR
    B["binder: LogicalMergeInto<br/>→ projection → join(source, target)"] -->|pre-optimize<br/>RewriteMerge| L["MSSQLLogicalStagedMerge<br/>T-SQL MERGE … USING #src"]
    L --> P["projection: #src columns<br/>(DuckDB computes)"]
    P --> S["the source, untouched"]
    L -.->|physical| X["MSSQLStagedMerge:<br/>SELECT … INTO #src · INSERT BULK ·<br/>MERGE · DROP (one server transaction)"]
```

### Singleflight first-load

```mermaid
sequenceDiagram
    participant T1 as Thread A
    participant T2 as Thread B
    participant TS as MSSQLTableSet
    participant SQL as SQL Server

    T1->>TS: GetEntry("dbo.orders")
    Note over TS: entry_mutex_ held
    TS-->>T1: not in entries_, not in attempted_<br/>insert "dbo.orders" into loads_in_progress_
    T1->>SQL: SELECT metadata FROM sys.* (round trip)
    T2->>TS: GetEntry("dbo.orders")
    Note over TS: entry_mutex_ held
    TS-->>T2: in loads_in_progress_ → cv.wait()
    SQL-->>T1: rows
    T1->>TS: entries_.emplace("dbo.orders", entry)
    T1->>TS: loads_in_progress_.erase("dbo.orders")
    T1->>TS: load_cv_.notify_all()
    T2->>TS: re-check entries_ → found!
    TS-->>T2: same shared_ptr as T1
```

### Bind anchor lifecycle

```mermaid
sequenceDiagram
    participant Q as Query
    participant SE as MSSQLSchemaEntry
    participant TS as MSSQLTableSet
    participant BA as MSSQLBindAnchors<br/>(ClientContextState)
    participant Inv as Invalidator thread

    Q->>SE: LookupEntry("orders")
    SE->>TS: shared_ptr<MSSQLTableEntry>
    SE->>BA: AnchorTable(entry)
    SE-->>Q: optional_ptr (raw)
    Q->>Q: bind + plan + execute…
    Inv->>TS: Invalidate() — entries_.clear()
    Note over TS: entry's last non-anchor ref is gone, but BA still holds shared_ptr → entry stays alive
    Q->>Q: execute finishes
    Q->>BA: QueryEnd(context)
    BA->>BA: drop all anchors → ~MSSQLTableEntry runs here
```

---

## Layer 4 — Cache & registries

```mermaid
classDiagram
    class MSSQLMetadataCache {
        +GetTableMetadata(schema, name)
        +Invalidate(schema, name)
        +Refresh()
        -ttl
    }
    class MSSQLStatisticsProvider {
        +GetTableStats(table) TableStats
        +GetColumnStats(col) DistinctStats
        -cache_ttl
    }
    class CatalogToken {
        +Acquire(request) Token
        +Get(budget) Token
        -token, expiry, binding (step, oid, tid)
        -one refill at a time, 30 s pause
    }
    note for CatalogToken "Spec 096 D0b:<br/>one per MSSQLCatalog,<br/>shared with its pool factory;<br/>nothing shared across catalogs"
```

- **What the catalogs keep is one pool an instance** (spec 102 D6b, `mssql::MetadataPool`, an `ObjectCache` entry DuckDB
  does not evict), reserved within `memory_limit` (tag `EXTENSION`; an estimate about a tenth below the heap measured).
  The count is a member of the object it counts (`mssql::CountedBytes`), so whatever drops the object gives it back; a
  copy counts nothing until a cache keeps it. A bulk load reserves as it reads, before it publishes.
  - **`mssql_catalog_cache_limit` set:** what passes it is dropped, the expired first, then the least recently used. Two
    `mssql::Kept` values a table: the `MSSQLTableEntry`, built again from the metadata with no round trip, and the
    metadata's columns and rowid key (`MSSQLTableColumns`), read again by the table's own query, or by the
    whole-catalog one under a listing. **Unset:** only the expired go. Reserving drops nothing but the expired either; a load
    `memory_limit` has no room for is refused, naming the setting. A refused listing gives back what
    it added, nothing that was there before.
  - **A drop is no invalidation.** The table's name, row count, kind and oid stay, so a lookup knows it exists whatever
    the name lists say, `duckdb_tables()` shows the same oid, and the invalidation epoch does not move.
  - **What a query holds is never evicted** (`MSSQLBindAnchors`; a plan has raw pointers only): it would free nothing and
    be read again. A refused listing does give up what it added, held by another query or not; who holds a value still
    reads it through its slot (`Kept::Get`), and a listing that got no slot for a table is not published as complete. A
    listing holds the columns it loaded until QueryEnd -- DuckDB asks for one schema at a time, and each would read the
    whole catalog again --, so it may pass the limit until then; QueryEnd trims.
  - **Lock order: any lock of ours, then the pool's.** The pool destroys what it drops after releasing its own.
  - **A listing reads and walks under one hold of `mutex_`** (`MSSQLMetadataCache::ListTables`): between a load and a walk
    another thread's load could drop what the first had read.
- **The TTL** (`mssql_catalog_cache_ttl`) holds for a table entry, a listing and a name not found alike, from when the
  metadata was read. **-1 keeps nothing between statements:** a statement reads into its transaction's own layer, as an
  explicit transaction does (`MSSQLCatalog::UsesTransactionMetadata`), and nothing is published at its end.
- **A transaction's own layer** is never dropped, for the transaction binds to it; its bytes keep to the operator budget
  (`mssql::TransactionMemory`: `operator_memory_limit`, `memory_limit` when unset), and what does not fit is refused.
- `MSSQLMetadataCache` is incremental and lazy. `GetTableMetadata` **copies** the metadata out under the cache mutex — the previous raw-pointer return escaped the lock and raced `Refresh` / bulk reloads freeing the map node (issue #178 review finding).
- **Locking invariant (issue #178)**: ONE cache-wide `mutex_` guards `schemas_` and everything reachable through it (tables, columns, load states), plus `state_` / `database_collation_`. Loads hold it across their SQL round trip so partial state is never visible — concurrent metadata loads serialize by design. `ttl_seconds_` / `metadata_timeout_ms_` are atomics (written per-lookup by `EnsureCacheLoaded`, read by loaders mid-query while the mutex is held). The pre-#178 split (`mutex_` for Refresh/HasSchema, `schemas_mutex_` for everything else) let `Refresh()` free the whole map under a reader — TSan-confirmed UAF.
- `MSSQLStatisticsProvider` returns stats by value; no raw-pointer hand-out.
- **TTL ownership and the listing exemption.** `mssql_statistics_cache_ttl_seconds`
  is a SESSION setting; the provider is ONE object per catalog. So every read
  passes its TTL in as an argument and nothing writes it back — a mutable
  catalog-wide TTL next to a per-session setting produced the same cross-session
  leak twice (one session's `SET` governing another's plans). The mutable knob
  has been removed so the type cannot express it.
  A count loaded by the CATALOG (`PreloadRowCount`) is exempt from ageing on the
  table-LISTING path only (`MSSQLTableEntry::GetStorageInfo` opts in): it is
  refreshed by invalidation, not by time, and ageing it out costs a connection +
  DMV query per table on a catalog that just loaded every count in one query.
  The exemption is opt-in per read, NOT a property of the entry — making it
  unconditional exempted every entry the cache holds in practice, so the TTL
  governed nothing and the DMV re-read became unreachable.
- **Its row counts reach the planner through `TableFunction::cardinality`, not
  through `TableStorageInfo`** (roadmap v0.3.0 "step 0"). `MSSQLTableEntry::
  GetStorageInfo` has filled `TableStorageInfo::cardinality` since spec 023, but
  DuckDB reads that for a *table* scan; an MSSQL scan is a TABLE FUNCTION, and
  the optimizer asks the function's `cardinality` callback instead. With the
  callback unset every MSSQL scan planned as **~1 row**, so a 200000-row and a
  50-row table were indistinguishable and join order around them was arbitrary.
  `MSSQLCatalogScanCardinality` (`table_scan.cpp`) closes that, and is
  deliberately **cheap and non-throwing**: it runs per scan inside the optimizer,
  so unlike `GetStorageInfo` it never acquires a connection — statistics cache
  first (`TryGetCachedRowCount`, refreshed by `PreloadRowCount` after a load),
  then the count the catalog already loaded with the table metadata. It returns
  **no estimate when the count is 0**, because 0 cannot be told apart from
  unknown: a VIEW has no `sys.partitions` rows and reports 0 while returning
  millions, and claiming 0 would make the planner choose it as a build side.
  Gated by `mssql_enable_statistics`, which until this callback was read by
  nothing.
- **Filter selectivity has to be applied by the scan, because our own pushdown
  hides the filters from DuckDB.** `RelationStatisticsHelper::ExtractGetStats`
  walks `get.table_filters` and applies either a stats-derived selectivity or
  `DEFAULT_SELECTIVITY` (0.2). `ComplexFilterPushdown` encodes each predicate
  into `complex_filter_where_clause` — a **string** — and erases it from the
  plan, so `table_filters` is empty and the estimator applies NOTHING. Verified
  live: `WHERE id < 100` over 200000 rows, inside a join so the join-order
  optimizer runs, still estimated 200000. The cardinality callback therefore
  applies DuckDB's own 0.2 itself. `top_n` is reported as `max_cardinality`, but
  is **reported, not consumed**: that field is read only by
  `StatisticsPropagator`, which runs before the EXTENSION stage where
  `MSSQLOptimizer` sets `top_n`, and `LogicalGet::EstimateCardinality` discards
  it — only the estimate clamp can take effect. **This is a stopgap that must be deleted** once single-column
  predicates reach `pushdown_expression` and survive as EXPRESSION_FILTERs in
  `table_filters` — DuckDB would then apply selectivity and doing it here too
  would double-count. The W1 split means that arrives in TWO steps (non-string
  predicates first, string-column ones only after spec 061); the stopgap keys on
  `complex_filter_where_clause`, which holds exactly what
  `ComplexFilterPushdown` still claims, so it stays correct across the
  intermediate state and is removed in one step at the end. It is the second cost of the shadowing described in
  `table_scan.cpp`'s reachability note (PR #269): the dead callback is one
  symptom, a planner that cannot see any predicate **our pushdown encodes** is
  the other. What the encoder REFUSES is regenerated by
  `FilterPushdown::PushdownGet` and is estimated normally — so the blind spot is
  exactly the successful pushdowns.
- An Azure AD token is each catalog's own (`CatalogToken`, spec 096 § D0b), shared-owned by the catalog, its pool factory and any acquisition in flight. It replaced the process-wide `TokenCache` (spec 047 FR-012 had namespaced it by `DatabaseInstance*`), under which two catalogs on one secret shared one token. `Get` hands out the held token until five minutes before its expiry, refills it one acquisition at a time (a login beside a token with more than a minute left never waits; one without waits for the refill in flight, for its own token budget at most, then makes one acquisition outside the lane; a pool login's token is kept only if it expires later than the held one), absorbs a failed refresh while more than a minute is left and then pauses the source 30 s (as after a token that arrived already inside the margin: a managed identity's endpoint hands out its cached one until it expires), and holds the catalog to the step and the principal (`oid`, `tid`) of its first token. A `credential_chain` is a list of several `TokenSource`s (§ D6): until the catalog is bound the list is built `SourceMode::Choosing` (its last step `Outright`: nothing would follow it) and run in the order written, `Unavailable` passing to the next step and `Failed` ending it; once bound, it is built `Outright` and only the bound step's source is run, so no later acquisition falls through to another identity. The token is wiped (`OPENSSL_cleanse`) when replaced and when the catalog goes.
- Result streams (large `mssql_scan` results) live in `MSSQLCatalog::active_streams_`, keyed by a UUID handle that bridges Bind-time stream creation and InitGlobal-time consumption (spec 047 US3). Since spec 075 that bridge is the **fallback** only: Bind learns the shape from `sp_describe_first_result_set` (or from `sp_prepare`'s answer with `prepared := true`) and the query runs at InitGlobal; a statement the server cannot describe still executes at Bind and registers its stream here. Inside a transaction every scan of a catalog drains at init under the materialize lock of the connection it shares (`MSSQLCatalog::MaterializeMutexFor`: the transaction's own mutex, held by nothing outside it -- one lock per catalog serialised the transactions of every DuckDB connection, issue #409 -- or the catalog's in autocommit on a pool of one), and the optimizer flags the catalog scans of any catalog the plan also **sinks into** (COPY, INSERT, CTAS, UPDATE, DELETE, MERGE — the last three since spec 080 PR 1) for materialisation, because the sink's batches go down the same pinned connection.
- Pushed filters (spec 076): the encoder registers each constant in a `mssql::SqlParamSet` on the way through — `EncodeConstantValue`, declared from the column by `DeclarationForColumn` — and `TableScanInitGlobal` wraps the statement with `ExecuteSqlRequest`, an `sp_executesql` RPC call whose values are encoded from their declared types (spec 083); the plan-time complex filters keep their set on the bind data (`complex_filter_params`, serialised with the clause, values included). One statement text per filter shape, one server plan, and no outer batch for the server to compile per call. A constant compared with a `datetime` column is not the constant as written (issue #426): the scan reads that column's 1/300 s ticks truncated to the microsecond, so the encoder sends the tick that decides the comparison (`DateTimeEncoding::DatetimeTickBound`, the inverse of `ConvertDatetime`), declared `datetime`, and the server's comparison in the column's type is DuckDB's over the values read. A `datetime` column meets on the server only such constants and other `datetime` columns; any other operand (a `datetime2` column, a CASE over it) keeps the predicate in DuckDB. `time(7)` / `datetimeoffset(7)` read with the 100 ns digit truncated, so a comparison with a constant goes as the range of stored values read as it (`TruncatedReadComparison`), and nothing else meets them on the server. Two more types the server compares its own way (issue #639): it orders a `uniqueidentifier` by its own byte groups, so a UUID meets the server for `=` / `<>` / IN only and its ranges stay in DuckDB; it compares a `binary` / `varbinary` with the shorter value padded by zero bytes (`0x01 = 0x0100`), so a BLOB's comparisons are sent in DuckDB's terms -- `=` with the lengths pinned (`DATALENGTH(a) = DATALENGTH(b)`), a range with the lengths deciding a tie, IN as pinned equalities (`ServerComparisonOf` / `ComparisonSql` / `InSql`, the `rowid` of a binary key included). The staged UPDATE / DELETE join pins a binary or string key column's length for the same reason (`MSSQLStagedDml`'s `MatchCondition`: the string's byte match through varbinary pads too), in each of its three forms; only a table with no unique key can hold both values.
- A fresh table's first touch (spec 076 W2): `GetTableMetadata` sends one batch of three statements -- the object row (type, row count, shape; spec 084 D1, so the row count is computed once and not once per column), its columns (`COLUMN_DISCOVERY_SQL_TEMPLATE`) and `RowIdKeyInfo::DiscoverySqlTemplate()` -- and routes the result sets by ordinal: the key off the third (17-column rows — every unique index with its key columns and flags, spec 077 W1). A table is found when the object row AND at least one column arrive (a synonym or procedure resolves through `OBJECT_ID` but has no columns), so `MSSQLTableMetadata` carries `pk_info` / `pk_loaded` and `MSSQLTableEntry` is constructed with the key. The bulk loads (preload, listings, `mssql_refresh_cache`) carry every table's key the same way (spec 084 D5), so an entry is always born with it.
- A system-catalog scan filtered by table (DuckDB #27930, `MSSQLSchemaEntry::Scan(ClientContext &, SchemaScanInfo &)`): the names a `table_name` filter pins (`=`, `IN`, an `OR`, also under DuckDB's optional-filter wrapper; at most `MAX_LOOKED_UP_NAMES` lookups per scan, names times the schemas DuckDB asks about, counted by `MSSQLCatalog::GetSchemasForScan` into the query's `MSSQLBindAnchors`, `catalog/mssql_entry_name_filter.hpp`) go through `MSSQLTableSet::GetEntry`, the first touch above, so `duckdb_tables()` / `duckdb_columns()` asked about one table load that table, not the schema. A `table_oid` filter is answered from the entries already built (`ScanBuilt`; by a listing when the pool dropped one): an entry gets its oid when it is built, one built again after an invalidation a new one (after a drop by the pool, the same), so nothing unbuilt can carry it. DuckDB re-checks every entry handed back, so the candidates only have to be a superset. Two things keep the answer equal to a listing's: an entry a bind built under another spelling of the name (a case-insensitive collation) is not handed back (`MSSQLTableEntry::NamedAsOnServer`, from `o.name` in the object row), and outside a transaction the found entries' counts are preloaded into the statistics provider, as the listing preloads them, so the scan's storage info does not query per table. A name not found is remembered in `absent_tables_`, as a bind's miss is. `schema_name` filters (DuckDB #27291) need nothing from the catalog: DuckDB drops the other schemas before asking. On the server, every read of the catalog views narrowed by schema still reads all schemas' rows (measured: 1222 on another schema's uncommitted CREATE for `sys.objects`, `sys.tables`, `sys.columns`, `sys.indexes`; only `OBJECT_ID` by name does not), so a lookup by name is the one path that does not wait for other sessions' DDL.
- The bulk loads (spec 071 W2, spec 084 D1/D5/D6): `LoadObjectsAndColumnsLocked` is the one shape behind the whole-catalog load (listing, `mssql_preload_catalog(db)`, `mssql_refresh_cache`) and the one-schema preload -- one batch, three result sets (the objects with row count and shape, their columns, their unique-index keys), grouped on `object_id` client-side, published only after the batch returns (#317). The row count is computed once per object: from one pass over `sys.dm_db_partition_stats` into a table variable `@rc` for an unfiltered whole-catalog load where `VIEW DATABASE STATE` is held (a 1205 inside it is rethrown for the retry; not on Fabric / Synapse; never inside a transaction, where it would run in the user's server transaction), else `OBJECTPROPERTYEX` per object. Objects without columns are not published and columns without an object are dropped (the statements can disagree under concurrent DDL).
- The per-table metadata queries — object row, columns, keys, row count — carry the schema and table names as `sp_executesql` parameters (`@s sysname, @t sysname`; `query/mssql_sql_params.hpp`; an RPC call since spec 083, `BuildExecuteSqlRequest`), so their text is one fixed string per shape and the server keeps one plan for every table instead of compiling one per first touch (#334).

### Cache invalidation

Existence and column metadata are cached in **two layers**, both filled lazily on first access:

1. **`MSSQLMetadataCache`** (this layer) — schema list, each schema's table/view list, and per-table column metadata.
2. **Schema table sets** (Layer 3 — `MSSQLTableSet` on each `MSSQLSchemaEntry`) — the bound `MSSQLTableEntry` objects DuckDB resolves names against; built from layer 1 the first time a table is read.

Both layers must be invalidated together. Invalidating only `MSSQLMetadataCache` is not enough once a table has been read: its bound `MSSQLTableEntry` survives in the schema's table set and would still satisfy a `CREATE TABLE IF NOT EXISTS`. `MSSQLCatalog::InvalidateMetadataCache()` does both (lazy — reload deferred to next access); `RefreshCache()` is the eager variant that reloads in one round-trip.

```mermaid
flowchart TD
    A["DuckDB catalog DDL<br/>CREATE / DROP / ALTER TABLE db.dbo.t"] --> X{{"cache marked stale"}}
    B["mssql_exec('db', 'DROP / CREATE / ALTER ...')<br/>raw T-SQL DDL (#151)"] --> X
    C["mssql_refresh_cache('db')<br/>eager full reload"] --> X
    D["TTL expiry<br/>when mssql_catalog_cache_ttl is set"] --> X
    X --> MC["MSSQLMetadataCache invalidated"]
    X --> TS["schema table sets invalidated<br/>(bound MSSQLTableEntry evicted via graveyard)"]
    MC --> N["reload from SQL Server<br/>on next access"]
    TS --> N
```

Statements run through `mssql_exec()` are plain T-SQL — DuckDB never sees them, so it cannot invalidate the cache on its own. Spec/issue **#151**: `mssql_exec()` detects DDL keywords (`CREATE`/`DROP`/`ALTER`/`TRUNCATE`/`RENAME`/`EXEC`) and calls `InvalidateMetadataCache()` after a successful run. `INSERT`/`UPDATE`/`DELETE` do not invalidate anything, so transaction-pinned DML through `mssql_exec()` is unaffected.

The auto-invalidation is gated by the `mssql_exec_invalidate_cache` setting, which **defaults to `false`** (matching the Postgres extension's `postgres_execute`): by default `mssql_exec()` does not touch the cache and the caller invalidates at a chosen granularity with `mssql_invalidate_cache(catalog [, schema [, table]])`. Set the flag `true` to auto-invalidate after `mssql_exec()` DDL. A catalog table scan the server refuses with 207 / 208 (a cached column or the table gone: changed by another client) drops that table's entry the same way and asks for the statement to run again (`RefuseStaleTable`, issue #570; the statement's server error numbers ride in the exception's extra info, `MSSQL_SERVER_ERROR_NUMBERS`). A view that no longer compiles on the server (207 / 208 followed by 4413) is not dropped: re-reading its columns would fail the same way, so the error says to fix the view there.

| Granularity | Catalog call | Metadata cache | Table set |
|---|---|---|---|
| catalog | `InvalidateMetadataCache()` | all schemas + all columns | every schema's bound entries |
| schema | `InvalidateSchemaTableSet(schema)` | schema table list + that schema's columns | schema's bound entries |
| table | `InvalidateTableEntry(schema, table)` | that table's columns + `InvalidateSchemaTableList` (existence only) | `InvalidateEntry(table)` (one entry) |

Per-table is the cheap one: `InvalidateSchemaTableList` re-checks the table list (existence) **without** dropping any other table's column metadata, and `MSSQLTableSet::InvalidateEntry` evicts only the one bound entry — so a single `ALTER`/`DROP`/`CREATE` against a huge preloaded schema re-fetches just that table's columns, not the whole schema's.

```mermaid
sequenceDiagram
    participant U as DuckDB
    participant C as Catalog cache
    participant S as SQL Server
    U->>C: SELECT ... FROM db.dbo.t
    C->>S: load metadata (lazy)
    C-->>U: rows — t now cached and bound
    U->>S: mssql_exec('db', 'DROP TABLE dbo.t')
    Note over C: DDL detected → InvalidateMetadataCache()<br/>metadata + table sets marked stale
    U->>C: CREATE TABLE IF NOT EXISTS db.dbo.t AS ...
    C->>S: existence re-checked (cache stale) — table gone, so CREATE runs
    U->>C: SELECT ... FROM db.dbo.t
    C-->>U: rows ✓ (returned "Invalid object name" before the #151 fix)
```

### Inside an explicit transaction (issue #380)

**Invariant: the shared caches hold committed state only.** Both layers above,
and the statistics provider, are one object per catalog, read by every DuckDB
connection. A transaction's pinned connection sees its own uncommitted DDL; a
pool connection does not, and waits on its schema locks. So inside an explicit
transaction the catalog:

- **reads** the shared layers, except for the names the transaction changed;
- **never writes** them: a miss is loaded on the pinned connection into
  `MSSQLTransactionMetadata` (`catalog/mssql_transaction_metadata.hpp`), which the
  `MSSQLTransaction` owns — its own `MSSQLMetadataCache`, the table entries built
  from it, the names it found absent, the schemas it listed;
- **invalidates** them as before, and records what it changed
  (`MSSQLCatalog::NoteTransactionChange` — CTAS, COPY into a new table, catalog
  DDL, `mssql_exec` DDL under `mssql_exec_invalidate_cache`, `mssql_invalidate_cache`);
- at COMMIT or ROLLBACK, **forgets** those names in the shared layers
  (`ForgetTransactionChanges`) and drops its own layer with the transaction. The
  pinned connection goes back to the pool and the next statement is ordinary
  autocommit.

`mssql_refresh_cache()` and `mssql_preload_catalog()` are **refused** once the
transaction has used **any** attached MSSQL catalog: both are bulk writes into the
shared layers, and such a transaction may hold uncommitted state on the server. A
transaction that has touched no MSSQL catalog at all — one wrapping unrelated
DuckDB work in `BEGIN … COMMIT` — has no pinned connection and nothing
uncommitted anywhere, so the load is ordinary committed state and is allowed
(review of #382). The test is deliberately not per-catalog: two ATTACHes of one
DSN under different aliases are independent catalogs with independent pools, so
uncommitted DDL through alias A would be invisible to a check on alias B, and a
pool connection on B would then block on A's schema lock until
`mssql_metadata_timeout` — the #380 hang itself.
`mssql_invalidate_cache()` is allowed either way.

**A load does not queue for a lock** (`MetadataRequest`, not on Fabric Warehouse
or Synapse). It has to read on the pinned connection, the only one that sees the
transaction's own uncommitted DDL and on a pool of one the only one there is; and
a load that waited there held a key of a system table while it queued on a row
another session's DDL holds, a deadlock cycle in which the load, having written
nothing, was the victim and the user's whole transaction rolled back. So every
load runs under `SET LOCK_TIMEOUT 0` inside `sp_executesql`, which ends with the
call: a held row answers 1222, which ends the statement and leaves the transaction,
the load holds nothing while it is away, and it reads again until
`mssql_metadata_timeout`. The wait for another session's DDL is still there, spent
outside the lock. It needs no permission, unlike the row-count DMV. READ UNCOMMITTED
is no way out (measured): it shows another session's uncommitted table, hides a live
one that session is dropping, and for a `db_datareader` login waits all the same. A
bind's load reads one table's rows and almost never meets a held one (2 retries in
2973 loads under 12 workers of DDL); a listing reads every object (172 of 288 loads
retried, no slower on average). What it gives up: the deadlock monitor sees no cycle
through a load, so two transactions with uncommitted DDL, each listing the catalog,
both wait out the timeout and both fail, where one used to be rolled back in seconds
and the other went on; at `mssql_metadata_timeout = 0`, which means no limit, they
wait until the user interrupts one (the pauses ask `ClientContext::IsInterrupted` in
50 ms slices, the context passed down every load; a schema lookup DuckDB makes with no
context sleeps plainly). The retries run under the cache-wide `mutex_`, as the queued
read did: while one load waits on another session's DDL, every other load of this
catalog waits on the mutex, now for the whole retry window rather than one read. A CTAS, DDL or a table's first read needs no listing and does
not wait for another transaction's uncommitted DDL. COPY's target
check and a raw scan's describe also read the catalog on the pinned connection, and
queue as before. A 1205 on a load (a platform without the SET) is reported in a
transaction, not rerun, because the server has rolled the transaction back.

**At the end of the transaction, what it loaded is published** (issue #383,
`MSSQLCatalog::PublishTransactionMetadata`). On its own the rule above made a
workload that runs everything in transactions (DuckLake) load each table's
metadata once per transaction — the shared cache was never filled. At COMMIT and
ROLLBACK, what the transaction loaded on its pinned connection and did NOT
change is committed state, already in memory: it is put into the shared
metadata cache — with the schema list it loaded, since loading that list clears
the schema map — and nothing is sent to the server (review of #386: the reload
this replaced ran a metadata query on COMMIT's path, where another session's
uncommitted DDL could hold it until `mssql_metadata_timeout`, or two aliases of
one database deadlock one session). Withheld: what the transaction changed
(forgotten, as before), everything after a change it cannot see through
(`mssql_exec` DDL), everything under READ UNCOMMITTED (its reads may be
another session's uncommitted state), names the table filter hides, and
everything when the shared cache was invalidated while the transaction ran —
`MSSQLMetadataCache::GetInvalidationEpoch`, read when the transaction first
loads, compared by `PublishTableMetadata` under the cache mutex. That last rule
is deliberately coarse: it withholds a DDL transaction's reads along with its
changes (an ALTER forgets the whole schema's columns), and a DDL-free
transaction, the common one, is unaffected. The row count travels with the
table: the planner reads the catalog's copy first, and a 0 there would plan
every later scan estimate-less (review of #386). It is a count read under the
transaction, as stale as one an autocommit load takes, and refreshed the same
way (invalidation, TTL). A transaction's lookup reads the shared **metadata** cache too,
after the table filter and before going to the server; the entry built from it
goes into the transaction's OWN layer. Since spec 084 D5 the entry is born with
its rowid key: every load that publishes a table's columns -- the single-table
batch, the bulk loads, `mssql_refresh_cache` -- carries the key in the same
batch, so no key is discovered later, on any connection, and a failed load
caches nothing. A miss there is never a "does not exist": autocommit re-queries a name a
loaded listing lacks, and so does the transaction.

```mermaid
flowchart TD
    Q["bind db.dbo.t inside BEGIN … COMMIT"] --> L{"in the transaction's<br/>own layer?"}
    L -- yes --> E["entry"]
    L -- no --> C{"t changed by<br/>this transaction?"}
    C -- no --> S{"shared entries:<br/>hit or known absent?"}
    S -- yes --> E
    S -- miss --> M{"shared metadata<br/>cache: loaded?"}
    M -- yes --> T["entry into the<br/>transaction's layer"]
    T --> E
    M -- no --> P
    C -- yes --> P["load on the PINNED connection<br/>into the transaction's layer"]
    P --> E
    X["COMMIT / ROLLBACK"] --> U{"shared cache invalidated<br/>since the first load?"}
    U -- no --> G["publish what it loaded and<br/>did not change (in memory)"]
    U -- yes --> F
    G --> F["shared layers forget<br/>the changed names"]
```

Why not load into the shared layers from the pinned connection DURING the
transaction, which is the obvious fix: measured, it leaks. After ROLLBACK a
table created in the transaction stayed bound as a phantom, and a second
connection found the uncommitted table in the cache while the transaction was
open, then hung reading it. Publication at the end avoids both: a changed name
is never published, and nothing is visible to others before the transaction
has ended. Other paths that used to reach the pool from inside a transaction
follow the same rule: the schema list load goes on the pinned connection (the
rowid key needs no query of its own since spec 084 D5: it comes with the
table's metadata), and the storage info a table listing asks
for uses the row count loaded with the entry instead of a DMV query per table
(on a pool of one that query waited `mssql_acquire_timeout` for every table).

---

## Layer 5 — Codec (spec 045)

**Single-byte text is transcoded on the client (spec 092), or else published verbatim (issue #224).**

DuckDB `VARCHAR` is UTF-8 by contract. SQL Server's `CHAR` / `VARCHAR` / `TEXT`
carry bytes in the column's own code page, and with `UTF8SUPPORT` negotiated a
UTF-8-collated column and a CP1252 one arrive as the **same TDS type** — only
the collation tells them apart. `ColumnMetadata::code_page` says which: the stream
sets it once per column, after COLMETADATA and only when its catalog transcodes
(`mssql_client_transcode`, fixed at ATTACH), from the wire's collation
(`code_page::ResolveWireCodePages`). The TDS parser leaves it null, so that layer
does not link the codec module.

With no page the bytes are copied through unchanged rather than validated:
`client_transcode` off, or a collation newer than the tables. Validating would cost
the scan's hot path to make a hand-written `mssql_scan()` fail loudly, and the caller
writes the T-SQL and can write `CAST(col AS NVARCHAR(MAX))`. It is said **once per
stream**, over COLMETADATA, in `MSSQLResultStream::SurfaceWarnings` — a handful of
columns, never a per-row cost. It reaches `duckdb_logs` at `WARNING`, and
`mssql_warn_non_utf8_collation` turns it off.

Server INFO tokens — `PRINT`, `RAISERROR` at severity 10 or below, "Changed
database context" — go through `LogTdsInfo` at **`INFO`**, deliberately not
`WARNING`, so server chatter cannot dilute the collation warning. Severity
cannot be used to make that split, which is worth recording because it is the
obvious idea: measured against SQL Server 2025, `PRINT` is severity 0 and 5701
is *also* 0 on the wire (`sys.messages` calls it 10; severity 10 is sent as
class 0), while anything above 10 arrives as an ERROR token and never reaches
this path. The message number is what separates them, so number and severity are
both in the text.

That function is called **twice** per stream and is written for it: once at
`InitGlobal`, as soon as COLMETADATA is parsed, and once when the stream drains
— plus from the mid-stream failure handlers, so the notices immediately
preceding a server error are not lost with it.
The column warnings are one-shot (`collations_warned_`) and the INFO messages
resume from a cursor (`info_surfaced_`). The init-time call is not redundant —
a query that stops early never reaches the drain, so warning only there says
nothing for any `LIMIT`, which is the shape a code-page column is most likely to
be met by first.

Four decoders publish these bytes:

| path | decoder | when |
|---|---|---|
| staged, with a page | `code_page::DecodeChunkFromStaging` (`FinalizeKernel::CodePage`) | the ordinary scan: one `DecodeColumn` call per column of a chunk, the UTF-8 and every `string_t` |
| staged, without | `binary::DecodeChunkFromStaging` | one allocation and one copy, like `VARBINARY` |
| constant | `DecodeFirstValue`, through `code_page::DecodeFromTds` or `binary::DecodeFromTds` | a chunk whose values are uniform (`TryEmitConstant`) |
| per value | `string::DecodeFromTds`, which has a code-page arm | `TypeConverter::ConvertValue`: a composite rowid's STRUCT, INSERT…RETURNING |

The per-value decoders choose the C++ type they write by the value's length, so the vector's type is compared with
the wire's before the first row (`staging::RequireWritableTarget`, the stager's own rule: once a result set for
RETURNING, once a stream for a composite rowid) and a value must be as wide as its column declares
(`RequireDeclaredWidth`); the staged path resolves both once per column (spec 103 D1 - D3).

They share the staging arms (`P2StageBinary` / `PlpStageBinary` / `LobStageBinary`), with
`IMAGE` and `VARBINARY`, whose bytes land in a `BLOB`. The staged payload starts on a cache
line (`PayloadBuffer`), because `DecodeColumn` walks it from its start in blocks that are
multiples of 64.

**A chunk's string heap comes from `BufferAllocator`, so `memory_limit` accounts the output's
whole reservation, touched or not.** The kernels' one pass sizes it at 3 bytes per character,
so a code-page column counts twice against `STAGING_CHUNK_PAYLOAD_BUDGET_BYTES`
(`RowStager::Configure`): a chunk holds the characters a UTF-16 one does, and reserves the same
heap. The rest of what a stream holds in flight is DuckDB's memory too (specs 099, 102):
- **Allocated by DuckDB** (spec 102 D4). The token parser's buffer and the column staging are vectors over
  `mssql::HookedAllocator`, whose `MemoryHook` is the stream's `mssql::PooledMemory`: DuckDB's buffer allocator, which
  counts and evicts for what it gives, the new buffer beside the old one while a growth copies. The hook is declared
  before the buffers, so it outlives them; with none (the DuckDB-free tests and harnesses) it is `operator new`.
- **A connection's read buffer** (80 KB) comes the same way, from a hook of the connection's own
  (`mssql::ConnectionMemory`, set by the catalog's factory before Connect). Refused while the connection is being
  opened, it is not opened, and the pool says why.
- **The chunk's budget.** A chunk closes at the limit's share of one thread, a quarter of `max_memory / threads`
  (D3), never past the 32 MB budget.
- **The heap.** A heap whose bound DuckDB refuses is asked for again at what a second pass measures
  (`EmptyStringWithin`, D2).
- **A long row.** Its bytes leave the parser before its chunk's heap is allocated (`TokenParser::ReleaseRawRow`, D5).
- **Refusal.** One value past what the limit leaves is DuckDB's out of memory, worded for the user: a value is read
  whole, never cut short (D4).

A drain or a cancel discards what it reads and must not fail: from there on (`MemoryHook::NeverRefuse`; for a
connection, once it is open) what DuckDB refuses is allocated outside its pool.

**Rows held for a statement** -- a scan materialised in a transaction, an UPDATE's rows until their number says how they
go, RETURNING's -- are a `ColumnDataCollection` filled through `mssql::SpillingRows`: `Append` pins the chunk it fills up
to 2048 rows, so rows of long strings are given to it in parts of 4 MB, and DuckDB can spill them.

**The chunk a scan is drained through is `BufferAllocator`'s too** (spec 102 D7): a scan materialised in a transaction
and the rows of `INSERT … RETURNING` fill a `DataChunk` of the extension's own, whose strings were allocated uncounted.
The backup reader's own chunks are not moved yet: part of their bytes is in its reservations (085 D17) already.

**One allocator in the process** (spec 102 D1). A loadable extension carries its own copy of DuckDB, so
`Allocator::DefaultAllocator()` in it is not the host's (on Linux a second jemalloc). The loadable's entry point calls
`mssql::UseHostAllocator` before anything else, which points it at `DBConfig::default_allocator`, once a process; both
allocators are kept for the process's life. Linked into DuckDB, the extension has the process's one and changes nothing.

**What the catalog sends** is decided by one predicate, `MSSQLColumnInfo::ClientTranscodedPage`
(type, collation name, the catalog's flag), used by `BuildReadExpression`,
`BuildReturningExpression` and the 079 writer alike:

| column | read as |
|---|---|
| `char` / `varchar` / `varchar(max)`, single-byte page | itself |
| the same, double-byte page (spec 092 D10: wire bytes nearly equal, a costlier client decode) | `CAST(… AS NVARCHAR(n))`, `NCHAR(n)` |
| `text` (the per-value paths have no arm for its wire token) | `CAST(… AS NVARCHAR(MAX))` |
| any of them under `client_transcode false` | as today: the same casts |

A raw scan has no cast to keep, so it transcodes every page, double-byte included.

A catalog scan compares each bare column's page by name with the wire's, and logs a `WARNING`
when they differ (`NamedCodePageMismatch`): the column reads correctly by the wire's page, but the
catalog is stale. `tools/code_pages/check_wire_keys.py` verifies the keys themselves against a
server (3,445 collations on 2025, 0 differ).

A `CHAR(n)` is why the trim lives in the decoders (issue #405): the decoder trims trailing
spaces only off a fixed-length wire type (`BIGCHAR`, `NCHAR`), and SQL Server compares strings
ignoring them, so a padded value would make a join or `GROUP BY` in DuckDB disagree with the
server. A bare one is `BIGCHAR`, trimmed off the output (an input 0x20 can be a trail byte). One
the client does not transcode, and a UTF-8 one unless the catalog's logins were granted
UTF8SUPPORT (`MSSQLCatalog::UTF8SupportObserved`, which never borrows a connection: unknown reads
as not granted), is read as `CAST(col AS NCHAR(n))`, and past 4000 as
`RTRIM(CAST(col AS NVARCHAR(MAX)))`.

**`datetime2(7)` is read in one of two forms per catalog (spec 093 D8).** The kernel writes a
datetime2 into whatever TIMESTAMP variant its vector is (`Datetime2WireToNativeUnit`): TIMESTAMP_NS
keeps every 100 ns tick and reads a value outside 1677-2262 as NULL (#168) -- and the filters sent to
the server test that range, so they take the same rows (#806); TIMESTAMP truncates the
seventh digit over the whole range. Which one a catalog's `datetime2(7)` columns are is
`mssql_datetime2_7_as` (or the connection's `datetime2_7_as`: ATTACH option, secret, connection
string, URI), fixed at ATTACH
(`MSSQLCatalog::Datetime2Read`) and given to the metadata cache, so the column's type and the rowid
key's agree. Under `'timestamp'` the column is time(7)'s case wherever a read must equal the stored
value -- keys, MERGE ON, the 079 writer's grouping, filters -- asked of the column's read type
(`MSSQLColumnInfo::ReadsDatetime2Truncated`). Under the default, the values the kernel reads as NULL
are counted per chunk (`RowStager::ChunkOutOfRange`: the mask's NULLs before the staged validity is
ANDed in) and the stream logs one `WARNING` per column as it meets one
(`HasPendingWarnings`, asked after every chunk, so a LIMIT still says it). A row is never keyed by such a NULL (issue #559): a row-by-row
UPDATE / DELETE would update nothing, or another row. A rowid's key columns are NOT NULL, so the DML
refuses a NULL component where it takes the key (`RefuseNullKeyValue`, on the VALUES and the staged
path), after DuckDB's own filters; a keyless table's hidden key columns are refused as the scan reads
them (`MSSQLResultStream::RefuseOutOfRangeIn`), since that plan has every filter on the server. Only a
catalog scan produces either: the 079 writer vetoes `rowid`, the hidden key columns come from the
plan, and a DML pushed whole reads no key.

**A `sql_variant` is a DuckDB `VARIANT` (spec 093 T1).** The column is read bare: each value
arrives as SSVARIANT (`0x62`), a u32 length and an envelope -- base type, properties, the value in
its TDS form (measured: `specs/093-type-kernels/measured/S1.md`). The stager keeps the envelopes as
they are (`AppendArm::P4StageVariant`) and the `Variant` kernel writes the column through DuckDB's
`VariantBuilder` (`BuildVariant`, one call a chunk): `codec/variant/variant_envelope` (DuckDB-free,
fuzzed by `fuzz_variant_envelope`) splits each envelope and writes the value's VARIANT payload by
spec 093 D3's table -- a string through spec 091's code-page kernels by its own collation, a
`time(7)` / `datetime2(7)` in nanoseconds where they fit -- and `codec/variant/variant_codec` puts it
in the vector. The column stays out of pushed comparisons and keys (`comparison_differs`): the server
compares a `sql_variant` by its base type (#514). A backup's column is read by the same kernel (spec 093
T8b, `DescribeSqlVariant`): its values are in the form a record stores them (`variant_disk_form`,
`specs/093-type-kernels/measured/S1d.md`), and `SplitDiskVariant` gives what `SplitTdsVariant` gives for
the same value -- bit's TDS base type, money's halves and datetime's / smalldatetime's parts in the TDS
order, a string's 5-byte collation from its CollationId -- so `EncodeVariant` reads either alike; a disk
value that is no `sql_variant` is NULL, counted for a WARNING, its row read.

**`geometry` / `geography` are decoded on the client (spec 093 T5, D6).** The column is read bare: a
UDT (`0xF0`, PLP) carrying the stored MS-SSCLRT bytes (G2), staged on the PLP binary arm. The
`Spatial` kernel (`codec/clr/spatial_codec`, one call a column-chunk) hands each value to
`codec/clr/ssclrt_wkb` (DuckDB-free, fuzzed by `fuzz_ssclrt`), which checks the header, the point,
figure and shape arrays and the segments against the value's length and writes little-endian ISO WKB,
the form DuckDB's `GEOMETRY` stores: Z / M by their ISO codes, a geography's latitude-first points
swapped, NaN canonical, POINT EMPTY as a point of NaN (owner's rule, G1), the curves 8 - 10 and
FullGlobe's 126 when asked for. What the column is follows the catalog's `geometry_as`, fixed at ATTACH
(`MSSQLCatalogStartup::geometry_as`) and carried to every reader of its COLMETADATA on
`tds::ColumnMetadata::geometry_as` -- the stream, the describe, sp_prepare's answer, the RETURNING
parser -- before `TypeConverter::GetDuckDBType` is asked:

| `geometry_as` | column type | kernel |
|---|---|---|
| `geometry` | `GEOMETRY` / `GEOMETRY('OGC:CRS84')` (geography) | `Spatial`: a curve or FullGlobe set NULL, counted by the kernel (`SpatialColumnNotes::not_geometry`, the stager's `SpatialNotes` and the per-value path's), one WARNING per column per stream |
| `wkb` | `BLOB` | `Spatial`, curves written |
| `native` | `BLOB` | `Binary`: the bytes as they arrived |

In both decoding modes a value whose bytes are not MS-SSCLRT is set NULL and counted
(`SpatialColumnNotes::malformed`, the first one's status kept), with a WARNING of its own: the kernel
never throws, so one value does not fail a scan (owner, 2026-11-20). Both WARNINGs are worded by one
function, `mssql::LogSpatialNotes` (a sql_variant's by `LogVariantNotes`), for the stream and for
INSERT … RETURNING (`MSSQLReturningParser`, its once-a-column state kept by the statement across its
batches); neither spatial one gives a count, as a streaming scan logs at the first chunk that meets one.
`TypeConverter::ConvertValue` takes both notes with no default, so a reader that counts nothing says so.

A `GEOMETRY` target is decoded whatever `geometry_as` says (a raw scan's `column_types`). The column is
out of pushed comparisons, ORDER BY and keys (`comparison_differs`, `IsSpatial()`); `IS NULL` and
`COUNT(col)` are pushed, so they answer by the server's values (a curve, NULL here under `'geometry'`, is
not NULL there: a `DELETE … WHERE g IS NULL` leaves it).

**`geometry` / `geography` are written as the bytes the server stores (spec 093 T6, DQ-51).** No path
converts on the server: a DuckDB-free kernel (`codec/clr/ssclrt_write`, `SsclrtEncoder`) turns each value's ISO
WKB into MS-SSCLRT version 1 in two passes, as the string kernels do -- `PlanColumn` reads the column's structure
and sizes each value, `ScatterBlock` copies the coordinates from the WKB straight into the wire buffer and makes
the checks on the way (V's simple checks, finiteness, latitude, antipodal edges; a `geography` exterior ring
oriented counterclockwise and a hole clockwise, decided from the points by value). The server takes V and H as given (G4), so V is the kernel's, ANDed with the
`spatial` extension's `ST_IsValid` under `spatial_validate` (`SpatialValidator`, bound at planning, one call per
chunk's column). The SRID comes from the source's CRS in the plan (`SridOfType`; `geography` 4326, no CRS 0).

```mermaid
flowchart LR
    G["GEOMETRY / WKB BLOB<br/>(a chunk's column)"] --> K["SsclrtEncoder<br/>plan + scatter"]
    V["SpatialValidator<br/>(spatial_validate)"] -. "V AND" .-> K
    K -->|"varbinary(max) PLP under<br/>INSERT BULK's geometry"| B["bulk wire: COPY, CTAS,<br/>INSERT past threshold,<br/>#stage, #src"]
    K -->|"CAST(0x… AS geometry)"| L["statement path:<br/>INSERT VALUES,<br/>UPDATE VALUES join"]
    K -->|"UDT RPC parameter"| P["pushed DML's constant"]
```

`geometry_as 'native'`'s `BLOB` (the server's own bytes) is copied as it is on every path.

**A `hierarchyid` is decoded on the client (spec 093 T4).** The column is read bare -- a UDT (`0xF0`)
whose UDT_INFO names `sys.hierarchyid`, always PLP (G2) -- and its MS-SSCLRT 2.2.2 bit string is
written as its `ToString()` text: the stager keeps the assembled bytes on the PLP binary arm and the
`HierarchyId` kernel (`codec/clr/hierarchyid_codec`) decodes a chunk into one buffer and one string
allocation, through `codec/clr/hierarchyid` (DuckDB-free, fuzzed by `fuzz_hierarchyid`: a value
decoded encodes back to its own bytes, so nothing non-canonical is accepted). The type stays
`VARCHAR`; the text does not sort like the tree, so `comparison_differs` keeps it out of pushed
filters, ORDER BY and keys. A user CLR type stays opaque: a raw scan reads its bytes as a `BLOB`
(`ColumnMetadata::IsUserClrUdt`, the binary kernel), the catalog keeps `CAST(… AS NVARCHAR(MAX))`.

**A `vector(n)` is a `FLOAT[n]` (spec 093 T3).** `codec/sql_vector`: `vector_bytes` (DuckDB-free, the
fuzz harness's) checks a value's header against its column and widens or encodes the elements (float16
both ways, rounded to nearest even), and parses the JSON text locale-free; `vector_codec` writes them
into an `ARRAY(FLOAT, n)` child or reads them out of one. COLMETADATA keeps the UserType (255 marks a
vector in both wire forms) and VECTORTYPE's element type; a vector column takes the Vector kernel from
`ResolveAppend` before the divergence test, staged on the bounded-binary arm (0xF5) or the PLP one (the
text). VECTORSUPPORT is asked for per catalog (`mssql_vector_support` at ATTACH, through
`MSSQLConnectionInfo::vector_support` and `TdsConnection::SetRequestVectorSupport`; `Login7Features` is
what the four LOGIN7 builders take), and the granted version is kept per connection, read by the
stream's fallback `WARNING`. The catalog keeps one answer for all its logins (`MSSQLCatalog::ReadsVectorBytes`:
set by the factory wrapper every login goes through, -1 before any, 0 once a login was not granted it, 1 while
every one was), and a vector distance is pushed (spec 094 P1, filters and kNN) only while it is 1: on a text
session DuckDB's float32 values are not the server's (review of #770). The bulk wire sends the bytes as varbinary under a declared `vector(n)`
(`BCPColumnMetadata::vector_dims`) on the columnar scatter: `ScatterArm::Vector`, one width per non-NULL
row (a u16 length, the header, the elements), so the strided path when the chunk has no NULL and the
cursor when it has, one `sql_vector::ScatterChunkStrided` / `ScatterChunkCursor` call per column per
block -- float32 the header and a memcpy of the row's elements after a branchless finiteness check,
float16 a narrowing loop, a NULL element refused naming the row. A chunk holding a vector column stays
columnar; `sql_vector::EncodeToBcp` is the row path's and `EncodeValueToBcp` the per-value one's. The
statement path sends a `N'[...]'` literal.

**A `VARIANT` is written into a `sql_variant` (spec 093 T2).** `codec/variant/variant_write` gives each
value one write form by its VARIANT tag -- D3's write table, the narrowest base type for every value of
the tag -- and two writers read it: the statement path's literal (`MSSQLValueSerializer`:
`CAST(CAST(<literal> AS <base type>) AS sql_variant)`) and the bulk wire's SSVARIANT envelope
(`BCPRowEncoder`: a VARIANT column is read through DuckDB's variant layout once a chunk and encoded
row by row, the chunk taking the row loop -- an envelope has no scatter arm --; `BCPColumnMetadata`
declares it `0x62`, LONGLEN 8009, `sql_variant`, NULL a length of 0). A string base value carries the
database's default collation on both: the literal by T-SQL's rule, the envelope through
`code_page::WireCollationForName` of the name a writer is given -- `MSSQLColumnInfo::BulkCollationName`
(INSERT BULK, `#stage`, a staged MERGE's like-target `#src` columns), the COPY probe's
`DATABASEPROPERTYEX(DB_NAME(), 'Collation')` for an existing column, and `GenerateColumnMetadata`'s
`database_collation` (CTAS, a COPY that creates the table -- which reads the database's collation on its
own connection when the catalog has none, `catalog false` or a failed ATTACH query --, and a staged
MERGE's CTAS-typed `#src` columns), all through `codec::variant::StringCollationBytes`. A name the build's table lacks is written
as `Latin1_General_100_BIN2_UTF8` (`mssql_utf8_collation`'s default; every target with `sql_variant`
has UTF-8 collations), and such a value then compares and sorts by BIN2_UTF8, not by the database's
collation -- the statement path's literal keeps the database's.

### Reading a column's collation

`ColumnMetadata` carries all five wire bytes of the TDS collation
(MS-TDS 2.2.5.1.2): `collation` holds 20 bits of LCID, 8 of flags and 4 of
version, and `collation_sort_id` holds the SortId byte.

- `IsUtf8Collation()` tests the fUTF8 flag, which lands at `0x04000000` in the
  word. Verified against a live SQL Server 2025, not read off the spec:
  `Latin1_General_100_BIN2_UTF8` → `0x26000409` (set),
  `Cyrillic_General_CI_AS` → `0x00D00419` (clear). UTF-8 collations are SQL
  Server 2019+, so the bit is never set on an older server.
- **The SortId is not redundant.** For the `SQL_*` collations it is the only
  thing that names the code page: `SQL_Latin1_General_CP1_CI_AS` (CP1252) and
  `SQL_Latin1_General_CP1251_CI_AS` (CP1251) both report **LCID 0x0409**, and
  differ only as SortId 52 vs 106.
- The installation default is `SQL_Latin1_General_CP1_CI_AS`, so a legacy code
  page is the majority case rather than an edge case.
- **For a filter parameter the code page comes from the server**, not from the wire bytes or
  the collation name (the read path takes it from the wire, above): the column metadata queries carry
  `COLLATIONPROPERTY(c.collation_name, 'CodePage')` and the ATTACH-time
  database-collation query carries the same for the database
  (`MSSQLColumnInfo::code_page` / `database_code_page`, issue #361). The
  invariant on the write side of a **filter parameter**: a `varchar` parameter
  takes the database's page and the comparison converts it to the column's, so
  a non-ASCII constant is declared `varchar` only when both pages hold every
  character of it (`mssql::CodePageCanEncode`, tables for 874 and 1250–1258)
  and `nvarchar` otherwise — the `varchar` form is what keeps an index seek on
  a `SQL_` collation.

```mermaid
classDiagram
    class TypeFamily {
        <<enum>>
        Boolean
        Integer
        Float
        Decimal
        Money
        String
        Binary
        Datetime
        Uuid
    }
    class FamilyDispatcher {
        +FamilyFromLogicalType(type) TypeFamily
        +FormatSqlLiteral(value, family)
        +FormatDdlTypeName(type, family)
    }
    class FamilyModule {
        <<per-family>>
        EncodeToBcp(vec, fmt, row, col, buffer)
        DecodeFromTds(buffer, col, out_vec, row)
        FormatSqlLiteral(value)
        FormatDdlTypeName(type)
    }
    class BCPRowEncoder {
        +EncodeChunk(buffer, chunk, columns, mapping)
    }
    FamilyDispatcher ..> FamilyModule : delegates
    FamilyModule --> TypeFamily
    BCPRowEncoder ..> FamilyModule : fn-pointer per column
```

- One module per family under `src/codec/` (`boolean_codec.cpp`, `integer_codec.cpp`, etc.). Each owns its four operations (encode for BCP, decode from TDS, SQL literal formatting, DDL type-name rendering).
- The two dispatchers are `literal_format.cpp` and `type_family.cpp`. LogicalType-side dispatch sites in the rest of the codebase collapse to a one-liner family lookup. `type_family.hpp` also owns `TYPE_FAMILY_COUNT` and `FamilyName()` — anything sized or labelled per family (the `MSSQL_DEBUG>=2` counter output) uses these, never a hand-sized `[9]` table.
- **BCP encode contract (spec 054 W1/W2)**: production writes go through `BCPRowEncoder::EncodeChunk`, which builds one `UnifiedVectorFormat` per column per chunk, resolves each column's family encoder ONCE to a function pointer, precomputes the NULL wire kind (fixed / variable-USHORT / PLP), and emits the `0xD1` ROW token per row. Family `EncodeToBcp` overloads take the pre-built format (`vec, fmt, row, col, buffer`); shared accessors (`FormatValue` / `FormatIsNull`) and the per-row test shim (`EncodeToBcpViaFormat`) live in `codec/vector_format.hpp`. A new family or encode caller must implement/consume the fmt overload — the per-row `(Vector&, idx_t)` wrapper is a unit-test compatibility API only. How large the rows will be is asked before they are encoded (spec 102 D9): `EstimateRowBytes` (a number a row, by its values), by which `BCPWriter::EncodeWithin` cuts slices and makes room, and `CapacityFor` (what `EncodeChunk` reserves by the columns alone); `EncodeChunk`'s `max_capacity` keeps that guess and the doubling under what the caller made room for.
- **TDS decode (spec 054 R1)**: `DecodeFromTds` writes straight into the output `Vector` slot (`StringVector::EmptyString` + valid-input UTF-16→UTF-8 conversion, no intermediate `std::string`); invalid UTF-16 (unpaired surrogates — legal UCS-2) falls back to the legacy decoder on the untrimmed payload with output-side CHAR/NCHAR space trim, preserving pre-054 semantics exactly.
- **Temporal range contract (#447)**: a date / datetime2 / datetimeoffset value is sent only if it is finite and dated 0001-01-01..9999-12-31, and a time only if it is before 24:00:00. The wire's three-byte day count wrapped anything else into another valid value (`'infinity'` to 1969-12-31). Every encode path refuses such a value by name: the columnar scatter kernels, the row path and the RPC parameters, through `BCPRowEncoder::RequireServerDay` / `RequireFiniteTimestamp` / `RequireServerTime`. A pushed filter or SELECT-writer constant that fails `codec::ServerHoldsValue` -- `codec::datetime::ServerHoldsTemporal`, or a FLOAT / DOUBLE NaN or infinity, which SQL Server's float has not (review of #766) -- is not pushed, so the comparison stays DuckDB's, and a join's filter holding one is dropped. The day split is a floor division that cannot overflow at ±INT64_MAX.
- TIMESTAMP_MS/NS/S/TZ round-trip through SQL Server `DATETIME2(3/7/0/7)` with the catalog and the codec reporting the same DuckDB type — closes the VIEW catalog-vs-runtime divergence (issue #89).
- **Target string types (spec 060)**: `codec/target_string_type.{hpp,cpp}` carries a string column's *stated* SQL Server type — `{unicode, length, collation}`, where `length == 0` is MAX — on the `LogicalType` itself, as an alias (`MSSQL_VARCHAR` / `MSSQL_NVARCHAR`) plus `ExtensionTypeInfo`. Written by the type binder, by the catalog for attached columns, by `ApplyDefaultStringType` for the session default, and — since spec 079 PR A — by `mssql_scan` / `mssql_scan_params` for their result columns (`NativeStringType` in `mssql_functions.cpp`, through the catalog's own `MSSQLColumnInfo::NativeDuckDBType`; a `char`/`varchar` only under a UTF-8 collation, whose name comes from `sp_describe_first_result_set`). There the bind states the DECLARED type and the stream carries the wire type, which for a UTF-8 varchar without UTF8SUPPORT is nvarchar; the execution-time shape check compares kind and length, tolerating only a UTF-8 varchar the wire carries as nvarchar (transcoded). Read by everything that has to name a type: both DDL translators, the `INSERT BULK` column list, and the encoder's length bound.
  - The physical type stays `VARCHAR`, so no codec, staging or BCP arm changes shape. What the annotation buys is that four sites read one answer instead of deciding separately — the failure it prevents is a feature that works on COPY and silently not on CTAS.
  - **`length == 0` MEANS MAX (issue #321)**, so `varchar(max)` / `nvarchar(max)` is a per-column, per-statement target rather than something only two GLOBAL settings could ask for. The sentinel is 0 and not SQL Server's own -1 because this extension already spelled MAX that way (`mssql_default_string_length = 0`), and one concept deserves one sentinel; the binder additionally accepts `-1` and `'MAX'` and normalizes both.
    - **The invariant that comes with it: every site that COMPUTES on `length` must test `codec::IsMaxLength` first.** Neither sentinel survives arithmetic — `0 * 2` is 0 and `-1 * 2` is -2, and neither is the `0xFFFF` PLP marker the wire and the encoder's guard both key on, so a missed site declares a column with no bound as zero-length and then truncates every value into it. Two sites compute: `TargetResolver::GetTDSMaxLength` and the UTF-8 retarget branch in `GenerateColumnMetadata`.
    - The `ExtensionTypeInfo` modifier carries the WORD for the MAX form, not the sentinel, because it is what `DESCRIBE` prints: `MSSQL_VARCHAR(MAX)`, never `MSSQL_VARCHAR(0)`. That form is deliberately not round-trippable — DuckDB's parser refuses unquoted `MAX` as a type modifier before the extension is consulted.
  - **The bound is not a DuckDB constraint.** Nothing truncates or rejects on the DuckDB side; the length is enforced at the write boundary and by the server.
  - **Two collations, not one.** The DDL collation may be empty, meaning "inherit the database's" — correct and cheap. The WIRE collation (`MSSQLCatalog::WireVarcharCollation`) may not: the server reads an `INSERT BULK` payload by the collation named in the statement text, and inherits nothing. A UTF-8 target with an empty DDL collation still needs its name on the wire, or the bytes are read in the database's code page.
- **UTF-8 write path (spec 060 / issue #225)**: when the target column is a UTF-8 `varchar`/`char`, `BCPRowEncoder` resolves `codec::string::EncodeToBcpUtf8` for it — a separate entry point, not a branch, because the encoder is resolved once per column and the row loop must carry no test the column already answered. It declares `BIGVARCHAR` (0xA7) with the column's collation and copies the vector's bytes; every other char target keeps the UTF-16 transcode. Measured −51% client CPU and 35→19 wire bytes per 16-char value.

### Code pages (spec 091)

`src/codec/code_page/` reads code-page bytes the way the server does, for every
consumer that meets them (the read path, a raw `mssql_scan`, the backup reader).
Encoding into a code page (the write path) is spec 091's follow-up.

- **The tables are the server's answers.** `tools/code_pages/generate.py` asks a
  SQL Server for every byte of the 16 code pages it stores varchar in (437, 850,
  874, 932, 936, 949, 950, 1250–1258), every double-byte pair, and every
  collation's `CollationId` / LCID / code page; `emit_tables.py` checks the rules
  the kernel relies on and writes `code_page_tables.cpp`. A byte is read in a
  database whose default collation has the page: `COLLATE` would convert the
  characters instead of reinterpreting the bytes. Python's codecs differ from the
  server in 110 single bytes, every invalid double-byte sequence and 249 cp950
  pairs. Each page is probed under a second collation of another kind or version
  (`cpNNN.alt.psv`, which must read identically; not committed, so
  `provenance.txt` records the comparison beside the server build, the date, the
  generator's commit and each page's collations), and each double-byte page also
  reads ~400 seeded random 3–12-byte strings whole (`cpNNN.strings.psv`), which
  the emitter checks against its pair rules and the unit test against the kernel.
- **Double-byte rules**, all from the data: a lead byte alone reads as nothing
  (the server drops it), a lead byte and any trail byte 0x01–0xFF as one code
  point (`?`, or `・` in 932, when invalid), a lead byte and 0x00 as the
  replacement and then U+0000.
- **Collation → code page**: a non-zero SortId (`CollationId >> 24`, the fifth
  wire byte) decides alone; otherwise (LCID, fUTF8) does. No key is ambiguous
  over the 5,540 collations of SQL Server 2025.
- **The kernel** is one pass with no validation pass in front. A single-byte
  page on arm64 takes a NEON kernel modelled on simdutf's UTF-16 → UTF-8
  compaction, **32 bytes a step** (two 16-byte blocks, so their table lookups
  overlap), in tiers: an all-ASCII step is stored as it is; one whose non-ASCII
  bytes all lie in the page's run of byte + delta (1251 C0–FF → U+0410–U+044F,
  1252 A0–FF → U+00A0–U+00FF) gets its UTF-8 bytes by **run arithmetic**; one of
  1- and 2-byte characters gets first / second byte planes by **TBX**
  (`vqtbx4q`) lookups, packed 8 characters a store by a 256-entry shuffle
  table; one holding a 3-byte character (the euro sign, the dashes and quotes of
  0x80–0x9F, Thai) adds a third plane and simdutf's 1/2/3-byte packing,
  `Compaction3`, 4 characters a store. On x86-64 the kernel is chosen once at
  run time (cpuid): **AVX-512 VBMI2**, 64 bytes a step, the byte planes of the
  page's whole high half by `vpermi2b` and packed by `vpcompressb`, the last step
  under a mask; else **AVX2**, 32 bytes a step, 1252 / 1251 / 874 by the page's
  arithmetic, the other bytes from the page's byte planes as `vpshufb` tables (a
  2- / 4-table window for 1252 / 1251, all 8 and a blend tree for any other page;
  no `vpgatherdd`, 3x slower on AMD Zen 2/3), packed by `pshufb`. Everything else — a double-byte page, a CPU with neither (SSE2) and
  the SWAR fallback, and a value under 32 bytes in `DecodeValues` on arm64 or AVX2 —
  steps ASCII **16 bytes** at a time and reads other bytes from the packed table,
  one 4-byte store each. `DecodeToUtf8` and `DecodeValues` do not call
  `CopyAscii` (64 bytes a step): that is a separate entry for a caller that tries
  an all-ASCII chunk first. Every decode writes at most `STORE_SLACK` (16) bytes
  past the length it returns; `DecodeToUtf16` nothing past n units. The NEON
  planes are built once per page, found by `CodePageTable::index`, so a table is
  always one `FindCodePage` returned. `DecodeColumn` takes a chunk's column
  whole (spec 092 D12): the UTF-8 into the vector's heap and each row's
  `string_t` (`StringView16`) in the same pass, from the masks the kernel
  records for each 16 input bytes that are not all ASCII (an ASCII step stores
  nothing: on Apple M4 a second store stream beside the output costs the core
  its whole-line writes). Pages 1251, 1252 and 874 run kernels
  specialised to the page (the column's code page is always known): the run's
  arithmetic with literal constants, the exceptions in the smallest window (80–9F
  for 1252, 80–BF for 1251), and Thai written by one `vst3q_u8` per block (spec 091
  D5a). `make bench-code-page` measures it against
  today's UTF-16 path; `make test-code-page` / `test-code-page-portable` run on
  every PR (NEON, SSE2, SWAR).

---

## End-to-end: `SELECT … FROM mssql.dbo.t WHERE id = 1`

```mermaid
sequenceDiagram
    participant U as User
    participant DD as DuckDB binder
    participant Cat as MSSQLCatalog
    participant Sch as MSSQLSchemaEntry
    participant TS as MSSQLTableSet
    participant BA as MSSQLBindAnchors
    participant Pool as ConnectionPool
    participant Conn as TdsConnection
    participant SQL as SQL Server

    U->>DD: SELECT * FROM mssql.dbo.t WHERE id = 1
    DD->>Cat: LookupSchema("dbo")
    Cat->>BA: AnchorSchema(shared_ptr)
    Cat-->>DD: optional_ptr<SchemaEntry>
    DD->>Sch: LookupEntry("t")
    Sch->>TS: GetEntry("t")
    alt cache miss
        TS->>Pool: Acquire()
        Pool->>Conn: reuse or build new
        Conn->>SQL: SELECT … FROM sys.tables …
        SQL-->>Conn: metadata
        TS->>TS: entries_.emplace("t", entry)
        Pool->>Pool: Release(conn)
    end
    Sch->>BA: AnchorTable(shared_ptr)
    Sch-->>DD: optional_ptr<TableEntry>
    DD->>DD: bind + plan (filter pushdown converts<br/>"id = 1" to T-SQL WHERE)
    DD->>Cat: execute
    Cat->>Pool: Acquire()
    Pool->>Conn: connection
    Conn->>SQL: SELECT col1, col2 FROM dbo.t WHERE id = 1
    SQL-->>Conn: rows
    Conn-->>DD: rows (decoded via codec layer)
    DD->>Pool: Release(conn)
    DD->>BA: QueryEnd(context)
    BA->>BA: drop anchors — entries refcount may drop to zero if Invalidate ran
```

### A join's filters (issue #758, spec 094 P0)

A catalog scan's `init_global` gets its TableFilters ANDed per column from two sources, and
`BuildWhereClause` (`table_scan.cpp`) tells them apart by the scan operator (`input.op`):
the query's own filters (`op.table_filters`) and the ones a join pushed once its build side was read
(`op.dynamic_filters`, a join's build always finishing before the probe scan's init). The two follow
different contracts:

```mermaid
flowchart LR
    TF["op.table_filters<br/>(the query's WHERE)"] --> E["FilterEncoder::Encode<br/>exact, the column's collation (D4)"]
    E -->|rendered| W["WHERE …"]
    E -->|refused| N["client-side net<br/>(ArmClientFilter)"]
    DF["op.dynamic_filters<br/>(a hash / range join's, spatial's join,<br/>MSSQL_SPATIAL_JOIN_HINT)"] --> J["FilterEncoder::EncodeJoinFilters<br/>a superset of the join's rows"]
    J -->|rendered| W
    J -->|cannot be a superset| X["dropped:<br/>the join re-checks every row"]
```

- A written filter must be exact (or the server's collation, by design); what the encoder refuses runs
  on the client.
- A join's filter is a hint: the join compares every row again, so the server may return more rows and
  never fewer. `EncodeJoinFilters` (`join_filter_encoder.cpp`) unwraps DuckDB's `optional` /
  `selectivity_optional`, sends an equality / IN list as written, a range where the server orders as
  DuckDB (`SendsJoinRange`), a string's range as its UTF-8 bytes (only where the server has the _UTF8
  collations, `DmlCapabilities::utf8_collations`), a `datetime2(7)` bound rounded outward, a prefix
  range's lowest and highest key (`LookupRange`); anything else is dropped. `mssql_join_filter_pushdown =
  false` keeps #758's rule only (a one-value build's comparison where `SendsJoinRange` holds).
- A spatial join's box (spec 094 P3): an optional `st_intersects_extent(column, <the build side's union extent>)`
  is rendered as P2a's envelope test (`EncodeSpatialPredicate` through `JoinFilterOptions::spatial`,
  `mssql_spatial_pushdown`); a spatial column takes nothing else. The spatial extension's own spatial join
  pushes it for every predicate; for core's `&&` without that extension (a blockwise nested loop, which pushes
  nothing) `MSSQLOptimizer::OptimizeRoot` puts `MSSQL_SPATIAL_JOIN_HINT` (`table_scan/mssql_spatial_join_hint.cpp`)
  on the join's build side, a pass-through sink that folds the build's extent and pushes the same filter into the
  probe scan's `DynamicTableFilterSet` at Finalize -- cleared at the start of each execution, INNER / SEMI / RIGHT
  only, the probe reached through projections and filters with no volatile expression. A spatial column takes
  nothing else from a join (a hash join's `=` / IN on a geometry key has no server operator).
- A scan MSSQLOptimizer pushed a TOP into takes no join filter at all: the server would pick the first N rows that
  pass it, not the first N rows.
- Never compare a join's range under the column's collation: on a CI `varchar`, `'B' < 'b'` is false
  to the server and true to the join, and the join lost rows that way (#758).

### The remote-pushdown path (spec 079, `mssql_remote_pushdown`, on by default since PR E2)

Every catalog answers DuckDB's `RemotePushdownOptimizer`, which runs on the **parsed** statement, before the
binder (D6, revised 2026-12-17: whether a statement goes is decided per statement, in the dry run -- this
session's `SET mssql_remote_pushdown`, else the `remote_pushdown` ATTACH option, else `SET GLOBAL`
(`MSSQLCatalog::RemotePushdownOn`); `mssql_maxdop` puts `OPTION (MAXDOP n)` on the kept statement, on a server documented to take it, by its EngineEdition: when the ATTACH did not read that, the first connection the pool opens after it reads it, once, `MSSQLServerProperties`). Its own table lookup still reaches `MSSQLTableSet::GetEntry`, which
notes the entry and the context on a thread-local list
(`pushdown/mssql_pushdown_resolution`). The rewriter's hooks get no context,
so this list is how they see the table. `SupportsPushdown(QueryNode)` runs the
writer (`pushdown/mssql_sql_writer`) as a dry run -- whether it RENDERS the
node, since the rewriter asks about every nested node too and a no anywhere
poisons the statement -- and `RemoteExecute` decides whether it gains, runs
the writer again and replaces the node with
`mssql_scan_params(…, column_types := […])` -- or, when the writer types every
result column, `mssql_scan_params_unsafe(…, columns := {…})`, whose bind asks
the server nothing (spec 081). A node that does not render or
gain is handed back as a subquery, table names restored as the query wrote
them, with each nested part that does replaced by `SELECT * FROM <its
vehicle>` (PR E1). Under the ORDER BY rule (owner, 2026-10-21) a part's own
ORDER BY on a key the server orders otherwise is left out of its statement,
with its LIMIT / OFFSET: the part becomes `SELECT * FROM <vehicle> ORDER BY
<result positions> [LIMIT …]`, and DuckDB sorts and cuts
(`WrittenQuery::sorted_in_duckdb`, `VehicleNodeFor`); an ORDER BY the server
orders as DuckDB stays in the statement, nested as `… OFFSET 0 ROWS`. From there each vehicle is an ordinary raw scan: describe
at bind (none for an `_unsafe` vehicle), run at init, and the pinned
connection inside a transaction -- except that the describe is cached per
catalog (PR E2, below; since issue #410 for every describing scan, not only
the rewriter's).

```mermaid
flowchart LR
    P[parsed SELECT] --> R{rewriter:<br/>SupportsPushdown<br/>= renders?}
    R -- no --> B[binder → MSSQLCatalogScan<br/>filter / projection pushdown, MSSQLOptimizer]
    R -- yes --> E{RemoteExecute:<br/>gains? join gain check}
    E -- "yes (ORDER BY / LIMIT / DISTINCT / GROUP BY / aggregate /<br/>join / subquery / nested set operation)" --> V["mssql_scan_params(T-SQL, params, column_types),<br/>or _unsafe(…, columns) when every type is known<br/>— EXPLAIN shows it"]
    E -- "no, or a set operation at the top" --> H["handed back as a subquery:<br/>each part that gains → its own vehicle,<br/>the rest → binder / scan path"]
```

Invariants:

- **One list.** A construct is pushed iff the writer has an exact form for it
  (D1). Everything else is a veto and runs on the scan path as before.
- **No double application.** A pushed node reaches the planner as a raw scan,
  which has no filter pushdown and which `MSSQLOptimizer` does not rewrite. A
  vetoed node never reaches the vehicle.
- **The scan path keeps what it serves as well** (`PushesMoreThanScan`). The
  rewriter pushes a set operation's children, and an INSERT's or CTAS's query,
  on their own, and a pushed bare scan there would lose the enclosing
  filters.
- **Types are the catalog's.** A pushed column reports the type its catalog
  column reports, decoded into it as the catalog scan decodes it
  (`column_types`). The describe remains the init-time shape check. A
  computed column has DuckDB's type or is not pushed (PR D full review): where
  the wire's differs -- an integer `sum`, `decimal(38,0)` there and HUGEINT
  here -- the value is cast back in a projection
  `RemoteExecute` puts over the vehicle. A decimal product is cast to
  DuckDB's type in the statement itself (`CAST(a * b AS decimal(w, s))`,
  #515, `pushdown/mssql_decimal_arithmetic`): the server's type is one digit
  wider, and the cast keeps it composable and overflowing where DuckDB does.
- **A vector distance is restored over the vehicle** (spec 094 P1b). A
  distance result column is the server's value inside the guard and NULL
  outside it, where the server's float32 arithmetic is not DuckDB's; for those
  rows hidden result columns after the visible ones carry their vectors
  (`WrittenQuery::restored`, `visible_columns`), and the same projection
  computes DuckDB's value from them by the query's own call and leaves them
  out. Only at the statement's own node: a part whose results feed DuckDB is
  never pushed with a distance as a result column (`value_divergence`); one
  ordered by a distance only (a kNN feeding `IN`) goes as its own statement,
  its k rows the server's (DQ-2). A kNN ordered by its distance column computes
  the hidden vectors over its k rows only (`TOP (k)` in a derived table,
  `WriteKnnOverTop`; X8: the guard's norm is a kNN's main cost).
- **Joins name their own relations** (PR D). The writer resolves every table
  of the join tree (`MSSQLCatalog::WritePushdown`, before it runs), keeps one
  flat column list, and aliases each relation `[r1]`, `[r2]`, ... with every
  column qualified by it, so a user alias or table name never shadows
  another. A SEMI / ANTI join is an `EXISTS` / `NOT EXISTS` ANDed to WHERE.
- **Set-operation children are not told apart.** A set operation at a
  statement's top is never pushed whole (owner's call, PR E1): its children
  go as parts. The hook gets a child alone, so a join or an aggregate that is
  such a child is pushed like a statement and the filters above it apply
  after -- correct rows, sometimes more of them sent. Nested (a derived
  table, IN / EXISTS, a part), the writer renders the set operation in place.
- **Composition is the writer's, recursively** (PR E1). One `NodeWriter` per
  node: a derived table, an inlined CTE, a subquery expression, a set
  operation's member each get a nested writer sharing the statement's
  parameter set. A subquery expression's writer can resolve a name through
  the writers around it (correlation), its relations aliased past theirs; a
  CTE is found through the chain of writers that made this one, a body seeing
  only the CTEs defined before it. A CTE and a table of one name are told
  apart by the name the query wrote, which the catalog noted before the
  rewriter stripped it (two generations of notes, thread-local).
- **The join gain check reads no server** (PR E1). Unique keys come from the
  loaded primary / rowid key, sizes from the statistics cache or the entry;
  an uncertain join over a table at or above
  `mssql_pushdown_join_rows_threshold` (or of unknown size: a view, a derived
  table) is handed back. Skipped inside a transaction and on a pool of one.
- **A statement whose every column is typed is not described at all**
  (spec 081). `VehicleFor` calls `mssql_scan_params_unsafe` /
  `mssql_scan_unsafe` with the writer's `column_types` as `columns`; the bind
  takes them as the shape, and the init holds the stream to them by the rule
  `column_types` is held to against a describe (`ColumnTypeFits`), so the
  check is the same one, made against the stream. A cast-back column (an
  integer `sum`, HUGEINT over decimal(38,0)) or a server-typed one keeps the
  describing vehicle: the writer does not know the wire type exactly there.
  Such a statement over a table changed behind the catalog fails at init,
  naming the statement, and clears the describe cache.
- **A described statement's shape is cached by its text** (PR E2,
  `query/mssql_describe_cache`; first the rewriter's statements, since issue
  #410 every `mssql_scan` / `mssql_scan_params` that describes -- the describe
  was 2.4 ms of a 3.5 ms TOP 1). The bind stores the statement in the
  catalog's `DescribeCache`; it takes the shape from there (no round
  trip, no connection) while the metadata cache's invalidation epoch is the
  one the describe ran under (and `mssql_catalog_cache_ttl`, when set);
  `mssql_preload_catalog` clears it. Constants are parameters, so the key is
  the shape. Inside an explicit transaction only while it has changed no
  schema (#383's rule for the shared metadata: committed state only), and
  never for a prepared scan. A stream that differs from
  the bound shape at init -- datetime vs datetime2 compared too, both read
  as TIMESTAMP -- fails the statement and clears every shape, so a column
  typed by the describe recovers on the next run; one the catalog types stays
  wrong until the catalog is invalidated, as on the scan path.
- **Windows and QUALIFY** (PR E2). A window is a computed column; a
  tie-dependent one (ROW_NUMBER, NTILE, LAG / LEAD, FIRST / LAST_VALUE, a
  ROWS frame) sets `picks_rows` like a LIMIT, so a CTE holding one is not
  inlined twice. QUALIFY is a synthetic wrapper over the node, written as a
  derived table by the node's own writer (like the set-operation wrapper of
  E1): an alias-only condition is the wrapper's WHERE, any other a hidden
  bit column the wrapper filters on; the node's modifiers move to the
  wrapper, whose ORDER BY takes result columns only.
- **One vocabulary, two walkers** (PR C). `pushdown/mssql_expression_vocabulary`
  holds the atoms: those both paths render with -- constants and their
  parameter declarations, comparisons, IN, BETWEEN, CASE, LIKE, the function
  table -- and COALESCE, CAST and division, which only the writer uses today. `FilterEncoder` walks the bound tree and pushes an
  AND's supported part; the writer walks the parsed tree, types a constant
  from its peer as the binder would, and vetoes the whole node on any
  refusal. A new construct is added to the vocabulary once.

---

## The write path (spec 057)

Everything above describes reading. The write path — `COPY … TO`, `CREATE TABLE … AS SELECT`
— reuses layers 1, 2 and 5 but owns connections and threads differently enough that
the read-path picture is actively misleading about it.

Both operators are DuckDB **sinks with `ParallelSink() == true`**, so DuckDB drives
them from every worker thread at once.

### Who owns which connection

This is the part that has changed most, and the two operators deliberately differ:

| | connection for the DDL | connection(s) for the rows | inside an explicit transaction |
|---|---|---|---|
| `COPY … TO` | the load's own connection (`TargetResolver::CreateTable`): a pool one in autocommit, the pinned one in a transaction | pool, one per writer | **pinned**, and exactly one writer — a second would sit outside the transaction, and COPY may be loading into a table it cannot undo |
| CTAS | pool (`ExecuteDDL`, autocommits) | pool, one per writer | **unchanged** — never pinned, still N writers; **except on a pool of ONE connection** (issue #380), or under `mssql_ctas_use_bcp = false` (issue #451, in autocommit too): the existence checks, the CREATE and the rows all go on the pinned connection, the rows as INSERT statements, and ROLLBACK undoes the table |

On a pool of ONE connection in a transaction, `ExecuteDDL` itself runs on the
pinned connection (issue #419): CTAS's DDL and every catalog DDL (`CREATE` /
`DROP` / `ALTER TABLE`, `CREATE` / `DROP SCHEMA`) are then inside the
transaction and roll back with it. Before, they asked the pool for a second
connection the transaction was holding and waited out `mssql_acquire_timeout`.
(COPY never went through `ExecuteDDL`: its CREATE is on the load's connection.)

Since spec 063 that answer comes from ONE function rather than from each operator
deriving it: `MSSQLResolveLoadPolicy` (`copy/load_policy.hpp`) reduces the whole
question to a single predicate about the TARGET —

> can a session other than the one driving the statement see it, and may its rows
> land outside the current transaction?

A `#local` temp table answers no to the first (it lives only in its creating
session, so **one writer** whatever the thread count); a target in a transaction
whose rows must roll back answers no to the second; CTAS's own new table answers
yes to both. `##global` is visible across sessions and keeps its N writers, which
is why the flag the policy reads is the LOCAL temp one and not
`BCPCopyTarget::IsTempTable()`, which merges the two.

The one input that differs per operator is stated as a property of the STATEMENT
— `MSSQLLoadTransactionRole::JoinsTransaction` for COPY, `OwnsTarget` for CTAS —
so a future consumer (INSERT via BCP, the `#temp` staging table UPDATE/DELETE
will fill) answers the same question rather than adding a branch.

CTAS is outside the transaction on purpose. One connection cannot stream a result
set and receive a bulk load at the same time, so pinning it made
`BEGIN; CREATE TABLE t AS SELECT * FROM <the same catalog>` fail against itself, and
capped every in-transaction CTAS at one writer. The undo for a table the statement
CREATED is dropping it, which is complete and needs no shared transaction — that is
what `mssql_ctas_drop_on_failure` does. The consequence, which is asserted rather
than tolerated: `ROLLBACK` undoes neither a CTAS's table nor its rows.

Two exceptions, both from issue #380. A CTAS inside a transaction runs its
existence checks on the **pinned** connection whatever the pool size — a pool
connection waits on the schema lock of a table the transaction created. And on a
pool of **one** connection there is no second connection for the DDL or a bulk
load to take, so in a transaction the whole CTAS runs on the pinned one, with its
rows as INSERT statements, and ROLLBACK undoes it.

In autocommit on a pool of one, the statement takes turns with its source at the
one connection:
- **Source scans.** The optimizer counts a CTAS as a sink like COPY and INSERT,
  and materialises the catalog scans of a catalog the plan sinks into. A raw
  `mssql_scan` of that catalog materialises at init the same way.
- **The bulk load keeps BCP.** COPY's and CTAS's bulk-load session takes its
  connection on its first chunk (`BulkLoadSession::DeferAdoption` /
  `AdoptDeferred`), not at init: by the first chunk the source has been drained
  and has given the connection back.
- **COPY's init** takes the materialize lock (`MaterializeMutexFor`) before its connection, so it never
  waits on a draining scan for the acquire timeout.

(Review of #382. The first cut turned CTAS's bulk load into statements instead,
which cost a local-source CTAS its speed for nothing, and missed COPY and raw
scans entirely.)

### Writers

```mermaid
flowchart TD
    subgraph GS["GlobalSinkState (one per statement)"]
        ddl["DDL phase<br/>CREATE TABLE — pool conn, autocommits"]
        gw["shared BulkLoadSession<br/>adopts the operator's connection<br/>(pinned in a txn, else pool)"]
        lim["parallel_writer_limit<br/>= mssql_copy_parallel_writers,<br/>or NumberOfThreads capped at 8,<br/>never above the pool limit"]
        failed["load_failed (atomic)"]
    end
    subgraph T1["worker thread 1"]
        lw1["BulkLoadSession<br/>own conn, own INSERT BULK"]
    end
    subgraph T2["worker thread 2"]
        lw2["BulkLoadSession<br/>own conn, own INSERT BULK"]
    end
    subgraph T3["worker thread N"]
        shared["no slot left →<br/>shares the global writer<br/>under gstate.mutex"]
    end
    ddl --> gw
    lim -.re-asked every chunk<br/>until won or refused.-> lw1
    lim -.-> lw2
    lim -.exhausted.-> shared
    lw1 --> srv[(SQL Server)]
    lw2 --> srv
    gw --> srv
    shared --> gw
```

`mssql::BulkLoadSession` (`copy/bulk_load_session.hpp`) is that per-thread writer,
and there is ONE of it: COPY and CTAS grew separate copies in the same week and had
diverged nine ways within it — `ROWS_PER_BATCH` sent by one and not the other, no
interrupt check and no counters on the CTAS side at all. It owns the connection,
the writer, the batch bookkeeping and the mid-bulk-load release protocol; who may
open one, and how many, is the policy above and is handed to it.

The policy never grants more writers than the pool has connections. An extra
writer's `TryStart` takes its connection with `ConnectionPool::TryAcquire`,
which never waits and is not counted in `acquire_timeout_count`: an idle
connection, a new one while the pool is below its limit, or none. With none, the
claim is `Busy`: transient, so the thread shares the global writer and asks again
on a later chunk (issue #380, as revised in two review rounds of #382). Waiting was the bug: the statement often holds one of the pool's
connections itself (the pinned one, or the source scan's), so the extra writer
waited `mssql_acquire_timeout` for a connection that could not free. A 300k-row
CTAS inside a transaction on a pool of two took 30 s; it now takes 0.84 s. A cap
of "limit − 1" would also have avoided the wait, but it idles a connection
whenever the statement holds none. COPY, CTAS and INSERT via BCP share the rule.

Since spec 062 W0 the **shared** writer is the same type. `TryStart` claims a
slot and a pool connection and may decline; `Adopt` takes the connection the
operator already holds — the transaction's pinned one, or the pool connection its
init acquired — and never declines. From there the two are one session: the
stream opens on the first `Write` (spec 075 W3 — never at init, where inside a
transaction the source may still be draining on that same pinned connection),
batches close and reopen at `flush_rows`, `Finish` sends the last DONE and hands
the connection back to whoever owns it (pinned stays pinned; a pool connection
goes back with `mssql_reset_connection` honoured, as on every other release path).
Before W0, COPY (`StartBulkStream` / `FlushToServer` / `BCPCopyFinalize`) and CTAS
(`ExecuteBCPInsert` / `AddChunkBCP` / `FlushBCP`) each carried a third copy of that
sequence; INSERT via BCP (spec 062) is built on the adopted session rather than a
fourth.

### The INSERT sink (spec 062 W2)

`MSSQLPhysicalInsert` has two paths, decided in `MSSQLCatalog::PlanInsert`
(`MSSQLInsertBulkPlan`): the statement path — batched `INSERT … VALUES`
through `MSSQLInsertExecutor` — for `RETURNING`, for an explicitly named
identity column (`MSSQLColumnInfo::is_identity`, W4: `INSERT BULK` keeps such a
value where a statement lets the server refuse it) and under
`mssql_insert_use_bcp = false`; the bulk path otherwise. The plan carries the
COLMETADATA of the inserted columns built from the catalog's own column
metadata (`BCPColumnMetadata::FromServerColumn`, W3 — no round trip), the
`INSERT BULK` text with `CHECK_CONSTRAINTS, FIRE_TRIGGERS, KEEP_NULLS` (a bulk
load ignores all three by default; an INSERT may not), and the target's shape.

At run time the rows are **staged** (`MSSQLStagedRows`, a `ColumnDataCollection`)
until they exceed `mssql_insert_bcp_threshold`; a load that never does goes as
statements from `Finalize`, byte for byte what the statement path sends. The
chunk that crosses the line opens the shared session — `Adopt` on the
transaction's pinned connection, else on a pool connection with a server
transaction of its own (`own_transaction`) — drains the buffer into it, and
every later chunk streams: a thread claims a writer of its own by COPY's
policy, or appends to the shared session under `write_mutex`. `Combine` closes
a thread's stream (`CloseStream`) and moves the session, connection and open
transaction included, into the global state; `Finalize` closes the shared
stream, commits every session, releases every connection. A failure anywhere
abandons them all — the load is rolled back, the message names the batch.

Parallel writers only where their transactional loads cannot block each other:
a **bare** heap under TABLOCK (BU locks) or a clustered columnstore without it.
Anything else — a clustered rowstore, a heap on row locks — gets one writer,
because two writers whose locks conflict deadlock **client-side**: B waits on a
lock A's uncommitted rows hold, so the server stops reading B's stream, so B's
thread blocks in `send()`, while A's commit is in `Finalize`, which waits for
B's `Combine`. The server sees no deadlock and nothing times out.

"Bare" carries weight, on both arms: SQL Server hands concurrent bulk loaders
compatible BU locks only when the table has **no indexes at all**. A heap with
a nonclustered index on it (a `PRIMARY KEY NONCLUSTERED`, any `CREATE INDEX`)
takes a Sch-M lock under the same hint and stalls each extra writer for the
30 s (or `mssql_query_timeout`, if shorter) its `INSERT BULK` waits; a clustered columnstore carrying one is worse —
the extra writer gets past `INSERT BULK` and times out mid-stream, which fails
the whole INSERT. The
base structure alone cannot answer this — `MSSQLIndexKind` comes from queries
that filter `index_id <= 1`, which is precisely the rows a nonclustered index is
not — so `TargetResolver::QueryTableShape` returns a `TableLoadShape` carrying
`has_nonclustered` beside `kind`, read live on the load connection when the
stream opens.

`mssql::LoadTransaction` (`copy/load_transaction.hpp`) is the bracket itself,
on one connection: `BEGIN TRANSACTION` with the ENVCHANGE descriptor captured
(every later request must carry it), `COMMIT` / `ROLLBACK` clearing it, a
no-op on a pinned connection. The three statement executors hold one through
`MSSQLStatementConnection` (W1c) — one connection per statement, so an
autocommit INSERT, UPDATE or DELETE is atomic too.

Since issue #451 an autocommit UPDATE / DELETE / MERGE does not take that
path: it **joins the statement's own DuckDB transaction** on its catalog, and
so does an INSERT under `mssql_insert_use_bcp = false`
and a CTAS under `mssql_ctas_use_bcp = false`. The sink's `GetGlobalSinkState`
-- `mssql_dml`'s InitGlobal for a pushed statement -- calls
`ConnectionProvider::JoinStatementTransaction`, which marks the catalog's
`MSSQLTransaction` joined, and so does every scan of that catalog at the top of
its InitGlobal (`joins_statement`, set by `MSSQLOptimizer`): DuckDB can
initialise a join's build side or a MERGE's source before the sink, so whichever
comes first pins. A connection is classified as pinned by identity
(`ConnectionProvider::IsPinnedConnection`), so a scan the optimizer did not mark
gives its pool connection back like any other. From then on the
statement is pinned exactly as inside `BEGIN … COMMIT`: `IsInTransaction`,
`GetConnection`, `MaterializeMutexFor` answer as in a transaction, the
optimizer materialises the scans of a catalog the statement joins (it reads the
same settings at planning), and `MSSQLTransactionManager` COMMITs or ROLLs BACK
when DuckDB ends the statement -- so an error later in the statement, Ctrl-C,
or a result DuckDB aborts (`QueryResult::Close` before the query ended, DuckDB
ef5b57f94ad) undoes the write, as it does a DuckDB table's. This is what
postgres_scanner and mysql_scanner do for every DuckDB transaction.

```mermaid
sequenceDiagram
    participant D as DuckDB (autocommit statement)
    participant S as DML sink
    participant P as ConnectionProvider
    participant T as MSSQLTransaction
    participant M as SQL Server
    D->>S: GetGlobalSinkState (or a marked scan's InitGlobal, whichever first)
    S->>P: JoinStatementTransaction
    P->>T: JoinStatement()
    D->>P: scan InitGlobal -> JoinStatementTransaction, GetConnection
    P->>M: BEGIN TRANSACTION (pinned)
    Note over D,M: scans materialise, batches go on the pinned connection
    D->>T: CommitTransaction (query ended)
    T->>M: COMMIT
    D-->>T: RollbackTransaction (error, abort)
    T-->>M: ROLLBACK
```

A writer is claimed by a **thread**, never allocated up front — because
`GetLocalSinkState` cannot see the global state, and the `INSERT BULK` text and
resolved columns are only settled by the DDL phase. Failing to get one is **not** an
error: the thread falls back to the shared writer, which is always correct. A load
must not fail because it could not go faster.

Since spec 070 W2 the claim is retried on **every chunk**, not attempted once on the
first. `BulkLoadSession::TryStart` returns three outcomes, and only the third is
final:

| Outcome | Meaning | Thread's next chunk |
|---|---|---|
| `Started` | this thread now owns a writer | stops asking (it has one) |
| `GateClosed` | the columnstore warm-up gate is shut | **asks again** |
| `Unavailable` | slot cap reached, or acquisition failed | stops asking (`may_claim = false`) |

The warm-up gate exists because the two goals collide on a **clustered columnstore**
target: fanning out immediately splits a small load across writers so no batch
reaches `MSSQL_COLUMNSTORE_ROWGROUP_ROWS` (102 400 — SQL Server's own threshold for
writing a batch straight into a COMPRESSED rowgroup), and the load silently lands
uncompressed in the delta store. So extra writers are held until the shared writer
has sunk one full rowgroup, then all of them open at once. A big load pays that one
batch (~0.1-0.2 s) and fans out; a small one never opens the gate and stays on one
writer, compressed. **Heap targets have no compression to protect and skip the gate
entirely.**

The threshold is the SERVER's constant, not `mssql_copy_flush_rows` — the setting
merely defaults to the same number. Keying the gate on the setting made
`mssql_copy_flush_rows = 1000000` serialize the first million rows onto one writer
(the shape W2 measured 1.3-1.5x slower and rejected), and made a `flush_rows` below
the threshold serialize rows for a compression that cannot happen at all. Below the
threshold the gate stays open.

`may_claim` — not the `pool` pointer — is the single switch for whether a thread may
claim. `MSSQLCatalog::GetConnectionPool()` returns a reference, so the captured
pointer is never null once init has run; transaction-pinning and limit-of-one both
arrive as `parallel_writer_limit`.

The writer count is therefore a **ceiling, not a floor**. With one DuckDB thread
driving the sink, `mssql_copy_parallel_writers = 8` still yields one writer — which is
why the parallel tests pin `SET threads`.

That ceiling is only half-checkable from SQL. The tests assert that
`mssql_copy_parallel_writers = 1` really disables the feature (exactly one pooled
connection created) but cannot assert that the parallel section ran concurrently:
`connections_created` is 2 even single-threaded, because the operator opens the
global writer's connection and the one sink thread then claims a session on top of
it. `MSSQL_COUNTERS=1` reports the truth as `writers=N/M`, but only to stderr.

### COPY into an existing table: one read of its columns

`TargetResolver::ValidateTarget` runs at COPY's init on the load's connection: it creates, replaces or
truncates the target as the options ask, and for a table that exists it reads the target's columns
**once** (`GetExistingTableColumnMetadata`: `sys.columns` by `column_id`, type, length, precision,
scale, nullability, collation). `ValidateExistingTableSchema` checks the source against that read and
returns it, and the load's COLMETADATA and the source-to-target mapping (by the target's DuckDB names,
issue #572) are built from the same read. Until the review of #574 the init read the columns a second
time for the COLMETADATA, and a column another session added in between could move a `_N` suffix and
send a source column's rows into another target column. A table the COPY itself created is read after
the CREATE, as before (it has no columns to validate).

```mermaid
flowchart LR
  init["COPY init<br/>(load connection)"] --> vt["ValidateTarget"]
  vt -- "exists, append / truncate" --> read["GetExistingTableColumnMetadata<br/>(the one read)"]
  read --> check["ValidateExistingTableSchema<br/>source vs target types"]
  check --> meta["COLMETADATA +<br/>BuildColumnMapping (DuckDB names)"]
  vt -- "created / replaced" --> fresh["read after CREATE"] --> meta
```

### Encoding: one resolution per column, one decision per chunk

`codec::ResolveWriteColumnOps(source, target)` maps each column to a `ScatterArm`
once, from the pair of types — never per value. The arms are the columnar kernels
(`DirectCopy1/2/4/8`, `IntConvert`, `FloatConvert`, `Decimal`, `Datetime`, `Guid`,
`VarString`) plus `RowFallback`.

**If any one column resolves to `RowFallback`, the whole chunk goes row-major** —
every other column with it. That is the single fact to keep in mind when touching
this layer: a column type nobody thought about does not cost its own column, it costs
the table. It is why `UTINYINT` mattered (SQL Server `tinyint` reaches the catalog as
UTINYINT, so one such column sent whole tables row-major) and why a HUGEINT column is
the standard way a test forces the row path.

The two paths must produce **identical bytes**. They are separate implementations, so
that is a claim tests have to hold up rather than something the structure guarantees —
`time_rounding_both_paths.test`, `smalldatetime_write.test` and
`string_bound_truncation.test` each load the same values down both and require them to
agree.

### Failure and cleanup

```mermaid
sequenceDiagram
    participant T as failing writer thread
    participant G as GlobalSinkState
    participant O as other writers
    participant S as SQL Server

    T->>T: close own stream, release own connection FIRST
    Note over T: the DROP below takes a schema lock on<br/>the table this connection is still loading into
    T->>G: load_failed.exchange(true)
    alt first to fail AND mssql_ctas_drop_on_failure
        T->>S: SET LOCK_TIMEOUT 5000; DROP TABLE …
    end
    O->>G: read load_failed at the top of Sink
    alt drop_on_failure = true
        O->>O: give up — rows in flight are wasted work<br/>holding a session against the table being dropped
    else false (default)
        O->>O: keep going — "keep what landed"
    end
```

Two lifetime rules that are easy to get wrong:

- a connection abandoned **mid-bulk-load is destroyed, not pooled**. Closing the
  socket is what rolls the `INSERT BULK` back server-side and drops its locks, so
  reusing it would leave a half-written load committed. This is why `connections_created`
  climbs by the writer count after each failed load while `active_connections` stays 0 —
  churn by design, not a leak;
- a CTAS killed from **outside** the sink (a cast in the `SELECT`, a read error, a
  cancelled query) never reaches either catch block, so the cleanup also hangs off
  `~CTASExecutionState`. It runs without a `ClientContext` — through `pool_handle`,
  not `catalog`, which may already be gone (issue #178) — guarded by `table_created`
  and `cleanup_attempted`.

### Reading a DML statement's response (spec 080, acceptance 7)

One function, `mssql::ExecuteDmlBatch` (`src/dml/mssql_dml_execute.cpp`), reads the
response to every statement a write sends row by row: an INSERT, UPDATE or DELETE
batch, and an INSERT … OUTPUT. The pushed DML (`mssql_dml`) and a bulk load's `INSERT BULK` go through it too.
Before it, the token loop was copied into each of those paths, and a fix reached
one copy at a time. Its invariants:

- **It reads to the end of the message** after a server error, a desync, or a
  timeout or interrupt once ATTENTION has been sent. The connection is then Idle
  for the next statement, or Disconnected when the ATTENTION was not
  acknowledged. A connection that broke is Disconnected, with nothing left to
  read.
- **A failed statement is a status, not an exception.** The status says what
  failed: a server error, a desync (the server ran the statement), the send, the
  read, the timeout or an interrupt. The caller fails its statement's connection
  and words the message. It throws only for a fault on the client side, such as
  an OUTPUT value that does not convert, or for a row whose value declares an
  impossible length (#682), and then the
  caller's Fail closes the connection it leaves Executing.
- **The deadline is `mssql_query_timeout`, per statement.** The pushed DML has
  none. Every wait goes in 1 s slices that ask `ClientContext::IsInterrupted`, so
  Ctrl-C cancels any of these statements. A read that a signal cuts short is
  retried, not taken for the deadline.
- **The first ERROR token is the cause**, and INFO tokens go to DuckDB's log.

The staged path's JOIN statement and the metadata and DDL statements still go
through `MSSQLSimpleQuery`.

---

## The backup reader (spec 085)

`src/backup/` reads SQL Server backup files (`.bak`, `.trn`) with no SQL Server: none of layers 1–4
takes part (no connection, no pool, no `MSSQLCatalog`), and the code-page / collation tables of
layer 5 (spec 091) are its only shared state. It is a stack of its own, planned in
`specs/085-backup-reader-core/spec.md`; this section describes what exists.

```mermaid
flowchart BT
  fs["DuckDB FileSystem<br/>(CachingFileSystem: local, s3://, https://)"] --> src["ByteSource / SourceAccess<br/>every family of one media set;<br/>ranges coalesced (backup_ranges),<br/>fetched sync or on the ASYNC pool"]
  src --> plain["plain family:<br/>MTF walk (WalkMtf)"]
  src --> cont["MSSQLBAK container:<br/>header, chain located from the tail,<br/>seek index → ContainerStream<br/>(decrypt (spec 087), then XPRESS / ZSTD / QAT_DEFLATE per block)"]
  secret["mssql_backup_key secret (spec 087)<br/>D3: longest scope, then thumbprint;<br/>unwrap → ContainerKeys / the DEK"] -.-> cont
  cont --> ds["WalkMtfDataSet<br/>(the container's MTF data set)"]
  plain --> set["BackupSetHeader<br/>TAPE / RAID, SSET, VOLB,<br/>trailer MQCI: SCIN, SFGI, SFIN"]
  ds --> set
  cont -. media label at 0x1E0 .-> set
  set --> opened["OpenedHeaders<br/>families checked to be one complete set"]
  opened --> info["mssql_backup_info"]
  src --> idx["PageIndex (built, used from PR 2)<br/>pass maps: ranked / runs;<br/>PassSearch over ordered passes;<br/>open pass over parallel ranges"]
  idx --> alloc["AllocationMap<br/>GAM (lazy), PFS → live"]
  alloc --> store["PageStore<br/>a live page's latest copy, checked<br/>(Present / Pending)"]
  store --> iam["IAM chains<br/>an AU's pages"]
  iam --> sys["system base tables (the bootstrap)<br/>five by literal layouts, checked against sysrscols;<br/>any other by its own description;<br/>FixedVar or CD records (RowRecord)"]
  sys --> model["CatalogModel<br/>schemas, every table (U / S / IT), columns,<br/>layouts + defaults, partitioning, views"]
  model --> tables["mssql_backup_tables<br/>mssql_backup_views"]
  model --> rec["records of a partition's in-row unit<br/>RecordView, LocateValue (types 0 / 1)"]
  rec --> stager["RecordStager<br/>codec staging + family kernels<br/>(FinalizeStagedColumn, shared with RowStager)"]
  rec --> lob["backup_lob (PR 2b; rows in PR 3)<br/>off-row pointer → LOB tree / row-overflow,<br/>every node checked; _mssql_lob map"]
  store --> lob
  lob --> stager
  stager --> scan["mssql_backup_scan<br/>+ _mssql_page / _mssql_rid / _mssql_page_lsn / _mssql_lob"]
  scan --> basetables["mssql_backup_catalog = the scan of schema sys<br/>(bk.sys.* when attached)"]
  model --> att["ATTACH … (TYPE mssql_backup)<br/>MSSQLBackupCatalog: schema / table entries,<br/>read-only; AttachedBackup holds the opened backup<br/>and its model"]
  att --> scan
  idx -. "a differential: PageIndex::SetBase<br/>(its passes, then the full's)" .-> idx
  idx -. "a file another backup supplies:<br/>PageIndex::SetParts (spec 101 E12)" .-> idx
  opened --> tail["stage 5: log tail (PR 5)<br/>backup_log_tail: MQTL blocks, sector parity,<br/>records; backup_fuzzy: FuzzySummary<br/>(transactions, IAM pages, page estimates;<br/>status by ShowingOf over a unit's records)"]
  tail --> info
  tail --> tables
  tail --> scan
  tail --> log["mssql_backup_transactions<br/>mssql_backup_transaction_records"]
  store --> tail
  tail --> rec090["restore mode (spec 090 PR 1)<br/>backup_recovery: RecoverTail -- redo, then undo<br/>of the open transactions; RecoveredPages overlay"]
  model --> rec090
  opened --> hk["memory-optimized tables (spec 101 part 2)<br/>backup_checkpoint: the PH6S files, the root;<br/>backup_in_memory_table: checkpoint + the logs' LOP_HK,<br/>rows in an uncompressed record's form"]
  tail --> hk
  hk --> stager
  opened --> fs["FILESTREAM files (spec 101 E8)<br/>backup_filestream: the PH6S tree's, by LSN,<br/>over the base's; read by WalkLob"]
  fs --> stager
  rec090 --> store2["a second PageStore over the same PageIndex:<br/>recovered pages first, the tail's PFS bytes<br/>(recovery := true, ScanBindData::Store)"]
  store2 --> scan
```

- **Rows of aborted transactions** (accelerated database recovery, ADR): a large rollback there leaves the aborted
  transaction's rows on the pages, and the server finds each row's version before it as it reads. So does the reader,
  below everything that reads a column. Where the boot page says the database has or had ADR (`BootPage::row_versions`),
  opening its tables reads the log tail first for the aborted transactions (`AbortedTransactions`: the checkpoints'
  lists and the rollbacks after them, whole or to a savepoint) and hands them to the `PageStore` (`UseUndone`), before a
  row of the catalog is read. A page the store gives then names it (`Page::versions`), and the system tables' reader, the
  scan and the LOB reader ask `PageVersions` for a record with a version tag: as stored, no row, or rebuilt -- from the
  record itself, the difference after it, or a row of `sys.persistent_version_store`, at a physical address, so no
  catalog is needed. No transaction's rows are held: a thread keeps the ids and at most 64 pages. A version not found is
  never silent: the row is read as stored with a WARNING, and refused under `fuzzy := 'error'`. A database without ADR
  pays one test of a pointer a page. Recovery (restore mode, a log version) redoes the tags with the rows -- a row's tag
  and the bytes it keeps are part of its record in the page model --, and recovers the version store as a table's rows
  are, between the catalog's first pass and its last (`PlanVersionStore`, `RecoveredBackup::versions`, spilled as a
  table's pages are); the aborted transactions are the whole path's -- less, in a recovered state, those the version
  cleaner has forgotten by its end (its reverts are redone, so a row still tagged with one is as committed), while a
  copy read without recovery keeps them all as undone. The change functions put each page of a state in
  that state's rows before they compare it (`PutInState`; a moved row's first place kept beside it, `Page::moved`).
- **Memory-optimized tables** (spec 101 part 2 step B-1) have no pages. `OpenedBackup` builds `InMemoryTables` once a
  backup, a cached stage: the checkpoint root its boot page names, with the DDL of the tail's LOP_HK records. A scan's
  `InMemoryScan` holds the row versions the tail ended and where the off-row values lie (`ReservedBytes`), and its
  units -- a checkpoint DATA file each, one for the tail -- are read by a thread each. The tail is always applied. A file
  encrypted under TDE is decrypted a segment at a time, under the DEK its own header names (`ContainerFile::key`), the
  keys selected again for every statement (`OpenedBackup::RequireCheckpointKeys`).
  A log version (step B-3) is the data version's root with the LOP_HK transactions of every log along the path
  (`OpenedBackup::InMemoryLogs`), each log a unit of the scan. The change functions compare versions of rows, not pages:
  a row version is (BeginTs, seq) and is never written again, so `InMemoryStep` gives those one state has live and the
  other has not -- over one root, from the logs past the older state alone; else by the checkpoint files the states do
  not share --, and the collector (`ChangeCollector`) pairs them by the primary key as it does any lone rows. It holds
  versions (`ReservedBytes`), never rows. A column whose type changed makes every row of both states a candidate.
- **The log tail read ahead** (spec 097 task 5): `LogTailCursor` reads the tail in 4 MiB chunks, one after another,
  and asks its stream once to read it in order (`RandomAccess::ReadInOrder`, DuckDB-free; null by default), telling
  it where before each chunk (`InOrderReads::Before`). A container maps the chunk to the file bytes its chain's reads
  of it start at, reading nothing (`ContainerStream::FileAtOrBefore`: the walk's frontier, or the mark before the
  block). A `BoundFile` keeps two waves ahead of the reads -- each up to 16 ranges of 8 MiB and at most a sixteenth of
  `memory_limit`, in pieces of the cache's block, fetched on DuckDB's ASYNC pool by a `TaskExecutor` and held in its
  external file cache until the reads pass them -- so a tail of terabytes holds two waves (a striped log's families
  share them: each family's waves a share of one stream's, `ReadInOrderAmong`, at least a piece each). A read waits only for its
  own pieces, in the cache (a block being fetched is waited for there, not fetched again); a wave going cancels the
  fetches not started; the cursor lets its waves go at the tail's end (or `StopReadingAhead`: restore mode's first
  pass, stopped at LastLSN). Only a remote file whose reads the cache keeps, not under a serial scope or DuckDB's
  threads 1.
  Every reader of the tail goes through the cursor: D11's summary, restore mode's two passes, the record listing.
- **A striped set's log** (spec 101 part 4, E2): its families split the log -- a data backup's tail, a log backup's
  whole log -- in 64 KB units. Each family carries one MSTL block per VLF of the log, the same in every family (the
  VLF's range in the log file, its unit), and an MQTL stream after it holding that family's units: unit j of a range
  is family j mod N's, dealt again from the first family in each VLF, the range's last unit padded with zeros.
  `StripedLog` (DuckDB-free, a `RandomAccess`) puts them back by that arithmetic: its address space is the ranges one
  after another, a read served by the families' streams (a container's data set, decoded, as any read of it), its
  reads ahead each family's own. `OpenedHeaders::LogStream()` is what every reader of the log reads -- the first
  family's stream for a set of one family, the `StripedLog` (made at the first read of the log, from the families'
  MSTL blocks) for several -- and `LogTail()` the tail over it, so D11's summary, the log map's positions, restore
  mode's passes, a log version's chain and the record listing read the log the same way whatever the set's stripes.
  The walk keeps an MSTL's range with its header (`MtfBlock::header`, `MSTL_HEADER_BYTES`), so building it reads
  nothing; a read of many units reads each family's units of a range a slab at a time (`STRIPED_READ_SCRATCH`, 512 KB,
  part of the cursor's reservation `LOG_CURSOR_BYTES`). A family with no unit of any range -- a quiet database's log
  backup striped over several files -- holds MSTL blocks and no MQTL stream; its trailer's SCIN letter says it is a log
  backup's, which is taken only for a family of a striped set (`RequireStripedIfStreamless`: a set of one file keeps
  its whole log in it). Families that do not describe one log (their ranges differ, a stream not holding exactly its share of
  units) are refused by name, at the first read of the log; the pages read as before.
- **The log tail and D11's fuzzy status** (spec 085 PR 5, stage 5): `OpenedBackup::Fuzzy` reads the log
  (`OpenedHeaders::LogTail()`, family 1's MQTL streams or a striped set's `StripedLog`) once (`LogTailReader` / `LogTailCursor`: 512-byte sectors put back, the slot array,
  each record's header; E3§6, checked against `fn_dump_dblog` record by record) into a `FuzzySummary`,
  kept with the opened backup and in its cache estimate (reserved with DuckDB in 4 MiB steps as it is
  read, `ReservedBytes`, until the cache's reservation counts it; a tail that fails its checks kept as
  its error, not read again; read at a function's init, never at bind): the transactions (state at LastLSN, begin / end
  LSN, the BEGIN's name), the pages laid out, and per allocation unit its IAM pages and an estimate of the pages
  its row changes touch (`PageSketch`, HyperLogLog, bounded by the unit's row changes, counted; the IAM pages only
  extents are set on kept apart, `set_iam_pages`, so an allocation names no unit) -- no change per page and transaction (spec 090 D11,
  2026-12-08: 698 MB of a 2 GB tail, 2.1 GB to build). A table's status (`FuzzinessOf`, over its base rowsets' units,
  kept per unit by the backup's `FuzzinessMemo`) reads the units' records again through the tail's log map
  (`OpenedBackup::UnitRecordsOf`) and judges each against its page's copy through the `PageStore` (`ShowingOf`):
  stale when a finished transaction has a record newer than its page's copy (a page not live in the backup: only
  after CheckpointLSN), dirty when an open one has one no newer (the copy holds what RESTORE undoes), a rolled-back
  one stale with records on both sides of the copy; an IAM page's changes made whole first (extents freed and set
  again by a rollback, judged last). It holds each page's copy state while it judges (a share of the pages a pass
  when past a sixteenth of `memory_limit`, the pass's states let go before the next), a rolled-back transaction's
  pages, the IAM pages' changes and the answers, reserved as they grow (`OpenedBackup::ShowingHold`). The listings give NULL when the tail cannot be read (`TailOrWarn`) -- a file that changed under the statement is an error, never a status unknown or a page read as Pending; the
  scan, the change listing and `mssql_backup_catalog` act by `fuzzy :=` (`CheckStatementFuzzy`: a
  table -- user or system, all in the model -- by its base units; the change listing each state against
  its own tail). `mssql_backup_transaction_records` walks the tail again through a cursor -- the summary read
  only when `transaction_status` is selected --, a row image laid on a page of its own and staged by `RecordStager` into the
  table's columns, built into a VARIANT.

- **Restore mode** (spec 090 PR 1, `recovery := true`, the ATTACH's `recovery`): `OpenedBackup::Recovered`, a stage
  beside the fuzzy summary (built once per opened backup, at a scan's init under the statement's bound files; waits in
  100 ms slices for another statement building it; a `FormatError` kept as its error, a file change or a pending page
  not; reserved by `ReservedBytes` as it grows and handed to the opened-file cache's estimate, `StatementRecovered`),
  runs `RecoverRecords` (`backup_recovery`, DuckDB-free) through the tail's log map (spec 090 PR 2 D10, PR 3 D11):
  pass 1 with `PlanCatalogRecovery` (the catalog's base tables, the IAM pages' bits, the PFS bytes, and since C4 the
  boot page's row -- a heap's of one slot, `BOOT_PAGE_UNIT`, its records among the allocation ones: their records
  alone, `MapRecordCursor`), the final catalog then read over its pages (`RecoveredBackup::tables` / `model`: a table
  created, dropped, renamed or altered in the tail as RESTORE has it), and the plan `PlanRecovery` makes of that model
  kept (`RecoveredBackup::rows`): each user table is recovered alone, from its units' records, when a statement first
  binds it (`RecoveredTableOf`). A table's row count under recovery is RESTORE's (spec 090, row counts): pass 1
  redoes the checkpoints' LOP_COUNT_DELTA into sysrowsets' rcrows and notes where the log last set each rowset's
  count (`RecoveredBackup::row_count_base`, with the LOP_HOBT_DELTA rows after it), and the table's own recovery
  counts the rows its records insert and delete after that, and the version cleaner's records' own changes (`RecoveredTable::row_delta`; `RecoveredRowCount`). Where the state's store names aborted
  transactions (accelerated database recovery) neither is the table's count: `CountVersioned` counts a columnstore's
  rows, and gives none for another table with such a row on its pages. The
  scan binds against the final catalog under
  `recovery := true` (`RecoverCatalog`), as the listings, `schema_changes` and an ATTACH with `recovery` do. So does
  the row change listing (spec 089 PR 1a: `table_changes` / `_insertions` / `_deletions`), each state's table
  recovered alone at init and read through its recovered store, the pages compared those written at or past the older
  state's `RecoveredBackup::watermark` (W: the lower of its LastLSN and the BEGIN of the oldest transaction its
  recovery undoes); `mssql_backup_changed_tables` names the tables to ask, from the pages' headers and the tables'
  page lists, no row decoded. For a step to or from a log version, or across fulls, `TwoStates::written`
  (`WrittenPages`) holds the pages the step wrote, read from the history's log backups covering [W, the newer state's
  LastLSN) (`FindStepWritten`, spec 090 C3): both listings take their candidates from it rather than from every page
  of the newer state (a minimally logged operation's from the log backup's data; none when a log backup is missing there). Under `rid_moves := true` (spec 089 PR 1c) the listing's collector keeps every changed row -- unpaired, or a rid pair that differs -- by a digest of its values (`RowValues`, the same in any record form, in row or off row), `LoneRows` partitioned by (digest, `_mssql_rid`) -- a row unchanged at one rid dropped there --, then two DuckDB `Sort`s by (digest, rid), one per state, read back side by side: a value's older and newer rows pair as moves, however many share it, with a chunk of each held (review of #823: the sort goes external past the operator budget, as DuckDB's own operators do); what is left goes to a second `LoneRows` by `_mssql_rid`, spilling as DuckDB's partitioned collections do. A rowset a TRUNCATE emptied or a SWITCH OUT took (`WholeRowsetsOf`) is read whole, its pages kept out of the owners others pair against; a TRUNCATE the units cannot tell (its reload took back the page it freed) is read from the logs between the states when the history holds them (`ReadLoggedTruncates` over `TwoStates::logged_sets`, at init -- the older state's own backup among them -- an older log version's path's from its W on (spec 090 C3) --, in LastLSN order --, `backup_log_truncates`: each backup's records streamed once, the transactions open at once held, its result -- or why its log was not read -- cached beside the backup's entry). The collector holds no entry a page: its work list is read off the partitions' page lists as units claim it, the page owners kept by extent (`PageOwnerIndex`). A clustered columnstore (spec 089 PR 1d, `backup_change_columnstore`) gives the collector its delta stores as cursors and its compressed changes as jobs a rowgroup each (`CompressedChanges`: both states' delete bitmaps through DuckDB's `Sort`, the listed tuples in a buffer-managed collection), whose tuples are returned through `RowgroupReader`; its moved rows pair by D4's key or, under `rid_moves`, by their values in DuckDB's form (`ColumnstoreDigests`). A table's indexes are read beside the model, not into it (spec 089 PR 1b:
  `ReadIndexCatalog`, `backup_indexes`, DuckDB-free): sysidxstats and sysiscols streamed, only the listed tables'
  rows kept, through the recovered stage's store under `recovery`, so a scan, which builds the model every
  statement, reads neither; `PickRowKey` is spec 089 D4's key -- the column set an import matches a table's rows by
  -- which `mssql_backup_indexes` lists and the key-change event compares. The importer's key is kept across states
  (review of #816): given (`keys :=`), the event fires when it is no longer a usable candidate's exact column set
  in the newer state, not when D4 alone would pick another there; a table not given compares each state's pick.
  ```mermaid
  flowchart LR
    plan["PlanRecovery(model)<br/>units: user tables' base rowsets (heap / clustered key / LOB)<br/>guarded: a delete bitmap of no layout, layout<br/>defining: the catalog rows a DDL changes"] --> run
    cursor["MapRecordCursor<br/>a table's units' records, through the log map"] --> run["Recovery::Run"]
    run --> redo["redo: a row record newer than its page's state<br/>(the copy, else FORMAT_PAGE: empty or its image);<br/>PFS: every record's after image"]
    run --> guard["NoteDefining: a catalog row changed →<br/>its table unrecoverable (DDL in the tail)"]
    run --> held["records of transactions open at LastLSN<br/>(the map's transaction table)"]
    held --> undo["undo the transactions open at LastLSN,<br/>newest first: heap / LOB physically,<br/>clustered by key (a split's logged moves), PFS"]
    redo --> state["RecoveredState: pages (D8 model: header + slots),<br/>allocated, formatted by unit, unrecoverable"]
    undo --> state
    guard --> state
    state --> overlay["RecoveredPages: rendered pages + PFS overrides"]
  ```
  A page under recovery is its 96-byte header and its slots' records (`RecoveredPage`, D8: an empty string an empty
  slot; records need not fit while recovery runs, the rendered page must, or its unit is unrecoverable). Redo takes a
  page's state from its copy when the copy is older than the record (a page with no base is judged at the end by its
  allocation); `RedoRowRecord` / `UndoRowRecord` are the per-record steps (`fuzz_backup_recovery`). The rendered pages
  and the PFS bytes the tail set form a `RecoveredPages` overlay that a second `PageStore` reads before the copies
  (`PageStore::FromRecovered`, `IsLive`), so every reader above the store -- records, LOB trees, the stager -- reads
  recovered pages without knowing it (D8). A unit's pages are its IAM chain as copied (no IAM record is redone, D2)
  plus the pages the tail laid out for it, less those the tail freed or gave to another unit (`ListUnitPages`, by
  `RecoveredPages::owner`: the last FORMAT_PAGE's unit). Undo walks the open transactions' records newest first and
  passes over a compensation record and what it already undid (ARIES: `LogRecord::COMPENSATION`, its undo-next LSN).
  A recovered table's scan passes over a page taken into use while the backup ran that recovery holds no state of:
  none of its rows changed there (an index's interior page a split laid out, D2 redoing no such record). A table any
  of whose base units is unrecoverable is read from the copies under the policy of `fuzzy :=` (D7); one recovery does
  not cover (a guarded unit the tail changed, an internal table) is read from them with D11's status -- a unit guarded
  for its records alone (a columnstore's delete bitmap whose layout could not be had) that the tail holds no record of is exact as copied and keeps no table from being
  recovered (PR 4, `KeepsFromRecovery`; none waived once pass 1 left a defining unit as copied). A ROW-compressed
  rowset is recovered (PR 4b, E26): its in-row records are CD records, redone in their stored form -- the ROW form --,
  their lengths by 086's CD walk and their ghosts by the CD type; undo finds a row by its key's values put in the
  uncompressed form by `CdRow`, a modify's key element a CD record of the key. A PAGE-compressed rowset too (PR 4c,
  D8 as amended): a page's state holds its records in ROW form and its latest compression information (`ci`: the
  copy's, else a `COMPRESSION_INFO`'s), a split's PAGE-form moves (byte 61 0x10) decoded against it -- and their keys
  noted in ROW form for undo --, and the page is rendered in PAGE form against that CI (`backup_cd_writer`'s
  `PageEncoder`, a stub written whole), the bytes the server's page holds for the same records.
  A clustered columnstore (PR 4) is recovered by its rowsets' roles: its columnstore rowset's LOB units physically (the
  tuple mover's and a bulk load's segments, LOB records or page images), each delta store as a clustered rowstore
  undone by its hidden int key, its delete bitmap as a PAGE clustered rowstore keyed by (rowgroup, tuple), its own
  layout's (`CatalogPartition::delete_bitmap_layout`; the scan passes over a page of it the tail laid out for no rows,
  as over a rowstore's); its metadata read over restore mode's catalog, its blobs through the recovered store. The
  catalog is recovered first (PR 2: pass 1,
  its base tables and the IAM bits; the final catalog read over them; then each table's rows alone), so a table is read in its
  committed schema. Since D11 (PR 3) the tail is read once, with D11's status, into a log map (`backup_log_map`: the
  transaction table, each unit's spans of log blocks, each page's last layout, the allocation records' positions --
  no record's bytes); pass 1 reads the catalog's and the allocation's records again through it, and each table is
  recovered alone when a statement first binds it (`OpenedBackup::RecoveredTableOf`: its units' records only, the
  outcomes from the transaction table, its pages over the catalog stage's -- `RecoveredPages::base` --, in DuckDB's
  buffer-managed memory while a statement holds it: `SpilledPages`, the table's `RecoveredPages::source`, the buffer
  manager's blocks evicted to `temp_directory` under `memory_limit`; the entry keeps only its verdict); undo finds a row
  a split moved where the split's INSERT_ROWS put it, never through an index of the whole table. A table whose changed
  pages' states pass an eighth of `memory_limit` is redone by page (D11 step 1.5b: its records kept in buckets by page
  -- `PageSpill` / `RecoverySpill`, the buffer manager's blocks --, each bucket read back once and each page redone
  once over its copy, only the pages undo may reach kept on the heap); a smaller one in log order on the heap, with no
  copy of its records. A full with its differential (PR 3) is recovered
  with the differential's tail over the overlay
  (085 D12): the full's tail is not redone, every page it would change after the full's DCM reset being the
  differential's copy (measured equal to RESTORE of the pair). Not: lake mode (dropped, DQ-52).

- **Encrypted and TDE backups** (spec 087): key material only through an `mssql_backup_key` secret
  (`backup_key_secret` [DuckDB]: checked at CREATE SECRET; `SelectContentKey` chooses one per file by D3 --
  the longest matching scope, then the certificate's thumbprint -- on every call, a cached entry included:
  `OpenedBackup::RequireKeysHeld`). The keys are `ContainerKeys` (the backup's key, a compressed TDE backup's DEK; E4c),
  held by the `OpenedFamily` (so by the opened-file cache's entry, zeroised with it) and handed to
  `ContainerStream`, `ReadContainerTape` and the pass search's `ContainerPassMedium`, which decrypt a block
  (`backup_crypto`: AES / 3DES CBC, the backup's layer outside the DEK's) before decompressing it into a
  buffer of their own. A key is unwrapped under RSA-OAEP / SHA-256 (2025's `CERTIFICATE_OAEP_256`), else PKCS#1
  v1.5 (2019's and 2022's `CERTIFICATE`) with OpenSSL's implicit rejection only, every failure one message
  (`UnwrapContentKey`). An uncompressed TDE backup's pages are decrypted by `PageIndex::ReadPage` with the DEK
  its data file's SFIN names, else its boot page's (`OpenPagesOptions::tde_key`, `ApplyTde`), wherever
  `m_flagBits` 0x0800 or 0x0400 (a regenerated DEK's) says so -- the pages of a backup taken half way
  through a key change each under its flag's DEK, the earlier one unwrapped from the boot page by the current one
  (`ApplyEarlierDek`, spec 101 E7). The header is then the server's for a page in clear, so both forms read the same
  page, and a page with a checksum is verified against it: one that does not verify (another DEK, damage) is a
  `PageVerifyError`, which `PageStore` makes an `UnreadablePageError`. The scan passes over such a page as it
  does a Pending one (its rows not read, one WARNING, refused under `fuzzy := 'error'`). Without a key,
  `mssql_backup_info` opens the backup and falls back to `ReadClearHeaders` on `MissingBackupKey` (D10), and a
  keyed row is bound again on every EXECUTE. A TDE database's log is decrypted block by block (spec 101 part 5, E3): `TdeLog` over
  `OpenedHeaders::LogStream()`, a block whose flags carry 0x4 decrypted after its sector parity is put back
  (`RandomAccess::UnsealLogBlock`) under its VLF's DEK -- each encrypted VLF's MSTL block names it, the database's
  (SFIN, container header) for one naming none -- and one still marked refused by name. `OpenedBackup::RequireLogKey`
  gives the keys once a statement: one a wrapped key, reused (from a previous statement, the container's open or the
  pages' build) with its secret asked again, or selected by 087 D3 through `SelectContentKey` -- unwrapped locally or by
  the secret's storage (`mint+unwrap://`), as the pages' DEK is. Every reader of the log asks it, and so does what
  serves a kept summary or recovered state, before its lock. Without the secret the tail's status is unknown with a
  WARNING (`TailOrWarn` takes `MissingBackupKey`), as 087 D9 had it for every TDE backup.

- **A differential over its full** (spec 085 PR 4c, `diff :=`): its own `OpenedBackup`, whose base is
  the full's (`OpenedBackup::Base`; a cache entry of its own, keyed by both backups' files). Its
  passes are header-scanned and its `PageIndex` answers what they lack from the full's
  (`PageIndex::SetBase`), so the `AllocationMap` and `PageStore` built over it are the overlay: the
  allocation pages the differential carries win, and liveness is recomputed from them. A table's
  pages are its IAM chain read through that store. A statement opens both backups' files, the
  differential's `FileBinding` naming the full's (`also`), so one `BindFiles` binds both.
- **A version put together from parts** (spec 101 E12): a partial backup's read-only files come from other backups of the
  history (`PartsFinder`: the same file, read-only since the same LSN, on the same recovery fork or before the forks
  parted). Each supplier is an `OpenedBackup` of its own, built for its pages alone (`EnsureTables(pages_only)`), held by
  the version (`OpenedBackup::Parts`); the version's `PageIndex` sends a supplied file's reads to it
  (`PageIndex::SetParts`). The version's cache key names its parts and their files, so another supplier is another entry,
  and two versions share one supplier's. A TDE supplier that knows no key of its own is read under the one its own
  log's last VLF names (`OpenedBackup::OwnPageKeys`), else the version's: the version holds them (`PageKeys`) and passes
  them with each read, never kept in the shared entry.
  Two more kinds of version are put together so. A differential whose files have different bases (E13) reads what it does
  not carry of a file from that file's own base (`PageIndex::SetFileBases`), whose pages may then all differ from the
  full's (`MayDifferFromBase`). A log version over file or filegroup backups of different times (E15,
  `HistoryPart::brought`) starts its log from the backup whose tail starts first (`OpenedBackup::TailSource`), its path
  from the one that ends first (`EndsFirst`); its copies are of no single time, so it is read under recovery only.

- **A log version** (spec 090 chain mode, C2a): a chain of `OpenedBackup`s, each log backup's over the
  version before it on its path (`OpenLogOver`, `CheckLogOver`; `IsLogVersion`), a full or a differential
  at the bottom -- each a cache entry keyed by every file below it, the files bound to the statement
  through the chain's `also` links. A log backup's data section (BULK_LOGGED: the extents its minimally
  logged operations wrote, which its log has no record of) is a page layer over its base's, as a
  differential's is (`OpenPagesOptions::log_extents`, passes mapped by their headers); one with none adds
  no pass. Its recovery reads its path (`RecoveryInputOf`): each file through its own log map, one record
  stream in LSN order (`ChainRecordCursor`, each record once across the overlap with the base's tail), the
  maps merged for the context (`MergeChainMaps`, with the carried pages taken as laid out -- `ChainMap`).
  A data file added since the data backup at the bottom (spec 101 E16, `AllocationMap::Added`) has no copy of a page
  below the log backup it came with (`MayHoldCopy`; its id may have been another file's), only the extents a log backup
  carries: recovery lays out the rest. So has a page past the end a file had in the data backup (`DataEnd`,
  `SetDataBackup`): the file grew in the log, and what a full under a differential holds there is of before a shrink.
  As a log backup carries such an extent and not always the PFS page that allocates
  it, recovery alone may ask for a page the copies call free (`PageStore::FetchForRedo`); readers get live pages only.
  A **point in time** (C5, `HistoryVersion::stop`) is a log version whose last log backup is opened with the record
  a STOPAT stops at for its LastLSN (`BackupSetHeader::whole_last_lsn` keeps its own), so every reader above stops
  there; `PointAt` picks its path, `OpenedBackup::FindStop` the record, and the stop is part of the entry's and the
  state's keys. It is in no history's list of versions; the catalog keeps the last 4 read (`points_`).
  Read under recovery only (`BackupHistory::logs_readable`); a table recovery cannot make exact in it is
  refused by name, never read as its base's copy. Each log version keeps a **redo stage** (C2b): pass 1's
  state after its records and before its undo (`RecoveryRun::Save`: the catalog's and the IAM pages under
  recovery, the PFS bits, the open transactions' held records, `tail_ci_`, the moves), serialized into
  DuckDB's buffer-managed blocks (`SpilledBytes`, evicted to `temp_directory` under `memory_limit`; only
  its block list on the heap). A version's pass 1 loads the nearest stage kept on its path below it
  (`RecoveryRun::Load`: layouts and transaction outcomes from its own merged map, the records of
  transactions that ended since dropped, and the moves and kept CIs noted for their units alone; a stage
  of another plan, or holding state of a page a later log backup carries, or from before a data file came
  under an earlier file's id (`ReusedFileIdAt`), is passed over for one further
  down or the whole path) and reads only the files after it; a data version keeps none. A carried page's header fields are kept
  from the pass's mapping (`PassMap::pages`), so `ChainMap` does not read the pages again, and a cached
  log entry over another entry of the same files below adopts that chain (`AdoptChain`).
  Its boot page is its base's redone through the path (C4: an
  ALTER DATABASE's rename, level or collation), checked against its own trailer after recovery, not at open.

- **An attached backup** (spec 085 PR 4b, `src/catalog/backup/`) is a second `StorageExtension`
  beside `TYPE mssql`, sharing none of layers 1-4: its catalog type is `mssql_backup`, so the
  pool, `MSSQLOptimizer` and the remote-pushdown hooks never see it. Its state is an
  `AttachedBackup` built at ATTACH: the `OpenedBackup` (the opened-file cache's entry, held while
  attached) and the `CatalogModel` for the ATTACH's `schema_filter` / `table_filter` and
  `schema_exclude` / `table_exclude`; the catalog's
  schema and table entries are built from it once and never change (no lock on the lookup path). The
  in-row units' page lists are a stage of the `OpenedBackup` (`UnitPageCache`, under its own lock,
  filled at a table's first scan, counted in the cache entry's estimate), shared by every scan of the
  same files. A table entry's scan is `mssql_backup_scan` on the entry's own `AttachedBackup`; a
  statement opens the backup's files again (`StatementFiles` keep the statement's `ClientContext`)
  and checks each against the ATTACH's size and version tag. The file functions resolve an attached
  name (`FindAttachedBackup`) before treating it as a path. A column's DuckDB name is the model's
  (`CatalogColumn::duckdb_name`): the backup's, but for columns of a case-sensitive database that
  differ only in case, which get the first `_N` no column of the table is named.

- **A history of backups** (spec 085 PR 4c-2, DQ-48): the catalog's versions, from every file the
  ATTACH names (`history true`: `ReadBackupHistory` reads each file's header only, `BuildHistory`
  orders the fulls and the differentials over them by finish, then checkpoint LSN) or from the backup
  it attached (a full; the full, then full + `diff`). Each version is a state of its own -- an
  `AttachedBackup` (`version` its number) and the schema and table entries built from its model --,
  built at its first lookup outside the catalog's lock (two lookups may build one together; the first
  is kept) and never changed after; the default version's at ATTACH. `SupportsTimeTravel`: the AT
  clause reaches `LookupSchema` (DuckDB carries it to the schema lookup), which answers with the
  version's schemas. The versions over one full share its `OpenedBackup` (the cache entry, each
  overlay's base), so the full is indexed once for a day of differentials.
  The versions follow the folder (spec 090 C6): a transaction's first touch lists it again when the last
  check is older than `cache_ttl` (`CheckIfDue`; no thread, one query checks, the others read the versions
  before it), and the transaction keeps the versions that touch saw, and the states it read, to its end
  (`MSSQLBackupTransaction`); its own refresh replaces them. A check lets go of the versions'
  entries (not the default's) nobody read for the TTL and nobody holds (`DropIdle`); their opened files stay
  in the ObjectCache, evicted under memory.

```mermaid
flowchart LR
  files["*.bak (headers only)"] --> hist["BackupHistory<br/>versions 1..N"]
  hist --> cat["MSSQLBackupCatalog"]
  cat -- "AT (VERSION / TIMESTAMP)" --> st["state of version n<br/>AttachedBackup + entries<br/>(built at first lookup)"]
  st --> full["full's OpenedBackup<br/>(shared)"]
  st -. "a differential" .-> ov["overlay OpenedBackup<br/>(base = the full's)"]
  ov --> full
  st -. "a log version (C2a)" .-> lv["log backup's OpenedBackup<br/>(base = the version before it)"]
  lv -. "pass 1 resumes from (C2b)" .-> rs["redo stage of the version below<br/>(SpilledBytes: buffer-managed)"]
  lv -.-> ov
  lv -.-> full
  hist --> snap["mssql_backup_snapshots<br/>bk.snapshots()"]
```

- **The file is untrusted input.** Every parser reads through `ByteReader` (`backup_bytes`), which
  checks each length, offset and count against its span; a read past one is a named `FormatError`,
  and the table function turns it into an `InvalidInputException` naming the file. Each MTF
  descriptor and stream header's XOR checksum is validated; the walk follows header lengths only,
  never a resync. `make fuzz-backup-replay` replays the seven harnesses (`fuzz/fuzz_backup_*`) over
  their corpora, which `fuzz/gen_backup_seeds.cc` builds from synthetic files only.
- **DuckDB-free parsers.** Everything but `backup_source`, `backup_open_pass`, `backup_opened`,
  `backup_function_common` and the functions (`backup_info_function`, `backup_tables_function`; marked
  `[DuckDB]` in their headers) builds without libduckdb (spec 085 D15), so the
  fuzz harnesses link no DuckDB. `test/cpp/backup/` runs in `make test-cpp`. `backup_record_stager` and
  `backup_scan_function` are `[DuckDB]` too (the codec's vectors).
- **I/O through DuckDB only** (D3 / D3a): a read is a byte range through `CachingFileSystem`, so
  httpfs secrets apply and a remote file's ranges sit in buffer-managed blocks.
  `mssql_backup_info` reads one range at a time. For the page index (PR 2) the open pass fetches
  waves of 8 MiB ranges side by side on the ASYNC I/O pool, planned by `backup_ranges` (which can
  coalesce adjacent ranges as the Parquet reader does; the open pass asks it not to, since its
  ranges are already as large as a request should be).
- **A compressed container is walked from known blocks** (DQ-41): its chain is located from the
  tail record at EOF−12304, which names the seek index, so the chain starts with checkpoints at
  block 0 and at the seek index's entries only. A read walks block headers from the nearest
  checkpoint before it, or from the nearest of the last 64 blocks it located past that checkpoint
  (`ContainerStream`; in a well-compressed container a checkpoint's span holds ~1600 blocks), and
  adds a checkpoint every 64 blocks and 1 MiB as it goes, so the chain is walked once, piece by
  piece, as it is read; opening reads the header, the tail and the blocks it decodes. The stream
  keeps its last decoded blocks, so a page read after the search that found it decodes nothing again. A tail of another layout makes the open walk the chain whole (`WalkChain`). Since spec 097
  (PR 1) a pass's blocks are found by resync from an arbitrary offset by default (`PassSearch`, E13: the fourth
  of four chained headers), the open priming its search with the pass's head -- the rest of the 2 MiB block a
  remote file's cache has fetched, at least 64 groups and at most 1024 (`PassSearch::Prime`); row data can forge a
  block chain in a stored block (spec 085 § Security), so `strict_layout` (a call's, an ATTACH's,
  `mssql_backup_strict_layout`) walks the chain instead, the internal `trust_layout` its negation; an opened backup
  is cached per layout (`mssql_backup_strict:` key prefix). An attached backup's layout is its ATTACH's, held by the
  attached backup (`AttachedBackup::layout_given`); one whose ATTACH took the setting's false is refused by name once the
  setting is true (`RequireAttachedLayout`, and the catalog's Opener before a version is read). Under `strict_layout`
  every page read out of a container's data set (`ReadPage`, and `ReadExtent`'s units) is checked against its
  checksum where it has one (`PageIndex::VerifyChecksum`; not the GAM / DCM pages the index build reads): a mismatch
  is a `PageVerifyError`, an unreadable page as a TDE page that does not decrypt -- passed over with one WARNING,
  refused under `fuzzy := 'error'` (review of #699); a plain family's pages are not checked. Since spec 097 task 4 (D8, each
  block decoded once by the task that read it) a scan reads a page's extent once (`PageIndex::ReadExtent` /
  `PageStore::LoadExtent`, its pages checked as `Fetch` checks one), takes a table's next extent from the chain's next
  block where that is its latest copy (`ReadNextBlock`), claims units of up to 256 pages (32 extents, one search each;
  fewer where a task's share of the partition is smaller) and
  the search reads a block's extent from its first page's 40 bytes (`XpressHuffmanDecodePrefix`). Values stored off row
  (task 4 part 3): a chunk reads the extents its values' pages lie in once each (`ScanLocalState::OffRowExtents`, slots
  from the chunk's budget), and a table whose values lie off row on at least as many pages as its rows' own
  (`UnitPagesOf`'s `>=`; the off-row units' IAM chains counted when the scan cuts the partition, kept with an attached
  backup) is cut into a task's share each.
  A value of three cache blocks or more (task 10, step 1) has its leaves read ahead of its walk (`LeavesReadAhead`,
  DuckDB-free; `LeavesAheadFor`): mapped first, a node's children of links read side by side before the map reads the
  first (`LobSink::Children`), then its leaves' extents a window at a time, side by side through
  `PageStore::PrefetchExtent`, kept by DuckDB's external file cache for the walk. The scan's values off row and a
  columnstore rowgroup's blobs, where the scan reads ahead (`LeavesAheadPay`).
  A page a task takes has its values off row read ahead together first (step 2, `ReadPageValuesAhead`,
  `ReadValuesLeavesAhead`, where a MAX type is projected): its rows' pointers collected, the values mapped side by side
  -- each run no further than the window takes --, their leaves one window. Not a value behind a 16-byte root pointer
  (text, ntext, image; a MAX type stored out of row): its length is its root's, and its walk reads a large one ahead
  alone.
  A clustered columnstore's compressed rowgroup that no row of the query's filters can come from is not read (spec 088
  task 7c): the scan reads the filters (`pushdown_complex_filter`, none taken) and checks each one-column filter against
  the segment's min and max (`SegmentBounds`, DuckDB's `CheckExpressionStatistics`) when it lists its pieces.
  A clustered columnstore's rowgroup (spec 088 task 7b) reads its column blobs through the same extent set, side by
  side on DuckDB's ASYNC pool (`BlobReadRunner`); since task 7's follow-up a segment is not held whole -- its tree
  mapped (`MapLobLeaves`), its head read, its words or VLD pages read through its leaves a window at a time
  (`OpenStoredBlob`; an ARCHIVE blob's frames decoded as wanted, `OpenUnwrapped`) -- and a primary dictionary is decoded
  once and shared by the readers that hold it (`PrimaryDictionaries`); its `syscs*` metadata is a lazy stage of the opened backup
  (`OpenedBackup::Columnstore`, reserved from DuckDB's pool), and a system table's extents are read side by side
  (`RunSideBySide`: a DuckDB-free hook, `RunOnAsyncPool` behind it, the calling thread's file bindings bound again on
  each task's thread). The open (spec 097 task 5) reads in rounds: a remote file's head and tail together where its
  headers are read (`StatementFiles::FetchEdges`), a ranked pass's rank checks side by side, the catalog's tables
  warmed (`WarmUnits`: IAM chains with each unit's first and root pages, then their first extents) -- the bootstrap's
  and the base tables every model reads once an opened backup, the modules' texts and the columnstore metadata by the
  model whose scope needs them, the partitioning tables for a database with a partition scheme; a warm-up only where
  it pays (`WarmUpsPay`: side by side, its reads kept -- a remote file's where DuckDB's external file cache serves it,
  as `CachingFileHandle` decides, its freshness deadline included (`ByteSource::KeepsReads`), a local one's by the
  OS), its errors left to the reads that follow (the first that is no format error, I/O or interrupt logged). An
  encrypted container of one file stored without compression has its pass's blocks placed by arithmetic
  (`ContainerStream::PlaceByStride`, D3: the span's sums prove stored blocks one size; a placed block's header checked
  as it is read) and its pass 1 ranked as a plain backup's. A pass's search keeps the blocks it places as samples, as
  many as 1/64 of DuckDB's memory limit an opened backup holds (at least 4 K a family, 256 K with no limit; its
  known-empty spans counted), thinned past it (`PassSearch::ThinLocked`).
  *Many tables* (spec 097 task 6): sysallocunits' extents are warmed from its own row on its first page, before its
  leaf chain is walked, where they lie spread over eight cache blocks or more no read has touched
  (`PageIndex::RegionsUnread`: side by side, the searches read up to two blocks more than the walk). A searched
  container pass can be **swept** (`PassSearch::Sweep`): read whole as 8 MiB ranges, a wave of them fetched as one span
  in pieces of one cache block each, held as the cache's blocks while its ranges are walked (`SweepSearchedPasses`, at
  most an eighth of `memory_limit`), each range walked from a resync on the ASYNC pool (`ContainerPassMedium::Walk`);
  under `max_threads := 1` or DuckDB's threads 1 one range a wave, its pieces fetched one after another and walked on
  the calling thread (one request at a time, #733's rule). Every other read under that scope keeps the rule too: a
  range across several of DuckDB's cache blocks -- which DuckDB would fetch side by side, or split alike with its
  cache off -- is fetched a block at a time (`ByteSource::Fetch`, spec 097 task 10 item 6).
  Every group is kept as a sample, and the spans between them as empty. A range's resync must be a block the walk
  before it reached (a planted chain breaks the order: OrderBroken, the sweep given up, the pass left to its searches);
  a sweep that fails otherwise is given up too (`GiveUpSweep`), and one in progress is not waited for (`try_lock`). A
  pass counts the regions -- remote cache blocks, `region_bytes` -- its kept groups and empty spans lie in
  (`PassSearch::CoveredShare`). Its passes and its full's (`PageIndex::SweepablePasses`) are swept:
  - under `mssql_backup_sweep` (a call's backup the opened-file cache keeps) or an ATTACH's `sweep`, before the
    bootstrap is read (`EnsureTables(context, sweep)`, `AttachedBackup::sweep`, `OpenedForStatement::sweep`), each
    time the entry is built (again, after the cache let it go); not a remote file whose reads DuckDB's external file
    cache does not keep (the pass would be read whole and kept by nothing; a WARNING once a pass, `NoteSweepSkipped`);
  - by itself (`SweepWhenWanted` -> the DuckDB layer's `SweepWherePays`: warm-ups pay and the file is remote), each
    pass once half its regions are covered and its groups fit the samples' cap (`PageIndex::SweepWanted`): at the
    open, `WarmUnits` asks with the extents the catalog's IAM chains list; between statements, `EnsureTables` asks
    with what was read; at a scan, once it has taken its first units and a task comes back for its second, in the
    background on the scan's own ASYNC executor, stopped at its next wave and drained when the scan ends (`SweepAfter`,
    `ScheduleSweepForScan`, `SweepStopScope`, spec 097 task 10 item 5), with its table's extents (its partitions' IAM chains,
    side by side; the LOB units' where it reads a large value, the row-overflow units' a variable-length one), where the searched passes' compressed bytes fit a quarter of `memory_limit` -- not a
    columnstore's, a restored model's or a differential's scan; a pass that carries every allocated extent
    (`IndexedPass::carries_all`: a full's pass 1, one family) is wanted too where those extents are half its groups. Asking never fails a read (it may read a pass's tail); an interrupt during a sweep ends the
    open or the statement. The warm-up's second round runs after
    a sweep too: what lies in a pass no sweep read -- a stripe's other family, a differential's full, a pass mapped by
    its headers -- is warmed as with none.
- **The media set is checked whole** (`OpenBackupHeaders`): one backup set of each file, at the
  call's `position` (spec 101: a file of several sets, appended with NOINIT, is located once -- the filemark list
  of its last block, `MtfFileSets` / `LocateContainerSets`, `LocateFamilySets` -- and the set walked alone), one
  backup set GUID and one media set in every family, every
  `FamilySequenceNumber` of `FamilyCount` present once (a missing one is named), and the trailer's
  `BackupSize` (SCIN +96, the set's) equal to the sum the families' layout gives. A container's
  data set has no TAPE block: its media label is the chain block at 0x1E0 (`ReadContainerTape`).
- **The trailer is the source of the database fields.** SCIN (in MSLS's MQCI) carries the backup's
  kind (msdb's type letter, +87: the streams cannot tell a log backup that carries bulk-logged
  extents from a full), the LSNs, dates, version, compatibility level, collation (its TDS form, named through spec 091's collation
  table), fork ids, recovery model, `BackupSize` and `CompressedBackupSize` (+344); its offsets are
  spec 085 § Rules. The boot page cross-checks them once the page store exists (task 11); a log version's (spec 090
  C4), which a log backup carries no copy of, once recovery has redone its base's (`OpenedBackup::Recovered`).
- **Pages (built for PR 2).** `PageIndex` maps where each page's latest copy lies: a pass ranked
  from its allocation pages, or as runs where the order breaks. A full backup's first pass is ranked
  from its GAMs (one plain family; a file of four GAM intervals or more has them read side by side ahead of the chain,
  in waves each placed by every group read before it and in windows a share of the memory limit holds, a warm-up of
  the file layer's cache, `StartGamWarmUp`, spec 097 task 10) or searched by bisection rather than read (`PassSearch`: a
  striped set, a container, or a rank that failed), its order checked at every probe
  (`OrderBroken` → mapped by headers). A differential's first pass is ranked from its GAM and DCM (one plain family) or,
  compressed or striped, searched with the set of extents its DCM marks (`DcmSet`, `SearchedDcmBuilder`: put right where
  the database changed while the backup ran, its count checked against the pass's; spec 097 task 11): an extent the set
  lacks is its full's. Every other pass is mapped by its page headers. `AllocationMap` decides which pages are live
  (GAM allocated, PFS 0x40; the file's Size is a lower bound). `PageStore` hands out a live page's
  latest copy with its header checked, or `Pending` for a page that became live while the backup ran
  (its content in the log tail; `Read` throws it as `PendingPageError`, which the catalog model names
  on the views, computed columns and added-default tables that need `sysobjvalues` / `sysseobjvalues`
  rather than failing the listing). A table's pages come from its allocation unit's IAM chain (DQ-40,
  `backup_iam`), the page header's AU only a check.
- **The catalog's base tables** (`backup_system_tables`, PR 2b): the bootstrap's decoder through a
  rowset's physical layout (sysrscols, named by syscolpars), a FixedVar record or a ROW / PAGE-compressed
  CD one alike (`DecodeRow` over `RowRecord`, the scan's `CdRow`; the layout carries `cmprlevel`). The five bootstrap tables cannot be
  described before they are read, so their layouts are literals decoded by the same decoder:
  sysallocunits along its leaf chain from the boot page's `dbi_firstSysIndexes` (and its own IAM
  chain must list the same pages), the other four through their IAM chains by their fixed AU ids.
  Every literal is then checked against the tables' own description of themselves, so a version
  that moves a field is refused by name, not misread. Any other system table is read through its
  own description (`ReadSystemTable`).
- **The catalog model** (`backup_catalog_model`, PR 2b): schemas, every table of the database -- user ('U'),
  system base ('S'), internal ('IT', its parent), `is_ms_shipped`; owner, 2026-11-22: one description and one
  scan for all, `mssql_backup_catalog` the scan of schema `sys`, an attached backup's `bk.sys.*` entries; the
  resource database's (negative ids, no rowset here) left out -- (columns with their
  type names from `sysscalartypes`, rowsets, allocation units, shape, rows, the base rowset's layout
  with the defaults of columns added after rows were written) and views (definitions, Latin-1 or
  UTF-16, an off-row one read by `backup_lob`). A table the scan cannot read is listed, `decodable`
  false, with its reason (spec 085 D13). A partitioned table (PR 2c) carries its partitioning -- function,
  parameter type, boundaries (sql_variants, as VARIANTs of D6's types in the function), scheme,
  destinations, NEXT USED, column -- checked to agree with its fanout, and each partition its own layout (the
  scan decodes rows per rowset). Each live physical column is checked against its `syscolpars` row
  (xtype, precision, scale from `sysrscols.ti`, PR 2d) and a fixed type stored as a variable column refuses the
  table by name, but a decimal: the vardecimal storage format, its value put in the uncompressed form as it is
  located (`RowRecord::Locate`).
- **How a column is read** (`ReadingOf`, PR 2d): never refused for its type (owner, 2026-11-11). A type
  the reader converts takes D6's DuckDB type -- every collation, the double-byte code pages included,
  through spec 091's kernels on the client --, the CLR system types and `sql_variant` the TDS path's
  kernels (spec 093 T8a / T8b, `backup_type_forms`); one whose conversion is still to come (a user CLR type,
  a type the reader does not know) is its stored bytes, a `BLOB` (a `vector` is `FLOAT[n]`, spec 093 T8d); a `json` column
  (SQL Server 2025) is decoded from its stored binary form by the codec's Json kernel (spec 086 PR 6:
  `JSON`, or a `VARIANT` under `json_as 'variant'`); an `xml` column, typed or not, is rendered from its stored
  MS-BINXML form to the server's text by the codec's Xml kernel (spec 086 PR 4, `codec/xml`: a `VARCHAR`).
  A column under Always Encrypted (spec 101 E10) is its ciphertext, a `BLOB`: the model describes it as the
  varbinary it is stored as whatever its declaration (`CatalogColumn::declared`, the listings' alone), so every decoder
  reads what is stored.
  Not readable, named: a computed column not persisted (no stored value), a column set (computed from
  the sparse columns, not stored). The scan registers the columns that are not readable as virtual columns, so
  `SELECT *` leaves them out and naming one is refused with its reason. A sparse column is read from the record's sparse vector (spec 086 PR 3,
  E24: the last variable column, after the regular ones stored (trailing NULL and empty ones are not) -- or
  before a forwarded record's back pointer -- tagged `0x0005` (the tag decides where the null bitmap says no regular column is stored at that index; where it says one is, the tagged column must also carry only the layout's sparse ids and end at its last value, else it is read as that regular column only at a LOB root pointer's 16 bytes and refused by name at any other size), its entries by `sysrscols.hbcolid`; `FindSparseVector` once per record,
  in `RowRecord::Fixed`, `LocateValue` the entry; an off-row entry under bit 15 walked as any). `mssql_backup_tables.columns` and the scan take this one answer.
- **Rows** (PR 2d). A record (`RecordView`, allocation-free) is split by its header alone; types 2-7
  (stubs, index and LOB records, ghosts, version ghosts) are not rows, a forwarded record's last
  variable column is its back pointer, a version tag (statusA 0x40) trails the record unread.
  `LocateValue` says where one column's value lies (Null / Inline / OffRow / Default, by § Rules,
  records); `RecordStager` appends it into the codec's staging -- as it is for every type but
  datetime, smalldatetime, money (halves swapped) and bit (its bit of a shared byte) -- and publishes a
  chunk through the TDS path's family kernels, so a value decodes as `TYPE mssql` decodes it. A value
  stored off row is read since PR 3 (below). `mssql_backup_scan` cuts each partition's in-row IAM-listed pages, in page order, into units of
  64 that DuckDB's tasks claim one at a time (PR 2e; a chunk is one unit's rows, its batch index the
  unit's, `max_threads` bounding the tasks; each call reserves its chunk's decoding against half of
  `max_memory` and DuckDB's memory, D17's wait-then-refuse rule in `ReservationGate`); a container's stream decodes outside its lock, each
  thread keeping its last block, and locates a block from the marks of the span it walked so far (a
  mark per 256 KiB of the file, a span walked only up to the block read), a plain file's pages read in
  order come from the thread's 256 KiB read-ahead, and the pass search guesses an extent's group from the sample below
  it. Over a remote file a task claims its units through DuckDB's `ScanReadAhead` (spec 097 task 4 part 2): units
  ahead of the decode have their extents' blocks located and read on the ASYNC pool, not decoded
  (`PageStore::PrefetchExtent`), into the external file cache, and a task whose unit's reads are not done parks
  (BLOCKED); how far ahead is DuckDB's `read_ahead_depth` and memory reservation (`ReadAheadPays`: a rowstore's units,
  a remote file among the backup's, every file's reads kept, not a container under strict_layout). It adds the virtual `_mssql_page`, `_mssql_rid` (a heap row's
  original place = its `%%physloc%%`; a clustered row's key and uniquifier) and `_mssql_page_lsn`.
- **Values stored off row** (`backup_lob`, PR 2b for view definitions, rows since PR 3; forms
  measured in E21). A complex column's in-row bytes are told apart by their length: 16 a pointer to
  a root record (text / ntext / image with `text in row` off, and a MAX type under `large value types
  out of row`; with `text in row` on, a long value takes an in-row root), 24 of kind 2 a row-overflow pointer to one DATA
  fragment in the rowset's ROW_OVERFLOW_DATA unit, 12 + 12n of kind 4 an in-row root over up to
  five links (kind 5 is the sparse vector's tag, E24, and is refused as a value). `WalkLob` follows the tree over `PageStore`'s live pages and checks every node as it
  reads it: a node's bytes are what its parent claims (but the DATA fragment of a node's last link,
  which a truncating `.WRITE` leaves with a stale tail), its level agrees with its children, its page
  is of the form's unit, each fragment is referenced once, a NULL root (a text value updated to NULL
  keeps its pointer) is NULL; up to 2^31 − 1 bytes. A character can straddle two fragments, so a
  value is decoded across them. `RecordStager::PrepareRow` measures a row's off-row values before it
  is staged and the scan reserves them by D17's rule (`CallReservations`: served from a grant's
  credit, so a chunk's rows do not each take the gate's lock; a refusal with rows staged closes the
  chunk before the row); a value of 1 MiB or more goes straight into its vector -- a BLOB or UTF-8
  text copied, UTF-16 and code-page text decoded in 64 KiB blocks, a cut character carried -- and a
  shorter one is staged for its column's kernel. The map-only walk (the leaves are their parents'
  claims, not read) builds the virtual `_mssql_lob` (`backup_lob_map`, format 0x01): every off-row
  value of the row with its in-row pointer and its nodes, for spec 089 to splice a value a
  differential changed in part. A thread keeps the last GAM interval and PFS page it was answered
  from (`AllocationMap`, read with no lock), so an off-row page's liveness check takes no lock.
  Fuzzed by `fuzz_backup_lob`; compared with RESTORE on `lob.sql`'s fixture.
- **ROW compression** (spec 086 PR 1; `backup_cd_record`, E22's measurements): a rowset whose
  `sysrowsets.cmprlevel` is 1 holds CD records -- a header byte, a column count, 4-bit CD codes, a
  cluster array past 30 columns, the short and long regions -- and every column is a CD index
  (`-offset - 1`). `CdRow` walks a record once and puts each value in the form an uncompressed record
  holds it (an integer from its sign-flipped big-endian bytes, a decimal from vardecimal, a float
  padded back, a datetime from its one integer, char / binary / nchar padded, SCSU decoded to
  UTF-16), so the stager's arms, the family kernels and `_mssql_rid`'s key bytes are the uncompressed
  path's: a `RowRecord` is either form.
- **PAGE compression** (spec 086 PR 2; E23's measurements): a page whose header flags carry `0x80`
  holds a compression-information record at offset 96 (`ReadPageCompression`: flags, the anchor record --
  a CD record of each column's prefix, not padded --, the dictionary's entries in their CD form). Its
  records are CD records whose values `CdRow::Read` rebuilds with it before the ROW decoding: a symbol
  (code 12, one byte) is its entry, an anchored column's value its prefix of the anchor's (one byte, or two
  with `0x80`) and its suffix, EMPTY there the anchor's value. A page without the flag is a ROW page of
  the rowset. The scan reads a page's record once per page; `table_changes` compares a PAGE row by its
  values in the uncompressed form (`PageRow::bytes`, by column id in the newer state's columns, as
  `masked`), so a row moved, a page rebuilt with another anchor and dictionary, or a column added between
  the states is no change -- every row of a table one of whose states holds a PAGE rowset
  (`ValueForm`), and passes over a page's unchanged records only when both
  versions' compression information is the same (`SameCompressionInfo`). A ghost forwarded record (type 5,
  a forwarded row deleted under row versioning) is a ghost, under ROW too. Fuzzed by
  `fuzz_backup_page_ci`; compared with RESTORE on `page.sql`'s fixture.
- **Prepared statements** keep the row their bind read (`SupportStatementCache`); `reread := true`
  binds again on every `EXECUTE`.
- **The opened-file cache** (D9, PR 4a): what an open read -- headers, page index, allocation map,
  bootstrap tables -- is an `OpenedBackup` in the DuckDB instance's `ObjectCache`, keyed by every
  file's path, size and version tag, evictable by its memory; the next call on the same files takes
  it, and builds only its own catalog model. It holds no file: the handles of a `ByteSource` keep the
  ClientContext that opened them, so every statement opens its own (`StatementFiles`; a remote file once a statement
  (a history's listing aside, which keeps nothing),
  the files it needs side by side on DuckDB's ASYNC pool, its handle kept in a `ClientContextState` until the statement
  ends and shared by the statement's sources: `ByteSource::OpenSideBySide`, spec 090 C3) and the long-lived
  objects read a family file through a `BoundFile`, which reads through the statement files bound
  to the reading thread (`BindFiles` in each bind / init / execute that reads). The shared state was
  already safe across threads (the chain's spans, the searches' samples, the GAM bits and PFS pages
  under their locks; the threads' last block / page keyed by object ids), so two statements read one
  entry at once. `mssql_backup_cache = false` opens anew.

Samples: `test/data/backup/` (synthetic, made by `test/backup/gen/generate.sh` on a throwaway
container, with the golden `RESTORE HEADERONLY` / `LABELONLY` / `FILELISTONLY` beside each), checked by
`test/sql/backup/mssql_backup_info.test` and, every field, by `make test-backup-golden`
(`test/backup/compare_info.py`, also in `ci.yml`'s build job on every pull request), with no SQL
Server. Every column `mssql_backup_info` returns is compared or listed with its reason (`UNLOCATED`,
`NOT_COMPARED`), and `--expect-major` asserts the version and the set list it makes.

**The oracle lane** (`.github/workflows/backup-oracle.yml`, spec 085 PR 2a), when it runs (it needs
the repository's R2 credentials), makes the fixtures' backups -- the samples' database, the catalog
fixture, partitioned tables of every boundary type, two data files and a file removed, backups taken under a running workload, and data past
one GAM interval, and from PR 2d the record forms of user tables (`rows.sql`) and the double-byte
code pages (`dbcs.sql`), from PR 3 every off-row form (`lob.sql`); `test/backup/gen/*.sql` -- on SQL Server 2017, 2019, 2022 and 2025 (each image pinned by digest in `test/backup/gen/images.txt`): what that version can make --
ZSTD on 2025 only, `MS_XPRESS` named from 2022 and plain `WITH COMPRESSION` before -- and stores them in R2 under `oracle/<key>/<version>/<run>/`, `<key>` a hash of `test/backup/gen/`:
they are made again only when the generator, the data or an image changes, or when a `DONE` names
a run that is no longer stored. `<version>/DONE`, written last, names the run whose upload is
complete, so two runs generating one version never mix their files. A push to main whose
comparisons all passed removes what no run reads or writes any more: in main's key a run no `DONE`
names once `DONE` has named another for a day and the run's own newest file is a day old (a
cancelled upload's orphan included), and any other key once nothing under it has been written for
a week. `DONE` is read again before each delete, a whole key loses its `DONE`s before its files,
and main's runs are never cancelled, so a delete cut short cannot leave a `DONE` whose files are
gone. The reader is compared with the server's answers reading them from R2 through `s3://`,
in a build with httpfs and DuckLake linked in statically and curl from vcpkg (`make backup-oracle-build`): the
reader's own I/O path, not a copy. The rows
(`test/backup/compare_rows.sh`, PR 2d) are compared against the database itself: every quiet full
set restored on a throwaway server of its version, each table `EXCEPT ALL` both ways through
`TYPE mssql`, a heap's `_mssql_rid` against `%%physloc%%`. Every chain of backups is applied to a DuckLake too
(`mssql_backup_apply`, `test/backup/compare_apply.py`, spec 089), and the lake's snapshot of each version compared
with the database restored to it.

```mermaid
flowchart LR
  gen["test/backup/gen/<br/>generate.sh · samples.sql · images.txt"] --> key["key = hash(gen/)"]
  key -->|"no DONE for a version"| make["generate: throwaway SQL Server<br/>backups + RESTORE …ONLY"]
  make -->|"aws s3 cp, DONE last"| r2[("R2 oracle/&lt;key&gt;/&lt;version&gt;/&lt;run&gt;/")]
  build["build: duckdb + mssql + httpfs + ducklake (static)"] --> cmp["compare_info.py<br/>mssql_backup_info vs RESTORE"]
  r2 -->|"s3:// through httpfs"| cmp
```

### The applier (spec 089 PR 2)

`mssql_backup_apply('src', 'lake')` reads the change feed above and writes an attached DuckLake through DuckDB's own
SQL, never a lake object of its own. One CALL applies many versions, each a lake snapshot of its own, so it runs every
step on a **side connection** (`ApplySession`, `backup_apply_session`: a `Connection` of the caller's database
instance, the caller's session extension settings copied in) in a transaction of its own; the CALL is refused inside
the caller's transaction. The steps come from `PlanSteps` (`backup_apply_steps`, DuckDB-free) over
`mssql_backup_snapshots` and the registry's head; the registry is lake tables, schema `__mssql_backup`
(`backup_apply_registry`). Invariants:

- **The registry is read in the step's own transaction, and every commit UPDATEs its head row.** A commit of another
  applier is then either seen by the step (its transaction's snapshot is after it) or a conflict at the step's COMMIT
  (DuckLake's rule: an UPDATE conflicts with another's) -- no version is applied twice. Read before BEGIN, a commit in
  between was neither (three appliers at once applied 7 of 105 versions twice).
- **A conflict is retried from the registry read again**; one after which the head moved is another applier's
  progress, at no cost to `conflict_retries`.
- **A step checks for foreign writes from the snapshot the last step checked through**, its transaction's newest, not
  from the applier's last commit: a write committed while that step ran is below its commit. The range starts at the
  oldest snapshot left (expiry removes snapshots, and DuckLake's change functions look their start up exactly).
- **The side connection lives for the CALL's steps only.** Its context's base is the caller's (so an interrupt reaches
  it), and the caller's query holds the function's state: the session is dropped when the steps end or one fails.
- **The applier's commits are told by their author** (`mssql_backup_apply`) and their extra_info, which begins with the
  backup set: how `mssql_backup_lake_snapshot` finds a version's snapshot (DuckLake numbers it at commit) and how the
  foreign-write check tells the applier's snapshots from other writers'. A table's load before its step (below) begins
  with `{"loading":`, never a version's.
- **An import has one place in a lake** (`LakeTarget`, PR 5): the root, or one schema at it (`parent_schema`). Its tables,
  its registry with the head, and its commits (their extra_info begins with `{"parent_schema":"<lower case>",`) are told
  from another import's by it everywhere: a commit of another import is another writer's. Statements take
  `Schema` (`lake.crm.dbo`), DuckLake's functions and snapshot log `SchemaPath` (`crm.dbo`). Tables are listed through the
  catalog, by their schema's parent.
- **A backup file is deleted by what it holds, not by its name** (`backup_apply_cleanup`, PR 3). The registries of every
  import in the lake choose the candidates; each file's sets are read again, past the file cache, before it goes.

**The tables (PR 2b, `mirror`; `backup_apply_tables`).** A step plans each table from the source's listings at Q
(`mssql_backup_tables`, `mssql_backup_indexes` under recovery) and the registry's `tables` / `columns`:

- **Each table moves from its own version** (D8): the head's while `applied_backup_set` is NULL, else the one it holds
  (it lagged at an unrecoverable step, or was loaded ahead of its step). The feed is asked once a P
  (`mssql_backup_changed_tables`, the registry's keys given: D4's kept key), and a table with row changes reads its change
  set once (`mssql_backup_table_changes` into a temporary table) for D3's statements: by key -- the rows a TRUNCATE or a
  SWITCH OUT removed, the keys removed and not added again, one MERGE --, or by `_mssql_rid` for a keyless table.
- **A table the lake lacks is loaded in a commit of its own before its step** (`per_table`), each such commit moving
  the head row's count: two appliers loading at once conflict, and a step whose count another commit moved is planned
  again; between its own commits a step keeps its plan. The step's commit makes the loaded tables follow the head.
- **Lake tables are found by name.** DuckLake gives a table its id at commit, after the statements that made it, so the
  registry records the names it made the table under; a table gone from the lake (dropped or renamed by another writer)
  is refused.
- **A lake table is evolved, not remade** (PR 2c, `backup_apply_evolve`): its columns, matched by column id, are brought
  to Q's by ALTERs in the step's transaction, before its rows; what the change set cannot give (a column added or of
  another type, in a row the source did not touch) is read from Q after it. Where no change set holds -- a reload,
  another key, a break, a lost P -- the rows are compared with Q's, by the key both sides were matched by or by pairs of
  equal rows, and only those that differ are written: a row the source did not change keeps its DuckLake `rowid`. Only a
  table moved to another schema is made again.
- **A lake table's layout is proposed when it is made** (D12): the clustered key's sort, and the partitions of the
  source's partition function where their files would be large enough. Later versions change it only when the column it
  names goes.
- **From then on the layout is the lake's** (PR 4, `backup_apply_layout`): each plan reads a table's sort, partitions and
  options from the lake's metadata, not from the registry, so what an administrator set is kept, and reset only when its
  column goes. That read runs in a transaction of its own: one left open in the step would lock a SQLite metadata file
  against DuckLake's commit, made on another connection.
- **An `empty` table has no version** (`schema_only`): it is in the registry and the lake, holds no row, and the next step
  loads it as one the lake lacks, after bringing its columns to Q's. It has neither P nor changes to read.
- **An archive table's live rows are the source's** (PR 2d, `accumulate` / `retain`): a delete it keeps marks the row in
  `_mssql_deleted_at`, and every match and comparison of the applier is over the rows where that is NULL. Its columns
  only grow, so a source column and the lake column that holds it can have two names: `SourceColumn::duckdb_name` names
  the source's side and the change set's, `lake_name` (`AssignLakeNames`, `columns.lake_name`) the lake's. `mirror` keeps
  neither rows nor columns, and there the two are one. A step's row work runs while a column of another type still has its
  old lake column beside it, so an archived row keeps the value it had. The modes are declarative: `config` holds one a
  table name or pattern of names (PR 6, `RuleFor`: a name before a pattern), a call's over it, and a table keeps less than its registry row says only by a mode newly given for the
  name it already has. A lake name an archive table holds for good makes another's `<name>__v2` (`tables.lake_table`).
- **A history is the step's changes, logged before they are made** (PR 2d, `keep_history`, `backup_apply_history`): the
  removed rows' values are read from the lake table's own live rows, the added ones' from the change set or Q, both in the
  step's transaction. So the live rows and `<table>__history` always add up to every version since `history_since`. Its
  columns only grow and are never rewritten; the current ones bear the lake table's names, an older one of a name is
  `<name>__v1`. It outlives its table, and a table made again under the name goes on in it.
- **A table read as it is** (PR 2d, `unrecoverable := 'as_read'`) is a `SourceTable` whose rows come from the backup's
  copies (`SourceRowsAt`) and whose registry row says `as_read`. No change set holds against such rows, at P or at Q, so
  it is compared with Q at every step, and the first version that recovers it puts it right. `ReadingOf` says which
  statuses read how. The registry row's mark goes then; the version's `imports` row keeps `tables_as_read` and
  `tables_healed` for good, and a history logs such comparisons as `as_read` and `as_read_healed`. A log version has no copies of its own: the table lags there.
- **A repair compares at the version held** (`repair := [...]`, `PlanRepair`): the same comparison as D7's, but the lake's
  live rows are supposed to be that version's already, so whatever differs is another writer's: a row the source lacks is
  deleted, never archived, and nothing goes to the history. It has no `imports` row; it moves the head row's
  `checked_through`, which is one snapshot for the whole lake, so it must account for every table's foreign writes.
  `mssql_backup_compare` counts the same differences (`PairRowsSql` pairs the rows for both, `ReadHeld` finds the version)
  in a transaction it rolls back, so it moves no `checked_through` and works over a lake attached read-only.
- **The tables that lag and move by the feed go last, by their own P**: a P's recovered state is held only while its tables run.

```mermaid
flowchart LR
  call["CALL mssql_backup_apply(src, lake)"] --> side["ApplySession<br/>(side Connection)"]
  side -->|"per commit: BEGIN"| head["read the registry<br/>(head and its count, checked_through)"]
  head -->|"count moved: plan again"| plan["PlanSteps, then PlanStepWork<br/>(changed_tables per P, the tables at Q)"]
  plan --> loads["a table the lake lacks:<br/>CREATE + INSERT … AT (VERSION),<br/>registry rows, head count +1"]
  loads -->|"COMMIT a table"| lake[("DuckLake")]
  plan --> fw["foreign writes?<br/>(snapshot log, DESCRIBE)"]
  fw --> stmts["per table: table_changes into a temp table,<br/>DELETE + MERGE by key or rid;<br/>imports rows, head UPDATE, commit message"]
  stmts -->|"COMMIT: one snapshot"| lake
  stmts -.->|"conflict: retry"| head
```

---

## Per-spec map

| Spec | What it added at the data-model level |
|---|---|
| 042 | `AuthenticationStrategy` / `IAuthenticator` (Kerberos/SSPI) in layer 1 |
| 045 | Family-dispatch codec layer 5 |
| 047 | Per-catalog `unique_ptr<ConnectionPool>` (was process-wide); per-catalog `active_streams_`; `TokenCache` keyed by `(DatabaseInstance*, key)` (removed by spec 096) |
| 051 | `src/include/mssql_compat.hpp` — DuckDB API shims (retired by spec 069: main is 2.0-only, 1.5.x lives on branch `duckdb-v1.5.5`) |
| 052 | `shared_ptr` ownership for schema/table entries + `enable_shared_from_this`; `MSSQLBindAnchors` per-ClientContext anchor holder; `MSSQLTableSet` singleflight loader; `MSSQLTableEntry::pk_load_mutex_` double-checked PK load |
| #178 | Single cache-wide mutex in `MSSQLMetadataCache` (was split across two, Refresh raced readers → UAF); atomic TTL/timeout config fields; `known_table_names_` consistently under `names_mutex_` (Scan was mutating it under `entry_mutex_`); thread-safe magic-static debug-level init everywhere |
| 060 | `codec/target_string_type` — a string column's stated SQL Server type on the `LogicalType` (layer 5), read by both DDL translators and the BCP metadata builders. **Layer 3 now reports it**: `MSSQLTableEntry` hands DuckDB `MSSQLColumnInfo::NativeDuckDBType()` rather than a bare VARCHAR, gated by `mssql_catalog_native_types` — which is why the filter encoder had to learn to see through the no-op cast DuckDB inserts. `MSSQLCatalog` gains the collation rules (`ResolveVarcharCollation`, `WireVarcharCollation`) and the endpoint guarantees (`RequiresSingleByteText`, `ValidateStringTargets`, `ValidateTableOptions`) so CREATE TABLE, CTAS and COPY cannot drift apart on them |
| 079 | The remote-pushdown path (above): `pushdown/` — the thread-local table resolution, the T-SQL writer (the one list of what pushes), `mssql::OrderTerm` / `OrderKeyFragment` shared with `MSSQLOptimizer`; `mssql_scan` / `mssql_scan_params` gain `column_types` and an EXPLAIN rendering |
| 085 | The backup reader above (`src/backup/`, no TDS, no catalog): `ByteSource` over DuckDB's file system, the MTF walk, the MSSQLBAK container with XPRESS / ZSTD, the backup set's headers, `OpenedHeaders`, `PageIndex` / `PassSearch` / `AllocationMap`; `mssql_backup_info` |
| 089 | The change feed's functions over the backup reader (PR 1a-1d), and the applier above (PR 2): a side connection a step, the registry in the lake (`__mssql_backup`), read in the step's transaction, its head row updated by every commit; the tables in `mirror` (PR 2b), each moving from its own version, loaded a commit each |
| 090 | Restore mode above (PR 1): `backup_recovery` -- `RecoveredPage` (D8's page model), `RecoverTail` (redo, then undo of the transactions open at LastLSN), `PlanRecovery` (units, guards, the catalog rows a DDL changes) -- and the `RecoveredPages` overlay a second `PageStore` reads first; `OpenedBackup::Recovered`, a cached stage beside the fuzzy summary |
| 057 | The write path above. `codec::ResolveWriteColumnOps` resolves a `ScatterArm` per column so the encode loop carries no type test, and one `RowFallback` takes the whole chunk row-major. Both sinks become `ParallelSink`, with writers claimed per thread against a `parallel_writer_limit` (spec 070 W2 makes that claim a per-chunk retry behind a columnstore warm-up gate). CTAS stops using the transaction's pinned connection entirely — its DDL and its rows both go to pool connections, so `ROLLBACK` undoes neither and the compensation is `mssql_ctas_drop_on_failure`'s DROP, wired to `~CTASExecutionState` as well as to the sink's catch blocks. `LogicalTypeId::UTINYINT` becomes the resolved type of a SQL Server `tinyint` column (one unsigned byte), leaving `TINYINT` to mean a signed source that travels as a smallint |
| 096 | `CatalogToken` (layer 2): each catalog's own Azure AD token and its binding to a step and a principal, shared-owned by the catalog, its pool factory and any acquisition in flight; `TokenSource` / `MakeTokenSources` / `RunTokenSources`, the ways to get one, a chain in the order written; `ChooseManagedIdentityEndpoint` (which platform's endpoint the environment names) and the VM's metadata service, App Service's endpoint, Azure Arc's agent (`ReadArcKey`: its challenge), an Azure ML compute's endpoint, Cloud Shell's and Service Fabric's (`HttpPinnedGet`: HTTPS to the certificate of a SHA-1 thumbprint) as a source, the others over `HttpGet` / `HttpPlainPost` (plain HTTP, to loopback, 169.254.169.254 or the hosts of `mssql_azure_identity_hosts` alone); `BuildFederatedTokenRequest`, a pod's workload identity, exchanged over `HttpPost` |

## Where to read the code

- Catalog ownership: `src/include/catalog/mssql_catalog.hpp`, `src/catalog/mssql_catalog.cpp`
- Singleflight: `src/include/catalog/mssql_table_set.hpp`, `src/catalog/mssql_table_set.cpp`
- Bind anchors: `src/include/catalog/mssql_bind_anchors.hpp`, `src/catalog/mssql_bind_anchors.cpp`
- Pool: `src/include/tds/tds_connection_pool.hpp`, `src/tds/tds_connection_pool.cpp`
- TDS connection: `src/include/tds/tds_connection.hpp`, `src/tds/tds_connection.cpp`
- Codec dispatch: `src/codec/type_family.cpp`, `src/codec/literal_format.cpp`
- Target string types: `src/include/codec/target_string_type.hpp`, `src/codec/target_string_type.cpp`
- BCP column metadata (both builders): `src/copy/target_resolver.cpp`
- Write-path column resolution (the `ScatterArm` table): `src/codec/write_column_ops.cpp` — and [`docs/columnar-encode-core.md`](docs/columnar-encode-core.md), a reader's guide to the six files that make up the encode core, with the invariants that have actually broken
- Row-major encoder (the fallback both paths must agree with): `src/tds/encoding/bcp_row_encoder.cpp`
- BCP framing and the streaming drain: `src/copy/bcp_writer.cpp`
- CTAS sink and its parallel writers: `src/dml/ctas/mssql_physical_ctas.cpp`, `src/dml/ctas/mssql_ctas_executor.cpp`
- COPY sink and its parallel writers: `src/copy/copy_function.cpp`
