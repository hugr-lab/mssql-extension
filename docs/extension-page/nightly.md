### Read a backup, with no SQL Server

Attach a `.bak` file and query its tables. Nothing is restored, and no server has to run.

```sql
ATTACH '/backups/sales_full.bak' AS bk
  (TYPE mssql_backup);
FROM bk.dbo.orders LIMIT 10;
```

### Go back to any moment

Attach a folder of full, differential and log backups, and read the database as it was at a given time.

```sql
ATTACH '/backups/sales/*' AS sales
  (TYPE mssql_backup,
   history true, recovery true);
SELECT count(*) FROM sales.dbo.orders
  AT (TIMESTAMP => TIMESTAMP '2026-12-28 09:12');
```

### See what changed

The rows inserted, updated and deleted between two backups.

```sql
FROM sales.snapshots();  -- shows the versions
FROM sales.table_changes('dbo', 'orders',
  start_version := 41, end_version := 42);
```

### Keep a DuckLake in step

Each backup becomes a snapshot of the lake. Run it again after the next backup: only what changed is written.

```sql
ATTACH 'ducklake:sales.ducklake' AS lake;
FROM mssql_backup_apply('sales', 'lake');
```

---

- **Backups as they are.** Compressed, striped, encrypted and TDE backups, with ordinary, columnstore and
  memory-optimized tables, from a folder or from S3. Checked with backups of SQL Server 2017 to 2025.
  [What it cannot read](https://hugr-lab.com/docs/mssql-extension/next/backups/limits/).
- **SQL Server 2025 types.** `vector` is a `FLOAT[n]` and `json` is `JSON`.
  Nearest-neighbour searches can run on the server.
- **Spatial data and sql_variant.** `geometry` and `geography` keep Z and M and load in bulk. A
  `sql_variant` column is a DuckDB `VARIANT`.
- **Managed identity.** On an Azure virtual machine, and in App Service, Functions and Container Apps, sign in to
  Azure SQL and Fabric with the machine's or the app's own identity: no password and no client secret. So far tried
  against a stand-in for Azure's service, not on Azure.
- **Strict encryption.** `Encrypt=Strict` (TDS 8.0, TLS 1.3) for SQL Server 2022 and later and Azure SQL,
  and a pinned server certificate.
