---
title: Azure AD / Entra ID
sidebar_position: 2
---

# Azure AD Authentication for MSSQL Extension

Connect to Azure SQL Database and Microsoft Fabric using Azure Active Directory authentication.

## Table of Contents

- [Quick Start](#quick-start)
- [Authentication Methods](#authentication-methods)
  - [Service Principal](#1-service-principal-recommended-for-automation)
  - [Azure CLI](#2-azure-cli-recommended-for-development)
  - [Environment Variables](#3-environment-variables-for-cicd)
  - [Interactive (Device Code)](#4-interactive-device-code-flow)
  - [Manual Access Token](#5-manual-access-token)
  - [Reusable Access Token](#6-reusable-access-token-via-azure-secret)
  - [Managed Identity](#7-managed-identity-azure-vm-app-service-functions-container-apps)
- [Connection Examples](#connection-examples)
- [Using MSSQL Secrets](#using-mssql-secrets)
- [Troubleshooting](#troubleshooting)
- [Microsoft Fabric](#microsoft-fabric)
- [Reference](#reference)

---

## Quick Start

```sql
-- 1. Install and load required extensions
INSTALL azure;
LOAD azure;
INSTALL mssql FROM community;
LOAD mssql;

-- 2. Create Azure secret (service principal example)
CREATE SECRET my_azure (
    TYPE azure,
    PROVIDER service_principal,
    TENANT_ID 'your-tenant-id',
    CLIENT_ID 'your-client-id',
    CLIENT_SECRET 'your-client-secret'
);

-- 3. Connect to Azure SQL Database
ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS azuredb (
    TYPE mssql,
    AZURE_SECRET 'my_azure'
);

-- 4. Query data
SELECT * FROM azuredb.dbo.customers LIMIT 10;
```

---

## Authentication Methods

### 1. Service Principal (Recommended for Automation)

Best for CI/CD pipelines, scheduled jobs, and server applications.

```sql
CREATE SECRET azure_sp (
    TYPE azure,
    PROVIDER service_principal,
    TENANT_ID 'your-tenant-id',
    CLIENT_ID 'your-client-id',
    CLIENT_SECRET 'your-client-secret'
);

ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS db (
    TYPE mssql,
    AZURE_SECRET 'azure_sp'
);
```

**Azure Setup Required:**

1. Register an application in Azure AD (Entra ID)
2. Create a client secret for the application
3. Grant database access:
   ```sql
   -- Run in Azure SQL Database
   CREATE USER [your-app-name] FROM EXTERNAL PROVIDER;
   ALTER ROLE db_datareader ADD MEMBER [your-app-name];
   ALTER ROLE db_datawriter ADD MEMBER [your-app-name];
   ```

### 2. Azure CLI (Recommended for Development)

Uses your existing `az login` credentials.

```sql
CREATE SECRET azure_cli (
    TYPE azure,
    PROVIDER credential_chain,
    CHAIN 'cli'
);

ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS db (
    TYPE mssql,
    AZURE_SECRET 'azure_cli'
);
```

**Prerequisites:**

```bash
az login
az account set --subscription "Your Subscription Name"
```

`az` is looked up on the `PATH` of the process DuckDB runs in. On Windows it is started from the Windows system
directory, so an `az.cmd` in the current directory is not run, and relative paths in `PATH` and in the variables `az`
reads, such as `AZURE_CONFIG_DIR`, are not relative to the current directory.

### 3. Environment Variables (For CI/CD)

Uses Azure SDK standard environment variables—compatible with GitHub Actions, Azure DevOps, and all Azure SDKs.

```bash
# Set environment variables
export AZURE_TENANT_ID="your-tenant-id"
export AZURE_CLIENT_ID="your-client-id"
export AZURE_CLIENT_SECRET="your-client-secret"
```

```sql
CREATE SECRET azure_env (
    TYPE azure,
    PROVIDER credential_chain,
    CHAIN 'env'
);

ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS db (
    TYPE mssql,
    AZURE_SECRET 'azure_env'
);
```

### 4. Interactive (Device Code Flow)

Best for interactive sessions, MFA-enabled accounts, and personal accounts.

```sql
CREATE SECRET azure_interactive (
    TYPE azure,
    PROVIDER credential_chain,
    CHAIN 'interactive'
);

ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS db (
    TYPE mssql,
    AZURE_SECRET 'azure_interactive'
);
-- Output: To sign in, use a web browser to open https://microsoft.com/devicelogin
--         and enter the code ABCD1234 to authenticate.
```

**Example Session:**

```text
D> ATTACH 'Server=xyz.datawarehouse.fabric.microsoft.com;Database=my_warehouse' AS wh (
       TYPE mssql, AZURE_SECRET 'azure_interactive'
   );
To sign in, use a web browser to open https://microsoft.com/devicelogin
and enter the code LYBT74YQB to authenticate.
100% ▕████████████████████████████████████▏ (00:00:20.85 elapsed)

D> SHOW ALL TABLES;
┌──────────┬─────────┬────────────┬──────────────────┐
│ database │ schema  │    name    │   column_names   │
├──────────┼─────────┼────────────┼──────────────────┤
│ wh       │ dbo     │ Date       │ [DateID, Date..] │
│ wh       │ dbo     │ Geography  │ [GeographyID..]  │
│ wh       │ dbo     │ Trip       │ [DateID, Medal.] │
└──────────┴─────────┴────────────┴──────────────────┘
```

### 5. Manual Access Token

For external token management or pre-obtained tokens.

```sql
-- Direct token in ATTACH
ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS db (
    TYPE mssql,
    ACCESS_TOKEN 'eyJ0eXAiOi...your-jwt-token'
);
```

**Get a token:**

```bash
az account get-access-token --resource https://database.windows.net/ --query accessToken -o tsv
```

**Token Requirements:**
- Audience must be `https://database.windows.net/`
- Token must not be expired (validated with 5-minute margin)

### 6. Reusable Access Token (via Azure Secret)

Store a pre-obtained token in an Azure secret and reuse it across multiple connections.

```sql
-- Create Azure secret with pre-provided token
CREATE SECRET my_token (
    TYPE azure,
    PROVIDER access_token,
    ACCESS_TOKEN 'eyJ0eXAiOi...your-jwt-token'
);

-- Reuse the same token for multiple databases
ATTACH 'Server=server1.database.windows.net;Database=db1' AS db1 (
    TYPE mssql,
    AZURE_SECRET 'my_token'
);
ATTACH 'Server=server2.database.windows.net;Database=db2' AS db2 (
    TYPE mssql,
    AZURE_SECRET 'my_token'
);
```

You can also combine it with an MSSQL secret:

```sql
CREATE SECRET my_token (
    TYPE azure,
    PROVIDER access_token,
    ACCESS_TOKEN 'eyJ0eXAiOi...your-jwt-token'
);

CREATE SECRET azure_sql_conn (
    TYPE mssql,
    HOST 'myserver.database.windows.net',
    DATABASE 'mydb',
    AZURE_SECRET 'my_token'
);

ATTACH '' AS mydb (TYPE mssql, SECRET azure_sql_conn);
```

**When to use this over direct ACCESS_TOKEN:**
- You need to connect to multiple servers/databases with the same token
- You want to manage the token separately from connection details

### 7. Managed Identity (Azure VM, App Service, Functions, Container Apps)

On a virtual machine in Azure, or in an App Service, Functions or Container Apps app, the machine's or the app's own
identity signs in: no password, no client secret, no `az login`. The token comes from the platform's identity endpoint.
The same secret works on all of them, and on a server outside Azure that is connected by [Azure Arc](https://learn.microsoft.com/en-us/azure/azure-arc/servers/managed-identity-authentication).

```sql
INSTALL azure;
LOAD azure;   -- needed: DuckDB does not load it by itself for this provider

CREATE SECRET azure_vm (
    TYPE azure,
    PROVIDER managed_identity
);

ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS db (
    TYPE mssql,
    AZURE_SECRET 'azure_vm'
);
```

**Which identity.** With no id the platform decides. On a virtual machine: the system-assigned identity where there is
one, else the only user-assigned one; with several it refuses and asks for an id. In an app: the system-assigned
identity alone, so a user-assigned one always has to be named. On an Arc-enabled server only the server's own
identity is supported, and an id in the secret is refused. An Azure Machine Learning compute takes `CLIENT_ID` alone;
a compute *instance* gives no token without one. Cloud Shell signs in as its user and takes no id. Service
Fabric takes none either: the application's manifest says which identity it has. Name a user-assigned identity by **one** of these:

```sql
CREATE SECRET azure_vm_user (
    TYPE azure,
    PROVIDER managed_identity,
    CLIENT_ID 'the-identity-client-id'   -- or OBJECT_ID, or RESOURCE_ID
);
```

Two at once, or an empty one, is refused when the catalog is attached. The environment variables
`AZURE_CLIENT_ID` and `DEFAULT_IDENTITY_CLIENT_ID` are not read for a managed identity, and
`azure_tenant_id` has no effect: an identity belongs to one tenant.

**Azure setup:** assign an identity to the machine or the app, then give it a user in the database, by the identity's
name (a system-assigned identity has the machine's or the app's name):

```sql
CREATE USER [my-vm-name] FROM EXTERNAL PROVIDER;
ALTER ROLE db_datareader ADD MEMBER [my-vm-name];
```

**Where it works.** Virtual machines, App Service, Functions, Container Apps, Azure Arc-enabled servers, Azure Machine
Learning computes, Service Fabric and Cloud Shell. Cloud Shell was not tested: its request follows Microsoft's own libraries, and whether
it gives a token for a database is not known. A pod with a
workload identity is refused as well, because the identity that would answer there is the node's: use
`CHAIN 'workload_identity'`. An app with **no** identity
assigned mostly cannot be told from a virtual machine: the metadata service is asked, and where none answers the
ATTACH fails once its time is up. A Service Fabric application with no identity is refused at once, as the pod is. To
sign in as the node on purpose, set `AZURE_POD_IDENTITY_AUTHORITY_HOST=http://169.254.169.254`. In a
`credential_chain` the step `managed_identity` names no identity; see [Chain Priority](#chain-priority).

**On an Azure Arc-enabled server** the agent asks for a proof: it writes a key into a file, and the process has to read it.
On Linux root and the members of the group `himds` can; on Windows an elevated administrator and the members of the group
`Hybrid Agent Extension Applications`. Anyone else gets an error that names the file. Every member of that group can sign
in as the server, so give it to a service, not to a person: on Linux with `SupplementaryGroups=himds` in the systemd unit.
The agent sets its variables for services only; in a login shell it is found by its program. In a `credential_chain` a
process that may not read the key goes on to the next step, and so does one that found the agent by its program and got
no token. The endpoint must be on `localhost`. On Windows the key is not read when a folder above
it is a link, a ProgramData moved by a junction included. No server on Windows was tested.

**The app's endpoint** is named by the platform in `IDENTITY_ENDPOINT` (Azure Machine Learning and Cloud Shell:
`MSI_ENDPOINT`), and the request carries a secret header (not in Cloud Shell) over
plain HTTP. It is sent only to the hosts of the setting `mssql_azure_identity_hosts`: `localhost, 169.254.0.0/16` by
default, which covers what these platforms use. That is the whole link-local range, because on some of them the
address changes from one start to the next. An endpoint elsewhere is refused by name; an administrator can allow it, or
allow less, with `SET GLOBAL`. While the endpoint does not answer, or answers that it is busy or failing (408, 429,
500, 502, 503, 504), the request is repeated for as long as the token may take, 30 s by default.

**Service Fabric's endpoint** is HTTPS and not bound by that setting: the request goes only to a server with the
certificate that the platform names in `IDENTITY_SERVER_THUMBPRINT`. A status 500 is final there: it is the service's
answer to a resource it refuses. The service was measured on a managed cluster with Windows nodes; this extension was not
run on a cluster.

**At boot, on a virtual machine.** The service may not answer for a moment after the machine starts, and it pauses while it is updated. A
request is repeated for as long as the token may take: `mssql_connection_timeout` (30 s by default; at ATTACH
`mssql_attach_validation_timeout`, when set). An update can last 70 seconds: raise the timeout for a job that must
attach through one, or attach with `lazy_validation true`.

**After an identity is replaced** the service can go on handing out the old one's token for a while (seen after four
minutes; how long at most is not known). A catalog attached then keeps to that identity and refuses the next token by
name: DETACH and ATTACH.

---

### 8. Workload Identity (AKS)

A pod whose service account is federated with an identity ([Microsoft Entra Workload ID](https://learn.microsoft.com/en-us/azure/aks/workload-identity-overview))
signs in as that identity. No secret is stored: Kubernetes gives the pod a token in a file, and Azure AD exchanges it.

```sql
CREATE SECRET azure_pod (
    TYPE azure,
    PROVIDER credential_chain,
    CHAIN 'workload_identity'
);

ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS db (
    TYPE mssql,
    AZURE_SECRET 'azure_pod'
);
```

**What the pod needs.** The label `azure.workload.identity/use: "true"` and a service account that names the identity's
client id. The platform then sets `AZURE_FEDERATED_TOKEN_FILE`, `AZURE_CLIENT_ID`, `AZURE_TENANT_ID` and
`AZURE_AUTHORITY_HOST`, which are what is read here. `azure_tenant_id` of the ATTACH or the MSSQL secret wins over
`AZURE_TENANT_ID`. The file is read again for every token, because Kubernetes replaces it.

**In a longer chain.** `CHAIN 'env'` makes the same exchange when `AZURE_CLIENT_SECRET` is not set, so a secret with no
`CHAIN` signs in as the pod too. The Azure SDKs' own environment credential does not do that. With a client secret set,
`env` uses the secret, and takes the tenant from `AZURE_TENANT_ID` alone. With no `CHAIN` the exchange is made by `env`, the
first step, so that is the step `mssql_azure_renew_token` reports in a pod.

**Azure setup:** give the identity a user in the database, by the identity's name, as for a
[managed identity](#7-managed-identity-azure-vm-app-service-functions-container-apps).

**Not supported:** AKS identity bindings (`AZURE_KUBERNETES_TOKEN_PROXY` is set in the pod), and databases outside the
public Azure cloud: the token is always asked for `https://database.windows.net/`, and an `AZURE_AUTHORITY_HOST` other than
`https://login.microsoftonline.com/` is refused, so that the pod's token goes nowhere else.

---

## Connection Examples

### Azure SQL Database

```sql
ATTACH 'Server=myserver.database.windows.net;Database=mydb' AS azuresql (
    TYPE mssql,
    AZURE_SECRET 'my_azure'
);
```

### Microsoft Fabric Data Warehouse

```sql
ATTACH 'Server=xyz.datawarehouse.fabric.microsoft.com;Database=my_warehouse' AS fabric (
    TYPE mssql,
    AZURE_SECRET 'my_azure'
);
```

### Azure SQL Managed Instance

```sql
ATTACH 'Server=myinstance.public.abc123.database.windows.net,3342;Database=mydb' AS mi (
    TYPE mssql,
    AZURE_SECRET 'my_azure'
);
```

---

## Using MSSQL Secrets

You can store connection details and Azure credentials together in an MSSQL secret:

```sql
-- Create Azure secret
CREATE SECRET my_azure (
    TYPE azure,
    PROVIDER service_principal,
    TENANT_ID 'your-tenant-id',
    CLIENT_ID 'your-client-id',
    CLIENT_SECRET 'your-client-secret'
);

-- Create MSSQL secret referencing Azure secret
CREATE SECRET azure_sql_conn (
    TYPE mssql,
    HOST 'myserver.database.windows.net',
    DATABASE 'mydb',
    AZURE_SECRET 'my_azure'
);

-- Attach using just the MSSQL secret
ATTACH '' AS mydb (TYPE mssql, SECRET azure_sql_conn);
```

**With ACCESS_TOKEN:**

```sql
CREATE SECRET mssql_token (
    TYPE mssql,
    HOST 'myserver.database.windows.net',
    DATABASE 'mydb',
    ACCESS_TOKEN 'eyJ0eXAiOi...your-jwt-token'
);

ATTACH '' AS mydb (TYPE mssql, SECRET mssql_token);
```

---

## Troubleshooting

### Common Errors

| Error | Cause | Solution |
|-------|-------|----------|
| `Azure extension required` | Azure extension not loaded | `INSTALL azure; LOAD azure;` |
| `Azure secret 'xyz' not found` | Secret doesn't exist | Check `SELECT * FROM duckdb_secrets();` |
| `AADSTS7000215: Invalid client secret` | Wrong or expired secret | Generate new secret in Azure Portal |
| `AADSTS700016: Application not found` | Wrong client ID | Verify Application (client) ID in Azure AD |
| `Azure CLI is not logged in` | No account is logged in with `az` | Run `az login` |
| `Azure CLI not found` | `az` is not installed, or not on the `PATH` of the process DuckDB runs in | Install it, or fix the `PATH` |
| `Azure CLI error: ... AADSTS...` | `az` is logged in and Azure AD refused the token (for example multi-factor authentication or consent) | Follow the reason; often `az login` with the `--scope` it names |
| `Secret provider "managed_identity" not found for type "azure"` | The azure extension is not loaded, and DuckDB does not load it by itself for this provider | `LOAD azure;` first (`INSTALL azure;` once) |
| `Managed identity (...): no answer: ...` | The address in the message did not answer. `169.254.169.254`: the process does not run on an Azure virtual machine, or a firewall blocks the address. Another one: the app's own identity endpoint | Off Azure use another provider; in an app restart it |
| `Managed identity (...): this machine has no managed identity` | None is assigned to the machine | Assign one in the Azure Portal, under the machine's Identity |
| `Managed identity (...): this app has no system-assigned identity...` | The app has none, or user-assigned ones only | Name a user-assigned identity in the secret: `CLIENT_ID`, `OBJECT_ID` or `RESOURCE_ID` |
| `Managed identity (...): the agent's key file '...' is closed to this process's user...` | An Azure Arc-enabled server: the process may not read the agent's key | Run it as a service with the group the message names, or as root / an elevated administrator |
| `Managed identity (...): ... a compute instance gives no token to a request that names no identity...` | An Azure Machine Learning compute instance | Name a user-assigned identity in the secret by `CLIENT_ID` |
| `Managed identity (...): the server's certificate has the thumbprint '...', not '...'` | On Service Fabric something other than the platform's token service answers, or its certificate was replaced after the process started | Restart the application, so that it gets the new thumbprint |
| `Managed identity: IDENTITY_ENDPOINT` (or `MSI_ENDPOINT`) `is on '...', which the setting mssql_azure_identity_hosts does not allow` | The platform's identity endpoint has another host than those allowed | If the host is the platform's, add it: `SET GLOBAL mssql_azure_identity_hosts = 'localhost, 169.254.0.0/16, <address>'` |
| `Managed identity (...): HTTP 400: Multiple user assigned identities exist...` | Several identities, none named | Name one: `CLIENT_ID`, `OBJECT_ID` or `RESOURCE_ID` |
| `Workload identity: Azure AD error: AADSTS70025...` | The identity has no federated credential, or `AZURE_CLIENT_ID` names no identity | Add a federated credential for the pod's service account to the identity, or correct the client id in the service account's annotation |
| `Workload identity: AZURE_AUTHORITY_HOST names '...'` | The pod is set up for another Azure cloud, or something replaced the variable | Only the public Azure cloud is supported |
| `Workload identity: ... identity bindings...` | The cluster uses AKS identity bindings | Not supported: use a workload identity without them |
| `Connection reset by peer` | Token too large (older versions) | Update to v0.1.11+ |
| `Invalid access token format` | Malformed JWT | Verify token format |
| `Access token audience` | Wrong token audience | Token must be for `https://database.windows.net/` |
| `Access token expired` | Token has expired | Get a fresh token |

### Testing Credentials

Test your Azure credentials without connecting to a database:

```sql
SELECT mssql_azure_auth_test('my_azure_secret');
-- Returns: eyJ0eXAiOi... [1634 chars]

-- For interactive auth, pass tenant_id:
SELECT mssql_azure_auth_test('azure_interactive', 'your-tenant-id');
```

### Which Token Is Used

Each attached catalog holds a token of its own:
- ATTACH acquires it, and the catalog's connections share it
- It is refreshed from 5 minutes before it expires, when a new connection is opened
- Nothing is shared between catalogs: a second ATTACH of the same secret acquires its own
- `mssql_azure_auth_test` acquires a token on every call and keeps none, so with
  `interactive` each call asks for a sign-in, and so does the ATTACH after it

### Certificates

Azure SQL Database, Azure SQL Managed Instance and Fabric Warehouse present
publicly-chained certificates, so the default — the chain checked against the
platform trust store and the subject against the host you connect to — passes
with nothing added, including through the login-time redirect Fabric and the
Redirect connection policy use (the redirected host is the one checked). Two
cases need a word:

- **A private endpoint or an SSH tunnel** reached under a name the certificate
  was not issued for: add `HostNameInCertificate=<the server's public name>`
  (URI `hostnameincertificate`, secret `host_name_in_certificate`).
- **`TrustServerCertificate=yes`** turns verification off and is never needed
  for Azure. See [TLS/SSL Configuration](./index.md#tlsssl-configuration).

Three things about the newer TLS options on Azure:

- **`Encrypt=Strict`** (TDS 8.0) works with Azure SQL Database and a Microsoft
  Fabric warehouse: TLS 1.3, on the gateway and on the server it redirects to
  (tested with Azure AD authentication, December 2026). Managed Instance is
  not yet tested. See [Strict encryption](./index.md#strict-encryption-tds-80).
- **`ServerCertificate`** pins one certificate for every hop, so it fails
  across the login-time redirect (the redirected host presents another
  certificate). It is for servers connected to directly.
- **`TlsKeyExchange=pq`** covers the SQL session only. The token request is a
  separate HTTPS connection to Microsoft's endpoint, which agreed on a
  classical group when measured (December 2026). Azure SQL Database itself
  refused a connection with `pq` then: its gateway accepted none of the
  post-quantum groups. See
  [Post-quantum key exchange](./index.md#post-quantum-key-exchange).

### Token Lifetime and Long-Running Sessions

An Azure AD access token lives **60 minutes**. Two things follow, and the
extension handles both (issue #302):

- **A connection that is already open keeps working.** SQL Server validates
  the token at login only; a live session is never re-authenticated. A catalog
  attached for hours is fine as long as it keeps reusing its pooled
  connections.
- **A *new* connection needs a token that is still valid.** The pool creates
  one whenever a query needs more connections than it has, or after an idle
  connection was closed (`mssql_idle_timeout`). The pool resolves the token
  **when it creates the connection**, not when the catalog was attached: the
  catalog's own token is used while it is good, and past the refresh margin the
  secret is read again and a new token minted, one acquisition at a time for the
  catalog. `service_principal`, `managed_identity`, `cli` and `env` refresh silently. A refresh that
  fails while the held token has more than a minute left does not fail the
  connection: the held token is used, the failure is logged as a WARNING, and the
  secret is asked again after 30 seconds. Every token of a catalog must come from
  the same step and the same principal (`oid`, `tid`) as its first one; a secret
  replaced with another identity, or an `az` logged in as another account, fails
  by name until the catalog is detached and attached again. Each catalog keeps its
  own token: a second ATTACH of the same secret acquires its own, and
  `mssql_azure_auth_test` keeps nothing for a later ATTACH.

  Under `lazy_validation true` a secret that cannot prompt (`service_principal`,
  `managed_identity`, `access_token`, `credential_chain` without `interactive`) acquires no token at
  ATTACH: the catalog's first login does. With the catalog enabled that is
  usually the ATTACH's own collation query, which waits for the token request (up
  to `mssql_connection_timeout`) and whose failure is silent, so a wrong client
  secret is then reported by the first query. A chain that holds `interactive`
  still acquires at ATTACH, since a pooled connection cannot prompt.

How long a token request may take is `mssql_connection_timeout` (at ATTACH
`mssql_attach_validation_timeout`, when set), and at least 10 seconds, so a
timeout lowered for SQL Server does not starve Azure AD. Two are not bounded by
it: `cli`, which waits for `az` for up to 60 seconds and then stops it, and
`interactive`, which waits for the person signing in. Ctrl-C ends either
wait: `az` at once, a sign-in at its next check, within seconds as a rule.
A new connection that finds no usable token and another request for one already
running waits for it for about that long, then makes a request of its own.

Two kinds of secret cannot refresh, and they say so **by name** rather than
timing out — Azure SQL does not answer an expired token with an error, it
drops the connection, so the client has to diagnose expiry itself:

```text
Azure AD access token in secret 'x' expired at 2026-09-10 08:49:00 UTC;
a fixed token cannot be refreshed -- DETACH and ATTACH with a new one

Azure AD token for secret 'x' has expired and its credential chain needs
interactive authentication, which cannot run from a pooled connection;
run mssql_azure_renew_token('db') to sign in again, or DETACH and ATTACH
```

That is `PROVIDER access_token` (a fixed string) and the interactive
device-code chain (nobody is at a terminal inside a query on a worker thread).
For a script that runs longer than an hour against Azure, use
`service_principal` or `cli`.

`SELECT mssql_azure_renew_token('db')` renews the catalog's token now, from its
secret: an interactive catalog signs in again at the prompt and keeps its
connections and its metadata cache. It returns the step, the token's `oid` and
`tenant` and its `expires_at`, never the token, and throws when the renewal
fails. It keeps the catalog's identity: a token of another principal is
refused, as at every refresh. A managed identity's endpoint hands back the token
it holds until that expires, so renewing such a catalog does not replace it.

Before this, an expired token surfaced as
`Failed to acquire connection from pool (timeout)` after the full
`mssql_acquire_timeout`, and only `DETACH` / `ATTACH` fixed it.

---

## Microsoft Fabric

Microsoft Fabric Data Warehouses have some differences from Azure SQL Database:

### What a Warehouse Is, and What Follows

A Fabric Data Warehouse stores its tables as Delta Parquet. Almost every
difference below follows from that one fact, and the extension enforces them
before generating any DDL rather than letting the server reject it.

| Operation | Azure SQL | Microsoft Fabric |
|-----------|-----------|------------------|
| CTAS | BCP | BCP |
| COPY TO | BCP | BCP |
| INSERT / SELECT | Full | Full |

**BCP works on Fabric.** Earlier releases forced CTAS onto an INSERT fallback
and refused `COPY TO` outright; both are gone. Microsoft still labels bcp on
Warehouse a preview, so if you hit a tenant where it is unavailable, the escape
hatch is `SET mssql_ctas_use_bcp = false`.

### No NVARCHAR

There is no UTF-16 type in Parquet, so a warehouse has no `nvarchar` or `nchar`
at all — `CREATE TABLE (v nvarchar(50))` is refused with *"not supported in this
edition of SQL Server"*. Since `nvarchar(max)` is the extension's default for
string columns everywhere else, CTAS and COPY force `VARCHAR` on a Fabric
catalog whatever `mssql_ctas_text_type` says. Nothing is lost: a warehouse
collation is UTF-8, so a `varchar` column holds every character an `nvarchar`
would — counting bytes rather than UTF-16 units.

`MSSQL_NVARCHAR(n)` is refused with an error naming `MSSQL_VARCHAR(n)` as the
alternative.

`varchar(max)` **is** supported (16 MB), contrary to older guidance.

### Two collations, both UTF-8

A warehouse accepts only `Latin1_General_100_BIN2_UTF8` (the default) and
`Latin1_General_100_CI_AS_KS_WS_SC_UTF8`, and the choice is fixed when the
warehouse is created. The extension emits no `COLLATE` clause for a permanent
table — inheriting the warehouse's own is right. `CREATE TABLE` naming any other
collation in `MSSQL_VARCHAR(n, 'collation')` is refused before the DDL is built. A CTAS or a
creating `COPY` takes what the warehouse can hold: an `nvarchar(n)` or a code page's
`varchar(n)` from a SQL Server source becomes `varchar(3n)` in its collation.

Because every string column on a warehouse is a UTF-8 `varchar`, BCP sends UTF-8
bytes there rather than transcoding to UTF-16, which halves the wire for
ASCII-ish data.

### No indexes, no page compression

`CREATE TABLE ... WITH (table_kind = ...)`, `clustered_index` and
`data_compression` are all refused on a Fabric catalog: Delta Parquet has no
indexes, and carries its own compression. A warehouse is already columnar.

### Types with no warehouse equivalent

Beyond `nvarchar`/`nchar`: `datetimeoffset`, `datetime`, `smalldatetime`,
`money`, `smallmoney`, `tinyint`, `text`, `ntext`, `image`, `xml`, `geometry`
and `geography`. Note `datetimeoffset` in particular — the extension maps
DuckDB's `TIMESTAMP WITH TIME ZONE` onto it, so such a column cannot be created
on a warehouse.

### Temp tables

A `#temp` table works on a warehouse but **not** as a BCP target: the load fails
inside Fabric with an I/O error against a parquet file. Load into a permanent
table instead. Note also that a temp table lives in tempdb and does not inherit
the warehouse's UTF-8 collation, so the extension names it explicitly on any
temp target it creates.

### Performance Tips for Fabric

1. Size your string columns — `MSSQL_VARCHAR(n)`, or `mssql_default_string_length`
2. Break large loads into smaller batches
3. Keep `mssql_copy_tablock` in mind for large single-writer loads

---

## Reference

### Supported Azure Services

| Service | Connection Format | BCP Support |
|---------|-------------------|-------------|
| Azure SQL Database | `name.database.windows.net` | ✅ Full |
| Azure SQL Managed Instance | `name.public.xyz.database.windows.net,3342` | ✅ Full |
| Microsoft Fabric DW | `xyz.datawarehouse.fabric.microsoft.com` | ✅ Full (preview upstream) |
| Azure Synapse Serverless | `name-ondemand.sql.azuresynapse.net` | ⚠️ Limited |

### Chain Priority

The steps of a `CHAIN` are tried **in the order written**, from left to right:

| Step | Passed over when | Ends the chain with an error when |
|---|---|---|
| `env` | neither `AZURE_CLIENT_SECRET` nor `AZURE_FEDERATED_TOKEN_FILE` is set | one is set and the tenant or the client id is missing, or Azure AD refuses them |
| `workload_identity` | `AZURE_FEDERATED_TOKEN_FILE` is not set | the file cannot be read, the tenant or the client id is missing, or Azure AD refuses them |
| `managed_identity` | nothing answers at the metadata address, or not Azure's service, or it is busy at that moment; the machine or the app has no identity; on an Azure Arc-enabled server, the process may not read the agent's key; an Azure Machine Learning compute instance; Cloud Shell refuses or does not answer. As the last step a service that does not answer is asked again for as long as the login may wait | an app's own endpoint, Azure Arc's agent or an Azure Machine Learning compute's endpoint keeps failing, the machine has several identities and none of its own, or this is a pod with a workload identity |
| `cli` | `az` is not installed or not logged in | `az` is logged in and the token is refused, an expired login (`AADSTS...`) too |
| `interactive` | never | the sign-in is refused, expires or is interrupted |

- **No `CHAIN`, or `CHAIN 'default'`,** is `env;workload_identity;managed_identity;cli`. It never
  prompts.
- **A step that had something to try and was refused ends the chain.** Going on would sign in as someone else than the
  configuration says. The error lists every step that was tried, with its reason.
- **The catalog keeps to the step that answered first.** Later tokens come from that step alone: when it stops
  answering, new connections fail by name and do not become another identity. An INFO line in DuckDB's log
  (`CALL enable_logging(level = 'info')`) says which step and identity a catalog got, and why the others were passed over.
- **`interactive` after another step can surprise an unattended job.** With `CHAIN 'cli;interactive'` a job on a
  machine where `az` is not logged in waits at a device code, up to 15 minutes. Leave `interactive` out there. A login
  that has expired ends the chain instead.
- **A service should name its provider** (`managed_identity`, `service_principal`) and not rely on the default chain:
  on a virtual machine whose metadata service is busy or does not answer at that moment the chain goes on to `cli`,
  and the catalog keeps to it.
- **`managed_identity` in a chain** names no identity: it is the system-assigned one, or, on a virtual machine that
  has none, its only user-assigned one. To name one, use `PROVIDER managed_identity`.
- Any other step, and a name not in lower case, is refused at ATTACH.

### Token Sizes

| Method | Token Size | UTF-16LE Size | TDS Packets |
|--------|-----------|---------------|-------------|
| Service Principal | ~1632 chars | ~3264 bytes | 1 |
| Azure CLI | ~2091 chars | ~4182 bytes | 2 |
| Interactive | ~2000+ chars | ~4000+ bytes | 1-2 |

### Security Best Practices

1. **Never commit secrets to source control**
2. **Use service principals for production** (not interactive auth)
3. **Rotate secrets every 90 days**
4. **Grant least privilege** database permissions
5. **Enable Azure AD audit logs**

### See Also

- [DuckDB Azure Extension](https://duckdb.org/docs/extensions/azure)
- [Azure AD Authentication for Azure SQL](https://docs.microsoft.com/azure/azure-sql/database/authentication-aad-overview)
- [Microsoft Fabric Documentation](https://docs.microsoft.com/fabric/)
