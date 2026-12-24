-- Spec 101 E11: partial.sql's changes and the backups over them (its header lists them).
SET NOCOUNT ON;
GO
USE bak_partial;
UPDATE dbo.t_primary SET v = CONCAT('changed ', id) WHERE id % 100 = 1;
UPDATE dbo.t_rw SET v = CONCAT('changed ', id) WHERE id % 100 = 1;
DELETE FROM dbo.t_rw WHERE id % 100 = 2;
UPDATE dbo.t_part SET v = CONCAT('changed ', id) WHERE id % 100 = 1 AND id >= 1000;
-- Rows whose value lies off row in fg_ro (id 4) and in row (id 5).
UPDATE dbo.t_lob_ro SET n = 1 WHERE id IN (4, 5);
DELETE FROM dbo.cs_rw WHERE id = 7;
DELETE FROM dbo.cs_part WHERE id = 1007;
INSERT INTO dbo.cs_part VALUES (1500, 'delta');
GO
BACKUP DATABASE bak_partial READ_WRITE_FILEGROUPS TO DISK = '$(DIR)/pa_partial_diff.bak'
	WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'pa_partial_diff';
BACKUP DATABASE bak_partial TO DISK = '$(DIR)/pa_full_2.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_full_2';
BACKUP DATABASE bak_partial FILEGROUP = 'fg_rw' TO DISK = '$(DIR)/pa_fg_rw.bak'
	WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_fg_rw';
GO
INSERT INTO dbo.t_primary SELECT i + 5000, 'later' FROM dbo.n WHERE i <= 50;
INSERT INTO dbo.t_rw SELECT i + 5000, 'later' FROM dbo.n WHERE i <= 50;
UPDATE dbo.t_part SET v = 'later' WHERE id % 100 = 3 AND id >= 1000;
GO
BACKUP DATABASE bak_partial FILEGROUP = 'fg_rw' TO DISK = '$(DIR)/pa_fg_rw_diff.bak'
	WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'pa_fg_rw_diff';
BACKUP DATABASE bak_partial FILE = 'pa_rw2' TO DISK = '$(DIR)/pa_file_rw2.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_file_rw2';
BACKUP LOG bak_partial TO DISK = '$(DIR)/pa_log.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'pa_log';
BACKUP DATABASE bak_partial TO DISK = '$(DIR)/pa_full_3.bak'
	WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'pa_full_3';
GO
