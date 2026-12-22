-- The vardecimal fixture (table_kinds PR 2, owner 2026-12-21): decimal / numeric in the vardecimal storage format
-- (sp_tableoption 'vardecimal storage format'; every version still takes it), a variable column of a FixedVar record in
-- the form ROW compression gives it: every precision family, the limits, zero, NULL, a clustered key, a table converted
-- when it holds rows, one with no decimal. And decimal columns added over rows with a default, of an uncompressed, a ROW
-- and a vardecimal table: sysseobjvalues keeps such a default in as many words as its value needs. Synthetic (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
CREATE DATABASE bak_vardecimal;
GO
ALTER DATABASE bak_vardecimal SET RECOVERY FULL;
GO
EXEC sp_db_vardecimal_storage_format 'bak_vardecimal', 'ON';
GO
USE bak_vardecimal;
GO
CREATE TABLE dbo.vd_heap (id int NOT NULL, a decimal(5,2) NULL, b decimal(18,4) NULL, c decimal(28,10) NULL, d decimal(38,0) NULL, e numeric(38,38) NULL, s varchar(30) NULL, f float NULL);
CREATE TABLE dbo.vd_key (k decimal(20,3) NOT NULL PRIMARY KEY, id int NOT NULL, a numeric(9,0) NULL, t nvarchar(10) NULL);
CREATE TABLE dbo.vd_after (id int NOT NULL PRIMARY KEY, a decimal(18,4) NULL, b int NULL, c decimal(38,10) NULL);
CREATE TABLE dbo.vd_none (id int NOT NULL, b int NULL, s varchar(10) NULL);
CREATE TABLE dbo.vd_plain (id int NOT NULL PRIMARY KEY, a decimal(18,4) NULL);
CREATE TABLE dbo.vd_off (id int NOT NULL PRIMARY KEY, a decimal(18,4) NULL);
GO
INSERT INTO dbo.vd_after SELECT TOP (500) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 0, 1, 0 FROM sys.all_columns;
UPDATE dbo.vd_after SET a = id * 1.2345, c = CASE WHEN id % 5 = 0 THEN NULL ELSE id * CAST(-98765.4321 AS decimal(20,10)) END;
GO
EXEC sp_tableoption 'dbo.vd_heap', 'vardecimal storage format', 1;
EXEC sp_tableoption 'dbo.vd_key', 'vardecimal storage format', 1;
EXEC sp_tableoption 'dbo.vd_after', 'vardecimal storage format', 1;
EXEC sp_tableoption 'dbo.vd_none', 'vardecimal storage format', 1;
GO
INSERT INTO dbo.vd_heap VALUES (1, 0, 0, 0, 0, 0, 'zero', 0);
INSERT INTO dbo.vd_heap VALUES (2, 1.5, -1.5, 123456789012345678.0123456789, 99999999999999999999999999999999999999, 0.12345678901234567890123456789012345678, 'max', 1);
INSERT INTO dbo.vd_heap VALUES (3, -999.99, 99999999999999.9999, -0.0000000001, -99999999999999999999999999999999999999, -0.99999999999999999999999999999999999999, 'min', 2);
INSERT INTO dbo.vd_heap VALUES (4, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
INSERT INTO dbo.vd_heap VALUES (5, 100, 1000, 10000, 1000000000000, 0.5, 'powers', 3);
INSERT INTO dbo.vd_heap VALUES (6, 0.01, 0.0001, 0.0000000001, 1, 0.00000000000000000000000000000000000001, 'units', 4);
INSERT INTO dbo.vd_heap VALUES (7, NULL, 12, NULL, 34, NULL, 'mixed', NULL);
INSERT INTO dbo.vd_key VALUES (-5.125, 1, 7, N'a'), (0, 2, NULL, N'b'), (12345678901234567.891, 3, 999999999, NULL), (1, 4, 10, N'd');
INSERT INTO dbo.vd_none VALUES (1, 2, 'x');
INSERT INTO dbo.vd_plain VALUES (1, 1.5), (2, NULL), (3, -2.25);
EXEC sp_tableoption 'dbo.vd_off', 'vardecimal storage format', 1;
INSERT INTO dbo.vd_off VALUES (1, 1.5), (2, NULL), (3, -2.25);
ALTER TABLE dbo.vd_heap ADD g decimal(10,2) NOT NULL DEFAULT 7.25, h int NULL;
GO
INSERT INTO dbo.vd_heap (id, a, g, h) VALUES (8, 8, -8.08, 8);
GO
-- Decimal keys over several pages, below and above zero, one not unique: recovery finds their rows by key.
CREATE TABLE dbo.vd_many (k decimal(28,5) NOT NULL PRIMARY KEY, v decimal(18,2) NULL, pad char(60) NOT NULL);
CREATE TABLE dbo.vd_dup (k numeric(12,3) NOT NULL, v decimal(18,2) NOT NULL, INDEX cx CLUSTERED (k DESC));
EXEC sp_tableoption 'dbo.vd_many', 'vardecimal storage format', 1;
EXEC sp_tableoption 'dbo.vd_dup', 'vardecimal storage format', 1;
INSERT INTO dbo.vd_many SELECT (i - 1000) * 1.00125, CASE WHEN i % 9 = 0 THEN NULL ELSE i * 0.25 END, 'm' FROM
	(SELECT TOP (2000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_columns a CROSS JOIN sys.all_columns b) n;
INSERT INTO dbo.vd_dup SELECT (i % 100 - 50) * 0.125, i FROM
	(SELECT TOP (900) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS i FROM sys.all_columns) n;
CREATE TABLE dbo.control (ready bit NOT NULL, done bit NOT NULL);
INSERT INTO dbo.control VALUES (0, 0);
GO
CREATE TABLE dbo.def_plain (id int NOT NULL);
CREATE TABLE dbo.def_cd (id int NOT NULL) WITH (DATA_COMPRESSION = ROW);
INSERT INTO dbo.def_plain VALUES (1); INSERT INTO dbo.def_cd VALUES (1);
GO
ALTER TABLE dbo.def_plain ADD a decimal(10,2) NOT NULL DEFAULT 7.25, b decimal(28,3) NOT NULL DEFAULT -5, c decimal(38,0) NOT NULL DEFAULT 12345678901234567890123, d decimal(38,2) NOT NULL DEFAULT 0;
ALTER TABLE dbo.def_cd ADD a decimal(10,2) NOT NULL DEFAULT 7.25, b decimal(28,3) NOT NULL DEFAULT -5, c decimal(38,0) NOT NULL DEFAULT 12345678901234567890123, d decimal(38,2) NOT NULL DEFAULT 0;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_vardecimal TO DISK = '$(DIR)/vardecimal_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'vardecimal_full';
GO
