//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_tables.hpp
//
// Spec 089 PR 2b (tasks 9-12, the mirror slice): the source's tables in a lake -- which tables a registry follows
// (the `tables` / `schemas` patterns), their lake types (D6, the DuckLake profile), a table made and loaded (D11,
// with D12's sort), its rows moved from P to Q by key or by rid (D3, D4) in `mirror`, and the registry's `tables` and
// `columns` rows that record them. What a step does to each table is planned here from the source's listings and the
// registry; the statements are run by the applier (backup_apply_function.cpp). [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_apply_session.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! A column of a source table at a version (mssql_backup_tables' `columns`).
struct SourceColumn {
	int32_t column_id = 0;
	std::string name;
	std::string duckdb_name;
	std::string sql_type;
	int32_t max_length = 0;
	int32_t precision = 0;
	int32_t scale = 0;
	std::string collation;
	int32_t code_page = 0;
	bool is_nullable = true;
	bool is_identity = false;
	bool is_computed = false;
	//! The reader's type (085 D6, 093), and the lake's (D6: through the DuckLake profile).
	std::string duckdb_type;
	std::string lake_type;
	//! A geography's or geometry's CRS, which DuckLake does not keep (D6): recorded in the registry.
	std::string crs;
	//! Why the lake type is not the profile's (a json column kept as text), recorded in the registry; empty: it is.
	std::string note;
	//! The lake column that holds it: its name, or `<name>__v2` in an archive mode where the lake keeps an older column
	//! under that name (AssignLakeNames).
	std::string lake_name;
};

//! A column of a table's key (D4), as mssql_backup_indexes' `key_columns` and the registry give it.
struct KeyColumn {
	int32_t column_id = 0;
	std::string name;
	std::string duckdb_name;
	std::string lake_name;
};

//! D10's mode of a table. `accumulate` keeps every row the source deletes, `retain` those older than `older_than` on a
//! column when the source deletes them, both marked in `_mssql_deleted_at`; `mirror` keeps none.
struct TableMode {
	std::string mode = "mirror";
	//! retain: the lake column judged, and the age (an INTERVAL's text).
	std::string retain_column;
	std::string older_than;

	//! Whether the lake keeps rows, and columns, the source no longer has.
	bool Archives() const {
		return mode != "mirror";
	}
	bool operator==(const TableMode &o) const {
		return mode == o.mode && retain_column == o.retain_column && older_than == o.older_than;
	}
};

//! A lake column as the registry records it.
struct RegisteredColumn {
	int32_t column_id = 0;
	std::string duckdb_name;
	std::string duckdb_type;
	//! The lake's (D6): a json column's follows the call's json_type, a change of which makes the table again.
	std::string lake_type;
	//! Why it is not the profile's (SourceColumn::note): such a json column stays text.
	std::string note;
	//! The source's type: one changed though the lake's is the same had its values converted (PR 2c).
	std::string sql_type;
	std::string lake_name;
	//! A column the lake keeps from this step on under another name than it had (AssignLakeNames): that one.
	std::string renamed_from;
};

//! D10's history of a table: its row changes, appended to a lake table beside its own.
struct TableHistory {
	//! keep_history: the steps log the table's changes. Turned off, the history stays as it is.
	bool keep = false;
	//! The registry names one the lake no longer has: dropped by hand, once no step wrote it.
	bool lost = false;
	//! Its lake table, in the schema of the table's own; empty: none made yet.
	std::string lake_table;
	//! The finish time of the first version logged without a gap up to now ("as of" reaches back to it).
	std::string since;
	//! The table's columns it holds, and those the table no longer has (or has in another type), which it keeps.
	std::vector<RegisteredColumn> columns;
	std::vector<RegisteredColumn> kept;

	bool Exists() const {
		return !lake_table.empty();
	}
	//! As the registry records it.
	bool operator==(const TableHistory &o) const;
};

class HistoryLog;

