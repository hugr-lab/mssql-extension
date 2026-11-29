# Spec 096: Azure AD tokens from a managed identity and from a workload identity

Status: **draft**, 2026-11-29, fifth revision. Nothing here is decided by the owner yet; § Questions for
the owner lists what the first PRs wait on. Tracked in #515 (§ Azure AD authentication, next release); the
report behind it is #656. Line references were taken at main `adee0c29` (the files cited are unchanged at
`b8694d7f`). The second revision added § D0 (token sources) and answered the design review of the first
(roborev job 2723); the third answered the owner's review of the first on #678 and the design review of
the second (job 2724); the fourth the design review of the third (job 2737). This one answers the design
review of the fourth (job 2741); § Revisions lists what moved.

Markers: **[doc]** Microsoft Learn product documentation, linked under § Sources; **[measure]** to be
measured on a real Azure resource or against duckdb-azure before the PR that depends on it (§ Measurements);
**[code]** read in this repository; **(derived)** a rule this spec derives, open to review.

## Problem

The extension acquires Azure AD tokens itself and takes only the parameters of the azure extension's
secret. Today, by secret:

| Azure secret | Today |
|---|---|
| `PROVIDER service_principal` | client credentials, works |
| `PROVIDER access_token` | the given token, works |
| `PROVIDER credential_chain`, `CHAIN 'env'` | `AZURE_TENANT_ID` / `AZURE_CLIENT_ID` / `AZURE_CLIENT_SECRET`, a client secret only |
| `PROVIDER credential_chain`, `CHAIN 'cli'` | `az account get-access-token`, works |
| `PROVIDER credential_chain`, `CHAIN 'interactive'` | device code, works |
| `PROVIDER credential_chain`, no `CHAIN` | env only: the default list holds `env`, which is tried first and ends the acquisition |
| `PROVIDER managed_identity` | fails: "Managed identity not yet implemented" (`azure_token.cpp:492`) |
| `managed_identity` inside a `CHAIN` | never reached: the dispatch has no arm for it |
| a federated token (AKS workload identity) | read by nothing |

These facts in the code make this more than one missing branch [code]:

- **The HTTP client is TLS only.** `azure_http.cpp` has two `HttpPost` functions, both over
  `httplib::SSLClient`, and no GET. The VM metadata endpoint is plain HTTP on a link-local address, and the
  App Service and Arc endpoints are plain HTTP on the machine itself.
- **The secret reader takes five keys:** `tenant_id`, `client_id`, `client_secret`, `chain`,
  `access_token` (`azure_secret_reader.cpp:62-86`). An identity named by object id or resource id is not
  read.
- **`credential_chain` is not a chain.** `AcquireToken` picks one step by a fixed priority -- env, then
  cli, then interactive -- whatever order the user wrote, and a failed step ends the acquisition
  (`azure_token.cpp:470-490`). There is no fall-through. Items it does not know are ignored when a known
  one is present.
- **An empty `CHAIN` is `cli;env;managed_identity`** to `ParseChain` (`azure_token.cpp:168-176`), of
  which the dispatch runs `env` alone.
- **An acquisition has no deadline and no interrupt.** `AcquireToken` takes neither; the `ClientContext`
  overload keeps only `*context.db` (`azure_token.cpp:415`); `HttpPost` waits a fixed 30 s per phase
  (`azure_http.hpp:30-35`); the `cli` step reads `az` through `popen` with no timeout
  (`azure_token.cpp:358`); and a pool refill hands its `connect_timeout` to `Connect` only after the token
  call returns (`mssql_catalog.cpp:211-222`).
- **Nothing stops concurrent acquisitions.** Every pool refill past the refresh margin -- up to eight bulk
  writers, the prewarm threads -- calls `AcquireToken` on its own.
- **A cache entry does not outlive its token.** `TokenCache::GetToken` erases an entry on the first read
  past the refresh margin (`azure_token.cpp:55-62`), and a catalog's DETACH drops every entry of its
  secret's name (`mssql_catalog.cpp:992`), whichever catalog put it there.
- **`AZURE.md` already says a chain's steps are "tried in order"** (`AZURE.md:499-507`), which the code
  does not do.
- **One ATTACH acquires more than once.** `BuildFedAuthToken` calls `AcquireToken` (unless
  `lazy_validation`) and then `BuildFedAuthExtension`, which calls it again (`mssql_storage.cpp:488-498`,
  under `lazy_validation` too); the pool factory asks a third time at its first login
  (`mssql_catalog.cpp:211`). Only the cache makes these one acquisition.
- **The cache key is built by hand in four places:** `AcquireToken` (`azure_token.cpp:422-426`), and
  under `src/tds/auth` `BuildTokenAcquirer` (`auth_strategy_factory.cpp:361-385`, which reads the cache
  itself before it calls `AcquireToken`) and `FedAuthStrategy::InvalidateToken` / `IsTokenExpired`
  (`fedauth_strategy.cpp:65-83`). The last three hang off `AuthStrategyFactory::CreateFedAuth`, which is
  reached only when `Create` is given a `ClientContext`; its one caller (`mssql_catalog.cpp:326`) gives
  none, so that path looks unreachable in production.
- **A timeout of 0 means 30 s only inside `Connect`** (`tds_connection.cpp:190-191`). The pool factory
  and `ValidateThroughPool` hold the raw setting (`mssql_catalog.cpp:87, 459-463`).

The consequence for a user: a VM, a Container App or an AKS pod that has an identity and no secret cannot
ATTACH without a detour (`az login --identity` and `CHAIN 'cli'`, or a token fetched by hand and passed as
`ACCESS_TOKEN`, which cannot be refreshed).

## Scope

In scope:
- **R0:** the token sources behind one interface (§ D0), with no change of behaviour.
- **R1:** an HTTP GET with request headers, over plain HTTP and HTTPS, and a deadline and an interrupt
  that reach every step of an acquisition.
- **R2:** managed identity on a VM / VMSS (the instance metadata service), system- and user-assigned.
- **R3:** managed identity on App Service, Functions and Container Apps.
- **R4:** AKS workload identity: a federated token exchanged as a client assertion.
- **R5:** `credential_chain` as a chain: the steps in order, with fall-through, `managed_identity` and
  `workload_identity` among them.
