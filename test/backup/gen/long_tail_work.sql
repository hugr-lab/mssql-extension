-- Spec 090 D11 step 1.5: long_tail.sql's workload, run by generate.sh while the backup is held: committed batches
-- until the log has grown $(LONG_TAIL_MB) MB -- each batch updates a residue class of the hot table's ids (rows on
-- every page, over and over) and every tenth inserts odd ids next to some even ones (rows into full pages: splits).
-- READPAST passes over the rows long_tail_open.sql's transaction holds locked, ROWLOCK keeps every read at rows (a
-- page's lock would wait for that transaction's on the same page), and FORCESEEK keeps the probe a seek of one key the
-- open transaction never holds (a scan would meet its locks), so the workload never waits for it.
SET NOCOUNT ON;
GO
USE bak_long_tail;
GO
DECLARE @i int = 0;
DECLARE @start bigint = (SELECT used_log_space_in_bytes FROM sys.dm_db_log_space_usage);
WHILE (SELECT used_log_space_in_bytes FROM sys.dm_db_log_space_usage) - @start
	< CAST($(LONG_TAIL_MB) AS bigint) * 1048576
BEGIN
	UPDATE dbo.hot WITH (READPAST, ROWLOCK) SET v = v + 1, pad = CONCAT('u ', @i, ' ', id) WHERE id % 97 = (2 * @i) % 97;
	IF @i % 10 = 0
		INSERT INTO dbo.hot WITH (ROWLOCK) (id, v, pad)
		SELECT h.id + 1, 0, CONCAT('split ', @i) FROM dbo.hot h WITH (READPAST, ROWLOCK)
		WHERE h.id % 2 = 0 AND h.id % 1997 = (@i / 10) % 1997 AND h.id % 2000 <> 2
			AND NOT EXISTS (SELECT 1 FROM dbo.hot x WITH (ROWLOCK, FORCESEEK) WHERE x.id = h.id + 1);
	SET @i += 1;
END;
SELECT @i AS batches, ((SELECT used_log_space_in_bytes FROM sys.dm_db_log_space_usage) - @start) / 1048576 AS log_mb;
GO