//! A user table of the source at Q, in the registry's scope.
struct SourceTable {
	int32_t object_id = 0;
	std::string schema_name;
	std::string table_name;
	//! The lake table it is made as, empty: under its own name (an archive table may hold that, SettleLakeNames).
	std::string lake_table;
	//! The lake schema it is made in, empty: the source's.
	std::string lake_schema;
	const std::string &LakeSchema() const {
		return lake_schema.empty() ? schema_name : lake_schema;
	}
	const std::string &LakeTable() const {
		return lake_table.empty() ? table_name : lake_table;
	}
	std::vector<SourceColumn> columns;
	//! Columns the scan does not read (a column set): not in the lake, recorded in the registry.
	std::vector<SourceColumn> omitted;
	//! Those of them computed and not persisted, of which a backup holds no value: id and name.
	std::vector<std::pair<int32_t, std::string>> not_stored;
	//! D4's pick at Q (is_row_key); empty: keyless, matched by `_mssql_rid` (D4 (c)).
	std::vector<KeyColumn> key;
	//! Under recovery the table is unrecoverable at Q (mssql_backup_tables' fuzzy_status), and why.
	bool unrecoverable = false;
	std::string reason;
	//! Read as it is under `unrecoverable := 'as_read'` (D2), `reason` why; `unrecoverable` is then false.
	bool as_read = false;
	//! Its rows are the backup's copies, read without recovery under the copy's name for it; else in doubt, under it.
	bool as_copied = false;
	std::string copy_schema;
	std::string copy_name;
	//! Why the applier cannot read the table whatever the policy (the scan does not; a column named as the change
	//! feed's own), else empty: skipped, never refusing the step.
	std::string unreadable;
	//! D12's layout at creation: `SET SORTED BY` / `SET PARTITIONED BY` text (empty: none) and why. Proposed sort: the
	//! clustered rowstore key when every key column orders in DuckDB as on disk (DQ-25 (a)); a call's `sorting` /
	//! `partitioning` win.
	std::string sorting;
	std::string partitioning;
	std::string layout_reason;
	//! Partitioned at the source: the partition column and the transforms its function proposes, finest first
	//! (PartitionTransforms); which one, if any, the table's size says when it is made (ProposePartitions).
	bool partitioned = false;
	int32_t partition_column_id = 0;
	std::vector<std::string> partition_transforms;
	//! Why its boundaries are not read (the listing's reason), else empty.
	std::string partitions_unread;
	//! The listing's row count at Q; -1: not known, or a columnstore's, which recovery does not bring up to date.
	int64_t row_count = -1;
	//! The clustered key the proposed sort is made of: column ids, descending or not.
	std::vector<std::pair<int32_t, bool>> sort_key;
	//! The options the lake holds for the table (`parquet_compression`, ...), kept when it is made again.
	std::vector<std::pair<std::string, std::string>> lake_options;
	//! D10's mode at Q, and the finish time of Q's backup (a SQL expression) its archived rows are marked with.
	TableMode mode;
	std::string archived_at;
	//! retain with no column to judge by at Q (its own is gone, or no date): every deleted row is kept.
	bool keeps_all = false;
	//! The registry's column whose values retain judges the step's deleted rows by, NOT_JUDGED: none.
	static constexpr int32_t NOT_JUDGED = -2147483647;
	int32_t judged_id = NOT_JUDGED;
	//! The lake column that holds them during the step, and its type then (TableEvolution); empty: retain's own.
	std::string judged_column;
	std::string judged_type;
	//! In an archive mode, the lake columns the source no longer has: dropped, or of a type its archived values do not
	//! convert to.
	std::vector<RegisteredColumn> kept;
	//! D10's history after the step.
	TableHistory history;
};

//! A table the registry follows (its `tables` row).
struct RegisteredTable {
	int32_t object_id = 0;
	std::string schema_name;
	std::string table_name;
	std::string lake_schema;
	std::string lake_table;
	TableMode mode;
	std::vector<KeyColumn> key;
	//! The version the table holds when it is not the head's (D8): a table that lags, one loaded ahead of its step's
	//! commit (D11's per_table), empty when it moves with every step.
	std::string applied_backup_set;
	//! live / dropped (no lake table) / inactive (gone at the source, its lake table kept: an archive mode) / empty
	//! (made by `schema_only`, no version loaded into it yet)
	std::string status = "live";
	//! Its rows are a version's read as it is (D2): the next step compares them with Q's.
	bool as_read = false;
	//! A plan's: an earlier step it lists makes or alters the lake table, which is not as this says yet.
	bool planned = false;
	bool InLake() const {
		return status != "dropped";
	}
	//! Its lake table held no row when the step gave it up to make it again: made by `schema_only`.
	bool was_empty = false;
	bool IsEmpty() const {
		return status == "empty";
	}
	//! Its lake columns as last made or loaded (`columns` with a lake type), in column order.
	using Column = RegisteredColumn;
	std::vector<Column> columns;
	//! The lake columns the source no longer has (SourceTable::kept).
	std::vector<Column> kept;
	//! Every column's SQL Server description as the registry keeps it (ColumnDescription), a column the lake leaves out
	//! among them, in column order: a change of one -- a widened varchar, its nullability, collation -- rewrites
	//! `columns` (D5).
	std::vector<std::string> described;
	//! The ids of the source's columns the lake has none of (SourceTable::omitted).
	std::set<int32_t> omitted;
	//! D12's layout at its creation, and why (a call's `sorting` / `partitioning` kept when the table is made again).
	std::string sorting;
	std::string partitioning;
	std::string layout_reason;
	//! The options the lake holds for the table itself.
	std::vector<std::pair<std::string, std::string>> lake_options;
	TableHistory history;
};

