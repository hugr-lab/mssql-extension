-- Spec 090 C3 speed-ups: a large chain for changes_bench.py (big_chain.sh; not run by CI) -- a database of some hundreds
-- of MB (its values random, so its backups compress by half at most), a full, log backups of tens of MB, a differential
-- in the middle; every backup compressed. The steps: updates spread over every page of `big` and inserts, a heap's
-- deletes (log1); off-row values replaced, a TRUNCATE and a reload (log2); the differential; updates of a tenth of
-- `big` (log3); one row of `quiet` (log4: every other table untouched); a heap REBUILT and updated (log5). Versions are
-- numbered by finish dates: a pause before each backup.
SET NOCOUNT ON;
CREATE DATABASE bak_big_chain;
ALTER DATABASE bak_big_chain SET RECOVERY FULL;
GO
USE bak_big_chain;
CREATE TABLE big (id int NOT NULL PRIMARY KEY, grp int NOT NULL, v int NOT NULL, payload varchar(400) NOT NULL);
CREATE TABLE heap_t (id int NOT NULL, v int NOT NULL, payload varchar(300) NOT NULL);
CREATE TABLE lob_t (id int NOT NULL PRIMARY KEY, doc varchar(max) NOT NULL);
CREATE TABLE trunc_t (id int NOT NULL PRIMARY KEY, payload varchar(200) NOT NULL);
CREATE TABLE quiet (id int NOT NULL PRIMARY KEY, v int NOT NULL);
GO
;WITH n AS (SELECT TOP (400000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
            FROM sys.all_objects a CROSS JOIN sys.all_objects b CROSS JOIN sys.all_objects c)
INSERT big SELECT i, i % 100, 0, CONVERT(varchar(400), CRYPT_GEN_RANDOM(200), 2) FROM n;
;WITH n AS (SELECT TOP (100000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
            FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT heap_t SELECT i, 0, CONVERT(varchar(300), CRYPT_GEN_RANDOM(150), 2) FROM n;
;WITH n AS (SELECT TOP (10000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
            FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT lob_t SELECT i, REPLICATE(CONVERT(varchar(max), CONVERT(varchar(8000), CRYPT_GEN_RANDOM(4000), 2)), 2) FROM n;
;WITH n AS (SELECT TOP (50000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
            FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT trunc_t SELECT i, CONVERT(varchar(200), CRYPT_GEN_RANDOM(100), 2) FROM n;
INSERT quiet VALUES (1, 0), (2, 0), (3, 0);
GO
WAITFOR DELAY '00:00:01.100';
BACKUP DATABASE bak_big_chain TO DISK = '/var/opt/mssql/data/big_chain_full.bak' WITH FORMAT, INIT, COMPRESSION;
GO
UPDATE big SET v = v + 1, payload = CONVERT(varchar(400), CRYPT_GEN_RANDOM(200), 2) WHERE id % 20 = 1;
;WITH n AS (SELECT TOP (20000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
            FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT big SELECT 400000 + i, i % 100, 0, CONVERT(varchar(400), CRYPT_GEN_RANDOM(200), 2) FROM n;
DELETE heap_t WHERE id % 20 = 0;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_big_chain TO DISK = '/var/opt/mssql/data/big_chain_log1.trn' WITH FORMAT, INIT, COMPRESSION;
GO
UPDATE lob_t SET doc = REPLICATE(CONVERT(varchar(max), CONVERT(varchar(8000), CRYPT_GEN_RANDOM(4000), 2)), 2) WHERE id % 5 = 0;
TRUNCATE TABLE trunc_t;
;WITH n AS (SELECT TOP (50000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i
            FROM sys.all_objects a CROSS JOIN sys.all_objects b)
INSERT trunc_t SELECT i, CONVERT(varchar(200), CRYPT_GEN_RANDOM(100), 2) FROM n;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_big_chain TO DISK = '/var/opt/mssql/data/big_chain_log2.trn' WITH FORMAT, INIT, COMPRESSION;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP DATABASE bak_big_chain TO DISK = '/var/opt/mssql/data/big_chain_diff1.bak' WITH DIFFERENTIAL, FORMAT, INIT, COMPRESSION;
GO
UPDATE big SET v = v + 1, payload = CONVERT(varchar(400), CRYPT_GEN_RANDOM(200), 2) WHERE id % 10 = 3;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_big_chain TO DISK = '/var/opt/mssql/data/big_chain_log3.trn' WITH FORMAT, INIT, COMPRESSION;
GO
UPDATE quiet SET v = v + 1 WHERE id = 1;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_big_chain TO DISK = '/var/opt/mssql/data/big_chain_log4.trn' WITH FORMAT, INIT, COMPRESSION;
GO
ALTER TABLE heap_t REBUILD;
UPDATE heap_t SET v = v + 1 WHERE id % 100 = 7;
GO
WAITFOR DELAY '00:00:01.100';
BACKUP LOG bak_big_chain TO DISK = '/var/opt/mssql/data/big_chain_log5.trn' WITH FORMAT, INIT, COMPRESSION;
GO
