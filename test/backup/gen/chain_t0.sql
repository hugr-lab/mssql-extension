-- Spec 089 PR 1a: the chain fixture's T0, run in the background by generate.sh after chain.sql: it loads the empty heap
-- h_load WITH (TABLOCK) (page images under FULL recovery), updates t0_upd's rows in place and inserts into k in one
-- transaction (its last statement the one chain_c00.sql waits for), then waits -- open
-- across c00's full and log backup -- until chain_c01.sql sets dbo.control.t0_commit, and commits. The full's recovery
-- undoes the load (its pages free again); a differential over that full after the commit holds none of its pages (they
-- changed before the full reset the differential bitmap), so they are the full's copies on both sides.
SET NOCOUNT ON;
SET XACT_ABORT ON;
USE bak_chain;
BEGIN TRANSACTION chain_t0;
WITH n AS (SELECT TOP (1200) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT INTO dbo.h_load WITH (TABLOCK) SELECT i, i, 'l' FROM n;
UPDATE dbo.t0_upd SET v = v + 1000 WHERE id <= 20;
INSERT INTO dbo.k SELECT 4000 + id, id, CONCAT('k t0 ', id), 'k' FROM dbo.quiet WHERE id <= 5;
WHILE (SELECT t0_commit FROM dbo.control WITH (READUNCOMMITTED)) = 0
	WAITFOR DELAY '00:00:00.200';
COMMIT;
GO
