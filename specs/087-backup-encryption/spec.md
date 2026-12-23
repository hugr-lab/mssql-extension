# Spec 087: encrypted backups and TDE

Status: **draft**, 2026-11-05; **revised 2026-11-27** against the owner rules that came after it (no read
refusals, the ATTACH catalog primary, the per-instance cache: § Owner rules) and E4b's measurements (§ What
E4b measured); **reconciled 2026-11-30** with what is built (design review of #670: D3 per certificate, a
history over keyless files, one rule for a TDE page that does not verify, the surface as built). Depends on
spec 085 (container, page store). Independent of 086. Series overview: `../README.md`. Markers and source abbreviations as in 085.

## Problem

`BACKUP … WITH ENCRYPTION` and backups of TDE databases were the two cases no public tool reads
(W§4–§5). E4 removed them from the unsolved list: both decrypt offline with the certificate's exported
private key, and a reader needs nothing else (E4 verdict). Spec 085 refuses them at open. This spec
reads them, takes the key material only from a DuckDB secret, and selects the secret by the owner's
rule.

## What E4 established (2026-11-05, (2025))

| | encrypted backup | TDE backup |
|---|---|---|
| container | always `MSSQLBAK`, even `NO_COMPRESSION` (HEADERONLY says `Compressed = 1`) | ordinary MTF |
| thumbprint in plaintext | `MSSQLBAK` header @0x18 (20 bytes, after u32 length 20 @0x14) | boot page `FCBFileDEK` (u32 20, then 20 bytes) |
| wrapped key | u32 length (384 = RSA-3072) after the thumbprint, then the blob | same shape, after the boot page thumbprint |
| unwrap | reverse the blob (CryptoAPI is little-endian), RSA-OAEP with SHA-256 and MGF1-SHA-256 → a 44-byte `PLAINTEXTKEYBLOB`: `bType 0x08`, `bVersion 0x02`, `aiKeyAlg 0x6610` (CALG_AES_256), u32 32, the key. PKCS#1 v1.5 and the unreversed blob both fail | same |
| cipher | AES-256-CBC per container block; IV = block header bytes [4:20]; the ciphertext is padded to 16 while the header's length is the plaintext's: decrypt `ceil(clen / 16) × 16`, keep `clen`; no padding check | AES-256-CBC per page over bytes [96:8192] (8,096 = 506 × 16); IV = u32 page id ‖ u16 file id ‖ 10 zero bytes |
| left in plaintext | the 4 KB container header, the SFMB (0x2000 when stored, 0x1000 when compressed) | the 96-byte page header of every page; the whole boot page (13) and file-header page (15) |
| after decryption | the block outputs are the MTF data set, byte-identical to a plain backup (337 / 338 pages; the boot page differs between any two backups) | an ordinary page store; every row of `t_tde` (800) decoded, first record of every page included |
| block kinds | high nibble 0x3 = encrypted (0x2 plain); low nibble 1 = compressed, 3 = stored: 0x33, 0x31 | — |
| header flags @0x0C | 5 = encrypted, 7 = encrypted and compressed (3 = compressed only) | — |
| oracle | `RESTORE HEADERONLY`: `KeyAlgorithm = aes_256`, `EncryptorType = CERTIFICATE_OAEP_256`, `EncryptorThumbprint` | `sys.dm_database_encryption_keys` |

The exported private key (E4§2): `BACKUP CERTIFICATE … WITH PRIVATE KEY (FILE = …, ENCRYPTION BY
PASSWORD = …)` writes a DER `.cer` and a Microsoft PVK: magic `0xB0B5F11E`, keytype 1, encrypted 1,
salt length 16, key length 1,748 (an RSA-3072 `PRIVATEKEYBLOB`); the 8-byte `BLOBHEADER` (`07 02 00 00
00 a4 00 00`) stays in clear, the rest is **RC4** with key `SHA1(salt ‖ ASCII password)[:16]`.
`FORMAT = 'PFX'` was refused by this build's `BACKUP CERTIFICATE`.

Not established by E4, and since measured by E4b (next section): AES-128 / 192 and TRIPLE_DES_3KEY; ZSTD
with encryption; the offset of `FCBFileDEK` (912 on 2025; the prototype found it by its pattern in boot-page
bytes 600–1200); the 4 KB region at 0x1000 of an uncompressed encrypted container (the chain from 0x3000; as
built, the media label runs into it, before the SFMB at 0x2000); TDE page type 21; a DEK rotation. Still
open: a database mid-way through an encryption scan (§ Risks); the **log tail of a TDE backup** (encrypted, measured: D9; E10
is to read it); EKM keys, which can never be read offline (documented).

## What E4b measured (2026-11-27, SQL Server 2025 17.0.5035.5)

The fixtures (synthetic databases, test-only certificates; generator `test/backup/gen/encrypted.sql`):
`bak_enc` backed up `WITH ENCRYPTION` under AES_128 / AES_192 / AES_256 / TRIPLE_DES_3KEY, each with
`NO_COMPRESSION`, `COMPRESSION` (MS_XPRESS) and `COMPRESSION (ALGORITHM = ZSTD)`, with and without
`CHECKSUM` (24 sets); striped; by a second certificate; a differential; TDE databases under AES_256 and
AES_128, backed up plain and compressed; an encrypted backup of a TDE database; a DEK rotated to a second
certificate, then a full and a differential. Read by a clean-room probe (DuckDB-free, from E4's facts, no
SQL Server source), structure only. **(2025)** throughout.

- **Every algorithm the server offers is written** -- TRIPLE_DES_3KEY too (deprecated, not refused). And
  every one unwraps the same way: RSA-OAEP / SHA-256 / MGF1-SHA-256 over the reversed blob (E4), to a
  `PLAINTEXTKEYBLOB` of **44 bytes whatever the key's length** (bType 8, version 2, then `aiKeyAlg`:
  `0x660E` AES-128 with 16 key bytes, `0x660F` AES-192 with 24, `0x6610` AES-256 with 32, `0x6603`
  3DES with 24; the rest zeros).
- **The container's flags word**: `0x5` encrypted, stored; `0x7` encrypted, MS_XPRESS; **`0x87`
  encrypted, ZSTD** (085 refused it as unseen). And two new words, of backups of a **TDE** database
  with compression: `0x2B` (not encrypted) and `0x2F` (encrypted). Bits `0x8` and `0x20` mark them.
