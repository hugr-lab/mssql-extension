-- Issue #813: xml_window.sql's open transaction, run by generate.sh in the background once xml_window_hold.sql has
-- run: x_changed's rows inserted, updated and deleted (its nodes' rows with them). Held open past the backup's end
-- (phase 3), then rolled back: a RESTORE undoes all of it.
SET NOCOUNT ON;
SET XACT_ABORT ON;
SET ANSI_NULLS, ANSI_PADDING, ANSI_WARNINGS, ARITHABORT, CONCAT_NULL_YIELDS_NULL, QUOTED_IDENTIFIER ON;
GO
USE bak_xml_window;
GO
WITH n AS (SELECT TOP (20) 2000 + ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
SELECT CAST(i AS int) AS i INTO #n FROM n;
BEGIN TRANSACTION xw_open;
INSERT INTO dbo.x_changed SELECT i, CONCAT('<r id="', i, '"><a>open</a></r>') FROM #n;
UPDATE dbo.x_changed SET doc = CONCAT('<r id="', id, '"><a>open</a></r>') WHERE id % 10 = 4;
DELETE FROM dbo.x_changed WHERE id % 10 = 8;
UPDATE xml_window_control.dbo.opened SET n = 1;
WHILE (SELECT n FROM xml_window_control.dbo.phase) < 3
	WAITFOR DELAY '00:00:00.200';
ROLLBACK TRANSACTION xw_open;
EXEC sys.sp_flush_log;
UPDATE xml_window_control.dbo.opened SET n = 2;
GO
