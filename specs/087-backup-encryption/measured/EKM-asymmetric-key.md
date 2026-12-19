# An EKM asymmetric key as a backup's encryptor (spec 087 D11)

Measured 2026-11-29 on SQL Server 2022 CU25 with the SQL Server Connector for Azure Key Vault (a `SERVER ASYMMETRIC
KEY` from an EKM provider as `BACKUP … WITH ENCRYPTION (… SERVER ASYMMETRIC KEY = …)`), read back through tresor's
mint+unwrap (acceptance run: tresor-server 57b9baa, tresor 86406d3). Nine EKM-encrypted files read identical to the
same databases' backups under local keys. The stand was torn down after the run; its files are not kept (they
cannot be decrypted without its vault).

- The container header holds the key's thumbprint where a certificate's would be. It equals
  `sys.asymmetric_keys.thumbprint` and is not derivable from the public key, so the secret names it
  (`THUMBPRINTS [...]`) rather than a certificate.
- The wrap is RSA-OAEP with SHA-1 (a certificate's is OAEP-SHA-256, or PKCS#1 v1.5 on 2019 / 2022). The unwrap is
  the service's: mssql adds no SHA-1 OAEP locally.
- What it unwraps is the same PLAINTEXTKEYBLOB as a certificate's (D7).
