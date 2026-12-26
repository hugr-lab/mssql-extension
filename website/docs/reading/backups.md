---
title: Backup Files
sidebar_position: 4
---

# Backup Files (.bak)

The extension reads SQL Server backup files itself, with no SQL Server instance: no `RESTORE`, no
server to connect to. The file is read only through DuckDB's file system, so with the httpfs
extension (and its secrets) an `s3://` or `https://` path is read the way a local one is. A glob
needs a file system that can list files: a local path or `s3://`, not `https://`.

`mssql_backup_info` describes a backup: what `RESTORE HEADERONLY`, `RESTORE LABELONLY` and
`RESTORE FILELISTONLY` report. `mssql_backup_tables` and `mssql_backup_views` list what a full
backup's database holds: its tables, their columns and types, and its views
([below](#tables-and-views)). `mssql_backup_scan` reads a table's rows ([below](#rows)), and
`ATTACH … (TYPE mssql_backup)` makes the backup a read-only catalog ([below](#attaching-a-backup)).

```sql
SELECT backup_type, database_name, software_version, compatibility_level,
       collation_name, recovery_model, backup_size, compressed_size
FROM mssql_backup_info('/backups/sales_full.bak');
```

| backup_type | database_name | software_version | compatibility_level | collation_name | recovery_model | backup_size | compressed_size |
|---|---|---|---|---|---|---|---|
| full | sales | 17.0.4075 | 170 | SQL_Latin1_General_CP1_CI_AS | FULL | 4415488 | 589489 |

## What it reads

- **Full, differential and log backups** (`.bak`, `.trn`), copy-only or not.
- **Compressed backups**, `MS_XPRESS` (the default `WITH COMPRESSION`), `ZSTD` (SQL Server 2025) and `QAT_DEFLATE`
  (on Windows, 2022 and later; checked on 2022's, made without a QAT device).
- **Any `BLOCKSIZE` from 4 KB to 64 KB** (measured; smaller ones, which a Windows server on 512-byte-sector disks can
  write, are read by the same rule but not measured): a `BACKUP … TO URL` (Azure Blob, S3) uses 64 KB blocks, a disk
  backup the disk's sector size. `MAXTRANSFERSIZE`, `BUFFERCOUNT` and `MIRROR TO` copies
  read alike.
- **Striped backups** (`BACKUP … TO DISK = 'a.bak', DISK = 'b.bak'`): pass every file of the set,
  as a list or a glob, in any order. Their log too -- a full's or a differential's tail, a log backup's whole log --,
  which SQL Server splits between the files in 64 KB units: it is put back from all of them, for restore mode, the
  fuzzy status and the log functions alike.
- **Files holding several backup sets** (`BACKUP … WITH NOINIT`, the default for a file that exists, as maintenance
  plans write them), plain, compressed or striped: each set by its position, RESTORE's `FILE = n`
  ([below](#files-of-several-backup-sets)).
- **Encrypted backups** (`BACKUP … WITH ENCRYPTION`, AES 128 / 192 / 256 and `TRIPLE_DES_3KEY`) and
  **backups of a TDE database**, compressed or not, with the certificate's key given as a secret: see
  [Encrypted and TDE backups](#encrypted-and-tde-backups).

```sql
-- A backup striped over two files
SELECT backup_type, family_count, compression_algorithm
FROM mssql_backup_info(['/backups/sales_1.bak', '/backups/sales_2.bak']);

-- The same with a glob
SELECT * FROM mssql_backup_info('/backups/sales_*.bak');

-- The database's files, one row each
SELECT f.logical_name, f.type, f.filegroup_name, f.size_bytes
FROM (SELECT unnest(files) AS f FROM mssql_backup_info('/backups/sales_full.bak'));
```

The reader is compared, field by field, with what `RESTORE HEADERONLY` / `LABELONLY` /
`FILELISTONLY` print: on synthetic backups made by SQL Server 2025, on every change, and, when the
project's oracle lane runs (it needs the repository's storage credentials, so not for a pull request
from a fork), on each version's backups made by SQL Server 2017, 2019, 2022 and 2025. Each version
makes what it can: ZSTD compression on 2025 only, `MS_XPRESS` named from 2022 and plain
`WITH COMPRESSION` (the same algorithm) before.

## What is refused

Each of these is refused by name, before any value is returned:

- **An incomplete striped set.** Given one file of a two-file set, the error names the missing
  family: `… is one family of a media set of 2: the families with FamilySequenceNumber 2 are
  missing (give every file of the set)`.
- **Files of different backups**, or a compressed file mixed with an uncompressed one.
- **An encrypted or TDE backup whose key no secret holds**, for reading (see
  [Encrypted and TDE backups](#encrypted-and-tde-backups)); `mssql_backup_info` describes it from what it
  says in clear, and a history leaves it out with a WARNING.
- **A `position` past the file's backup sets** (or below 1): the error names how many it holds. A file whose last
  block lists no filemarks (cut short, or still being written) is read up to its last whole set when it is plain;
  a compressed one only at position 1.
- **A backup still being written over an older file** (`WITH INIT` or `FORMAT`): its start is the new backup's and
  its end the old one's until it finishes. A history leaves it out with a WARNING until a later check, or a
  refresh, finds it whole.
- **A compressed format the reader does not know**: refused naming the container's flag word. `MS_XPRESS`, `ZSTD` and
  `QAT_DEFLATE` are read, encrypted or of a TDE database too (both at once under `QAT_DEFLATE`: not checked).
- **A database file of a type other than data, log or the container of a FILESTREAM or memory-optimized filegroup** in
  the file list (a full-text catalog made before SQL Server 2008): refused naming the file id.
- **A file or filegroup backup without the primary data file** (`BACKUP DATABASE … FILEGROUP = 'fg_archive'`), for
  reading alone: the catalog of the database's tables is in the primary file. `mssql_backup_info` reads it, and in a
  history it supplies its files to a partial backup or to a log backup's version. One with the
  primary file, and a partial backup, are read for the tables they carry
  ([below](#backups-that-leave-data-files-out)).
- **A differential of the whole database taken after a filegroup or file backup** that was not `COPY_ONLY`, over the
  full alone (`diff :=`): that backup became the base of its files' changes, so `RESTORE` refuses it too. In a history
  that has every one of its bases it is a version like any other
  ([below](#backups-that-leave-data-files-out)).
- **A file that is not a well-formed backup.** The headers the reader uses are checked (their
  checksums, lengths and offsets), and one that does not fit is an error naming the file, not a
  guess.

## FILESTREAM columns and FileTables

A `varbinary(max) FILESTREAM` column, a FileTable's `file_stream` among them, reads as a `BLOB` of the file's bytes: the
backup carries the files, and each row says which is its own. A file a differential or a log backup does not carry is
read from the backup under it. A value whose file none of them carries, or one longer than 2 GB, is NULL with a WARNING;
`fuzzy := 'error'` refuses the table instead. Leave the column out of the query when its values are not needed: a scan
then does not read their files (a change listing reads those of the changed rows all the same). Opening a backup lists its files, so one of millions of files opens slowly over a network.

The change functions tell such a value by its file's name: an `UPDATE` writes a file of another name. A FileTable's file
changed through the share keeps its name, and is told by the row's other columns alone (its size and times).

Checked on backups of SQL Server 2022; other versions were not checked.

## Files of several backup sets

`BACKUP … WITH NOINIT` appends a backup set to a file that exists: a full, its differentials and log backups, even
another database's, one after another in one file. Each set is read by its position, `RESTORE`'s `FILE = n`:
`position :=` on every function that takes backup files, and `diff_position :=` for the differential's files beside
`diff :=` (the same file or others). `ATTACH … (TYPE mssql_backup)` takes `position` and `diff_position` as options.
The sets are found from the filemark list in the file's last block, so a set deep in a large file is reached with
no walk through the ones before it; a file of hundreds of sets (a log backup appended every few minutes) reads one
more block per 250 sets. `position :=` does not go beside an attached backup's name: its ATTACH says which sets.

```sql
-- What the file holds: RESTORE HEADERONLY lists the sets; here, one at a time
SELECT position, backup_type, backup_name, last_lsn
FROM mssql_backup_info('/backups/sales.bak', position := 2);

-- The full at position 1 with the differential at position 2 of the same file
SELECT count(*)
FROM mssql_backup_scan('/backups/sales.bak', 'dbo', 'orders',
                       diff := '/backups/sales.bak', diff_position := 2);

ATTACH '/backups/sales.bak' AS sales_pair
  (TYPE mssql_backup, diff '/backups/sales.bak', diff_position 2);
```

A history (`mssql_backup_snapshots`, `ATTACH … (history true)`, `version :=`) takes every set of every file as a
backup of its own and pairs fulls, differentials and log backups itself; `mssql_backup_snapshots` lists each
version's positions beside its files (`full_position`, `diff_position`, `log_positions`). A set of another database
in the same file is left out of the history with a WARNING that names it by its path and position, and so is a set
that does not read; the file's other sets are read. That takes the filemark list a finished file ends with: in a file
that has none (cut short, or a set still being appended), a set whose blocks do not read hides the sets after it, and
those are read once a refresh finds the file whole. A refresh of a file appended to reads its new sets: a set read
before is kept when the file still holds it where it was, checked by its backup set GUID. It is not opened again, so
damage done to its headers since is not seen: a fresh ATTACH, which opens every set, can list fewer versions than a
refreshed one.
`position :=` does not go beside `version :=`: a history picks the sets.

With no `position :=`, a file of several sets reads its first, as `RESTORE` reads `FILE = 1`, and a WARNING says how
many the file holds, once per query; naming `position := 1` says that set is the one meant. `mssql_backup_info`'s
`backup_sets` gives the count; it is NULL when the count is not known: the file's last block lists no filemarks (cut
short, or a set still being appended) and a set may follow those read. The error for a `position` past them names
how many were read.

SQL Server keeps a file's sets alike: it refuses to append a compressed set to uncompressed media or the reverse,
and any set to an encrypted media set.

## Columns

`mssql_backup_info` returns one row: the backup set the files hold.

| column | type | meaning |
|---|---|---|
| `position` | `INTEGER` | the backup set's position on the media (RESTORE's `FILE = n`) |
| `backup_sets` | `INTEGER` | how many backup sets the files hold (`BACKUP … WITH NOINIT` appends them; RESTORE HEADERONLY lists each); NULL when not known: the file's last block lists no filemarks and a set may follow those read |
| `backup_type` | `VARCHAR` | `full`, `differential` or `log`; `file` / `file differential` for a file or filegroup backup (HEADERONLY's types 4 / 6), `partial` / `partial differential` for one of `READ_WRITE_FILEGROUPS` (7 / 8) |
| `is_copy_only` | `BOOLEAN` | `BACKUP … WITH COPY_ONLY` |
| `backup_set_guid` | `UUID` | the backup set's GUID |
| `first_lsn`, `last_lsn`, `checkpoint_lsn`, `database_backup_lsn` | `DECIMAL(25,0)` | as `RESTORE HEADERONLY` prints them |
| `differential_base_lsn`, `differential_base_guid` | `DECIMAL(25,0)`, `UUID` | a differential's base; NULL for any other backup |
| `database_name`, `server_name` | `VARCHAR` | |
| `database_version`, `compatibility_level`, `collation_name` | `INTEGER`, `INTEGER`, `VARCHAR` | the database's, when it was backed up |
| `family_guid`, `recovery_fork_id`, `first_recovery_fork_id`, `fork_point_lsn`, `binding_id` | `UUID`, `UUID`, `UUID`, `DECIMAL(25,0)`, `UUID` | the database's identity and recovery fork; `fork_point_lsn` is set only for a log backup that spans a fork point (then `first_recovery_fork_id` is the parent fork), as in `RESTORE HEADERONLY` |
| `backup_name`, `description`, `user_name`, `machine_name`, `software_version` | `VARCHAR` | `software_version` is the server's, e.g. `17.0.4075` (only `17.0` when the backup does not record the build) |
| `database_creation_date`, `backup_start_date`, `backup_finish_date` | `TIMESTAMP` | the server's local time, as `RESTORE HEADERONLY` prints them |
| `media_set_guid`, `family_count`, `family_sequence_number` | `UUID`, `INTEGER`, `INTEGER` | the media set; `family_sequence_number` only when one file is given |
| `compressed`, `compression_algorithm` | `BOOLEAN`, `VARCHAR` | `MS_XPRESS`, `ZSTD` or `QAT_DEFLATE`; NULL for an uncompressed backup |
| `encrypted`, `encryptor_thumbprint` | `BOOLEAN`, `BLOB` | `BACKUP … WITH ENCRYPTION`, and the SHA-1 thumbprint of the certificate it was encrypted by (HEADERONLY's EncryptorThumbprint) |
| `key_algorithm` | `VARCHAR` | the backup's key: `aes_128`, `aes_192`, `aes_256` or `triple_des_3key` (HEADERONLY's KeyAlgorithm); NULL without the key, which alone tells it |
| `tde`, `tde_thumbprint` | `BOOLEAN`, `BLOB` | a backup of a TDE database, and the thumbprint of the certificate its database encryption key is wrapped by |
| `has_backup_checksums` | `BOOLEAN` | `BACKUP … WITH CHECKSUM` |
| `is_damaged`, `has_incomplete_metadata` | `BOOLEAN` | HEADERONLY's `IsDamaged` (a backup taken `WITH CONTINUE_AFTER_ERROR` of a damaged database) and `HasIncompleteMetaData` (a tail-log backup `WITH NO_TRUNCATE` of a database whose data file is gone): said, not refused -- such a tail-log backup is a version of a history and reads as `RESTORE` gives it |
| `backup_size`, `compressed_size` | `BIGINT` | `BackupSize` / `CompressedBackupSize`; equal for an uncompressed backup; `compressed_size` NULL when the backup does not record it |
| `page_count` | `BIGINT` | NULL for now |
| `log_tail_bytes` | `BIGINT` | the bytes of log the backup carries |
| `consistent`, `open_transactions`, `committed_after_checkpoint`, `rolled_back_after_checkpoint` | `BOOLEAN`, `INTEGER`, `INTEGER`, `INTEGER` | from the backup's log tail (see [A backup taken under writes](#a-backup-taken-under-writes)): no transaction open at the backup's end and none committed or rolled back after its checkpoint; the transactions open, and those committed / rolled back with a row change after the checkpoint (or extents set after it by a transaction that changed rows: a rolled-back `TRUNCATE` gives its extents back so) (a rolled-back one makes `consistent` false: whether a page copy holds what it undid is the tables' `fuzzy_status`). NULL for a log backup, and with a WARNING when the tail cannot be read whole |
| `recovery_model` | `VARCHAR` | `FULL`, `BULK_LOGGED` or `SIMPLE` |
| `files` | `LIST(STRUCT(…))` | the database's files: `logical_name`, `physical_name`, `type` (`data` / `log`), `file_id`, `filegroup_id`, `filegroup_name`, `size_bytes`, `max_size_bytes`, `create_lsn`, `unique_id`, `backup_size_bytes` (NULL for now), `is_present` (FILELISTONLY's IsPresent: the file is in this backup), `tde_thumbprint` (FILELISTONLY's TDEThumbprint: a TDE database's data files) |

## Encrypted and TDE backups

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
  `s3://` too; or given as base64 with `certificate_data` / `private_key_data`), the key opened with the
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
  in [its reference for an extension](https://hugr-lab.com/docs/tresor/next/reference#for-an-extension) (tresor's
  next release; its 0.2.0 answers a login that is over at the material fetch as a failure, read here as the one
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

## Tables and views

`mssql_backup_tables(path)` lists every table of a full backup, one row each, read from the
database's own catalog inside the file -- the user tables and those SQL Server makes for itself (`type`
below); every one is read; `mssql_backup_views(path)` its views with their T-SQL
definitions. A log backup holds no data pages and is refused; a differential is read over its full
backup, which comes in a later release, and is refused too.

```sql
SELECT schema_name, table_name, shape, row_count, decodable, reason
FROM mssql_backup_tables('/backups/sales_full.bak') WHERE type = 'U';

-- One table's columns: the SQL Server type and the DuckDB type the extension reads it as
SELECT c.name, c.sql_type, c.duckdb_type, c.collation, c.is_nullable
FROM (SELECT unnest(columns) AS c FROM mssql_backup_tables('/backups/sales_full.bak')
      WHERE schema_name = 'sales' AND table_name = 'orders');

SELECT schema_name, view_name, definition FROM mssql_backup_views('/backups/sales_full.bak');
```

`mssql_backup_tables` columns:

| column | type | meaning |
|---|---|---|
| `schema_name`, `table_name`, `object_id` | `VARCHAR`, `VARCHAR`, `INTEGER` | |
| `type` | `VARCHAR` | as `sys.objects` says: `U` a user table, `S` a system base table (the catalog's own, `sys.sysschobjs` ...), `IT` an internal table (Query Store's, a queue's messages, change tracking ...) |
| `is_ms_shipped` | `BOOLEAN` | made by SQL Server: every `S` and `IT` table, and a `U` table a feature creates |
| `parent_object_id` | `INTEGER` | an internal table's parent (a queue, the table of an XML index), else NULL |
| `shape` | `VARCHAR` | `heap`, `clustered` or `columnstore` |
| `compression` | `VARCHAR` | `none`, `row`, `page`, `columnstore`, `columnstore_archive` (`level n` for a level the reader does not name); `mixed` when partitions differ |
| `partition_count`, `row_count` | `INTEGER`, `BIGINT` | the row count the catalog keeps (`sys.partitions.rows`); NULL when a partition's count is negative (an upgraded database can hold one until `DBCC UPDATEUSAGE`), or when rows of aborted transactions may be on its pages (accelerated database recovery). For a clustered columnstore it is its rowgroups' rows: the compressed rowgroups' less the rows their delete bitmaps delete, and the open and closed delta stores' (not the tombstones a REORGANIZE leaves until the tuple mover drops them, which `sys.partitions.rows` counts on SQL Server 2022) |
| `created`, `modified` | `TIMESTAMP` | `sys.tables.create_date` / `modify_date` |
| `decodable`, `reason` | `BOOLEAN`, `VARCHAR` | whether `mssql_backup_scan` reads the table, and why not (ROW and PAGE compression and clustered columnstores are read) |
| `fuzzy_status`, `open_transactions`, `stale_transactions` | `VARCHAR`, `INTEGER`, `INTEGER` | `consistent`, `stale`, `dirty` or `stale+dirty` (see [A backup taken under writes](#a-backup-taken-under-writes)); the transactions whose open changes the table's page copies hold, and those whose finished changes they lack. Under `recovery := true`: `recovered`, `unrecoverable` or `unknown` (see below), `0`, `0` |
| `raw_status` | `VARCHAR` | the table's status before recovery -- `fuzzy_status` without it --, so a recovered table still says whether the backup's log tail changed it after its copy |
| `columns` | `LIST(STRUCT(…))` | `column_id`, `name`, `sql_type` (as T-SQL declares it, e.g. `nvarchar(40)`), `type_schema` (the schema of the column's type: `sys` for a system type, the one an alias or CLR type was created in), `system_type_id`, `max_length`, `precision`, `scale`, `collation`, `code_page`, `is_nullable`, `is_identity`, `is_computed`, `is_sparse`, `duckdb_type` (the type the scan returns: the one `TYPE mssql` reads the column as, with `mssql_catalog_native_types` off -- a plain `VARCHAR` for a string --, a `FLOAT[n]` for a `vector(n)`, or for now `BLOB`, its stored bytes, for `xml`, which a later release converts, and for a user CLR type), `decodable` (false only for a column not among the scan's: a computed one not persisted, a sparse table's column set, `COLUMN_SET FOR ALL_SPARSE_COLUMNS`, whose sparse columns are read one by one, and a graph table's internal columns, read when they are named), `reason` (why a column is not converted or not readable) |
| `allocation_units` | `LIST(STRUCT(…))` | the table's allocation units: `au_id`, `type` (`IN_ROW_DATA`, `LOB_DATA`, `ROW_OVERFLOW_DATA`), `rowset_id`, `index_id`, `partition_number`, `compression`, `filegroup_id`, `first_page`, `root_page`, `first_iam_page`, `live_pages` (NULL for now) |
| `partitioning` | `STRUCT(…)` | for a partitioned table (NULL on a filegroup): `function_name`, `scheme_name`, `column_name`, `column_id`, `parameter_type`, `range_right`, `boundaries` (a list of `VARIANT`s in the parameter's type, in boundary order; a NULL boundary is a NULL element), `destinations` (the filegroup of each partition), `next_used`, and `reason` when the reader cannot give it exactly (the boundaries are then NULL, never a partial list; the destinations and `next_used` are still given when only a boundary's value could not be read). The table's rows are read either way |
| `partitions` | `LIST(STRUCT(…))` | every partition: `partition_number`, `rows`, `compression`, `filegroup`, and a clustered columnstore's `rowgroups` (each `rowgroup_id`, `state` -- `invisible`, `open`, `closed`, `compressed`, `tombstone` --, `rows`, and `delta_store`, an open, closed or tombstone rowgroup's delta store rowset); empty for any other table |

`mssql_backup_schemas(path)` lists the database's schemas as `sys.schemas` does (the system schemas
and the roles' included): `schema_id`, `schema_name`, and the `table_count` and `view_count` of the
tables (every one `mssql_backup_tables` lists: `sys` counts its system and internal tables) and user views
in each.

`mssql_backup_columns(path [, schema [, table]])` lists every column of every table (those of schema
`sys` included), one row each, with its state at a glance: `schema_name`, `table_name`, `column_id`, `column_name`,
`sql_type` (as declared: an alias type by its own name, e.g. AdventureWorks' `Name`), `type_schema` (its schema, `dbo` for that `Name`; `sys` for a system type), `system_type`
(the type underneath, declared: `nvarchar(50)`; NULL for a user-defined CLR type), `duckdb_type` (the
type the scan returns a column it reads as; the declared type's otherwise), `state` and `reason`.
The states:

| state | meaning |
|---|---|
| `converted` | read as `duckdb_type` |
| `stored_bytes` | read as its stored bytes (`BLOB`): a `vector` declared as no vector is (its reason says how), and a user CLR type, opaque by design, and a column under Always Encrypted: its ciphertext, whatever type `sql_type` says it is declared as (the keys are the client's; no backup holds them) |
| `not_stored` | a computed column that is not persisted, or a column set: it has no stored value (a column set's sparse columns are read one by one) |

A value stored off row -- `text` / `ntext` / `image`, a MAX type's long value, a value pushed off a
row past 8,060 bytes -- is read like one in row, so it has no state of its own. The `schema` and
`table` arguments are matched as stored (a name that is not there lists nothing). A column's state is its own: a table that `mssql_backup_tables` says is not read keeps its columns' states and says so in each
`reason`, so a query for what will not be read asks for both:

```sql
SELECT table_name, column_name, state, reason
FROM mssql_backup_columns('/backups/sales_full.bak') WHERE state <> 'converted' OR reason IS NOT NULL;
```

`mssql_backup_indexes(path [, schema [, table]])` lists every index of every table, one row each, as
`sys.indexes` and `sys.index_columns` give them (a heap's row included): `schema_name`, `table_name`,
`object_id`, `index_id`, `index_name`, `type` (`heap`, `clustered`, `nonclustered`, `xml`, `spatial`,
`clustered columnstore`, `nonclustered columnstore`, `nonclustered hash`), `is_unique`, `is_primary_key`,
`is_unique_constraint`, `has_filter`, `is_disabled`, `is_hypothetical`, `key_columns` (each its `column_id`,
`name`, `duckdb_name` -- the name the scan reads it under -- and `is_descending`, in key order) and
`included_columns` (a columnstore's columns among them, as the server lists them). `is_row_key` marks the index whose key identifies the table's rows in an import (spec 089 D4): a unique
clustered index, else the primary key, else the unique index the rowid choice of `TYPE mssql` orders first
-- never a filtered, disabled or hypothetical one, nor one with a key column not stored (a computed column that is
not persisted), nullable, or of a type read rounded (`time(7)`, `datetimeoffset(7)`, `datetime2(7)`) or unlike the
server compares it (`sql_variant`, `hierarchyid`, a CLR type); `row_key_reason` says why a unique index is not
it. A copy taken under writes can hold a table's index rows twice (a page split while it was read): that table's
first rows are listed and its key not picked, with the reason. A table with no such index has
no row key: an import matches its rows by `_mssql_rid`. `is_row_key` is the key an import built at this version
picks; one built at an earlier version can keep its own key while it is still a usable key (`keys :=` of
`table_key_changed` below). Under `recovery := true` the indexes are the final catalog's (an index made or dropped in the backup's
log tail). Without it they are the copy's `sysidxstats` and `sysiscols`, which a backup taken while indexes were
being changed can hold stale -- `mssql_backup_tables` reports their `fuzzy_status` --, so `recovery := true` is
the reliable form. Over a history, `version :=` / `as_of :=` pick the state, and `b.indexes()` is the attached
catalog's own:

```sql
SELECT table_name, index_name, key_columns
FROM b.indexes() WHERE is_row_key;
```

A filter on `schema_name`, `table_name` or `view_name` -- `=` a name, `IN` a list, or an `OR` of
those -- makes the listings (and `mssql_backup_columns`) describe only the objects it names: on a
database of thousands of tables, `WHERE table_name = 'orders'` reads the system tables but builds
one table's columns, layout and partitioning. The rows are the same either way, but for one bound: a
call reads at most 1 GiB of views' definitions stored off row, so a narrowed call can give a
definition that the whole listing, past that bound, gives as NULL with its reason. `EXPLAIN` shows
what a call describes (`Describes`).

`mssql_backup_views` columns: `schema_name`, `view_name`, `object_id`, `definition` (the T-SQL text
as stored; NULL for a view created `WITH ENCRYPTION`, which the reader does not de-obfuscate),
`is_encrypted`, `created`, `modified`, `reason`: why a definition could not be read, NULL
otherwise; and `is_indexed`: true for an indexed view (one with a unique clustered index, which
stores its rows), with its `shape`, `compression`, `row_count`, and `decodable` / `scan_reason`
(whether `mssql_backup_scan` reads them, and why not) -- all NULL for a view that stores no rows
(`row_count` also when the count is unknown).

The oracle lane compares both with the server's own catalog of the same database (`sys.tables`,
`sys.columns`, `sys.sql_modules`): per table its id, shape, partitions, rows and dates, per column
its name, type, length, precision, scale, collation and flags, per view its definition (length and
SHA-256), on backups made by SQL Server 2017 to 2025; and `mssql_backup_indexes` with `sys.indexes` and
`sys.index_columns`, per index its name, type, flags, key and included columns.

### System and internal tables

Every table of the database is read, not only the user tables: the system base tables (the catalog's own:
`sysschobjs`, `syscolpars`, `sysobjvalues`, `sysowners`, ...), the internal tables SQL Server keeps for a
feature (Query Store's `plan_persist_*`, a Service Broker queue's `queue_messages_*`, change tracking's
`syscommittab`, ...). They are in schema `sys`, and read as any table: by the scan,
with its types and virtual columns, whatever their shape or storage (a heap, a non-unique key, a ROW- or
PAGE-compressed one). Attached, they are catalog entries:

```sql
ATTACH '/backups/sales_full.bak' AS bk (TYPE mssql_backup);
SELECT id, name, type FROM bk.sys.sysschobjs WHERE type = 'U';
SELECT query_sql_text FROM bk.sys.plan_persist_query_text;
```

Over a path, `mssql_backup_catalog(path, base_table)` is `mssql_backup_scan(path, 'sys', base_table)`:

```sql
SELECT _mssql_page, id, name, type FROM mssql_backup_catalog('/backups/sales_full.bak', 'sysschobjs');
SELECT schema_name, table_name, type, row_count FROM mssql_backup_tables('/backups/sales_full.bak') WHERE type <> 'U';
```

A table is read whole: `sysobjvalues` holds module source and `sysowners` contained users' password
hashes. Whoever holds the backup can read all of it anyway; protecting a backup is encryption's job. The
resource database's tables (`sys.trace_xe_event_map`, ...) are listed by the database but stored in
`mssqlsystemresource`, which a database's backup does not hold: they are not listed.

The tables a feature adds to a database are read as the server holds them. Change tracking's side table is
`sys.change_tracking_<object id>`, a row per change with its operation and the row's key; a change-tracked
table reads with its own columns. Change data capture's tables are user tables of schema `cdc`
(`cdc.<capture instance>_CT` with its `__$` columns, `cdc.lsn_time_mapping`, ...). A ledger table reads
with its `GENERATED ALWAYS` ledger columns, and an updatable one's history table holds the rows it replaced.
A Service Broker queue's unreceived messages are `sys.queue_messages_<object id>`, each body a `BLOB`.

## Rows

`mssql_backup_scan(path, schema, table)` reads a table's rows from a full backup -- any table, those of
schema `sys` included --, typed as
`TYPE mssql` reads them over a connection (`mssql_catalog_native_types` off: a plain `VARCHAR` for a
string). Every collation is converted, the double-byte code pages (Japanese, Chinese, Korean)
included. `geometry`, `geography` and `hierarchyid` are decoded by the same code `TYPE mssql` uses:
`geometry` as `GEOMETRY`, `geography` as `GEOMETRY('OGC:CRS84')` (longitude first), Z / M kept,
`hierarchyid` as its `ToString()` text (`/1/2/`). A curve or FullGlobe, which a `GEOMETRY` cannot hold,
is NULL with one WARNING per column; `geometry_as := 'wkb'` (ISO WKB, the curves included) or
`'native'` (the stored bytes), on the call or as an ATTACH option, reads them, as `TYPE mssql`'s ATTACH
option does. A value whose stored bytes cannot be read as its type (a damaged page) is NULL with one
WARNING per column too, its row read; `mssql_backup_transaction_records` keeps such a row image as its
bytes. A `sql_variant` is a `VARIANT`, each value in its own base type, as `TYPE mssql` reads it (a
string under a collation with no code page here, its bytes, with one WARNING per column). A `datetime2(7)`
is a `TIMESTAMP_NS`, as `TYPE mssql` reads it by default: a value outside 1677–2262 (a temporal table's
period end, 9999-12-31, say) is NULL with one WARNING per column, its row read; `datetime2_7_as :=
'timestamp'`, on the call, as an ATTACH option or as the `mssql_datetime2_7_as` setting, reads the column
as a `TIMESTAMP` over 0001–9999, the 100 ns digit truncated. A `vector(n)` of SQL Server 2025, float32 or float16, is read as a
`FLOAT[n]`, as `TYPE mssql` reads it; a value that is no vector of the declared shape is NULL with one
WARNING per column, its row read. A SQL Server 2025 `json` column is
decoded from the binary form it is stored in: a `JSON` holding the server's own text (what
`CAST(j AS nvarchar(max))` gives, as `TYPE mssql` reads the column), or under `json_as := 'variant'` (on
the call or as an ATTACH option) a `VARIANT` -- the one DuckDB's `CAST(text AS JSON)::VARIANT` gives, an
integer `UBIGINT` / `BIGINT`, any other number `DOUBLE`, its keys sorted (the document is rendered as text first, to
check it, then built from the stored form); a value
that is no json document is NULL with one WARNING per column. An `xml` column, typed or not, is rendered from
the binary XML it is stored in to the text the server gives for `CAST(x AS nvarchar(max))`, a `VARCHAR` as
`TYPE mssql` reads it: `<a/>` for an empty element, the server's escapes, a typed value in its canonical form
(`1.5`, `1.0E300`, `2024-01-02T03:04:05Z`); a value in a form the reader has not seen measured is NULL with
one WARNING per column. A user CLR type is returned as its stored bytes, a `BLOB`, and so is a column under
Always Encrypted, whose stored bytes are its ciphertext (what the server returns to a client without the keys); no column is refused for
its type. Sparse columns are read like the others, from the row's sparse vector. A column the scan
cannot read -- a computed column that is not persisted, or a column set (neither has a stored value; a
column set's sparse columns are read one by one) -- is left out of `SELECT *`; a query that names it is
refused, with the reason (`mssql_backup_tables.columns`).

A value compressed by `XML_COMPRESSION = ON` (SQL Server 2022 on) reads the same. Turning the option on or off
rebuilds the table and rewrites the values it compresses, and `mssql_backup_table_changes` compares an `xml`
value as it is stored: a keyed table lists those rows as updates whose values are equal, a heap lists its rows
deleted and inserted, as any `REBUILD` of one, and `rid_moves` does not pair the ones whose `xml` was compressed.

Values stored off row are read like the others: `text` / `ntext` / `image`, a `varchar(max)` /
`nvarchar(max)` / `varbinary(max)` / `xml` value too long for its row, and a value a row past 8,060
bytes pushed off (row-overflow), up to 2^31 − 1 bytes a value. Each is assembled from the pieces
SQL Server stored it in and checked as it is: every piece holds at least the bytes the value's tree
says it does, lies in the partition's own LOB or row-overflow pages, and is used once. A value is
reserved before it is read, within half of `max_memory` (below); one of a mebibyte or more is copied
or decoded straight into its result.
Over object storage a value of three of DuckDB's cache blocks or more (6 MiB by default) has its pieces
fetched side by side before it is assembled -- a page's `varchar(max)` / `nvarchar(max)` / `varbinary(max)`
values together; a `text`, `ntext` or `image` value alone -- a window at a time (up to
128 MiB, each thread's a share of a sixteenth of `memory_limit`), its tree read a level a round;
a clustered columnstore's segments and dictionaries too. Not under `max_threads := 1`, DuckDB's `threads` at 1, for a
local file, for a file whose reads DuckDB's file cache does not keep, or for a compressed or encrypted backup under
`strict_layout` (its chain is walked from its start). Under `max_threads := 1` or `threads` at 1 a backup in object
storage is read one request at a time: a read DuckDB would fetch as several of its cache blocks side by side is
fetched a block at a time.

An indexed view is read the same way: `mssql_backup_scan(path, schema, view)` returns the rows its
unique clustered index stores (`_mssql_rid` its clustered key), the rows `SELECT … WITH (NOEXPAND)`
returns on the server. A view without one stores no rows and is refused by name. Its columns are
the scan's (`DESCRIBE`); `mssql_backup_columns` lists the tables'.

The scan runs on DuckDB's threads (`threads`); `max_threads := n` uses fewer for one call (a value
above `threads` is clamped to it, with a warning in `duckdb_logs`). `max_memory := '2GB'` bounds
the memory one call reserves for decoding to half of it (default `memory_limit`, which it cannot
exceed): tasks wait for each other's memory, and a table whose rows cannot be decoded within it is
refused by name. Rows come in page order, which DuckDB keeps where insertion order is preserved.

```sql
SELECT * FROM mssql_backup_scan('/backups/sales_full.bak', 'sales', 'orders');

-- On two threads at most
SELECT count(*) FROM mssql_backup_scan('/backups/sales_full.bak', 'sales', 'orders', max_threads := 2);

-- Import into DuckDB
CREATE TABLE orders AS SELECT * FROM mssql_backup_scan('/backups/sales_full.bak', 'sales', 'orders');
```

A graph table (`AS NODE` / `AS EDGE`, SQL Server 2017 on) has the columns its `SELECT *` has on the server:
`$node_id_…`, or `$edge_id_…`, `$from_id_…` and `$to_id_…`, and its own. The `$` ones are stored nowhere; they are
computed from the row's internal columns as the server computes them, a JSON text of the table's schema and name
as the backup's catalog has them (`{"type":"node","schema":"dbo","table":"person","id":0}`), NULL for an end
whose table was dropped. The internal columns (`graph_id_…`, `from_obj_id_…`, `from_id_…`, `to_obj_id_…`,
`to_id_…`) are left out of `SELECT *`, and read when a query names them, which SQL Server refuses. A node
table renamed, moved to another schema or dropped between two backups changes the text of the ids that name it
and no row: `mssql_backup_table_changes` lists nothing for it, so a copy kept from the changes holds the old
text.

Four virtual columns, which `SELECT *` leaves out:

| column | type | meaning |
|---|---|---|
| `_mssql_page` | `VARCHAR` | the row's page: `'01'`, then its file and page number in hex (14 characters) |
| `_mssql_rid` | `BLOB` | the row's identity: a heap row's original place (its `%%physloc%%`, after a byte `0x00`), a clustered row's key (after `0x01`), stable across index rebuilds |
| `_mssql_page_lsn` | `DECIMAL(25,0)` | the LSN of the page's last change, in `RESTORE HEADERONLY`'s numeric form |
| `_mssql_lob` | `BLOB` | the row's values stored off row and the pages that hold them -- every one of the row's, whichever columns are selected -- in a format of the reader's own (versioned by its first byte), for a later differential backup's import; NULL for a row with none (a `text` / `ntext` / `image` value updated to NULL keeps its place off row, so its row has a map). It maps a value's tree as the row points to it: a value read as NULL because a page of it became live while the backup ran (see [A backup taken under writes](#a-backup-taken-under-writes)) keeps its entry when only its data, not its tree, is on that page |

A ROW- or PAGE-compressed table, or partition, is read like an uncompressed one: the same values, the
same `_mssql_rid`; a PAGE page's values are rebuilt from its anchor record and dictionary, so a row reads
alike on any page, and its changes between two backups (`mssql_backup_table_changes`) are compared by
value, not by its compressed bytes -- a table rebuilt whole is no change. A table with a clustered columnstore index
is read too (its compressed rowgroups column by column, its delta stores as rowstore, its delete bitmaps applied;
its row changes are listed too, [below](#a-clustered-columnstores-row-changes)), within `max_memory`: a rowgroup's segment of more than
64 KiB is read a window at a time, a smaller one whole, and a dictionary its rowgroups share is decoded once.
Each chunk reserves what the task's reader holds; between the scan's calls the reader keeps it, at most what its last
chunk reserved, unreserved. Under `fuzzy := 'warn'` a segment's page that is pending in the backup's copy gives the
rowgroup's rows before it and passes over the rest of the rowgroup. Refused by name: a column the scan
cannot read, when it is named (above); a
value stored off row that cannot fit in half of `max_memory` even with nothing else of the scan
held, or in DuckDB's memory (named by its row's `_mssql_rid`, its page and slot, and its columns and
sizes), or whose stored pieces do not form its tree. A backup taken under writes is read as its data pages hold it, which may differ
from what `RESTORE` makes of it by replaying the log tail: each table says whether it does (next section).

A query's filters skip a clustered columnstore's compressed rowgroups that cannot hold a row they pass: a filter on one
column -- a comparison, a range, `IN` -- against each rowgroup's segment's minimum and maximum, for the numeric, date
and time columns (not strings; `IS NULL` skips none). The filters are still applied to every row read, so the rows are the
same; the rowgroups skipped are not read nor decoded (`duckdb_logs` says how many, at the INFO level).

The oracle lane restores every fixture backup of SQL Server 2017 to 2025 and compares each table's
rows with `mssql_backup_scan`'s, both ways, through `TYPE mssql`.

## A backup taken under writes

A backup of a database that was being written holds each page as it was when the backup copied it,
written by transactions finished or not, and the log from its checkpoint to its end (its *tail*). `RESTORE … WITH RECOVERY`
replays that log: it redoes what was committed after the pages were copied and undoes what was still
open. By default this reader does not replay it: it reads the tail and says, table by table, where its rows
can differ from the restored database's (`recovery := true` replays it: [below](#reading-a-table-as-restore-gives-it)):

- `dirty`: a transaction still open at the backup's end changed the table, and the copies of its
  pages hold a change without its undo (`RESTORE` undoes it). A rollback still under way at the end has
  undone part of its changes: a table whose copies hold every change with its undo, or neither, is not `dirty`;
- `stale`: a committed transaction changed the table after its pages were copied, or on a page the
  backup does not hold (`RESTORE` redoes it); or a rolled-back one changed a page before its copy and
  undid it after (`RESTORE` redoes the undo). A rolled-back transaction whose changes and undo are all
  before a page's copy, or all after it, leaves the copy as `RESTORE` has it;
- `stale+dirty`: both; `consistent`: neither.

```sql
SELECT table_name, fuzzy_status, open_transactions, stale_transactions
FROM mssql_backup_tables('/backups/busy.bak') WHERE fuzzy_status IS DISTINCT FROM 'consistent';
```

`mssql_backup_info` says it for the whole database: `consistent` when no transaction was open at the
end and none committed or rolled back after the checkpoint. A table the status does not name is read as the
restored database holds it in its rows' changes; one it names may differ in the rows those transactions
changed. (The query above keeps a NULL status: the tail could not be read, so nothing is known.)

The status counts the log's row changes -- inserts, deletes and updates of rows, a rollback's undo
included --, a bulk load logged as page images (`INSERT … WITH (TABLOCK)` into a heap) and extents freed
from a table (a small table's `TRUNCATE TABLE`), each also when a transaction rolled back after the copy
undid it (a bulk load's pages freed, a `TRUNCATE`'s extents given back: the table reads `stale` when its copies
hold the load and not that), or is still open (a `TRUNCATE` the
`RESTORE` undoes: the table reads `dirty`). Extents the server frees when it takes emptied pages out of an
index are not counted: no row goes with them. An index rebuilt while the backup ran frees its old
extents as a `TRUNCATE` does, and those are counted, so its table reads `stale` though its rows are the ones `RESTORE` gives. What the
log records otherwise is not counted yet: a large table's `TRUNCATE` (its extents freed later, in the
background), a partition switch and other DDL leave the tables they touched `consistent` (for now),
though `RESTORE` would give them as those left them. A log whose blocks do not follow one another is not
read, as one that ends short of the backup's end.

What a function that reads a table's rows does with one that is not consistent is its `fuzzy :=`
parameter, else the `fuzzy` option of `ATTACH … (TYPE mssql_backup)`, else the `mssql_backup_fuzzy`
setting. `mssql_backup_scan` and an attached backup's tables take it; so do
`mssql_backup_table_changes` / `_insertions` / `_deletions` (each of the two states' tables is checked
against its own backup's tail; under `recovery` there is nothing to check: both states are what RESTORE gives)
and `mssql_backup_catalog` (the base table it reads):

| `fuzzy` | |
|---|---|
| `'warn'` (default) | read it; one WARNING in `duckdb_logs` naming the table and its status |
| `'error'` | refuse it by name -- what an importer that wants only exact rows asks for |
| `'ignore'` | read it, saying nothing |

The status is the one that held on every table of the measurements it was designed from (E3: a flag
from the log tail, not the pages' LSNs, which miss a page copied before it changed), and the oracle
lane checks it against `RESTORE` on every version: every table that differs from the restored one is
flagged, and no table equal to it is. When the tail cannot be read, the listings give NULL for the
status with a WARNING, and a scan with `fuzzy := 'error'` is refused.

The tail is read when a statement first needs it, and once per backup while the backup stays open --
kept by the opened-file cache (`mssql_backup_cache`) or by an `ATTACH`: at the first row of
`mssql_backup_tables` (whatever its columns), for `mssql_backup_info`'s four columns above when they are
selected, or as a scan starts -- not for `DESCRIBE`, `EXPLAIN` or a question about the headers alone.
A scan's WARNING is logged once each time the statement runs. The summary of the tail counts against
`memory_limit` as it is read. A tail that cannot be read is not read again while the backup stays open:
the next statement is given the same reason (unless the file changed under the read).

A page the database took into use while the backup ran has no copy in the data the backup carries: its
content is only in the backup's log tail, which a scan replays only under `recovery := true`. Its table is never
`consistent`. Its other pages are read as for any table that is not -- what was committed when the
backup began is in them -- and the page is passed over: with a WARNING naming it under `'warn'`,
silently under `'ignore'`; `'error'` refuses the table by name. A value stored off row (a `varchar(max)`
past the row, say) on such a page is read as NULL and its row read, with a WARNING of its own under
`'warn'`. `RESTORE` holds its rows and values, and so does a scan with `recovery := true`.
`mssql_backup_catalog` passes such a page over in the same way. The change listing does not, whatever
`fuzzy` says: a row moved onto a page it skipped would read as deleted, so it refuses the table and
names the page.

### Reading a table as RESTORE gives it

`recovery := true` (or the `recovery` option of `ATTACH … (TYPE mssql_backup)`) reads a full backup's tables as
`RESTORE … WITH RECOVERY` gives them: the backup's own log tail is redone over its page copies -- every change made
after a page was copied, by transactions committed, rolled back or still open -- and then the transactions still open
at the backup's end are undone. A bulk load logged as page images, pages taken into use or freed while the backup ran,
a rollback's undo and an open transaction's rows are all given as `RESTORE` gives them. A recovered table has no
fuzzy status to act on: `fuzzy :=` applies only to a table recovery cannot make exact.

```sql
SELECT count(*) FROM mssql_backup_scan('/backups/busy.bak', 'dbo', 'orders', recovery := true, fuzzy := 'error');

ATTACH '/backups/busy.bak' AS busy (TYPE mssql_backup, recovery true);
SELECT count(*) FROM busy.dbo.orders;
```

The oracle lane compares every recovered table with a `RESTORE` of the same backup, row for row and with each heap
row's `_mssql_rid` equal to its `%%physloc%%`: backups taken while three sessions committed, one transaction stayed
open (a savepoint's changes rolled back inside it) and rows were bulk loaded, rolled back, truncated and rebuilt. A
log tail that was not read whole -- one with no record at its checkpoint, or ending short of the backup's end -- is
not recovered: the scan is refused, naming it.

DDL made while the backup ran is recovered too: the catalog is recovered first, so every table is read in the schema
`RESTORE` gives it -- a table created by a transaction the tail commits is there, one dropped is not, a renamed one has
its new name, an `ALTER TABLE` its new columns (a `DESCRIBE` shows them), a `TRUNCATE`, an index rebuilt or a partition
switched as they are at the backup's end; a DDL left open or rolled back is undone. The tail is then read at bind, once
per opened backup. The listings (`mssql_backup_tables`, `_columns`, `_views`, `_schemas`) take `recovery :=` too and
list that catalog (`fuzzy_status` is then `recovered` or `unrecoverable` for a table recovery covers, `unrecoverable`
for one it does not cover wherever the scan says so, below, and `unknown` for a recovered table of a database under
accelerated database recovery whose aborted transactions, or their row versions, could not all be read), and
`mssql_backup_schema_changes(path, recovery := true)` lists what the tail's committed DDL changed -- the backup's copy
against what `RESTORE` gives:

```sql
SELECT change_type, schema_name, name, column_name, sql_type, old_sql_type
FROM mssql_backup_schema_changes('/backups/busy.bak', recovery := true) WHERE NOT is_ms_shipped;
```

Over an attached backup's name (`bk.schema_changes()`, `bk.tables()`, `mssql_backup_scan('bk', …)`) every function
takes the ATTACH's `recovery` unless its own `recovery :=` says otherwise.

A table recovery cannot make exact is *unrecoverable*, with the reason, and the other tables are recovered; under
`fuzzy := 'error'` a scan of it is refused by name, under `'warn'` it is read as the backup copied it -- in the schema
the copy holds -- with a WARNING. That is a table:

- whose catalog rows recovery cannot make exact (a catalog table's record it cannot apply, a layout it does not read);
- that recovery does not cover (below) and whose schema the tail changed -- an `ALTER`, a `REBUILD` (an XML index's
  nodes rebuilt), a `TRUNCATE` that gave it new storage -- or that the tail made: as copied it is not what `RESTORE`
  gives;
- that recovery does not cover, in a log version: its pages as copied are its base's, of another time;
- whose storage the recovered catalog lists none of (a catalog table recovery could not make exact beside a new one);
- where a transaction still open at the backup's end deleted a row whose ghost is gone -- or was taken by a row of
  the same key in another case or with trailing spaces --, and the clustered key has a string or `sql_variant` column:
  undo puts such a row back in the index's order, and a collation's order is not reproduced. Every other key form is
  undone by its key -- variable-length, a non-unique index's uniquifier, nullable, descending, bit, and every fixed
  type in the server's order;
- whose tail holds what recovery cannot apply or undo exactly: an operation of unknown effect on its rows, a page
  split under way at the backup's end, a record that does not fit its page, a changed page the backup holds no copy
  of, a copied record that does not read, a PFS record outside its page's interval, or a change by a transaction with
  no `BEGIN` in the tail and no end.

Under `fuzzy := 'ignore'` an unrecoverable table is read as copied with no WARNING: `'ignore'` asks not to be told.

`ATTACH … (TYPE mssql_backup, recovery true)` recovers the tail at the ATTACH, so a backup whose tail cannot be
recovered at all (a differential, a log backup, a log that does not read) is refused there, with why; attached without
`recovery` it is read as copied.

A database with accelerated database recovery (ADR, SQL Server 2019 and later) leaves the rows of aborted transactions
on its pages, and finds the row before them in its version store. Recovery, the log versions of a history and the change
functions read such a database as `RESTORE` gives it, whatever the order of committed and aborted transactions over a
table, also where ADR was turned on or off between two backups of the chain.

`row_count` is the catalog's count there, and that one is not always right: a rollback leaves it wrong until the
server's version cleaner has run, and in a heap the cleaner itself can leave it wrong for good (measured on 2022: 1,364
for 2,000 rows, `sys.partitions.rows` the same). A table with rows of aborted transactions on its pages has `row_count`
NULL, an indexed view's too; a clustered columnstore's rows are counted instead. One of more than 64 pages (0.5 MB)
loaded or rebuilt shortly before the backup (a log version's: the data backup it starts from) can be NULL without having
any, when a transaction whose rows were left so was aborted: until the version cleaner has passed, which it had within a
minute on 2022 and 2025 (20 tables just loaded: all NULL in a backup taken at once, none a minute later).
`SELECT count(*)` is exact.

A table recovery does not cover -- an internal table (an XML index's nodes, Query Store's), a clustered columnstore whose delete bitmap the tail changed -- is read as the
backup copied it, in the copy's schema (an attached backup's entry describes it so), which is exact when the tail did
not change it: its status above decides, as without `recovery`, and a refusal under `fuzzy := 'error'` says why it was
not recovered. The catalog's own tables are recovered first. One recovery cannot make exact is read as copied when it
is one of those that say how a table is stored (the tables its changes touch are then unrecoverable, as above); any
other refuses the whole recovery with why, where the final catalog reads it, rather than mix its copied rows into the
catalog.

A differential (`diff :=`, or a history's version that is one) is recovered as `RESTORE` of the pair gives it -- the
full `WITH NORECOVERY`, the differential `WITH RECOVERY` --: the differential's own tail over the pages the pair
holds, the transactions open at its end undone (the full's tail needs no redo: every page it changed is the
differential's copy). A log backup holds no pages and is not recovered. The tail is read once per backup while the backup stays open (the opened-file cache or an
`ATTACH`), and what is kept of it is where to read again, not copies of what the backup holds: the catalog is recovered
first, at the first statement that binds under `recovery` or at the `ATTACH`, then each table alone, from its own log
records, when a statement first binds it -- a table nobody reads is never recovered. An `ATTACH … (recovery true)`
recovers at once only the tables whose schema the tail changed (to describe them as they are read); a listing under
`recovery` (`mssql_backup_tables`, `bk.tables()`) recovers every table it lists, to say each one's status. What recovery holds
counts against `memory_limit`.
Under an `ATTACH … (recovery true)` the scans, the listings (`bk.tables()` and its `fuzzy_status`), `bk.schema_changes()`
and the row change listing (`bk.table_changes()`, [below](#row-changes)) read the recovered catalog
and pages; the log listing reads the backup's copies.

### The log a backup carries

The tail's transactions and records can be read too, with no server, as `fn_dump_dblog` lists them --
a data backup's tail, or a log backup's whole log:

```sql
-- each transaction: its name, its state at the backup's end, the tables it changed and its effect on them
SELECT transaction_id, name, status, after_checkpoint, tables
FROM mssql_backup_transactions('/backups/busy.bak');

-- each record, its contents a VARIANT: an inserted or deleted row's columns, a modified row's bytes
SELECT lsn, operation, table_name, contents
FROM mssql_backup_transaction_records('/backups/busy.bak') WHERE transaction_status = 'open';
```

`mssql_backup_transactions` has one row per transaction: `transaction_id` (as `fn_dblog` prints it),
`name` (`user_transaction`, `UPDATE`, a name given to `BEGIN TRANSACTION`), `status` (`open`,
`committed`, `rolled back`, or `no begin`: in a data backup's tail the system's work, in a log backup also
a transaction begun in an earlier log), `begin_lsn`, `end_lsn`, `records`,
`row_operations`, `after_checkpoint` (a row changed after the backup's checkpoint, or extents set after it by a
transaction that changed rows), and `tables`, each
with its `schema_name`, `table_name`, `index_id`, `allocation_unit` and its `effect` (`dirty`, `stale`,
or NULL when the page copies are what `RESTORE` gives). `tables` is worked out only when it is selected: the
log is read again for it. The pages a transaction changed are in `mssql_backup_transaction_records`, one row per
record.

`mssql_backup_transaction_records` has one row per record: `lsn`, `previous_lsn` (the transaction's
record before it), `operation` and `context` (`fn_dblog`'s names, `LOP_INSERT_ROWS`, `LCX_CLUSTERED`),
`transaction_id`, `transaction_status`, `page`, `slot`, `allocation_unit`, `schema_name`, `table_name`,
`index_id`, and `contents`:

| operation | `contents` |
|---|---|
| `LOP_INSERT_ROWS` | `{rows: [...]}`: the rows inserted (a page split moves many in one record), each a struct of the table's columns as `mssql_backup_scan` reads them -- but a `geometry` / `geography` value as its ISO WKB (a `BLOB`, the curves included: the records have no WARNING to say a NULL) |
| `LOP_DELETE_ROWS` | `{row: {...}}`: the row deleted, as it was (NULL when the record logs none) |
| `LOP_MODIFY_ROW` | `{offset, size, before, after}`: the bytes changed in the row |
| `LOP_MODIFY_COLUMNS` | `{ranges: [{offset, before, after}, ...]}` |
| `LOP_BEGIN_XACT` | `{name}` |
| others | `{elements: [...]}`: the record's contents as bytes |

A row is given as bytes, with `undecoded` saying why, when it is not a base table's row (an index's, a
LOB fragment), its values are stored off row (their pages are the backup's, not the record's moment),
or it is ROW- or PAGE-compressed (for now). The names of tables need the backup's catalog: a log backup's
records, and a differential's given without its full, name allocation units only. Both are on an
attached backup as `b.transactions()` and `b.transaction_records()`, with `version :=` / `as_of :=`.
A transaction's state is known only at the log's end, so a listing that selects `transaction_status`
reads the whole log before its first row; one that does not (and does not `SELECT *`) streams from the
start, and `contents` is decoded only when selected.
The oracle lane compares every record with `fn_dump_dblog` over the same files on SQL Server 2017-2025.

Over object storage the log is read ahead of its parsing: two waves of up to 128 MiB each (a sixteenth of
`memory_limit` at most), the next fetched while this one is parsed and held in DuckDB's external file cache until
the reads pass it, whatever the log's length; a striped backup's files share those two waves, each a
part of them (at least a 2 MiB piece each). It needs a remote file whose reads that cache keeps (on by default);
with the cache off, DuckDB's `threads` at 1, or a scan's `max_threads := 1`, the log is read one chunk at a time. Measured on a 531 MB log
backup behind 100 ms each way: its transactions listed in 4.8 s, 31.6 s before.
The waves stay pinned while a consumer of `mssql_backup_transaction_records` is slow between its chunks: up to an
eighth of `memory_limit` (under a limit below about 100 MiB, a few waves of 2 MiB), counted by DuckDB's buffer
manager, beside the 4 MiB chunk the listing reserves itself.

## A differential over its full

A differential backup holds only the pages that changed since its full backup, so it is read over
that full: `diff :=` names it.

```sql
SELECT count(*) FROM mssql_backup_scan('/backups/sales_full.bak', 'dbo', 'orders',
                                       diff := '/backups/sales_diff_1500.bak');
SELECT table_name, row_count FROM mssql_backup_tables('/backups/sales_full.bak',
                                                      diff := '/backups/sales_diff_1500.bak');
ATTACH '/backups/sales_full.bak' AS b (TYPE mssql_backup, diff '/backups/sales_diff_1500.bak');
```

For a differential taken while the database had no writes at all, from its start to its end, the
result is what `RESTORE`
of the full `WITH NORECOVERY`, then of the differential `WITH RECOVERY`, gives: rows changed, added and
deleted since the full, tables created, dropped and truncated, columns added and dropped. Taken under
writes, it is the data pages as the differential stored them: `RESTORE … WITH RECOVERY` also replays the
backup's log tail and rolls back what was uncommitted, which this reader does not (yet), so the two may
differ there, as for a full taken under writes (above). A differential is cumulative since its
full, so a day of hourly differentials needs no chain: the state at 15:00 is the full plus the 15:00
differential alone. Every function takes `diff :=` but `mssql_backup_info`, which describes one backup.

It must be that full's differential: the full named is the one the differential names as its base,
and a copy-only full never is (with a full F, a copy-only C after it and a differential D, D goes over F:
`diff :=` beside C is refused, naming F's backup set). A differential over another backup set, of
another database, a full or a log given as `diff :=`, and a differential given as the path are refused,
each naming the files.

## Backups that leave data files out

A partial backup (`BACKUP DATABASE … READ_WRITE_FILEGROUPS`), a filegroup backup (`FILEGROUP = …`) and a file
backup (`FILE = …`) carry some of the database's data files. One that carries the primary data file, where the
catalog of the tables is, reads as a full does, for what it carries:

- a table whose rows are all in files left out is listed by `mssql_backup_tables` with `decodable` false and a
  `reason` naming the file and its filegroup, and reading it is an error with the same words;
- a partitioned table some of whose partitions are in such files gives the rows of the others, with a WARNING
  naming the partitions that are not here;
- of a filegroup of several files only some of which the backup has, the pages in those are read, with a WARNING
  for the pages in the others; `reason` says beforehand that it may be so;
- a value stored off row in a file left out (`TEXTIMAGE_ON` another filegroup) is NULL, its row read, with a
  WARNING; so is a FILESTREAM value whose container is left out;
- `rows_left_out` in `mssql_backup_tables` marks every such table; `fuzzy := 'error'` refuses it, and
  `fuzzy := 'ignore'` reads what the backup has without a WARNING;
- a nonclustered index there makes no difference: no scan reads one.

A partial differential reads over its partial backup (`diff :=`), and a partial backup, its differential and the log
backups after them are a history like any other. In a history, a read-only file a partial backup leaves out is read from another backup among the files that has it: a
full, a filegroup's, a partial one that names it, or a differential with its full. It must be the same file, read-only
since the same point; a file made read-write and read-only again since is not
taken from an older backup, and a differential counts only with the backup its changes to that file are since. After the
database was restored and changed again, the backups of before and after the restore share only the files that were
read-only since before the point it was restored to, and only when a backup among the files was taken after that
restore, since it is the one that records it. Give the
backups of the read-only filegroups beside the partial ones and every version is the whole database:

```sql
ATTACH 's3://backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);
SELECT snapshot_id, backup_type, full_files, part_files FROM sales.snapshots();
```

`part_files` lists the backups a version's files are read from beside its own. A supplier that arrives later joins at the
next refresh. After a full backup of the whole database, a partial one with a file nothing supplies is left out of the
history with a WARNING.

Between two states of a history that lacks files the change functions compare what both carry: a table in a read-only filegroup left out by both is not listed as
changed, and a changed row's value stored there is NULL in its images. A table that is in part in files left out is
compared for the partitions both carry, with a WARNING; one of a filegroup carried in part may be refused by name.
A row that an UPDATE of its partitioning column moved between a partition one of the backups leaves out and one both carry
cannot be told from a deleted or an inserted one, and is listed so: the WARNING says it, under `fuzzy := 'ignore'` too, and
`mssql_backup_changed_tables` gives such a table the `status` `unknown` (under `recovery := true`) and the `reason`.
`mssql_backup_apply` skips a table with `rows_left_out`, naming it, and keeps the rows the lake has.

A file or filegroup backup that is not `COPY_ONLY` becomes the base of its files' later changes, so a differential of
the whole database after it lies over several backups: its full and each of those. Give them all as a history;
`part_files` lists the others. While one of them is missing the differential is left out with a WARNING that names the
file whose base it is.

Files or filegroups backed up one by one (`FILEGROUP = …` in turn, a night each) are brought to one point by the log
backups, as `RESTORE` brings them. Give them and the log backups as a history: where no full or differential backup of
the whole database reaches a log backup without a hole, its version reads the primary data file from its newest backup
and every other file from the newest of its own that ends by that version's end, a file's differential over its base
included, and applies the log to each from where its backup ended. `part_files` lists them:

```sql
SELECT snapshot_id, full_files, part_files, log_files FROM mssql_backup_snapshots('/backups/sales/*');
```

The log backups must run without a hole from the one that holds the end of the oldest of these backups. A file whose
backups the log does not reach is left out, its tables named as above and a WARNING naming its backup, the first version
without it and where the log breaks; a later backup of it, or the missing log backup, joins at the next refresh. Beside a full backup of the whole database such a version is not made at all: the
log backup is left out with a WARNING. A file outside PRIMARY added since the oldest of the backups needs none of its
own: the log has all of it. The primary data file's backup by itself is a version with only its own files. A point in
time (`snapshot_time`, `as_of`) takes the backups that end by it. The change functions want `start_version` for a
version whose full is a backup of the primary data file alone and is no version itself.

## Attaching a backup

A full backup can be attached as a read-only catalog, its schemas and every table DuckDB entries -- the
user tables, and in schema `sys` the system and internal ones ([System and internal tables](#system-and-internal-tables)):

```sql
ATTACH '/backups/sales_full.bak' AS bk (TYPE mssql_backup);
SHOW ALL TABLES;
SELECT count(*) FROM bk.dbo.orders;
SELECT o.id, c.name FROM bk.sales.orders o JOIN bk.sales.customers c ON c.id = o.customer_id;
```

A table reads as `mssql_backup_scan` reads it -- the same columns and types, the virtual
`_mssql_page`, `_mssql_rid`, `_mssql_page_lsn` and `_mssql_lob` included -- and `dbo` is the default
schema (`bk.orders`, `USE bk`). Views are not entries: their definitions are T-SQL, which DuckDB does
not run (`mssql_backup_views` lists them). Without `history`, a log or differential backup is refused
at `ATTACH` (a differential goes beside its full, `diff`).

It is always read-only, whatever the options say: `CREATE`, `INSERT`, `UPDATE`, `DELETE`, `ALTER`,
`DROP` and `COPY … FROM` are refused.

| ATTACH option | Description |
|---|---|
| `schema_filter` | A regex: only the schemas it matches (case-insensitive, a partial match: `^sales$` for one) |
| `table_filter` | A regex: only the tables and views it matches |
| `schema_exclude` | A regex: the schemas it matches are left out |
| `table_exclude` | A regex: the tables and views it matches are left out |
| `diff` | A differential backup to read over the attached full ([above](#a-differential-over-its-full)) |
| `history`, `snapshot_version`, `snapshot_time` | A history of backups ([below](#a-history-of-backups)) |
| `fuzzy` | What a scan of its tables -- and the change listing or `mssql_backup_catalog` over its name -- does with one that is not consistent: `'warn'`, `'error'` or `'ignore'` ([above](#a-backup-taken-under-writes)); unset, the `mssql_backup_fuzzy` setting |
| `recovery` | Its tables read as `RESTORE … WITH RECOVERY` gives them, in the schema it gives them ([above](#reading-a-table-as-restore-gives-it)); every function over its name too (`mssql_backup_scan`, the listings, `schema_changes`, `table_changes`), unless the call's `recovery :=` says otherwise. A boolean (or a string that casts to one). Default false |
| `geometry_as` | What its `geometry` / `geography` columns are read as: `'geometry'` (the default), `'wkb'` or `'native'`, as `TYPE mssql`'s option ([above](#rows)); a call's `geometry_as :=` wins over it |
| `json_as` | What its `json` columns (SQL Server 2025) are read as: `'json'` (the default, the server's text) or `'variant'` ([above](#rows)); a call's `json_as :=` wins over it |
| `strict_layout` | Find a compressed or encrypted backup's blocks by walking its chain rather than by resync ([below](#finding-blocks-in-a-compressed-backup)); unset, the `mssql_backup_strict_layout` setting at ATTACH. A call naming the attached backup cannot ask for the other layout, and one attached under the setting's false is refused once the setting is true |
| `datetime2_7_as` | What its `datetime2(7)` columns are read as: `'timestamp_ns'` or `'timestamp'`, as `TYPE mssql`'s option ([above](#rows)); unset, the `mssql_datetime2_7_as` setting at ATTACH; a call's `datetime2_7_as :=` wins over it |
| `sweep` | Read the backup's compressed data whole as parallel ranges when it is opened, every block placed: for reading every table ([below](#reading-every-table)); unset, the `mssql_backup_sweep` setting at ATTACH, for every version of a history |

The filters work as `TYPE mssql`'s. An object is kept when it passes the filter -- it matches it, or
no filter is given -- and does not match the exclusion, so an exclusion alone keeps everything else:

```sql
ATTACH '/backups/sales_full.bak' AS sales (TYPE mssql_backup, schema_filter '^sales$',
                                           table_exclude '^(audit_log|staging_.*)$');
```

The `ATTACH` still reads the backup's headers, page index and system tables whole; what the filters
keep small is the catalog built from them -- the tables' and views' descriptions and the entries --,
which on a database of many objects is most of the `ATTACH`'s time and memory. Any other option is
refused by name.

The `ATTACH` opens the backup and builds its catalog once (`ATTACH OR REPLACE` does it again); a
table's pages are listed at its first scan and kept for the next.

Names are the backup's, quoted in DuckDB where they need it: `bk."my schema"."q]t'x"`, `"v'"`,
`"r.x"`. A case-sensitive database may hold columns whose names differ only in case (`Id`, `ID`,
`id`), which no DuckDB table can (its names are case-insensitive, quoted or not): they are read as
`Id`, `ID_1`, `id_2` -- the first suffix no column of the table is named, so a real column keeps its
own -- by the catalog and `mssql_backup_scan` alike. `mssql_backup_columns` gives that name as
`duckdb_name` beside the backup's `column_name`. Tables and schemas that differ only in case are
entries of their own, found by the exact name.

The file functions take the attached name in place of a path:

```sql
SELECT * FROM mssql_backup_scan('bk', 'dbo', 'orders', max_threads := 2);
SELECT table_name, row_count FROM mssql_backup_tables('bk');
```

Every statement opens the files again and checks each one against what the `ATTACH` opened: a file
whose size or modification time changed since is refused (`DETACH` it and `ATTACH` it again).

### Memory-optimized tables

A memory-optimized table (In-Memory OLTP) reads as `RESTORE` gives it, from a full, a differential or, in a history, a
log backup's version: the checkpoint files the data backup carries, then every transaction its log and the logs after it
commit, with `recovery := true` or without. Its row changes are listed between any two versions as any table's are.
`mssql_backup_tables` marks it `is_memory_optimized`, its `row_count` NULL (the database's catalog holds none). A
`SCHEMA_ONLY` table has no rows, as after a `RESTORE`.

The memory-optimized tables of a SQL Server 2014 backup are not read yet: `mssql_backup_tables` says `decodable` false
with the reason, and the other tables are read.

## A history of backups

A database backed up as a full a day and a differential an hour is a history of states, one an hour.
`history true` attaches every backup a glob or list names as one catalog, and DuckDB's `AT` reads any
state of it, as a DuckLake's snapshots are read:

```sql
ATTACH 's3://backups/sales/*.bak' AS b (TYPE mssql_backup, history true);
FROM b.snapshots();
SELECT count(*) FROM b.dbo.orders;                                         -- the latest state
SELECT count(*) FROM b.dbo.orders AT (VERSION => 42);
SELECT count(*) FROM b.dbo.orders AT (TIMESTAMP => TIMESTAMP '2026-11-17 15:30');
```

Each full backup is a version, and so is each differential over a full among the files, numbered from
1 in the order they finished (two in one second by their last LSN). So is each log backup reachable from
one of them: its base is the nearest full or differential that ends at or before it, and from there the
log backups run without a gap (each begins where the one before ends) up to it. Its state is the one
`RESTORE … WITH NORECOVERY` of its base and each log backup of its path, `WITH RECOVERY` at the last,
gives: the log of the path redone over the base's pages, one log across the files, and the transactions
open at its end undone (see [Reading a table as RESTORE gives it](#reading-a-table-as-restore-gives-it)).
So it is read under recovery only -- an attached history's `recovery true`, or over files a scan's or a
listing's `recovery := true` --, and then the default version and `AT (TIMESTAMP => t)` reach it too (when
the latest cannot be read -- a log not read whole, a damaged backup --, the default is the newest version found that
can be, with a WARNING); without recovery it is listed and refused by name, and they keep to the full and differential
versions. A table recovery cannot make exact in it is refused by name, never read as its base's copy. A log backup taken under `BULK_LOGGED` carries
the pages its minimally logged operations wrote (`SELECT … INTO`, `INSERT … WITH (TABLOCK)`), which its log
has no record of: they are read from it, as a differential's pages are over its full. `AT (VERSION => n)` reads
the n-th -- a place among the versions of the files listed now, not a name to keep (to name a state
later keep its backups, as `snapshot_version` does: below); `AT (TIMESTAMP => t)` the last one finished
at or before `t`, or under recovery, with log backups, the state at `t` itself (below). Times are compared
with the backups' as `RESTORE HEADERONLY` gives them:
the server's local time, so a `TIMESTAMPTZ` is taken in the session's time zone, and the hour a clock is
set back in is ambiguous. Two versions can be read in one query. A version this catalog does not have is an error, also when the catalog is only on
the `search_path`. A version's catalog is built at its first read and kept while the history has the
version (a refresh that no longer finds its files lets it go, once no transaction reading it is open);
while the opened-file cache keeps it, the full a day's differentials lie over is indexed once for all of
them. A name with no schema (`b.orders`) is looked up in `dbo`, or, where the filters hid it, in the first schema
they kept when the backup was attached (`dbo` where they kept none), whatever `AT` names.

The file functions are the catalog's own too, as a DuckLake's: `b.snapshots()`, `b.refresh()`, and
`b.info()`, `b.schemas()`, `b.tables()`, `b.views()` (the views' T-SQL definitions) and `b.columns()`,
each taking `version :=` or `as_of :=` (`FROM b.tables(version := 3)`). They are
`mssql_backup_<name>('b', …)`, which reads the same. When the filters keep nothing they still answer,
with no rows.

`mssql_backup_snapshots('b')` -- or `b.snapshots()` -- lists the versions: `snapshot_id`,
`snapshot_time` (the finish), `backup_type` (`full`, `differential`, `log`), `is_copy_only`, `backup_start_date`, the
LSNs `first_lsn`, `last_lsn`, `checkpoint_lsn`, `database_backup_lsn` and `differential_base_lsn` (of the version's last
backup: a differential's own, a log version's log backup), the backup set GUIDs, `recovery_fork_id`, `family_guid`,
`history_break` (another lineage than the version before -- another
recovery fork or another family GUID: the database restored or recreated between them), `is_default`, `database_name` and the files (`full_files`,
`diff_files` -- a log version's base -- and `log_files`, the log backups from the base to it), and each one's backup
set in its files (`full_position`, `diff_position`, `log_positions`: see
[Files of several backup sets](#files-of-several-backup-sets)), and `part_files`, the backups that supply the data files
the version's own leaves out (NULL when it has them all). It takes
files too, with no `ATTACH`, reading each one's header only.

A tail-log backup is a version like any other log backup: the one taken `WITH NORECOVERY` before a restore, and one
taken `WITH NO_TRUNCATE` of a damaged database (`mssql_backup_info`'s `has_incomplete_metadata`), read as `RESTORE`
gives it. Across a restore's new recovery fork (`history_break`) every table reloads: the change functions list every
row of the newer state as an insert.

The `ATTACH` reads every file's header, one after another, and the default version's pages; nothing
else until a version is read. Left out with a WARNING in `duckdb_logs`: a log backup no base reaches
(one before every full among the files, or past a gap in the log backups with no full or differential
after the gap and before it; one across a restore's recovery fork point, and those after it until a full
or differential taken after the restore is among the files), a differential whose full is
not among the files, a striped backup missing a file, a copy of a file beside it (the same backup, read
once), a file, filegroup or partial backup after a full of the whole database, when no other backup supplies the files it
lacks (it is no state of the whole database; the WARNING names its files;
[before such a full](#backups-that-leave-data-files-out) it is a version), a file that is not a backup the reader reads (one still being written or copied in, appended
sets), and a backup of another database than the history's. A backup left out because files of it are
missing joins the history at the refresh that finds them, and so does an encrypted backup left out for
want of its key once a secret holds it, and a file read again once it is whole; a file removed between
the folder's listing and its read is simply not among the files. The history's database is its newest
full backup's (another name and family GUID is another database), and a refresh keeps it while backups
of it are among the files; a database recreated under its name is one history, with `history_break`
where it was. Only when no full backup of it can be read is the whole `ATTACH` refused. A file that changed since
the `ATTACH` is refused when its version is read, until the history is read again. New backups are
taken in on their own ([below](#new-backups-in-the-folder)) and at once by `CALL b.refresh()`
(`mssql_backup_refresh('b')`): the glob is expanded again and the headers
of the new or changed files read (a file whose server gives no ETag or modification time is read every
time), and the default version opened; a version already read keeps its catalog, a file moved or
rewritten makes its version a new one. A version named by number or time (or the default one, with no
`AT`) is resolved when a query is bound -- to its backups and their files -- and the query reads those to
its end, through the catalog or a file function on its name alike. A transaction keeps the versions its first
use of the catalog saw: a check or another connection's refresh meanwhile reaches the next transaction, its own
refresh its next query. `snapshot_version` / `snapshot_time` choose
a version by its backups, which it stays across a refresh (if its files are gone, the latest is read,
with a WARNING). A version's number is its place among the versions of the files listed now, so a
backup added that finished earlier than others (a full found for a differential left out, say) moves
the later ones, as do log backups among the files, which are versions in that order too; an importer
resuming by number would skip it, and one resuming by the files it applied, or by time with a look for
versions that arrived late, does not. The headers are read 64 files at a time.

| ATTACH option | Description |
|---|---|
| `history` | Every backup the path names, as the catalog's versions |
| `snapshot_version` | The version read without `AT` (the latest by default) |
| `snapshot_time` | The state read without `AT`: the one `AT (TIMESTAMP => t)` reads |
| `cache_ttl` | Seconds between checks of the folder for new backups; 0 never checks (only with `history`; unset, the setting `mssql_backup_cache_ttl`, 300) |

#### New backups in the folder

Attach the folder once, and it stays up to date while backups are added to it and removed. The first query of a
transaction (a query outside one is a transaction of its own) lists the files again when the last check is older than
`cache_ttl` seconds. Nothing runs in the background, and between checks nothing is listed.

```sql
ATTACH '/backups/sales/*' AS b (TYPE mssql_backup, history true, recovery true, cache_ttl 60);
SELECT count(*) FROM b.dbo.orders;   -- the latest state, at most a minute behind the folder
```

- **A backup still being written or copied is not taken.** On a local disk or a mounted share a new or changed file is
  taken once nothing has modified it for 60 seconds, by its time or by the checks themselves (a file whose time is
  ahead of this machine's clock). While a backup is appended to a file, the sets that file held stay versions; those of
  a compressed file are read again once the backup is done, and refused until then. An
  object store shows an object when it is whole, so one there is taken at once. `ATTACH` and `CALL b.refresh()` take
  every file at once: call the refresh when the backup job is done and you do not want to wait. A copy that stalls for
  longer than that, or one that restores the file's old time before it is done, can still be met half-written: a file
  that does not read as a finished backup is left out with a WARNING and tried again at each check.
- **A file written over in place** (`WITH INIT`) takes its old backup's version with it: the start of every local file is
  read again at a check, so this is seen even when the file's size and time have not moved.
- **A gap in the log chain**, when a file is removed or arrives out of order, leaves the versions after it out with a
  WARNING. They come back with the missing file.
- **A backup that lists but does not read** (damaged, or copied with a hole) is a version refused when it is named. The
  newest version that reads becomes the one read without `AT`, with a WARNING, at the `ATTACH` too; the other new files are taken. The latest is
  tried again at later checks.
- **A version's number can change at a check.** It is the version's place among the files there now, so when a retention
  job deletes the oldest backup, or an older one arrives late, `AT (VERSION => 5)` names another backup in the next
  transaction. The check says so in a WARNING, with the old and the new numbers. `AT (TIMESTAMP => t)` does not depend on the
  numbers: it is the same state while the backups it is read from are there, and none finished between it and `t` arrives
  late. Or find a version's number by its `backup_set_guid` in `b.snapshots()` within the same transaction, or set
  `cache_ttl 0`.
- **A file removed** takes its versions away at the next check. A transaction still open keeps them listed, but reading
  one needs its file.
- **A folder that cannot be listed** (a share offline) keeps the versions listed before, with a WARNING;
  `CALL b.refresh()` reports the error.
- A WARNING, in `duckdb_logs`, is given when the problem is first met, and again only when what it says changes.
- One query makes the check; others running meanwhile read the versions listed before it.
- **In an object store** a check that finds nothing changed costs one listing (one request per 1000 objects): a file is
  opened again only when its size, ETag or time in the listing is another. A file left out, or read only in part, is
  opened at every check; so is every file where the store's listing has no ETag, or with
  `validate_external_file_cache` off.
- **A version nobody has read for `cache_ttl` seconds**, other than the one read without `AT`, lets go of its catalog at
  the next check that reads the folder, and builds it again when it is read. What DuckDB has cached of its files stays
  while `memory_limit` leaves room for it.

**A point in time.** Under recovery a history with log backups is read at any moment they cover:
`AT (TIMESTAMP => t)`, `as_of := t` and `snapshot_time` give the state `RESTORE … WITH STOPAT = 't'` gives,
between two backups as well as at one. A transaction that began before `t` and had not committed by it is
undone. `t` is rounded to 1/300 of a second, as `STOPAT`'s `datetime` is.

```sql
ATTACH 's3://backups/sales/*' AS b (TYPE mssql_backup, history true, recovery true);
-- the rows a statement deleted at 15:30:12
SELECT * FROM b.dbo.orders AT (TIMESTAMP => TIMESTAMP '2026-11-17 15:30:11')
EXCEPT SELECT * FROM b.dbo.orders;
```

- Where the files do not reach `t` (past the last log backup, or a log backup missing before it), the last
  version finished by `t` is read, with a WARNING. A `t` before the first backup is an error.
- Inside a log backup that holds bulk-logged changes no point can be read, as `RESTORE` refuses it; the error
  names the versions before and after.
- A version's `snapshot_time` is in whole seconds, so given as `t` it names a moment up to a second before that
  version: name the version itself with `AT (VERSION => n)`.
- The change functions take a time as the last full or differential version finished by it.

Without `history` the backup attached is a history of its own: a full is version 1; a full with its
`diff` is version 1, the full, and version 2, with the differential.

The file functions take `version :=` or `as_of :=`, over an attached name or over files (which reads
every file's header again on every call, so a long history is better attached):

```sql
SELECT table_name, row_count FROM mssql_backup_tables('b', version := 3);
SELECT count(*) FROM mssql_backup_scan('/backups/sales/*.bak', 'dbo', 'orders',
                                       as_of := TIMESTAMP '2026-11-17 15:30');
```

To keep a DuckLake in step with such a history, a snapshot per backup, see
[Backups into DuckLake](ducklake-import.md).

## Changes between two states

`mssql_backup_schema_changes` gives what changed in the schema from one state of a history to another,
as an importer applies it before the rows -- compared by object id and column id, so a rename is a
rename. Every table is compared, the system and internal ones of schema `sys` too: each row carries the
object's `type` (`U` a user table, `S` a system base table, `IT` an internal one, `V` a view) and
`is_ms_shipped`, and an importer that mirrors only the user's objects keeps `WHERE NOT is_ms_shipped`.
Across a history break every table is a reload, the hundred-odd of schema `sys` with them:

```sql
FROM b.schema_changes(start_version := 41, end_version := 42);
FROM mssql_backup_schema_changes('b', start_version := TIMESTAMP '2026-11-17 14:00');
FROM mssql_backup_schema_changes('/backups/sales_full.bak', diff := '/backups/sales_diff.bak');
```

| `change_type` | When |
|---|---|
| `table_created`, `table_dropped`, `table_renamed` | as they say |
| `table_truncated` | `TRUNCATE` (the partition's pages all freed: its allocation starts anew, or not at all; a `DELETE` of every row or a shrink is no truncation), with the `partitions` concerned |
| `partition_switched_out` | a partition's rows moved to another table that the newer state still has (a sliding window's `SWITCH OUT`), by its old partition number |
| `table_reload` | the table is to be read whole: recreated under a new object id, a partition switched in from another table where it held rows or pages (its pages are not rewritten, so they cannot be told apart by their LSNs; the empty partition a `SWITCH OUT` trades back to the table it empties is none: rows put in it since are on pages written since), a clustered columnstore rebuilt (its rows' keys hold their rowset, which a `REBUILD` replaces; `partitions` then names the rebuilt partitions by the newer state's numbers where it can tell them, NULL where it cannot), a table made a clustered columnstore or no longer one, or the database restored or recreated between the two states (`reason` says which) |
| `column_added`, `column_dropped`, `column_renamed`, `column_type_changed`, `column_nullability_changed` | with the old and new name, type and nullability; the type of a column under Always Encrypted ends in ` ENCRYPTED` (`int ENCRYPTED`), so that turning it on or off is a type change |
| `table_key_changed` | the key an import matches the table's rows by (`mssql_backup_indexes`' `is_row_key`, spec 089 D4) is on other columns in the newer state, or one of its columns has another type (the values an import holds may no longer match). `keys := MAP {object_id: [column ids]}` (the older state's object ids) gives the key an importer already matches a table by: that key is kept while a usable unique index of the newer state is on exactly its columns, though another index would be picked first there (a unique index made again, one added, a unique clustered index added beside the primary key), and the event comes only when it is no longer a key -- the newer state's pick is then the new key; an empty list (a table matched by `_mssql_rid`) has the event while the newer state has a key. `key_columns` and `old_key_columns` list the key's columns in key order, each its `column_id`, `name` and `duckdb_name` (the name the scan reads it under) -- an empty list for a table with none, NULL for every other event and for a state whose index rows a copy taken under writes holds twice (its key not judged) -- and `reason` says which index each key is. A key re-created on the same columns, or a key column renamed, is none. A table reloaded (`table_reload`) re-picks its key anyway: one recreated under a new object id, or across a history break, has no key event |
| `view_created`, `view_dropped`, `view_renamed`, `view_definition_changed`, `view_indexed`, `view_unindexed` | with the old and new T-SQL, which the lake keeps though it cannot run it |

The rows come in the order an importer applies them: the tables' reloads and drops, then each kept
table's rename, truncation, switch, columns (renames, drops, additions, type and nullability changes) and
key change, then the tables created, then the views. `start_version` / `end_version` take a version's number or a
time; with neither, the default version against its full alone. One state gives no rows, not an error,
so an importer can ask on every backup. An index rebuild, a partition `MERGE` or `SPLIT` and a switch to
a table since dropped are no event: their pages are written anew, or their rows are gone, and the row
changes see them. A clustered columnstore's rebuild is the exception: its rows have no pages, they are
keyed by their rowgroup in their rowset, so a `REBUILD` (of the index or of a partition) gives every row
of the partitions it rebuilt a new key -- a `table_reload`. It is read from the rowsets: rows that left
rowsets no table keeps and arrived in rowsets no table had. When they left and arrived under the same
partition numbers, `partitions` names them (the newer state's numbers); when the numbers differ -- a
`REBUILD` in the window of a `MERGE` or `SPLIT` that renumbered its partition, the index made anew on
another scheme, a switch out beside a switch in -- `partitions` is NULL, the whole table. A partition
switched out to a table since dropped and loaded again reads as a rebuild of it. Either way `partitions`
is advisory: `mssql_backup_table_changes` reads any reload's newer state whole. A table made a clustered
columnstore, or one no longer (with rows or without), is a `table_reload` of the whole table: every key
changes form. A columnstore's internal rowsets (delta stores, the delete bitmap) are the table's own: a
`REBUILD` gives no event of an internal table. `partitions` is NULL for every event that names none.
Partitions are matched by their data (rowset), not their number, which a `MERGE` or `SPLIT` moves. A table recreated under a new object id is a reload with no column events: compare its
columns to know whether the lake's table still fits. Not events: a column's collation, identity,
computed definition or sparseness alone.

### Which tables changed

`mssql_backup_changed_tables` lists the tables that may have changed between the same two states, one row each, so an
importer reads the row changes of those alone rather than of every table of a database:

```sql
FROM b.changed_tables(start_version := 41, end_version := 42, recovery := true) WHERE NOT is_ms_shipped;
```

Each row is the table (`object_id`, `schema_name`, `name`, `type`, `is_ms_shipped`), `row_changes` (some page of it
was written between the two states, or allocated or freed), `schema_events` (its `schema_changes` events),
`est_pages` (about how many pages it differs by: a reload's both states'; NULL, with why in `reason`, when its pages
could not be listed) and, under `recovery := true`, `status` and
`reason`: whether recovery makes it exact in each state it is read in (`recovered`, `unrecoverable`,
`not_recovered`, or `unknown` when rows of aborted transactions may be read, or when changes may be in a data file
one of the backups leaves out), and why. The `reason` of a file left out is given without `recovery` too. A table with neither row changes nor events is not listed. No row is decoded: the pages
both states list are read for their headers only -- a differential's own when it lies over the older state's full --
and a page that one state lists and the other does not counts too; under recovery so does a table the newer state's
log tail holds records of, and one the older state's does when its recovery may have rewritten pages a later copy
keeps otherwise (a transaction open at its end, or a differential over its full). `est_pages` counts those pages
too. A memory-optimized table's changes are in no page: its `est_pages` is NULL. Under `recovery := true` the list is a superset of the tables whose rows differ between the two states as
`RESTORE ... WITH RECOVERY` gives them. A page written with no row changed (one a shrink
moved, one an open transaction changed) lists its table; `table_changes` then finds nothing in it.

### Row changes

`mssql_backup_table_changes` gives a table's rows that changed between the same two states, as
DuckLake's `table_changes` names them; `mssql_backup_table_insertions` / `_deletions` the rows an
importer inserts (inserts and the updates' new rows) and deletes (deletes and the updates' old rows):

```sql
FROM b.table_changes('dbo', 'orders', start_version := 41, end_version := 42);
FROM mssql_backup_table_deletions('b', 'dbo', 'orders', start_version := TIMESTAMP '2026-11-17 14:00');
```

Each row is `change_type` (`insert`, `delete`, `update_preimage`, `update_postimage`), then the
table's columns in the newer state's schema (a column the older state did not have is NULL in its rows,
one it dropped is gone), then `_mssql_rid`: the row's key, a clustered table's key or a heap row's place;
then `_mssql_old_rid` and `_mssql_cause` (below). A heap row forwarded to another page keeps its
`_mssql_rid` (its place before it moved); a heap row a shrink or a rebuild moved has a new place, so it
reads as a delete and an insert, as does a row deleted and inserted again. A clustered table's rows keep
theirs wherever they move.

#### A clustered columnstore's row changes

A table with a clustered columnstore index changes differently from a rowstore one: a compressed rowgroup's rows never
change -- a deleted row is an entry of the partition's delete bitmap, an updated one such an entry and a new row in a
delta store --, and the tuple mover (or a `REORGANIZE`) moves a delta store's rows into a new compressed rowgroup and
merges rowgroups into new ones. So its row changes are read from what changed: the delete bitmaps' entries, the
rowgroups that appeared or went (or became `TOMBSTONE`), and the delta stores' rows, compared as a rowstore's. A row of
a compressed rowgroup has `_mssql_rid` `0x02` ‖ its rowset, rowgroup and tuple, a delta store's row `0x03` ‖ its
rowset, rowgroup and hidden key, as the scan gives them.

The rows the tuple mover or a `REORGANIZE` moved are paired. A table with a usable unique B-tree key (the key
`mssql_backup_indexes` marks `is_row_key`, the same in both states) pairs its rows by that key, always: a row that
only moved is no change, a row deleted and inserted with other values an update. A table with none pairs them under
`rid_moves := true` by their values -- each a move whose `_mssql_old_rid` names its delta-store row --, else they are
deletes and inserts. The values are compared as DuckDB holds them, the older state's cast to the newer state's
types, whatever stores them. A `REBUILD` is a `table_reload`, a `TRUNCATE` (its rowgroups numbered again from 0)
and a `SWITCH OUT` give their partition's rows with `_mssql_cause`, as a rowstore's.

Both states' delete bitmaps are read whole for it, their entries sorted through DuckDB's sort (spilled to
`temp_directory` past `memory_limit` / `operator_memory_limit`), and each changed rowgroup is read a vector at a time,
twice when its rows are paired (for their digests, then for the rows); nothing of a table is held in memory.

`rid_moves := true` pairs the changed rows by their values first, then by `_mssql_rid`, so a row that only
moved -- a heap `REBUILD`, a shrink, a `SPLIT` moving a partition's rows -- is one change, not a delete and an
insert: an `update_preimage` at its older place and an `update_postimage` at its newer, whose
`_mssql_old_rid` names the older (NULL on every other row). That is what a table with no key is matched by.
The values are compared whatever holds them: in row or off row, compressed or not. A row both moved and
changed is still a delete and an insert, and identical rows pair any with any (the same rows). A row deleted
while another is updated to its values pairs as a move of the deleted one, and the other's old values are
the delete. It costs more than the pairing by place: every changed row's values are decoded, its values
stored off row read whole, and the rows kept by their values' digests before they are paired, in partitions
and sorts DuckDB writes to its `temp_directory` past `memory_limit` (or `operator_memory_limit`), so a table
of many identical rows rebuilt is paired without holding a value's rows. The values are compared as their type stores
them, so rows whose column was widened (`int` to `bigint`) and then moved by a `REBUILD` in the same step pair as
deletes and inserts. A table keyed by a unique clustered
index pays nothing for it: equal values there are one key, so no row moves to another, and its listing is the one
without `rid_moves`:

```sql
FROM b.table_changes('dbo', 'events_heap', start_version := 41, end_version := 42, rid_moves := true);
```

A partition a `TRUNCATE` emptied, or a `SWITCH OUT` took to another table (the rule `schema_changes` reports
`table_truncated` and `partition_switched_out` by), is read whole: every row it had is a `delete` whose
`_mssql_cause` is `truncate` or `switch_out`, every row a truncated one has since an `insert`, and none of
them is paired with another row, though a reload may take the pages the `TRUNCATE` freed. A partition
switched out to a table since dropped is plain deletes. One case the catalog cannot tell: a small table
truncated and loaded again whose reload takes back the very page it started on (its first page, its rowset
and its row count all as before) reads as rows deleted and inserted in place -- no `table_truncated`, the
rows paired by place. Whether a reload takes that page is the server's allocation; on the SQL Server 2025 test
backups it did. This holds unless the history holds the log backups between the two
states: the `TRUNCATE` is then read from the log, and the partition is read whole as any other truncated one.
Every listing between two versions (`schema_changes`, `changed_tables`, `table_changes`) reads those logs for
this: one pass over their bytes, local or remote, each backup's log once while it stays in the cache -- what was
found is kept with it, and so is a log that could not be read whole, with a warning in DuckDB's log (a TDE
database's log is read under its key, and without the secret for it the listing is refused). A log file of the
history that the storage then does not deliver -- gone, refused, a network error -- fails the listing, as a read
of the backups' pages does, rather than the listing going on without its `TRUNCATE`s. A `DESCRIBE` reads none. A
`TRUNCATE` of a table past 128 extents gives it new allocation units, which tell it without the log.

Under `recovery := true` (else an attached backup's `recovery` option) both states are read as
`RESTORE … WITH RECOVERY` leaves them ([above](#reading-a-table-as-restore-gives-it)): a transaction open at
either backup's end is undone there, so neither its uncommitted rows nor the rows a backup copied before a
change are listed, only what changed between the two restored databases. A transaction open at the older
state and committed by the newer one is listed: the pages compared are those written since the older state's
**watermark**, the lower of its LastLSN and the start of the oldest transaction its recovery undid, not since
its checkpoint. A table that recovery cannot make exact in a state it is read in is refused by name, with the
reason; `recovery := false` compares its copies as they are.

```sql
FROM mssql_backup_table_changes('b', 'dbo', 'orders', start_version := 41, end_version := 42, recovery := true);
```

Only what may have changed is read: the newer state's pages written since the older state's backup
began (their LSN not below its FirstLSN or CheckpointLSN, whichever is lower) -- a differential's own pages,
when it lies over the older state's full; every page's header otherwise (two fulls, or a full after a
differential) -- each with its older version; and the older state's pages the table no longer has. On a page the two versions share, a record whose bytes lie unchanged at the
same place is the same row, unchanged, and is passed over; the others are paired by `_mssql_rid` and
compared as stored -- or by their values when the two states lay their records out differently (a `REBUILD`
that drops a dropped column's bytes, `ROW` or `PAGE` compression, an `ALTER COLUMN`'s rewrite), so a rebuilt
table's rows are not listed as updates of the same values; and always for a change-tracked table, whose
tracking column an `UPDATE` rewrites even when it sets a value to itself. A value stored off row changed in place rewrites only its LOB pages, not its row's
page (measured on SQL Server 2022): when a table's LOB pages changed, its rows' value trees are walked
(their leaves not read) and a row whose tree touches a changed page has its two versions' values
compared by their digests. A created table, or one to reload (see `schema_changes`), gives all its rows as
inserts. A column whose type changed takes the older rows' values through DuckDB's cast, not the
server's conversion; a value the cast refuses is NULL, with a `WARNING` in `duckdb_logs`.

The pages are read on DuckDB's threads, a unit of pages at a time per task, as a scan cuts them, and
each unit's changes are returned as it is done. A row that moved to another page (a page split, a
shrink, an index rebuild moves every row) cannot be paired on its page: it is kept by its place and
digests -- about a hundred bytes and its key, not the row -- in partitions by `_mssql_rid` that DuckDB
writes to its `temp_directory` past `memory_limit`, as its own hash join does, and paired one partition
at a time when every unit is done. A chunk's decoding is reserved against half of `memory_limit`, as
the scan's is.

The digests are XXH64 with the length by default: an accidental collision is out of reach, but bytes chosen to collide (by someone who writes to the source database and wants a change to
go unseen) are not. `SET mssql_backup_change_hash = 'sha256'` makes them SHA-256, a few per cent slower
on DuckDB's threads (about 15 % on one).

## Finding blocks in a compressed backup

A compressed or encrypted backup (`WITH COMPRESSION`, `WITH ENCRYPTION`, a TDE database's compressed backup) is a
chain of blocks, each header followed by its payload, so the place of a block is known only from the one before it.
By default a table's blocks are found by **resync**: a probe at any offset of the file takes the fourth of four
block headers that follow one another, and a search over the probes finds the block holding an extent. The open
reads the head of the file and the blocks of the catalog, and a scan reads the blocks of its own table. On object
storage that is most of the gain: a table of 1M rows of a 150 MB backup (MS_XPRESS) scanned over R2 in 6.4 s and
26 MB instead of 40 s and the whole file, its open 1.1 s against 1.2 s; an encrypted backup stored uncompressed
scans in 17.5 s and 76 MB instead of 176 s and 694 MB, its open 2.3 s against 1.6 s (its catalog past the head of
the file costs one more request). Medians of 3. On a local disk the walk can be the faster: a large table's scan of
the same MS_XPRESS backup takes 1.0 s by resync against 0.2 s by the walk, which decodes each block once.

`strict_layout` walks the chain from its start or from an entry of its seek index instead, so a table deep in the
file reads every byte before it. Both read the same rows. Under `strict_layout` every page read through such a
container is also checked against its checksum, where its header says it has one (`PAGE_VERIFY CHECKSUM`, the
default; the GAM and DCM pages the open ranks a pass by are read before it and are not): a page that does not verify
is not read, as a TDE page that does not decrypt is not -- its rows, or a value stored off row on it (NULL), with one
WARNING a scan and the table's other pages read; `fuzzy := 'error'` refuses the read instead, naming the page. A page
of the catalog the open needs fails the open, named. The check costs nothing measurable (a 10M-row table: 0.208 s
against 0.209 s). An importer that must not lose rows sets `fuzzy := 'error'` with it: by default a damaged page's rows
are passed over with the WARNING. The checksum is the page's own (an XOR of its words), so it does not catch every
damage of a compressed block: a flipped literal that matches copy twice into the same alignment cancels out (1 of 80
single-bit flips of a sample, review of #702). A plain backup's pages are read as the
default reads them: they are the server's own copy, and `strict_layout` changes nothing else for such a backup. Where
it is set:

- Over files, a call's `strict_layout :=` wins, then the setting `mssql_backup_strict_layout`.
- An attached backup's layout is fixed at its `ATTACH`, for every version of a history and every refresh: its
  `strict_layout` option, else the setting at that moment. A call naming the attached backup with the other value
  is refused by name. A backup attached while the setting was false is refused by name once the setting is true
  (`DETACH` it and `ATTACH` it again), so a session that turns strict on is never read by resync behind its back;
  one whose `ATTACH` said `strict_layout false` keeps its own choice, and one attached strict stays strict.

The reason it exists: a block of a compressed backup that does not compress is stored as it is, and the row data
of the database is in it verbatim. Someone who can write rows into the source database -- one large value that does
not compress is enough -- could plant a chain of fake block headers there. A fake compressed block takes a few
bytes, and what it decompresses to is a whole group of pages of the writer's choosing. A probe that lands inside
that value takes the plant for real blocks, and nothing read after it tells: a forged page carries the page id and
the allocation unit the reader looks for, and a page checksum is the forger's to compute. Such a page can stand in
for another table's pages, or for the system tables' (the catalog) where they lie past the head of the file, which
the open reads from its first block. A forged block found once is kept with the opened backup
([below](#opening-a-backup-once)), so whether a later query meets it depends on what earlier searches found. This
is a known risk of the default, accepted for the speed it buys. The walk never takes a planted header: it reaches a
block only from the one before it. Encrypted blocks hold ciphertext that no row can forge, but the walk applies to
them alike. An importer that does not trust the rows of the backup it reads sets `strict_layout`, for the session
before its `ATTACH` and its calls, or per call:

```sql
-- the session: every call, and every ATTACH, after it
SET mssql_backup_strict_layout = true;
-- one call
SELECT count(*) FROM mssql_backup_scan('s3://backups/sales_full.bak', 'dbo', 'orders', strict_layout := true);
-- one attached backup
ATTACH 's3://backups/sales_full.bak' AS sales (TYPE mssql_backup, strict_layout true);
```

### Reading every table

A probe finds a block cheaply when a query wants a few tables. A reader of every table -- an import -- wants most of
the file, and thousands of probes, each a request over object storage, cost more than reading the file once.
**Sweeping** reads the data of a compressed backup whole, as ranges of 8 MiB fetched side by side, and places every
block on the way, so no table needs a probe after it. (An encrypted backup's too; one stored without compression, in
one file, has its blocks placed by arithmetic and needs none.)

A backup is swept:

- when a call opens it under `SET mssql_backup_sweep = true` and the opened-file cache keeps it
  ([below](#opening-a-backup-once)): a backup opened anew by each call would be read whole by each;
- when it is attached with `sweep true` (unset, the setting at `ATTACH`, for every version of a history);
- by itself, when what its readers want covers half of the file's 2 MiB blocks (DuckDB's external file cache reads
  a remote file in blocks of that size, `external_file_cache_remote_max_block_size`). At the open, that is the
  catalog's pages: a database whose catalog grew with its data has its catalog spread over the whole file. Between
  statements, it is what the statements before have read. At a scan, it is the table's own extents (its values
  stored off row only where the query reads them): a table that holds half of a full backup's data or more
  (counted by its extents, in a backup of one file) has the backup swept once the scan comes back for more than its
  first units (a `LIMIT` or an `EXISTS` is done before), where the file's compressed data fits a quarter of
  `memory_limit`, so the scan finds the rest in DuckDB's file cache while it decodes what it has. The sweep runs in the
  background: a scan that ends early stops it at the next 128 MiB. Not a columnstore's scan, a restored model's or a
  differential's. Sweeping then reads the rest. The bytes read stay within twice what was wanted, and the parallel ranges are
  faster than the probes.

The automatic sweep needs a remote file whose reads DuckDB keeps (its external file cache, on by default, and a file
with an ETag or a modification time), and more than one thread. It is not tried where the file's groups outnumber
what a search keeps (1/64 of `memory_limit`), and a striped set's family counts every table wanted as its own, so it
is swept sooner. The setting and the option sweep a local file too, but not a remote file whose reads DuckDB does not
keep (its external file cache off, or a file it does not cache, such as one with neither an ETag nor a modification
time under the default validation): its data would be read whole and nothing kept. DuckDB's log says so once, as a
WARNING (with logging on: turned on later, the next query says it). A backup the opened-file cache lets go (under a tight `memory_limit`) is swept again by the next
call that opens it, from DuckDB's file cache while that still holds the file. A sweep holds at most an eighth of `memory_limit`
at a time. One that fails is not tried again, and a query does not wait for another's. Under `strict_layout` the
chain is walked from its start and nothing is swept. A plain backup's pages are found by arithmetic and need no
sweep.

Measured with a synthetic database of 20,000 tables (a 328 MB MS_XPRESS backup) in object storage behind 20 and
100 ms each way. The four sizes of table:

| share of tables | size | where they lie |
|---|---|---|
| 80% | one page | mixed extents |
| 15% | up to six pages | mixed extents |
| 4% | 1,000–10,000 rows | |
| 1% | 10,000–70,000 rows | |

| | 20 ms | 100 ms |
|---|---|---|
| Open, tables created between loads (the catalog spread over the file) | 5.8 → 2.1 s | 20.9 → 4.7 s |
| Open, the same with `sweep` | 1.8 s | 2.6 s |
| Every table read, the catalog at the head (one query per table) | 11.6 → 7.2 s | 37.4 → 19.9 s |
| The same with `sweep`: the open, then every table | 1.8 + 2.0 s | 2.7 + 2.1 s |

Each import read the file once (0.96–1.0× its bytes). Over R2 from a desk, a link bound by its bandwidth, the open
of the spread catalog took 58 s instead of 77, and an import with `sweep` 61 s instead of 78. A table of 10 million
rows that is nearly the whole of a 140 MB MS_XPRESS backup, scanned by itself: 3.55 → 2.02 s behind 100 ms each
way, 1.49 → 1.22 s behind 20 ms, 1.00 → 0.93 s behind none; a `LIMIT 10` of it reads as before. An importer sets the option:

```sql
ATTACH 's3://backups/sales_full.bak' AS sales (TYPE mssql_backup, sweep true);
```

## Opening a backup once

A backup is opened once per DuckDB instance: what a call read to open it -- the headers, where
each page lies, which pages are live, the catalog's base tables -- is kept for the next call on the
same files, so a query per table of a large backup (an import, say) pays the open once. The files
themselves are opened again by every call, which checks that each one is the same: a file whose size
or modification time (an ETag on object storage) changed is opened anew, and so is a local file
replaced by another one (a new inode). What is not caught: a backup rewritten in place at the same size
whose modification time then reads as before -- set back with `touch -r`, or within a coarse clock (2 s on
FAT, 1 s over HTTP without an ETag). It is taken for the cached one, and its pages are looked for where
the old one had them. Turn the cache off for such files. What is kept
is evicted under memory pressure, like DuckDB's other caches, and another DuckDB instance in the
same process keeps its own. `SET mssql_backup_cache = false` opens the backup anew on every call. A backup
opened under both layouts ([above](#finding-blocks-in-a-compressed-backup)) is kept once for each.

Opening the files again costs a request on object storage: DuckDB's `httpfs` asks for a file's size and ETag (an HTTP
`HEAD`) whenever a statement opens it -- DuckDB's file cache asks so even when it holds every block of the file, under
its default `validate_external_file_cache = 'validate_all'`. A statement opens the remote files it needs side by
side, each once: a version and its path's backups, both versions of a change listing and the log backups between them,
in one round trip. (A history named by its files, not attached, is listed first, and its listing opens every file once
more.) An importer that runs a statement per table still pays that round trip per table: `mssql_backup_table_changes` over a chain of log backups took about 0.3 s a call at 100 ms each way (1.05 s
while the files were opened one after another), 46 ms a table at 20 ms.

For backups written once, the check can be turned off for them alone, with DuckDB's own per-file option -- the one
its readers take per file, `read_parquet([{'filename': …, 'validate_external_file_cache': false}])`:

```sql
-- one call
SELECT * FROM mssql_backup_table_changes('s3://bucket/db/*.[bt][ar][kn]', 'dbo', 'orders',
    start_version := 3, end_version := 4, validate_external_file_cache := false);

-- every statement that reads an attached backup (its versions, its tables, the functions called by its name)
ATTACH 's3://bucket/db/*.[bt][ar][kn]' AS src
    (TYPE mssql_backup, history true, validate_external_file_cache false);
```

A file whose blocks DuckDB's file cache holds is then read with no request at all: over that chain, attached with the
option, `table_changes` took 1 ms a call (median) and sent no request -- 260 calls in 2 s instead of 77 s. A call by
an attached name follows its ATTACH's option unless it names its own (`validate_external_file_cache := true` checks
the files whatever the ATTACH said); `mssql_backup_refresh` and `mssql_backup_apply` follow the ATTACH's, and an
attached history's versions are listed as its ATTACH or refresh read them, whatever `mssql_backup_snapshots` is
given. Every function that reads backups takes it, `mssql_backup_snapshots` over files too.

Turn it off only for files that are never replaced: a file replaced in place under the same name is then read, until
DuckDB's cache lets its blocks go, as a mix of both -- the blocks the cache holds are the old file's, the ones it
fetches the new file's: wrong rows, or a page that does not read. A refresh does not see such a file changed either.
A file deleted (a retention policy) fails where a block of it the cache does not hold is read, with the storage's
error, not where it is opened. The session's settings do the same for every file
`httpfs` reads: `SET enable_http_metadata_cache = true` (with it, a file replaced in place fails against the old ETag
rather than mixing) and `SET validate_external_file_cache = 'no_validation'` (the mix).

## Prepared statements

`mssql_backup_info` reads the file when the statement binds, and a prepared statement keeps what
its `PREPARE` read (`mssql_backup_tables`, `mssql_backup_views`, `mssql_backup_catalog` and
`mssql_backup_scan` read it on every execution). `reread := true` reads the file again on every `EXECUTE`, for a file that is overwritten
between runs (a nightly backup to the same path):

```sql
PREPARE latest AS SELECT backup_finish_date FROM mssql_backup_info('/backups/nightly.bak', reread := true);
EXECUTE latest;
```