- **R6:** managed identity on an Azure Arc-enabled server (the challenge flow).
- **R7:** tests against a local mock of every endpoint on every PR, and a live lane on Azure resources.

Out of scope:
- Service Fabric, Cloud Shell and Azure ML managed identity endpoints, and the legacy `MSI_ENDPOINT` /
  `MSI_SECRET` form of App Service on its own. Each is a named refusal that says what is supported.
- A certificate credential for a service principal.
- Sovereign clouds beyond honouring `AZURE_AUTHORITY_HOST` in R4 (§ D5). The scope stays
  `https://database.windows.net//.default` (`azure_token.hpp:39`).
- Using the azure extension's own token acquisition. duckdb-azure answered on #656 that the handling is not
  shared; this spec keeps the extension's own.
- A timeout that kills a running `az` (§ D1 says what the `cli` step gets).
- The TDS protocol code: every source here ends as the same FEDAUTH token, and `AuthStrategyFactory`
  already chooses between SQL auth, FEDAUTH, Kerberos and SSPI. What changes under `src/tds` is in
  `src/tds/auth` alone: the hand-built cache keys and the direct cache read of § Problem (§ D7 says what
  becomes of them).
- One deadline for the token and the login together: `TdsConnection::Connect` takes whole seconds, reads
  0 as its 30 s default (`tds_connection.cpp:190-191`) and applies the value to the dial and to each login
  read in turn. Making that a deadline is a change to the login path with its own tests (question Q6).

## Measurements

To make before the PR that depends on each. A result goes in `measured/<id>.md`.

| Id | Question | Needed by |
|---|---|---|
| M1 | The azure extension's secret: the keys it accepts and stores for `PROVIDER managed_identity` (`client_id` is taken: #656's secret was created with it; `object_id`, `resource_id`?) and for `PROVIDER credential_chain` (does it refuse them there, as it refuses `TENANT_ID`: `AZURE.md:152-156`?); what it stores for an omitted `CHAIN`; which chain values it accepts (`default` and `workload_identity` are believed to be among them); whether it has a provider for workload identity, and its name. | PR 2, PR 4, PR 5 |
| M2 | The VM endpoint's answers, status and body, on: a VM with one system-assigned and two user-assigned identities (no id, each of the three ids, an id not assigned); a VM with no identity; a VM with user-assigned identities only and no id asked; a host with `AZURE_CLIENT_ID` set alone in its environment. | PR 2 |
| M3 | The metadata service's answer under load and at boot: which statuses ask for a retry (404, 410, 429, 5xx are the candidates), and whether a `Retry-After` header comes with them. And what `169.254.169.254` answers the same request on another cloud (AWS, GCP, OpenStack): status and body, so the probe of § D6 can tell it is not Azure's. | PR 2, PR 5 |
| M4 | The response's fields on each endpoint: `expires_on` as a string or a number, and whether the token is a JWT whose `exp` equals it. And the endpoint's own cache: asked again inside the last five minutes of a token's life, does it return the same token or a new one? | PR 2, PR 3 |
| M5 | On App Service (Windows and Linux) and on a Container App: every identity variable in the environment (`IDENTITY_ENDPOINT`, `IDENTITY_HEADER`, `MSI_ENDPOINT`, `MSI_SECRET`), the **host form** of `IDENTITY_ENDPOINT` (a name, a loopback literal, a private address), the request with each id parameter, the status for an identity not assigned. | PR 3 |
| M6 | In an AKS pod with workload identity: the environment, the token file's audience and lifetime, the exchange's request and answer, and the failure for a missing federated credential. | PR 4 |
| M7 | How long a connect to `169.254.169.254` takes to fail off Azure (a laptop, a GitHub runner, a container with no route). It bounds the probe timeout of § D6. | PR 5 |
| M8 | On an Arc-enabled server: every identity variable in the environment and the host form of `IDENTITY_ENDPOINT`, the API version the agent takes, the 401's `WWW-Authenticate` value, the key file's directory, size and permissions. | PR 6 |
| M9 | `az account get-access-token`: exit code and text when `az` is not installed, installed and not logged in, logged in with an expired refresh token, and refused for the resource; and how long `az` takes to answer, cold and warm (for `AZURE.md`; it decides nothing). | PR 5 |
| M10 | The identity variables a Service Fabric application sees, from the Azure SDK's source if no cluster is at hand. It fixes the first row of § D2. | PR 2 |

## Design

### D0: token sources (R0)

Today the sources are branches of one function. Six more would roughly double it, the chain of § D6 needs
an outcome the current `TokenResult` cannot express (`success` or not, `azure_token.hpp:63-76`), and the
deadline of § D1 and the tests of § Tests each need something handed to every source. So the sources go
behind one interface first.

- **The interface,** in `duckdb::mssql::azure` (`src/azure/azure_token_source.{hpp,cpp}`):

  ```cpp
  enum class TokenOutcomeKind { Token, Unavailable, Failed };
  struct TokenOutcome {
      TokenOutcomeKind kind;
      std::string access_token;                        // Token
      std::chrono::system_clock::time_point expires_at; // Token
      std::string reason;                              // Unavailable, Failed
  };
  struct AcquireRequest {
      std::chrono::milliseconds budget;  // normalised (§ D1); a duration, not a point in time
      std::function<bool()> interrupted; // may be empty
      bool allow_interactive;
  };
  class TokenSource {
  public:
      virtual ~TokenSource() = default;
      virtual const char *Name() const = 0;            // "env", "managed_identity (VM)", ...
      virtual TokenOutcome Acquire(const AcquireRequest &request) = 0;
  };
  ```

- **`Unavailable` and `Failed`** are the two refusals § D6 tells apart: the source had nothing to try, or
  its identity provider refused it. A source asked for outright (`PROVIDER service_principal`) reports
  both as an error; only a chain reads the difference.
- **One implementation per source:** service principal, access token, env, CLI, interactive, and, as the
  later PRs add them, workload identity and one per managed-identity endpoint (VM, App Service, Arc).
- **What a source is given at construction:** the secret's values it needs, and an `Environment`: a lookup
  from a variable's name to its value or nothing, plus the platform paths a source reads (Arc's key
  directory). The production factory passes `getenv` and the fixed paths. A source never calls `getenv`
  itself. This is the tests' seam (§ Tests), and it is not an override a user can set.
