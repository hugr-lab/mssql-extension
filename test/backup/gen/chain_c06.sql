-- Spec 089 PR 1a: the chain fixture's point c06 (D): a differential after T1's commit, the rebuilds and the shrink, then
-- its log backup.
SET NOCOUNT ON;
GO
BACKUP DATABASE bak_chain TO DISK = '$(DIR)/chain_c06_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'chain_c06_diff';
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c06_log.trn' WITH FORMAT, INIT, NAME = 'chain_c06_log';
GO
