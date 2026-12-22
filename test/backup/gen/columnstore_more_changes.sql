-- Spec 088 task 8, A5 (the review of #705): a differential over columnstore_more_full, after a CCI's changes as E11
-- measured them (D7): compressed rows deleted (delete-bitmap entries) and updated (an entry and a delta insert), a
-- trickle insert into a delta store, then REORGANIZE (a COMPRESSED rowgroup of the delta store's rows, the delta store
-- a TOMBSTONE), and a column added; cs_long's rows of long (max) values in its delta store changed, removed and added. Each heap twin gets the same rows, so the overlay's CCI must equal its twin.
SET NOCOUNT ON;
GO
USE bak_cs_more;
GO
DELETE FROM dbo.cs_pk WHERE id % 47 = 2;
DELETE FROM dbo.cs_pk_rows WHERE id % 47 = 2;
UPDATE dbo.cs_pk SET v = 'diff' WHERE id % 59 = 1;
UPDATE dbo.cs_pk_rows SET v = 'diff' WHERE id % 59 = 1;
INSERT INTO dbo.cs_pk SELECT value, value % 50, 'trickle' FROM GENERATE_SERIES(7001, 7300) OPTION (MAXDOP 1);
INSERT INTO dbo.cs_pk_rows SELECT value, value % 50, 'trickle' FROM GENERATE_SERIES(7001, 7300) OPTION (MAXDOP 1);
GO
ALTER INDEX cci ON dbo.cs_pk REORGANIZE WITH (COMPRESS_ALL_ROW_GROUPS = ON);
GO
DELETE FROM dbo.cs_addcol WHERE id % 13 = 4;
DELETE FROM dbo.cs_addcol_rows WHERE id % 13 = 4;
ALTER TABLE dbo.cs_addcol ADD late int NOT NULL CONSTRAINT df_cs_addcol_late DEFAULT 7;
ALTER TABLE dbo.cs_addcol_rows ADD late int NOT NULL CONSTRAINT df_cs_addcol_rows_late DEFAULT 7;
GO
INSERT INTO dbo.cs_addcol (id, v, n, d, s, u, late) VALUES (9001, 1, 2, 3, 'diff', N'diff', 8);
INSERT INTO dbo.cs_addcol_rows (id, v, n, d, s, u, late) VALUES (9001, 1, 2, 3, 'diff', N'diff', 8);
GO
DELETE FROM dbo.cs_long WHERE id IN (5, 1009);
UPDATE dbo.cs_long SET v = -1 WHERE id IN (6, 1010);
UPDATE dbo.cs_long SET s = REPLICATE(CAST('changed' AS varchar(max)), 3000) WHERE id IN (7, 1002, 1011);
INSERT INTO dbo.cs_long VALUES (3001, 1, REPLICATE(CAST('added' AS varchar(max)), 2500), N'n', 0x02);
DELETE FROM dbo.cs_long_rows WHERE id IN (5, 1009);
UPDATE dbo.cs_long_rows SET v = -1 WHERE id IN (6, 1010);
UPDATE dbo.cs_long_rows SET s = REPLICATE(CAST('changed' AS varchar(max)), 3000) WHERE id IN (7, 1002, 1011);
INSERT INTO dbo.cs_long_rows VALUES (3001, 1, REPLICATE(CAST('added' AS varchar(max)), 2500), N'n', 0x02);
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_cs_more TO DISK = '$(DIR)/columnstore_more_diff.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'columnstore_more_diff';
GO
