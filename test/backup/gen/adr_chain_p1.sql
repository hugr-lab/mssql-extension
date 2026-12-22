-- adr_chain, ac_full with two transactions open (adr_chain_early.sql, adr_chain_early_rb.sql), then its first step: a committed transaction, a large aborted one over the same rows, a committed one over
-- both, so a row holds an aborted version between two committed ones; ac_log1.
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_adr_chain;
GO
DECLARE @w int = 0;
WHILE (SELECT COUNT(*) FROM dbo.ready WITH (READUNCOMMITTED)) < 2
BEGIN
	IF @w > 300 THROW 50000, 'adr_chain: the transactions open across ac_full did not make their changes', 1;
	SET @w += 1;
	WAITFOR DELAY '00:00:00.200';
END
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_adr_chain TO DISK = '$(DIR)/ac_full.bak' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ac_full';
GO
UPDATE dbo.go SET n = 1;
GO
DECLARE @w int = 0;
WHILE EXISTS (SELECT 1 FROM sys.dm_tran_locks WHERE resource_database_id = DB_ID() AND request_session_id <> @@SPID AND resource_type IN ('KEY', 'RID'))
BEGIN
	IF @w > 300 THROW 50000, 'adr_chain: the transactions open across ac_full did not end', 1;
	SET @w += 1;
	WAITFOR DELAY '00:00:00.200';
END
GO
CREATE PROCEDURE dbo.change @n int, @tables varchar(200) AS
BEGIN
	-- Every way a row changes, over a third of each table's rows chosen by @n.
	DECLARE @t sysname, @q nvarchar(max);
	DECLARE c CURSOR LOCAL FOR SELECT value FROM STRING_SPLIT(@tables, ',');
	OPEN c;
	FETCH c INTO @t;
	WHILE @@FETCH_STATUS = 0
	BEGIN
		SET @q = REPLACE(REPLACE(N'UPDATE dbo.~ SET v = v * 10 + # WHERE (id + #) % 3 = 0;
UPDATE dbo.~ SET s = REPLICATE(CHAR(96 + #), 40 * #) WHERE (id + #) % 4 = 0;
UPDATE dbo.~ SET s = NULL WHERE (id + #) % 23 = 0;
DELETE dbo.~ WHERE (id + #) % 10 = 0;
INSERT dbo.~ SELECT id, #, ''again'' FROM dbo.sv WHERE (id + #) % 20 = 0;
INSERT dbo.~ SELECT id + 1200 * #, #, ''inserted'' FROM dbo.sv WHERE id % 15 = 0;', '~', @t), '#', CONVERT(varchar(3), @n));
		EXEC (@q);
		FETCH c INTO @t;
	END
END
GO
EXEC dbo.change 1, 'u,d,h,hr,kp,lob,cc,ct';
GO
BEGIN TRAN;
EXEC dbo.change 2, 'u,d,h,hr,kp,lob,cc,ct';
UPDATE dbo.lob SET s.WRITE('patched', 20, 7) WHERE DATALENGTH(s) > 1000;
ROLLBACK;
GO
EXEC dbo.change 3, 'u,h,kp,cc';
GO
CHECKPOINT;
GO
BACKUP LOG bak_adr_chain TO DISK = '$(DIR)/ac_log1.trn' WITH FORMAT, INIT, CHECKSUM, COMPRESSION, NAME = 'ac_log1';
GO