//! The registry's scope: patterns over `schema.table` and over schema names, matched case-insensitively as GLOBs;
//! none: every user table. Fixed at the first step (`config` keys `tables` / `schemas`).
struct TableScope {
	std::vector<std::string> tables;
	std::vector<std::string> schemas;

	bool operator==(const TableScope &other) const {
		return tables == other.tables && schemas == other.schemas;
	}
	//! A pattern list as `config` keeps it: a VARCHAR[] literal, read back by a cast.
	static std::string ConfigText(const std::vector<std::string> &patterns);
	//! The scope as a call's options give it: `tables := [...]`, `schemas := [...]`.
	std::string Describe() const;
};

//! D6: the lake's type for a reader's type -- a fixed-size array (a vector column) a LIST, a GEOMETRY with a CRS a
//! plain GEOMETRY (its CRS returned in `crs`), a JSON a VARCHAR (a json column's is the lake's json_type:
//! ReadSourceTables); every other type as it is.
std::string LakeTypeOf(const std::string &duckdb_type, std::string &crs);

//! The expression that puts a source column into its lake form: a cast where the type changes, and a VARIANT's
//! values retagged where DuckLake refuses their tag (D6). `qualifier`: the relation the column is read from.
std::string LakeValueExpression(const SourceColumn &column, const std::string &qualifier);

//! The scalar function a json column's VARIANT is written through (backup_apply_variant.cpp).
extern const char *const LAKE_VARIANT;

//! The source's tables at version `version` in `scope`, each with its columns and D4's key; read under recovery. A
//! json column (SQL Server 2025's type) is a VARIANT in the lake under `json_variant`, else a VARCHAR. With `as_read` a
//! table recovery does not cover is described as its copy has it, to be read as it is; not in a log version
//! (`log_version`), whose pages as copied are another version's: it stays unrecoverable.
std::vector<SourceTable> ReadSourceTables(ApplySession &session, const std::string &source, int64_t version,
										  const TableScope &scope, bool json_variant, bool as_read, bool log_version);

//! The registry's `tables` rows (live and dropped), with their `columns`; the layout of each is the lake's.
//! `layouts` false: without the sort, partitions and options the lake has, which are queries of its metadata.
std::vector<RegisteredTable> ReadRegisteredTables(ApplySession &session, const LakeTarget &lake, bool layouts = true);

//! Whether a column of this type has dates `retain` can judge rows by.
bool HoldsDates(const std::string &type);

//! A table's name (`schema.table`) and columns in lower case, a column's SQL type, empty for one that holds dates.
struct ColumnTypes {
	int32_t object_id = 0;
	std::string name;
	std::map<std::string, std::string> types;
};

//! The source's user tables at `version` in `scope`.
std::vector<ColumnTypes> SourceColumnTypes(ApplySession &session, const std::string &source, int64_t version,
										   const TableScope &scope);

//! The key's lake names, and the proposed sort's, once the columns' are settled.
void SettleNames(SourceTable &table);

//! What changed_tables says of a table between two versions.
struct ChangedTable {
	int32_t object_id = 0;
	bool row_changes = false;
	std::vector<std::string> events;
	bool unrecoverable = false;
	std::string reason;
};

//! mssql_backup_changed_tables(source, from, to) under recovery, with the registry's keys (D4's kept key), by object
//! id.
std::map<int32_t, ChangedTable> ReadChangedTables(ApplySession &session, const std::string &source, int64_t from,
												  int64_t to, const std::vector<RegisteredTable> &registered);

//! A view of the source at Q, as the registry's `views` keeps it: a lake runs no T-SQL.
struct SourceView {
	int32_t object_id = 0;
	std::string schema_name;
	std::string view_name;
	std::string definition;
	bool is_encrypted = false;
	//! Why there is no definition, else empty.
	std::string reason;

