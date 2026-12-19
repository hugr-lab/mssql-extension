-- Spec 089 PR 1a: the chain fixture's point c03 (D): a differential while T1 is open (its changes before the
-- differential's checkpoint, undone in this state's recovery), then its log backup.
SET NOCOUNT ON;
GO
BACKUP DATABASE bak_chain TO DISK = '$(DIR)/chain_c03_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'chain_c03_diff';
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c03_log.trn' WITH FORMAT, INIT, NAME = 'chain_c03_log';
GO
