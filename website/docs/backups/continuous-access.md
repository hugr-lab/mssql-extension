---
title: Continuous Access to Backups
sidebar_label: Continuous access
sidebar_position: 2
---

# Continuous Access to Backups

SQL Server backs up a database to a folder or a bucket on a schedule, as it does anyway. DuckDB attaches that folder
once, and the database can be queried from then on: its latest state, and any moment its log backups cover. A backup
that arrives later is taken in by itself. The server is not connected to, nothing is restored, and no query puts a load
on production.

```mermaid
flowchart LR
  S["SQL Server"] -- "full, differential, log" --> F["Folder or bucket"]
  F --> D["DuckDB: ATTACH … history true, recovery true"]
  D --> Q["Queries: now, or AT a time"]
  D --> L["DuckLake, a snapshot per backup"]
```

## 1. SQL Server writes the backups

Any backup job will do, the one you have included, as long as each backup goes to a file of its own:

```sql
-- every Sunday
BACKUP DATABASE sales TO DISK = '/backups/sales/sales_full_20261227_0100.bak' WITH COMPRESSION, CHECKSUM;
-- every night
BACKUP DATABASE sales TO DISK = '/backups/sales/sales_diff_20261228_0100.bak' WITH DIFFERENTIAL, COMPRESSION, CHECKSUM;
-- every 15 minutes; the database is under the FULL or BULK_LOGGED recovery model
BACKUP LOG sales TO DISK = '/backups/sales/sales_log_20261228_0915.trn' WITH COMPRESSION, CHECKSUM;
```

SQL Server 2022 and later write to S3 and compatible stores themselves:

```sql
CREATE CREDENTIAL [s3://s3.eu-central-1.amazonaws.com/backups]
    WITH IDENTITY = 'S3 Access Key', SECRET = '<access key id>:<secret key>';
BACKUP LOG sales TO URL = 's3://s3.eu-central-1.amazonaws.com/backups/sales/sales_log_20261228_0915.trn'
    WITH COMPRESSION, CHECKSUM, BACKUP_OPTIONS = '{"s3": {"region":"eu-central-1"}}';
```

The store has to answer over HTTPS. When a store of your own has a certificate from a private CA, SQL Server on Linux trusts
the CA from `/var/opt/mssql/security/ca-certificates/` after a restart.

