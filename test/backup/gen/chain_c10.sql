-- Spec 089 PR 1a: the chain fixture's point c10 (D): a differential after T2's rollback (its rows those of c09
-- recovered), then its log backup. Spec 090's chain mode appends its points after this one.
SET NOCOUNT ON;
GO
BACKUP DATABASE bak_chain TO DISK = '$(DIR)/chain_c10_diff.bak' WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'chain_c10_diff';
GO
BACKUP LOG bak_chain TO DISK = '$(DIR)/chain_c10_log.trn' WITH FORMAT, INIT, NAME = 'chain_c10_log';
GO