	bool operator==(const SourceView &o) const {
		return object_id == o.object_id && schema_name == o.schema_name && view_name == o.view_name &&
			   definition == o.definition && is_encrypted == o.is_encrypted && reason == o.reason;
	}
};

//! The source's views at `version` in `scope` (its patterns over a view's name as over a table's), by object id.
std::vector<SourceView> ReadSourceViews(ApplySession &session, const std::string &source, int64_t version,
										const TableScope &scope);
//! The registry's `views` rows, by object id.
std::vector<SourceView> ReadRegisteredViews(ApplySession &session, const LakeTarget &lake);
//! The registry's `views` made `now` from `was`: the rows that differ, none when nothing does.
std::vector<std::string> ViewsSql(const LakeTarget &lake, const std::vector<SourceView> &was,
								  const std::vector<SourceView> &now);

//! `lake`.`schema`.`table`, quoted.
std::string LakeTableName(const LakeTarget &lake, const std::string &schema, const std::string &table);

//! The statements that make a table's lake table, empty: its schema, columns, options and layout.
std::vector<std::string> CreateSql(const LakeTarget &lake, const SourceTable &table);
//! The source's rows at `version` into the empty lake table `name`.
std::string LoadSql(const std::string &name, const std::string &source, int64_t version, const SourceTable &table);
//! A table made in the lake and loaded from the source at `version` (D11): its schema, the table with the profile's
//! types (and `_mssql_rid` when keyless), D12's sort, the rows.
std::vector<std::string> CreateAndLoadSql(const LakeTarget &lake, const std::string &source, int64_t version,
										  const SourceTable &table);

//! The lake table's rows replaced by the source's at `version`: what CompareSql (D7) does where the lake holds no value
//! to tell a row by. In an archive mode every live row is archived and Q's are inserted, those that did not change too.
std::vector<std::string> ReloadSql(const LakeTarget &lake, const std::string &source, int64_t version,
								   const SourceTable &table, const RegisteredTable &registered,
								   const HistoryLog *log = nullptr);

//! D3 in `mirror`: the step's change set of the table read once into a temporary table, the rows a TRUNCATE or a
//! SWITCH OUT removed deleted first, then the deletes, then one MERGE of the updates and inserts -- by D4's key, or by
//! `_mssql_rid` / `_mssql_old_rid` for a keyless table. `from` / `to`: the versions. `log`: the
//! table's history, given the changes first.
std::vector<std::string> RowChangesSql(const LakeTarget &lake, const std::string &source, int64_t from, int64_t to,
									   const SourceTable &table, const RegisteredTable &registered,
									   const HistoryLog *log = nullptr);

//! The temporary table RowChangesSql fills; the applier counts its rows before the statements that use it run.
extern const char *const CHANGES_TABLE;
//! Its rows P had, and Q's.
constexpr const char *REMOVED_ROWS = "change_type IN ('delete', 'update_preimage')";
constexpr const char *ADDED_ROWS = "change_type IN ('insert', 'update_postimage')";

//! The counts of a table's change set as D3 classifies it: inserted, updated (values differ), deleted.
std::string RowCountsSql(const SourceTable &table, const RegisteredTable &registered);

//! D12's proposed sort, as a table's layout reason names it.
constexpr const char *PROPOSED_SORT = "sorted by the clustered key (spec 089 D12)";

//! A json column's documents hold more than this many distinct keys at its table's creation: the column is a VARCHAR in
//! the lake, not a VARIANT (DuckDB 2.0.1's Parquet writer shreds every distinct key of a VARIANT into a column of its
//! own, some 0.3 MB each).
constexpr int64_t MAX_VARIANT_KEYS = 1000;

//! The query that counts, up to MAX_VARIANT_KEYS + 1, the distinct keys of a json column's documents at `version`.
std::string DistinctJsonKeysSql(const std::string &source, int64_t version, const SourceTable &table,
								const SourceColumn &column);

//! A column's SQL Server description, as `columns` records it: what a change of it at the source tells.
std::string ColumnDescription(const SourceColumn &column);

//! The registry rows of a table made or made again at `backup_set` (empty: it moves with the head): its `tables` row
//! and its `columns`, replacing any of its object id.
std::vector<std::string> RegisterTableSql(const LakeTarget &lake, const SourceTable &table,
										  const std::string &backup_set, const std::string &lake_schema,
										  const std::string &lake_table);

//! A table's `tables` row: the version it holds (empty: the head's), its status.
std::string SetTableStateSql(const LakeTarget &lake, int32_t object_id, const std::string &backup_set,
							 const std::string &status);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
