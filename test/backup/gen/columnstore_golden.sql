-- Spec 088: the server's own columnstore metadata of database bak_columnstore as its backup holds it (run right
-- after columnstore.sql's backup, nothing changed since): $(OUTPREFIX).rowgroups.txt / .segments.txt /
-- .dictionaries.txt, what the reader's columnstore catalog (src/backup/columnstore/cs_catalog) is compared with
-- (test_backup_columnstore). Keyed by table, partition and column NAME: the views' column_id is the table's
-- (syscscolsegments holds hbcolid = it + 1); a dropped column has no segments left. One -v variable,
-- as catalog_golden.sql's (sqlcmd substitutes only the first in an :OUT path). A GO after each query: :OUT
-- redirects a batch's output, the whole batch to its last :OUT.
SET NOCOUNT ON;
:OUT $(OUTPREFIX).rowgroups.txt
SELECT OBJECT_NAME(g.object_id) AS table_name, g.partition_number, g.row_group_id, g.state,
	g.total_rows
FROM sys.column_store_row_groups g
WHERE OBJECTPROPERTY(g.object_id, 'IsMSShipped') = 0
ORDER BY table_name, g.partition_number, g.row_group_id;
GO
:OUT $(OUTPREFIX).segments.txt
SELECT OBJECT_NAME(p.object_id) AS table_name, p.partition_number, c.name AS column_name, s.segment_id,
	s.version, s.encoding_type, s.row_count, CAST(s.has_nulls AS int) AS has_nulls, s.base_id, s.magnitude,
	s.primary_dictionary_id, s.secondary_dictionary_id, s.min_data_id, s.max_data_id, s.null_value,
	s.on_disk_size
FROM sys.column_store_segments s
JOIN sys.partitions p ON p.hobt_id = s.hobt_id
JOIN sys.columns c ON c.object_id = p.object_id AND c.column_id = s.column_id
WHERE OBJECTPROPERTY(p.object_id, 'IsMSShipped') = 0
ORDER BY table_name, p.partition_number, c.name, s.segment_id;
GO
:OUT $(OUTPREFIX).dictionaries.txt
SELECT OBJECT_NAME(p.object_id) AS table_name, p.partition_number, c.name AS column_name, d.dictionary_id,
	d.version, d.type, d.last_id, d.entry_count, d.on_disk_size
FROM sys.column_store_dictionaries d
JOIN sys.partitions p ON p.hobt_id = d.hobt_id
JOIN sys.columns c ON c.object_id = p.object_id AND c.column_id = d.column_id
WHERE OBJECTPROPERTY(p.object_id, 'IsMSShipped') = 0
ORDER BY table_name, p.partition_number, c.name, d.dictionary_id;
GO
-- columnstore.sql held the background tuple mover for the backup and these lists (trace flag 634, global): let go
-- of it now, so a later fixture of the same run is not held.
DBCC TRACEOFF (634, -1) WITH NO_INFOMSGS;
GO
