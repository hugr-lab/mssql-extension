-- Spec 101 E15: the file_logs fixture's file backups, logs and whole backups (file_logs.sql). The
-- waits: points in time between the last steps.
SET NOCOUNT ON;
USE bak_filelogs;
GO
ALTER DATABASE bak_filelogs ADD FILE (NAME = 'fl_b2', FILENAME = '/var/opt/mssql/data/bak_filelogs_b2.ndf', SIZE = 2MB)
	TO FILEGROUP fg_b;
BACKUP DATABASE bak_filelogs FILE = 'fl' TO DISK = '$(DIR)/fl_main.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_main';
EXEC dbo.step 5, 100;
CREATE UNIQUE CLUSTERED INDEX pk_moved ON dbo.t_moved (id) WITH (DROP_EXISTING = ON) ON fg_b;
CREATE TABLE dbo.t_new (id int NOT NULL PRIMARY KEY, v varchar(100) NOT NULL) ON fg_a;
INSERT INTO dbo.t_new SELECT i, CONCAT('new ', i) FROM dbo.n;
BACKUP DATABASE bak_filelogs FILEGROUP = 'fg_b' TO DISK = '$(DIR)/fl_b.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_b';
EXEC dbo.step 6, 100;
BACKUP LOG bak_filelogs TO DISK = '$(DIR)/fl_log_3.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_log_3';
BACKUP DATABASE bak_filelogs TO DISK = '$(DIR)/fl_whole_3.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'fl_whole_3';
GO
WAITFOR DELAY '00:00:01.500';
EXEC dbo.step 7, 100;
WAITFOR DELAY '00:00:01.500';
BACKUP DATABASE bak_filelogs FILEGROUP = 'fg_a' TO DISK = '$(DIR)/fl_a_diff.bak'
	WITH FORMAT, INIT, COMPRESSION, DIFFERENTIAL, NAME = 'fl_a_diff';
INSERT INTO dbo.told VALUES (1);
WHILE EXISTS (SELECT 1 FROM sys.dm_exec_sessions WHERE database_id = DB_ID() AND session_id <> @@SPID)
	WAITFOR DELAY '00:00:00.200';
WAITFOR DELAY '00:00:01.500';
EXEC dbo.step 8, 100;
WAITFOR DELAY '00:00:01.500';
BACKUP LOG bak_filelogs TO DISK = '$(DIR)/fl_log_4.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_log_4';
BACKUP DATABASE bak_filelogs TO DISK = '$(DIR)/fl_whole_4.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'fl_whole_4';
GO
WAITFOR DELAY '00:00:01.500';
EXEC dbo.step 9, 100;
WAITFOR DELAY '00:00:01.500';
BACKUP DATABASE bak_filelogs FILEGROUP = 'fg_a' TO DISK = '$(DIR)/fl_a_2.bak' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_a_2';
WAITFOR DELAY '00:00:01.500';
EXEC dbo.step 10, 100;
WAITFOR DELAY '00:00:01.500';
BACKUP LOG bak_filelogs TO DISK = '$(DIR)/fl_log_5.trn' WITH FORMAT, INIT, COMPRESSION, NAME = 'fl_log_5';
BACKUP DATABASE bak_filelogs TO DISK = '$(DIR)/fl_whole_5.bak' WITH FORMAT, INIT, COMPRESSION, COPY_ONLY, NAME = 'fl_whole_5';
GO
