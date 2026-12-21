-- Issue #813: run while generate.sh holds xml_window's backup inside its last data pass: each table's changes committed
-- (xml_window.sql lists them). Each is in the tail, after the tables' pages' copies.
SET NOCOUNT ON;
SET XACT_ABORT ON;
SET LOCK_TIMEOUT 60000;
SET ANSI_NULLS, ANSI_PADDING, ANSI_WARNINGS, ARITHABORT, CONCAT_NULL_YIELDS_NULL, QUOTED_IDENTIFIER ON;
GO
USE bak_xml_window;
GO
WITH n AS (SELECT TOP (60) 1000 + ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
SELECT CAST(i AS int) AS i INTO #n FROM n;
-- x_rebuilt: rows, then its nodes' table rebuilt (new units; the base table's own are kept).
INSERT INTO dbo.x_rebuilt SELECT i, CONCAT('<r id="', i, '"><a>', i % 7, '</a><b>tail ', i, '</b></r>') FROM #n;
ALTER INDEX pxi_rebuilt ON dbo.x_rebuilt REBUILD;
-- x_changed: its nodes' rows changed, their units kept.
INSERT INTO dbo.x_changed SELECT i, CONCAT('<r id="', i, '"><a>tail</a></r>') FROM #n;
UPDATE dbo.x_changed SET doc = CONCAT('<r id="', id, '"><a>changed</a><b>', id * 2, '</b></r>') WHERE id % 10 = 3;
DELETE FROM dbo.x_changed WHERE id % 10 = 7;
DROP TABLE #n;
GO
