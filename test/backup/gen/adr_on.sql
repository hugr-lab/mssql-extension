-- Spec 090 (owner, 2026-12-22): accelerated database recovery turned on in the middle of a log chain, and off again
-- (SQL Server 2019 on): ao_full without it; ao_log1 the ALTER DATABASE and an aborted transaction after it; ao_log2 a
-- committed and an aborted one; ao_log3 it off again, a plain rollback after it; ao_log4 a transaction open
-- (adr_on_open.sql, adr_on_p2.sql). Its version store is made inside the
-- chain, and the full's boot page does not know of it (no SET ... OFF before the full: it would leave its mark there).
-- ao_log3 holds the version cleaner's records too. Synthetic rows only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_adr_on') IS NOT NULL DROP DATABASE bak_adr_on;
GO
CREATE DATABASE bak_adr_on;
GO
ALTER DATABASE bak_adr_on SET RECOVERY FULL;
USE bak_adr_on;
GO
CREATE TABLE dbo.u (id int NOT NULL PRIMARY KEY, v bigint NOT NULL, s varchar(3000) NULL);
CREATE TABLE dbo.h (id int NOT NULL, v bigint NOT NULL, s varchar(3000) NULL);
INSERT dbo.u SELECT TOP 1200 ROW_NUMBER() OVER (ORDER BY (SELECT 1)), 1, REPLICATE('a', 60) FROM sys.all_columns a CROSS JOIN sys.all_columns b;
INSERT dbo.h SELECT * FROM dbo.u;
-- For adr_on_open.sql: keys that take in its transaction's id in this database's log, which a version tag ends in: a new
-- database's own small count (some 1,400 - 1,700 here), not the server's CURRENT_TRANSACTION_ID().
CREATE TABLE dbo.w (id bigint NOT NULL PRIMARY KEY, v int NOT NULL);
INSERT dbo.w SELECT TOP 6000 ROW_NUMBER() OVER (ORDER BY (SELECT 1)), 1 FROM sys.all_columns a CROSS JOIN sys.all_columns b;
CREATE TABLE dbo.ready (name varchar(20) NOT NULL);
CREATE TABLE dbo.go (n int NOT NULL);
INSERT dbo.go VALUES (0);
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_on TO DISK = '$(DIR)/ao_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ao_full';
GO
USE master;
ALTER DATABASE bak_adr_on SET ACCELERATED_DATABASE_RECOVERY = ON WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_on;
GO
BEGIN TRAN;
UPDATE dbo.u SET v = 2, s = REPLICATE('b', 700) WHERE id % 2 = 0;
DELETE dbo.h WHERE id % 3 = 0;
UPDATE dbo.h SET v = 2, s = REPLICATE('b', 700) WHERE id % 3 = 1;
INSERT dbo.u SELECT id + 5000, 2, 'aborted' FROM dbo.u WHERE id % 5 = 0;
ROLLBACK;
CHECKPOINT;
GO
BACKUP LOG bak_adr_on TO DISK = '$(DIR)/ao_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ao_log1';
GO
UPDATE dbo.u SET v = 3 WHERE id % 4 = 0;
DELETE dbo.h WHERE id % 7 = 0;
GO
BEGIN TRAN;
UPDATE dbo.u SET v = 4, s = 'aborted' WHERE id % 3 = 0;
DELETE dbo.u WHERE id % 5 = 0;
UPDATE dbo.h SET v = 4;
ROLLBACK;
CHECKPOINT;
GO
BACKUP LOG bak_adr_on TO DISK = '$(DIR)/ao_log2.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ao_log2';
GO
EXEC sys.sp_persistent_version_cleanup N'bak_adr_on';
GO
USE master;
ALTER DATABASE bak_adr_on SET ACCELERATED_DATABASE_RECOVERY = OFF WITH ROLLBACK IMMEDIATE;
GO
USE bak_adr_on;
GO
UPDATE dbo.u SET v = 5 WHERE id % 6 = 0;
BEGIN TRAN;
UPDATE dbo.u SET v = 6, s = 'aborted' WHERE id % 2 = 1;
DELETE dbo.h WHERE id % 2 = 0;
ROLLBACK;
CHECKPOINT;
GO
BACKUP LOG bak_adr_on TO DISK = '$(DIR)/ao_log3.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ao_log3';
GO
USE master;
GO
