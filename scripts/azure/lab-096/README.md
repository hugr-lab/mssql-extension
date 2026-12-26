# Spec 096's Azure lab

The platforms whose managed or workload identity the extension takes tokens from (spec 096), in one resource group of
the owner's subscription, brought up only for as long as a check needs them. `lab.sh` makes, starts, stops and deletes
each one, and runs a probe on it: the identity variables the platform gives a process, its endpoint's answers (status,
headers, body -- never the token's text), and an ATTACH to the lab's Azure SQL database with that token through the
extension. The answers are the measurements spec 096 asks for (M1 - M12); a report goes to `measured/` by hand.

## Access (the owner did this once)

- The resource providers the lab uses are registered on the subscription (that needs the subscription, not the group).
- Resource group `rg-mssql-096-lab` (North Europe), a budget of 20 USD a month on it with alerts to the owner.
- You are a guest of the tenant with **Owner on that resource group** (nothing else), and a member of the Entra group
  `mssql-096-sql-admins`, the lab SQL server's Entra admin.
- Accept the invitation (its e-mail), then: `az login --tenant <tenant id>` (the owner sends it), and in the portal
  switch to that directory.

## Setup

```bash
cd scripts/azure/lab-096
cp lab.env.example lab.env          # the subscription's name; the rest has defaults
./lab.sh check                      # what is missing on this machine or for your account, one line each
```

Needs `az` (2.6x or newer, logged in), `python3`, `zip`, `openssl`, `gh` (for `artifacts`), and a DuckDB CLI with
the extension -- a local build (`build/release/duckdb`) or `LAB_DUCKDB` -- for `sql` / `grant`, which every `up` runs
(each identity gets its database user there).

## Checking a pull request yourself

From a branch whose CI built it, to the answer of every identity a VM can have:

```bash
./lab.sh check
./lab.sh artifacts pr 890               # its newest Linux build; it says so if that is not the PR's head
./lab.sh up vm                          # made if it is not there; a run starts it
./lab.sh matrix vm                      # the probe under each VM_IDENTITY, a table of the answers, the VM stopped
./lab.sh run vm --sql sql/managed-identity-object-id.sql --stop    # the extension takes the token itself
./lab.sh reports vm                     # the reports kept; ./lab.sh report <name> prints one
./lab.sh down vm                        # done: the VM and its disk deleted (stopped, the disk still costs)
```

`sql/` has a file for each way to name the identity in a secret (none, `client_id`, `object_id`, `resource_id`) and the
chain's step; copy one for a case of your own. They need a build that has the provider (spec 096's PR 2, the chain's
PR 5); before it the extension refuses the secret by name, and the report shows that.

A Windows build exists only for a CI run started by hand: `gh workflow run CI --ref <branch> -f run_windows_build=true`,
then `./lab.sh artifacts pr <N> windows` once it is done. Another run by hand on the same branch cancels it; on main,
any merge does.

**Two people at once.** One lab: `VM_IDENTITY` changes the VM for everybody, `stop` takes it away, and `stop` removes
the SQL firewall rules of everybody's address (the next command adds yours again). Say so before a `matrix`; runs on
different components do not touch each other.

## Use

```bash
./lab.sh up vm containerapp         # create (the base -- storage, an identity, the SQL database -- on first use)
./lab.sh artifacts <ci-run-id> linux    # the extension and the CLI a CI run built (windows: a run with the Windows jobs)
./lab.sh run vm                     # the probe on the VM; the report is printed and kept in the storage account
./lab.sh run aks --sql mine.sql     # your own SQL instead of the token's ATTACH: {EXTENSION}, {SQL_SERVER},
                                    # {SQL_DATABASE}, {UAMI_CLIENT_ID}, {UAMI_OBJECT_ID}, {UAMI_RESOURCE_ID} replaced
./lab.sh stop vm containerapp       # back to what costs nothing but disks (about 2.4 USD a month a VM)
./lab.sh down aks                   # delete
./lab.sh status                     # what exists, its state, this month's spend
```