- **One factory,** `MakeTokenSources(secret, environment)`, returns the ordered list for a secret: one
  entry for a plain provider, the chain's steps for `credential_chain`. Each entry is the source with
  what is known of it before it is called: its step name and the identity it will ask for (§ D6). It is
  one switch in one function. No registry, no plugin mechanism, no per-source configuration classes.
- **`AcquireToken` keeps what is common:** the cache lookup, the list's loop, the token's own `exp` as the
  cache's expiry (`azure_token.cpp:500-513`), and the cache write. Its signature gains the
  `AcquireRequest` in PR 1a (§ D1). The binding of § D6 is a later addition, to the request and to the
  result (`AcquireToken` returns the binding of the entry that gave the token, which is how ATTACH learns
  it), by the PRs that honour it: PR 0 ships no field that nothing reads.
- **One function builds the cache key,** in `src/azure`, for every caller (§ D7).
- **One acquisition per cache key at a time** (PR 1b), per `DatabaseInstance`, in `TokenCache`. A caller
  that finds no valid token under its key and an acquisition already running on that key waits for it;
  this holds for a bound request and for each step of an unbound chain alike (§ D6). Without it every pool
  refill past the refresh margin asks the metadata endpoint at once, which is a way to earn the 429 that
  § D1 then retries.
  - **What a waiter takes:** a token, or a refusal that came from the identity provider, which is the same
    for everyone on that key. It does not take the leader's interrupt or the leader's timeout: then one
    waiter becomes the next to acquire and the rest wait on it, so they never all go at once and one
    ATTACH's Ctrl-C never fails another catalog's refill.
  - **How long a waiter waits:** by § D1's rule for its own budget. While the leader is inside a source
    that is outside the budget (`cli`, `interactive`) the waiter's time is not charged either, and its
    budget starts when that source returns. So eight refills behind one slow `az` all get its token,
    where a waiter held to its own deadline would fail at 3 s under `mssql_connection_timeout = 3` beside
    a leader that succeeds at 4 s. Where a context exists the interrupt is asked throughout.
- **C++11-compatible,** as the rest of the extension must be for the Linux ODR rule: no `std::optional`,
  no structured bindings.

PR 0 moves the five existing sources behind the interface with today's behaviour kept exactly, the fixed
priority of the chain included: its factory returns the one source today's dispatch would pick. Every
existing Azure test passes unchanged.

### D1: the HTTP client, the deadline and the interrupt (R1)

- **One more function.** `HttpGet(url, headers, deadline)` beside the two `HttpPost`s, returning the same
  `HttpResponse`, plus the response headers the Arc flow needs (`WWW-Authenticate`) and a retry reads
  (`Retry-After`). `azure_http.cpp` stays the single httplib compilation unit. `HttpPost` takes the
  deadline too.
- **The caller gives a budget; `AcquireToken` keeps the clock.** `AcquireRequest::budget` is a duration.
  `AcquireToken` sets a deadline of now plus the budget when it starts, hands each source that deadline,
  and each source gives every HTTP call what is left of it. A source that finds none left answers
  `Failed`, naming itself and the timeout. A point in time set by the caller could not be restarted for
  the rule below, nor for a caller that first waited on another's acquisition.
- **The token has a budget of its own (derived; question Q6).** The budget is
  `mssql_connection_timeout` at a pool refill and in `mssql_azure_auth_test`; at ATTACH it is
  `mssql_attach_validation_timeout` when that is above 0, else the connection timeout, the rule
  `ValidateThroughPool` already uses. The setting is normalised as the login normalises it: 0 or less is
  the 30 s default, never a deadline that has already passed. The login that follows keeps today's timeout,
  whole and per phase: nothing is subtracted from it, so `Connect` is never handed a remainder, and never
  a 0 it would read as 30 s. A refill is therefore bounded by the token's budget plus the login's, where
  today the token's part has no bound of this setting at all. A true shared deadline is Q6.
- **The interrupt.** `AcquireRequest::interrupted` is `ClientContext::IsInterrupted` where a context
  exists (ATTACH, `mssql_azure_auth_test`), asked between retries, between a chain's steps and between
  the device code's polls. A pool refill has none and is bounded by the budget alone.
- **Two sources are outside the budget,** by one rule, stated here once: such a source runs with no
  deadline, whatever it returns is taken, and when it returns `AcquireToken` sets the deadline anew, to
  that moment plus the whole budget, for whatever follows -- a chain's later steps, and the waiters of
  § D0. It is a fresh budget, not the remainder of the old one. The rule is in the loop from PR 1a; it
  first has something to follow it in PR 1b (waiters) and PR 5 (later steps).
  - **`interactive`** waits for a person. Its bound stays the device code's own `expires_in` (900 s by
    default, `azure_device_code.cpp:114-123`); `AZURE.md`'s example sign-in takes 20 s, and a user who set
    `mssql_connection_timeout = 3` for a slow dial must still be able to sign in. What it gains is the
    interrupt, which today's poll loop does not ask. Each of its own HTTP calls -- the first, which asks
    for the code before any `expires_in` is known, and every poll -- gets the budget as its timeout, where
    each has a fixed 30 s today.
  - **`cli`.** `az` is a child process read through `popen`, which cannot be cut off portably, and it can
    take seconds (M9). A token it returns late is a good token: discarding it would fail a `CHAIN 'cli'`
    ATTACH that works today under a lowered timeout, and would end `CHAIN 'cli;interactive'` before the
    sign-in. So `cli` behaves as it does today. Killing a running `az` is out of scope.
- **Plain HTTP goes to one fixed place per endpoint (derived).** Not to any loopback or link-local host:
  off Azure a link-local address can be a neighbour on the same segment, and the request carries
  `X-IDENTITY-HEADER` or the Arc key.
  - **The VM endpoint:** exactly `169.254.169.254`, or the override of § D2.
  - **App Service and Arc:** loopback only. The host of `IDENTITY_ENDPOINT` is a loopback IP literal, or
    the name `localhost`, which is dialled as `127.0.0.1` / `::1`: the address that was checked is the
    address connected to, and no DNS answer decides trust.
  - **Arc's second request** goes to the origin that sent the 401, and nowhere else.
  - **A redirect is never followed** (httplib's `follow_location` off, stated in the code and tested with
    a mock 302).
  - Any other host over plain HTTP is refused by name before a socket opens. If M5 or M8 finds a platform
    whose `IDENTITY_ENDPOINT` is not loopback, that platform's PR brings the measurement and the owner
    decides what is admitted; PR 2 does not guess.
