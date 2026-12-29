-- Spec 096: the extension takes the token itself, from an azure secret with PROVIDER managed_identity (PR 2 on).
-- lab.sh run <component> --sql THIS FILE; the {NAMES} are filled in on the machine.
INSTALL azure; LOAD azure;
LOAD '{EXTENSION}';
-- The lab's user-assigned identity, by its resource-id.
CREATE SECRET lab_identity (TYPE azure, PROVIDER managed_identity, RESOURCE_ID '{UAMI_RESOURCE_ID}');
ATTACH 'Server={SQL_SERVER};Database={SQL_DATABASE}' AS lab (TYPE mssql, AZURE_SECRET 'lab_identity');
SELECT * FROM mssql_scan('lab', 'SELECT SUSER_SNAME() AS login_name, DB_NAME() AS database_name');
