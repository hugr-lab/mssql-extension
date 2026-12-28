---
title: Backup Recipes
sidebar_label: Recipes
sidebar_position: 9
---

# Backup Recipes

Each starts from a folder of one database's backups, attached once:

```sql
ATTACH '/backups/sales/*' AS sales (TYPE mssql_backup, history true, recovery true);
```

## Get deleted rows back

Someone ran a `DELETE` without its `WHERE` at 15:30. Read the table as it was a moment before, on the source server's own
clock:

```sql
CREATE TABLE before AS
FROM sales.dbo.orders AT (TIMESTAMP => TIMESTAMP '2026-11-17 15:29:59');
```

Then compare it with the live table, not with the latest backup: rows may have been written to the server since.

```sql
ATTACH 'Server=sql.corp.example;Database=sales;User Id=…;Password=…' AS live (TYPE mssql);

CREATE TABLE lost AS
FROM before WHERE order_id NOT IN (SELECT order_id FROM live.dbo.orders);
```

Look at `lost` before you write it back: a row someone deleted on purpose after 15:29:59 is in it too. Name the columns, and
leave out the ones the server fills itself (computed columns, `rowversion`):

```sql
INSERT INTO live.dbo.orders (order_id, customer_id, amount)
SELECT order_id, customer_id, amount FROM lost;
```

- **Many rows, with an identity column:** an `INSERT` that names the identity column is meant for tens of rows. Load more
  with [`COPY`](../writing/copy.md), which keeps the identity values at the speed of a bulk load:

  ```sql
  COPY (SELECT order_id, customer_id, amount FROM lost) TO 'live.dbo.orders' (FORMAT 'bcp', CREATE_TABLE false);
  ```

- **Triggers and constraints:** the `INSERT` fires the table's triggers and checks its constraints; `COPY` does neither, as
  `bcp`. After a `COPY` SQL Server holds the table's CHECK and FOREIGN KEY constraints as not trusted until you check them:
  `ALTER TABLE dbo.orders WITH CHECK CHECK CONSTRAINT ALL`.
- **`time(7)` and `datetimeoffset(7)`** are read to the microsecond, so their last digit does not come back.

The log backup that covers the `DELETE` has to be in the folder. When the next one is some time away, take one now, into the
same folder and `WITH COPY_ONLY`, so that the scheduled backups' chain is left as it is:

```sql
-- on SQL Server
BACKUP LOG sales TO DISK = '/backups/sales/sales_log_20261117_1540_copy.trn' WITH COPY_ONLY, COMPRESSION, CHECKSUM;
```

## Find when rows were deleted

`table_changes` compares two versions, so ask version by version, newest first, until the rows turn up:

```sql
SELECT snapshot_id, snapshot_time, backup_type FROM sales.snapshots() ORDER BY snapshot_id DESC LIMIT 10;

SELECT change_type, count(*)
FROM sales.table_changes('dbo', 'orders', start_version := 7, end_version := 8, recovery := true)
GROUP BY change_type;
```

The log says which transaction it was, and when it began among the others:

```sql
SELECT transaction_id, name, status, row_operations
FROM mssql_backup_transactions('/backups/sales/sales_log_20261117_1545.trn')
WHERE row_operations > 1000 ORDER BY begin_lsn;
```

## See what changed since yesterday

Which tables, then which rows:

```sql
SELECT schema_name, name, est_pages, schema_events
FROM sales.changed_tables(start_version := 3, end_version := 8, recovery := true)
WHERE NOT is_ms_shipped ORDER BY est_pages DESC;

FROM sales.table_changes('dbo', 'orders', start_version := 3, end_version := 8, recovery := true);
```

And whether someone changed the schema:

```sql
SELECT change_type, coalesce(name, old_name) AS table_name, coalesce(column_name, old_column_name) AS column_name
FROM sales.schema_changes(start_version := 3, end_version := 8) WHERE NOT is_ms_shipped;
```

## Compare one table in two backups

Without a history, over two files. This gives the rows that are new or have new values in the later one; swap the two for the
rows deleted or changed since the earlier one:

```sql
SELECT * FROM mssql_backup_scan('/backups/sales/sales_full_20261227.bak', 'dbo', 'orders', recovery := true)
EXCEPT
SELECT * FROM mssql_backup_scan('/backups/sales/sales_full_20261220.bak', 'dbo', 'orders', recovery := true);
```

`recovery := true` reads the table as `RESTORE` would give it, whatever was being written while the backup was made.

## Take one table out of a backup

To Parquet, or into any database DuckDB writes to:

