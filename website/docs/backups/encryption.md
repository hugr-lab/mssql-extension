---
title: Encrypted and TDE Backups
sidebar_label: Encryption and keys
sidebar_position: 8
---

# Encrypted and TDE Backups

An encrypted backup and a backup of a TDE database are read with the private key of the certificate that
protects them, exported from the server once:

```sql
-- on SQL Server
BACKUP CERTIFICATE backup_cert TO FILE = '/keys/backup_cert.cer'
    WITH PRIVATE KEY (FILE = '/keys/backup_cert.pvk', ENCRYPTION BY PASSWORD = '…');
```

The key reaches the reader only through a DuckDB secret of the type `mssql_backup_key`:

```sql
CREATE SECRET backup_key (
    TYPE mssql_backup_key,
    CERTIFICATE '/keys/backup_cert.cer',
    PRIVATE_KEY '/keys/backup_cert.pvk',  -- a PVK; or a PFX (PKCS#12), a PEM, or a PKCS#8 DER private key
    PASSWORD '…',
    SCOPE '/backups/'                       -- the backups it is for: a path or URL prefix (end it with /)
);
SELECT * FROM mssql_backup_scan('/backups/sales_full.bak', 'dbo', 'orders');
```

- **Checked when it is created**: the certificate and the key are read (through DuckDB's file system:
  `s3://` and `az://` too; or given as base64 with `certificate_data` / `private_key_data`), the key opened with the
  password and matched to the certificate. A wrong password or another certificate's key fails at
  `CREATE SECRET`, before any backup is touched. A PFX carries its certificate, so `certificate` may be
  left out.