- **No proxy.** A request to a metadata endpoint never goes through a proxy; Microsoft's troubleshooting
  guidance names proxies as the cause of 502 / 504 from the metadata address [doc]. httplib uses none
  unless told to, and this spec tells it nothing.
- **Retries.** Bounded exponential backoff on the statuses M3 confirms, a `Retry-After` honoured when it
  is shorter than what is left of the deadline.

### D2: which managed identity endpoint (R2, R3, R6)

One function decides from the `Environment`, by the first rule that matches. The variable sets are from
recollection of the Azure SDKs and are confirmed by M5, M8 and M10 before the PR that relies on each.

| # | Environment | Endpoint | Request |
|---|---|---|---|
| 1 | `IDENTITY_SERVER_THUMBPRINT` set | Service Fabric | refused by name (out of scope) |
| 2 | `IDENTITY_ENDPOINT` and `IDENTITY_HEADER` | App Service, Functions, Container Apps | GET `$IDENTITY_ENDPOINT?resource=…&api-version=2019-08-01`, header `X-IDENTITY-HEADER` [doc] |
| 3 | `IDENTITY_ENDPOINT` and `IMDS_ENDPOINT` | Azure Arc | GET with header `Metadata: true`, then the challenge (§ D4), the header on both requests; the API version is M8's (Microsoft's samples say `2020-06-01` and `2019-11-01`) |
| 4 | `IDENTITY_ENDPOINT` alone | unknown | refused by name, listing the variables found |
| 5 | `MSI_ENDPOINT`, without rule 2's pair | the legacy App Service form, Cloud Shell, Azure ML | refused by name (out of scope) |
| 6 | none of these variables | VM / VMSS | GET `http://169.254.169.254/metadata/identity/oauth2/token?api-version=2018-02-01&resource=…`, header `Metadata: true` [doc] |

- **Rule 1 is first** because a Service Fabric application is believed to see rule 2's pair as well; and
  rule 5 is after rule 2 because App Service is believed to set `MSI_ENDPOINT` beside the new pair.