| component | what | idle (`stop`) | `run` |
|---|---|---|---|
| `vm` | Ubuntu VM, system-assigned + the lab's user-assigned identity; a run adds the second one (below) | deallocated | run-command |
| `vm-windows` | Windows Server 2022 (Core, small disk), the same identities: `probe.ps1` and the extension's Windows build | deallocated | run-command |
| `arc` | an Ubuntu VM made an Arc-enabled server (Microsoft's evaluation path: the metadata service blocked after onboarding) | deallocated | run-command |
| `containerapp` | a Container Apps job (manual trigger), both identities | nothing runs | a job execution |
| `aks` | AKS, one node, OIDC issuer, workload identity: the lab identity federated with a service account | **deleted** (a cluster costs while it exists) | a Kubernetes job |
| `appservice` | a Linux web app (F1), both identities; its startup runs the probe | stopped | restarted with the probe's settings |
| `functions` | a Linux function app (Flex Consumption, Python), both identities | nothing runs | its HTTP function |
| `functions-windows` | a Windows function app (Consumption, PowerShell): App Service on Windows | nothing runs | its HTTP function |
| `ml` | an Azure ML workspace, a compute cluster (0..1) and a compute instance, both identities | **the instance deleted** (stopped, it still bills its disk, address and load balancer), the cluster at 0 | a command job (`ML_TARGET=instance` for the instance, made again if needed) |
| `servicefabric` | a Service Fabric managed cluster (Basic, 3 nodes) | **deleted** | see below |
| `cloudshell` | nothing: your own Cloud Shell | -- | prints what to paste there, then waits for its report |

**Which identities a VM has for a run** (measurement M2): `VM_IDENTITY=all|user|user1|none ./lab.sh run vm` (or
`vm-windows`) -- the system-assigned one and the lab's two user-assigned ones (the default), the two alone, one of them,
or none. A run sets what it asks for and leaves it; the next one sets its own. The metadata service may answer from its
cache for a while after a change: a token for an identity just removed, or a refusal for one just added, may be that,
so run it again later. A run leaves the VM running: `./lab.sh stop vm-windows` (or `vm`) after the last one.

**An identity made again** (a component deleted and brought back) is a new principal under the old name, so `up` drops
its database user and makes it again; `./lab.sh grant <name> new` does the same by hand, after an `up` or a
`run` that was cut short.

`up all` makes every one; mind the region's vCPU quota (10 in North Europe): AKS, the VMs, ML and Service Fabric
together pass it, so bring them up a few at a time.

**What costs while idle, and where.** A deallocated VM still pays for its disk: about 2.4 USD a month each (Standard SSD
E4, North Europe, 2026-12-23), so `down` the VMs when a check is over and let the next `up` make them again (a few
minutes; the reports stay in the storage account). The storage account and the SQL database (the free offer covers it):
cents a month. AKS and Service Fabric keep their nodes, load balancer and address in groups
of their own (`MC_rg-mssql-096-lab_...`, `SFC_...`) -- **outside this group and its budget**, and out of a guest's
sight -- which is why `stop` deletes them; `status` lists such groups while they exist. App Service's F1 plan is free;
`LAB_APPSERVICE_SKU=B1` bills while the app is stopped.

**What is kept where.** The storage key goes to `az` through its environment, not a command line. The probe and the
artifacts are read through SAS URLs that last two hours (they stay in a job's environment, an app's settings, the
deployment history until then); a run's uploads are deleted once its report is in, or when the run ends without one
(`run cloudshell` waits while you paste). A function app takes the run's values (the probe, the extension and CLI,
the SQL server, where the report goes) from app settings `lab.sh run` writes and removes once the report is in -- a
run cut short, timed out or refused by the function too --, never from the request: its function key starts the
probe this script configured, against the lab's server, and between runs nothing (issue #791). An app deployed before
that reads the request still: `LAB_REDEPLOY=1 ./lab.sh up functions functions-windows` deploys the new code. On
PowerShell 7 the Service Fabric endpoint is not asked: its certificate is pinned only under Windows PowerShell 5.1,
which `launch.cmd` runs. `stop` and `down` remove the SQL firewall rules added for your address (by `sql`, `grant`,
`up`, and `run`, which wakes the database first); `down arc` removes the Arc onboarding role it gave the VM. The probe sends no secret on a command line (a header from a file); its report holds
no token, `IDENTITY_HEADER` or `MSI_SECRET`.

### Regions and sizes (measured on this subscription, 2026-12-14)

- North Europe: everything but these two.
- The SQL server: Germany West Central (`LAB_SQL_LOCATION`). North Europe refused new SQL servers.
- App Service and Functions: Sweden Central (`LAB_APPSERVICE_LOCATION`). The App Service quota is 0 in North Europe and
  Germany West Central.
- VM sizes: the v7 AMD sizes alone are open to this subscription in North Europe (the B-series v2 families have no
  quota): `Standard_F1als_v7` for the Linux VMs, `Standard_D2als_v7` for the Windows VM, AKS and Service
  Fabric.

## What the probe found (2026-12-14, this subscription)

Every platform below gave a token for `https://database.windows.net/`, and on the Linux ones the extension attached
with it (the server named the identity); on Windows (the function app, Service Fabric) the endpoints alone, with no
Windows build of the extension at hand (`lab.sh artifacts <run-id> windows` from a CI run with the Windows jobs). The full reports are in the storage account's `results` container.

