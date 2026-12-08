---
title: Getting Started
sidebar_position: 2
---

# Quick Start

### Prerequisites

- DuckDB 2.0 (DuckDB 1.5.x: the extension's 0.2.x releases; DuckDB 1.4.x: 0.1.17)
- SQL Server 2019 or later accessible on network (tested in CI on 2022 and 2025). Older versions back to SQL Server
  2012 speak the same protocol (TDS 7.4) and may work, but they are not tested or supported; SQL Server 2012 to 2016
  are past the end of Microsoft's support as well.

### Step 1: Install Extension

```sql
INSTALL mssql FROM community;
LOAD mssql;
```

### Step 2: Connect to SQL Server

#### Option A: Using a Secret (Recommended)

```sql
CREATE SECRET my_sqlserver (
    TYPE mssql,
    host 'localhost',
    trust_server_certificate true,  -- a dev/docker server runs on a self-signed certificate; drop this for a server with a real one
    port 1433,
    database 'master',
    user 'sa',
    password 'YourPassword123'
);

ATTACH '' AS sqlserver (TYPE mssql, SECRET my_sqlserver);
```

#### Option B: Using Connection String

```sql
ATTACH 'Server=localhost,1433;Database=master;User Id=sa;Password=YourPassword123;TrustServerCertificate=yes'
    AS sqlserver (TYPE mssql);
```

### Step 3: Query Data

```sql
-- List schemas
SELECT schema_name FROM duckdb_schemas() WHERE database_name = 'sqlserver';

-- List tables in dbo schema
SELECT table_name FROM duckdb_tables() WHERE database_name = 'sqlserver' AND schema_name = 'dbo';

-- Query a table
FROM sqlserver.dbo.my_table LIMIT 10;
```

### Step 4: Disconnect

```sql
DETACH sqlserver;
DROP SECRET my_sqlserver;
```

