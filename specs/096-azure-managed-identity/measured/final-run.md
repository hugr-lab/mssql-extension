# The final run: a login to Azure SQL from every platform

Spec 096, after its last PR. Measured 2026-12-31 in the lab (`scripts/azure/lab-096`), which was deleted the same day.

**What was measured.** On each platform a stock DuckDB 2.0.1 CLI loaded CI's build of the extension and, for each form of
secret, attached one Azure SQL database and asked it for `SUSER_SNAME()`. No option on encryption was set: the defaults encrypt
and verify the server's certificate.

Builds: main at 24c9e11d (PR 8) -- on Linux from #1004's own CI run, whose tree is the same --, and b750b49d (#1007) for the
second run on Functions on Windows. azure extension bf93a0af8f.

The forms: `PROVIDER managed_identity` with no id, with `CLIENT_ID`, `OBJECT_ID` and `RESOURCE_ID`; `PROVIDER
credential_chain` with `CHAIN` `managed_identity`, `workload_identity`, `env`, and with no `CHAIN`.

## The logins

*refused* is an error of the extension that names the reason, as § D3 has it; no request is sent.

| platform | no id | client id | object id | resource id | chain `managed_identity` | chain, default |
|---|---|---|---|---|---|---|
| VM, Linux | ok | ok | ok | ok | ok | ok |
| VM, Windows | ok | ok | ok | ok | ok | ok |
| App Service, Linux | ok | ok | ok | ok | ok | ok |
| Functions, Linux | ok | ok | ok | ok | ok | ok |
| Functions, Windows, before #1007 | **failed** | **failed** | **failed** | **failed** | **failed** | **failed** |
| Functions, Windows, with #1007 | ok | ok | ok | ok | ok | ok |
| Container Apps | ok | ok | ok | ok | ok | ok |
| Azure Arc | ok | refused | refused | refused | ok | ok |
| Azure ML, compute cluster | ok | ok | refused | refused | ok | ok |
| Azure ML, compute instance | 404, explained | ok | refused | refused | 404, explained | no step gave a token, each named |
| Service Fabric | ok | refused | refused | refused | ok | ok |
| AKS, workload identity | refused, names the chain to use | refused | refused | refused | refused | ok, by `workload_identity` |

- **Chain `workload_identity` and `env`:** both log in on AKS. Elsewhere they fail as they should: nothing sets their
  variables there.

## The finding: no certificate could be verified on App Service's Windows

Every `ATTACH` failed with `unable to get local issuer certificate`, though the token had been given. The sandbox denies
`CertOpenSystemStoreW` (error 5), which asks for write access. `CertOpenStore` with `CERT_STORE_READONLY_FLAG` opens
`Disallowed`, `ROOT` and `CA` there. httplib opens `ROOT` and `CA` the old way too, so a token request with a client secret
failed with `SSL server verification failed`. The fault is older than spec 103's work on the certificates (#1001).

#1007 opens the stores read-only and gives the token requests the same anchors. With it the logins work, and the request with
a client secret reaches Entra and gets its answer: AADSTS7000232, since the client id was a managed identity's.

## Not measured

- **Cloud Shell.** It needs a person at the browser, and nobody ran it. Its request still rests on the libraries' source
  (M11), and `AZURE.md` says that it was not tested.
- **App Service (a web app) on Windows.** Functions stand for it: the Consumption plan runs on App Service's Windows.
- **A login of a service principal** on any of the platforms.
- **A renewal** of a token in a session that outlives it.