| platform | identity variables | endpoint and form | notes |
|---|---|---|---|
| VM (Ubuntu 24.04, Windows Server 2022) | none | IMDS, 2018-02-01, `Metadata: true`; `client_id`, `object_id` or `msi_res_id` for a user-assigned one | its answers for every set of identities: `specs/096-azure-managed-identity/measured/M2.md`, M4.md |
| Container Apps job (Azure Linux image) | `IDENTITY_ENDPOINT`, `IDENTITY_HEADER` | the App Service form: 2019-08-01, `X-IDENTITY-HEADER`, `client_id` | an id not assigned: 400 with a JSON `message`; IMDS refused (connection) |
| App Service, Linux | `IDENTITY_ENDPOINT=http://169.254.129.2:8081/msi/token`, `IDENTITY_HEADER` | the App Service form | **a link-local address, not loopback** |
| Functions, Linux (Flex Consumption) | `IDENTITY_ENDPOINT=http://169.254.255.2:8081/msi/token` | the App Service form | link-local too |
| Functions, Windows (Consumption: App Service on Windows) | `IDENTITY_ENDPOINT=http://127.0.0.1:41376/msi/token/` | the App Service form | loopback, a trailing slash; IMDS forbidden by the sandbox |
| AKS, workload identity | `AZURE_CLIENT_ID`, `AZURE_TENANT_ID`, `AZURE_FEDERATED_TOKEN_FILE=/var/run/secrets/azure/tokens/azure-identity-token`, `AZURE_AUTHORITY_HOST=https://login.microsoftonline.com/` | the client-assertion exchange, v2.0 endpoint, scope `https://database.windows.net/.default` | the federated token: `aud` `api://AzureADTokenExchange`, an hour; the token's `aud` has no trailing slash. **IMDS answers a pod with the node's identity**: `workload_identity` must come before `managed_identity` in a chain, or a pod logs in as its node |
| Arc-enabled server | `IDENTITY_ENDPOINT=http://localhost:40342/metadata/identity/oauth2/token`, `IMDS_ENDPOINT=http://localhost:40342` (systemd's environment) | 2020-06-01, `Metadata: true`; a 401 with `Www-Authenticate: Basic realm=/var/opt/azcmagent/tokens/<guid>.key`, then `Authorization: Basic <the file's content>` | the key file: 508 bytes, `-rw-r----- himds himds`, a new one per challenge |
| Azure ML compute cluster | `MSI_ENDPOINT=http://localhost:46809/MSI/token`, `MSI_SECRET` (20 characters) | 2017-09-01, header `secret`; `clientid` for the user-assigned one | IMDS: 400 |
| Azure ML compute instance | `MSI_ENDPOINT=http://127.0.0.1:46808/MSI/auth` (another path), `MSI_SECRET` (32 characters) | as the cluster's | **without `clientid`: 404 "SSO failure, ... click Jupyter/JupyterLab"** -- the instance answers for its user, not its system-assigned identity; with `clientid`: 200 |
| Service Fabric managed cluster (Windows Server 2022) | `IDENTITY_ENDPOINT=https://10.0.0.5:2377/metadata/identity/oauth2/token` (the node's private address, HTTPS), `IDENTITY_HEADER` (2380 characters), `IDENTITY_SERVER_THUMBPRINT`, `IDENTITY_API_VERSION=2024-06-11` | `api-version` from `IDENTITY_API_VERSION` (not the documented `2019-07-01-preview`), header `secret`, the endpoint's certificate pinned by the thumbprint | `expires_on` a JSON number (the App Service form gives a string); the token service set up in 15 minutes by the first application with an identity |

**The extension did not verify Azure SQL's certificate in the `azure-cli` image** (Container Apps, AKS): its trust store
on Linux was OpenSSL's `/etc/ssl` -- `cert.pem` or hashed links -- which that image lacks; its bundle is
`/etc/ssl/certs/ca-certificates.crt`. With `SSL_CERT_FILE` set to it the ATTACH passed. Fixed with this lab
(`tds/tls/tls_ca_bundle`: the distribution's bundle file looked for, Go's list); the probe still says when a build
needs `SSL_CERT_FILE` and runs again with the bundle. (Ubuntu, App Service's and ML's images passed as they are.)

## Service Fabric

`up servicefabric` makes the cluster (about 20 minutes; a client certificate for it is kept in `.sf/`, not committed)
and gives the Service Fabric resource provider `Managed Identity Operator` on the lab identity (once; a guest who may
not read the directory sets `LAB_SF_RP_OBJECT_ID` or relies on the owner's). `run servicefabric` deploys
`servicefabric/` through ARM: an application whose stateless guest executable runs `probe.ps1` with the lab identity
(Microsoft's managed cluster form: the identity in `Principals`, bound to the service's own name); its parameters
change per run, so a run is an upgrade that restarts the probe. The first application with an identity makes the
cluster set up its token service: 15 to 45 minutes (Microsoft's figure; 15 here), hence `LAB_SF_RUN_TIMEOUT` (3600 s).
`stop` deletes the cluster.