- **Chosen per certificate**: for each certificate a file needs, among the `mssql_backup_key` secrets whose
  scope matches the file's path and that hold that certificate (by its thumbprint), the one of the longest
  scope. A file that needs two (a TDE database's backup `WITH ENCRYPTION`) can take each from a secret of
  its own scope, and a secret holding another certificate never hides one at a shorter scope. A file none of
  them holds the key of is refused by name — the thumbprint it needs, the secrets that match its path (`N
  match, none holding it: …`), and the form of the secret that would read it — never decrypted with a secret
  whose scope does not match.
- **On every call**: a backup opened before is kept decrypted in DuckDB's cache, and an attached one by its
  catalog, but each statement asks again that a secret of its scope holds the certificate's key, so a
  `DROP SECRET` takes effect at the next statement.
- **A scope is a prefix** of the path as written (`'/backups/'`, not `'/backups'`, which would also match
  `/backups_old/`); a relative path and an absolute one are different prefixes.
- The password and the key are redacted in `duckdb_secrets()`; the thumbprint is shown. A `PERSISTENT`
  secret keeps them on disk, unencrypted, as DuckDB stores every persistent secret.

### A key in a KMS with tresor

With [tresor](https://hugr-lab.com/docs/tresor/) the private key stays in your vault or KMS. DuckDB sends the backup's
wrapped key to the secrets service, which unwraps it and answers with the key of that one backup. Nobody who reads
backups holds the certificate's private key, a grant is given to a role and can be taken back, and every unwrap is in the
service's audit.

```mermaid
sequenceDiagram
  participant D as DuckDB (mssql, tresor)
  participant T as tresor-server
  participant K as Vault or KMS
  D->>D: reads the wrapped key in the backup's header
  D->>T: unwrap(wrapped key, certificate thumbprint), with the user's login
  T->>K: the private key, or the unwrap itself
  K-->>T: answer
  T-->>D: the key of this backup
  D->>D: decrypts the backup
```

An administrator writes one secret, which names the backups, the certificate and where its key is:

```sql
INSTALL tresor FROM community; LOAD tresor;
ATTACH 'tresor:secrets.corp.example' AS corp;          -- logs in with the company identity

CREATE PERSISTENT SECRET sales_backups IN corp (
    TYPE mssql_backup_key,
    SCOPE 's3://backups/sales/',
    PRIVATE_KEY 'mint+unwrap://ref+azkv://corp-vault/sql-backup-key',
    CERTIFICATES ['MIIDazCCAlOgAwIBAgI…']              -- the certificate, base64 DER
);
```

A reader who may use it attaches the service and reads. The secret is found by its scope, as any DuckDB secret is:

```sql
ATTACH 'tresor:secrets.corp.example' AS corp;
ATTACH 's3://backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);
```

The same service can hold the bucket's login, so that no credential is on the reader's machine at all.

Where the key can be depends on the server that wrote the backup, since SQL Server 2025 wraps a backup's key in another
way than the versions before it:

| `PRIVATE_KEY` | The private key is | Reads backups of |
|---|---|---|
| `mint+unwrap://key/<name>` | in the service, sealed under your KMS | SQL Server 2017 to 2025 |
| `mint+unwrap://ref+<source>://…` | a secret in Azure Key Vault, Vault / OpenBao, AWS, GCP or Kubernetes, which the service reads for each unwrap | SQL Server 2017 to 2025 |
| `mint+unwrap://azkv/<vault>/<key>` | a key in Azure Key Vault that never leaves it | SQL Server 2025; under EKM (SQL Server Connector) 2019 to 2025 |

So for backups made by SQL Server 2022 or older with an ordinary certificate, choose one of the first two. [The service's
page on backup keys](https://hugr-lab.com/docs/tresor-server/backup-keys/) shows how to convert the certificate's key, write
it to a vault and grant it. It needs tresor 0.2.0 or later.

### Keys kept in a secrets service

A secret can live in a secrets service's storage instead (`CREATE SECRET … IN corp`), so that no certificate or
key file sits beside DuckDB. [tresor](https://hugr-lab.com/docs/tresor/) serves such storages. Two forms, chosen
by what the secret holds:

- **The service unwraps the key** (the key never reaches DuckDB). The secret holds the certificates (one per
  version of the key: `certificate`, or `certificates` as a list of base64 DER) and, as its `PRIVATE_KEY`, the
  service's reference to the key, `'mint+unwrap://…'`. For each backup the reader sends the service the backup's wrapped
  key and the certificate's thumbprint, and gets the unwrapped key back. A secret whose private key is a reference is refused in
  DuckDB's own storages (memory, local file): only a service can compute it.
- **A key in an EKM provider** (`BACKUP … WITH ENCRYPTION (… SERVER ASYMMETRIC KEY = k)`, or a TDE key encrypted
  by one, with SQL Server Connector for Azure Key Vault) is read the first way, its key never leaving the vault.
  It has no certificate: its secret holds `THUMBPRINTS ['<the key's thumbprint>']`, as
  `SELECT name, thumbprint FROM sys.asymmetric_keys` gives it, and the service's reference to the vault key.
- **The service delivers the key** and the reader unwraps it itself. The service keeps the certificate and its
  private key in a store of its own (sealed there: a key a vault or KMS holds non-exportable can be used only the
  first way), and serves them as the secret's `certificate`,
  `private_key` (a PVK, PFX, PEM or PKCS#8 DER container, base64) and `password`. The key then reaches DuckDB's
  memory while the backup is opened, and the secret is read from the service once a statement while its reads ask
  for it. It is checked against the secret's certificate for the backup, so a key that is
  not that certificate's, or one served without its certificate, is refused by name.

The reader chooses as for any secret: among the secrets whose scope matches the path and that hold the backup's
certificate, the one of the longest scope. A service's listing names its secrets without their params, so its
secrets are read from it by name and judged by the certificates they hold (a caller who may read a secret may see
it): scope by scope from the longest, and none once one holding the certificate is found.
- **Kept while open.** The unwrapped key is kept while the backup is open (attached, or in the opened-file
  cache). Every statement asks again that its secret is still listed, so a revoked grant stops the next
  statement once the service's listing no longer shows it.
- **One request per key.** A backup asks once for each key it needs: the backup's key, and a TDE database's
  key when it has one. The families of a striped set, which carry the same wrapped key, ask once together.
- **Which backups a service can serve** depends on the key's source. A SQL Server 2019 or 2022 backup is wrapped
  under PKCS#1 v1.5 (2017 is not measured, and is expected to be the same) and a 2025 backup under RSA-OAEP, and a source that decrypts only one of the two serves
  only those backups. The service's documentation says which.
- How the service's answers read: a refusal (no grant, a login that is over) as a permission error, an outage as
  an IO error worth trying again, a secret whose reference now computes nothing as an invalid input, and an
  interrupt -- Ctrl-C while the service waits, on a pending login or a grant, as it lists its secrets, fetches one or
  computes the key -- as DuckDB's interrupt. A refused input
  and an answer that is no key read as one message, without the service's words. What tresor answers, and when, is
  in [its reference for an extension](https://hugr-lab.com/docs/tresor/reference/#for-an-extension) (tresor
  0.2.0 answers a login that is over at the material fetch as a failure, read here as the one
  "does not unwrap" message).

Every form measured is read: `WITH ENCRYPTION` under any algorithm, uncompressed or compressed (`MS_XPRESS`,
`ZSTD`, `QAT_DEFLATE`); a TDE database's backup uncompressed (each page decrypted with its database encryption key) or
compressed; a TDE database's backup `WITH ENCRYPTION` too (two keys: a secret for each certificate, at the same
scope or each at its own; under `QAT_DEFLATE` this has not been seen); a database encryption key
rotated to another certificate (the new certificate's secret reads it). The backup's key is unwrapped with
RSA-OAEP / SHA-256 (`EncryptorType` `CERTIFICATE_OAEP_256`, SQL Server 2025) or PKCS#1 v1.5 (`CERTIFICATE`,
2019 and 2022, a TDE database's key too), the latter only under OpenSSL's implicit rejection, so that a crafted
backup learns nothing from the error. Measured on SQL Server 2017, 2019, 2022 and 2025 (on 2017, not every
form). A compressed backup of a TDE database made by SQL Server 2017 or 2016 with `MAXTRANSFERSIZE` above 64 KB, a
container of its own form, is read too (of 2016, one sample). Every set appended to such a file needs the
key of its first set, another database's too: the file's media label is encrypted under it. A TDE
page that carries a checksum is checked against it once decrypted: a page that does not verify (under another
key, or damaged) is not read, with a WARNING, and the table's other pages are (`fuzzy := 'error'` refuses it);
a value stored off row on it is NULL, with a WARNING of its own. A page of a database under `PAGE_VERIFY NONE`
or `TORN_PAGE_DETECTION` has no checksum, so nothing verifies it.

**Without the key**, `mssql_backup_info` still answers, with what the file says in clear: for an encrypted
or a compressed TDE backup, `compressed`, `compression_algorithm`, `encrypted`, `encryptor_thumbprint`,
`tde` and `tde_thumbprint`, every other column NULL, and a WARNING in `duckdb_logs` naming the certificate
whose key would read the rest. Such a row has `backup_type` NULL, which a row read with its keys never has
(and its `tde` is the container header's: NULL for a stored, uncompressed backup `WITH ENCRYPTION`, whose
header names no database encryption key even for a TDE database, so it is not known without the key).
An uncompressed TDE backup's headers are not encrypted, so it is described whole (`tde` true,
`compression_algorithm` NULL) whether or not a secret holds its key; the row does not say which. Reading
its data — `mssql_backup_scan`, `mssql_backup_catalog`, the listings, `ATTACH` — needs the key.

**In a history** (`ATTACH … (history true)`, `mssql_backup_refresh`, `mssql_backup_snapshots` over files, and
`version :=` / `as_of :=` over files), an encrypted file whose key no secret holds is left out, as a log
backup is, and named in a WARNING in `duckdb_logs` once per query; the versions are those of the files that
remain, so their numbers depend on which secrets exist. When no full backup is left because the fulls need a
key, the error names the first one and its certificate. The next check after `CREATE SECRET`, or a refresh, takes
them in.

**A database encryption key changed** (`ALTER DATABASE ENCRYPTION KEY REGENERATE`, or `ENCRYPTION BY` another certificate):
the backup's pages are read with the current certificate's key. The log, and the files of memory-optimized tables in a
backup taken `WITH` neither `COMPRESSION` nor `CHECKSUM`, can still be under an earlier certificate: give its key as a
second secret. Without it, `mssql_backup_tables` says `decodable` false for the memory-optimized tables, naming the
certificate, and the other tables are read. A backup taken while the server is still re-encrypting after `REGENERATE` holds pages under
both keys, and is read whole with the current certificate's key: the backup keeps the earlier key under the new one.

**A TDE database's log** is read under its DEK, with the same secret its pages need: its tail's fuzzy status, restore
mode (`recovery := true`), a log version of a history whose log backups belong to a TDE database, and
`mssql_backup_transactions` / `mssql_backup_transaction_records`. A log backup carries the DEK in its file list as a
full does, and a log turning TDE on midway (the encryption scan's records among its own) is read across the change.
Without a secret holding the DEK, `mssql_backup_info`'s `consistent` and the other tail columns are NULL with a
WARNING, and the log functions refuse it by name. Checked record for record against `fn_dump_dblog` on SQL Server
2019, 2022 and 2025 (AES_128, AES_192, AES_256).

A PFX protected by RC2 / RC4 (an old Windows export) is refused at `CREATE SECRET`: export it again with AES
(`openssl pkcs12 -export -keypbe AES-256-CBC -certpbe AES-256-CBC`). A backup encrypted by an asymmetric key
held in an EKM provider has no exportable key: only a secrets service that reaches the provider's vault reads it
(see *Keys kept in a secrets service*).
