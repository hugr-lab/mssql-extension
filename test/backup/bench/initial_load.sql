-- Spec 089 task 13: a database for initial_load.py (initial_load.sh; not run by CI) -- some 7 GB of data in the kinds of
-- table a first load meets: `fact` (a clustered key, numbers and dates), `texts` (a clustered key, strings), `heap_t` (no
-- key: the lake's table carries _mssql_rid), `cci` (a clustered columnstore) and `docs` (values off row). Minimally
-- logged; one full, compressed.
SET NOCOUNT ON;
CREATE DATABASE bak_initial ON (NAME = d, FILENAME = '/var/opt/mssql/data/bak_initial.mdf', SIZE = 4GB, FILEGROWTH = 1GB)
	LOG ON (NAME = l, FILENAME = '/var/opt/mssql/data/bak_initial.ldf', SIZE = 1GB, FILEGROWTH = 1GB);
ALTER DATABASE bak_initial SET RECOVERY SIMPLE;
GO
USE bak_initial;
CREATE TABLE n (i int NOT NULL PRIMARY KEY);
INSERT n SELECT TOP (1000000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL))
FROM sys.all_objects a CROSS JOIN sys.all_objects b;
CREATE TABLE fact (id bigint NOT NULL PRIMARY KEY, customer int NOT NULL, product int NOT NULL, at datetime2(3) NOT NULL,
	day date NOT NULL, amount decimal(18, 4) NOT NULL, price money NOT NULL, ratio float NOT NULL, flag bit NOT NULL,
	note nvarchar(40) NULL);
CREATE TABLE texts (id int NOT NULL PRIMARY KEY, name nvarchar(100) NOT NULL, address varchar(200) NOT NULL,
	comment nvarchar(300) NULL, code char(20) NOT NULL);
CREATE TABLE heap_t (id int NOT NULL, v int NOT NULL, g uniqueidentifier NOT NULL, payload varchar(200) NOT NULL);
CREATE TABLE cci (id bigint NOT NULL, customer int NOT NULL, at datetime2(3) NOT NULL, amount decimal(18, 4) NOT NULL,
	code varchar(20) NOT NULL, INDEX cci_cci CLUSTERED COLUMNSTORE);
CREATE TABLE docs (id int NOT NULL PRIMARY KEY, doc varchar(max) NOT NULL);
GO
DECLARE @b int = 0;
WHILE @b < 30
BEGIN
	INSERT fact WITH (TABLOCK) SELECT CAST(@b AS bigint) * 1000000 + i, ABS(CHECKSUM(NEWID())) % 1000000, i % 5000,
		DATEADD(second, i, DATEADD(day, @b * 12, '2024-01-01')), DATEADD(day, @b * 12 + i / 86400, '2024-01-01'),
		ABS(CHECKSUM(NEWID())) / 100.0, ABS(CHECKSUM(NEWID())) % 100000 / 100.0, RAND(CHECKSUM(NEWID())), i % 2,
		CASE WHEN i % 3 = 0 THEN CONCAT(N'note ', ABS(CHECKSUM(NEWID())) % 100000) END FROM n ORDER BY i;
	IF @b < 5 INSERT texts WITH (TABLOCK) SELECT @b * 1000000 + i, CONCAT(N'Name ', NEWID()),
		CONCAT('Street ', ABS(CHECKSUM(NEWID())), ', ', NEWID(), ', City ', i % 1000),
		CASE WHEN i % 4 > 0 THEN CONCAT(N'Comment ', NEWID(), N' ', NEWID(), N' ', i % 100) END, CONCAT('C', i % 10000) FROM n ORDER BY i;
	IF @b < 10 INSERT heap_t WITH (TABLOCK) SELECT @b * 1000000 + i, i % 1000, NEWID(), CONCAT('payload ', NEWID(), NEWID()) FROM n;
	IF @b < 30 INSERT cci WITH (TABLOCK) SELECT CAST(@b AS bigint) * 1000000 + i, ABS(CHECKSUM(NEWID())) % 1000000,
		DATEADD(second, i, DATEADD(day, @b * 12, '2024-01-01')), ABS(CHECKSUM(NEWID())) / 100.0, CONCAT('code ', i % 2000) FROM n;
	IF @b < 10 INSERT docs WITH (TABLOCK) SELECT @b * 10000 + i,
		REPLICATE(CONVERT(varchar(max), CONVERT(varchar(8000), CRYPT_GEN_RANDOM(4000), 2)), 2) FROM n WHERE i <= 10000 ORDER BY i;
	CHECKPOINT;
	SET @b += 1;
END;
DROP TABLE n;
GO
BACKUP DATABASE bak_initial TO DISK = '/var/opt/mssql/data/initial_full.bak' WITH FORMAT, INIT, COMPRESSION;
GO
SELECT t.name, SUM(CASE WHEN p.index_id < 2 THEN p.row_count END) AS n_rows, SUM(p.reserved_page_count) / 128 AS mb
FROM sys.dm_db_partition_stats p JOIN sys.tables t ON t.object_id = p.object_id GROUP BY t.name ORDER BY t.name;
GO
