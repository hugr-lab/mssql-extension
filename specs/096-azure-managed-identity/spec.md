# Spec 096: Azure AD tokens from a managed identity and from a workload identity

Status: **approved by the owner** on #678 on 2026-12-06 at the thirteenth revision; the
fourteenth, of the same day, folded in the answers given with the approval: Q12 to Q22, each as
proposed, and one rule the owner asked for (§ D0b: a login beside a token with more than a minute left
takes it at once). The fifteenth revision, of 2026-12-09, answers the design review of the fourteenth
(roborev job 2876) and opened one question, Q23: ATTACH's collation login under `lazy_validation`.
The sixteenth, of the same day, records the owner's answers to it and to Q22's narrowing; no question
is open. The seventeenth, of 2026-12-22, answers the design review of the sixteenth (roborev job 3147)
with no design change; the eighteenth, of 2026-12-27, the design review of the seventeenth (job 3360),
and the nineteenth, of 2026-12-28, the review of the eighteenth on #886, with none either. The
twentieth, of 2026-12-29, takes in the design changes agreed on #890 and #891 (a bounded wait for a
running refill, a renewal's outcomes kept with the statement, a refill's token kept only if it expires
later) and records a limit on the `az` call as an open follow-up (§ D1). The twenty-second comes with PR 5
(§ Revisions). Tracked in
#515 (§ Azure AD authentication,
next release); the report behind it is #656. Line references into the code were taken at main `adee0c29`
(the files cited are unchanged at `b8694d7f`); § D7's references into the documents at `c2eb4fc0`. The
second revision added § D0 (token sources) and answered the design review of the first
(roborev job 2723); the third answered the owner's review of the first on #678 and the design review of
the second (job 2724); the fourth and fifth the design reviews of the third and fourth (jobs 2737, 2741).
The sixth was a rework, not a patch: after the review of the fifth (job 2745) the token is held per
catalog and the shared cache goes (§ D0b). The seventh answered the design review of that rework (job
2747) and added `mssql_azure_renew_token`; the eighth answered the review of the seventh (job 2756), all
of it about that function, and gave it a section and a PR of its own (§ D0c). The ninth answers the
owner's three reviews of the sixth, seventh and eighth on #678, which the earlier revisions had not read.
The tenth answers an independent read of the ninth (no finding above medium); the eleventh the design
review of the tenth (job 2804); the twelfth is the owner's answers; the thirteenth the owner's read of
the twelfth and an independent one; the fourteenth the owner's answers to Q12 to Q22; the fifteenth the design review of the
fourteenth (job 2876); the sixteenth the owner's answers to Q23 and Q22's narrowing. § Revisions lists
what moved.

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
- **The cache key is built by hand in four places:** `AcquireToken` (`azure_token.cpp:424-427`), and
  under `src/tds/auth` `BuildTokenAcquirer` (`auth_strategy_factory.cpp:361-385`, which reads the cache
  itself before it calls `AcquireToken`) and `FedAuthStrategy::InvalidateToken` / `IsTokenExpired`
  (`fedauth_strategy.cpp:65-83`). The last three hang off `AuthStrategyFactory::CreateFedAuth`, which is
  reached only when `Create` is given a `ClientContext`; its one caller (`mssql_catalog.cpp:326`) gives
  none, and no test calls it, so that path is unreachable.
