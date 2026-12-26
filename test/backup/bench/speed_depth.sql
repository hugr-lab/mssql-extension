-- speed_bench.py's chain by its depth (speed.sh; not run by CI): a full, 64 log backups, a differential after every
-- 16th. Every step changes 1% of `t_hot` (a clustered key) and `t_cci` (a clustered columnstore) and adds 200 rows to
-- each; `t_once` changes in the first step only, `t_cold` never. Versions are numbered by finish dates: a pause before
-- each backup.
SET NOCOUNT ON;
CREATE DATABASE depth;
ALTER DATABASE depth SET RECOVERY FULL;
GO
USE depth;
SELECT CONVERT(int, i) AS id, CONVERT(bigint, 0) AS v, DATEADD(second, i, CONVERT(datetime2(3), '2020-01-01')) AS at_,
	CONVERT(varchar(40), CONCAT('customer ', i % 50000)) AS name, CONVERT(varchar(80), CRYPT_GEN_RANDOM(30), 2) AS note
INTO t_cold
FROM (SELECT TOP (500000) ROW_NUMBER() OVER (ORDER BY (SELECT 1)) AS i FROM sys.all_columns a CROSS JOIN sys.all_columns b) n;
ALTER TABLE t_cold ALTER COLUMN id int NOT NULL;
ALTER TABLE t_cold ADD PRIMARY KEY (id);
SELECT * INTO t_hot FROM t_cold WHERE id <= 200000;
ALTER TABLE t_hot ADD PRIMARY KEY (id);
SELECT * INTO t_once FROM t_cold WHERE id <= 200000;
ALTER TABLE t_once ADD PRIMARY KEY (id);
SELECT * INTO t_cci FROM t_cold WHERE id <= 200000;
CREATE CLUSTERED COLUMNSTORE INDEX c ON t_cci;
BACKUP DATABASE depth TO DISK = '/speed/dp_full.bak' WITH INIT, COMPRESSION;
GO
DECLARE @i int = 1, @f nvarchar(200);
WHILE @i <= 64
BEGIN
	UPDATE t_hot SET v = v + 1 WHERE id % 100 = @i;
	UPDATE t_cci SET v = v + 1 WHERE id % 100 = @i;
	INSERT t_hot SELECT id + 1000000 + @i * 200, v, at_, name, note FROM t_cold WHERE id <= 200;
	INSERT t_cci SELECT id + 1000000 + @i * 200, v, at_, name, note FROM t_cold WHERE id <= 200;
	IF @i = 1 UPDATE t_once SET v = v + 1 WHERE id % 100 = 1;
	WAITFOR DELAY '00:00:01.100';
	SET @f = CONCAT('/speed/dp_log', FORMAT(@i, '00'), '.trn');
	BACKUP LOG depth TO DISK = @f WITH INIT, COMPRESSION;
	IF @i % 16 = 0 AND @i < 64
	BEGIN
		WAITFOR DELAY '00:00:01.100';
		SET @f = CONCAT('/speed/dp_diff', FORMAT(@i, '00'), '.bak');
		BACKUP DATABASE depth TO DISK = @f WITH DIFFERENTIAL, INIT, COMPRESSION;
	END
	SET @i += 1;
END
GO
