-- Spec 090 C4b: chain_shapes' T, run in the background by generate.sh after csh_full1. It updates k and waits, open
-- across csh_log1 and csh_log2, until chain_shapes_p2.sql sets dbo.phase to 1; then it TRUNCATEs tr, loads a few rows
-- into it again, adds a column to ddl_t, and commits before csh_log3. A step from csh_log2's version reads the TRUNCATE
-- from the logs between the states, and its BEGIN lies in csh_log1, before the step's older bound: the reach-back to
-- W (C3's logged_to_watermark).
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain_shapes;
BEGIN TRANSACTION chain_shapes_t;
UPDATE dbo.k SET v = v + 1000, note = CONCAT('k ', id, ' t') WHERE id <= 10;
INSERT INTO dbo.k VALUES (5001, 1, 'k t 5001'), (5002, 2, 'k t 5002');
WHILE (SELECT n FROM dbo.phase WITH (READUNCOMMITTED)) < 1
	WAITFOR DELAY '00:00:00.200';
TRUNCATE TABLE dbo.tr;
WITH n AS (SELECT TOP (10) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects)
INSERT INTO dbo.tr SELECT i, i * 10 FROM n;
ALTER TABLE dbo.ddl_t ADD t_col int NULL;
COMMIT;
GO