- **The whole function ships in PR 2,** with rules 2 and 3 as named refusals ("managed identity on App
  Service is not supported yet") that PR 3 and PR 6 replace. Until then `PROVIDER managed_identity` on
  those platforms fails at once by name, where a VM-only function would dial the link-local address and
  time out. If Q5 defers Arc, rule 3 stays that refusal.
- **The resource** is `https://database.windows.net/`: the endpoints take a resource, not a `/.default`
  scope.
- **The decision is logged** at `INFO` with the rule's endpoint, never a header's value.
- **The VM endpoint's origin** is taken from `AZURE_POD_IDENTITY_AUTHORITY_HOST` when set, as the Azure
  SDKs are believed to take it. Its form, to confirm against the SDK source before PR 2: a URL
  (`http://169.254.169.254`). It is parsed like § D5's authority: the scheme must be `http`; the host must
  be a loopback IP literal or `169.254.169.254` itself; a port is allowed; a trailing slash is dropped;
  anything else is refused by name. This is also how the tests reach the mock (§ Tests).

### D3: which identity (R2, R3)

- **Three ways to name a user-assigned identity,** read from the azure secret under the keys M1 finds:
  client id, object id, resource id. At most one; two set is an error at ATTACH that names both.
- **None set:** the system-assigned identity.
- **The parameter's name differs by endpoint** [doc]:

  | | client id | object id | resource id |
  |---|---|---|---|
  | VM / VMSS | `client_id` | `object_id` | `msi_res_id` |
  | App Service, Functions, Container Apps | `client_id` | `principal_id` | `mi_res_id` |
  | Azure Arc | refused | refused | refused |

- **Arc has a system-assigned identity only.** An id in the secret there is refused by name, not dropped:
  a dropped id would authenticate as another identity than the one asked for.
- **`AZURE_CLIENT_ID` is not read for a managed identity** (derived). The secret says which identity; an
  environment variable changing it silently is the kind of surprise #656's reporter could not debug. § D5
  reads it, where it is the platform's own contract.
- **Inside a chain** (question Q7). If M1 finds that a `credential_chain` secret cannot carry the id keys,
  as it cannot carry `TENANT_ID`, the chain's `managed_identity` step asks for the system-assigned
  identity only, says so in `AZURE.md`, and a user-assigned identity is asked for with `PROVIDER
  managed_identity` (proposed). The alternative is an MSSQL-side parameter beside `azure_tenant_id`.

### D4: the answers

- **Success.** `access_token` is taken. The cache's expiry is the token's own `exp`, as for every other
  path since spec 073; `expires_on` is used only for a token that does not parse as a JWT (M4).
- **A token that arrives already inside the refresh margin.** If M4 finds that an endpoint hands back the
  token it has cached until shortly before its expiry, every acquisition in those minutes would fetch
  again and get the same one. Such a token is then handed out until one minute before its expiry, and the
  endpoint is asked again no more often than once in 30 s. One minute is shorter than the usual five but
  still keeps a login clear of an expired token, which Azure SQL answers by dropping the connection (spec
  073 F7). The five-minute margin of § D7 stays for every token that arrives outside it.
- **Failure.** The error names the source, the HTTP status and the identity asked for by the form it was
  given in, and the endpoint's own `error_description` when the body carries one. A 400 from the VM
  endpoint for a named identity adds that it is probably not assigned to this machine [doc].
- **Never in a message or a log:** a token, `IDENTITY_HEADER`'s value, the Arc key, a federated token. The
  credential-in-log gate gets a case for each.
- **The Arc challenge** [doc]: the first GET answers 401 with `WWW-Authenticate: Basic realm=<path>`. The
  file at that path is read and the request sent again with `Authorization: Basic <contents>`. The path is
  checked before it is opened (derived, the SDKs' rule to confirm in M8), and checked on the path the
  system resolves it to (`realpath`; `GetFinalPathNameByHandle` on Windows, MSVC and MinGW alike), not on
  the text of the realm: a regular file, no symbolic link on
  the way, directly inside the key directory the source was constructed with
  (`/var/opt/azcmagent/tokens`, `%ProgramData%\AzureConnectedMachineAgent\Tokens`), a `.key` file, no
  larger than 4096 bytes. Reading it needs membership of the agent's local group (`himds` on Linux)
  [doc]; a permission failure says so.

### D5: workload identity (R4)

- **The platform's contract** [doc]: the webhook sets `AZURE_FEDERATED_TOKEN_FILE`, `AZURE_CLIENT_ID`,
  `AZURE_TENANT_ID` and `AZURE_AUTHORITY_HOST` in the pod.
- **The exchange.** A POST to `<authority>/<tenant>/oauth2/v2.0/token` with `grant_type=client_credentials`,
  `client_id`, `scope=https://database.windows.net//.default`,
  `client_assertion_type=urn:ietf:params:oauth:client-assertion-type:jwt-bearer` and
  `client_assertion=<the file's contents>` (the identity platform's client-credentials grant with an
  assertion; the exact form is M6's to record).
- **The file is read at every acquisition,** never kept: Kubernetes replaces the projected token in place
  before it expires [doc].
- **The authority** is `AZURE_AUTHORITY_HOST` when set, else `login.microsoftonline.com`
  (`azure_token.hpp:34`). The variable holds a URL (`https://login.microsoftonline.com/`), where
  `HttpPost` takes a bare host, so it is parsed: the scheme must be `https`; the host and an optional port
  are kept; a trailing slash is dropped; any other path, a query or user information is refused by name.
- **Where it is reached from:**
  - a chain step `workload_identity` (§ D6), the name duckdb-azure is believed to use (M1);
  - a provider of its own only if M1 finds one in the azure extension's secret;
  - **not `CHAIN 'env'`** (proposed; question Q8). The first two revisions folded the federated token into
    `env`, as #515's text has it. The Azure SDKs' environment credential takes no federated token, and
    duckdb-azure is believed to have the separate step, so a user moving a secret between the two
    extensions would find `env` meaning two things. `env` stays a client secret.
- **Tenant and client id:** the MSSQL-side `azure_tenant_id` wins for the tenant, as it does today. A
  value in the azure secret wins over the environment where M1 finds the secret can carry it; on a
  `credential_chain` secret that may be neither, and then the environment's are the only ones.

### D6: `credential_chain` as a chain (R5)

- **Steps:** `env`, `workload_identity`, `managed_identity`, `cli`, `interactive`.
- **Order: as written** (question Q1).
- **No `CHAIN`, or `CHAIN 'default'`** if M1 finds duckdb-azure accepts or stores that value:
  `env;workload_identity;managed_identity;cli` (proposed, the Azure SDKs' order for the steps this
  extension has; never `interactive`). `ParseChain`'s `cli;env;managed_identity` is not inherited: it was
  never run as a list.
- **Any other unknown step is an error at ATTACH** that lists the known ones. Today an unknown item beside
  a known one is ignored, so this refuses secrets that work now (question Q1).
- **Fall-through on `Unavailable` only** (derived; modelled on the Azure SDKs' chained credential, and
  differing from it where the table below says so). A `Failed` step ends the chain with its reason:
  falling through would authenticate as someone else than the configuration says.

  | Step | `Unavailable`: the next step runs | `Failed`: the chain ends |
  |---|---|---|
  | `env` | `AZURE_CLIENT_SECRET` is not set, whatever else is: a host with a user-assigned identity often has `AZURE_CLIENT_ID` alone, which the Azure SDKs read to choose that identity, and the chain must get past it to `managed_identity` | `AZURE_CLIENT_SECRET` is set and the tenant or the client id is missing (today's error, `azure_token.cpp:264-289`); a complete form refused |
  | `workload_identity` | `AZURE_FEDERATED_TOKEN_FILE` is not set | the file cannot be read; the tenant or the client id is missing; the exchange is refused |
  | `managed_identity` | no rule of § D2 but the VM's matches and its address does not answer the probe, or answers as something that is not Azure's metadata service (another cloud's: M3); the VM endpoint says this machine has no identity to give when none was named (M2 fixes how that answer is told from others) | a refusal of § D2; a named identity refused; any other answer after the retries |
  | `cli` | `az` is not installed; `az` is installed and not logged in (M9 fixes how that is recognised) | `az` is logged in and the token is refused |
  | `interactive` | never | reached from a pool refill: today's message (`azure_token.cpp:477-486`); the device code refused or expired; interrupted |

  `CHAIN 'env'` alone still reports its unavailable state as an error, with today's message naming the
  variables.
- **A catalog is bound to what its ATTACH found (derived; question Q9).** The binding is three things:
  - **the step** that gave the token, by its chain step name (`managed_identity`), not the source's
    `Name()`;
  - **the identity asked for** (§ D7): for a managed identity its form and value or "system-assigned";
    for a service principal or a workload identity the tenant and the client id; nothing for `cli` and
    `interactive`, which are asked for no identity;
  - **the principal that answered:** the `oid` and `tid` claims of ATTACH's token, which `JwtClaims`
    already parses. A bound acquisition whose new token carries another `oid` or `tid` fails by name and
    is not cached. This is what holds a `cli` catalog to its account: after `az login` as another user
    the step and the (empty) identity are unchanged, and only the token says who it is. A token that does
    not parse as a JWT skips the check.

  So every connection of a pool logs in as the principal ATTACH found, for the catalog's life. With
  `CHAIN 'cli;managed_identity'` and an `az` login that lapses, new pool connections fail by name; they do
  not become the managed identity beside older ones that are the CLI user.
  - **ATTACH acquires once.** `BuildFedAuthToken` makes the one acquisition, with a `ClientContext`,
    under `lazy_validation` as well (the token is needed for the pool either way, as today); its token is
    what `BuildFedAuthExtension` encodes, with no second call; and its binding is handed to the catalog at
    construction.
  - **An unbound request** -- ATTACH's one acquisition, `mssql_azure_auth_test` -- reads the secret
    first, builds the list (§ D0), and runs the chain; the cache serves the step the chain reaches: each
    entry, as its turn comes, takes a live token of (key, step, identity), or waits on an acquisition
    running on it, before it calls its source. So a second ATTACH on a secret follows its own chain, and
    where that reaches a step with a live token there is no second `az`, metadata request or device-code
    prompt. And an ATTACH after `CREATE OR REPLACE SECRET` asks for the secret's new identity: it is not
    served the old one's token, as it is today while that token lives.
  - **A bound request** -- every one the catalog makes after ATTACH -- reads, writes and waits on (key,
    step, identity) alone, and runs that step alone. `Unavailable` or `Failed` fails the acquisition
    naming the step; nothing falls through.
  - **A bound step runs as if asked for outright:** the whole budget and § D1's retries. The short,
    unretried probe below belongs to an unbound chain still choosing its step; a step that answered at
    ATTACH has shown its endpoint exists, and a refresh must survive one slow or throttled answer.
  - **Two catalogs on one secret** bound to two steps have two entries: neither is handed the other's
    token, by the cache or as a waiter, and neither overwrites the other's.
  - **A bound request reads the secret only when a source must be built,** not on a cache hit: its key
    comes from the binding, so a pooled login served from the cache reads no secret, as today. When the
    secret is read and no longer has the bound step, or names another identity for it than the binding's,
    the acquisition fails by name ("the secret changed: DETACH and ATTACH"). A replaced secret takes
    effect at the next ATTACH, which `AZURE.md` says.
  - **Why not in the cache entry alone:** an entry is erased when its token passes the refresh margin,
    which is exactly when the binding is needed, and DETACH of one catalog drops the entries of every
    catalog on that secret (§ Problem). DETACH ends that catalog's binding and nothing else's.
- **The error of a chain that found nothing** lists every step with its own reason, one line each.
- **An unbound chain's metadata probe is short, and is not retried.** Off Azure the link-local address answers nothing,
  and on another cloud it answers as that cloud's service, with statuses (404) that § D1 would retry. So
  inside a chain the VM endpoint's first request gets a timeout of its own (1 s proposed; M7) and no
  retry until the answer has shown itself to be Azure's (M3 fixes the test). `PROVIDER managed_identity`
  asked for outright uses the whole budget and § D1's retries: there the user said the endpoint exists.

### D7: what does and does not change

- **Refresh.** A pooled connection asks for a token at every login (`mssql_catalog.cpp:211`), and the
  cache hands one out until five minutes before its expiry. That stays. What changes is the call: it
  passes an `AcquireRequest` (§ D1's budget, no interrupt, `allow_interactive = false`) with the
  catalog's binding (§ D6), and waits for an acquisition already running on its key (§ D0).
- **The cache key** is built by one function in `src/azure` (PR 0, with today's shape: the secret's
  name, the tenant override appended, per `DatabaseInstance`). It gains the identity in PR 2 and the step
  in PR 5 (question Q9). Where the two come from differs by request:
  - **bound:** from the catalog's binding. No secret is read before the lookup, the order `AcquireToken`
    has today (`azure_token.cpp:429` then `:437`);
  - **unbound:** from the list's entries, so the secret is read before any lookup. PR 2 lists this among
    its changes: ATTACH and `mssql_azure_auth_test` read the secret first, where a live token skips the
    read today.

  Two user-assigned identities under one secret name then never share a token.
- **The hand-built keys under `src/tds/auth`** (§ Problem). PR 0 first settles whether
  `CreateFedAuth` / `BuildTokenAcquirer` / `FedAuthStrategy` can be reached in production. If not, they
  are removed there, with the tests that only exercise them. If they can, their direct cache read goes
  and every read is `AcquireToken`'s, keyed by the one function. Either way no caller is left that builds
  a key by hand or reads the cache past the binding.
- **`AZURE.md`'s "Chain Priority"** (`AZURE.md:499-507`) is rewritten by PR 5 to what the chain then
  does; until then it stays wrong in the way it is today.
- **`mssql_azure_auth_test`** goes through `AcquireToken` and so tests every new path as it is.
- **FEDAUTH.** The token reaches LOGIN7 as before; the TDS protocol code does not change (§ Scope names
  what under `src/tds/auth` does).

## Tests (R7)

- **No test changes the process environment.** Every source and § D2's function take their `Environment`
  (§ D0), so a test passes a map and the mock's port; `getenv` on a worker thread beside a `setenv` is the
  hazard the Kerberos work avoided with cred-store elements, and it is avoided here the same way.
- **A mock of each endpoint, on every PR.** A loopback HTTP server in the C++ tests, in the PR-gated job
  where spec 068's loopback TDS server already runs. The VM source reaches it through
  `AZURE_POD_IDENTITY_AUTHORITY_HOST` in the `Environment` it is given (`http://127.0.0.1:<port>`), the
  others through `IDENTITY_ENDPOINT`. It answers as each endpoint does: the VM endpoint
  (every id parameter, the answers M2 records, the retry statuses, then success), App Service (the header
  checked), Arc (401 with a realm under a temporary directory the source was constructed with, then the
  key checked).
- **§ D2's rules,** one case each, and the two that the order exists for: all three Service Fabric
  variables give its refusal; rule 2's pair with `MSI_ENDPOINT` gives App Service.
- **Workload identity.** The request is built by a function tested on its own (file read at each call,
  the form's fields); `AZURE_AUTHORITY_HOST` parsed (a trailing slash, a port, `http` refused, a path
  refused); the HTTPS exchange itself is the live lane's.
- **The chain,** with stub sources: order as written; fall-through on `Unavailable`; stop on `Failed`;
  every row of § D6's table, `AZURE_CLIENT_ID` set alone among them (the chain reaches
  `managed_identity`); the error listing every step.
- **The binding,** with stub sources and two catalogs on one secret:
  - step 1 gives a token, then turns `Unavailable`: the next acquisition fails naming step 1 and does not
    return step 2's token; the same after the token has passed the refresh margin and its cache entry is
    gone, and after the other catalog has detached;
  - the two bound to different steps: a waiter never receives the other step's token, and repeated
    acquisitions by both inside the tokens' lifetime reach each source once;
  - a second ATTACH beside a live entry of step 2, whose chain reaches step 1 first: it is bound to step 1;
    and one whose chain reaches step 2: it does not call step 2's source;
  - a live token for identity A, the secret replaced to name B, a new ATTACH: the source is asked for B
    and the catalog is bound to B;
  - a bound `cli` source whose second token carries another `oid`: the acquisition fails naming the
    change, and the token is not cached;
  - one ATTACH reaches its source once (not three times), under `lazy_validation` too;
  - the secret's identity replaced, or its bound step removed, under a bound catalog: a cache hit still
    serves the old token, and the next acquisition that must build a source fails naming the change;
  - a bound `managed_identity` whose mock answers after more than 1 s, or with a retryable status and then
    a token, succeeds; the same mock makes an unbound chain move on to its next step.
- **The deadline:** a source that sleeps past it fails by name; with `mssql_connection_timeout = 0` a
  source is run and succeeds; an `interactive` and a `cli` source that outlast the timeout still give
  their token, and the step after a slow `cli` gets the whole budget anew, not a remainder; the device
  code's HTTP calls time out by the budget; `interactive` stops when interrupted;
  `Connect` is given the setting's value after any acquisition, never a remainder.
- **One acquisition per key:** concurrent acquisitions reach the source once; when the leader is
  interrupted or times out one waiter acquires and the others take its token (the source is reached
  twice, not once per waiter); when the leader is refused by its identity provider every waiter reports
  that refusal, not a timeout; a waiter behind a source inside the budget does not outwait its own; a
  `cli` leader that outlasts the timeout with two waiters gives all three its token, the source reached
  once.
- **The probe:** a mock answering as another cloud's service (M3's bodies) makes `managed_identity`
  unavailable inside a chain after one request, with no retry.
- **The rules of § D1, § D2 and § D4:** plain HTTP refused to a routable host, to a link-local host other
  than the VM endpoint's, to a name other than `localhost`; the override taken with a port and with a
  trailing slash, and refused with `https`, a routable host or another link-local one; a mock 302 not followed; Arc's second request sent
  only to the origin of the 401; an Arc key path that is a symbolic link, leaves the directory through
  `..`, has another extension or is too large refused; no secret value in any message.
- **PR 0:** the existing Azure tests unchanged, plus one case per existing source through the interface.
- **SQL tests** in `test/sql/azure/`, skipped without their environment like the existing ones: one per
  endpoint, `mssql_azure_auth_test` and an ATTACH.
- **The live lane** (question Q3): a VM with a system-assigned and a user-assigned identity, a Container
  App, an AKS cluster with workload identity, each granted a login on one Azure SQL database. Manual
  dispatch, like today's Azure job.

## PRs

| PR | Contents | Closes |
|---|---|---|
| 0 | § D0: the five existing sources behind `TokenSource`; one cache-key function; the `src/tds/auth` path settled (§ D7). No change of behaviour | |
| 1a | § D1: the deadline and the interrupt through `AcquireToken`, every call site and the existing sources; ATTACH acquiring once | |
| 1b | § D0: one acquisition per key, with its concurrency tests | |
| 2 | § D1's `HttpGet`, the plain-HTTP rule, retries and the mock server, with their first caller: § D2 whole (App Service and Arc as "not yet" refusals), § D3 / D4 for the VM endpoint; the secret's id keys (M1); the binding's identity and the identity in the cache key; `PROVIDER managed_identity` | #656, if its reporter is on a VM |
| 3 | App Service, Functions, Container Apps | #656 otherwise |
| 4 | § D5: workload identity, **if M1 finds a provider for it** in the azure extension's secret: the source with that provider as its caller. If M1 finds none, there is no PR 4 and the source lands in PR 5 with its step, so its first PR has a caller and a run in the live lane | |
| 5 | § D6: the chain, the binding's step and principal and the step in the cache key, `managed_identity` and `workload_identity` as steps; `AZURE.md`'s "Chain Priority" | |
| 6 | Azure Arc | |

Each PR updates `AZURE.md` and the CHANGELOG for what it ships. PR 0 and PR 1b change nothing a user can
see: under PR 1b a caller that waits gets what it would have got acquiring on its own, later by no more
than the leader's time. PR 1a changes two things: a token request over HTTP (a service principal, the environment's) now
ends within `mssql_connection_timeout` where it had a fixed 30 s per HTTP phase, and a device-code sign-in
can be interrupted; the CLI's is as it was. PR 1 of the earlier revisions is split because the deadline is
the only part a user sees, the single acquisition is concurrency code with failure modes of its own, and
`HttpGet` has no caller before PR 2. #656 does not say whether its reporter runs on a VM or in a container (its DBeaver setting,
`ActiveDirectoryManagedIdentity`, fits both); that is asked on the issue before PR 2 claims to close it.
PR 5 changes behaviour for existing chains and waits on Q1.

## Questions for the owner

- **Q1: what PR 5 changes for existing `credential_chain` secrets.** Three things, to accept together or
  apart:
  - a written chain runs in the order written (today `cli;env` runs env first);
  - no `CHAIN` runs `env;workload_identity;managed_identity;cli` and falls through (today: env only, and
    its failure is final);
  - an unknown step is refused at ATTACH (today it is ignored beside a known one; `default` is mapped if
    M1 finds it in use).

  As proposed, with a CHANGELOG entry under Changed, or keep the fixed priority and add the new steps to
  it?
- **Q2: fall-through.** On `Unavailable` only, with § D6's table (proposed), or on any failure? The table
  counts as unavailable what the owner's review asked about: the VM endpoint's "no identity" when none was
  named, `az` installed and not logged in, and `env` without a client secret.
- **Q3: the live lane.** Which subscription, and who creates the VM, the Container App and the AKS
  cluster? Without them PR 2-4 ship on the mock and the measurements alone.
- **Q4: the cache key.** Folded into Q9. The identity in the key is not a separate choice any more: the
  binding reads, writes and waits on (key, step, identity), so leaving the key as it is means a binding of
  the step alone, and § D6's rules for two catalogs on one secret and for a replaced secret, with their
  tests, go.
- **Q5: Arc.** In this release as PR 6, or deferred until someone asks?
- **Q6: the budget.** The token gets `mssql_connection_timeout` of its own and the login keeps today's
  (proposed: nothing in the login path changes). Or one deadline for both, which means `Connect` and the
  login reads take a deadline: a change under `src/tds`, a PR of its own before PR 1a.
- **Q7: a user-assigned identity inside a chain,** if the azure secret cannot carry it there: system-
  assigned only with `PROVIDER managed_identity` as the way to name one (proposed), or an MSSQL-side
  parameter beside `azure_tenant_id`?
- **Q8: a federated token under `CHAIN 'env'`.** #515 asks for it; the owner's review notes it departs
  from duckdb-azure. Not folded (proposed, § D5): `workload_identity` is its own step. Or folded as well?
- **Q9: the binding.** Per catalog, set by ATTACH's acquisition -- the step, the identity asked for and
  the principal that answered -- and never left afterwards, with the identity and the step in the cache
  key (proposed). It means a catalog whose step stops working, whose secret is replaced with another
  identity, or whose `az` is logged in as another account fails until DETACH and ATTACH, where an unbound
  chain would move on to another principal and a re-read secret or a switched account would change who
  new pool connections are, under open ones.

## Revisions

**Fifth (this one).** From the design review of the fourth revision (roborev job 2741):
- the request carries a budget, a duration, and `AcquireToken` keeps the clock; after a source outside
  the budget returns, what follows gets the whole budget anew (§ D0, § D1);
- a waiter's time is not charged while its leader is inside such a source; a waiter takes a provider's
  refusal as well as a token; an unbound chain's step waits on a running acquisition of its key (§ D0);
- an unbound request reads the secret before the cache, so an ATTACH after a replaced secret asks for the
  new identity; the list's entries carry their step and identity, and the result carries the binding
  (§ D0, § D6, § D7);
- the binding holds the principal that answered (`oid`, `tid`), which is what keeps a `cli` catalog to its
  account; a service principal's identity includes the tenant (§ D6);
- Q4 folded into Q9 (§ Questions);
- workload identity has a PR of its own only if M1 finds a provider to call it (§ PRs);
- smaller: the device code's HTTP timeouts, a secret that lost the bound step, a test's wording, M9.

**Fourth.** From the design review of the third revision (roborev job 2737):
- the pin becomes a binding of step and identity that the cache key, the single acquisition and ATTACH
  all follow; ATTACH acquires once; an unbound request runs the chain and the cache serves the step it
  reaches (§ D6, § D7, § D0);
- the token's budget is normalised: 0 is the 30 s default, and ATTACH's falls back as
  `ValidateThroughPool`'s does (§ D1);
- a bound step runs with the whole deadline and the retries; the short probe is an unbound chain's
  (§ D6);
- `cli` and `interactive` are outside the deadline by one rule, and a late `az` token is taken (§ D1,
  § D6);
- no key needs the secret read first; a replaced secret takes effect at the next ATTACH (§ D6, § D7);
- the hand-built cache keys and the direct cache read under `src/tds/auth` are named and settled in PR 0
  (§ Problem, § Scope, § D7);
- PR 1 split into 1a (deadline and interrupt) and 1b (single acquisition), `HttpGet` moved to PR 2 with
  its first caller; no field ships before the PR that reads it (§ PRs, § D0);
- the form of `AZURE_POD_IDENTITY_AUTHORITY_HOST` stated, and named as the tests' way to the mock (§ D2);
- smaller: the short margin for a token that arrives nearly expired, the Windows form of `realpath`,
  waiters after a refused leader, which name the binding holds.

**Third.** From the owner's review of the first revision:
- plain HTTP goes to one fixed place per endpoint, the pod-identity override to loopback or the VM
  address only, no redirect followed (§ D1, § D2);
- Arc: the key path checked after `realpath`, `Metadata: true` on both requests, the API version left to
  M8 (§ D2, § D4);
- a non-Azure answer from the metadata address makes the probe unavailable, not retried (§ D6, M3);
- `AZURE_AUTHORITY_HOST` parsed as a URL; the federated token no longer folded into `env` (§ D5, Q8);
- the identity joins the cache key in PR 2 (§ D7, Q4); the endpoint's own cache measured (M4, § D4);
- #656's reporter asked for their platform; `AZURE.md`'s "Chain Priority" rewritten by PR 5; M1 notes what
  #656 already shows.

From the design review of the second revision (roborev job 2724):
- `interactive` is not bound by the deadline and gains the interrupt (§ D1);
- the token has its own budget and `Connect` is never given a remainder; the shared deadline is Q6
  (§ D1, § Scope);
- the pin is the catalog's, not the cache entry's (§ D6, Q9; reworked as the binding in the fourth);
- `env` without a client secret is unavailable (§ D6);
- a waiter takes only a token and keeps its own deadline (§ D0).

**Second.** § D0 (token sources) added, and the nine findings of the design review of the first revision
(roborev job 2723) answered: the deadline and interrupt, the per-step table of § D6, the endpoint rules'
order, the environment handed in, PR 2 shipping the whole detection, Q1 stating every change. It also
corrected the first revision's claim that an empty `CHAIN` cannot run: it runs `env`.

## Sources

- [Use managed identities on a virtual machine to acquire an access token](https://learn.microsoft.com/en-us/entra/identity/managed-identities-azure-resources/how-to-use-vm-token)
- [How managed identities work with Azure virtual machines](https://learn.microsoft.com/en-us/entra/identity/managed-identities-azure-resources/how-managed-identities-work-vm)
- [Managed identities, Azure App Service](https://learn.microsoft.com/en-us/azure/app-service/overview-managed-identity)
- [Managed identities in Azure Container Apps](https://learn.microsoft.com/en-us/azure/container-apps/managed-identity)
- [Access Azure resources with managed identity on Azure Arc-enabled servers](https://learn.microsoft.com/en-us/azure/azure-arc/servers/managed-identity-authentication)
- [Microsoft Entra Workload ID on AKS](https://learn.microsoft.com/en-us/azure/aks/workload-identity-overview)
- [Troubleshoot Azure-hosted application authentication](https://learn.microsoft.com/en-us/azure/developer/java/sdk/troubleshooting-authentication-azure-hosted)