- **An encrypted container's block** (the 28-byte header): `[0]` kind, `[1]` output units of 512,
  `[2:4]` the payload's **plaintext** length (`clen`; 0 = 65536), `[4:20]` the IV (an AES block; 3DES
  takes `[4:12]`), **`[20:24]` the payload's length on disk** -- `clen` rounded up to 16, **for 3DES too**
  (its blocks are 8: the header's field, not the cipher's block, sizes the read) -- `[24:28]` not yet
  named (differs per block). Kinds: `0x33` encrypted stored, `0x31` encrypted compressed (MS_XPRESS and
  ZSTD alike: the algorithm is the flags word's); one kind a chain. A chain starts after the SFMB:
  **`0x2000` when compressed, `0x3000` when stored**. A stored block's plaintext opens the data set
  with `SSET` (E4's D7 check holds for every algorithm).
- **A TDE backup with compression is another container form**: flags `0x2B` (MS_XPRESS), `0xAB` (ZSTD),
  `0x2F` (and `WITH ENCRYPTION`); its chain's kinds **`0x61`** and **`0x71`**. Decoded by **E4c**
  ([measured/E4c-compressed-tde.md](measured/E4c-compressed-tde.md)): the header keeps the DEK wrapped at
  0x214 (the boot page's form) and the media label at 0x438; a block is the encrypted form's (IV `[4:20]`,
  on-disk length `[20:24]`), its payload the compressed stream under the DEK (0x61), and under the backup's
  key outside it (0x71); the pages inside are in clear.
- **TDE** (uncompressed, plain MTF): **`FCBFileDEK` sits on the boot page (9, 1) at offset 912**: u32 20,
  the thumbprint at 916, u32 384 at 936, the wrapped DEK from 940. A full backup holds the boot page twice
  (both data passes). AES_128 and AES_256 DEKs decrypt E4's way: AES-CBC over bytes [96:8192], IV = u32
  page id ‖ u16 file id ‖ 10 zero bytes; every data page's slot array is sound after it (228 of 228).
- **A DEK rotated** to another certificate (`ALTER DATABASE ENCRYPTION KEY ENCRYPTION BY SERVER
  CERTIFICATE`) is the **same key, re-wrapped**: the boot page names the new certificate, the pages
  decrypt with the key it unwraps. The log keeps both certificates' thumbprints in records near the
  tail (E10's lead).
- **The MTF streams of a TDE backup say nothing of it**: every stream's encryption field is 0 (MQDA,
  MQTL, the rest), as in a plain backup's. The pages and the log are encrypted inside the streams, so the
  log tail's parser meets its ciphertext unwarned (D9: E10 is to read it).
- **Page type 21** appears in TDE backups only (101 of a full's 534 pages): unused pages (no slots,
  `m_freeData` 96, the body zeros once decrypted, a few holding stale bytes). Read as a free page.
- **The exported keys**: the PVK of E4 (1,788 bytes, salt 16, an RSA-3072 `PRIVATEKEYBLOB` of 1,748,
  e = 65537), for every certificate. **`BACKUP CERTIFICATE … WITH FORMAT = 'PFX'` is accepted on this
  build** (E4's was refused): PBES2 / PBKDF2 / HMAC-SHA256 / AES-256-CBC, all in OpenSSL's default
  provider.

## Owner rules since this spec was written

- **No read refusals** (owner, 2026-11-22): a table always reads; a value that cannot be read is NULL
  with a WARNING. Encryption leaves that rule's scope as it is: a **file** whose key no secret holds
  cannot be read at all, which is a named refusal of the file (the path, its thumbprint, the secrets that
  matched), not of a table, and nothing to do with decoding. A TDE page that does not verify once
  decrypted (D7: under another DEK, or damaged) is passed over: its rows are not read, with a WARNING, and
  the table's other pages are; never a failed table, except under `fuzzy := 'error'` (review of #670: this
  line said its rows were NULL).
- **The ATTACH catalog is the primary interface** (owner, 2026-11-22): `ATTACH 'x.bak' AS bk (TYPE
  mssql_backup)` reads an encrypted or TDE backup like any other, its secret found by D3 at the ATTACH
  (the catalog's states are built there) and again by every statement that opens the files (D4).
- **The opened-file cache is per DuckDB instance** (085 D9): an entry of an encrypted backup holds the
  unwrapped key in its holder, zeroised when the entry goes; D4 re-runs the selection before the cached
  entry is used, so a `DROP SECRET` takes effect at the next statement.

## Decisions

- **D1 — key material only through a secret (owner, R§6.1).** Inline parameters would end up in
  generated SQL and query logs. A new secret type `mssql_backup_key`, never a storage secret.

- **D2 — the secret holds the files' contents, read once at CREATE SECRET.**

  ```sql
  CREATE SECRET sales_key (
      TYPE mssql_backup_key,
      CERTIFICATE 's3://keys/sales_cert.cer',   -- DER or PEM, read through DuckDB's FileSystem
      PRIVATE_KEY 's3://keys/sales_cert.pvk',   -- PVK, PFX or PEM (PKCS#8)
      PASSWORD    '…',                          -- the private key's password; redacted
      SCOPE       's3://backups/sales/'
  );
  ```

  `CERTIFICATE_DATA` / `PRIVATE_KEY_DATA` (base64) replace the paths where files are not reachable;
  a PFX carries its certificate, so `CERTIFICATE` may then be omitted. At creation the secret reads the
  files, parses the certificate, computes its thumbprint (SHA-1 of the DER), decrypts the private key
  with the password, and checks that its modulus equals the certificate's (E4§4: a wrong password
  gives a different modulus; the error comes before any backup byte is touched). It stores the
  certificate, the **still password-protected** key container and the password (redacted), and shows
  the thumbprint in `duckdb_secrets()` (it is public: it sits in plaintext in every backup). A decrypted
  private key is never stored. Reason: a secret that only names files would fail later, far from its
  cause, and could not be persisted meaningfully; this way creation proves the material works.

- **D3 — selection: per certificate, the longest scope among the secrets holding it (owner, R§6.1;
  revised 2026-11-30, review of #670).** For each backup file and each certificate it needs -- the
  encryptor's (the `MSSQLBAK` header's thumbprint) and, for a TDE database, the DEK's (a compressed backup's
  container header at 0x214, else a data file's SFIN, else the boot page's `FCBFileDEK`); two for a TDE
  database's backup `WITH ENCRYPTION`, stored or compressed --:
  1. Candidates are the `mssql_backup_key` secrets whose scope matches the file's path (a secret
     without a scope matches every path, as DuckDB scopes do) **and** whose certificate's thumbprint is
     the one wanted.
  2. The longest matching scope among them wins. Two equal in scope (a duplicate) are taken in DuckDB's
     storage order (`SecretManager::AllSecrets`).
  3. None: the call fails, naming the path, the thumbprint, and the secrets of the type whose scope
     matched: `… holds its key (N match, none holding it: <name> (<thumbprint>), …)`, or `(none matches)`.
     It never falls through to a secret whose scope does not match the path.

  So a file needing two certificates takes each from its own scope (the server-wide TDE certificate at
  `s3://backups/`, a database's backup certificate at `s3://backups/sales/`), and a secret holding another
  certificate never hides one at a shorter scope (`mssql_backup_encryption.test`). Until 2026-11-30 the
  longest matching scope was taken first and the thumbprint decided only within it, so such a file needed
  both secrets at one scope length.

  DuckDB's `LookupSecret` returns only the single longest match, so the reader iterates
  `SecretManager::AllSecrets`, filters the type, and applies the scope match itself
  (`main/secret/secret_manager.hpp:132,142`; `FindCandidates`). Each stripe of a media set
  selects its own (review of #670: the rule that all select the same secret was dropped. Every stripe names the
  same certificate, so two secrets holding its key read the set alike, and refusing would read less); a full and
  its overlaid differential select one each.

- **D4 — selection runs on every call, even on a cached backup.** A cached decrypted backup (085 D9)
  keeps its unwrapped key while the entry lives; re-running D3 before using it, for each certificate it
  holds a key of and for its full under a differential (`OpenedBackup::RequireKeysHeld`), makes a `DROP
  SECRET` or a changed scope effective at once. The key is zeroised when the entry is destroyed.

- **D5 — decryption sits in the layers 085 already has** (as built; review of #670). An encrypted block
  decrypts in the container's readers (`ContainerStream`, `ReadContainerTape`, the pass search's
  `ContainerPassMedium`), per block, before decompression, with the IV of its own header, so random access
  survives; the plaintext goes into a buffer of its own, never the read window, whose bytes stay the
  file's. A TDE page decrypts in `PageIndex::ReadPage` (`DecryptPage`), in the page's own buffer, below the
  page store and the allocation map: PFS, GAM and IAM pages are encrypted too (E4§3). Layers above know
  of it in two places: the page index never ranks an uncompressed TDE backup's passes from its GAM / DCM
  bitmaps (`encrypted_pages`), and the scan and the record stager pass over a page that does not verify
  (`UnreadablePageError`, D7). Resources (085 D17): one block's payload (64 KB at most) per thread and
  reader for the block's plaintext (thread-local in `ContainerStream` and `ContainerPassMedium`'s group
  reads); a page in place. Nothing grows with the file.

- **D6 — crypto through the statically linked OpenSSL**, except RC4: RSA-OAEP (`EVP_PKEY_decrypt` with
  OAEP / SHA-256 / MGF1-SHA-256), AES-CBC with padding off, SHA-1, PKCS#12, PEM. RC4 (for PVK) is
  twenty lines of our own, because OpenSSL 3 keeps it in the legacy provider, which the static
  vcpkg build need not carry. A PFX protected by a cipher that needs the legacy provider (RC2, RC4:
  common in old Windows exports; PBE-SHA1-3DES stays in the default provider) is refused by name with the re-export hint (`openssl pkcs12 -export -keypbe AES-256-CBC`).

- **D7 — the unwrap is validated twice.**
  - **The unwrap.** OAEP-SHA256 first. If it fails, PKCS#1 v1.5, only with OpenSSL's implicit rejection on: a
    padding that does not check gives a deterministic pseudo-random result, not an error, so no step's failure
    is told apart. Without implicit rejection (OpenSSL before 3.2) v1.5 is not tried.
  - **Measured on 2019 and 2022** (review of #670, the `encrypted` matrix). `EncryptorType` `CERTIFICATE`
    wraps the backup's key and a TDE database's DEK under v1.5: `00 02 …`, then the 44-byte key blob.
  - **Either result** must be a well-formed `PLAINTEXTKEYBLOB` (bType 8, version 2, a known `aiKeyAlg`, a
    length that matches it), else the one message "does not unwrap".
  - **Then the content.** For an encrypted backup, the first decrypted block must start with a valid SSET DBLK
    (checksum included). A TDE page is one whose header has `m_flagBits` 0x0800 (E4c), whatever its type; once
    decrypted, a page whose header has a checksum (`m_flagBits` 0x0200) must match it. One that does not (under
    another DEK than the two a backup taken while the DEK was regenerated names, or damaged) is not read (`PageVerifyError`, made
    `UnreadablePageError` by the page store): its rows are passed over with one WARNING per table and scan,
    under `fuzzy := 'warn'` and `'ignore'` alike (it is no fuzziness), the table's other pages are read, and
    `fuzzy := 'error'` refuses (owner, 2026-11-28: read the utmost). A value stored off row on such a page is
    NULL, with a WARNING of its own. With E10, D11's status is to take the page as a copy the backup lacks
    (`CopyOf` reads it as Pending, so a tail record on it would make the table `dirty` or `stale`); until then a
    TDE backup's tail is not parsed and its tables are `unknown` (D9), so this does not apply.

  A wrong key is therefore a named error or a page passed over by name. That holds where the page carries a
  checksum: a page of a database under `PAGE_VERIFY NONE` or `TORN_PAGE_DETECTION` has nothing to verify and is
  taken as decrypted. Under another DEK it reads as other bytes, which 085's page and record checks may refuse
  (a named error, not a pass-over) or may not; nothing else is relied on (review of #670).

- **D8 — algorithms.** AES-128 (0x660E), AES-192 (0x660F) and AES-256 (0x6610), and TRIPLE_DES_3KEY
  (0x6603: 3DES-CBC, IV the header's `[4:12]`), every one measured by E4b. (Revised 2026-11-27: 3DES was
  refused while its layout was unknown.)

- **D9 — TDE backups have an unknown fuzzy status until their log tail is readable.** *Resolved by spec 101 part 5
  (2026-12-19, its E3): the log is decrypted under the DEK, its status read; unknown only without the DEK's secret.
  E4c's "the log blocks fail their checks" in a compressed TDE backup was its stream's last unit padded with leftover
  buffer bytes, not encryption: that log is stored decrypted (its blocks' flags 0x3).* The tail is
  expected to be encrypted per VLF (W§5). Until spike E10 reads it, a TDE backup reports
  `fuzzy_status = 'unknown'` for every table, which `fuzzy := 'error'` refuses and which spec 090's
  recovery refuses. Consequence for the lake (owner: no dirt): mssql-ducklake refuses a TDE backup
  until E10 lands, because an `unknown` table may hold dirt (090 D7: never dirt with a warning).
  Browsing it with `fuzzy := 'warn'` stays possible. As built (2026-11-27): measured, the tail of every TDE
  fixture is ciphertext in both forms (the compressed one's too, its stream decrypted: the log blocks fail
  their checks; E4c), so no reader of the log parses it -- `OpenedHeaders::TdeLogRefusal` names the DEK's
  certificate and E10, `OpenedBackup::Fuzzy` keeps it as the tail's error (so the scan, the catalog and the
  change listing warn, or refuse under `fuzzy := 'error'`; `mssql_backup_info`'s D11 columns are NULL with
  the WARNING), `mssql_backup_transactions` / `_transaction_records` refuse by name, and
  `mssql_backup_tables.fuzzy_status` is `'unknown'`.

- **D10 — what works without a key** (owner's decision, 2026-11-27, for every encrypted or TDE form,
  the compressed TDE ones -- `0x2B` / `0xAB` / `0x2F` -- included): **`mssql_backup_info` shows what is
  readable in clear and nothing invented.** Over files, without the key it never errors: it reports what the container
  header gives -- `compressed`, `compression_algorithm`, `encrypted`, `encryptor_thumbprint`, `tde`,
  `tde_thumbprint` (and `position`, the set asked for) -- every column that needs the decrypted stream NULL
  (the SSET, SCIN, the media label, FILELISTONLY's list and `key_algorithm`, which only the unwrapped key
  tells), and one WARNING naming the certificate (thumbprint) whose key would read the rest and CREATE
  SECRET's form. An uncompressed TDE backup's MTF headers are in clear, so it is described whole without a
  key, `tde_thumbprint` (and `files.tde_thumbprint`, FILELISTONLY's TDEThumbprint) from its data files'
  SFIN records, which carry the DEK as the boot page does (+452: u32 20, the thumbprint, u32 384, the
  wrapped DEK; 13 of 13 TDE fixtures, none of 55 other backups). `page_count` stays NULL (085), the D11
  columns NULL with a WARNING until E10 (D9). The header carries no field for the key algorithm in clear
  (0x10 is 3 in every sample, the next bytes vary; not named). Info over an attached name, or with `version
  :=` / `as_of :=`, is refused as any call on them is: those files are not the call's to describe in clear.
  **Reading the data requires the key**: `mssql_backup_scan`, `mssql_backup_catalog`, the listings that need
  the catalog (`_tables`, `_views`, `_columns`, `_schemas`), the change and log functions, and `ATTACH …
  (TYPE mssql_backup)` of the backup fail before any row with a named error: the thumbprint needed, the
  `mssql_backup_key` secrets that match the path (by name and thumbprint), and CREATE SECRET's form. A
  wrong key (a secret that holds the thumbprint but does not unwrap) is D7's error, in info too.

  **Telling the row read without a key apart** (review of #670: no `needs_key` column; from the columns as
  built, form by form):
  - **An encrypted backup, or a TDE database's compressed one, whose key no secret holds**: `backup_type`
    is NULL (every row read with its keys has one), as is every column of the decrypted stream; `encrypted`
    / `encryptor_thumbprint` and `tde` / `tde_thumbprint` name the certificates. An encrypted backup's
    `key_algorithm` is NULL too (it is the unwrapped key's). Which of a `0x2F` backup's two keys is missing
    only the WARNING says. A stored backup `WITH ENCRYPTION` (flags `0x5`) keeps no DEK in its container
    header even for a TDE database, so its `tde` is NULL there: unknown, never false (review of #670); a
    compressed one carries the DEK in clear when there is one (E4c), so its `false` is known.
  - **A TDE database's pages in clear MTF** -- an uncompressed backup, or a stored one `WITH ENCRYPTION` read
    with its backup key: the row is whole (`backup_type` set) with `tde` true and `compression_algorithm`
    NULL, read without the DEK. Whether a secret holds `tde_thumbprint`'s key it does not say; the scan's
    refusal does.
  - **Any other row** was read with every key its blocks need, selected by D3 at the call (D4).

  **A history over keyless files** (owner, 2026-11-28: read the utmost; stated here 2026-11-30, review of
  #670): an encrypted file whose key no secret holds is left out of a history, as a log or an orphan
  differential is (`ReadBackupHistory`). Every path that reads a history names each file left out once per
  query in a WARNING (`LogHistorySkipped`): `ATTACH … (TYPE mssql_backup, history true)`,
  `mssql_backup_refresh`, `mssql_backup_snapshots(path)`, and `version :=` / `as_of :=` over files. An
  uncompressed TDE backup's headers are in clear, so it stays in the history and reading its version needs
  the DEK's key. When no full is left because fulls were keyless, the error is the missing key's, naming the
  first file left out and its certificate (`… no full backup among them can be read: N encrypted file(s)
  left out, "<path>": <its refusal>`), not "no full backup". `version :=` / `as_of :=` resolve over what
  remains and are allowed, not refused: a version's number and "the last finished by" then depend on which
  secrets exist, and the WARNING names what was left out. A refresh reads a file left out again, so a
  secret created since takes it in.

## Design

### Surface

- Secret type `mssql_backup_key`, provider `config`; parameters `certificate`, `certificate_data`,
  `private_key`, `private_key_data`, `password` (redacted), `scope`.
- `mssql_backup_info` (as built; review of #670), beside 085's `encrypted` and `encryptor_thumbprint`, gains
  `key_algorithm` (`aes_128` / `aes_192` / `aes_256` / `triple_des_3key`, the unwrapped key's, as HEADERONLY's
  KeyAlgorithm; NULL without a key), `tde`, `tde_thumbprint`, and `files.tde_thumbprint` (FILELISTONLY's
  TDEThumbprint). **Dropped**: `needs_key` (D10 says how a caller tells the keyless row), `encryptor_type`
  and `tde_algorithm` (not built).
- No new function parameters: the secret is found by D3.

### Code

As built (the draft's `backup_key_container.cpp`, `backup_tde.cpp` and `functions/mssql_backup_key_secret.cpp`
were not made):

```text
src/backup/
  backup_crypto.cpp       RC4, PVK / PFX / PEM keys, a certificate's thumbprint, the unwrap and PLAINTEXTKEYBLOB,
                          AES / 3DES CBC, SecretBytes (zeroised); DuckDB-free
  backup_key_secret.cpp   the secret type, its creation-time load and checks, D3 / D4  [DuckDB]
  backup_container.cpp    the encrypted and compressed-TDE container forms, block decryption
  backup_pass_search.cpp  ContainerPassMedium's block decryption
  backup_page_index.cpp   PageIndex::DecryptPage (TDE pages), PageChecksum
  backup_set.cpp          a data file's SFIN DEK (+452)
  backup_opened.cpp       OpenFamily's keys, the boot page's FCBFileDEK (ApplyTde), a history's keyless files
```

Rules:
- Encrypted container: header @0x14 thumbprint length (must be 20), @0x18 thumbprint, @0x2C u32 wrapped
  length (128 to 1024, else refused by name; it must equal the RSA modulus size at the unwrap), then the
  blob. A compressed TDE container (`0x2B` / `0xAB` / `0x2F`) keeps the DEK at 0x214 in the same form (E4c).
  Chain start: after the head SFMB the file's filemarks locate (`LocateFilemarks`, any BLOCKSIZE, #688): 0x2000
  compressed, 0x3000 stored at 4 KB.
- Block decryption: a block's layers are bits of its kind -- 0x10 the backup's key, 0x40 the DEK (E4c: kinds
  `0x31` / `0x33`, `0x61`, `0x71`) --, the backup's layer decrypted first; the low nibble 1 compressed, 3
  stored; on-disk payload the header's u32 at `[20:24]` (E4b: `clen` rounded up to 16 for every algorithm;
  checked to be that); IV = header[4:20] (3DES: [4:12]); decrypt, keep `clen`, then decompress to `unit ×
  512`.
- TDE: the DEK from a compressed backup's container header, else a data file's SFIN (+452, an uncompressed
  backup), else the boot page's `FCBFileDEK` at 912 (u32 20, 20 bytes, u32 256 to 512). A page is decrypted
  when its header's `m_flagBits` has 0x0800 (E4c), not by its type; with no DEK found such a page is refused
  by name, never read as ciphertext. Once decrypted, a page with a checksum that does not match is passed
  over with a WARNING (D7), refused under `fuzzy := 'error'`.
- Keys: the AES key lives in a holder that zeroises on destruction (`OPENSSL_cleanse`); no key, IV of
  a page, password or private-key byte is logged, printed by `MSSQL_DEBUG`, or put in an error.

## Security and hardening

- The PVK parser bounds salt and key lengths against the file, checks the magic, the `BLOBHEADER`
  (bType 7, version 2, `aiKeyAlg` 0xA400), the `RSA2` magic, and that every component length follows
  from the bit length; an unencrypted PVK (encrypted = 0) is accepted.
- The `PLAINTEXTKEYBLOB` check of D7, and the RSA ciphertext length equal to the modulus size
  (`UnwrapContentKey`).
- A thumbprint length other than 20, an unknown flags word or block kind: refused by name. A wrapped length
  is bounded where it is read: 128 to 1024 in a container header (refused by name otherwise) and in an SFIN,
  256 to 512 on the boot page (either read as naming no DEK otherwise); then, at the unwrap, it must equal
  the modulus size.
- Passwords: ASCII verified (E4§2). **Not built**: a non-ASCII password tried as UTF-8, then UTF-16LE (as
  `e4_pvk.py` does; both unverified), with an error saying both were tried. `ReadPvk` hashes the password's
  bytes once, as given (UTF-8).
- Persistent secrets: DuckDB stores them unencrypted on disk (`~/.duckdb/stored_secrets/`, mode
  0600). With this type that means the key container **and** its password. The docs say so and
  recommend temporary secrets or a secret-manager extension.
- Decrypted pads are still pads (085): skipped, never exposed.
- Fuzz harnesses: `fuzz_backup_pvk` (PVK and `PRIVATEKEYBLOB`), `fuzz_backup_keyblob`
  (`PLAINTEXTKEYBLOB` and the header fields), `fuzz_backup_enc_chain` (the encrypted block chain under
  a fixed test key, so the fuzzer reaches the decompressor behind it). DuckDB-free.

## As built (2026-11-27, first cut; updated 2026-11-30)

- `backup_crypto` (DuckDB-free): RC4; PVK (RC4 under SHA1(salt || password)[:16]) and its `PRIVATEKEYBLOB`
  as an OpenSSL RSA key; PFX (PKCS#12) and PEM through OpenSSL; a certificate's thumbprint; the unwrap
  (OAEP-SHA256 over the reversed blob, then PKCS#1 v1.5 with OpenSSL's implicit rejection on -- review of #670,
  after a first cut with it off and then OAEP alone --, either result held to a well-formed `PLAINTEXTKEYBLOB`,
  every failure "does not unwrap"); AES / 3DES CBC; `SecretBytes`,
  zeroised.
- `backup_container`: flags `0x87` accepted; E4c's `0x2B` / `0xAB` / `0x2F` read, their DEK from the header
  (`ContainerKeys`: the backup's key and the DEK, a block's layers its kind's bits 0x10 / 0x40), `0xAF` (not
  seen here; read since spec 101 E9) refused naming it; seek index entries inside the last block accepted; the encrypted kinds
  `0x31` / `0x33`, their on-disk length from the header's `[20:24]` (checked to be the plaintext rounded up
  to 16), the IV `[4:20]`; the chain after the head SFMB (0x3000 for an encrypted stored one at 4 KB); the media label
  of an encrypted stored container runs past the 4 KB header (into the 4 KB before its SFMB at 0x2000).
  `ContainerStream`, `ReadContainerTape` and the pass search's `ContainerPassMedium` decrypt a block (into a
  buffer of their own, never the read window) before they decompress it.
- `backup_key_secret` [DuckDB]: the secret type (D1, D2: checked at CREATE SECRET -- the certificate, the
  key opened with the password, its modulus the certificate's -- the container and the password kept,
  both redacted, the thumbprint shown) and D3's selection (`SelectContentKey`, `FindCandidates` given the
  thumbprint wanted: per certificate since 2026-11-30); `OpenFamily` selects for an encrypted family and for a
  compressed TDE one's DEK, each by its own thumbprint, and a cached entry selects again on every call (D4,
  `OpenedBackup::RequireKeysHeld`).
- TDE: `OpenBackupPages` takes the DEK of an uncompressed backup from its data files' SFIN (+452) before the
  page index is built, so its passes are never ranked from encrypted bitmaps (`encrypted_pages`); else
  (`ApplyTde`) from `FCBFileDEK` on the boot page (9, 1) at 912, before the allocation map is built. The DEK
  (`OpenPagesOptions::tde_key`, D3 from `EnsureTables`) is set on the page index, whose
  `ReadPage` decrypts every page whose `m_flagBits` carries 0x0800 (E4c) and then writes its header as the
  server does for a page in clear (flag cleared, the clear checksum @64 moved to @60, @64 zero), so either
  form of backup reads the same page.
- `mssql_backup_info`: `encrypted`, `encryptor_thumbprint`, `key_algorithm` (the unwrapped key's), `tde`,
  `tde_thumbprint`, `files.tde_thumbprint`; D10's row without a key (`ReadClearHeaders`, `MissingKeys`:
  D3 asked through `HasBackupKeySecret`, which never unwraps) and its WARNING. D9 as above.
- A TDE page that does not verify (D7): `PageIndex::DecryptPage` checks `PageChecksum` where the header has
  one and throws `PageVerifyError`; `PageStore::Fetch` makes it an `UnreadablePageError`, which the scan passes
  over (one WARNING per table and scan; refused under `fuzzy := 'error'`) and the record stager reads as a NULL
  off-row value with a WARNING of its own.
- A history over keyless files (D10): `ReadBackupHistory` leaves out a file whose `OpenFamily` throws
  `MissingBackupKey` and names every full's want of a key when none is left; `LogHistorySkipped` gives each
  WARNING once per query.
- Fuzz (task 8): `fuzz_backup_pvk` (ReadPrivateKey's PVK path), `fuzz_backup_keyblob` (`ReadPlaintextKeyBlob`,
  exposed for it, then `DecryptCbc`), `fuzz_backup_enc_chain` (every encrypted container form, fixed keys, a page
  key); seeds from `gen_backup_seeds` (the container seed in each form, a TDE-paged one, a blob per algorithm, a
  generated PVK plain and encrypted). `fuzz/build.sh` compiles `backup_crypto` and links libcrypto
  (`OPENSSL_PREFIX`, else pkg-config; the CI images install libssl-dev); the leak lane, `make
  fuzz-backup-replay` and the weekly ClusterFuzzLite run take the three.
- Fixtures (task 9): `test/backup/gen/encrypted.sql` (fixture `encrypted`, the oracle matrix; not run by default)
  and `encryption_samples.sql` (the committed set: `enc_sample`, `tde_sample`, `tde_sample_xpress`,
  `tde_sample_enc`, test-only certificates committed with their PVKs and password, under
  `test/data/backup/encryption`, made by its generate.sh); `compare_info.py --keys` creates a secret per
  certificate; `test/sql/backup/mssql_backup_encryption.test` over the committed set.
- Docs (task 10): the backups page's section, the columns, README, DATAMODEL.
- Not yet: E10 (the TDE log); the oracle lane's leg for `encrypted` (its keys stored beside the backups;
  compare_rows.sh's secrets); Acceptance 4's redaction grep gate over the lane's output (the source gate
  `scripts/ci/check_credential_logging.py` runs over `src/`, and the test checks `duckdb_secrets()`); the
  non-ASCII password fallback (§ Security); `encryptor_type` (dropped from the surface). The committed samples
  are made (task 9).

## Follow-up: keys a secret's storage computes (2026-11-28)

The owner's rules, 2026-11-28:
- The private key of a certificate may stay in a secrets service; the backup's key is unwrapped there.
- mssql talks only to DuckDB's secret manager and knows nothing of the service.

The contract is store-neutral: duckdb-ext-common spec 020, `contracts/secret_compute.hpp`. Its first provider is
tresor (tresor spec 048 / tresor-server).

- **D11 -- a computed secret.**
  - A `mssql_backup_key` whose `private_key` is the storage's reference to the key, `'mint+unwrap://…'` (owner,
    2026-11-28: a value is computed when it references an operation, `mint+<operation>://`, and the consumer asks
    for the one it expects; duckdb-ext-common's `secret_compute::IsComputed(value, "unwrap")`; there is no `unwrap`
    param), and its certificates, with no password. Mode B's `private_key` is the key itself.
  - A service's secret covers a key's versions: `thumbprints` / `certificates` lists, so rotation needs nothing
    from the client. A service lists them with no params (owner, 2026-11-28); D3 fetches them by name, scope by
    scope from the longest and in the listing's order within one, until one holds the backup's thumbprint (D3 per
    certificate, 2026-11-30: a longer scope holding another key does not stop the search).
  - An asymmetric key in an EKM provider (`SERVER ASYMMETRIC KEY`, SQL Server Connector for Azure Key Vault;
    measured on SQL Server 2022 CU25): the header holds the key's thumbprint where a certificate's would be, equal
    to `sys.asymmetric_keys.thumbprint` and not derivable from the public key; the wrap is RSA-OAEP with SHA-1 and
    the same PLAINTEXTKEYBLOB. Its secret holds `thumbprints` alone (as given, 40 hex digits) and its
    `mint+unwrap://azkv/…` reference: the key never leaves the vault.
  - D3 takes, among the longest matching scope, the first secret (in the listing's order) whose thumbprints hold
    the backup's certificate. A service lists no params (owner, 2026-11-28), so each candidate is fetched by name
    until one holds it.
- **D12 -- the call.**
  - `SecretCompute::Compute` with the chosen entry's storage, the secret's name, param `private_key`, the wrapped
    blob as stored, and `context["thumbprint"]` from the backup's header.
  - One call per wrapped key: the backup's key and a TDE DEK separately.
  - The answer is the PLAINTEXTKEYBLOB, read as D7 reads a local unwrap.
  - It fails closed. With no contract, no provider, or an error, the read is refused by name, never answered by
    another secret.
- **D13 -- caching (owner, 2026-11-28: no TTL).**
  - An unwrapped key lives as long as the opened backup holds it: an ATTACH, or the opened-file cache's entry.
  - Every statement still asks that the secret is listed (D4, RequireKeysHeld): selection by the descriptors, a
    service's fetched by name once a statement whatever the families and keys (review of #692; their certificates
    only kept, never their material). The key is reused under the secret that unwrapped it while it is among the
    holders of the scope D3 takes; one no longer selected (renamed, moved, outranked) makes an entry opened over
    files a miss -- opened again through the secret selected now -- and an attached backup refuse by name
    (review of #692).
  - A fetch passes a secret over only when the caller may not have it (a denial, or a storage that does not serve
    it); any other failure fails the statement, never letting D3 take another secret (review of #692).
  - A service's refusal of the wrapped key and an answer that is no key blob are one message, without the service's
    words: told apart they are a padding oracle where the service decrypts PKCS#1 v1.5 without implicit rejection
    (review of #692). A provider doing v1.5 must use implicit rejection, or check the PLAINTEXTKEYBLOB's shape before
    it answers.
  - So a revoked grant stops the next statement once the storage's listing no longer shows the secret. tresor
    caches its listing for 30 s. Nothing else re-asks the service.
  - The check is the caller's own: the secret manager's listing in the statement's context, which tresor answers
    with that caller's view (an acl session's grants, else the node's). D3 reads the matching secrets by name, longest scope first
    (owner, 2026-11-28: a service lists no public params; a caller who may fetch a secret may see it) and selects
    by the certificates they hold, which come only with `use`. So a caller who sees the thumbprint could have computed the key, and
    reusing it grants nothing new.
  - What remains is accepted by the owner (2026-11-28, no bound): a revocation is seen within the listing's
    30 s, and not at all while the service is unreachable. tresor keeps its last listing then, and an opened
    backup keeps reading with its key; a backup not yet opened cannot be.
- **Created only in an external storage (review).** `CREATE SECRET … IN <storage>` with `private_key` the storage's
  reference (stored as given: tresor writes `mint+unwrap://key/<name>`) and `certificates` / `certificate`; in
  DuckDB's memory / local_file storage it is refused, since nothing there unwraps it. A kept key is reused only
  under the secret that unwrapped it (its storage and name, checked by D4 in the caller's view), or under a local
  secret holding the key itself (D2): a secret that merely lists the thumbprint never reuses one.
- **Known costs, not changed:** a history read (`history true`, `mssql_backup_refresh`, `mssql_backup_snapshots`)
  unwraps every new encrypted file's key to read its header, through the service for a computed secret; a refusal
  of the service's (DENIED, UNAVAILABLE) fails `mssql_backup_info` rather than falling back to the clear header
  (D10's fallback covers a missing secret only).
- **An interrupt during the service's wait** (follow-up of #692, tresor #105): tresor answers UNAVAILABLE when the
  user's interrupt ends a wait inside it (a pending login, an acl session's grant), and DENIED for a login that is
  over (at the material fetch and the mint alike) -- on tresor's main; its 0.2.0 still answers FAILED for an
  interrupted login wait or a login over at the material fetch, and DENIED for an interrupted grant wait. mssql
  throws DuckDB's InterruptException when the context is interrupted after a failed compute, whatever the kind, and
  after a lookup -- the storage's listing (`FindCandidates`, where an interrupted wait lists nothing), the chosen
  secret's fetch (`UnwrapChosen`, where it returns none), and `RequireBackupKeySecret`'s second lookup for a kept
  key's origin (review of #735: an interrupted one was taken for "the path no longer selects" it, and for files
  opened by path `KeysStillHeld` dropped the good opened backup) -- so Ctrl-C reads as the interrupt, not as a
  missing key, a vanished secret, a moved key or an outage, under both. The service's answers are documented at
  https://hugr-lab.com/docs/tresor/next/reference#for-an-extension (the root URL once tresor's next release is out).
- **D14 -- the type's own class.**
  - `BackupKeySecret`, with its deserializer, so a storage that builds served secrets through it hands mssql an
    object of its own image.
  - A secret another image built is read through serialization into that class, the buffer wiped, never cast to
    a class of another image (ext-common R2).
  - Material, when a chosen secret is listed without it, comes from its own storage:
    `GetSecretByName(name, storage)`.

## Testing and acceptance

Fixtures:
- **Generated** by `test/backup/gen/encrypted.sql` (fixture `encrypted`; its oracle-lane leg is open):
  `CREATE MASTER KEY`, `CREATE CERTIFICATE`, then `BACKUP CERTIFICATE … TO FILE … WITH PRIVATE KEY` onto the
  shared volume; backups `WITH ENCRYPTION` for AES_128 / 192 / 256 and TRIPLE_DES_3KEY (read, D8), each
  uncompressed and with MS_XPRESS and ZSTD,
  with and without `CHECKSUM`, striped once; a TDE database under AES_256 and AES_128; an encrypted
  backup of a TDE database (two certificates); a certificate rotation of the DEK (`ALTER DATABASE
  ENCRYPTION KEY ENCRYPTION BY SERVER CERTIFICATE …`). Oracle: RESTORE on the same server.
- **Committed** (`test/data/backup/encryption`, `encryption_samples.sql`): `enc_sample`, `tde_sample`,
  `tde_sample_xpress`, `tde_sample_enc`, and under `blocksize/` (`encrypted_blocksize.sql`) the forms at 4 to
  64 KB with an encrypted differential over its full; made with two **test-only** certificates created for
  these samples alone, committed with their PVKs and password; nothing else ever uses them. They feed the
  server-free lane and the fuzz seeds.

Secret tests (server-free, `mssql_backup_encryption.test`), as built: the longest scope wins; two secrets at
one scope, the certificate decides; per certificate (2026-11-30): a file needing two takes each from its own
scope, and a longer scope holding another certificate hides nothing; the refusal's wording (`none matches`,
`N match, none holding it: …`); a secret scoped elsewhere never used; `DROP SECRET` makes the next call on a
cached and on an attached backup fail; a wrong password, and another certificate's key, fail at `CREATE
SECRET`; a history leaves a keyless file out with a WARNING, and names the key when no full is left. Not
tested server-free: a secret without a scope, other secret types, stripes and a full and its differential
selecting their own (the oracle matrix reads them).

Version matrix: 2017 / 2019 / 2022 / 2025; the encryptor type (`CERTIFICATE` vs
`CERTIFICATE_OAEP_256`) per version is what the matrix establishes for D7.

Acceptance:
1. Every encrypted and TDE fixture equals RESTORE + SELECT, and equals the plaintext backup of the
   same database where one exists.
2. Every D3 case behaves as stated, with no fall-through to a non-matching scope.
3. A secret that does not unwrap the backup's key or the DEK (D7), a wrong password (at `CREATE SECRET`),
   an EKM-protected backup, an unknown algorithm: each a named error before any row; none an
   InternalException or garbage. A TDE page that does not verify once decrypted (under another DEK, or
   damaged) is passed over by name: its rows not read, with a WARNING, the rest of the table read; refused
   under `fuzzy := 'error'` (review of #670: a page under another DEK is no error before any row).
4. No key byte or password appears in logs, errors, `duckdb_secrets()` or `MSSQL_DEBUG` output
   (grep gate in the lane, as spec 047's `mssql_pool_stats` redaction gate). Partial: `duckdb_secrets()`
   is tested and the source gate covers `src/`; the lane's output gate is open.
5. TDE backups report `fuzzy_status = 'unknown'` until E10, and `fuzzy := 'error'` refuses them.

## Tasks

State as of 2026-11-30 (review of #670): **done**, **partial**, **open**.

1. **Done.** Secret type: registration, parameters, creation-time load through the FileSystem, modulus check,
   redaction, thumbprint shown — 2.5 d
2. **Done.** Key containers: PVK with RC4, `PRIVATEKEYBLOB` → `EVP_PKEY`, PFX, PEM — 2 d
3. **Done.** Selection (D3, D4); per certificate since 2026-11-30 — 1.5 d
4. **Done.** Encrypted container: header fields, unwrap (D7), per-block CBC, decrypt-then-decompress, encrypted
   blocks in the block index; every algorithm E4b measured (AES-128 / 192 / 256, TRIPLE_DES_3KEY) — 2.5 d
4b. **Done** (2026-11-27, [measured](measured/E4c-compressed-tde.md)). **E4c spike**, before task 5 — a TDE
   database's compressed backup (flags `0x2B` / `0xAB` / `0x2F`, block kinds `0x61` / `0x71`): its block
   header, whether the payload is the DEK's ciphertext of compressed pages or the pages' own encryption
   under a compressed stream, and the encrypted variant's two keys — 2–3 d, timeboxed, not in the total
5. **Done.** TDE: the DEK from a data file's SFIN, else the boot page's `FCBFileDEK` (no per-version pin: read
   on 2019, 2022 and 2025, § Risks), DEK unwrap, page decryption in `PageIndex::ReadPage` by the page's flag,
   detection — 2 d
6. **Done.** `mssql_backup_info` fields with and without a key (the surface as built); the named errors — 1 d
7. **Partial.** Key hygiene: holder and zeroising done; the redaction grep gate over the lane's output open
   (Acceptance 4) — 0.5 d
8. **Done.** Fuzz harnesses pvk / keyblob / enc_chain — 1.5 d
9. **Partial.** Fixtures: the generator and the committed test-only samples done; the oracle lane's leg for
   `encrypted` open — 2 d
10. **Done.** Docs: the secret, the selection rule, persistent-secret warning, TDE limits — 1 d
11. **E10 spike** (open) — the TDE log tail: is MQTL encrypted, where is each VLF's DEK record, what is the
    IV; decrypt the 64 KB tail of a quiet TDE backup and a loaded one — 3–5 d, timeboxed, not in the
    total

Built beyond the list above (in its total's tasks 3–6, not estimated apart): the compressed-TDE container with
two key layers (E4c); the PKCS#1 v1.5 unwrap under implicit rejection (D7, 2019 / 2022); TDE page checksum
verification and its pass-over (D7); D4 on attached backups and on a differential's full; a history's keyless
files (D10); D3 per certificate.

Open, beside 7, 9 and 11: the non-ASCII password fallback (§ Security); a backup taken mid-way through an
encryption scan (§ Risks); a block header's `[24:28]` (E4c). `0xAF`: measured and read, spec 101 E9.

**Total ≈ 16.5 days, 3–3.5 weeks**, plus E4c and E10. R§8 phase 1b gave 1–2 weeks for the decryption itself;
the secret type, the selection rule, the CI fixtures and the docs are the rest.

## Risks

- **The TDE log tail (D9)** is the one gap that touches the owner's "no dirt" rule: until E10, a TDE
  backup cannot be shown consistent or recovered.
- **Older versions' encryptor type** (measured, review of #670): 2019 and 2022 wrap with PKCS#1 v1.5, read
  under implicit rejection (D7). The whole `encrypted` matrix is read on both:
  - `mssql_backup_info` equals RESTORE's three answers: 31 sets, 0 differences each. Before 2022 RESTORE says
    `Compressed = 1` for an encrypted backup with no compression and has no `CompressionAlgorithm` column, so
    `compare_info` leaves that field alone there.
  - Every table of every full set equals `plain_full`'s, with no page passed over.
  - The differentials, the rotated DEK's included, read over their fulls.

  2017 is not measured: its image does not start under Rosetta, and the oracle lane holds no encrypted set yet.
- **Partially encrypted databases** (an encryption or decryption scan in progress, a DEK rotation): a page
  says whether it is encrypted (E4c: `m_flagBits` 0x0800, 374 of 374), and the reader decrypts by it, so a
  half-encrypted database reads page by page; not yet measured on a backup taken mid-scan.
  **A regenerated DEK (2026-12-22, 2022 and 2025; spec 101 step B-2):** it marks its pages by a second bit, `m_flagBits`
  0x0400; the next one by 0x0800 again. Everything else is the same (the IV, the checksums). The reader knew 0x0800 alone, so an
  uncompressed backup taken after `REGENERATE` was read as if in clear, and failed on its catalog's first page. Both are
  known now. A backup taken while the key change scan ran (2022) holds pages under both, 23,574 of the new and 30,912 of the
  old. Its SFIN, boot page and MSTL blocks name the new DEK alone; the old one was found once, in the log's area. So the old
  pages are not read (D7; a table whose PFS or IAM page is one is refused), told by their bit, with a checksum or without: the first GAM, SGAM, DCM and BCM pages say which bit is the new
  DEK's: the bit of one that decrypts to its checksum, or to bytes known beforehand (the same on 2017, 2019, 2022 and 2025), or,
  when none does -- the scan had not come to them yet --, the other bit. A backup carrying none of the four leaves it untold (`PageIndex::FindKeyFlag`; review of #877). *Since spec 101 E7 (2026-12-23) they are read: the
  boot page keeps the old DEK under the new one, and the copy found in the log's area was only the log not yet turned over.*
- **PFX**: produced on 17.0.5035.5 (E4b, PBES2 / AES-256); an old Windows export under RC2 / RC4 needs
  OpenSSL's legacy provider and is refused by name (D6).
- **TDE with compression (E4c)**: decoded (2026-11-27). Open: `[24:28]` of a block header (unchecked) and
  `0xAF` (not produced here; spec 101 E9 did). Without its key, such a backup's info is its container header's (D10).
- **Persistent secrets** store the key container and its password unencrypted (DuckDB's design).
- Decided: no explicit `key_secret := 'name'` override in v1, so D3 stays the only rule (DQ-29,
  accepted, [decisions.md](../085-backup-reader-core/decisions.md)).

## References

- RESEARCH.md §2 (verdict on encryption), §6.1 layer 1 (the secret and the selection rule).
- research-web.md §4 (backup encryption), §5 (TDE: DEK in the boot record, the log per VLF).
- E4 §1 (encrypted layout), §2 (PVK), §3 (TDE), §4 (what a reader needs, selection), §5 (unnamed
  fields); `experiments/E4/e4_decrypt_backup.py`, `e4_pvk.py`, `e4_tde_decrypt.py`.
- 085 D5 (page store), D9 (cache), D10 (block index).
