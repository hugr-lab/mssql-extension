-- Spec 101 part 4 (oluies's review of #821, (1)): a log backup over two files too short to give the second file a
-- unit of its log, committed under test/data/backup/stripe_log (made by its generate.sh), so the SQL tests read it with
-- no server. Each VLF's range of its log is one 64 KB unit at most, dealt to the first family: the second holds the
-- ranges' MSTL blocks and no log stream (E2) -- a file the reader must still know for a log backup's (generate.sh
-- checks it holds none). The full the log chain starts at, and a log backup that empties the log before it, go to
-- files not committed. What stripe_log_short holds: a row inserted into dbo.t (and the server's own transactions beside
-- it). Synthetic rows only (T4).
SET NOCOUNT ON;
GO
IF DB_ID('bak_stripe_log_short') IS NOT NULL DROP DATABASE bak_stripe_log_short;
GO
CREATE DATABASE bak_stripe_log_short;
ALTER DATABASE bak_stripe_log_short SET RECOVERY FULL;
GO
USE bak_stripe_log_short;
GO
CREATE TABLE dbo.t (id int PRIMARY KEY, v varchar(20) NOT NULL);
INSERT INTO dbo.t VALUES (1, 'one'), (2, 'two');
GO
BACKUP DATABASE bak_stripe_log_short TO DISK = '$(DIR)/stripe_log_short_base.bak'
	WITH FORMAT, INIT, NAME = 'stripe_log_short_base';
GO
BACKUP LOG bak_stripe_log_short TO DISK = '$(DIR)/stripe_log_short_before.trn'
	WITH FORMAT, INIT, NAME = 'stripe_log_short_before';
GO
INSERT INTO dbo.t VALUES (3, 'three');
GO
BACKUP LOG bak_stripe_log_short TO DISK = '$(DIR)/stripe_log_short_1.trn', DISK = '$(DIR)/stripe_log_short_2.trn'
	WITH FORMAT, INIT, NAME = 'stripe_log_short';
GO
