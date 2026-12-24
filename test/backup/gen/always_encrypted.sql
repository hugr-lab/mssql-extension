-- The always_encrypted fixture (spec 101, E10): columns under Always Encrypted, whose values are ciphertext the server
-- stores as varbinary whatever the declared type is. No client encrypts here: dbo.src holds synthetic bytes of the
-- form a ciphertext has (0x01, then a MAC, an IV and whole 16-byte blocks: 65 bytes for a fixed-width type, more for a
-- text or a binary), generate.sh loads them with bcp as ae_loader, a user with ALLOW_ENCRYPTED_VALUE_MODIFICATIONS, into
-- dbo.ae_heap (and dbo.m_ae of a database of its own), and always_encrypted_tables.sql copies them on. So every table
-- is compared with dbo.src's rows. $(MKPASS) is ae_loader's password (generate.sh's, for this run alone).
SET NOCOUNT ON;
SET QUOTED_IDENTIFIER ON;
GO
IF DB_ID('bak_always_encrypted') IS NOT NULL DROP DATABASE bak_always_encrypted;
IF DB_ID('bak_always_encrypted_mem') IS NOT NULL DROP DATABASE bak_always_encrypted_mem;
IF SUSER_ID('ae_loader') IS NULL CREATE LOGIN ae_loader WITH PASSWORD = N'$(MKPASS)', CHECK_POLICY = OFF;
GO
CREATE DATABASE bak_always_encrypted;
CREATE DATABASE bak_always_encrypted_mem;
GO
ALTER DATABASE bak_always_encrypted SET RECOVERY FULL;
ALTER DATABASE bak_always_encrypted_mem ADD FILEGROUP fg_mem CONTAINS MEMORY_OPTIMIZED_DATA;
ALTER DATABASE bak_always_encrypted_mem ADD FILE (NAME = 'bak_always_encrypted_mod',
	FILENAME = '/var/opt/mssql/data/bak_always_encrypted_mod') TO FILEGROUP fg_mem;
GO
USE bak_always_encrypted;
GO
-- The keys are names and bytes the server does not check: no client ever opens them.
CREATE COLUMN MASTER KEY cmk1 WITH (KEY_STORE_PROVIDER_NAME = N'MSSQL_CERTIFICATE_STORE',
	KEY_PATH = N'CurrentUser/My/0000000000000000000000000000000000000000');
CREATE COLUMN ENCRYPTION KEY cek1 WITH VALUES (COLUMN_MASTER_KEY = cmk1, ALGORITHM = 'RSA_OAEP', ENCRYPTED_VALUE = 0x0100);
CREATE USER ae_loader FOR LOGIN ae_loader WITH ALLOW_ENCRYPTED_VALUE_MODIFICATIONS = ON;
ALTER ROLE db_owner ADD MEMBER ae_loader;
GO
CREATE TABLE dbo.src (id int NOT NULL, i_det varbinary(max) NOT NULL, i_ran varbinary(max) NULL, s_det varbinary(max) NULL,
	bt varbinary(max) NULL, c10 varbinary(max) NOT NULL, dc varbinary(max) NULL, g varbinary(max) NULL, d2 varbinary(max) NULL,
	v8000 varbinary(max) NULL, b_max varbinary(max) NULL, n_max varbinary(max) NULL, plain nvarchar(60) NULL);
GO
CREATE FUNCTION dbo.cipher(@seed int, @plain int) RETURNS varbinary(max) AS
BEGIN
	-- What a client makes of @plain bytes, in length and first byte.
	DECLARE @size int = 48 + (@plain / 16 + 1) * 16, @out varbinary(max) = 0x, @n int = 0;
	DECLARE @block varbinary(max) = 0x;
	WHILE @n < 16 SELECT @block = @block + HASHBYTES('SHA2_512', CONCAT(@seed, '-', @n)), @n = @n + 1;
	WHILE DATALENGTH(@out) < @size SET @out = @out + @block;
	RETURN CONVERT(varbinary(max), 0x01) + SUBSTRING(@out, 1, @size);
END;
GO
INSERT dbo.src
SELECT n, dbo.cipher(n, 8), CASE WHEN n % 7 = 0 THEN NULL ELSE dbo.cipher(1000 + n, 8) END,
	CASE WHEN n % 5 = 0 THEN NULL ELSE dbo.cipher(2000 + n % 9, n % 9 * 14) END,
	CASE WHEN n % 3 = 0 THEN NULL ELSE dbo.cipher(3000 + n, 8) END, dbo.cipher(4000 + n, 10),
	CASE WHEN n % 4 = 0 THEN NULL ELSE dbo.cipher(5000 + n, 17) END, dbo.cipher(6000 + n, 16),
	CASE WHEN n % 6 = 0 THEN NULL ELSE dbo.cipher(7000 + n, 8) END,
	-- The longest a varbinary(8000)'s ciphertext is, 8065 bytes, is stored off row, as one of 3000 in some rows.
	CASE n % 10 WHEN 0 THEN dbo.cipher(8000 + n, 8000) WHEN 1 THEN dbo.cipher(8000 + n, 3000) WHEN 2 THEN dbo.cipher(8000 + n, 0) END,
	CASE n % 12 WHEN 0 THEN dbo.cipher(9000 + n, 70000) WHEN 1 THEN dbo.cipher(9000 + n, 9000) WHEN 2 THEN dbo.cipher(9000 + n, 100) END,
	CASE n % 11 WHEN 0 THEN dbo.cipher(10000 + n, 30000) WHEN 3 THEN dbo.cipher(10000 + n, 20) END,
	CASE WHEN n % 8 = 0 THEN NULL ELSE CONCAT(N'строка ', n) END
FROM (SELECT TOP (120) CONVERT(int, ROW_NUMBER() OVER (ORDER BY (SELECT 1))) AS n FROM sys.all_objects) AS x;
GO
CREATE TABLE dbo.ae_heap (id int NOT NULL,
	i_det int ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = DETERMINISTIC, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NOT NULL,
	i_ran int ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	s_det nvarchar(60) COLLATE Latin1_General_BIN2 ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = DETERMINISTIC, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	bt bit ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	c10 char(10) COLLATE Latin1_General_BIN2 ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NOT NULL,
	dc decimal(18, 4) ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	g uniqueidentifier ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	d2 datetime2(7) ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	v8000 varbinary(8000) ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	b_max varbinary(max) ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	n_max nvarchar(max) COLLATE Latin1_General_BIN2 ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	plain nvarchar(60) NULL);
GO
USE bak_always_encrypted_mem;
GO
-- The keys are names and bytes the server does not check: no client ever opens them.
CREATE COLUMN MASTER KEY cmk1 WITH (KEY_STORE_PROVIDER_NAME = N'MSSQL_CERTIFICATE_STORE',
	KEY_PATH = N'CurrentUser/My/0000000000000000000000000000000000000000');
CREATE COLUMN ENCRYPTION KEY cek1 WITH VALUES (COLUMN_MASTER_KEY = cmk1, ALGORITHM = 'RSA_OAEP', ENCRYPTED_VALUE = 0x0100);
CREATE USER ae_loader FOR LOGIN ae_loader WITH ALLOW_ENCRYPTED_VALUE_MODIFICATIONS = ON;
ALTER ROLE db_owner ADD MEMBER ae_loader;
GO
CREATE TABLE dbo.m_ae (id int NOT NULL PRIMARY KEY NONCLUSTERED,
	i_det int ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = DETERMINISTIC, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NOT NULL,
	i_ran int ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	s_det nvarchar(60) COLLATE Latin1_General_BIN2 ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = DETERMINISTIC, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	dc decimal(18, 4) ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	v8000 varbinary(8000) ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	b_max varbinary(max) ENCRYPTED WITH (COLUMN_ENCRYPTION_KEY = cek1, ENCRYPTION_TYPE = RANDOMIZED, ALGORITHM = 'AEAD_AES_256_CBC_HMAC_SHA_256') NULL,
	plain nvarchar(60) NULL) WITH (MEMORY_OPTIMIZED = ON, DURABILITY = SCHEMA_AND_DATA);
CREATE TABLE dbo.m_load (id int NOT NULL, i_det varbinary(max) NOT NULL, i_ran varbinary(max) NULL, s_det varbinary(max) NULL,
	dc varbinary(max) NULL, v8000 varbinary(max) NULL, b_max varbinary(max) NULL, plain nvarchar(60) NULL);
GO
INSERT dbo.m_load SELECT id, i_det, i_ran, s_det, dc, v8000, b_max, plain FROM bak_always_encrypted.dbo.src;
GO