- **The `cli` step can print a token.** When `az` exits 0 and its output contains the letters `ERROR`,
  the whole output goes into the failure's message (`azure_token.cpp:383-384`). A token is base64url
  text and can contain those letters. PR 0 moves the source and fixes this: the message names the
  failure and carries none of the output (§ D4's rule).
- **Every catalog on a secret shares one token.** The cache is process-wide, keyed by the
  `DatabaseInstance` and the secret's name (with the tenant override), so two ATTACHes on one secret read
  and write the same entry (`azure_token.cpp:422-429, 514`). It is the only state the extension still
  shares between catalogs: the connection pool has been each catalog's own since spec 047. What the
  sharing buys is small: DETACH already drops the secret's entries (`mssql_catalog.cpp:992`), so a DETACH
  and ATTACH acquires again today. Three things remain: a second ATTACH beside a live first one, and an
  ATTACH after `mssql_azure_auth_test`, are spared an acquisition; and an acquisition made with a
  `ClientContext` (the test function, another ATTACH) renews the token for every catalog on the secret,
  which is today's one way to bring back an `interactive` catalog whose token expired without detaching
  it (`azure_token.cpp:476-486` is what its pool logins otherwise answer).
- **A timeout of 0 means 30 s only inside `Connect`** (`tds_connection.cpp:190-191`). The pool factory
  and `ValidateThroughPool` hold the raw setting (`mssql_catalog.cpp:87, 459-463`).

The consequence for a user: a VM, a Container App or an AKS pod that has an identity and no secret cannot
ATTACH without a detour (`az login --identity` and `CHAIN 'cli'`, or a token fetched by hand and passed as
`ACCESS_TOKEN`, which cannot be refreshed).

## Scope

In scope:
- **R0:** the token sources behind one interface (§ D0), with no change of behaviour.
- **R0b:** each catalog holding its own token, and the shared token cache removed (§ D0b).
- **R0c:** a catalog's token renewed on request (§ D0c).
- **R1:** an HTTP GET with request headers, over plain HTTP and HTTPS, and a deadline and an interrupt
  that reach every step of an acquisition.
- **R2:** managed identity on a VM / VMSS (the instance metadata service), system- and user-assigned.
- **R3:** managed identity on App Service, Functions and Container Apps.
- **R4:** AKS workload identity: a federated token exchanged as a client assertion.
- **R5:** `credential_chain` as a chain: the steps in order, with fall-through, `managed_identity` and
  `workload_identity` among them.
- **R6:** managed identity on an Azure Arc-enabled server (the challenge flow).
- **R7:** tests against a local mock of every endpoint on every PR, and a live lane on Azure resources.
- **R8:** the identity endpoints of Cloud Shell, an Azure ML compute and Service Fabric (the owner's
  answer to Q5: every variant, in this release).

Out of scope:
- The legacy `MSI_ENDPOINT` / `MSI_SECRET` form of App Service as a platform of its own: no such host is
  at hand to measure. Its variables are the ones an Azure ML compute sets, so it meets § D2's rule 5a
  (the owner's answer to Q14).
- A certificate credential for a service principal.
- Sovereign clouds. The scope stays `https://database.windows.net//.default` (`azure_token.hpp:39`),
  which no sovereign authority gives a usable token for, so such an `AZURE_AUTHORITY_HOST` is refused by
  name (§ D5). `AZURE.md` says so.
- Using the azure extension's own token acquisition. duckdb-azure answered on #656 that the handling is not
  shared; this spec keeps the extension's own.
- A timeout that kills a running `az` (§ D1 says what the `cli` step gets).
- The TDS protocol code: every source here ends as the same FEDAUTH token, and `AuthStrategyFactory`
  already chooses between SQL auth, FEDAUTH, Kerberos and SSPI. What changes under `src/tds` is in
  `src/tds/auth` alone: the three users of the shared cache named in § Problem (§ D7 says what becomes of
  them).
- One deadline for the token and the login together: `TdsConnection::Connect` takes whole seconds, reads
  0 as its 30 s default (`tds_connection.cpp:190-191`) and applies the value to the dial and to each login
  read in turn. Making that a deadline is a change to the login path with its own tests; the owner's
  answer to Q6 leaves the login path as it is.

## Measurements

To make before the PR that depends on each. A result goes in `measured/<id>.md`.

**What counts as a measurement.** The answer of a real resource; or, where the subscription has none,
the Azure SDK's source for that endpoint (azure-identity or MSAL), cited by repository, file and commit.
No endpoint ships on recollection: a client and a mock written from the same memory test nothing. A
first read of azure-identity's and MSAL's Python sources during the review of the twelfth revision
agreed with § D2's rule order, Service Fabric's API version and `secret` header, Azure ML's
`2017-09-01`, `secret` and `clientid`, and Arc's key directory and 4096-byte limit; it is not recorded
by commit yet, so each stays **[measure]**. Cloud Shell's request was not found there; PR 7 found it
(M11).

| Id | Question | Needed by |
|---|---|---|
| M1 | The azure extension's secret: the keys it accepts and stores for `PROVIDER managed_identity` (`client_id` is taken: #656's secret was created with it; `object_id`, `resource_id`?) and for `PROVIDER credential_chain` (does it refuse them there, as it refuses `TENANT_ID`: `AZURE.md:152-156`?); what it stores for an omitted `CHAIN`; which chain values it accepts (`default` and `workload_identity` are believed to be among them); whether it has a provider for workload identity, and its name. | PR 2, PR 4, PR 5 |
| M2 | The VM endpoint's answers, status and body, on: a VM with one system-assigned and two user-assigned identities (no id, each of the three ids, an id not assigned); a VM with no identity; a VM with user-assigned identities only and no id asked; a host with `AZURE_CLIENT_ID` set alone in its environment. | PR 2 |
| M3 | The metadata service's answer under load and at boot. Microsoft documents the statuses to retry (404, 429, 5xx; 410 while the service updates, back within 70 s) [doc], and they cannot be induced on demand, so M3 records what is seen, and whether a `Retry-After` header comes with them, and does not hold PR 2 up for a status it never met. And what `169.254.169.254` answers the same request on another cloud (AWS, GCP, OpenStack): status and body, so the probe of § D6 can tell it is not Azure's. | PR 2, PR 5 |
| M4 | The response's fields on each endpoint: `expires_on` as a string or a number, and whether the token is a JWT whose `exp` equals it. And the endpoint's own cache: asked again inside the last five minutes of a token's life, does it return the same token or a new one, and down to how long before expiry (§ D4)? Microsoft documents that the VM's subsystem keeps a token until it has expired and that App Service's cannot be made to refresh one early [doc]. | PR 2, PR 3 |
| M5 | On App Service (Windows and Linux) and on a Container App: every identity variable in the environment (`IDENTITY_ENDPOINT`, `IDENTITY_HEADER`, `MSI_ENDPOINT`, `MSI_SECRET`), the **host form** of `IDENTITY_ENDPOINT` (a name, a loopback literal, a private address), the request with each id parameter, the status for an identity not assigned. | PR 3 |
| M6 | In an AKS pod with workload identity: the environment, the token file's audience and lifetime, the exchange's request and answer, and the failure for a missing federated credential. Also two setups § D2's rule 6 and § D5 do not know: a cluster with identity bindings, where the token file's audience is believed to be another and a direct exchange to fail (`AADSTS700212`), and a pod with the pod-identity migration sidecar, where the metadata address is believed to be the intended path while the token file is set. | PR 4 (wherever M1 places it) |
| M7 | How long a connect to `169.254.169.254` takes to fail off Azure (a laptop, a GitHub runner, a container with no route). It bounds the probe timeout of § D6. | PR 5 |
| M8 | On an Arc-enabled server: every identity variable in the environment and the host form of `IDENTITY_ENDPOINT`, the API version the agent takes, the 401's `WWW-Authenticate` value, the key file's directory, size and permissions. Whether a process that does not see the variables can still be on an Arc-enabled server (the SDKs are believed to look for the agent's binary as well; such a process meets § D2's rule 7 and times out). Whether the agent now takes a user-assigned identity (§ D3 refuses an id there). | PR 6 |
| M9 | `az account get-access-token`: exit code and text when `az` is not installed, installed and not logged in, logged in with an expired refresh token, and refused for the resource; and how long `az` takes to answer, cold and warm (for `AZURE.md`; it decides nothing). | PR 5 |
| M10 | The identity variables a Service Fabric application sees, from the Azure SDK's source if no cluster is at hand (it fixes the first row of § D2: PR 2). And for PR 8, on a cluster: the host form of `IDENTITY_ENDPOINT`, the API version and the header's name, the certificate the endpoint presents and the form of `IDENTITY_SERVER_THUMBPRINT` (which digest, which case), and the answer for an application with no identity. | PR 2, PR 8 |
| M11 | In Cloud Shell: every identity variable in the environment, the host form of `MSI_ENDPOINT`, the request it takes (believed: a POST with a form body and `Metadata: true`), its answer's fields, and whether `MSI_SECRET` is ever set there (rule 5b tells Cloud Shell from Azure ML by its absence). | PR 7 |
| M12 | On an Azure ML compute instance and compute cluster: every identity variable, the host form of `MSI_ENDPOINT`, the request (believed: the App Service 2017-09-01 form, header `secret`), the name of the client-id parameter, the answer's fields and its `expires_on` form. | PR 7 |

## Design

### D0: token sources (R0)

Today the sources are branches of one function. Six more would roughly double it, the chain of § D6 needs
an outcome the current `TokenResult` cannot express (`success` or not, `azure_token.hpp:63-76`), and the
deadline of § D1 and the tests of § Tests each need something handed to every source. So the sources go
behind one interface first.

- **The interface,** in `duckdb::mssql::azure` (`src/include/azure/azure_token_source.hpp`, with
  `src/azure/azure_token_source.cpp`; `CatalogToken`'s header is under `src/include/azure/` likewise):

  ```cpp
  enum class TokenOutcomeKind { Token, Unavailable, Failed };
  struct TokenOutcome {
      TokenOutcomeKind kind;
      std::string access_token;                        // Token
      std::chrono::system_clock::time_point expires_at; // Token
      std::string reason;                              // Unavailable, Failed
  };
  // What a caller asks for.
  struct AcquireRequest {
      std::chrono::milliseconds budget;  // normalised (§ D1)
      std::function<bool()> interrupted; // may be empty
      bool allow_interactive;
  };
  // What one source is given for one call: built by the loop, never by the caller.
  struct SourceCall {
      std::chrono::steady_clock::time_point deadline; // the loop's clock (§ D1)
      std::function<bool()> interrupted;
      bool allow_interactive;
  };
  class TokenSource {
  public:
      virtual ~TokenSource() = default;
      virtual const char *Name() const = 0;            // "env", "managed_identity (VM)", ...
      virtual bool OutsideBudget() const { return false; } // true: cli, interactive (§ D1)
      virtual TokenOutcome Acquire(const SourceCall &call) = 0;
  };
  ```

- **Fields arrive with what reads them.** PR 0's `SourceCall` holds `allow_interactive` alone, which
  today's sources already read. `AcquireRequest`, `SourceCall::deadline` and `interrupted`, and
  `OutsideBudget()` come in PR 1a with the clock.

- **The caller's budget and a source's deadline are two types** so that they cannot be confused: a source
  given the budget would start its own clock, and a chain of N steps could take N budgets.
- **`Unavailable` and `Failed`** are the two refusals § D6 tells apart: the source had nothing to try, or
  it tried and did not get a token. A source asked for outright (`PROVIDER service_principal`) reports
  both as an error; only a chain reads the difference.
- **One implementation per source:** service principal, access token, env, CLI, interactive, and, as the
  later PRs add them, workload identity and one per managed-identity endpoint (VM, App Service, Arc,
  Cloud Shell, Azure ML, Service Fabric).
- **What a source is given at construction:** the secret's values it needs, and an `Environment`: a lookup
  from a variable's name to its value or nothing, plus the platform paths a source reads (Arc's key
  directory). The production factory passes `getenv` and the fixed paths. A source never calls `getenv`
  itself. This is the tests' seam (§ Tests). A user cannot replace the `Environment`; what a user can
  set is a variable in the process's own environment, and the one such variable that moves an endpoint
  is § D2's `AZURE_POD_IDENTITY_AUTHORITY_HOST`, held there to loopback or the VM address.
- **One factory,** `MakeTokenSources(secret, environment)`, returns the ordered list for a secret: one
  entry for a plain provider, the chain's steps for `credential_chain`, each the source with its chain
  step name. It is one switch in one function. No registry, no plugin mechanism, no per-source
  configuration classes. PR 5 adds a third argument, `mode`: `Choosing` for a chain still picking its
  step, which gives `managed_identity` the short probe of § D6, or `Outright` for a provider asked for by
  name and for a bound step. Nothing reads the difference before the chain has a `managed_identity` step.
- **One loop,** `RunTokenSources`, runs the list in order by § D6's rule. It returns the outcome and the
  name of the step that gave it. It reads and writes no cache. In PR 0 it takes the list and
  `allow_interactive`; from PR 1a the list and the `AcquireRequest`, and keeps § D1's clock.
- **C++11-compatible,** as the rest of the extension must be for the Linux ODR rule: no `std::optional`,
  no structured bindings.

PR 0 moves the five existing sources behind the interface with today's behaviour kept exactly: the fixed
priority of the chain (its factory returns the one source today's dispatch would pick) and the shared
cache, which `AcquireToken` still reads and writes around the loop. Every existing Azure test passes
unchanged, but for any that only exercise a path § D7 finds dead and removes.

### D0b: a catalog holds its own token (R0b)

Five revisions of this spec tried to keep the shared cache and add to it what the chain needs: a pin in
the entry, a pin in the catalog, a key of step and identity, a principal check. Each review found another
way for one catalog to be handed a token that another catalog's acquisition produced. The cause is the
sharing itself (§ Problem), and what it buys is one spared acquisition for a second ATTACH. So the
sharing goes.

- **`CatalogToken`,** one per `MSSQLCatalog`, in `src/azure`. It holds:
  - the secret's name and the tenant override;
  - the current token and its expiry;
  - the time of its last refill attempt, whatever that attempt returned (§ D4's once-in-30-s rule
    and the pause after an absorbed failure, below, both read it);
  - the binding of § D6;
  - a mutex and a condition variable, which guard this state and the record of what is in flight, never
    an acquisition itself; and the result of the refill acquisition in flight, which is what its waiters
    take.

  It holds no secret value and no source: each acquisition reads the secret and builds what it runs, as
  today, so a rotated client secret is picked up at the next refresh with no DETACH.
- **A token is wiped when it is let go.** `CatalogToken` clears a token's bytes with `OPENSSL_cleanse`
  when it replaces it and when it is destroyed, as `~MSSQLCatalog` clears ATTACH's token today
  (`mssql_catalog.cpp:119-121`). What is wiped is `CatalogToken`'s copy. The acquisition's own copies
  -- the `TokenOutcome`, the HTTP response's body, the FEDAUTH buffer of a login -- are freed as today,
  not wiped; this spec does not claim more.
- **The last-attempt time is `CatalogToken`'s, not a token's, and it is the refill lane's.** It moves
  at every refill attempt, also one that fails or hands back the token already held. If it moved only
  with a token that replaced the held one, § D4's endpoint returning the same cached token would never
  move it, and every login would ask again. A renewal (§ D0c) neither reads nor moves it (derived): the
  two lanes do not know each other, so a failed renewal does not pause the refills, and a refill's pause
  does not hold a renewal back.
- **It is constructed with the callable that yields the list for one acquisition.** In production that
  callable reads the secret and calls `MakeTokenSources`. A test passes one that returns stub sources,
  and changes what it returns to stand for a replaced secret. This is a constructor argument, not a
  setting: no user can reach it. From PR 5 the callable takes the factory's `mode`: `CatalogToken`, which
  alone knows whether it is bound, asks for `Choosing` at every acquisition while it is unbound -- a
  first acquisition that failed leaves it unbound, so the next one chooses again -- and `Outright` once
  it is bound. A renewal is refused until the catalog is bound (below), so it is always `Outright`.
- **Its life is the catalog's.** ATTACH creates it, makes the first acquisition through it with a
  `ClientContext` (the interrupt; ATTACH and a renewal, § D0c, are the two moments `interactive` can
  prompt) unless `lazy_validation` defers it (below), and hands it to the
  catalog's constructor. The pool factory holds it and asks it for a token at every login. Nothing has to
  be invalidated at DETACH. It is shared-owned (`shared_ptr`) by the catalog, the pool factory and every
  call in flight, because an acquisition runs with the mutex released and a renewal can take minutes: a
  DETACH meanwhile drops the catalog's reference, and the object goes when the last call returns.
- **ATTACH acquires once.** `BuildFedAuthToken` makes the one acquisition and its token is what
  `BuildFedAuthExtension` encodes, with no second call. Today the three calls of § Problem are one
  acquisition only because of the cache.
- **Under `lazy_validation` the first acquisition waits for the first login** (the owner's answer to
  Q11). `lazy_validation` exists so that an ATTACH at container or machine start does not fail on a
  server that is not reachable yet. Today the token is acquired at ATTACH under it too
  (`mssql_storage.cpp:488-498`: `BuildFedAuthExtension` acquires where the eager call is skipped), which
  is harmless for a client secret and wrong for a managed identity: the metadata or identity endpoint
  may itself not be ready at boot (M3), and the ATTACH the option should keep alive then fails on the
  token. So from PR 1b:
  - **a secret that cannot prompt** has no token acquired by ATTACH's token step under
    `lazy_validation`: the steps `managed_identity`, `workload_identity`, `env` and `cli` (Q11), and
    `PROVIDER service_principal` and `PROVIDER access_token` too (the owner's answer to Q13: one rule,
    every secret that cannot prompt). **"Can prompt" is read from the secret as written,** by ATTACH's
    token step: its provider is `credential_chain` and its `chain` string holds `interactive`. It is
    not read from the factory's list, which until PR 5 is the one step today's fixed priority picks:
    for `CHAIN 'cli;interactive'` that list is `cli` alone, and a rule over the list would defer the
    chain in PR 1b and stop deferring it in PR 5. The catalog
    is created with a `CatalogToken` that holds no token and no binding. Its first pool login makes the
    first acquisition, in the refill's lane like any login: `Get`'s third row (none held: acquire, and a
    failure is the login's failure), one leader with the other first logins waiting on it, the budget
    and its statement's interrupt (§ D1). That acquisition sets the binding (§ D6), and from PR 5 it is the one that runs
    `Choosing`, with the short probe;
  - **the first pool login is usually ATTACH's own** (the owner's answer to Q23). With the catalog
    enabled, which is the default, `MSSQLCatalog::Initialize` reads the database's collation through
    the pool whatever the validation setting says (`mssql_catalog.cpp:456, 510-518`), and a login
    that fails there is dropped without a word (`if (!connection) return;`). So under
    `lazy_validation` that login is the catalog's first: it makes the first acquisition, in the
    refill's lane -- the token's budget, the ATTACH's interrupt, the binding set when it succeeds. A failure is
    swallowed, as today, and the first query's login acquires again and reports it. What Q11 asked
    for holds: an identity endpoint not ready at boot does not fail the ATTACH. What it costs is
    stated, not hidden: such an ATTACH waits out the token's budget before it returns (a `cli` step has
    no budget, § D1, and nothing bounds it there), and a wrong client secret is tried once, silently, at
    ATTACH. And a collation login that fails at ATTACH leaves the catalog without its database's
    collation, code page and snapshot state until DETACH, as a lazy ATTACH to a server not reachable
    yet already does today: `QueryDatabaseCollation` has one call site (`mssql_catalog.cpp:456`) and
    nothing sets them later. CTAS and COPY into a UTF-8 database then take `mssql_utf8_collation`
    rather than the database's own, `transaction_isolation 'auto'` never picks SNAPSHOT, and an explicit
    `snapshot` on a database with it OFF is not refused at ATTACH. The collation query stays where it is: no
    change to `Initialize` in this spec. Reading the collation at the catalog's first use under
    `lazy_validation`, after which ATTACH would reach no token source at all, is a separate change,
    outside it. Only with `catalog false` does the first acquisition wait for a query;
  - **`interactive` keeps acquiring at ATTACH,** under `lazy_validation` too: a pool login cannot
    prompt. A chain that holds `interactive` anywhere counts as `interactive` here (the owner's answer
    to Q13): deferred, `CHAIN 'cli;interactive'` with no `az` login would reach `interactive` from a pool
    login and be refused, where at ATTACH it signs in;
  - **a renewal before any login acquires nothing** (§ D0c; the owner's answer to Q16). There the first login sets the binding, and nothing else does. A renewal of a
    catalog that holds no binding yet is refused by name ("the catalog has not logged in yet; its
    first query acquires its token"). With the collation login above that is a catalog whose first
    acquisition failed at ATTACH, or one attached with `catalog false`. So a renewal always has a bound step, and never needs `Choosing`
    or the probe;
  - what a user sees: under `lazy_validation` a wrong client secret, or an identity that is not
    assigned, is reported by the first query, not by the ATTACH. That is what the option says of the
    server's own answer already.
- **`Get(request)`,** by how long the held token has left:

  | The held token | `Get` |
  |---|---|
  | outside its margin (five minutes, as today) | returns it |
  | inside the margin, more than a minute from expiry | no refill running and none paused: acquires; on a token, stores and returns it; on a failure, judged by this table again at the moment the refill ends: the held token if it still has more than a minute left, else the failure. A refill already running: returns the held token at once |
  | within its last minute, expired, or none held | acquires; a failure is the login's failure |

  - **A failed refresh does not fail a login beside a token that still works.** The margin exists to
    absorb a throttled endpoint or an Azure AD that is briefly unreachable. Today such a failure fails the
    login four minutes before the token would. The failure is logged as a WARNING, once per failed
    acquisition. Two failures are never absorbed, because the held token is then the wrong one to go on
    with: a principal mismatch and a changed secret (§ D6).
  - **After an absorbed failure the source is not asked again for 30 s,** a fixed pause with no
    backoff (the owner's answer to Q18: the held token's remaining life bounds the window anyway).
    Between askings `Get` returns
    the held token. Without the pause, with Azure AD unreachable or answering 429 -- the case the
    absorbing is for -- every login from five minutes to one minute before expiry would run a whole
    acquisition and wait out its budget before it was handed the held token. In the token's last minute
    the pause does not hold `Get` back. For `interactive` the refusal is immediate and the pause only
    spares the log; its WARNING names `mssql_azure_renew_token` (from PR 1c).
  - **§ D4's token that arrived nearly expired** is the second row under the same pause: its source is
    asked no more often than once in 30 s, and between askings `Get` returns the held token. In its last
    minute the 30 s rule does not hold `Get` back.
  - An acquisition calls the callable and runs the loop with the mutex released.
  - The second row's absorbing, its pause and the last-attempt time come with `CatalogToken` in PR 1b.
    § D4's rule comes in PR 2, with the first source whose endpoint keeps a cache of its own, if M4 finds
    it does.
- **One refill acquisition at a time. Who waits for it depends on the held token** (the owner, #678,
  2026-12-06).
  - **A login beside a token with more than a minute left never waits.** If a refill of its catalog
    is running it takes the held token at once. Otherwise one stuck `az`, or a slow metadata endpoint,
    would hold every new connection of the catalog while a token that works sits in `CatalogToken`.
    The login that started the refill is the one login that waits for it: the acquisition is its own,
    as today. On a failure it looks at the held token at the moment the refill ends, as a waiter
    does: it is handed that token only if it still has more than a minute left, and the failure with
    its reason otherwise. A refill started with 61 s left that fails 30 s later must not hand its
    login a token § D4 would not take, and an `az` that hangs past the token's end must not hand it
    an expired one.
  - **A login with no usable token waits** -- the held one in its last minute, expired, or none: the
    first login under `lazy_validation` -- and takes what the one acquisition got: the token, or its
    failure with its reason. It looks at the held token again at that moment: a renewal (§ D0c) may
    have stored a fresh one meanwhile. A refill that was started beside a token with more than a
    minute left and is still running when that token enters its last minute is the one such a login
    waits for; none starts beside it until that wait is over (below).
  - This is sound here, where it was not across catalogs, because the logins are all the same
    request: the same catalog's pool refills, with the same budget and
    `allow_interactive = false`. ATTACH's own acquisition has no waiters; the pool does not exist
    yet. So eight bulk writers past the margin make one metadata request, not eight, and the 429
    that § D1 retries is not self-inflicted.
  - **The wait is bounded** (agreed in #890, 2026-12-29). A waiter waits for the running refill for the
    budget the two share (§ D1) and one second more; then it makes one acquisition of its own, outside
    the lane, and the running refill stays the lane's. So an `az` that hangs once no longer holds every
    login that has no usable token. The second is there because the refill's own budget starts once the
    secret is read: without it the waiters gave up just before a source that never answers, and each
    asked it again.
    - That token is checked against the binding like any other. An acquisition that began before the
      catalog's first token, and ends after it, is checked against the binding set meanwhile.
    - Any token stored wakes the waiters it serves; they do not wait for the refill to end.
    - A failure beside a usable token stored meanwhile is logged as a WARNING, and that token is used. A
      changed secret or principal still fails the login. Neither starts a pause: the pause is the lane's.
  - **A pool login's token is stored only if it expires later than the held one.** Two acquisitions may
    now be under way, and the one that ends last is not the newer one.
- **The process-wide `TokenCache` is removed** with its three other users (§ D7). It was the last state
  shared between catalogs.
- **What it costs,** all of it, accepted by the owner (Q9):
  - a second ATTACH on a secret, beside a live first one, acquires for itself: one more token request,
    `az` run or metadata request, and for `interactive` a second device-code sign-in;
  - `mssql_azure_auth_test` acquires at every call and leaves nothing for a later ATTACH: for
    `interactive`, the test and the ATTACH each prompt, where today the ATTACH reuses the test's token
    while it lives;
  - `mssql_azure_auth_test`, or a second ATTACH, no longer renews an attached catalog's token.
    `mssql_azure_renew_token` (§ D0c) does, for the catalog it names; it is PR 1c, to ship in the same
    release as PR 1b. `AZURE.md:392-399` documents only DETACH
    and ATTACH for this today, so nothing documented stops working.
- **What it settles without a rule of its own:**
  - two catalogs on one secret never see each other's token, step or principal;
  - an ATTACH after `CREATE OR REPLACE SECRET` asks for the secret as it is now; today it is served the
    old token while that lives;
  - no cache key exists, so nothing is added to one (the earlier revisions' question Q4).

### D0c: `mssql_azure_renew_token` (R0c)

`mssql_azure_renew_token(context)` renews an attached catalog's token on request. It is the deliberate
form of what the shared cache did by accident (§ Problem), and a PR of its own after PR 1b.

- **What it does.** It finds the catalog named `context` and runs an acquisition on its `CatalogToken`
  now, whatever the held token's age and whatever § D4's once-in-30-s rule would say (the user asked),
  with the statement's `ClientContext`: the interrupt, `allow_interactive = true`, and a budget of
  `mssql_connection_timeout`, normalised (§ D1). So an `interactive` catalog whose token expired is
  signed in again from the prompt, and keeps its open connections, its pool and its metadata cache.
- **It is bound like any acquisition of that catalog** (§ D6): the same step (from PR 5 built
  `Outright`), and a token of another principal is refused. It renews; it does not switch accounts. That
  is DETACH and ATTACH. A catalog attached under `lazy_validation` that has not logged in yet has no
  binding, and a renewal there is refused by name and acquires nothing (§ D0b; Q16).
- **What a renewal cannot do.** A managed identity's endpoint hands back the token it holds until that
  has expired, and cannot be made to refresh it early (§ D4) [doc]. A renewal there succeeds with the
  same token, and `expires_at` shows it has not moved. It gets a revoked token replaced for a service
  principal, `cli` and `interactive`; for a managed identity it does not, and `AZURE.md` says so.
- **A renewal and a refill never share a result.** They are different requests: a renewal has an
  interrupt and may be waiting for a person, a refill has neither. So `CatalogToken` has two lanes, and
  at most one acquisition runs in each:
  - **A refill does not know a renewal exists.** If the held token is outside its margin it takes it.
    Otherwise it does what § D0b says, as if no renewal were running: it leads or waits among refills.
    For `interactive` its acquisition is refused at once, which by `Get`'s table is the held token while
    that has more than a minute left and the login's failure after that. It never waits for a person.
  - **A renewal does not know a refill exists.** It never waits for one and never takes one's result,
    which for `interactive` is the very refusal the renewal is there to get past.
  - **A second renewal of a catalog while one is running, from another statement,** is refused by name.
    It does not queue behind a sign-in.
  - **One statement renews a catalog once.** The function is VOLATILE, so `SELECT
    mssql_azure_renew_token('db') FROM range(10)` calls it ten times, one after another on one thread or
    spread over several. Waiting for a call in flight would not be enough: on one thread the first call
    has returned before the second starts.
    So the outcomes are kept with the statement, not with the catalog: a `ClientContextState` of the
    connection holds one outcome per `CatalogToken` and is cleared when the query ends, so each EXECUTE
    of a prepared statement renews again.
    - The statement's first call renews. Its other calls, on any thread, wait for that outcome and return
      it, or throw its error; the wait looks at the interrupt.
    - `CatalogToken` keeps only that a renewal is running: a call of another statement meanwhile is
      refused by name, and one afterwards renews.

    With the last statement's identity kept in `CatalogToken`, two statements that interleaved took each
    other's outcome or signed in twice (#891's review).

    So one statement is one sign-in, never ten prompts and never a refusal of itself.
  - **A renewal's token always replaces the held one; a refill's does only if it expires later.** A
    token from either lane has passed the binding's check. The user asked for the renewal, perhaps
    because the held token was revoked, and Azure AD's lifetimes vary, so a token acquired later can
    expire earlier: a rule that kept the later expiry would discard it and report success. A refill's
    token that does not expire later than the held one is dropped. That happens when a refill was in flight while
    a renewal stored its token: the two were acquired at about the same time, neither is known to be
    the newer, and the renewal's is the one the user asked for. (The tenth revision kept the later expiry whenever a token
    was stored, in either order; that made a renewal a possible no-op.)
  - **When a renewal ends without a token,** nothing happens in the refill lane: no refill was waiting on
    it.

  So a query that needs a connection while the user is still at the device-code prompt gets what it would
  have got a minute before -- the held token while that has more than a minute left, a refusal after
  that -- and the next one after the sign-in uses the new token.
- **What it returns,** as a scalar: `STRUCT(step VARCHAR, oid VARCHAR, tenant VARCHAR, expires_at
  TIMESTAMP WITH TIME ZONE)`, never the token or any part of it. `expires_at` is the expiry of the token
  the catalog holds when the call returns, which is what its next logins use: the renewal's own, or a
  refill's that was stored after it and expires later. `step`
  is the bound step's name (§ D6). For a token that is not a JWT, `oid` and `tenant`
  are NULL. It is not `mssql_azure_auth_test`'s form, which
  returns a string with the token's first ten characters and stays as it is.
- **What it throws.** A failed renewal throws the acquisition's error and leaves the held token as it
  was. So does each refusal by name: a `context` that is not an attached catalog of TYPE mssql; a catalog
  that does not log in with an azure secret (SQL authentication, a token handed to ATTACH, integrated
  authentication); a catalog that has not logged in yet (Q16); a renewal already running.
  `mssql_azure_auth_test` returns its errors as a string; a
  function with a side effect must not, or a script that carries on never learns its token was not
  renewed.
- **A `PROVIDER access_token` secret is not refused.** A renewal reads the secret again, as every
  acquisition does, so after `CREATE OR REPLACE SECRET` with a new token of the same principal the
  renewal picks it up and the catalog carries on, where today's message says only "DETACH and ATTACH with
  a new one". With the old token still in the secret it fails with that token's expiry, as today. A token
  of another principal is refused by the binding.
- **Under `enable_external_access = false` it is refused,** through `MSSQLRequireExternalAccess`, as
  `mssql_azure_auth_test` is (`azure_test_function.cpp:60, 82`). An attached catalog stays usable there
  and its refills still acquire, but those happen when a login needs them; this function starts a token
  request, an `az` process or a device-code flow whenever a statement says so. The website's list of
  refused functions gains it.
- **Registration.** Through `RegisterDocumentedFunction`, with `context` as its parameter's name, which
  is API. VOLATILE, or a constant argument is folded and the acquisition runs at plan time; and
  `SetFallible()`, as every scalar function that throws at run time declares on the 2.0 track.
- **The refusal a user meets names it.** Today a pool login of an `interactive` catalog past its token's
  life ends "…cannot run from a pooled connection; DETACH and ATTACH to authenticate again"
  (`azure_token.cpp:482-485`). PR 1c makes that "…; run mssql_azure_renew_token('<catalog>') to sign in
  again, or DETACH and ATTACH". It is the one text that user is sure to read.

### D1: the HTTP client, the deadline and the interrupt (R1)

- **One more function.** `HttpGet(url, headers, deadline)` beside the two `HttpPost`s, returning the same
  `HttpResponse`, plus the response headers the Arc flow needs (`WWW-Authenticate`) and a retry reads
  (`Retry-After`). `azure_http.cpp` stays the single httplib compilation unit. `HttpPost` changes in two
  ways: it takes the deadline, and it takes an origin (scheme, host, port) where it takes a bare host
  today and always dials 443 (`SSLClient(host)`). § D5's authority may name a port, and without this
  change it would be parsed and then ignored.
- **Two more forms, each with the endpoint that needs it** (R8), neither before its PR:
  - **a POST over plain HTTP** for Cloud Shell (PR 7), under the plain-HTTP rule below:
    `HttpPlainPost`, `HttpGet` with a form, so the two share the host check, the clock and the cap on the
    answer, and `HttpPost` stays HTTPS alone;
  - **a GET over HTTPS to a pinned certificate** for Service Fabric (PR 8). Its endpoint presents the
    cluster's own certificate, which chains to nothing in a trust store, and the platform names it by
    `IDENTITY_SERVER_THUMBPRINT`. `HttpPinnedGet` takes that thumbprint: the handshake is
    accepted when the certificate's SHA-1 equals it and refused by name otherwise, before the request is
    sent, and no chain or host name is checked. Only that source passes one, and no secret key, setting or other variable maps to it.
    Not taken: the request with verification off, which is what azure-identity for Python does (`service_fabric.py`,
    `connection_verify=False`, `c7148b74`); MSAL for Go pins (`servicefabric.go`, `9b88aa18`).
    The owner took the pin, with the chain and host-name checks off (Q17): verification off would
    send the header to whatever answers at that address.
- **The caller gives a budget; the loop keeps the clock.** The deadline does not bound the whole
  request; what it leaves out is listed at `HttpPost`'s declaration (`azure_http.hpp`).
  `AcquireRequest::budget` is a duration. The
  loop sets a deadline of now plus the budget when it starts, hands every source that same deadline in
  its `SourceCall`, and each source gives every HTTP call what is left of it. A source that finds none
  left answers `Failed`, naming itself and the timeout. So a chain of N steps takes one budget, not N.
- **The budget has a floor of 10 s** (the owner's answer to Q6). A user lowers `mssql_connection_timeout`
  to 3 for a slow dial to SQL Server. Without a floor, a service principal's DNS lookup, TLS handshake
  and request to Azure AD would share those 3 s at ATTACH and at every refill, where each HTTP phase has
  30 s today, and a managed identity's backoff (Retries, below) would have no room. It is the argument
  that keeps the device code's calls at 30 s, applied to the other HTTP sources. The floor is on the
  token's budget whichever setting that came from (the owner's answer to Q12): at ATTACH with `mssql_attach_validation_timeout = 2` the token still has 10 s, and the
  login after it 2.
- **The token has a budget of its own** (the owner's answer to Q6). The budget is
  `mssql_connection_timeout` at a pool refill, in `mssql_azure_auth_test` and in a renewal (§ D0c); at
  ATTACH it is
  `mssql_attach_validation_timeout` when that is above 0, else the connection timeout, the rule
  `ValidateThroughPool` already uses. The setting is normalised as the login normalises it: 0 or less is
  the 30 s default, never a deadline that has already passed. The login that follows keeps today's timeout,
  whole and per phase: nothing is subtracted from it, so `Connect` is never handed a remainder, and never
  a 0 it would read as 30 s. A refill is therefore bounded by the token's budget plus the login's, where
  today the token's part has no bound of this setting at all. A true shared deadline is not taken (Q6).
- **The interrupt.** `AcquireRequest::interrupted` is `ClientContext::IsInterrupted` where a context
  exists (ATTACH, `mssql_azure_auth_test`, a renewal), asked between retries, between a chain's steps, between
  the device code's polls and while `az` runs. A pool login has its statement's (`LoginContextScope`, issue #481),
  for its own refill or its wait for another's; the logins that wait for a refill its leader's Ctrl-C ended begin
  again, and it is neither paused for nor warned of. A login with no statement (the prewarm) is bounded by the
  budget alone, or behind `cli` by that source's own limit (below).
- **Two sources are outside the budget,** by one rule, stated here once: a source whose `OutsideBudget()`
  is true is called with a deadline that never comes (the clock's maximum), whatever it returns is taken, and when it returns the loop sets the deadline anew, to that
  moment plus the whole budget, for the chain's later steps. It is a fresh budget, not the remainder of
  the old one. The rule is in the loop from PR 1a and first has something to follow it in PR 5.
  - **`interactive`** waits for a person. Its bound stays the device code's own `expires_in` (900 s by
    default, `azure_device_code.cpp:114-123`); `AZURE.md`'s example sign-in takes 20 s, and a user who set
    `mssql_connection_timeout = 3` for a slow dial must still be able to sign in. What it gains is the
    interrupt, which today's poll loop does not ask. Its own HTTP calls -- the first, which asks for the
    code, and every poll -- keep the fixed 30 s each has today: the budget is not theirs, and at 3 s the
    first request's TLS handshake alone could fail a sign-in that works now.
  - **`cli`.** `az` can take seconds (M9), and a token it returns late is a good token: discarding it would fail a
    `CHAIN 'cli'` ATTACH that works today under a lowered timeout, and would end `CHAIN 'cli;interactive'` before the
    sign-in. So the budget is not its limit.
  - **`az` has a limit of its own: 60 s,** not a setting (`COMMAND_LIMIT_SECONDS`). Without one, an `az` that hung for
    good held its login, and each login past its wait (§ D0b) started another: one stuck process for each connection
    the pool opened. At the limit, or at an interrupt, which is asked while `az` runs, it is stopped with
    all it started, and the step is `Failed`: it tried. What it had printed is neither used nor shown, since it may be
    a part of a token.
    - POSIX: `/bin/sh` through `posix_spawn`, in a process group of its own: `az` is a script that starts Python, and
      killing the shell alone would leave that running. SIGTERM, and SIGKILL once it has ended or a second later. A Ctrl-C at the terminal
      does not reach that group; the interrupt does the same. A child that leaves the group (`setsid`) is not
      stopped, and an `az` that hangs outlives a host that dies meanwhile. It starts with no signal
      blocked, and with SIGTERM, SIGINT, SIGPIPE and SIGCHLD at their defaults, whatever the host does with them (an
      ignored SIGHUP stays ignored: `nohup`). One that has not ended a second after SIGKILL is
      collected by a later command: waiting for it would hang the statement.
    - Windows: a job object, where one can be made; else `cmd.exe` alone is stopped.
    - Once `az` has ended, its output is waited for half a second more at most, and then only what is there already is
      read (up to 2 MiB): a process it left behind may hold it open, or go on writing to it. That process is not killed; the output it held is closed.
- **Plain HTTP goes to one fixed place per endpoint (derived).** Not to any loopback or link-local host:
  off Azure a link-local address can be a neighbour on the same segment, and the request carries
  `X-IDENTITY-HEADER` or the Arc key.
  - **The VM endpoint:** exactly `169.254.169.254`, or the override of § D2.
  - **App Service, Functions, Container Apps and Arc:** the hosts of the GLOBAL setting
    `mssql_azure_identity_hosts`, by default `localhost, 169.254.0.0/16` (the owner's decision,
    2026-12-23: App Service and Functions on Linux have a link-local endpoint whose address changes from
    one start to the next, M5). Its values are `localhost`, IPv4 addresses and IPv4 subnets; any other
    name is refused. The host of `IDENTITY_ENDPOINT` is an IP literal on the list, or the name
    `localhost`, which is dialled as `127.0.0.1`, then, where that took no connection, `::1`: the
    address that was checked is the address connected to, and no DNS answer decides trust.
  - **Cloud Shell and Azure ML:** the same rule on the host of `MSI_ENDPOINT` (M11 and M12).
  - **Service Fabric** is HTTPS to the host `IDENTITY_ENDPOINT` names, which is believed to be the
    node's address and not loopback; what is trusted there is the pinned certificate (above), so this
    rule does not bind it.
  - **Arc** is held to loopback besides (the review of #997): its agent listens there alone, and outside
    Azure a link-local address is any neighbour's. Its second request goes to the origin that sent the
    401, and nowhere else.
  - **A redirect is never followed** (httplib's `follow_location` off, stated in the code and tested with
    a mock 302).
  - Any other host over plain HTTP is refused before a socket opens, naming the host and the setting.
- **No proxy.** A request to a metadata endpoint never goes through a proxy; Microsoft's troubleshooting
  guidance names proxies as the cause of 502 / 504 from the metadata address [doc]. httplib uses none
  unless told to, and this spec tells it nothing.
- **Retries, for the managed-identity endpoints' requests alone** (their GETs, and Cloud Shell's POST;
  the owner's answer to Q19).
  - **What is retried,** for the VM endpoint: the statuses Microsoft documents -- 404, 429, 5xx, and
    410 while the service updates [doc] -- and a request that got no answer: a connect refused, a
    reset, a timeout. The twelfth revision retried "the statuses M3 confirms" and no timeout; the
    documented list does not wait for M3, and at boot no answer is the usual failure.
  - **How:** exponential backoff inside the deadline, a `Retry-After` honoured when it is shorter than
    what is left. Each attempt has a timeout of its own (5 s proposed, to settle with M7) so that one
    connect that never answers does not spend the budget the retries are for.
  - **The budget does not hold Microsoft's whole guidance.** The documented backoff runs to about
    30 s, and a 410 can last 70 s; the budget is `mssql_connection_timeout`, 30 s by default. So
    during a metadata-service update an acquisition can fail here where the Azure SDKs wait it out.
    There is one budget for every source all the same (the owner's answer to Q21): a pool refill
    beside a held token is absorbed (§ D0b), a first login under `lazy_validation` is tried again by
    the next query, and `AZURE.md` tells a host that must ATTACH through such an update to raise
    `mssql_connection_timeout`.
  - They come in PR 2 with `HttpGet`. Another endpoint's statuses are that endpoint's measurement's
    to record, and until then only a request with no answer is retried there.
  - **App Service's** (PR 3, the review of #987): 408, 429, 500, 502, 503 and 504, which Microsoft's
    MSAL for Go retries at every endpoint but the VM's (`retryStatusCodes`); M5 met none of them.
  - **Service Fabric's** (PR 8): App Service's without 500, its answer to a resource it refuses (M10). M10 met
    none of the others and proposed to retry only a request with no answer; they are kept because MSAL for Go
    retries them there too (`retryStatusCodes`). A certificate other than the pinned one is final.
  - A POST to Azure AD -- a service principal's, `env`'s, the workload-identity exchange -- is sent
    once, as today: retrying those would be a change of behaviour no PR here lists.

### D2: which managed identity endpoint (R2, R3, R6, R8)

One function decides from the `Environment`, by the first rule that matches. The variable sets, and the
requests of rules 1, 5a and 5b, are from recollection of the Azure SDKs and are confirmed by M5, M8 and
M10 to M12 -- on a resource, or from the SDK's source by commit (§ Measurements) -- before the PR that
relies on each.

| # | Environment | Endpoint | Request |
|---|---|---|---|
| 1 | `IDENTITY_SERVER_THUMBPRINT` set | Service Fabric | GET `$IDENTITY_ENDPOINT?resource=…&api-version=2019-07-01-preview`, header `secret: $IDENTITY_HEADER`, over HTTPS to the certificate the thumbprint names (§ D1); without `IDENTITY_ENDPOINT` and `IDENTITY_HEADER` beside it, refused by name, listing the variables found (M10) |
| 2 | `IDENTITY_ENDPOINT` and `IDENTITY_HEADER` | App Service, Functions, Container Apps | GET `$IDENTITY_ENDPOINT?resource=…&api-version=2019-08-01`, header `X-IDENTITY-HEADER` [doc] |
| 3 | `IDENTITY_ENDPOINT` and `IMDS_ENDPOINT` | Azure Arc | GET with header `Metadata: true`, then the challenge (§ D4), the header on both requests; `api-version=2020-06-01` (M8) |
| 4 | `IDENTITY_ENDPOINT` alone | unknown | refused by name, listing the variables found |
| 5a | `MSI_ENDPOINT` and `MSI_SECRET`, without rule 2's pair | an Azure ML compute (and the legacy App Service form, which sets the same two; accepted, Q14) | GET `$MSI_ENDPOINT?resource=…&api-version=2017-09-01`, header `secret: $MSI_SECRET` (M12) |
| 5b | `MSI_ENDPOINT` alone | Cloud Shell | POST `$MSI_ENDPOINT`, form body `resource=…`, header `Metadata: true` (M11) |
| 6 | none of the above, `AZURE_FEDERATED_TOKEN_FILE` set and `AZURE_POD_IDENTITY_AUTHORITY_HOST` not set | an AKS pod with workload identity | refused by name: "this pod has a workload identity; use `workload_identity`" (the step, or the provider M1 finds) |
| 6b | none of the above, `Fabric_ApplicationName` set and `AZURE_POD_IDENTITY_AUTHORITY_HOST` not set | a Service Fabric application with no identity of its own (M10) | refused by name: the identity that would answer is the node's |
| 6c | none of the above, the Arc agent's program is installed (`/opt/azcmagent/bin/himds`, `%ProgramFiles%\AzureConnectedMachineAgent\himds.exe`) and `AZURE_POD_IDENTITY_AUTHORITY_HOST` not set | Azure Arc: a login shell has none of the agent's variables (M8) | rule 3's, at `http://localhost:40342/metadata/identity/oauth2/token`; a chain still choosing asks it once and passes over it for anything but a token -- nothing answers, a refusal, a key that cannot be used, a host `mssql_azure_identity_hosts` does not allow --: no variable named it (the review of #997) |
| 7 | no rule above matched (so also a token file beside the pod-identity override) | VM / VMSS | GET `http://169.254.169.254/metadata/identity/oauth2/token?api-version=2018-02-01&resource=…`, header `Metadata: true` [doc] |

- **An empty variable counts as not set,** as today's `env` code reads it (`azure_token.cpp:245`). One exception: an
  empty `MSI_SECRET` beside `MSI_ENDPOINT` is refused by name, since only a missing one says Cloud Shell (rule 5b).
- **Inside a chain still choosing its step, a platform that is not supported yet is `Unavailable`, not
  `Failed`.** Rule 4, and the "not yet" forms of rules 1, 2, 3, 5a and 5b while their PRs are out, mean
  this source has nothing to try here; the chain's error lists the reason, and the chain goes on.
  Otherwise the default chain would stop at `managed_identity` on Cloud Shell, on an Azure ML compute,
  on a Service Fabric node or on an Arc-enabled server before its PR, and never reach a logged-in `az`
  (which platforms set which variable is from recollection; M5, M8 and M10 to M12 confirm). Asked for
  outright, `PROVIDER managed_identity`, each is the error it was. Rules 6 and 6b are `Failed` in both:
  there the refusal is the point. So is an endpoint that is there and whose variables cannot be used (a host
  `mssql_azure_identity_hosts` does not allow, an override that is not loopback): that is a configuration to
  put right, not a platform with nothing to give. Once a platform's PR is in, its rule is a source like the VM's: what it answers
  is `Unavailable` or `Failed` by § D6's table, whose `managed_identity` row holds every endpoint: an
  endpoint that says there is no identity here, when none was named, is `Unavailable` in a chain on
  each platform, as on the VM.
- **Rule 6 does not apply when `AZURE_POD_IDENTITY_AUTHORITY_HOST` is set.** A cluster moving from pod
  identity to workload identity can have both, and the override names an endpoint that is the pod's by
  configuration (to confirm with M6).
- **Rule 6 exists because rule 7 would answer, wrongly.** A pod reaches its node's metadata endpoint, and
  that endpoint hands out an identity assigned to the node, not the pod's (the owner's review; M6 records
  what it answers from a pod). Without rule 6, `PROVIDER
  managed_identity` or `CHAIN 'managed_identity'` in a workload-identity pod logs in as the node, with no
  error, and § D6's binding then holds the catalog to that wrong principal. The default chain hides
  this, since its `env` step takes the pod's federated token first (§ D5); the two forms that name
  `managed_identity` do not have that cover. Someone who does want the node's identity from such a pod has to say so by
  unsetting the variable for the process; that is rare enough to be the exception that takes an effort.
  The refusal names the step to use.
- **Rule 1 is first** because a Service Fabric application is believed to see rule 2's pair as well; and
  rules 5a and 5b are after rule 2 because App Service is believed to set `MSI_ENDPOINT` beside the new
  pair.
- **Rule 5b is Cloud Shell by what is absent,** `MSI_SECRET`. If M11 finds Cloud Shell sets it too, the
  two rules need another way to be told apart, and PR 7 brings it with the measurement.
- **The whole function ships in PR 2,** with rules 1, 2, 3, 5a and 5b as named refusals ("managed
  identity on App Service is not supported yet") that PR 3, PR 6, PR 7 and PR 8 replace. Until then
  `PROVIDER managed_identity` on those platforms fails at once by name, where a VM-only function would
  dial the link-local address and time out.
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
  | Service Fabric | refused | refused | refused |
  | Cloud Shell | refused | refused | refused |
  | Azure ML | `clientid` (M12) | refused | refused |

- **On Arc only the system-assigned identity is supported** (user-assigned ones exist since M8's API, for a
  server with a TPM). An id in the secret there is refused by name, not dropped:
  a dropped id would authenticate as another identity than the one asked for.
- **Service Fabric and Cloud Shell take no id either** (from recollection; M10, M11): a Service Fabric
  application's identity is set in its manifest, and Cloud Shell answers as the signed-in user. An id
  in the secret is refused by name there too. Azure ML takes a client id alone (M12).
- **`AZURE_CLIENT_ID` is not read for a managed identity** (derived). The secret says which identity; an
  environment variable changing it silently is the kind of surprise #656's reporter could not debug. § D5
  reads it, where it is the platform's own contract. When it is set and not read, an INFO line says so:
  the azure extension's own chain is believed to read it, so one `credential_chain` secret could
  otherwise be one principal for storage and another for SQL Server with nothing to show why.
- **Inside a chain the identity is the system-assigned one** (the owner's answer to Q7). The chain's
  `managed_identity` step asks for no id, `AZURE.md` says so, and a user-assigned identity is asked for
  with `PROVIDER managed_identity`. There is no MSSQL-side parameter beside `azure_tenant_id`. If M1
  finds that a `credential_chain` secret can carry an id key after all, one set there is refused by name
  at ATTACH, not dropped (the owner's answer to Q15): a dropped id would log in as another identity than the
  secret names.

### D4: the answers

- **Success.** `access_token` is taken. The held token's expiry is the token's own `exp`, as for every
  other path since spec 073; `expires_on` is used only for a token that does not parse as a JWT (M4).
- **A token that arrives already inside the refresh margin.** If M4 finds that an endpoint hands back the
  token it has cached until shortly before its expiry, every acquisition in those minutes would fetch
  again and get the same one. Such a token is then handed out until one minute before its expiry, and the
  endpoint is asked again no more often than once in 30 s. One minute is shorter than the usual five but
  still keeps a login clear of an expired token, which Azure SQL answers by dropping the connection (spec
  073 F7). The five-minute margin of § D7 stays for every token that arrives outside it. `CatalogToken`
  keeps the last-attempt time this needs, and its `Get` follows it (§ D0b).
- **A token that arrives inside its last minute is not a token** (the owner's answer to Q22). Microsoft
  documents that the VM's subsystem hands out its cached token until that has expired, and that App
  Service's cannot be made to refresh early [doc]. So `Get`'s third row -- the held token in its last
  minute -- can be answered with that same token, seconds from its end, and a login that takes it
  races the expiry into the dropped connection above. A managed-identity source that is handed a
  token with less than a minute left treats the answer as one to retry: it asks again with § D1's
  backoff inside the deadline, since the endpoint fetches a new token once its own has expired. If
  the deadline comes first the acquisition is `Failed`, naming the endpoint and the token's
  remaining life, and the login fails with that reason and not with the server's reset. The rule is
  the managed-identity sources' alone (confirmed by the owner, 2026-12-09, as Q22's answer
  narrowed): theirs are the endpoints with a cache of their own, and theirs the requests § D1 retries
  (Q19). The others do as today and do not ask again: `PROVIDER access_token` hands its fixed token
  until its `exp` (`azure_token.cpp:458`), where a retry would read the same value until the budget
  ran out and fail a login that works now; a service principal, `env` and the workload-identity
  exchange are answered by Azure AD with a new token; `cli` and `interactive` hand what they got,
  and `cli` has no deadline a retry could end at. M4 measures how close to expiry each endpoint
  goes.
- **Failure.** The error names the source, the HTTP status and the identity asked for by the form it was
  given in, and the endpoint's own `error_description` when the body carries one. A 400 from the VM
  endpoint for a named identity adds that it is probably not assigned to this machine [doc].
- **Never in a message or a log:** a token, `IDENTITY_HEADER`'s value, the Arc key, a federated token,
  or a child process's output that may hold one (`az`'s: § Problem). The credential-in-log gate gets a
  case for each.
- **The Arc challenge** [doc]: the first GET answers 401 with `WWW-Authenticate: Basic realm=<path>`. The
  file at that path is read and the request sent again with `Authorization: Basic <contents>`. The path is
  not used as it came: the realm must be the key directory, one separator and a name of letters, digits,
  `-`, `_` and `.` that ends in `.key`, and what is opened is the directory the source was constructed with
  and that name. So nothing in the text can lead elsewhere and there is no path to resolve. The file is a
  regular one, no symbolic link (`O_NOFOLLOW`; on Windows `FILE_FLAG_OPEN_REPARSE_POINT`, and the opened
  file's final path must be the one asked for, so that no junction stands above it), directly inside the
  key directory the source was constructed with (`/var/opt/azcmagent/tokens`,
  `<ProgramData>\AzureConnectedMachineAgent\Tokens`), a `.key` file, no larger than 4096 bytes. On Windows
  ProgramData and Program Files are what `SHGetKnownFolderPath` says, not the variables, which could name
  a share (the review of #997). Reading it needs membership of the agent's local group (`himds` on Linux;
  `Hybrid Agent Extension Applications`, or an administrator, on Windows) [doc]; a permission failure
  says so. The file is checked on the handle that is then read, not on the path before it is opened,
  so nothing can be put in its place between the two. **A permission failure is `Unavailable`:** the
  server's identity is not this user's to take, which is the ordinary case for a user's own DuckDB (M8),
  and the default chain must reach a logged-in `az` there as it did before PR 6. Anything else about the
  key is `Failed`. A retry starts with a new challenge, a key being good for one request (M8).

### D5: workload identity (R4)

- **The platform's contract:** the webhook sets `AZURE_FEDERATED_TOKEN_FILE`, `AZURE_CLIENT_ID`,
  `AZURE_TENANT_ID` and `AZURE_AUTHORITY_HOST` in the pod. The AKS page cited under § Sources names
  the token file [doc]; the other three are from the webhook's own documentation and M6 confirms them.
- **The exchange.** A POST to `<authority>/<tenant>/oauth2/v2.0/token` with `grant_type=client_credentials`,
  `client_id`, `scope=https://database.windows.net//.default`,
  `client_assertion_type=urn:ietf:params:oauth:client-assertion-type:jwt-bearer` and
  `client_assertion=<the file's contents>` (the identity platform's client-credentials grant with an
  assertion; M6 records the form).
- **The file is read at every acquisition,** never kept: Kubernetes replaces the projected token in place
  before it expires [doc]. A file larger than 16 KiB is refused by name (derived: a projected token is
  a JWT of a few kilobytes, and the path comes from the environment).
- **The authority** is `AZURE_AUTHORITY_HOST` when set, else `login.microsoftonline.com`
  (`azure_token.hpp:34`). The variable holds a URL (`https://login.microsoftonline.com/`), where
  `HttpPost` takes a bare host today, so it is parsed: the scheme must be `https`; the host and an
  optional port are kept and passed on as the origin § D1 gives `HttpPost`; a trailing slash is dropped;
  any other path, a query, user information or an IPv6 literal, which `HttpPost` does not take, is refused by
  name. **So is any host but `login.microsoftonline.com`** (the review of #996), and `127.0.0.1` with a port,
  the tests' server: whoever got the pod's token could sign in with it until it expires, and no other
  authority gives a token for the scope. `env`'s client-secret form keeps `login.microsoftonline.com`, as before.
- **Where it is reached from:**
  - a chain step `workload_identity` (§ D6), the name duckdb-azure is believed to use (M1);
  - a provider of its own only if M1 finds one in the azure extension's secret;
  - **`CHAIN 'env'` as well** (the owner's answer to Q8; #515 asks for it). With
    `AZURE_FEDERATED_TOKEN_FILE`, `AZURE_CLIENT_ID` and `AZURE_TENANT_ID` set and no
    `AZURE_CLIENT_SECRET`, the `env` step makes this same exchange, through the same function, authority
    included. A client secret, when set, wins: `env` then is what it is today and the token file is not
    read. The step that answered is named `env` in the binding either way. This departs from the Azure
    SDKs' environment credential, which takes no federated token, and from what duckdb-azure is believed
    to do; `AZURE.md` says so where it describes `env`. The `workload_identity` step stays, for a chain
    that should use the federated token and nothing else of the environment.
- **Tenant and client id:** the MSSQL-side `azure_tenant_id` wins for the tenant, as it does today. A
  value in the azure secret wins over the environment where M1 finds the secret can carry it; on a
  `credential_chain` secret that may be neither, and then the environment's are the only ones (M1: neither).
  The tenant becomes a part of the request's path, so anything but an id or a domain name is refused. `env`'s client-secret form still reads
  `AZURE_TENANT_ID` alone, as before PR 4.
- **A refusal** carries Azure AD's text. AADSTS70025 adds its two causes, which its code does not tell apart
  (M6), and any refusal in a pod with `AZURE_KUBERNETES_TOKEN_PROXY` set says that identity bindings are
  not supported. That variable refuses nothing by itself: what such a pod's exchange answers is not
  measured.

### D6: `credential_chain` as a chain (R5)

- **Steps:** `env`, `workload_identity`, `managed_identity`, `cli`, `interactive`.
- **Order: as written** (the owner's answer to Q1).
- **No `CHAIN`, or `CHAIN 'default'`** if M1 finds duckdb-azure accepts or stores that value:
  `env;workload_identity;managed_identity;cli`, with fall-through (Q1; the Azure SDKs' order for the
  steps this extension has; never `interactive`). `ParseChain`'s `cli;env;managed_identity` is not
  inherited: it was never run as a list. With Q8 the `workload_identity` step cannot answer in this
  list: `env` is `Unavailable` only when the token file is not set, which makes `workload_identity`
  `Unavailable` too, and in a workload-identity pod `env` takes the federated token itself (§ D5) or,
  with a client secret set, ends the chain on its own answer. The step stays in the default order,
  which is the one the owner confirmed (Q1), and costs nothing there; it does its work in a written
  chain that leaves `env` out.
- **`default` inside a list** is expanded in place, since duckdb-azure takes it there (M1), and a step
  written twice has its first place. Names are matched in lower case, as duckdb-azure matches them, and
  blanks around one are dropped, as before. An empty `CHAIN` counts as none.
- **The last step of a chain is no choice,** nor is its only one: it is built `Outright`, since nothing
  would follow a probe cut short.
- **Any other unknown step is an error at ATTACH** (when the secret is read, so under `lazy_validation` too) that lists the known ones. Today an unknown item beside
  a known one is ignored, so this refuses secrets that work now (Q1).
- **`interactive` reached by fall-through stays allowed** (Q1: it is written in the chain). When it is
  reached that way a log line at INFO, before the prompt, names each step that was unavailable and why,
  so that a job found waiting at a device code says how it got there.
- **Every binding is logged** (derived), one line at INFO when a catalog's first acquisition sets it:
  the step that answered, the token's `oid` and `tid`, and each step passed over with its reason. No
  part of a token. A chain's first acquisition picks the catalog's principal for its life, and its
  probe of the metadata address is short and not retried (below): on an Azure VM whose metadata
  service is slow at that moment the default chain goes on to `cli` and binds the catalog to whoever
  `az` is logged in as. The line is what shows it. `AZURE.md` advises a service to name its provider,
  not to rely on the default chain.
- **Fall-through on `Unavailable` only** (the owner's answer to Q2; modelled on the Azure SDKs' chained
  credential, and differing from it where the table below says so). A `Failed` step ends the chain with
  its reason: falling through would authenticate as someone else than the configuration says.

  | Step | `Unavailable`: the next step runs | `Failed`: the chain ends |
  |---|---|---|
  | `env` | neither `AZURE_CLIENT_SECRET` nor `AZURE_FEDERATED_TOKEN_FILE` is set, whatever else is: a host with a user-assigned identity often has `AZURE_CLIENT_ID` alone, which the Azure SDKs read to choose that identity, and the chain must get past it to `managed_identity` | `AZURE_CLIENT_SECRET` is set and the tenant or the client id is missing (today's error, `azure_token.cpp:264-289`); a complete form refused; with no client secret and the token file set (§ D5): the file cannot be read, the tenant or the client id is missing, the exchange is refused |
  | `workload_identity` | `AZURE_FEDERATED_TOKEN_FILE` is not set | the file cannot be read; the tenant or the client id is missing; the exchange is refused |
  | `managed_identity` | no rule of § D2 but the VM's matches and its address does not answer the probe, or answers as something that is not Azure's metadata service (another cloud's: M3); the endpoint § D2 chose -- the VM's, App Service's, Arc's, Azure ML's, Cloud Shell's, Service Fabric's -- says there is no identity to give here when none was named (each platform's measurement fixes how that answer is told from others: M2, M5, M8, M10 to M12; until it has, that platform's answer is `Failed`); Arc's key is closed to this user (§ D4); Arc's agent, found by its program alone, gives no token (§ D2's rule 6c); an Azure ML compute instance's *SSO failure* when no identity was named (M12; the owner, 2026-12-26); anything but a token from Cloud Shell, whose user the next step's `az` is as well (M11): it is asked once, and a status that is retried or no answer is not waited out | § D2's rules 6 and 6b; an endpoint whose variables cannot be used; a `mssql_azure_identity_hosts` that cannot be read, where the environment names an endpoint asked over plain HTTP; a named identity refused; any other answer after the retries. (§ D2's other refusals, rule 4 and a platform not supported yet, are `Unavailable` in a chain still choosing: § D2) |
  | `cli` | `az` is not installed; `az` is installed and not logged in (M9 fixes how that is recognised) | `az` is logged in and the token is refused |
  | `interactive` | never | reached from a pool refill: today's refusal (`azure_token.cpp:477-486`), which from PR 1c names `mssql_azure_renew_token`; the device code refused or expired; interrupted |

  `CHAIN 'env'` alone still reports its unavailable state as an error, with today's message naming the
  variables.
- **A catalog is bound to what its first acquisition found** (accepted by the owner, Q10). That
  acquisition is ATTACH's, or under `lazy_validation` the first login's (§ D0b), and never a renewal's
  (Q16); "ATTACH's token" below means that first one. The binding lives in the catalog's `CatalogToken` (§ D0b) and is two things, both
  set by it:
  - **the step** that gave the token, by its chain step name; a plain provider's one step is named as
    its provider (`service_principal`, `access_token`, `managed_identity`);
  - **the principal that answered:** the `oid` and `tid` claims of that token, which `JwtClaims` already
    parses.

  Every later acquisition of the catalog is bound:
  - **It runs that step alone.** The secret is read and the list built as at ATTACH, but only the bound
    step's source is called. `Unavailable` or `Failed` fails the acquisition naming the step; nothing
    falls through. If the secret no longer has the step, it fails by name ("the secret changed: DETACH
    and ATTACH").
  - **It runs as if asked for outright:** the whole budget and § D1's retries. The short, unretried probe
    below belongs to ATTACH's chain while it is still choosing; a step that answered at ATTACH has shown
    its endpoint exists, and a refresh must survive one slow or throttled answer.
  - **Its token must be the same principal's.** A token with another `oid` or `tid` fails the acquisition
    by name and is not kept. That covers a `cli` whose `az` was logged in as another account, and a
    secret replaced with another client id or managed identity: each would otherwise put a second
    principal into a pool beside the first. A secret replaced with new credentials for the same
    principal -- a rotated client secret -- passes. The check is by claim: a claim ATTACH's token carried
    must be there and equal in every later token; a claim it did not carry (`jwt_parser.cpp:203-206`
    treats both as optional) is not checked later; and where ATTACH's token did not parse as a JWT there
    is no principal in the binding and no check. The fourth combination follows from the first clause:
    ATTACH's token carried a claim and a later token does not parse as a JWT, so the claim is not there
    and the acquisition fails by name.

  So every connection of a pool logs in as the principal ATTACH found, for the catalog's life. With
  `CHAIN 'cli;managed_identity'` and an `az` login that lapses, new pool connections fail by name; they do
  not become the managed identity beside older ones that are the CLI user. Every token a catalog is
  handed comes from its own acquisition, so the check has one place to stand.
  - **A plain provider is bound the same way.** Its list has one step, and the principal check holds for
    it too.
  - **What PR 1b's binding holds: the step's name and the principal, both enforced,** the name on a list of
    one too (the owner's answer to Q20). Neither waits for the chain. The loop has returned the step's name since PR 0, and until PR 5 the factory's list has
    one entry for every secret (a chain's is the one step today's fixed priority picks). So a later
    acquisition whose one entry has another name than the bound step fails by name ("the secret
    changed: DETACH and ATTACH") and is not run: a `credential_chain` secret whose `CHAIN` was
    replaced from `'cli'` with `'cli;env'`, or a secret replaced by another provider under the same
    name. The environment cannot move the pick before PR 5: the fixed priority reads the chain
    string alone (`azure_token.cpp:472-476`), and a chain that holds `env` picks `env` whether or
    not its variables are set. PR 5, where a step's availability decides, words it "the secret or
    its environment changed". PR 1c's `step` is that name. PR 5 adds what a list of several steps needs: running
    the bound step alone out of the list, fall-through at ATTACH, the probe and `mode`.
  - **`mssql_azure_auth_test`** has no catalog and no binding: it runs the secret's list as ATTACH would.
  - **`mssql_azure_renew_token`** is bound, as any acquisition of its catalog (§ D0c).
- **The error of a chain that found nothing** lists every step with its own reason, one line each.
- **The chain's metadata probe, at the first acquisition, is short and is not retried.** Off Azure the
  link-local address answers nothing,
  and on another cloud it answers as that cloud's service, with statuses (404) that § D1 would retry. So
  inside a chain the VM endpoint's first request gets 1 s to connect (M7: off Azure the connect is what
  hangs, 75 s in a container; the answer keeps an attempt's 5 s, a first token having taken 0.55 s) and no
  retry until the answer has shown itself to be Azure's: a token, or a refusal whose JSON has an `error`
  field (M2). M3 has not measured another cloud's answer, so the test is what Azure's has, not what theirs
  lack; a status § D1 retries says neither, and the chain moves on. `PROVIDER managed_identity`
  asked for outright uses the whole budget and § D1's retries: there the user said the endpoint exists.

### D7: what does and does not change

- **Refresh.** A pooled connection asks for a token at every login (`mssql_catalog.cpp:211`), and gets
  the held one until five minutes before its expiry. That stays. What changes is who is asked: the
  catalog's `CatalogToken` (§ D0b), with § D1's budget and interrupt and `allow_interactive = false`,
  bound as § D6 says, one acquisition at a time.
- **DETACH** no longer invalidates anything (`mssql_catalog.cpp:992` goes): the token goes with the
  catalog.
- **The shared cache's other users.**
  - `mssql_azure_auth_test` runs the list and keeps nothing (§ D0b).
  - Under `src/tds/auth`, `BuildTokenAcquirer` and `FedAuthStrategy::InvalidateToken` /
    `IsTokenExpired` read and drop cache entries by a hand-built key (§ Problem). They hang off
    `CreateFedAuth`, which nothing reaches (§ Problem: its one caller passes no `ClientContext`, read
    again at `b8694d7f`). The three go in PR 0, which states that finding in its description.
  - `test/cpp/test_token_cache_isolation.cpp` tests the cache's per-instance namespace (spec 047). It is
    replaced by § Tests' two-catalog cases, which assert the stronger thing.
- **Documents that describe the shared cache, all rewritten by PR 1b** in the same PR, as the project's
  rule for a removed component and a changed lifetime requires. The rule is: every mention of
  `TokenCache`, or of a token cache key, outside `specs/` (`git grep -n -i -e TokenCache -e 'token
  cache'`). Known at main `c2eb4fc0`; the grep is the rule, the list a start:
  - `DATAMODEL.md:23, 195, 385-391, 452, 1903` (the diagram, ATTACH validating through the pool, the
    class, "the only remaining process-wide static", the spec-047 row) and
    `docs/architecture.md:592, 650`;
  - `AZURE.md:168-169` ("the tenant is part of the token cache key");
  - `Makefile:50, 1481-1500`: the `test-token-cache-isolation` target, which goes with its test;
  - `CLAUDE.md`'s `azure_tenant_id` row ("part of the `TokenCache` key"). `CHANGELOG.md`'s entries that
    mention the cache are history and stay. `CLAUDE_HISTORY.md`, where the
    dated lists of past specs moved in #703, says what those specs did and stays.
- **Documents the new function reaches, in PR 1c:** `AZURE.md`'s troubleshooting (`AZURE.md:386-402`,
  the quoted refusal and the advice) and its website copy; `CLAUDE_FUNCTIONS.md` (the functions table
  moved there from `CLAUDE.md` in #704);
  `website/docs/reference/functions.md`; the website's list of functions refused without external
  access.
- **A replaced secret.** New credentials for the same principal take effect at the next refresh, as
  today. Another identity is refused by the bound catalog (§ D6) and takes effect at the next ATTACH,
  which `AZURE.md` says.
- **`lazy_validation`** is described in `AZURE.md` and in the ATTACH options' row for it as of PR 1b:
  with a `managed_identity`, `workload_identity`, `env` or `cli` step the token is first asked for by
  the first login (§ D0b, Q11), and with `PROVIDER service_principal` and `PROVIDER access_token` too
  (Q13); a chain that holds `interactive` still acquires at ATTACH.
- **`AZURE.md`'s "Chain Priority"** (`AZURE.md:499-507`) is rewritten by PR 5 to what the chain then
  does; until then it stays wrong in the way it is today.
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
  key checked), Azure ML (the `secret` header and the client-id parameter checked) and Cloud Shell (a
  POST, its form body and header checked), each through `MSI_ENDPOINT`.
- **Service Fabric's mock is a loopback TLS server** with a certificate made for the test: the source,
  given that certificate's thumbprint in its `Environment`, gets its token; given another thumbprint it
  is refused by name before any request is sent; a certificate that would pass the trust store but has
  another thumbprint is refused too; and a request with no thumbprint to the same server fails on the
  chain, so the pin is shown to be what admitted it.
- **§ D2's rule 6,** three cases. The mock VM endpoint is reached only through the pod-identity override,
  under which rule 6 does not apply, so the refusal is asserted on § D2's function, not on the mock:
  - `AZURE_FEDERATED_TOKEN_FILE` set and the override not: the function returns the refusal and no
    endpoint, for `PROVIDER managed_identity` and for a chain's `managed_identity` step, so no socket is
    opened;
  - both set: the mock is asked (the exception);
  - the override set alone: the mock is asked.
- **§ D2's rules,** one case each, and the ones the order exists for: all three Service Fabric
  variables give Service Fabric, not App Service; rule 2's pair with `MSI_ENDPOINT` gives App Service;
  `MSI_ENDPOINT` with `MSI_SECRET` gives Azure ML and without it Cloud Shell; the thumbprint without its
  pair is refused by name.
- **§ D3 on the new endpoints:** an id in the secret is refused by name on Service Fabric and Cloud
  Shell; on Azure ML a client id is sent under the parameter M12 records and the other two are refused.
- **`env` with a federated token** (§ D5; the source alone, against the loopback server below): the
  token file with tenant and client id and no client secret makes the exchange's request, the file read
  at each call; a client secret set beside it makes the client-secret request and the file is not read;
  the file set with the tenant missing is `Failed`; neither set is `Unavailable`.
- **Workload identity.** The request is built by a function tested on its own (file read at each call,
  the form's fields); `AZURE_AUTHORITY_HOST` parsed (a trailing slash, a port, `http` refused, a path
  refused). The HTTPS exchange runs on every pull request, in `test/cpp/test_azure_http.cpp`: its loopback
  TLS server is named by `AZURE_AUTHORITY_HOST` in the `Environment` the source is given, and its certificate
  is trusted because the test links its own `SystemCaBundle` in place of the library's. So `HttpPost` needs
  no CA-file argument, and no variable of the process is set.
- **The chain,** with stub sources: order as written; fall-through on `Unavailable`; stop on `Failed`;
  every row of § D6's table, `AZURE_CLIENT_ID` set alone among them (the chain reaches
  `managed_identity`); the error listing every step; `interactive` reached by fall-through logs one INFO
  line naming each unavailable step and its reason before it prompts, and reached as the first step
  logs none.
- **Where the token's tests run.** Four levels, so that none needs a setting a user could reach:
  - **`CatalogToken` alone,** constructed with a callable that returns stub sources (§ D0b): the binding,
    the one refill acquisition, the two lanes, a replaced secret as a changed return value.
  - **ATTACH's token step,** which becomes a function that takes the `CatalogToken`, driven by the C++
    test together with the pool factory's call on the same object: this is where "once, not three times"
    is asserted on the code ATTACH really runs.
  - **SQL tests that run on every PR,** needing no Azure: the renewal's refusals (below).
  - **A real ATTACH** in `test/sql/azure/`, with an azure secret and Azure SQL, skipped without their
    environment as the existing ones are: one case per source.
  - **A renewal that succeeds,** with a stand-in for `az` and no Azure (`azure_renew_token_cli.test`, run by the
    azure lanes through `scripts/ci/azure_stub_cli_test.sh`): the first login takes a token from it and is
    refused by a port nobody listens on, which leaves the catalog holding the token.
- **The binding** (`CatalogToken` alone), each case with the PR that brings it:
  - (PR 5) step 1 gives a token, then turns `Unavailable`: the catalog's next acquisition fails naming
    step 1 and does not return step 2's token;
  - (PR 1b) a bound source whose second token carries another `oid`, or another `tid`: the acquisition
    fails naming the change, the token is not kept, and the next login fails the same way;
  - (PR 1b) the secret replaced with other credentials and the same `oid`: the refresh succeeds;
  - (PR 1b) the callable's one entry comes back under another step name: the refresh fails naming the
    change and the source is not called;
  - (PR 5) the bound step removed from a list of several: the refresh fails naming the change;
  - (PR 1b) ATTACH's token not a JWT: no check, the refresh succeeds;
  - (PR 5) the callable is asked for `Choosing` at every acquisition of an unbound catalog -- a first
    acquisition that fails and a second on the still-unbound catalog are both `Choosing` -- and for
    `Outright` at every bound one, a renewal among them;
  - (PR 2) a token that arrives inside the margin is handed out until a minute before its expiry, and its
    source is asked no more than once in 30 s, also when it hands back the same token every time.
- **`Get`'s table** (`CatalogToken` alone): each row.
  - A refill stuck in its source while the held token has four minutes left (inside the margin, so
    it is the running refill and not row 1 that decides): a login beside it is handed the held token
    at once and connects, eight of them likewise, and the source is reached once.
  - A refresh that fails with four minutes left returns the held token to the login that started it
    and logs one WARNING; logins in the 30 s after that failure are handed the held token and the
    source is not asked.
  - The same failure with thirty seconds left fails the logins, and the pause holds nothing back
    there.
  - A refill started with ninety seconds left and still running at fifty: a login then waits for it
    and no second one starts. When it fails at fifty, the login that started it and the one that
    waited both get the failure, and neither is handed the held token.
  - A principal mismatch or a changed secret is never absorbed.
- **The principal check by claim:** ATTACH's token with an `oid` and a later one without, or with
  another, fails; ATTACH's without and a later one with passes; a non-JWT at ATTACH then a JWT passes;
  a JWT with an `oid` at ATTACH then a token that is not a JWT fails.
- **§ D2 in a chain:** rule 4, and the "not yet" forms of rules 1, 2, 3, 5a and 5b (each until the PR
  that replaces it), make `managed_identity` `Unavailable` in a chain still choosing, the chain reaching
  a stub `cli`; rule 6 ends it; each is an error under `PROVIDER managed_identity`.
- **`lazy_validation`** (PR 1b; ATTACH's token step and `CatalogToken`):
  - a secret that cannot prompt: ATTACH's token step does not reach the source; the first login
    reaches it once and sets the binding; eight first logins together reach it once; a first login
    whose acquisition fails reports its reason and the next one tries again;
  - a chain whose string holds `interactive`, first or after another step: ATTACH's token step
    reaches the source once, as without the option. The predicate is given the secret's chain
    string (`'cli;interactive'`, whose list before PR 5 is `cli` alone), not a list of stubs;
  - (Q23, a SQL test with no stub, in `test/sql/azure/`) a `PROVIDER access_token` secret holding an
    expired JWT, attached with `lazy_validation true`: the ATTACH succeeds, its collation login
    failing in silence, and the first query fails naming the token's expiry. With `catalog false` the
    ATTACH makes no login and reaches no source, and the first query (a raw `mssql_scan`) fails naming
    the token's expiry. The secret is the azure extension's (`require azure`), which only the
    `azure-test` job installs, and the MSSQL-side `ACCESS_TOKEN` cannot stand in: its expiry is
    refused at ATTACH under `lazy_validation` too. So the file runs in that lane, not on a pull
    request, and that lane is manual: `ci.yml`'s `azure-test` runs only on a `workflow_dispatch` with
    `run_build` and `run_azure_tests` checked, never on a pull request or a push to main, so this ATTACH
    has no SQL test that runs unasked. The file is `# group: [azure]`, which the lane selects
    (`unittest "[azure],[fabric]"`), and it has no `require-env`: the expiry is told from the token's
    own `exp` before anything is dialled, so it ATTACHes to a placeholder host and runs in the lane
    whether or not the lane's environment names an Azure SQL endpoint. On every pull request the order
    it shows is the `CatalogToken` case above (a first login
    whose acquisition fails reports its reason and the next one tries again); the ATTACH swallowing
    the collation login's failure is today's `Initialize`, unchanged. The callable is a constructor
    argument no SQL reaches, so the source count and the budget of a source that sleeps are not
    asserted through a real ATTACH: the `CatalogToken` cases above pin them;
  - a renewal before any login is refused by name and does not reach the source; the first login
    after it acquires and sets the binding, and a renewal after that succeeds (Q16).
- **Two catalogs on one secret,** in place of `test_token_cache_isolation`:
  - (ATTACH's token step) each ATTACH reaches the source once (not three times), and the second ATTACH
    reaches it again;
  - (`CatalogToken` alone, two of them over one callable) the source switched to another principal
    between the two: each keeps its own, and each one's refresh is checked against its own; destroying
    one leaves the other's token and binding as they were; after the callable's secret is replaced a new
    one is asked for the new identity while the first still holds the old one's token.
- **The renewal** (PR 1c):
  - (`CatalogToken` alone) an `interactive` catalog whose token is inside the margin with more than a
    minute left: a refill is handed the held token; with the token expired a refill is refused; in both
    the renewal prompts and succeeds, and the next refill takes its token;
  - (`CatalogToken` alone) a renewal whose token expires earlier than the held one: its token is the one
    held afterwards;
  - (`CatalogToken` alone) a renewal whose token is another principal's is refused and the held token
    stays; a renewal that fails or is interrupted leaves it as it was;
  - (`CatalogToken` alone) the two lanes: a refill beside a renewal in progress takes a live held token
    without waiting, and with none leads its own acquisition and is not held up; eight refills beside a
    renewal that fails reach the source once between them; a renewal beside a refill in flight does not
    take the refill's result; both returning a token, the renewal's is held unless the refill's came
    after it and expires later; a second renewal while one runs is refused by name;
  - (SQL, no server) a `context` that is not attached, and one that is not a TYPE mssql catalog, each
    throw by name; under `enable_external_access = false` the function is refused;
  - (SQL, the integration lane's server) a catalog on SQL authentication throws by name;
  - (SQL, Azure) one successful renewal: the STRUCT's fields, and no part of the token in it;
  - (`CatalogToken` alone) a refill that fails after a renewal stored a token: the login that
    started it, and any that waited for it, take the held token and no login fails;
  - (`CatalogToken` alone) ten calls of one statement reach the source once and all return its result,
    one after another on one thread and spread over several; a call of another statement meanwhile is
    refused by name; a call of another statement afterwards renews;
  - (`CatalogToken` alone) a refill's token that does not expire later than the held one is dropped,
    and one that expires later replaces it;
  - (`CatalogToken` alone) a `PROVIDER access_token` secret replaced with a new token of the same
    principal is picked up by a renewal; one of another principal is refused;
  - a token's bytes are zeroed when it is let go: the token is held in a small owned buffer type whose
    wipe is tested on a live buffer, and a hook that sees the bytes before they are released asserts the
    wipe on replacement and on destruction (reading a freed buffer would be undefined, and ASan says so);
  - the refill's refusal names the function; `test/sql/mssql_function_docs.test` covers it, as it does
    every function.
- **The clock:** a source that sleeps past the deadline fails by name; a chain of three slow steps ends
  within one budget, each given the same deadline; with `mssql_connection_timeout = 0` a source is run
  and succeeds; an `interactive` and a `cli` source that outlast the budget still give their token, and
  the step after a slow `cli` gets the whole budget anew, not a remainder; `interactive` stops when
  interrupted; `Connect` is given the setting's value after any acquisition, never a remainder; with
  `mssql_connection_timeout = 3` a source is handed a deadline 10 s out and `Connect` is still given 3,
  and the same at ATTACH with `mssql_attach_validation_timeout = 2`.
- **Retries:** the VM mock's retry statuses then success (above); a mock that accepts and never
  answers costs one attempt's timeout, not the budget, and the next attempt succeeds; a POST is built
  and sent by a function with no retry loop around it, asserted on a counting stub of the request
  function.
- **A fixed token in its last minute** (PR 1b): a `PROVIDER access_token` source whose token has
  thirty seconds left returns it at once, as today, and does not wait for the deadline.
- **A token in its last minute** (PR 2, the VM source and the mock): the mock hands back a token with
  thirty seconds left and then a fresh one, and the source returns the fresh one; handing back the
  short one until the deadline, the source is `Failed` naming the remaining life, and the login does
  not get that token.
- **The binding's log line:** one INFO line at the first acquisition with the step, `oid`, `tid` and
  every step passed over; none at a later acquisition; no part of the token in it.
- **The `cli` step's message** (PR 0): `az` exiting 0 with output that contains `ERROR` fails with a
  message that holds none of that output.
- **One acquisition per catalog:** eight concurrent logins with no usable held token (in its last
  minute, expired or none) reach the source once and all get its token; when that acquisition fails
  all eight report its reason and the source is still reached once; the login after that tries again.
  Eight concurrent logins beside a token inside the margin with more than a minute left reach the
  source once too: one waits for it and seven take the held token.
- **The probe** (PR 5, the real factory, the VM source and the mock server): a mock answering as another
  cloud's service (M3's bodies) makes `managed_identity` unavailable inside a chain after one request,
  with no retry; a mock that takes no connection for more than 1 s, or answers with a retryable status and then a token,
  succeeds for a bound step, built `Outright`, and makes ATTACH's chain, built `Choosing`, move on.
- **The rules of § D1, § D2 and § D4:** plain HTTP refused to a host that is not on the setting's list, to
  a name other than `localhost`; the override taken with a port and with a
  trailing slash, and refused with `https`, a routable host or another link-local one; a mock 302 not followed; Arc's second request sent
  only to the origin of the 401; an Arc key path that is a symbolic link, leaves the directory through
  `..`, has another extension or is too large refused; no secret value in any message.
- **PR 0:** the existing Azure tests unchanged, plus one case per existing source through the interface.
- **SQL tests** in `test/sql/azure/`, skipped without their environment like the existing ones: one per
  endpoint, `mssql_azure_auth_test` and an ATTACH.
- **What no PR test covers:** the real dial to `169.254.169.254`. Every PR test reaches the mock
  through the override, so the fixed address is exercised by the live lane alone.
- **The live lane** (the owner's answer to Q3): the owner's subscription. A script in the repository
  (`az` / bicep), which the owner runs and which tears everything down afterwards, creates a VM with a
  system-assigned and a user-assigned identity, a Container App, an AKS cluster with workload identity
  and an Arc-enabled server, each granted a login on one Azure SQL database. The lane runs on manual
  dispatch, like today's Azure job. The script arrives with PR 2 for the VM, and each later PR adds its
  resource to it. Cloud Shell, an Azure ML compute and a Service Fabric cluster are in it where the
  subscription allows; where it does not, that endpoint ships on its mock and on the SDK's source cited
  by commit (§ Measurements), never on a mock written from recollection.

## PRs

| PR | Contents | Closes |
|---|---|---|
| 0 | § D0: the five existing sources behind `TokenSource`, the factory and the loop; the unreachable `src/tds/auth` path removed (§ D7); `az`'s output out of the `cli` step's message (§ Problem). The shared cache stays. No other change of behaviour | |
| 1a | § D1: the budget, its floor and the interrupt through `AcquireToken`, every call site and the existing sources; `HttpPost`'s deadline | |
| 1b | § D0b: `CatalogToken`, ATTACH acquiring once, one refill acquisition per catalog, the binding of § D6 for a list of one (the step's name and the principal), the first acquisition deferred under `lazy_validation`, the shared cache removed; every document that describes the cache (§ D7) | |
| 1c | § D0c: `mssql_azure_renew_token`, the renewal's lane, the refill's refusal naming it; its documents (§ D7). Same release as PR 1b | |
| 2 | § D1's `HttpGet`, the plain-HTTP rule, retries and the mock server, with their first caller: § D2 whole (every endpoint but the VM's as a "not yet" refusal), § D3 / D4 for the VM endpoint; the live lane's script; the secret's id keys (M1); `PROVIDER managed_identity` | #656, if its reporter is on a VM |
| 3 | App Service, Functions, Container Apps | |
| 4 | § D5: workload identity, with `HttpPost`'s origin (its first user: the authority's port), and `env`'s federated form, which is the same exchange. Where it goes depends on M1. If the azure extension's secret has a provider for it: here, with that provider as its caller, and PR 5 then adds the `workload_identity` step. If not: after PR 5, adding the step and putting it into the default chain, which until then is `env;managed_identity;cli`. Either way its first PR has a caller | |
| 5 | § D6: the chain in the order written, fall-through, the bound step run alone out of a list of several, `managed_identity` as a step with its probe (and `workload_identity` as a step if PR 4 has landed), the factory's and the callable's `mode`; `AZURE.md`'s "Chain Priority"; `DATAMODEL.md`'s acquisition flow | |
| 6 | Azure Arc | #656, if its reporter is on an Arc-enabled server |
| 7 | Cloud Shell and Azure ML (§ D2's rules 5b and 5a): the POST over plain HTTP (§ D1), their sources and mocks. Needs M11 and M12 | |
| 8 | Service Fabric (§ D2's rule 1): the GET to a pinned certificate (§ D1), its source and its TLS mock. Needs M10's second part | |

Each PR updates `AZURE.md` and the CHANGELOG for what it ships, and `DATAMODEL.md` where it changes a
component, a lifetime or the acquisition flow (PR 1b, PR 5).
- **PR 0** changes one message a user can see: the `cli` step's failure on an `az` that exits 0 no
  longer quotes `az`'s output.
- **PR 1a** changes two things: a token request over HTTP (a service principal, the environment's) now
  ends within the token's budget -- the setting, at least 10 s (§ D1) -- where it had a fixed 30 s per
  HTTP phase, and a device-code sign-in can be interrupted. The CLI's and the device code's own requests
  are as they were.
- **PR 1b** absorbs a failed refresh while the held token has more than a minute left (§ D0b), changes
  what § D0b lists as its cost, and holds a catalog to its principal (§ D6): a catalog
  whose `az` is logged in as another account, or whose secret is replaced with another identity, fails by
  name where today it would log new connections in as the other principal. The owner accepted both (Q9,
  Q10). It also moves the first acquisition of a `lazy_validation` ATTACH to the first login, for every
  secret that cannot prompt (§ D0b, Q11, Q13): a wrong client secret is then reported by the first
  query. With the catalog enabled the collation login at ATTACH has tried it once before that,
  silently (Q23), and when that login fails the catalog keeps no collation, code page or snapshot
  state until DETACH, as a lazy ATTACH to an unreachable server does today (§ D0b). And a login beside a token with more than a minute left no longer waits for a refill in
  flight (§ D0b).
- **PR 1c** adds a function and rewords one error message. It is apart from PR 1b so that PR 1b's
  argument stays whole (its waiters are all the same request) and the function's contract is reviewed on
  its own. Between the two, an expired `interactive` catalog comes back only by DETACH and ATTACH, which
  is all `AZURE.md` documents today; they ship in one release.
- **PR 2** has no cache key to change. It needs M1 to M4 and M10 (§ Measurements), and it comes after
  PR 1b, because § D4's rule goes into `CatalogToken` and because PR 1b's `lazy_validation` change is
  what keeps an ATTACH alive beside an identity endpoint that is not ready at boot (Q11). The fix for
  #656 on a VM is therefore behind the cache rework. Not taken here: managed identity on PR 0 and PR 1a
  alone, with the shared cache still in place, which would need the identity in the cache key (the
  earlier revisions' Q4) and § D4's rule deferred.
- **PR 4** makes `CHAIN 'env'` take a federated token where it has no client secret (Q8): a pod that
  fails today with "AZURE_CLIENT_SECRET is not set" then logs in.
- **PR 5** changes behaviour for existing chains: the five things of Q1, which the owner accepted, each
  named in one CHANGELOG entry under Changed.
- **PR 7 and PR 8** each turn a refusal by name into a login on their platform, and change nothing
  elsewhere.

The earlier revisions' PR 1 is split because the budget is a small visible change, the token's home is a
structural one with its own tests, and `HttpGet` has no caller before PR 2.

#656's reporter answered on 2026-11-30: the app runs on "any Windows system inside our domain", and `az
login --identity` with `CHAIN 'cli'` works there today. A machine where `--identity` works is an Azure VM
or an Azure Arc-enabled server, and the answer does not say which; that is asked on the issue. It decides
what closes #656: PR 2 for a VM, PR 6 for Arc. Both are in this release (Q5).

## Questions for the owner

### Answered

The owner answered Q1 to Q11 on #678 on 2026-12-02, Q12 to Q22 on 2026-12-06, with the approval, and
Q23 on 2026-12-09.
Each answer is recorded here and built into the section named.

- **Q1: what PR 5 changes for existing `credential_chain` secrets.** As proposed, all five, with a
  CHANGELOG entry under Changed that names them (§ D6):
  - a written chain runs in the order written (today `cli;env` runs env first);
  - no `CHAIN` runs `env;workload_identity;managed_identity;cli` and falls through (today: env only, and
    its failure is final);
  - an unknown step is refused at ATTACH (today it is ignored beside a known one; `default` is mapped if
    M1 finds it in use);
  - **an unattended job can end at a sign-in prompt.** `CHAIN 'cli;interactive'` runs `cli` alone today
    and its failure is final. With fall-through, an `az` that is installed and not logged in is
    `Unavailable`, so a cron or CI job with no login prints a device code and waits up to 900 s
    where it failed at once with "run az login". The same for `env;interactive` with no client secret;
  - **a chain can change principal.** `CHAIN 'managed_identity;cli'` runs `cli` today, because
    `managed_identity` is ignored. On an Azure VM with an identity it would log in as the VM's identity:
    another principal for an unchanged secret.

  `interactive` reached by fall-through stays allowed, since it is written in the chain, with a log line
  saying which step was unavailable and why.
- **Q2: fall-through.** On `Unavailable` only, by § D6's table.
- **Q3: the live lane.** The owner's subscription; a script in the repository that the owner runs and
  that tears everything down afterwards; manual dispatch (§ Tests).
- **Q4: withdrawn** in the sixth revision. It asked whether the identity joins the cache key. There is no
  shared key now (§ D0b).
- **Q5: every variant, in this release.** Arc is PR 6. Cloud Shell, Azure ML and Service Fabric, which
  the tenth revision only made unavailable inside a chain, get their identity endpoints too, each with
  its mock and, where the subscription allows, a live test (§ D1, § D2, § D3, PR 7, PR 8).
- **Q6: the budget.** As proposed: the token gets `mssql_connection_timeout` of its own with a floor of
  10 s, and the login path is unchanged (§ D1). Q12 is what this left.
- **Q7: a user-assigned identity inside a chain.** As proposed: system-assigned inside a chain, a
  user-assigned one through `PROVIDER managed_identity`, no MSSQL-side parameter (§ D3). Q15 is what
  this leaves.
- **Q8: a federated token under `CHAIN 'env'`.** Folded as well, and the `workload_identity` step stays
  (§ D5, § D6).
- **Q9: one token per catalog.** As proposed (§ D0b).
- **Q10: the binding.** As proposed: a catalog keeps the step and the principal its first acquisition
  found; DETACH and ATTACH to change them (§ D6).
- **Q11: `lazy_validation` and the first token.** A step that cannot prompt (`managed_identity`,
  `workload_identity`, `env`, `cli`) acquires its first token at the first login, which sets the binding
  then; `interactive` keeps acquiring at ATTACH (§ D0b). Q13 is what this left.

- **Q12: the floor at ATTACH.** It holds there: with `mssql_attach_validation_timeout = 2` the token
  has 10 s and the login 2 (§ D1).
- **Q13: which secrets defer under `lazy_validation`.** A chain with `interactive` anywhere in it
  acquires at ATTACH, so `CHAIN 'cli;interactive'` keeps working under the option. `PROVIDER
  service_principal` and `PROVIDER access_token` defer too: one rule, every secret that cannot prompt
  (§ D0b).
- **Q14: the legacy App Service form.** Rule 5a serves both forms; the documents name Azure ML;
  nothing is tested on a legacy App Service host (§ D2).
- **Q15: an id key on a `credential_chain` secret.** Refused at ATTACH by name: ignoring the key would
  log in as another identity than the one written (§ D3).
- **Q16: a renewal before any login.** Refused by name, acquiring nothing; the first login alone sets
  the binding (§ D0b, § D0c).
- **Q17: Service Fabric's certificate.** The pin on `IDENTITY_SERVER_THUMBPRINT`, with the chain and
  host-name checks off; not verification off, which would send the header to whatever answers at that
  address (§ D1).
- **Q18: the pause after an absorbed failure.** A fixed 30 s, no backoff: the held token's remaining
  life bounds the window anyway (§ D0b).
- **Q19: retries.** For the managed-identity endpoints only; a POST to Azure AD is sent once, as today
  (§ D1).
- **Q20: the bound step's name.** Enforced from PR 1b, on a list of one (§ D6).
- **Q21: the budget against the metadata service's documented retry time.** One budget for every
  source, and the note in `AZURE.md` (§ D1).
- **Q22: a token handed back inside its last minute.** Not accepted: retried inside the deadline, then
  a failure by name (§ D4). Narrowed in the fifteenth revision and confirmed by the owner on
  2026-12-09: the rule is the managed-identity sources' alone. A `PROVIDER access_token` secret
  stays accepted until its `exp`, the sources Q19 sends once stay sent once, and `cli` keeps no
  deadline.
- **Asked for with the approval: a login beside a held token.** A login beside a token with more than
  a minute left takes it at once and does not wait for the refill in flight; only a login with less
  than a minute left waits (§ D0b). The thirteenth revision had left this for the owner to weigh.
- **Left as it was, then decided on 2026-12-23:** loopback only for App Service's endpoint until M5
  measured it; now the setting `mssql_azure_identity_hosts` (§ D1).
- **Q23: ATTACH's collation login under `lazy_validation`** (answered 2026-12-09; raised by the design
  review of the fourteenth revision). With the catalog enabled ATTACH reads the database's collation
  through the pool whatever the validation setting says, and drops a login that fails
  (`mssql_catalog.cpp:456, 510-518`), so its collation login is the first pool login and makes the
  first acquisition. **The query stays at ATTACH:** no change to `Initialize` in spec 096. An
  endpoint not ready at boot does not fail the ATTACH; the ATTACH waits out the token's budget (a
  `cli` step has its own limit, § D1), a wrong client secret is tried once in silence
  before the first query reports it, and a collation login that fails leaves the catalog without its
  collation, code page and snapshot state until DETACH (§ D0b). Q16's refusal is
  met only after such a failure, or under `catalog false`. Reading the collation at the catalog's
  first use is a separate change, outside this spec (§ D0b).

### Open

None.

## Revisions

**Twenty-eighth (this one).** The follow-up § D1 had left open: `az` has a limit of 60 s and can be interrupted. A
renewal that succeeds has an SQL test, with a stand-in for `az` (§ Tests).

**Twenty-seventh.** After every PR, the run on real Azure: `measured/final-run.md`.
- Every platform gave a login to Azure SQL but Cloud Shell, which was not tried (M11 stays as read from source).
- Found by it: no certificate could be verified in App Service's sandbox on Windows. Fixed in #1007.

**Twenty-sixth.** With PR 8, what M10 left to it:
- the pinned GET is a function of its own, `HttpPinnedGet` (§ D1);
- Service Fabric's 500 is final, its other busy statuses are retried as App Service's are (§ D1);
- no platform is refused as "not supported yet" any more; rule 4 stays;
- from the review of #1002: an empty `MSI_SECRET` is not Cloud Shell (§ D2); the messages of rule 5a name App Service's
  older endpoint too; a `mssql_azure_identity_hosts` that cannot be read ends a chain, Cloud Shell included (§ D6).

**Twenty-fifth.** With PR 7, what M11 and M12 left to it:
- M11 is read from the libraries' source, by commit; Cloud Shell itself was not asked;
- an Azure ML instance's refusal of a request without an id, and anything but a token from Cloud Shell, pass a chain on (§ D6);
- of an Azure ML refusal only the codes are shown: its text names the workspace and can repeat the secret (§ D4);
- the POST is a function of its own (§ D1).

**Twenty-fourth.** With PR 6, what M8 left to it:
- rule 6c: a process without the agent's variables finds it by its program (§ D2);
- the review of #997: Arc held to loopback (§ D1), a guessed agent passed over for anything but a token
  (§ D2), the Windows directories asked of Windows and no link above the key file (§ D4);
- the key's path is built, not resolved; a key this user may not read is `Unavailable` (§ D4);
- user-assigned identities exist on Arc now and stay refused (§ D3).

**Twenty-third.** With PR 4, what M1 and M6 left to it:
- the default chain is Q1's, `workload_identity` in it (§ D6);
- the authority's refused forms, the tenant's check, which tenant `env` reads in each form, and what a
  refusal adds (§ D5);
- `AZURE_AUTHORITY_HOST` may name the public cloud's authority alone (§ D5, the review of #996);
- the exchange is tested on every pull request without a CA-file argument (§ Tests).

**Twenty-second.** With PR 5, what M1, M7 and M9 left to it:
- PR 5 comes before PR 4, which M1 placed after it (§ PRs);
- `default` in a list, a step written twice, case, blanks and an empty `CHAIN` (§ D6);
- a chain's last step is asked outright, its only one too (§ D6);
- two first logins of a chain can choose different steps: the later one's token is dropped and it takes the
  bound step's (§ D6);
- the probe's 1 s bounds the connect, not the answer; what counts as Azure's answer (§ D6, § Tests);
- inside a chain a configuration that cannot be used ends it, as rules 6 and 6b do (§ D2).

**Twenty-first.** With PR 3: the owner's decision of 2026-12-23 on § D1's open point, the
setting `mssql_azure_identity_hosts` in place of "loopback only" (§ D1, § Tests); App Service's retried
statuses (§ D1).

**Twentieth.** VGSML's texts for #890 and #891 (#886, 2026-12-29), describing the code as
pushed there (f99adc0b, a14f14bc).
- **A login's wait for a running refill is bounded:** the shared budget and one second, then one
  acquisition of its own outside the lane; a pool login's token is stored only if it expires later
  (§ D0b);
- **one statement's renewal outcomes are kept with the statement,** in a `ClientContextState` cleared
  when the query ends, not as the last statement's identity in `CatalogToken` (§ D0c, § Tests);
- **a refill's token replaces the held one only if it expires later;** an equal expiry keeps the held
  one (§ D0c, § Tests);
- § D1 points at what the deadline leaves out (`azure_http.hpp`) and records a limit on the `az` call as
  an open follow-up.

**Nineteenth.** From the review of the eighteenth revision on #886 (one medium, one low).
No design change.
- **The `azure-test` lane is manual,** run by a `workflow_dispatch` alone: § Tests says so, and that
  Q23's ATTACH therefore has no SQL test that runs unasked, only the `CatalogToken` case on pull
  requests;
- Q23's file is `# group: [azure]`, the group the lane selects, with no `require-env`: it attaches to a
  placeholder host, the expiry being told before dialling (§ Tests).

**Eighteenth.** From the design review of the seventeenth revision (roborev job 3360: one
medium, two low). No design change.
- **Q23's SQL test runs in the `azure-test` lane:** its secret needs the azure extension, which no
  pull-request lane installs; on pull requests the same order is the `CatalogToken` case (§ Tests);
- the `catalog false` case is stated on its own: no login at ATTACH, the first query fails (§ Tests);
- `QueryDatabaseCollation`'s call site is cited at `adee0c29`, as the other references are (§ D0b).

**Seventeenth.** From the design review of the sixteenth revision (roborev job 3147:
one medium, three low). No design change.
- **What Q23's decision costs, stated in full:** a collation login that fails at ATTACH leaves the
  catalog without its collation, code page and snapshot state until DETACH, and a `cli` step is not
  bounded there (§ D0b, PR 1b, § Questions);
- **`mode` follows the binding,** not the count: `Choosing` while unbound, a failed first acquisition
  included (§ D0b, § Tests);
- **Q23's test is a SQL one** with an expired `access_token`; its source count and budget are left to
  the `CatalogToken` cases (§ Tests);
- the status paragraph names one current revision.

**Sixteenth.** The owner's answers of 2026-12-09 on #678 to what the fifteenth asked.
No design change; the text states both as decided and § Questions has none open.
- **Q23:** the collation query stays at ATTACH, with no change to `Initialize` in this spec; reading
  it at the catalog's first use is a separate change, outside it (§ D0b, § Questions);
- **Q22's narrowing confirmed:** the retry of a token inside its last minute is the managed-identity
  sources' alone (§ D4, § Questions).

**Fifteenth.** From the design review of the fourteenth revision (roborev job 2876: one
medium, five low; the three earlier reviews it says went unanswered were not read for the thirteenth
and fourteenth).
- **ATTACH's collation login is the first pool login** with the catalog enabled, under
  `lazy_validation` too: the text says so, what it costs, and asks which way it should go (Q23;
  § D0b, § Tests, § PRs). The fourteenth said a lazy ATTACH acquires nothing, which held for its
  token step alone;
- **"can prompt" is read from the secret's chain string,** not from the factory's list, so PR 1b and
  PR 5 defer the same secrets (§ D0b, § Tests);
- **the login that started a refill judges its failure when the refill ends,** like a waiter: no
  token with under a minute left, or an expired one, is handed back (§ D0b, `Get`'s table, § Tests).
  The fourteenth's new rule had left that moment unsaid;
- **Q22's rule is the managed-identity sources' alone;** a fixed `access_token` in its last minute
  is handed out as today and no source retries without a deadline (§ D4, § Tests). Marked derived;
- PR 1b's refusal for a changed step says "the secret changed", with examples the fixed priority
  can produce: before PR 5 the environment cannot move the pick (§ D6);
- `Get`'s tests are a list again, the pause's case after the failure it follows, and the stuck
  refill at four minutes, inside the margin (§ Tests).

**Fourteenth.** The owner approved the thirteenth on #678 on 2026-12-06 and answered Q12
to Q22, each as proposed, so the text states them as decided and § Questions has none open. One
design change, which the owner asked for:
- **a login beside a token with more than a minute left takes it at once** and does not wait for a
  refill in flight; the login that started the refill waits for it, and so does a login whose token
  has less than a minute left (§ D0b, `Get`'s table, § Tests, PR 1b). The thirteenth kept every login
  past the margin waiting, so a stuck `az` held every new connection beside a token that worked.

The owner also confirmed the `cli` step's leak on main (`azure_token.cpp:383-384`).

**Thirteenth.** Two reads of the twelfth revision.

From the owner's read on #678 (2026-12-04):
- **Q11 is worded as it was answered:** four named steps defer under `lazy_validation`. The plain
  providers deferring too is Q13's proposal wherever it is mentioned (§ D0b, § D7, § PRs);
- **a renewal before any login acquires nothing** and is refused by name; the first login alone sets
  the binding (Q16; § D0b, § D0c, § D6, § Tests). With that a renewal is always `Outright`, and the
  twelfth's contradiction between a renewal built `Outright` and one making a first acquisition goes;
- the status line and § Questions agree: PR 0 waits on nothing, PR 1a on Q12;
- **§ D6's `managed_identity` row holds every endpoint:** "no identity here" with none named is
  `Unavailable` in a chain on each platform, once its measurement tells that answer apart (§ D2, § D6);
- with Q8 the `workload_identity` step cannot answer in the default chain; the text says so and no
  longer claims it comes first there (§ D2, § D6);
- a refill's earlier-expiring token is concurrent with the renewal's, not older; the last-attempt
  time is the refill lane's, so a failed renewal does not pause refills (§ D0b, § D0c);
- **Q17 to Q20:** Service Fabric's pin, the 30 s pause, retries for managed-identity requests alone
  and the step's name enforced in PR 1b are questions, each with its reasoning.

From an independent read (code at `b8694d7f`, Microsoft's pages under § Sources):
- **retries** cover the statuses Microsoft documents and a request with no answer, each attempt with a
  timeout of its own; the budget not holding the documented 70 s is Q21 (§ D1, M3);
- **a token handed back inside its last minute** is retried, not used (§ D4, Q22); a renewal on a
  managed identity returns the same token, and the text says so (§ D0c);
- **every binding is logged,** with the step, the principal and the steps passed over (§ D6);
- **a measurement is a resource's answer or the SDK's source by commit,** never recollection
  (§ Measurements, § D2, § Tests);
- `CreateFedAuth` is unreachable, not "looks" so, and its three users go in PR 0 (§ Problem, § D7);
- the `cli` step can print a token today (`azure_token.cpp:383-384`); PR 0 stops it (§ Problem, § D4);
- smaller: the federated token file's size cap; the sovereign-cloud scope stated; Arc's Windows
  group, its key checked on the open handle, and two more things for M8; identity bindings and the
  migration sidecar for M6; what the wipe covers; the `Environment` and the one variable a user can
  set; `expires_at` after a later refill; the cache key's lines.

Not taken from that read, and left for the owner to weigh: a wider rule than loopback for App
Service's endpoint before M5 has measured it (§ D1 keeps "the platform's PR brings the measurement");
and letting logins beside a token with more than a minute left take it at once instead of waiting for
the one acquisition in flight (§ D0b keeps the twelfth's rule; a stuck `az` then holds them).

**Twelfth.** The owner's answers of 2026-12-02 on #678, to Q1 to Q3 and Q5 to Q11. Seven
confirm what was proposed (Q1, Q2, Q6, Q7, Q9, Q10, and Q3 names the subscription); three change the
design:
- **Q5: Cloud Shell, Azure ML and Service Fabric get their endpoints.** § D2's rule 1 and a split rule 5
  are requests where they were refusals; § D1 gains a POST over plain HTTP and a GET to a pinned
  certificate; § D3 says which ids each takes; M10 grows and M11, M12 are new; PR 7 and PR 8. What each
  platform sets and takes is from recollection until measured;
- **Q8: `CHAIN 'env'` takes a federated token** where no client secret is set, through the
  workload-identity exchange (§ D5, § D6's table, PR 4);
- **Q11: under `lazy_validation` the first acquisition is the first login's,** for the four steps the
  answer names (the twelfth's text said "a secret that cannot prompt", which was wider than the answer:
  see the thirteenth); the binding is set by a catalog's first acquisition (§ D0b, § D0c, § D6,
  PR 1b).

Also: `interactive` reached by fall-through logs how it got there (§ D6); the live lane's script (§ Tests);
§ Questions records the answers and opens Q12 to Q15, which the answers raised.

**Eleventh.** From the design review of the tenth revision (roborev job 2804: one medium,
twelve low). The owner's answers of 2026-12-02 on #678 are not in it; they are the next revision.
- **a renewal's token always replaces the held one,** and a refill's unless it expires earlier. The
  tenth's "later expiry kept, whenever stored" could discard a renewal's token and report success
  (§ D0c);
- **the last-attempt time is `CatalogToken`'s** and moves at every attempt, so § D4's once-in-30-s rule
  holds when the endpoint hands back the same token; an absorbed failure pauses the asking for 30 s
  (§ D0b);
- PR 1b's binding is stated: the step's name and the principal, both enforced on a list of one; PR 5
  adds the list of several. The binding's tests carry their PR (§ D6, § Tests, § PRs);
- retries are the managed-identity GETs' alone; a POST to Azure AD is sent once, as today (§ D1);
- PR 2's prerequisites are M1 to M4 and M10, PR 1b (so Q9 and Q10) and Q11 (§ PRs);
- the floor reaches PR 1a's visible change, the clock's tests and ATTACH's budget (§ D1, § Tests, Q6);
- rule 6's test is three cases on § D2's function, and rows 6 and 7 carry the override's exception
  (§ D2, § Tests);
- the places that still refused a refill at the margin follow `Get`'s table (§ D0c, § Tests);
- a JWT at ATTACH and then a token that is not one fails (§ D6, § Tests);
- the loopback TLS test's certificate authority is an argument of the internal `HttpPost` (§ Tests);
- #656 closes with PR 2 or PR 6, not PR 3 (§ PRs); Q1 counts five; § D7's document references are at
  `c2eb4fc0`, with `DATAMODEL.md:195`.

**Tenth.** From an independent read of the ninth revision, which found every code claim it
checked correct and nothing above medium:
- "one statement renews a catalog once" could not work by waiting for a call in flight: on one thread
  the first call is over before the second starts. The renewal takes the statement's identity and
  `CatalogToken` keeps the last renewal's outcome (§ D0c);
- a platform this spec does not support is `Unavailable` inside a chain still choosing, so the default
  chain reaches `cli` on Cloud Shell, Azure ML, Service Fabric and an unsupported Arc (§ D2, § D6, Q2);
- `Get` is a table over the held token's remaining life, and a failed refresh no longer fails a login
  beside a token with more than a minute left (§ D0b);
- Q1 names two more changes for existing chains: an unattended job ending at a sign-in prompt, and a
  chain changing principal;
- the token's budget has a floor of 10 s (§ D1, Q6);
- smaller: the principal check by claim; the later expiry kept whatever the order; `CatalogToken`
  shared-owned across a DETACH; a `cli` refill's missing bound stated; the zeroing test on a live
  buffer; the PR that adds the `workload_identity` step and `HttpPost`'s origin; rule 6 beside the
  pod-identity override; an empty variable; the Makefile target that goes with the cache's test.

**Ninth.** From the owner's reviews of the sixth, seventh and eighth revisions on #678
(2026-11-29 and 11-30), which the seventh and eighth revisions answered roborev without reading:
- **§ D2 rule 6:** in an AKS workload-identity pod, `managed_identity` named outright fell to the VM
  endpoint and got the node's identity, silently, and the binding held it. It is refused by name;
- `CatalogToken` wipes a token when it replaces it and when it is destroyed (§ D0b);
- `lazy_validation` against an identity endpoint not ready at boot is stated, kept, and put to the owner
  as Q11;
- `HttpPost` takes an origin, so the authority's port is used (§ D1, § D5);
- the header is under `src/include/azure/` (§ D0);
- a refill that fails looks at the held token again before it reports the failure (§ D0b);
- the kept token carries its own margin and last-asked time; the STRUCT's `expires_at` is the held
  token's (§ D0b, § D0c);
- a reachable `CreateFedAuth` path gets the refill's lane and does not prompt (§ D7);
- one statement renews a catalog once, whatever its row count and thread count (§ D0c);
- a `PROVIDER access_token` secret is not refused by a renewal, which picks up a replaced token (§ D0c).

Also: #656's reporter's answer and what it leaves open (§ PRs, Q5); the functions table and the history
lists that #703 and #704 moved out of `CLAUDE.md` (§ D7).

**Eighth.** From the design review of the seventh revision (roborev job 2756), every finding
of which was about the renewal:
- the renewal has a section (§ D0c) and a PR (1c) of its own, after PR 1b and in the same release;
- a renewal and a refill never share a result: two lanes, at most one acquisition in each; a refill never
  waits for a person, a renewal never takes a refill's refusal; the mutex guards state, not an
  acquisition (§ D0b, § D0c);
- its contract is stated: a STRUCT of step, `oid`, tenant and expiry; failures and refusals throw;
  VOLATILE and fallible; refused without external access; a budget and an interrupt (§ D0c, § D1);
- the refill's refusal names the function (§ D0c, § D6);
- the documents PR 1b and PR 1c rewrite are listed, with the rule that finds the rest (§ D7);
- the refusals are SQL tests that run on every PR (§ Tests);
- the factory's `mode` arrives in PR 5 and the callable carries it; the probe's test moved to where the
  probe is (§ D0, § D0b, § Tests).

**Seventh.** From the design review of the rework (roborev job 2747), which found no way left
for one catalog to be handed another's token:
- the shared cache did a third thing, renewing every catalog on a secret from any acquisition with a
  context; it is listed as a cost and replaced by `mssql_azure_renew_token(context)`, with the rule for a
  pool refill that meets a renewal (§ Problem, § D0b, Q9);
- `CatalogToken` is constructed with the callable that yields its list, which is the tests' seam, and
  holds what § D4's nearly-expired rule and a waiter need; the tests say at which level each runs (§ D0b,
  § D4, § Tests);
- PR 1b updates `DATAMODEL.md` and `docs/architecture.md` (§ D7, § PRs);
- smaller: `OutsideBudget()` tells the loop which sources are exempt; the factory's `mode` builds a bound
  step without the probe; fields arrive in the PR that reads them; PR 5's questions; a duplicated
  sentence.

**Sixth: a rework.** The design review of the fifth revision (roborev job 2745) found, again,
a way for one catalog to be handed a token another catalog's acquisition produced, and a waiter rule that
could not tell a provider's refusal from one caller's. Every review since the second had found a hole of
that kind. They share a cause: one cache for every catalog on a secret. So:
- the token is held per catalog, in `CatalogToken`; the process-wide cache and its key go (§ D0b, § D7);
- the binding is the step and the principal, with no identity and no key; it has one place to be checked,
  because every token a catalog is handed is its own (§ D6);
- waiters are one catalog's pool refills, all the same request, so they take whatever the one acquisition
  got; the rules for what a waiter may share and how long it waits go (§ D0b);
- the secret is read at every acquisition, as today, so a rotated secret needs no DETACH (§ D0b);
- Q4 is withdrawn; Q9 is the per-catalog token and its cost, Q10 the binding (§ Questions);
- PR 1b is `CatalogToken` and is user-visible; PR 2 depends on no question (§ PRs).

From job 2745, apart from the rework:
- the caller's budget and a source's deadline are two types, so a chain takes one budget (§ D0, § D1);
- the device code's HTTP calls keep today's 30 s (§ D1);
- workload identity's PR is placed by M1; M6 and Q3 follow it (§ PRs, § Measurements).

**Fifth.** From the design review of the fourth revision (roborev job 2741):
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