```sql
COPY (FROM mssql_backup_scan('/backups/sales/sales_full_20261227.bak', 'dbo', 'orders', recovery := true))
TO 'orders.parquet' (COMPRESSION zstd);
```

## Follow a number over time

One point per backup, for a chart of how a table grew. Each version is read on its own, so take the ones you need:

```sql
SELECT 1 AS version, count(*) AS orders, sum(amount) AS amount FROM sales.dbo.orders AT (VERSION => 1)
UNION ALL
SELECT 8, count(*), sum(amount) FROM sales.dbo.orders AT (VERSION => 8)
ORDER BY version;
```

For many points, import the backups into a DuckLake (below) and ask there.

## Update a lake every night

A script for `cron` or any scheduler. It reads the folder anew and applies whatever has arrived; with nothing new it does
nothing, and a run that was cut short goes on where it stopped:

```sql
-- update_lake.sql, run as: duckdb -bail < update_lake.sql
LOAD mssql; LOAD ducklake;
ATTACH '/backups/sales/*' AS bk (TYPE mssql_backup, history true, recovery true);
ATTACH 'ducklake:sales.ducklake' AS lake (DATA_PATH 'lake_files/');

SELECT version, backup_type, tables_changed, rows_inserted, rows_updated, rows_deleted
FROM mssql_backup_apply('bk', 'lake');

SELECT error('behind: ' || string_agg(table_name || ' (' || coalesce(reason, status) || ')', ', '))
FROM mssql_backup_import_status('lake') WHERE lagging HAVING count(*) > 0;
```

The last query fails, naming the tables, when some are behind, so the script ends with an exit code the scheduler can
report.
`step := 'latest'` applies the newest version alone, one snapshot a night however many backups there were.

Once a week, after the full backup was applied, merge the lake's small files and remove what is older than you need. What each
line does, and what it takes away, is in [Small files and old snapshots](ducklake-import.md#small-files-and-old-snapshots):

```sql
-- tidy_lake.sql, run as: duckdb -bail < tidy_lake.sql
LOAD ducklake;
ATTACH 'ducklake:sales.ducklake' AS lake (DATA_PATH 'lake_files/');

CALL ducklake_flush_inlined_data('lake');
CALL ducklake_expire_snapshots('lake', older_than => now() - INTERVAL 30 DAY);
CALL ducklake_rewrite_data_files('lake', delete_threshold => 0.05);
CALL ducklake_merge_adjacent_files('lake');
CALL ducklake_cleanup_old_files('lake', older_than => now() - INTERVAL 1 DAY);
```

## Keep several databases in one lake

```sql
ATTACH '/backups/crm/*' AS crm_bk (TYPE mssql_backup, history true, recovery true);
ATTACH '/backups/erp/*' AS erp_bk (TYPE mssql_backup, history true, recovery true);

FROM mssql_backup_apply('crm_bk', 'lake', parent_schema := 'crm');
FROM mssql_backup_apply('erp_bk', 'lake', parent_schema := 'erp');

SELECT c.name, sum(i.total)
FROM lake.crm.dbo.customers c JOIN lake.erp.dbo.invoices i ON i.customer_no = c.customer_no
GROUP BY c.name;
```

## Keep every change of a table

For an audit, or to answer "what was this row on the 3rd" long after the snapshots have expired:

```sql
FROM mssql_backup_apply('bk', 'lake', keep_history := ['dbo.orders']);
FROM lake.dbo.orders__history LIMIT 100;
```

A history starts with the first version applied after you ask for it, so ask at the first call. A lake that already holds
the newest backup refuses the request until there is another to apply.
[Every change of a table](ducklake-import.md#every-change-of-a-table) explains its columns.

## Check the lake, and mend a table

```sql
FROM mssql_backup_compare('bk', 'lake');                                    -- counts what differs, changes nothing
FROM mssql_backup_apply('bk', 'lake', repair := ['dbo.orders']);            -- puts one table back
```

## Free the space old backups take

:::warning
This deletes the files themselves, and the function knows one lake only. A `RESTORE` of the database, another lake, or a
query `AT` a past time in this folder can need files the lake does not. Run it on a copy of the backups made for reading, or
where the backups you would restore from are kept elsewhere.
:::

Apply the newest backups, look at the list, then delete:

```sql
FROM mssql_backup_cleanup_old_files('lake', older_than := now() - INTERVAL 30 DAY, dry_run := true);
CALL mssql_backup_cleanup_old_files('lake', older_than := now() - INTERVAL 30 DAY);
```
