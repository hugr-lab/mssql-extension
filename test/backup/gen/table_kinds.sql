-- The table_kinds fixture (owner, 2026-12-21): kinds of table no other fixture holds, each read as the server reads it.
-- PR 1a, the kinds the reader should read already:
--   ledger tables (2022 on) -- an updatable one with its history table, an append-only one;
--   internal tables that hold rows -- change tracking's side table, a Service Broker queue's messages -- and change data
--   capture's tables, filled by sys.sp_cdc_scan (no SQL Server Agent needed).
-- A quiet full backup (no transaction open, the queue delivered, capture scanned), compared with RESTORE on every version.
-- Synthetic values only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_table_kinds') IS NOT NULL DROP DATABASE bak_table_kinds;
GO
CREATE DATABASE bak_table_kinds;
GO
USE bak_table_kinds;
GO

-- 1. Ledger tables (2022 on): GENERATED ALWAYS ledger columns, an updatable table's history.
IF CAST(SERVERPROPERTY('ProductMajorVersion') AS int) >= 16
BEGIN
	EXEC(N'CREATE TABLE dbo.l_account (id int NOT NULL PRIMARY KEY, owner nvarchar(40) NOT NULL, balance decimal(12, 2) NOT NULL)
		WITH (SYSTEM_VERSIONING = ON (HISTORY_TABLE = dbo.l_account_history), LEDGER = ON)');
	EXEC(N'CREATE TABLE dbo.l_audit (id int NOT NULL, msg nvarchar(100) NOT NULL) WITH (LEDGER = ON (APPEND_ONLY = ON))');
	EXEC(N'INSERT INTO dbo.l_account (id, owner, balance) VALUES (1, N''ann'', 100.00), (2, N''bob'', 250.50), (3, N''cid'', 0.00)');
	EXEC(N'UPDATE dbo.l_account SET balance = balance + 10 WHERE id IN (1, 2)');
	EXEC(N'DELETE FROM dbo.l_account WHERE id = 3');
	EXEC(N'INSERT INTO dbo.l_audit (id, msg) VALUES (1, N''opened''), (2, N''credited''), (3, N''closed'')');
END
GO

-- 2. Change tracking: its side table (an internal table) holds a row per change.
ALTER DATABASE bak_table_kinds SET CHANGE_TRACKING = ON (CHANGE_RETENTION = 30 DAYS, AUTO_CLEANUP = OFF);
GO
CREATE TABLE dbo.ct_item (id int NOT NULL PRIMARY KEY, v int NULL, s nvarchar(20) NULL);
ALTER TABLE dbo.ct_item ENABLE CHANGE_TRACKING WITH (TRACK_COLUMNS_UPDATED = ON);
GO
INSERT INTO dbo.ct_item VALUES (1, 10, N'a'), (2, 20, N'b'), (3, 30, N'c'), (4, 40, N'd');
UPDATE dbo.ct_item SET v = v + 1 WHERE id IN (1, 2);
UPDATE dbo.ct_item SET s = N'x' WHERE id = 4;
DELETE FROM dbo.ct_item WHERE id = 3;
GO
-- Change tracking enabled on tables already holding rows (their older records written without its column), one
-- ROW-compressed and one PAGE-compressed (rebuilt, so its pages are), then rows changed and added.
CREATE TABLE dbo.ct_before (id int NOT NULL PRIMARY KEY, v int NULL, s nvarchar(20) NULL);
CREATE TABLE dbo.ct_row (id int NOT NULL PRIMARY KEY, v int NULL, s nvarchar(20) NULL) WITH (DATA_COMPRESSION = ROW);
CREATE TABLE dbo.ct_page (id int NOT NULL PRIMARY KEY, v int NULL, s nvarchar(40) NULL) WITH (DATA_COMPRESSION = PAGE);
GO
INSERT INTO dbo.ct_before VALUES (1, 10, N'a'), (2, 20, N'b'), (3, 30, N'c');
INSERT INTO dbo.ct_row VALUES (1, 10, N'a'), (2, 20, N'b'), (3, 30, N'c');
INSERT INTO dbo.ct_page (id, v, s)
SELECT n, n % 7, N'page row ' + CAST(n % 13 AS nvarchar(10))
FROM (SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_columns a CROSS JOIN sys.all_columns b) t;
ALTER INDEX ALL ON dbo.ct_page REBUILD WITH (DATA_COMPRESSION = PAGE);
GO
ALTER TABLE dbo.ct_before ENABLE CHANGE_TRACKING;
ALTER TABLE dbo.ct_row ENABLE CHANGE_TRACKING WITH (TRACK_COLUMNS_UPDATED = ON);
ALTER TABLE dbo.ct_page ENABLE CHANGE_TRACKING;
GO
UPDATE dbo.ct_before SET v = 21 WHERE id = 2;
INSERT INTO dbo.ct_before VALUES (4, 40, N'd');
UPDATE dbo.ct_row SET s = N'B' WHERE id = 2;
INSERT INTO dbo.ct_row VALUES (4, 40, N'd');
DELETE FROM dbo.ct_row WHERE id = 1;
UPDATE dbo.ct_page SET v = 100 + v WHERE id % 100 = 0;
INSERT INTO dbo.ct_page VALUES (2001, 1, N'added'), (2002, 2, N'added');
GO

-- 3. A Service Broker queue holding messages (its internal table, queue_messages_<id>): a dialog in the database, three
-- messages sent and left unreceived.
ALTER DATABASE bak_table_kinds SET ENABLE_BROKER WITH ROLLBACK IMMEDIATE;
GO
CREATE MESSAGE TYPE tk_msg VALIDATION = NONE;
CREATE CONTRACT tk_contract (tk_msg SENT BY INITIATOR);
CREATE QUEUE dbo.tk_target_q;
CREATE QUEUE dbo.tk_initiator_q;
CREATE SERVICE tk_target ON QUEUE dbo.tk_target_q (tk_contract);
CREATE SERVICE tk_initiator ON QUEUE dbo.tk_initiator_q;
GO
DECLARE @h uniqueidentifier;
BEGIN DIALOG CONVERSATION @h FROM SERVICE tk_initiator TO SERVICE 'tk_target' ON CONTRACT tk_contract
	WITH ENCRYPTION = OFF;
SEND ON CONVERSATION @h MESSAGE TYPE tk_msg (CAST(N'message one' AS varbinary(max)));
SEND ON CONVERSATION @h MESSAGE TYPE tk_msg (CAST(N'message two' AS varbinary(max)));
SEND ON CONVERSATION @h MESSAGE TYPE tk_msg (CAST(REPLICATE(N'long ', 400) AS varbinary(max)));
GO
-- Delivery is asynchronous: wait for the three.
DECLARE @n int = 0, @tries int = 0;
WHILE @n < 3 AND @tries < 60
BEGIN
	SELECT @n = COUNT(*) FROM dbo.tk_target_q;
	IF @n < 3 WAITFOR DELAY '00:00:01';
	SET @tries += 1;
END
IF @n < 3 RAISERROR('the queue holds %d messages, not 3', 16, 1, @n);
GO

-- 4. Change data capture: its change table (cdc.dbo_cdc_item_CT, a user table of schema cdc) and lsn_time_mapping,
-- filled by one sys.sp_cdc_scan (no SQL Server Agent: the capture job is not run).
EXEC sys.sp_cdc_enable_db;
GO
CREATE TABLE dbo.cdc_item (id int NOT NULL PRIMARY KEY, v nvarchar(20) NULL);
GO
EXEC sys.sp_cdc_enable_table @source_schema = N'dbo', @source_name = N'cdc_item', @role_name = NULL,
	@supports_net_changes = 1;
GO
INSERT INTO dbo.cdc_item VALUES (1, N'one'), (2, N'two'), (3, N'three');
UPDATE dbo.cdc_item SET v = N'TWO' WHERE id = 2;
DELETE FROM dbo.cdc_item WHERE id = 3;
GO
EXEC sys.sp_cdc_scan @maxtrans = 500, @maxscans = 10, @continuous = 0;
GO
DECLARE @n int = (SELECT COUNT(*) FROM cdc.dbo_cdc_item_CT);
IF @n < 5 RAISERROR('cdc.dbo_cdc_item_CT holds %d rows, not 5 or more', 16, 1, @n);
GO

CHECKPOINT;
GO
BACKUP DATABASE bak_table_kinds TO DISK = '$(DIR)/table_kinds_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION,
	NAME = 'table_kinds_full';
GO
