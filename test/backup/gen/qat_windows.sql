-- Spec 101 E9: the QAT_DEFLATE sample, committed in part under test/data/backup/qat. Not run by generate.sh, whose
-- servers are Linux containers: QAT_DEFLATE is written on Windows only (SQL Server 2022 and later). Run by hand:
--   1. install Intel's QATzip and ISA-L (its Windows driver package; software mode needs no device);
--   2. ALTER SERVER CONFIGURATION SET HARDWARE_OFFLOAD = ON (ACCELERATOR = QAT, MODE = SOFTWARE), as below; restart the
--      server; sys.dm_server_accelerator_status then says mode SOFTWARE;
--   3. a test-only certificate, qat_cert, exported with its key; then this script.
-- The databases' statements are the ones the sample was made with. The BACKUP statements are written after the options
-- the backups' headers show.
EXEC sp_configure 'show advanced options', 1; RECONFIGURE;
EXEC sp_configure 'hardware offload enabled', 1; RECONFIGURE;
ALTER SERVER CONFIGURATION SET HARDWARE_OFFLOAD = ON (ACCELERATOR = QAT, MODE = SOFTWARE);
GO
IF DB_ID('qat_db') IS NOT NULL BEGIN ALTER DATABASE qat_db SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE qat_db; END
IF DB_ID('qat_tde') IS NOT NULL BEGIN ALTER DATABASE qat_tde SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE qat_tde; END
GO
CREATE DATABASE qat_db ON (NAME=qat_data, FILENAME='C:\sqldata\qat_db.mdf', SIZE=8MB) LOG ON (NAME=qat_log, FILENAME='C:\sqldata\qat_db.ldf', SIZE=8MB);
GO
ALTER DATABASE qat_db SET RECOVERY FULL;
GO
USE qat_db;
CREATE TABLE dbo.repetitive (id int NOT NULL PRIMARY KEY, name nvarchar(60) NOT NULL, amount decimal(12,2) NULL, at datetime2(3) NOT NULL);
INSERT INTO dbo.repetitive SELECT n, N'repetitive name '+CAST(n%50 AS nvarchar(10)), CASE WHEN n%11=0 THEN NULL ELSE n*0.25 END, DATEADD(minute,n,'2020-01-01') FROM (SELECT TOP 20000 CAST(ROW_NUMBER() OVER (ORDER BY (SELECT 1)) AS int) n FROM sys.all_columns a CROSS JOIN sys.all_columns b) s;
CREATE TABLE dbo.random_bytes (id int NOT NULL PRIMARY KEY, b varbinary(4000) NOT NULL);
INSERT INTO dbo.random_bytes SELECT TOP 500 ROW_NUMBER() OVER (ORDER BY (SELECT 1)), CRYPT_GEN_RANDOM(4000) FROM sys.all_columns;
CREATE TABLE dbo.long_text (id int NOT NULL PRIMARY KEY, t varchar(max) NULL);
INSERT INTO dbo.long_text SELECT n, REPLICATE(CAST('row '+CAST(n AS varchar(10))+' of a long text; ' AS varchar(max)),2000) FROM (SELECT TOP 10 ROW_NUMBER() OVER (ORDER BY (SELECT 1)) n FROM sys.all_columns) s;
CHECKPOINT;
GO
CREATE DATABASE qat_tde ON (NAME=qat_tde_data, FILENAME='C:\sqldata\qat_tde.mdf', SIZE=8MB) LOG ON (NAME=qat_tde_log, FILENAME='C:\sqldata\qat_tde.ldf', SIZE=8MB);
GO
ALTER DATABASE qat_tde SET RECOVERY SIMPLE;
GO
USE qat_tde;
SELECT * INTO dbo.repetitive FROM qat_db.dbo.repetitive WHERE id<=5000;
SELECT * INTO dbo.random_bytes FROM qat_db.dbo.random_bytes WHERE id<=50;
CREATE DATABASE ENCRYPTION KEY WITH ALGORITHM = AES_256 ENCRYPTION BY SERVER CERTIFICATE qat_cert;
ALTER DATABASE qat_tde SET ENCRYPTION ON;	-- and wait for its scan's end (encryption_state 3)
GO
USE master;
BACKUP DATABASE qat_db TO DISK = 'qat_full.bak' WITH FORMAT, COMPRESSION (ALGORITHM = QAT_DEFLATE), NAME = 'qat_full';
BACKUP DATABASE qat_db TO DISK = 'qat_full_plain.bak' WITH FORMAT, COPY_ONLY, NO_COMPRESSION, NAME = 'qat_full_plain';
BACKUP DATABASE qat_db TO DISK = 'qat_full_xpress.bak' WITH FORMAT, COPY_ONLY, COMPRESSION (ALGORITHM = MS_XPRESS), NAME = 'qat_full_xpress';
BACKUP DATABASE qat_db TO DISK = 'qat_full_checksum.bak' WITH FORMAT, COPY_ONLY, CHECKSUM, COMPRESSION (ALGORITHM = QAT_DEFLATE), NAME = 'qat_full_checksum';
BACKUP DATABASE qat_db TO DISK = 'qat_stripe_1.bak', DISK = 'qat_stripe_2.bak' WITH FORMAT, COPY_ONLY, COMPRESSION (ALGORITHM = QAT_DEFLATE), NAME = 'qat_stripe';
BACKUP DATABASE qat_db TO DISK = 'qat_encrypted.bak' WITH FORMAT, COPY_ONLY, COMPRESSION (ALGORITHM = QAT_DEFLATE), NAME = 'qat_encrypted',
	ENCRYPTION (ALGORITHM = AES_256, SERVER CERTIFICATE = qat_cert);
GO
USE qat_db;
UPDATE dbo.repetitive SET amount=-1 WHERE id%100=0; DELETE dbo.repetitive WHERE id BETWEEN 501 AND 600;
INSERT INTO dbo.repetitive SELECT 30000+id, N'added', id, '2024-01-01' FROM dbo.repetitive WHERE id<=300;
UPDATE dbo.random_bytes SET b=CRYPT_GEN_RANDOM(3000) WHERE id<=20;
GO
USE master;
BACKUP LOG qat_db TO DISK = 'qat_log_plain.bak' WITH FORMAT, COPY_ONLY, NO_COMPRESSION, NAME = 'qat_log_plain';
BACKUP LOG qat_db TO DISK = 'qat_log.bak' WITH FORMAT, COMPRESSION (ALGORITHM = QAT_DEFLATE), NAME = 'qat_log';
BACKUP DATABASE qat_db TO DISK = 'qat_diff_plain.bak' WITH FORMAT, DIFFERENTIAL, NO_COMPRESSION, NAME = 'qat_diff_plain';
BACKUP DATABASE qat_db TO DISK = 'qat_diff.bak' WITH FORMAT, DIFFERENTIAL, COMPRESSION (ALGORITHM = QAT_DEFLATE), NAME = 'qat_diff';
BACKUP DATABASE qat_tde TO DISK = 'qat_tde_plain.bak' WITH FORMAT, COPY_ONLY, NO_COMPRESSION, NAME = 'qat_tde_plain';
BACKUP DATABASE qat_tde TO DISK = 'qat_tde_full.bak' WITH FORMAT, COMPRESSION (ALGORITHM = QAT_DEFLATE), NAME = 'qat_tde_full';
GO
