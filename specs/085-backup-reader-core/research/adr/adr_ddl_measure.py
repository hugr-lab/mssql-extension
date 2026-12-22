L='work/af/backup/gen/'
# name -> DDL rolled back; each beside a 5,000-row update of dbo.big (its transaction stays aborted) and, as <name>_s, alone
ddl={
 'add_col':"ALTER TABLE dbo.{t} ADD extra int NOT NULL DEFAULT 7;",
 'drop_col':"ALTER TABLE dbo.{t} DROP COLUMN s;",
 'alter_col':"ALTER TABLE dbo.{t} ALTER COLUMN v bigint NOT NULL;",
 'trunc':"TRUNCATE TABLE dbo.{t};",
 'trunc_load':"TRUNCATE TABLE dbo.{t}; INSERT INTO dbo.{t} (id, v, s) SELECT TOP (3000) -ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), -1, 'ab' FROM sys.all_columns;",
 'rebuild':"ALTER TABLE dbo.{t} REBUILD WITH (DATA_COMPRESSION = PAGE);",
 'cci':"CREATE CLUSTERED COLUMNSTORE INDEX cc ON dbo.{t};",
 'drop_tab':"DROP TABLE dbo.{t};",
 'rename':"EXEC sp_rename 'dbo.{t}', '{t}_new';",
}
q="SET NOCOUNT ON;\nSET QUOTED_IDENTIFIER ON;\nGO\nCREATE DATABASE bak_table_kinds;\nGO\nALTER DATABASE bak_table_kinds SET RECOVERY FULL;\nALTER DATABASE bak_table_kinds SET ACCELERATED_DATABASE_RECOVERY = ON;\nGO\nUSE bak_table_kinds;\nGO\n"
tabs=[n+x for n in ddl for x in('','_s')]
for t in tabs+['big']:
    q+=f"CREATE TABLE dbo.{t} (id int NOT NULL, v int NOT NULL, s varchar(50) NULL);\nINSERT INTO dbo.{t} SELECT TOP (5000) ROW_NUMBER() OVER (ORDER BY (SELECT NULL)), 1, 'orig' FROM sys.all_columns a CROSS JOIN sys.all_columns b;\n"
q+="GO\nCHECKPOINT;\nGO\n"
cnt="SELECT 'ABT' AS k, '%s' AS t, current_aborted_transaction_count AS n FROM sys.dm_tran_persistent_version_store_stats WHERE database_id = DB_ID();\nGO\n"
for n,d in ddl.items():
    q+=f"BEGIN TRANSACTION;\nUPDATE dbo.big SET v = v - 1;\nGO\n{d.format(t=n)}\nGO\nROLLBACK;\nGO\n"+cnt%n
    q+=f"BEGIN TRANSACTION;\nGO\n{d.format(t=n+'_s')}\nGO\nROLLBACK;\nGO\n"+cnt%(n+'_s')
q+="BEGIN TRANSACTION; UPDATE dbo.big SET v = v - 1; CREATE TABLE dbo.ghost_tab (id int); INSERT INTO dbo.ghost_tab VALUES (1); ROLLBACK;\nGO\n"+cnt%'create'
q+="CHECKPOINT;\nBACKUP DATABASE bak_table_kinds TO DISK = '$(DIR)/table_kinds_full.bak' WITH FORMAT, INIT, CHECKSUM;\nGO\n"
q+="SELECT 'COL' AS k, t.name AS t, STRING_AGG(c.name + ' ' + TYPE_NAME(c.system_type_id), ',') WITHIN GROUP (ORDER BY c.column_id) AS c FROM sys.tables t JOIN sys.columns c ON c.object_id = t.object_id WHERE t.is_ms_shipped = 0 GROUP BY t.name ORDER BY t.name;\n"
q+=" UNION ALL ".join(f"SELECT 'SRV' AS k, '{t}' AS t, COUNT(*) AS n, SUM(CAST(v AS bigint)) AS sv, SUM(CAST(id AS bigint)) AS si FROM dbo.{t}" for t in tabs+['big'])+";\nGO\n"
open(L+'table_kinds.sql','w').write(q)
