-- Spec 085 PR 2b: the load fixture's backups, taken while load_workload.sql runs (generate.sh waits
-- for its first ticks): a full with CHECKSUM, a compressed full, a differential and a log backup; then a full under
-- the workload and its differential (spec 090 PR 3).
SET NOCOUNT ON;
GO
BACKUP DATABASE bak_load TO DISK = '$(DIR)/load_full.bak' WITH FORMAT, INIT, CHECKSUM, COPY_ONLY, NAME = 'load_full';
GO
BACKUP DATABASE bak_load TO DISK = '$(DIR)/load_xpress.bak' WITH FORMAT, INIT, COPY_ONLY, COMPRESSION, NAME = 'load_xpress';
GO
BACKUP DATABASE bak_load TO DISK = '$(DIR)/load_diff.bak' WITH FORMAT, INIT, DIFFERENTIAL, NAME = 'load_diff';
GO
BACKUP LOG bak_load TO DISK = '$(DIR)/load_log.trn' WITH FORMAT, INIT, NAME = 'load_log';
GO
-- Spec 090 PR 3: a full that is not COPY_ONLY, taken under the workload -- its own tail has changes to redo -- and the
-- differential after it: restore mode over the pair skips the full's redo, which only this pair tests (the other
-- pairs' fulls are taken quiet).
BACKUP DATABASE bak_load TO DISK = '$(DIR)/load_live.bak' WITH FORMAT, INIT, NAME = 'load_live';
GO
BACKUP DATABASE bak_load TO DISK = '$(DIR)/load_live_diff.bak' WITH FORMAT, INIT, DIFFERENTIAL, NAME = 'load_live_diff';
GO
