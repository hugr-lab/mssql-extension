-- Issue #813: a backup whose tail REBUILDs a primary XML index, made by generate.sh as row_window's is: the backup
-- written into a FIFO it reads, held inside its last data pass (the first on 2017), where xml_window_hold.sql commits
-- its changes; xml_window_open.sql's transaction, begun right after it, makes its own and stays open past LastLSN (a
-- RESTORE undoes it). Then xml_window_after, a full taken once that transaction rolled back, nothing changed since.
-- A primary XML index's nodes are an internal table (sys.xml_index_nodes_<object>_<index>, type IT) restore mode does
-- not recover: read as copied, D11's status deciding -- unless the tail described it anew, which makes it
-- unrecoverable (JudgeAsCopied; mssql_backup_tables' fuzzy_status said nothing of it before #813). Each table, a
-- clustered key and an xml column under a primary XML index, and what the tail does:
--   x_rebuilt  rows inserted, then its XML index REBUILT in the hold: its nodes' table given new units
--   x_changed  rows inserted, updated and deleted in the hold and in the open transaction: its nodes' rows change, their
--              units do not
--   x_quiet    nothing: its nodes' table untouched
-- The signals between generate.sh and the sessions are in database xml_window_control, not backed up. Synthetic rows
-- only (T4).
SET NOCOUNT ON;
-- sqlcmd starts with QUOTED_IDENTIFIER off (-I turns it on); an XML index and DML over it need these on.
SET ANSI_NULLS, ANSI_PADDING, ANSI_WARNINGS, ARITHABORT, CONCAT_NULL_YIELDS_NULL, QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_xml_window') IS NOT NULL DROP DATABASE bak_xml_window;
IF DB_ID('xml_window_control') IS NOT NULL DROP DATABASE xml_window_control;
GO
CREATE DATABASE xml_window_control;
GO
CREATE TABLE xml_window_control.dbo.phase (n int NOT NULL);
INSERT INTO xml_window_control.dbo.phase VALUES (0);
CREATE TABLE xml_window_control.dbo.opened (n int NOT NULL);
INSERT INTO xml_window_control.dbo.opened VALUES (0);
GO
CREATE DATABASE bak_xml_window;
ALTER DATABASE bak_xml_window SET RECOVERY FULL;
ALTER DATABASE bak_xml_window SET QUERY_STORE = OFF;
GO
USE bak_xml_window;
GO
-- FULL from its first full backup on.
BACKUP DATABASE bak_xml_window TO DISK = '$(DIR)/xml_window_chain.bak' WITH FORMAT, INIT;
GO
CREATE TABLE dbo.x_rebuilt (id int NOT NULL CONSTRAINT pk_x_rebuilt PRIMARY KEY, doc xml NOT NULL);
CREATE TABLE dbo.x_changed (id int NOT NULL CONSTRAINT pk_x_changed PRIMARY KEY, doc xml NOT NULL);
CREATE TABLE dbo.x_quiet (id int NOT NULL CONSTRAINT pk_x_quiet PRIMARY KEY, doc xml NOT NULL);
GO
WITH n AS (SELECT TOP (300) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
SELECT CAST(i AS int) AS i INTO #n FROM n;
INSERT INTO dbo.x_rebuilt SELECT i, CONCAT('<r id="', i, '"><a>', i % 7, '</a><b>row ', i, '</b><c/></r>') FROM #n;
INSERT INTO dbo.x_changed SELECT i, CONCAT('<r id="', i, '"><a>', i % 5, '</a><b k="', i % 3, '">', i, '</b></r>') FROM #n;
INSERT INTO dbo.x_quiet SELECT i, CONCAT('<q n="', i, '">quiet ', i, '</q>') FROM #n;
DROP TABLE #n;
GO
CREATE PRIMARY XML INDEX pxi_rebuilt ON dbo.x_rebuilt (doc);
CREATE PRIMARY XML INDEX pxi_changed ON dbo.x_changed (doc);
CREATE PRIMARY XML INDEX pxi_quiet ON dbo.x_quiet (doc);
GO
-- Last, so its extents are the file's highest: the second pass copies them again (tail_window's filler).
CREATE TABLE dbo.filler (id int PRIMARY KEY, n int NOT NULL, b varbinary(4000) NOT NULL);
WITH n AS (SELECT TOP (128) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.filler (id, n, b) SELECT i, 0, CRYPT_GEN_RANDOM(4000) FROM n;
GO
CHECKPOINT;
GO
