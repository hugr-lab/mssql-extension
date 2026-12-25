-- A transaction left open across backups of adr_columnstore_chain or adr_columnstore_bulk: generate.sh runs one in the
-- background per table, its variables from the environment: DB, WHO (the table it changes), ENDS (COMMIT / ROLLBACK), AT
-- (the dbo.go value it ends at). A load_* table is loaded straight into a compressed rowgroup, 102,400 rows at least;
-- the values repeat, so the segments are small.
SET NOCOUNT ON;
SET XACT_ABORT ON;
SET QUOTED_IDENTIFIER ON;
USE $(DB);
BEGIN TRAN;
IF '$(WHO)' LIKE 'load%'
	INSERT dbo.$(WHO) WITH (TABLOCK) SELECT 100000 + a.id / 10, 7, 'loaded' FROM dbo.src a CROSS JOIN dbo.src b WHERE b.id <= 90 OPTION (MAXDOP 1);
ELSE
	EXEC dbo.change 9, '$(WHO)';
INSERT dbo.ready VALUES ('$(WHO)');
WHILE (SELECT n FROM dbo.go WITH (READUNCOMMITTED)) < $(AT)
	WAITFOR DELAY '00:00:00.200';
$(ENDS);
INSERT dbo.ended VALUES ('$(WHO)');
GO
