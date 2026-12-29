---
description: Query and load SQL Server, Azure SQL and Microsoft Fabric from DuckDB, with no ODBC or JDBC driver.
license: MIT
docs: https://hugr-lab.com/docs/mssql-extension/
---

## SQL Server tables are tables in DuckDB

Attach a database, then read its tables, join them with your files and write the results back. The extension speaks
SQL Server's own protocol, so there is no ODBC or JDBC driver to install.

### Join SQL Server with Parquet

```sql
SELECT c.region, sum(s.amount) AS total
FROM read_parquet('sales/*.parquet') s
JOIN ms.dbo.customers c ON c.id = s.customer_id
GROUP BY c.region;
```

### Load files into SQL Server

```sql
COPY (FROM 'sales/*.parquet')
TO 'ms.dbo.sales' (FORMAT bcp);
```

It creates the table if there is none and appends to one that exists.

## What you get

- **SQL Server does its share.** A query over one database's tables, with joins and aggregates, runs there as
  one T-SQL statement whenever it can be written in T-SQL, and only the result comes back. `EXPLAIN` shows the
  T-SQL.
- **Fast loads.** `COPY`, `CREATE TABLE AS` and large inserts use SQL Server's bulk load
  protocol.
- **Writes, not only reads.** `INSERT`, `UPDATE`, `DELETE` and `MERGE`, in
  transactions.
- **Your own T-SQL.** `mssql_scan('ms', '...')` runs any query, `mssql_exec` any statement.
- **The logins you have.** SQL logins, Entra ID for Azure SQL and Fabric, Kerberos and Windows logins.

## Connect

### SQL Server

```sql
CREATE SECRET sales_db (TYPE mssql,
  host 'sql.example.com', port 1433,
  database 'sales',
  user 'reader', password '...');
ATTACH '' AS ms (TYPE mssql, SECRET sales_db);

FROM ms.dbo.customers LIMIT 10;
```

### Azure SQL, with your Azure CLI login

```sql
INSTALL azure; LOAD azure;
CREATE SECRET az (TYPE azure,
  PROVIDER credential_chain, CHAIN 'cli');
ATTACH
  'Server=db.database.windows.net;Database=sales'
  AS ms (TYPE mssql, AZURE_SECRET 'az');
```

## Good to know

- It works with SQL Server 2019 and later, Azure SQL and Microsoft Fabric. What Fabric Warehouse and Azure Synapse cannot
  do is refused with a clear error.
- The server's certificate is checked. For a self-signed one, as in the Docker image, add
  `trust_server_certificate true` to the secret.
- Text compared on SQL Server follows the column's collation: there `'abc'` often finds `'ABC'` too.
  `GROUP BY` and `DISTINCT` can follow it too, and it decides which rows `UPDATE` and
  `DELETE` change.
- Give a table a primary key or a unique index if you update or delete its rows. Without one, a statement works
  only when SQL Server can pick the rows by itself. One that joins a file or uses a DuckDB-only function is refused.
- Version 0.3.0 can damage non-ASCII text when it creates a SQL Server table from a `varchar` column of another
  one, unless that column is UTF-8. This is fixed for 0.4.0. Parquet files are not affected.
