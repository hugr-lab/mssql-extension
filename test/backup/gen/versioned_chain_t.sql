-- The versioned_chain fixture's transaction T, run in the background: deletes and updates of every heap, open across
-- vc_log5, rolled back when dbo.control says so.
SET NOCOUNT ON;
GO
USE bak_versioned;
GO
BEGIN TRANSACTION versioned_chain_t;
DELETE dbo.h_none WHERE id % 17 = 3; DELETE dbo.h_row WHERE id % 17 = 3; DELETE dbo.h_page WHERE id % 17 = 3;
DELETE dbo.h_lob WHERE id % 17 = 3; DELETE dbo.m_heap WHERE id % 17 = 3; DELETE dbo.k_none WHERE id % 17 = 3;
UPDATE dbo.h_none SET s = REPLICATE('t', 600) WHERE id % 19 = 4; UPDATE dbo.h_row SET s = REPLICATE('t', 600) WHERE id % 19 = 4;
UPDATE dbo.h_page SET s = REPLICATE('t', 600) WHERE id % 19 = 4;
UPDATE dbo.ready SET t_ready = 1;
DECLARE @waited int = 0;
WHILE (SELECT t_end FROM dbo.control) = 0 AND @waited < 600
BEGIN
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
ROLLBACK;
GO