SQL Server 2016 and later write to [Azure Blob Storage](#azure-blob-storage). Without either, back up to a disk and let a
tool of your choice copy the files to the bucket.

## 2. DuckDB attaches the folder

```sql
ATTACH '/backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);

SELECT count(*) FROM sales.dbo.orders;                                                -- the latest state
SELECT count(*) FROM sales.dbo.orders AT (TIMESTAMP => TIMESTAMP '2026-12-28 09:12'); -- a moment before
FROM sales.snapshots();                                                               -- the backups, as versions
```

`history true` makes every backup of the folder a version. `recovery true` replays the log as `RESTORE … WITH RECOVERY`
does; the versions of log backups, and moments between two backups, need it.

From a bucket it is the same statement, with the store's secret:

```sql
INSTALL httpfs; LOAD httpfs;
CREATE SECRET backups (
    TYPE s3, KEY_ID '…', SECRET '…', REGION 'eu-central-1',
    SCOPE 's3://backups/sales/'          -- the secret is used for this prefix alone
);
ATTACH 's3://backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);
```

### Azure Blob Storage

SQL Server writes to a container with a shared access signature, given without its leading `?`:

```sql
CREATE CREDENTIAL [https://myaccount.blob.core.windows.net/backups]
    WITH IDENTITY = 'SHARED ACCESS SIGNATURE', SECRET = '<SAS token>';
BACKUP LOG sales TO URL = 'https://myaccount.blob.core.windows.net/backups/sales/sales_log_20261228_0915.trn'
    WITH COMPRESSION, CHECKSUM;
```

DuckDB reads it through its azure extension, here with the machine's managed identity, which needs the role *Storage Blob
Data Reader* on the container. A secret with a connection string works as well; the azure extension's other secrets were
not tried:

```sql
INSTALL azure; LOAD azure;
CREATE SECRET backups (
    TYPE azure, PROVIDER managed_identity, ACCOUNT_NAME 'myaccount',
    SCOPE 'az://backups/sales/'          -- the secret is used for this prefix alone
);
ATTACH 'az://backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);
```

Checked on Azure with SQL Server 2025: fulls, differentials and logs, compressed, encrypted, striped and of a TDE
database, their rows compared with the server's; a backup written with the storage account's key (a page blob) too. All
of them were finished when they were read. SQL Server may create a file in Azure before it has written the backup's data:
one met at that moment that does not read as a finished backup is left out with a WARNING and tried again at the next check.

## 3. New backups come in by themselves

The first query of a transaction looks into the folder again when the last look is older than `cache_ttl` seconds, 300 by
default. Between looks nothing is listed, and nothing runs in the background.

```sql
ATTACH '/backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true, cache_ttl 60);
CALL sales.refresh();        -- or look now, when the backup job has just finished
```

In a local folder a file counts as finished once nothing has written to it for 60 seconds; an object in S3 is
complete when it is listed (for Azure see [above](#azure-blob-storage)). [New backups in the folder](history.md#new-backups-in-the-folder) has the details: gaps in the
log, files removed, version numbers that move. Name a state by its time rather than by its number when old files are
removed on a schedule.

So the data is as old as the last log backup, plus `cache_ttl`, plus the 60 seconds of a local folder.

## Choosing a schedule

Reading a state takes its full backup, the last differential over it and the log backups after that one. Hence:

| Backup | What its interval decides | A usual choice |
|---|---|---|
| Log | How fresh the data is | 5 to 15 minutes |
| Differential | How many log backups are replayed to read a state | A few hours to a day |
| Full | How large the differentials grow: each holds everything changed since the full | A week |

- **A database under `SIMPLE` recovery** has no log backups. Fulls and differentials work alone, and the data is as fresh
  as the last of them.
- **An extra full backup beside the schedule** is best made `COPY_ONLY`, so that the differentials stay on the scheduled one.
- **Under `BULK_LOGGED`** a log backup that holds minimally logged operations is read as a version, but no moment inside
  it can be, as with `RESTORE`.
- **A file for each backup.** Several backups appended to one file (`NOINIT`) are read, but those of a compressed file are
  refused while another is being appended. One written over in place (`INIT`) takes the older backup's version with it.
- **A folder for each database.** A history is of one database: backups of others in the folder are left out with a warning.

### Compression and file size

- **Use `WITH COMPRESSION`.** Fewer bytes are read over the network, and the reader decompresses on several threads.
  `MS_XPRESS`, `ZSTD` (SQL Server 2025) and `QAT_DEFLATE` are read.
- **`CHECKSUM`** lets SQL Server find a damaged page while the backup is made.
- **A large database** has to be split over several files in object storage. For S3 a file has at most 10,000 parts of
  `MAXTRANSFERSIZE` (10 MB unless set, 20 MB at most), so about 100 GB by default, and a backup up to 64 files. In
  Azure a file has at most 50,000 blocks of `MAXTRANSFERSIZE`: about 49 GB at the default of 1 MB, about 195 GB with
  `MAXTRANSFERSIZE = 4194304`. Give the files names the glob takes in; a set of files is one version, and is left out
  until all of them are there.
- **Keep the reader near the bucket.** Finding what to read takes several requests, one after another, so the distance
  counts more than the bandwidth for a small query.

[How a backup is read](performance.md) says what is fetched and when.

### How long to keep the files

A state can be read while its full, its differential and its log backups are all there, so remove files a whole
generation at a time: a full backup with everything that depends on it, once the next full is old enough. A bucket's
lifecycle rule that counts days alone removes the full first and leaves the rest without a base.

For a longer past than you want to keep backups for, [import them into a DuckLake](ducklake-import.md): each backup becomes
a snapshot there, and [`mssql_backup_cleanup_old_files`](ducklake-import.md#deleting-backup-files-the-lake-no-longer-needs)
deletes the files that lake no longer needs. It knows nothing of the `RESTORE` you may have to make: use it on a copy of the
backups made for reading, not on the only ones.

## Protecting the backups

A backup is the whole database, whatever permissions the server had on its tables. Whoever can read the file can read
every row.

- **Give DuckDB a login that only reads**: list and get on the one prefix. It never writes to a backup;
  `mssql_backup_cleanup_old_files` alone deletes files, and needs that right only if you run it.
- **Encrypt the backups** (`WITH ENCRYPTION`, or a TDE database). The file is then of no use without the key, and the key
  need not be on the machine that reads it: see [Encryption and keys](encryption.md).
- **Limit a secret by `SCOPE`** to the prefix it is for. A secret made with `CREATE PERSISTENT SECRET` is stored in
  DuckDB's secret directory unencrypted; [a secrets service](encryption.md#keys-kept-in-a-secrets-service) keeps it off the disk.
- **Use `https://` to the store**, httpfs's default for S3. `USE_SSL false` is for a test on your own machine.
- **Leave out what readers must not see**: `schema_filter`, `table_exclude` and the other [ATTACH
  options](index.md#attaching-a-backup). They shape the catalog. They are no protection against someone who can write
  their own `ATTACH`; for that, serve the data as below.

## Serving it to others

Everyone with DuckDB and access to the folder can attach it for themselves. Where they should not have the files or the
keys, one DuckDB process holds the attached backups and the others connect to it.

### quack: DuckDB as a server

[quack](https://duckdb.org/docs/current/core_extensions/quack) serves a DuckDB process to other DuckDB clients.

```sql
-- the server
INSTALL quack; LOAD quack;
ATTACH '/backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);
CALL quack_serve('quack:0.0.0.0:9494', token := '<a long random token>',
                 ssl_cert_file := 'cert.pem', ssl_key_file := 'key.pem', allow_other_hostname := true);
```

```sql
-- a client
LOAD quack;
ATTACH 'quack:backups.corp.example:9494' AS remote
    (TYPE quack, TOKEN '<the token>', SSL_FINGERPRINT '<SHA-256 of cert.pem>');
CONNECT remote;
SELECT count(*) FROM sales.dbo.orders AT (TIMESTAMP => TIMESTAMP '2026-12-28 09:12');
DISCONNECT;
```

Between `CONNECT` and `DISCONNECT` a statement runs on the server as you wrote it, `AT` included. A table named through the
attached server (`remote.…`) cannot be read `AT` a time. New backups reach every client, since it is the server that looks
into the folder.

`SSL_FINGERPRINT` lets a client accept a self-signed certificate, that one and no other; without it such a certificate is
refused. `openssl x509 -in cert.pem -noout -fingerprint -sha256` prints it.

The token opens the whole server process, its secrets and its files included: give it to those you would give that access. Do
not open the port to the internet: inside a network you trust, or behind a reverse proxy, as
[quack's documentation](https://duckdb.org/docs/current/core_extensions/quack) advises.

### duckdb-acl: who sees which rows

[duckdb-acl](https://github.com/hugr-lab/duckdb-acl) puts roles between the clients and the data: which tables, which
rows, which columns, and which past states. The names it publishes are its own, and a client never sees the backup behind
them. With its policy catalog set up and an administrator's session
([getting started](https://hugr-lab.github.io/duckdb-acl/getting-started)):

```sql
ACL ADMIN CREATE VIRTUAL CATALOG c;
ACL ADMIN CREATE VIRTUAL TABLE c.orders AS sales.dbo.orders;
ACL ADMIN CREATE ROLE analyst;
ACL ADMIN GRANT CATALOG c TO ROLE analyst MAIN;
ACL ADMIN GRANT TABLE c.orders TO ROLE analyst WITH (select) VERSIONS ANY RLS (region = 'EMEA');

ACL ROLE "analyst" SELECT count(*) FROM orders AT (VERSION => 41);   -- EMEA's rows alone
```

Without `VERSIONS ANY` a role reads the latest state only. Clients come in through Arrow Flight SQL or quack with the
tokens of your identity provider; its [documentation](https://hugr-lab.github.io/duckdb-acl/) shows how to set that up, and
for which DuckDB versions it is built.

### The hugr platform

[hugr platform](https://github.com/hugr-lab/hugr-platform) runs such nodes on Kubernetes: DuckDB with duckdb-acl's rules,
and secrets from [tresor](encryption.md#a-key-in-a-kms-with-tresor), so that neither the bucket's login nor a backup's key
is in a script.
