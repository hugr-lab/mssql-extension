-- Spec 088 acceptance 8: columnstore_rebuild.sql's changes, then the differential.
USE bak_cs_rebuild;
GO
ALTER INDEX cci ON dbo.cs_part REBUILD PARTITION = 2 WITH (MAXDOP = 1);
ALTER INDEX cci ON dbo.cs_whole REBUILD WITH (MAXDOP = 1);
CREATE CLUSTERED COLUMNSTORE INDEX cci ON dbo.cs_from_heap WITH (MAXDOP = 1);
DROP INDEX cci ON dbo.cs_to_heap;
TRUNCATE TABLE dbo.cs_trunc;
INSERT INTO dbo.cs_trunc SELECT value FROM GENERATE_SERIES(1, 10);
GO
CREATE TABLE dbo.cs_window_out (id int NOT NULL, v int NULL, INDEX cci CLUSTERED COLUMNSTORE);
ALTER TABLE dbo.cs_window SWITCH PARTITION 1 TO dbo.cs_window_out;
DROP TABLE dbo.cs_window_out;
ALTER PARTITION FUNCTION pf_win() MERGE RANGE (1000);
ALTER PARTITION SCHEME ps_win NEXT USED [PRIMARY];
ALTER PARTITION FUNCTION pf_win() SPLIT RANGE (4000);
GO
CREATE TABLE dbo.cs_slide_out (id int NOT NULL, v int NULL, INDEX cci CLUSTERED COLUMNSTORE);
ALTER TABLE dbo.cs_slide SWITCH PARTITION 1 TO dbo.cs_slide_out;
DROP TABLE dbo.cs_slide_out;
ALTER PARTITION FUNCTION pf_slide() MERGE RANGE (1000);
ALTER INDEX cci ON dbo.cs_slide REBUILD PARTITION = 2 WITH (MAXDOP = 1);
DROP INDEX cci ON dbo.cs_empty;
GO
ALTER INDEX cci ON dbo.cs_reorg REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
ALTER TABLE dbo.rs_heap REBUILD;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_cs_rebuild TO DISK = '$(DIR)/columnstore_rebuild_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'columnstore_rebuild_diff';
GO
