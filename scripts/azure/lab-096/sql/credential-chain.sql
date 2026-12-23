-- Spec 096: the extension takes the token itself, from an azure secret with CHAIN 'managed_identity' (PR 5 on).
-- lab.sh run <component> --sql THIS FILE; the {NAMES} are filled in on the machine.
INSTALL azure; LOAD azure;
LOAD '{EXTENSION}';
-- The chain's step: it takes no id (measured/M1.md).
CREATE SECRET lab_identity (TYPE azure, PROVIDER credential_chain, CHAIN 'managed_identity');
ATTACH 'Server={SQL_SERVER};Database={SQL_DATABASE}' AS lab (TYPE mssql, AZURE_SECRET 'lab_identity');
SELECT * FROM mssql_scan('lab', 'SELECT SUSER_SNAME() AS login_name, DB_NAME() AS database_name');
