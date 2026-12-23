-- The always_encrypted fixture's changes after its full (always_encrypted_tables.sql): rows deleted, inserted and given
-- another row's ciphertext, dbo.src changed alike, an encrypted column added, then a differential. Synthetic values only (T4).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
USE bak_always_encrypted;
GO
ALTER TABLE dbo.ae_alter ADD i_late int ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL;
GO
UPDATE t SET i_ran = s.i_ran, b_max = s.b_max FROM dbo.src AS t JOIN dbo.src AS s ON s.id = t.id + 1 WHERE t.id % 10 = 3;
DELETE dbo.src WHERE id % 13 = 0;
UPDATE t SET i_ran = s.i_ran, b_max = s.b_max FROM dbo.ae_heap AS t JOIN dbo.ae_heap AS s ON s.id = t.id + 1 WHERE t.id % 10 = 3;
DELETE dbo.ae_heap WHERE id % 13 = 0;
UPDATE t SET i_ran = s.i_ran, b_max = s.b_max FROM dbo.ae_key AS t JOIN dbo.ae_key AS s ON s.id = t.id + 1 WHERE t.id % 10 = 3;
DELETE dbo.ae_key WHERE id % 13 = 0;
UPDATE t SET i_ran = s.i_ran, b_max = s.b_max FROM dbo.ae_row AS t JOIN dbo.ae_row AS s ON s.id = t.id + 1 WHERE t.id % 10 = 3;
DELETE dbo.ae_row WHERE id % 13 = 0;
UPDATE t SET i_ran = s.i_ran, b_max = s.b_max FROM dbo.ae_cs AS t JOIN dbo.ae_cs AS s ON s.id = t.id + 1 WHERE t.id % 10 = 3;
DELETE dbo.ae_cs WHERE id % 13 = 0;
UPDATE t SET i_ran = s.i_ran FROM dbo.ae_det_key AS t JOIN dbo.ae_det_key AS s ON s.id = t.id + 1 WHERE t.id % 10 = 3;
DELETE dbo.ae_det_key WHERE id % 13 = 0;
UPDATE t SET i_ran = s.i_ran FROM dbo.ae_page AS t JOIN dbo.ae_page AS s ON s.id = t.id + 1 WHERE t.id % 10 = 3;
DELETE dbo.ae_page WHERE id % 13 = 0;
UPDATE t SET i_ran = s.i_ran FROM dbo.ae_part AS t JOIN dbo.ae_part AS s ON s.id = t.id + 1 WHERE t.id % 10 = 3;
DELETE dbo.ae_part WHERE id % 13 = 0;
GO
CHECKPOINT;
GO
BACKUP DATABASE bak_always_encrypted TO DISK = '$(DIR)/always_encrypted_diff.bak'
	WITH FORMAT, INIT, CHECKSUM, COMPRESSION, DIFFERENTIAL, NAME = 'always_encrypted_diff';
GO
