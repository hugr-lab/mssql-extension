-- Spec 090 (row counts): the bulk_rows fixture's loads with no checkpoint after them, then its first log backup, T open.
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT t_ready FROM bak_bulk_rows.dbo.ready WITH (READUNCOMMITTED)) = 0
BEGIN
	IF @waited >= 300 THROW 50001, 'bulk_rows: T did not make its changes in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
USE bak_bulk_rows;
GO
INSERT INTO dbo.committed SELECT id, v FROM dbo.src;
INSERT INTO dbo.has_rows SELECT id, v FROM dbo.src;
INSERT INTO dbo.heap SELECT id, v FROM dbo.src;
INSERT INTO dbo.deleted SELECT id, v FROM dbo.src;
DELETE FROM dbo.deleted WHERE id BETWEEN 300 AND 799;
BEGIN TRANSACTION;
INSERT INTO dbo.rolled_back SELECT id, v FROM dbo.src;
ROLLBACK;
BEGIN TRANSACTION;
SAVE TRANSACTION s;
INSERT INTO dbo.savepoint SELECT id, v FROM dbo.src;
ROLLBACK TRANSACTION s;
INSERT INTO dbo.savepoint VALUES (1, 1), (2, 2);
COMMIT;
INSERT INTO dbo.by_row SELECT id, v FROM dbo.src;
INSERT INTO dbo.by_page SELECT id, v FROM dbo.src;
BEGIN TRANSACTION;
INSERT INTO dbo.by_page_rolled_back SELECT id, v FROM dbo.src;
ROLLBACK;
GO
BEGIN TRANSACTION;
DELETE FROM dbo.fwd_rolled_back WHERE id <= 100;
ROLLBACK;
BEGIN TRANSACTION;
SAVE TRANSACTION s;
DELETE FROM dbo.fwd_savepoint WHERE id <= 100;
ROLLBACK TRANSACTION s;
DELETE FROM dbo.fwd_savepoint WHERE id <= 10;
COMMIT;
DELETE FROM dbo.fwd_deleted WHERE id <= 100;
BEGIN TRANSACTION;
UPDATE dbo.fwd_made SET s = REPLICATE('b', 800) WHERE id % 2 = 0;
ROLLBACK;
GO
SET XACT_ABORT OFF;
BEGIN TRANSACTION;
BEGIN TRY
	INSERT INTO dbo.failed SELECT id, 10 / (1000 - id) FROM dbo.src;
END TRY
BEGIN CATCH
	IF ERROR_NUMBER() <> 8134 THROW;
END CATCH;
IF XACT_STATE() <> 1 THROW 50004, 'bulk_rows: the failed load ended its transaction', 1;
INSERT INTO dbo.failed VALUES (7, 7);
COMMIT;
GO
BACKUP LOG bak_bulk_rows TO DISK = '$(DIR)/br_log1.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'br_log1';
GO
