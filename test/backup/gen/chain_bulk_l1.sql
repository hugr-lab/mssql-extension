-- Spec 090 C3's speed-ups (PR 6): the chain_bulk fixture's first window and its log backup, T open.
SET NOCOUNT ON;
GO
DECLARE @waited int = 0;
WHILE (SELECT t_ready FROM bak_chain_bulk.dbo.ready WITH (READUNCOMMITTED)) = 0
BEGIN
	IF @waited >= 300 THROW 50001, 'chain_bulk: T did not insert its rows in 60 s', 1;
	WAITFOR DELAY '00:00:00.200';
	SET @waited += 1;
END;
GO
USE bak_chain_bulk;
GO
SELECT id, v INTO dbo.loaded FROM dbo.src;
INSERT INTO dbo.grown WITH (TABLOCK) SELECT id + 10000, v FROM dbo.src;
INSERT INTO dbo.lob_loaded WITH (TABLOCK) SELECT id, REPLICATE(CONVERT(varchar(max), v), 200) FROM dbo.src WHERE id BETWEEN 101 AND 160;
TRUNCATE TABLE dbo.reloaded;
INSERT INTO dbo.reloaded WITH (TABLOCK) SELECT id, CONCAT(v, ' again') FROM dbo.src WHERE id <= 2000;
CREATE NONCLUSTERED INDEX ix_indexed ON dbo.indexed (v);
ALTER INDEX ALL ON dbo.rebuilt REBUILD WITH (FILLFACTOR = 70);
UPDATE dbo.appended SET v.WRITE(REPLICATE(CONVERT(varchar(max), 'appended '), 40 * id), NULL, NULL) WHERE id % 2 = 0;
INSERT INTO dbo.keyed_load WITH (TABLOCK) SELECT id * 2 + 1, CONCAT(v, ' keyed') FROM dbo.src ORDER BY id;
BEGIN TRANSACTION;
INSERT INTO dbo.rolled_back WITH (TABLOCK) SELECT id, v FROM dbo.src;
ROLLBACK;
UPDATE dbo.loaded SET v = CONCAT('updated ', id) WHERE id % 500 = 0;
GO
BACKUP LOG bak_chain_bulk TO DISK = '$(DIR)/cb_log1_1.trn', DISK = '$(DIR)/cb_log1_2.trn'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'cb_log1';
GO
