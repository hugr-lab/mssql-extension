-- Spec 089 PR 1a: the chain fixture's point c05 (L): h_rebuild REBUILT twice more (two in one step), a row of it
-- changed between them; filler dropped and the data file shrunk, which moves pages allocated after filler into the
-- space it left -- those in the file's tail, which the server's background work shapes as well as the scripts
-- (h_shrink's in one generation, h's in another); its log backup.
SET NOCOUNT ON;
GO
USE bak_chain;
GO
ALTER TABLE dbo.h_rebuild REBUILD;
UPDATE dbo.h_rebuild SET v = -v WHERE id % 100 = 0;
ALTER TABLE dbo.h_rebuild REBUILD;
DROP TABLE dbo.filler;
GO
DBCC SHRINKFILE (1, 1) WITH NO_INFOMSGS;
GO
USE master;
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c05_log.trn' WITH FORMAT, INIT, NAME = 'chain_c05_log';
GO
