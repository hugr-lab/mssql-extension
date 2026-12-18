-- Spec 101 part 1 (review): a file of more backup sets than its last SFMB has room to list (503 filemarks at 4 KB, two
-- a set, E1): 260 log backups appended with NOINIT. Its last SFMB keeps the latest 503 of 520; the oldest it keeps
-- lists the ones before it, back to the head. Run by default, not committed (about 20 MB): the oracle lane compares
-- sets 1, 9 and 260 (positions.txt) with RESTORE HEADERONLY / FILELISTONLY WITH FILE = n and their logs with
-- fn_dump_dblog. Set 9 straddles the hop: the filemark before it is only in the SFMB the last one hops back to.
SET NOCOUNT ON;
GO
IF DB_ID('bak_sets_many') IS NOT NULL DROP DATABASE bak_sets_many;
GO
CREATE DATABASE bak_sets_many;
ALTER DATABASE bak_sets_many SET RECOVERY FULL;
GO
USE bak_sets_many;
GO
CREATE TABLE dbo.t (id int NOT NULL PRIMARY KEY, v varchar(20) NOT NULL);
GO
BACKUP DATABASE bak_sets_many TO DISK = '$(DIR)/sets_many_full.bak' WITH FORMAT, INIT, NAME = 'sets_many_full';
GO
DECLARE @i int = 0;
DECLARE @sql nvarchar(400);
WHILE @i < 260
BEGIN
	SET @i += 1;
	INSERT INTO dbo.t VALUES (@i, CONCAT('log ', @i));
	SET @sql = CONCAT(N'BACKUP LOG bak_sets_many TO DISK = ''$(DIR)/sets_many.trn'' WITH ',
		CASE WHEN @i = 1 THEN N'FORMAT, INIT' ELSE N'NOINIT' END, N', CHECKSUM, NAME = ''sets_many_', @i, N'''');
	EXEC (@sql);
END
GO
