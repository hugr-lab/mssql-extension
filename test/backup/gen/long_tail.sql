-- Spec 090 D11 step 1.5's measurements: a full backup whose log tail is long -- GBs at will -- under a sustained
-- workload on one hot clustered table, with a transaction open across its end. Made as ddl_window is (generate.sh
-- writes the backup into a FIFO and holds it inside its last data pass): long_tail_open.sql opens the transaction,
-- long_tail_work.sql runs until the log has grown $(LONG_TAIL_MB) MB, then the backup goes on. Not run by default and
-- never committed (FIXTURES=long_tail; its size is the point).
--   hot      $(LONG_TAIL_ROWS) rows, even ids, 200-byte pad: every page updated over and over, odd ids inserted into
--            full pages (splits)
--   cold     never changed
-- The signals between generate.sh and the sessions are in database lt_control, not backed up. Synthetic rows only
-- (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_long_tail') IS NOT NULL DROP DATABASE bak_long_tail;
IF DB_ID('lt_control') IS NOT NULL DROP DATABASE lt_control;
GO
CREATE DATABASE lt_control;
GO
CREATE TABLE lt_control.dbo.phase (n int NOT NULL);
INSERT INTO lt_control.dbo.phase VALUES (0);
CREATE TABLE lt_control.dbo.opened (n int NOT NULL);
INSERT INTO lt_control.dbo.opened VALUES (0);
GO
CREATE DATABASE bak_long_tail ON (NAME = bak_long_tail, FILENAME = '/var/opt/mssql/data/bak_long_tail.mdf')
	LOG ON (NAME = bak_long_tail_log, FILENAME = '/var/opt/mssql/data/bak_long_tail_log.ldf', SIZE = 64MB,
	FILEGROWTH = 256MB);
ALTER DATABASE bak_long_tail SET RECOVERY FULL;
ALTER DATABASE bak_long_tail SET QUERY_STORE = OFF;
GO
USE bak_long_tail;
GO
CREATE TABLE dbo.hot (id int NOT NULL PRIMARY KEY CLUSTERED, v int NOT NULL, pad char(200) NOT NULL);
-- Row locks only: the open transaction's scans would escalate to a table lock the workload then waits behind.
ALTER TABLE dbo.hot SET (LOCK_ESCALATION = DISABLE);
WITH n AS (SELECT TOP ($(LONG_TAIL_ROWS)) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
	FROM sys.all_objects a CROSS JOIN sys.all_objects b CROSS JOIN sys.all_objects c)
INSERT INTO dbo.hot (id, v, pad) SELECT 2 * i, 0, CONCAT('row ', 2 * i) FROM n;
CREATE TABLE dbo.cold (id int NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT INTO dbo.cold (id, v) SELECT TOP (1000) id, v FROM dbo.hot ORDER BY id;
GO
BACKUP DATABASE bak_long_tail TO DISK = '$(DIR)/long_tail_chain.bak' WITH FORMAT, INIT;
CHECKPOINT;
GO
