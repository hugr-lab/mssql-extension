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

To try a version before its release, see [Release candidates](#release-candidates).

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

## Release candidates

`INSTALL mssql FROM community` gives the latest release, and is the way to install the extension. Release candidates and
early access builds are not published there: they come from Hugr Lab's own repository, by their version. Add the repository
once; DuckDB keeps it for later sessions:

```sql
SET allow_extension_repositories = 'allowed';      -- needed to add the repository, not to use it
CREATE EXTENSION REPOSITORY hugr WITH PREFIX 'https://extensions.hugr-lab.com/stable';
```

Then install a candidate, and load it in every session:

```sql
INSTALL mssql FROM hugr VERSION 'v0.4.0-rc1';
LOAD mssql FROM hugr;
```

- **`LOAD … FROM hugr` is needed in each session.** DuckDB loads an extension from an added repository only when the
  repository is named: a plain `LOAD mssql` loads the community release if that is installed, and fails if it is not. The two
  are kept side by side.
- **A session uses the one it loads first.** `LOAD mssql FROM hugr` after `LOAD mssql` changes nothing, with no message.
  `SELECT mssql_version();` shows which one is loaded.
- **To move to another candidate** use `FORCE INSTALL mssql FROM hugr VERSION '…'` and start a new session. Without `FORCE` the
  installed one stays, with no message.
- **`UPDATE EXTENSIONS` replaces a candidate** with the latest release in the repository, without asking, even when that is
  the older version. To have the candidate back, use `FORCE INSTALL` as above.
- **To go back to the release** start a new session and use the community one: `INSTALL mssql FROM community`, if it is not
  installed yet, and a plain `LOAD mssql`. The candidate may stay installed beside it. `FORCE INSTALL mssql FROM hugr`, with
  no version, puts the latest release in the candidate's place; that copy still needs `LOAD mssql FROM hugr`.
- A candidate is built for one DuckDB version, which its release notes name.
