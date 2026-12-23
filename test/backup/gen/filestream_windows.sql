-- Spec 101 E8: the sample test/data/backup/filestream, made on SQL Server 2022 (16.0.4255.1) for Windows, where alone
-- FILESTREAM runs: by hand, not by generate.sh. `filestream access level` 2, C:\sqldata an empty directory of the
-- server's. The rows' expected values in mssql_backup_filestream.test are of the server's own SELECTs of the two states.
--   1. This file down to "The changes".
--   2. BACKUP DATABASE fs_db TO DISK = 'filestream_full.bak' WITH INIT, FORMAT;
--      the same WITH COPY_ONLY, COMPRESSION: filestream_full_xpress.bak
--   3. The changes.
--   4. BACKUP LOG fs_db ... WITH COMPRESSION: filestream_log.bak
--      BACKUP DATABASE fs_db ... WITH DIFFERENTIAL, COMPRESSION: filestream_diff.bak
IF DB_ID('fs_db') IS NOT NULL BEGIN ALTER DATABASE fs_db SET SINGLE_USER WITH ROLLBACK IMMEDIATE; DROP DATABASE fs_db; END
GO
CREATE DATABASE fs_db ON PRIMARY (NAME=fs_data, FILENAME='C:\sqldata\fs_db.mdf', SIZE=8MB),
 FILEGROUP fs_group CONTAINS FILESTREAM (NAME=fs_stream, FILENAME='C:\sqldata\fs_stream')
 LOG ON (NAME=fs_log, FILENAME='C:\sqldata\fs_db.ldf', SIZE=8MB)
 WITH FILESTREAM (NON_TRANSACTED_ACCESS=OFF, DIRECTORY_NAME=N'fs_dir');
GO
ALTER DATABASE fs_db SET RECOVERY FULL;
GO
USE fs_db;
CREATE TABLE dbo.ordinary (id int NOT NULL PRIMARY KEY, name nvarchar(50) NULL, amount decimal(10,2) NULL, at datetime2(3) NOT NULL);
INSERT INTO dbo.ordinary SELECT n, CASE WHEN n%7=0 THEN NULL ELSE N'name '+CAST(n AS nvarchar(10)) END, n*1.25, DATEADD(minute,n,'2020-01-01') FROM (SELECT TOP 200 CAST(ROW_NUMBER() OVER (ORDER BY (SELECT 1)) AS int) n FROM sys.all_columns) s;
CREATE TABLE dbo.docs (id int NOT NULL PRIMARY KEY, guid uniqueidentifier ROWGUIDCOL NOT NULL UNIQUE, note varchar(40) NULL, doc varbinary(max) FILESTREAM NULL, inline_doc varbinary(max) NULL);
INSERT INTO dbo.docs VALUES
 (1,'00000000-0000-0000-0000-000000000001','null',NULL,NULL),
 (2,'00000000-0000-0000-0000-000000000002','empty',0x,0x),
 (3,'00000000-0000-0000-0000-000000000003','one byte',0x41,0x41),
 (4,'00000000-0000-0000-0000-000000000004','small text',CAST('a small filestream value' AS varbinary(max)),CAST('inline' AS varbinary(max))),
 (5,'00000000-0000-0000-0000-000000000005','9000 bytes',CAST(REPLICATE(CAST('0123456789' AS varchar(max)),900) AS varbinary(max)),NULL),
 (6,'00000000-0000-0000-0000-000000000006','1.5 MB',CAST(REPLICATE(CAST('filestream ' AS varchar(max)),143000) AS varbinary(max)),NULL),
 (7,'00000000-0000-0000-0000-000000000007','to be updated',CAST('before the update' AS varbinary(max)),NULL),
 (8,'00000000-0000-0000-0000-000000000008','to be deleted',CAST('gone after the full' AS varbinary(max)),NULL),
 (9,'00000000-0000-0000-0000-000000000009','to become null',CAST('null after the full' AS varbinary(max)),NULL),
 (10,'00000000-0000-0000-0000-000000000010','null to value',NULL,NULL);
GO
USE fs_db;
CREATE TABLE dbo.files AS FILETABLE WITH (FILETABLE_DIRECTORY=N'files', FILETABLE_COLLATE_FILENAME=database_default);
INSERT INTO dbo.files (name, file_stream) VALUES (N'hello.txt', CAST('hello, file table' AS varbinary(max))), (N'empty.bin', 0x), (N'big.txt', CAST(REPLICATE(CAST('big file ' AS varchar(max)),20000) AS varbinary(max)));
INSERT INTO dbo.files (name, is_directory) VALUES (N'folder', 1);
DECLARE @p hierarchyid=(SELECT path_locator FROM dbo.files WHERE name=N'folder');
INSERT INTO dbo.files (name, file_stream, path_locator) VALUES (N'inside.txt', CAST('inside the folder' AS varbinary(max)), @p.GetDescendant(NULL,NULL));
GO

-- The changes
USE fs_db;
UPDATE dbo.docs SET doc=CAST('after the update, longer than before' AS varbinary(max)) WHERE id=7;
DELETE dbo.docs WHERE id=8;
UPDATE dbo.docs SET doc=NULL WHERE id=9;
UPDATE dbo.docs SET doc=CAST('a value where NULL was' AS varbinary(max)) WHERE id=10;
INSERT INTO dbo.docs VALUES (11,'00000000-0000-0000-0000-000000000011','new, 1.2 MB',CAST(REPLICATE(CAST('after full ' AS varchar(max)),110000) AS varbinary(max)),NULL);
UPDATE dbo.ordinary SET amount=-1 WHERE id<=5; DELETE dbo.ordinary WHERE id=200;
UPDATE dbo.files SET file_stream=CAST('hello again' AS varbinary(max)) WHERE name=N'hello.txt';
DELETE dbo.files WHERE name=N'empty.bin';
INSERT INTO dbo.files (name, file_stream) VALUES (N'late.txt', CAST('added after the full' AS varbinary(max)));
GO
