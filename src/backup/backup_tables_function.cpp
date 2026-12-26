// Spec 085 PR 2b step 7 (task 17): mssql_backup_tables(path) and mssql_backup_views(path) -- the
// catalog model of a full backup (backup_catalog_model), one row per user table / view (spec 085
// § Functions). [DuckDB]
//
// The catalog is opened at init (stages 1-4, OpenBackupCatalog), so DESCRIBE reads no file. Every
// execution opens the files anew, and takes the headers, pages and base tables from the opened-file
// cache when an earlier call on the same unchanged files put them there (D9, task 22). fuzzy_status /
// open_transactions / stale_transactions are D11's (task 27, the backup's log tail read at the first
// table row). allocation_units.live_pages is NULL: a unit's IAM chain is walked at its table's first
// scan (DQ-40), not to list it. A column's DuckDB type is D6's:
// MSSQLColumnInfo::MapSQLServerTypeToDuckDB, TYPE mssql's map with native types off (a plain VARCHAR
// where mssql_catalog_native_types reports MSSQL_NVARCHAR(n)).

#include "backup/backup_tables_function.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_collation.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_indexes.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_sql_variant.hpp"
#include "catalog/mssql_column_info.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_function_docs.hpp"
#include "tds/encoding/datetime_encoding.hpp"

#include <cstring>
#include <set>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

struct Column {
	const char *name;
	LogicalType type;
};

LogicalType ColumnStructType() {
	child_list_t<LogicalType> f;
	f.emplace_back("column_id", LogicalType::INTEGER);
	f.emplace_back("name", LogicalType::VARCHAR);
	f.emplace_back("duckdb_name", LogicalType::VARCHAR);
	f.emplace_back("sql_type", LogicalType::VARCHAR);
	f.emplace_back("type_schema", LogicalType::VARCHAR);
	f.emplace_back("system_type_id", LogicalType::INTEGER);
	f.emplace_back("max_length", LogicalType::INTEGER);
	f.emplace_back("precision", LogicalType::INTEGER);
	f.emplace_back("scale", LogicalType::INTEGER);
	f.emplace_back("collation", LogicalType::VARCHAR);
	f.emplace_back("code_page", LogicalType::INTEGER);
	f.emplace_back("is_nullable", LogicalType::BOOLEAN);
	f.emplace_back("is_identity", LogicalType::BOOLEAN);
	f.emplace_back("is_computed", LogicalType::BOOLEAN);
	f.emplace_back("is_sparse", LogicalType::BOOLEAN);
	f.emplace_back("duckdb_type", LogicalType::VARCHAR);
	f.emplace_back("decodable", LogicalType::BOOLEAN);
	f.emplace_back("reason", LogicalType::VARCHAR);
	return LogicalType::STRUCT(std::move(f));
}

LogicalType UnitStructType() {
	child_list_t<LogicalType> f;
	f.emplace_back("au_id", LogicalType::BIGINT);
	f.emplace_back("type", LogicalType::VARCHAR);
	f.emplace_back("rowset_id", LogicalType::BIGINT);
	f.emplace_back("index_id", LogicalType::INTEGER);
	f.emplace_back("partition_number", LogicalType::INTEGER);
	f.emplace_back("compression", LogicalType::VARCHAR);
	f.emplace_back("filegroup_id", LogicalType::INTEGER);
	f.emplace_back("first_page", LogicalType::VARCHAR);
	f.emplace_back("root_page", LogicalType::VARCHAR);
	f.emplace_back("first_iam_page", LogicalType::VARCHAR);
	f.emplace_back("live_pages", LogicalType::BIGINT);
	return LogicalType::STRUCT(std::move(f));
}

LogicalType PartitioningType() {
	child_list_t<LogicalType> f;
	f.emplace_back("function_name", LogicalType::VARCHAR);
	f.emplace_back("scheme_name", LogicalType::VARCHAR);
	f.emplace_back("column_name", LogicalType::VARCHAR);
	f.emplace_back("column_id", LogicalType::INTEGER);
	f.emplace_back("parameter_type", LogicalType::VARCHAR);
	f.emplace_back("range_right", LogicalType::BOOLEAN);
	f.emplace_back("boundaries", LogicalType::LIST(LogicalType::VARIANT()));
	f.emplace_back("destinations", LogicalType::LIST(LogicalType::VARCHAR));
	f.emplace_back("next_used", LogicalType::VARCHAR);
	f.emplace_back("reason", LogicalType::VARCHAR);
	return LogicalType::STRUCT(std::move(f));
}

//! A clustered columnstore's rowgroup (spec 088).
LogicalType RowgroupStructType() {
	child_list_t<LogicalType> f;
	f.emplace_back("rowgroup_id", LogicalType::INTEGER);
	f.emplace_back("state", LogicalType::VARCHAR);
	f.emplace_back("rows", LogicalType::BIGINT);
	return LogicalType::STRUCT(std::move(f));
}

LogicalType PartitionStructType() {
	child_list_t<LogicalType> f;
	f.emplace_back("partition_number", LogicalType::INTEGER);
	f.emplace_back("rows", LogicalType::BIGINT);
	f.emplace_back("compression", LogicalType::VARCHAR);
	f.emplace_back("filegroup", LogicalType::VARCHAR);
	f.emplace_back("rowgroups", LogicalType::LIST(RowgroupStructType()));
	return LogicalType::STRUCT(std::move(f));
}

//! sys.column_store_row_groups.state_desc, lower case; a state no version has shown by its number.
std::string RowgroupStateName(uint8_t state) {
	switch (state) {
	case 0:
		return "invisible";
	case 1:
		return "open";
	case 2:
		return "closed";
	case 3:
		return "compressed";
	case 4:
		return "tombstone";
	default:
		return "state " + std::to_string(state);
	}
}

std::vector<Column> TableColumns() {
	return {{"schema_name", LogicalType::VARCHAR},
			{"table_name", LogicalType::VARCHAR},
			{"object_id", LogicalType::INTEGER},
			{"type", LogicalType::VARCHAR},
			{"is_ms_shipped", LogicalType::BOOLEAN},
			{"parent_object_id", LogicalType::INTEGER},
			{"shape", LogicalType::VARCHAR},
			{"compression", LogicalType::VARCHAR},
			{"partition_count", LogicalType::INTEGER},
			{"row_count", LogicalType::BIGINT},
			{"created", LogicalType::TIMESTAMP},
			{"modified", LogicalType::TIMESTAMP},
			{"decodable", LogicalType::BOOLEAN},
			{"reason", LogicalType::VARCHAR},
			{"fuzzy_status", LogicalType::VARCHAR},
			{"open_transactions", LogicalType::INTEGER},
			{"stale_transactions", LogicalType::INTEGER},
			{"raw_status", LogicalType::VARCHAR},
			{"columns", LogicalType::LIST(ColumnStructType())},
			{"allocation_units", LogicalType::LIST(UnitStructType())},
			{"partitioning", PartitioningType()},
			{"partitions", LogicalType::LIST(PartitionStructType())},
			// Spec 101 part 2: sys.tables.is_memory_optimized -- its rows are the checkpoint files', its counts NULL.
			{"is_memory_optimized", LogicalType::BOOLEAN},
			// Spec 101 E11: rows or off-row values of it are, or may be, in data files the backup leaves out.
			{"rows_left_out", LogicalType::BOOLEAN}};
}

std::vector<Column> SchemaColumns() {
	return {{"schema_id", LogicalType::INTEGER},
			{"schema_name", LogicalType::VARCHAR},
			{"table_count", LogicalType::INTEGER},
			{"view_count", LogicalType::INTEGER}};
}

std::vector<Column> ColumnColumns() {
	return {{"schema_name", LogicalType::VARCHAR}, {"table_name", LogicalType::VARCHAR},
			{"column_id", LogicalType::INTEGER},   {"column_name", LogicalType::VARCHAR},
			{"duckdb_name", LogicalType::VARCHAR}, {"sql_type", LogicalType::VARCHAR},
			{"type_schema", LogicalType::VARCHAR}, {"system_type", LogicalType::VARCHAR},
			{"duckdb_type", LogicalType::VARCHAR}, {"state", LogicalType::VARCHAR},
			{"reason", LogicalType::VARCHAR}};
}

// Spec 089 PR 1b: an index's key or included columns, each its column id and name (as stored; a key's direction).
LogicalType IndexColumnListType(bool key) {
	child_list_t<LogicalType> f;
	f.emplace_back("column_id", LogicalType::INTEGER);
	f.emplace_back("name", LogicalType::VARCHAR);
	f.emplace_back("duckdb_name", LogicalType::VARCHAR);  // the name the scan reads it under (AssignDuckDBNames)
	if (key) {
		f.emplace_back("is_descending", LogicalType::BOOLEAN);
	}
	return LogicalType::LIST(LogicalType::STRUCT(std::move(f)));
}

std::vector<Column> IndexColumns() {
	return {{"schema_name", LogicalType::VARCHAR},
			{"table_name", LogicalType::VARCHAR},
			{"object_id", LogicalType::INTEGER},
			{"index_id", LogicalType::INTEGER},
			{"index_name", LogicalType::VARCHAR},
			{"type", LogicalType::VARCHAR},
			{"is_unique", LogicalType::BOOLEAN},
			{"is_primary_key", LogicalType::BOOLEAN},
			{"is_unique_constraint", LogicalType::BOOLEAN},
			{"has_filter", LogicalType::BOOLEAN},
			{"is_disabled", LogicalType::BOOLEAN},
			{"is_hypothetical", LogicalType::BOOLEAN},
			{"key_columns", IndexColumnListType(true)},
			{"included_columns", IndexColumnListType(false)},
			// Spec 089 D4: the index whose key matches the table's rows in an import (one per table at most), and
			// why a unique B-tree index cannot be that key.
			{"is_row_key", LogicalType::BOOLEAN},
			{"row_key_reason", LogicalType::VARCHAR}};
}

std::vector<Column> ViewColumns() {
	return {{"schema_name", LogicalType::VARCHAR},
			{"view_name", LogicalType::VARCHAR},
			{"object_id", LogicalType::INTEGER},
			{"definition", LogicalType::VARCHAR},
			{"is_encrypted", LogicalType::BOOLEAN},
			{"created", LogicalType::TIMESTAMP},
			{"modified", LogicalType::TIMESTAMP},
			{"reason", LogicalType::VARCHAR},
			// Task 16f: an indexed view's stored rows (NULL shape, compression and rows otherwise).
			{"is_indexed", LogicalType::BOOLEAN},
			{"shape", LogicalType::VARCHAR},
			{"compression", LogicalType::VARCHAR},
			{"row_count", LogicalType::BIGINT},
			// Whether mssql_backup_scan reads the stored rows, and why not (NULL for a plain view).
			{"decodable", LogicalType::BOOLEAN},
			{"scan_reason", LogicalType::VARCHAR}};
}

//! Where column `name` is among `columns`; their number when it is not.
idx_t ColumnAt(const std::vector<Column> &columns, const std::string &name) {
	return static_cast<idx_t>(
		std::find_if(columns.begin(), columns.end(), [&name](const Column &c) { return name == c.name; }) -
		columns.begin());
}

Value Text(const std::string &s) {
	return Value(s);
}

Value OptionalText(const std::string &s) {
	return s.empty() ? Value(LogicalType::VARCHAR) : Value(s);
}

std::string CompressionName(uint8_t level) {
	switch (level) {
	case 0:
		return "none";
	case 1:
		return "row";
	case 2:
		return "page";
	case 3:
		return "columnstore";
	case 4:
		return "columnstore_archive";
	default:
		return "level " + std::to_string(level);
	}
}

std::string ShapeName(TableShape shape) {
	switch (shape) {
	case TableShape::Heap:
		return "heap";
	case TableShape::Clustered:
		return "clustered";
	default:
		return "columnstore";
	}
}

std::string UnitTypeName(uint8_t type) {
	switch (type) {
	case 0:
		return "DROPPED";
	case 1:
		return "IN_ROW_DATA";
	case 2:
		return "LOB_DATA";
	case 3:
		return "ROW_OVERFLOW_DATA";
	default:
		return "type " + std::to_string(type);
	}
}

Value PointerValue(const PagePointer &p) {
	return p.IsNull() ? Value(LogicalType::VARCHAR) : Value(p.ToString());
}

Value ColumnValue(const CatalogColumn &c, const TypeForms &forms) {
	const ColumnType d = c.Declared();
	const CollationRow *collation = d.collation_id ? CollationById(static_cast<int32_t>(d.collation_id)) : nullptr;
	const uint32_t code_page = collation ? collation->code_page : 0;
	const ColumnReading reading = ReadingOf(c, forms);
	child_list_t<Value> f;
	f.emplace_back("column_id", Value::INTEGER(c.column_id));
	f.emplace_back("name", Text(c.name));
	f.emplace_back("duckdb_name", Text(c.DuckDBName()));
	f.emplace_back("sql_type", Text(SqlTypeText(c)));
	f.emplace_back("type_schema", OptionalText(c.type_schema));
	f.emplace_back("system_type_id", Value::INTEGER(d.system_type_id));
	f.emplace_back("max_length", Value::INTEGER(d.max_length));
	f.emplace_back("precision", Value::INTEGER(d.precision));
	f.emplace_back("scale", Value::INTEGER(d.scale));
	f.emplace_back("collation", collation ? Value(collation->name) : Value(LogicalType::VARCHAR));
	f.emplace_back("code_page",
				   collation ? Value::INTEGER(static_cast<int32_t>(code_page)) : Value(LogicalType::INTEGER));
	f.emplace_back("is_nullable", Value::BOOLEAN(c.is_nullable));
	f.emplace_back("is_identity", Value::BOOLEAN(c.is_identity));
	f.emplace_back("is_computed", Value::BOOLEAN(c.is_computed));
	f.emplace_back("is_sparse", Value::BOOLEAN(c.is_sparse));
	f.emplace_back("duckdb_type", Value(reading.type.ToString()));
	f.emplace_back("decodable", Value::BOOLEAN(reading.readable));
	f.emplace_back("reason", OptionalText(reading.note));
	return Value::STRUCT(std::move(f));
}

Value UnitValue(const CatalogUnit &u) {
	child_list_t<Value> f;
	f.emplace_back("au_id", Value::BIGINT(static_cast<int64_t>(u.unit.auid)));
	f.emplace_back("type", Text(UnitTypeName(u.unit.type)));
	f.emplace_back("rowset_id", Value::BIGINT(static_cast<int64_t>(u.unit.owner_id)));
	f.emplace_back("index_id", Value::INTEGER(u.index_id));
	f.emplace_back("partition_number", Value::INTEGER(u.partition_number));
	f.emplace_back("compression", Text(CompressionName(u.compression)));
	f.emplace_back("filegroup_id", Value::INTEGER(u.unit.filegroup_id));
	f.emplace_back("first_page", PointerValue(u.unit.first_page));
	f.emplace_back("root_page", PointerValue(u.unit.root_page));
	f.emplace_back("first_iam_page", PointerValue(u.unit.first_iam));
	f.emplace_back("live_pages", Value(LogicalType::BIGINT));  // the scan's (DQ-40)
	return Value::STRUCT(std::move(f));
}

//! A partitioned table's partitioning (NULL on a filegroup): its boundaries as VARIANTs of the
//! parameter's DuckDB type; with a reason, the boundaries NULL (D13: named, never guessed).
Value PartitioningValue(const CatalogTable &t) {
	if (!t.partitioned) {
		return Value(PartitioningType());
	}
	const CatalogPartitioning &p = t.partitioning;
	// The model's verdict is the one given: it has decoded every boundary already (BoundaryCheck), so a
	// reason here is its reason, and without one each boundary decodes. With a reason the boundaries
	// are NULL (D13: never a partial list); the destinations and NEXT USED are given when the model
	// kept them (only the boundaries could not be given).
	const std::string &reason = p.reason;
	Value boundaries(LogicalType::LIST(LogicalType::VARIANT()));
	Value destinations(LogicalType::LIST(LogicalType::VARCHAR));
	if (reason.empty() || !p.destinations.empty()) {
		vector<Value> names;
		for (const auto &d : p.destinations) {
			names.push_back(Value(d));
		}
		destinations = Value::LIST(LogicalType::VARCHAR, std::move(names));
	}
	if (reason.empty()) {
		vector<Value> values;
		for (size_t i = 0; i < p.boundaries.size(); i++) {
			if (p.boundaries[i].is_null) {
				values.push_back(Value(LogicalType::VARIANT()));
				continue;
			}
			const std::string what = "boundary " + std::to_string(i + 1) + " of " + p.function_name;
			values.push_back(SqlVariantValue(ParseSqlVariant(p.boundaries[i].bytes, what), what)
								 .DefaultCastAs(LogicalType::VARIANT()));
		}
		boundaries = Value::LIST(LogicalType::VARIANT(), std::move(values));
	}
	child_list_t<Value> f;
	f.emplace_back("function_name", OptionalText(p.function_name));
	f.emplace_back("scheme_name", OptionalText(p.scheme_name));
	f.emplace_back("column_name", OptionalText(p.column_name));
	f.emplace_back("column_id", p.column_id ? Value::INTEGER(p.column_id) : Value(LogicalType::INTEGER));
	f.emplace_back("parameter_type",
				   OptionalText(SqlTypeText(p.parameter_type_name, p.parameter_system_type_name, p.parameter_xtype,
											p.parameter_length, p.parameter_precision, p.parameter_scale, 0)));
	f.emplace_back("range_right",
				   p.function_name.empty() ? Value(LogicalType::BOOLEAN) : Value::BOOLEAN(p.range_right));
	f.emplace_back("boundaries", boundaries);
	f.emplace_back("destinations", destinations);
	f.emplace_back("next_used", OptionalText(p.next_used));	 // empty unless the model kept it
	f.emplace_back("reason", OptionalText(reason));
	return Value::STRUCT(std::move(f));
}

//! The partitions' compression: one name, or `mixed` when they differ.
std::string CompressionOf(const CatalogTable &t) {
	std::string compression;
	for (const auto &p : t.partitions) {
		const std::string name = CompressionName(p.compression);
		compression = compression.empty() || compression == name ? name : "mixed";
	}
	return compression;
}

std::vector<Value> TableRow(const CatalogTable &t, const FuzzySummary *tail, const PageStore &pages,
							FuzzinessMemo &memo, const UnitRecords &records, uint64_t page_budget,
							const std::function<void(uint64_t)> &hold, const TypeForms &forms, bool tde,
							const std::string &recovered, const std::string &in_memory_unread) {
	const bool sealed = t.memory_optimized && t.decodable && !in_memory_unread.empty();
	const std::string compression = CompressionOf(t);
	vector<Value> columns, units;
	for (const auto &c : t.columns) {
		columns.push_back(ColumnValue(c, forms));
	}
	for (const auto &u : t.units) {
		units.push_back(UnitValue(u));
	}
	std::vector<Value> row;
	row.push_back(Text(t.schema_name));
	row.push_back(Text(t.name));
	row.push_back(Value::INTEGER(t.object_id));
	// sys.objects' type and is_ms_shipped: a user table "U", a system base table "S", an internal one "IT"
	// with its parent (a queue's messages, an XML index's nodes); every one read alike.
	row.push_back(Value(t.type));
	row.push_back(Value::BOOLEAN(t.is_ms_shipped));
	row.push_back(t.parent_object_id ? Value::INTEGER(t.parent_object_id) : Value(LogicalType::INTEGER));
	row.push_back(Text(ShapeName(t.shape)));
	row.push_back(OptionalText(compression));
	row.push_back(Value::INTEGER(static_cast<int32_t>(t.partitions.size())));
	row.push_back(t.row_count_known && t.row_count_exact ? Value::BIGINT(t.row_count) : Value(LogicalType::BIGINT));
	row.push_back(RecordDatetimeValue(t.created));
	row.push_back(RecordDatetimeValue(t.modified));
	row.push_back(Value::BOOLEAN(t.decodable && !sealed));
	row.push_back(sealed ? Value(in_memory_unread) : OptionalText(t.reason));
	// D11 (task 27): the table's status from the tail over the copies, kept per unit. The tail not read: TailOrWarn
	// said why. A TDE database's not read -- no secret holding its DEK (spec 101 part 5: its log is read under it) --:
	// every table's status is 'unknown', which fuzzy := 'error' refuses.
	Value raw = tde ? Value("unknown") : Value(LogicalType::VARCHAR);
	Value open(LogicalType::INTEGER), stale(LogicalType::INTEGER);
	if (t.memory_optimized && !tde) {
		// Spec 101 part 2 step B: its rows are the checkpoint's and the tail's committed ones, recovery or not.
		raw = Value("consistent");
		open = Value::INTEGER(0);
		stale = Value::INTEGER(0);
	} else if (tail) {
		const TableFuzziness fuzzy = memo.Of(*tail, BaseUnitsOf(t), pages, records, page_budget, hold);
		raw = Text(pages.Unresolved().empty() ? fuzzy.Status() : "unknown");
		open = Value::INTEGER(static_cast<int32_t>(fuzzy.open_transactions));
		stale = Value::INTEGER(static_cast<int32_t>(fuzzy.stale_transactions));
	}
	if (!recovered.empty()) {
		// Spec 090 under recovery: the table read as RESTORE gives it, or unrecoverable (D7); no open or stale changes.
		row.push_back(Text(recovered));
		row.push_back(Value::INTEGER(0));
		row.push_back(Value::INTEGER(0));
	} else {
		row.push_back(raw);
		row.push_back(open);
		row.push_back(stale);
	}
	// Spec 090 PR 3: the status before recovery beside it, so a recovered table still says whether the tail changed
	// it after its copy (`fuzzy_status` without recovery).
	row.push_back(raw);
	row.push_back(Value::LIST(ColumnStructType(), std::move(columns)));
	row.push_back(Value::LIST(UnitStructType(), std::move(units)));
	row.push_back(PartitioningValue(t));
	vector<Value> partitions;
	for (const auto &p : t.partitions) {
		child_list_t<Value> f;
		f.emplace_back("partition_number", Value::INTEGER(p.partition_number));
		f.emplace_back("rows", p.rows < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(p.rows));
		f.emplace_back("compression", Text(CompressionName(p.compression)));
		f.emplace_back("filegroup", OptionalText(p.filegroup));
		vector<Value> rowgroups;
		for (const auto &g : p.rowgroups) {
			child_list_t<Value> r;
			r.emplace_back("rowgroup_id", Value::INTEGER(g.id));
			r.emplace_back("state", Text(RowgroupStateName(g.state)));
			r.emplace_back("rows", g.rows < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(g.rows));
			rowgroups.push_back(Value::STRUCT(std::move(r)));
		}
		f.emplace_back("rowgroups", Value::LIST(RowgroupStructType(), std::move(rowgroups)));
		partitions.push_back(Value::STRUCT(std::move(f)));
	}
	row.push_back(Value::LIST(PartitionStructType(), std::move(partitions)));
	row.push_back(Value::BOOLEAN(t.memory_optimized));
	row.push_back(Value::BOOLEAN(t.rows_left_out));
	return row;
}

// One schema (sysclsobjs class 50, every one the database has, the system schemas and the roles'
// included, as sys.schemas lists them) with the user tables and views the catalog lists in it.
std::vector<Value> SchemaRow(const CatalogModel &model, const CatalogSchema &s) {
	int32_t tables = 0, views = 0;
	for (const auto &t : model.tables) {
		tables += t.schema_id == s.id;
	}
	for (const auto &v : model.views) {
		views += v.schema_id == s.id;
	}
	return {Value::INTEGER(s.id), Text(s.name), Value::INTEGER(tables), Value::INTEGER(views)};
}

// `off_row_bytes`: the call's off-row definitions so far, within MAX_CALL_OFF_ROW_BYTES in all (as
// mssql_backup_catalog's; review of #549): past it a view's definition is NULL with the reason.
std::vector<Value> ViewRow(const PageStore &store, const CatalogModel &model, const CatalogView &v,
						   uint64_t &off_row_bytes) {
	Value definition(LogicalType::VARCHAR);
	std::string reason = v.reason;
	auto add = [&reason](std::string why) {
		if (why.compare(0, 8, "backup: ") == 0) {
			why = why.substr(8);
		}
		reason = reason.empty() ? why : reason + "; " + why;
	};
	if (!v.is_encrypted && v.definition.state != ModuleDefinition::State::Absent) {
		try {
			const bool off_row = v.definition.state == ModuleDefinition::State::Deferred;
			if (off_row && off_row_bytes >= MAX_CALL_OFF_ROW_BYTES) {
				add("its definition is stored off row, and the call's off-row definitions pass " +
					std::to_string(MAX_CALL_OFF_ROW_BYTES) + " bytes in all");
			} else {
				std::string text = ReadModuleDefinition(store, v.definition, "the definition of view " + v.name);
				if (off_row) {
					off_row_bytes += text.size();
				}
				definition = Value(std::move(text));
			}
		} catch (FileChangedError &) {
			throw;	// not a reason of the view's: the file changed under the listing
		} catch (FormatError &e) {
			add(e.what());
		}
	} else if (!v.is_encrypted) {
		add("the catalog holds no definition of the view");
	}
	std::vector<Value> row;
	row.push_back(Text(v.schema_name));
	row.push_back(Text(v.name));
	row.push_back(Value::INTEGER(v.object_id));
	row.push_back(definition);
	row.push_back(Value::BOOLEAN(v.is_encrypted));
	row.push_back(RecordDatetimeValue(v.created));
	row.push_back(RecordDatetimeValue(v.modified));
	row.push_back(OptionalText(reason));
	const CatalogTable *stored = v.indexed ? model.FindIndexedView(v.schema_name, v.name) : nullptr;
	row.push_back(Value::BOOLEAN(stored != nullptr));
	row.push_back(stored ? Text(ShapeName(stored->shape)) : Value(LogicalType::VARCHAR));
	row.push_back(stored ? OptionalText(CompressionOf(*stored)) : Value(LogicalType::VARCHAR));
	row.push_back(stored && stored->row_count_known ? Value::BIGINT(stored->row_count) : Value(LogicalType::BIGINT));
	row.push_back(stored ? Value::BOOLEAN(stored->decodable) : Value(LogicalType::BOOLEAN));
	row.push_back(stored ? OptionalText(stored->reason) : Value(LogicalType::VARCHAR));
	return row;
}

// mssql_backup_columns (task 16d): one row per column of a user table, its state at a glance (StateOf).
std::vector<Value> ColumnRow(const CatalogTable &t, const CatalogColumn &c, const TypeForms &forms) {
	const ColumnReading reading = ReadingOf(c, forms);
	const ColumnState state = StateOf(t, c, forms);
	const ColumnType d = c.Declared();
	return {Text(t.schema_name), Text(t.name), Value::INTEGER(c.column_id), Text(c.name), Text(c.DuckDBName()),
			Text(SqlTypeText(c)), OptionalText(c.type_schema),
			// The system type underneath, declared (an alias type's base: Name -> nvarchar(50)); NULL for a
			// user-defined CLR type, which has none.
			OptionalText(SqlTypeText(d.system_type_name, d.system_type_name, d.system_type_id, d.max_length,
									 d.precision, d.scale, 0)),
			Value(reading.type.ToString()), Value(state.state), OptionalText(state.reason)};
}

// mssql_backup_indexes (spec 089 PR 1b): one row per index or heap of a table, with D4's pick for the table.
std::vector<Value> IndexRow(const CatalogTable &t, const CatalogIndex &index, const RowKey &key) {
	auto column_of = [&t](int32_t id) -> const CatalogColumn * {
		for (const auto &c : t.columns) {
			if (c.column_id == id) {
				return &c;
			}
		}
		return nullptr;
	};
	auto columns = [&](const std::vector<CatalogIndexColumn> &list, bool keys) {
		vector<Value> out;
		for (const auto &c : list) {
			const CatalogColumn *column = column_of(c.column_id);
			child_list_t<Value> f;
			f.emplace_back("column_id", Value::INTEGER(c.column_id));
			f.emplace_back("name", column ? Value(column->name) : Value(LogicalType::VARCHAR));
			f.emplace_back("duckdb_name", column ? Value(column->DuckDBName()) : Value(LogicalType::VARCHAR));
			if (keys) {
				f.emplace_back("is_descending", Value::BOOLEAN(c.is_descending));
			}
			out.push_back(Value::STRUCT(std::move(f)));
		}
		const LogicalType type = ListType::GetChildType(IndexColumnListType(keys));
		return Value::LIST(type, std::move(out));
	};
	auto why = key.unusable.find(index.index_id);
	return {Text(t.schema_name),
			Text(t.name),
			Value::INTEGER(t.object_id),
			Value::INTEGER(index.index_id),
			index.type == 0 ? Value(LogicalType::VARCHAR) : Value(index.name),
			Value(IndexTypeName(index.type)),
			Value::BOOLEAN(index.is_unique),
			Value::BOOLEAN(index.is_primary_key),
			Value::BOOLEAN(index.is_unique_constraint),
			Value::BOOLEAN(index.has_filter),
			Value::BOOLEAN(index.is_disabled),
			Value::BOOLEAN(index.is_hypothetical),
			columns(index.key_columns, true),
			columns(index.included_columns, false),
			Value::BOOLEAN(key.index_id == index.index_id),
			why == key.unusable.end() ? Value(LogicalType::VARCHAR) : Value(why->second)};
}

enum class Listing : uint8_t { Tables, Views, Schemas, Columns, Indexes };

struct CatalogListBindData : public TableFunctionData {
	vector<std::string> paths;
	vector<std::string> diff;  // task 24
	BackupAt at;			   // task 24b
	Listing listing = Listing::Tables;
	//! mssql_backup_columns' optional schema and table: only that schema's (that table's) columns.
	bool by_schema = false;
	bool by_table = false;
	std::string schema;
	std::string table;
	//! The objects the model is built for (task 16e): the listing's kind, the arguments, and the
	//! names the query's filters ask for (PushdownNames).
	CatalogScope scope;
	//! Spec 093 T8 / T8c: how a kernel's type and a datetime2(7) are listed as read -- an attached name's
	//! geometry_as / datetime2_7_as, else the defaults (datetime2_7_as: the setting).
	TypeForms forms;
	//! Spec 090 PR 2 (D10): the final catalog's objects listed -- the call's recovery :=, else an attached name's.
	bool recovery = false;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<CatalogListBindData>();
		copy->forms = forms;
		copy->recovery = recovery;
		copy->paths = paths;
		copy->diff = diff;
		copy->at = at;
		copy->listing = listing;
		copy->by_schema = by_schema;
		copy->by_table = by_table;
		copy->schema = schema;
		copy->table = table;
		copy->scope = scope;
		return std::move(copy);
	}
	//! A version pinned at bind (an attached name's: `PinAttachedVersion`) must be pinned again by the
	//! next EXECUTE, else a prepared listing keeps the version of its PREPARE, and fails for good once a
	//! refresh drops it (review of #581). Files keep the cache: init opens them anew.
	bool SupportStatementCache() const override {
		return at.key.empty();
	}
	bool Equals(const FunctionData &other_p) const override {
		const auto &other = other_p.Cast<CatalogListBindData>();
		return paths == other.paths && diff == other.diff && at.Same(other.at) && listing == other.listing &&
			   by_schema == other.by_schema && by_table == other.by_table && schema == other.schema &&
			   table == other.table && scope == other.scope && forms == other.forms && recovery == other.recovery;
	}
	bool Wants(const CatalogTable &t) const {
		return (!by_schema || t.schema_name == schema) && (!by_table || t.name == table);
	}
};

struct CatalogListState : public GlobalTableFunctionState {
	std::unique_ptr<OpenedCatalog> catalog;
	std::shared_ptr<const RecoveredBackup> stage;  // spec 090: recovery's, whose catalog `catalog` lists
	//! Under recovery, the copy (RecoveryStatus' JudgeAsCopied, #813): a table one recovery does not cover found in
	//! the call's model of it, its whole model built only for one not found there (renamed or made in the tail).
	CopiedModel copy;
	size_t next = 0;
	size_t next_column = 0;				  // mssql_backup_columns: the next column of table `next`
	uint64_t off_row_bytes = 0;			  // the views' off-row definitions read so far
	const FuzzySummary *fuzzy = nullptr;  // the backup's (its OpenedBackup holds it); none when not read
	bool fuzzy_read = false;
	std::vector<column_t> column_ids;  // the columns asked for (projection pushdown)
	//! mssql_backup_indexes: the listed tables' indexes, read at init (through the recovered stage under recovery),
	//! and the next index of table `next`.
	IndexCatalog indexes;
	size_t next_index = 0;
	RowKey key;	 // D4's pick for table `next`, made at its first index row
	//! mssql_backup_tables: InMemoryUnread, asked at the first memory-optimized table that is decodable but for it,
	//! when decodable or reason is asked for.
	bool wants_decodable = true;
	bool sealed_asked = false;
	std::string in_memory_unread;
	//! mssql_backup_tables: whether a D11 status column is asked for (the log tail read, else not), and whether
	//! fuzzy_status is under recovery (each table recovered, else not: review of #743).
	bool wants_tail = true;
	bool wants_status = true;
	bool wants_counts = true;  // open_transactions / stale_transactions
	//! Spec 090 (row counts): row_count asked for: under recovery each table recovered to count its rows
	//! (RecoveredRowCount), as fuzzy_status recovers it; else a columnstore's delete bitmap read where the catalog does
	//! not say whose its tuples are (LiveDeletedRows).
	bool wants_rows = true;
};

//! mssql_backup_tables' status under recovery (RecoveryStatus), worked out -- each table recovered -- only when what
//! it decides is asked for: fuzzy_status, or open / stale_transactions (0 under a status, D11's counts without one)
//! where the stage alone does not decide whether there is one. Else a placeholder no column shows (review of #743).
std::string ListedStatus(ClientContext &context, CatalogListState &state, const CatalogTable &t) {
	if (!state.stage) {
		return std::string();
	}
	if (state.wants_status || (state.wants_counts && !RecoveryStatusIsSet(*state.stage, t))) {
		// Accelerated database recovery: not known to be what RESTORE gives.
		return StatusUnderDoubt(RecoveryStatus(context, state.catalog->opened, state.stage, t, state.copy),
								state.catalog->recovered_unresolved);
	}
	return "not asked";
}

//! A listing's row into `output`'s row `count`, the columns asked for alone; NULL for a virtual one.
void EmitRow(DataChunk &output, idx_t count, const std::vector<column_t> &column_ids, const std::vector<Value> &row) {
	for (idx_t c = 0; c < column_ids.size(); c++) {
		const column_t id = column_ids[c];
		output.data[c].SetValue(count, id < row.size() ? row[id] : Value());
	}
}

const char *FunctionName(Listing listing) {
	return listing == Listing::Tables	 ? "mssql_backup_tables"
		   : listing == Listing::Views	 ? "mssql_backup_views"
		   : listing == Listing::Columns ? "mssql_backup_columns"
		   : listing == Listing::Indexes ? "mssql_backup_indexes"
										 : "mssql_backup_schemas";
}

//! A name argument of mssql_backup_columns / _indexes (schema, table): a NULL is refused naming it.
std::string NameArgument(const Value &value, const char *function, const char *what) {
	if (value.IsNull()) {
		throw InvalidInputException("%s: the %s is NULL (leave it out to list every %s)", function, what, what);
	}
	return StringValue::Get(value);
}

//! The listing's columns.
std::vector<Column> ListingColumns(Listing listing) {
	return listing == Listing::Tables	 ? TableColumns()
		   : listing == Listing::Views	 ? ViewColumns()
		   : listing == Listing::Columns ? ColumnColumns()
		   : listing == Listing::Indexes ? IndexColumns()
										 : SchemaColumns();
}

//! Whether the listing takes a schema and a table after its path (mssql_backup_columns, mssql_backup_indexes).
constexpr bool TakesNames(Listing listing) {
	return listing == Listing::Columns || listing == Listing::Indexes;
}

template <Listing L>
unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
							  vector<Identifier> &names) {
	auto data = make_uniq<CatalogListBindData>();
	data->listing = L;
	data->paths = PathsOf(input.inputs[0], FunctionName(L));
	data->diff = DiffPathsOf(input.named_parameters, FunctionName(L));
	data->at = BackupAtOf(input.named_parameters, FunctionName(L));
	if (data->paths.size() == 1) {
		// Over an attached backup, the version pinned now by its files (task 24b, owner 2026-11-19).
		PinAttachedVersion(context, data->paths.front(), data->at);
	}
	// As a scan of the same name or files reads them: the ATTACH's forms, else (datetime2_7_as) the setting.
	data->forms =
		TypeFormsOf(TypeFormOptionsOf(context, input.named_parameters, data->paths, FunctionName(L)), FunctionName(L));
	data->recovery = RecoveryParameterOf(context, input.named_parameters,
										 std::vector<std::string>(data->paths.begin(), data->paths.end()));
	data->at.recovery = data->recovery ? 1 : 0;	 // spec 090 C2a: a log version under recovery only
	if (TakesNames(L) && input.inputs.size() > 1) {
		data->by_schema = true;
		data->schema = NameArgument(input.inputs[1], FunctionName(L), "schema");
	}
	if (TakesNames(L) && input.inputs.size() > 2) {
		data->by_table = true;
		data->table = NameArgument(input.inputs[2], FunctionName(L), "table");
	}
	// What the listing describes: a table listing no view, a view listing no table; the arguments.
	data->scope.no_views = L == Listing::Tables || L == Listing::Columns || L == Listing::Indexes;
	data->scope.no_tables = L == Listing::Views;
	if (data->by_schema) {
		data->scope.by_schema = true;
		data->scope.schemas = {data->schema};
	}
	if (data->by_table) {
		data->scope.by_table = true;
		data->scope.tables = {data->table};
	}
	for (const auto &column : ListingColumns(L)) {
		names.emplace_back(column.name);
		return_types.push_back(column.type);
	}
	return std::move(data);
}

//! The names `filter` asks one column for: `c = 'x'`, `c IN ('x', ...)`, or an OR of those on one
//! column, `c` a bare column of the function (its output index into `column`). False for anything else
//! (a function of the column, a collation, another type, a NULL): that filter narrows nothing.
bool NamesOf(const Expression &filter, const LogicalGet &get, idx_t &column, std::set<std::string> &names) {
	auto column_of = [&](const Expression &e, idx_t &out) {
		if (e.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		const idx_t at = e.Cast<BoundColumnRefExpression>().Binding().column_index;
		const auto &ids = get.GetColumnIds();
		if (at >= ids.size() || ids[at].IsVirtualColumn()) {
			return false;
		}
		out = ids[at].GetPrimaryIndex();
		return true;
	};
	auto name_of = [](const Expression &e, std::string &out) {
		if (e.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return false;
		}
		const Value &v = e.Cast<BoundConstantExpression>().GetValue();
		if (v.IsNull() || v.type().id() != LogicalTypeId::VARCHAR) {
			return false;
		}
		out = StringValue::Get(v);
		return true;
	};
	if (filter.GetExpressionType() == ExpressionType::COMPARE_EQUAL &&
		filter.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		const auto &f = filter.Cast<BoundFunctionExpression>();
		const Expression &l = BoundComparisonExpression::Left(f);
		const Expression &r = BoundComparisonExpression::Right(f);
		std::string name;
		if ((column_of(l, column) && name_of(r, name)) || (column_of(r, column) && name_of(l, name))) {
			names.insert(name);
			return true;
		}
		return false;
	}
	if (filter.GetExpressionType() == ExpressionType::COMPARE_IN &&
		filter.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR) {
		const auto &children = filter.Cast<BoundOperatorExpression>().GetChildren();
		if (children.size() < 2 || !column_of(*children[0], column)) {
			return false;
		}
		for (size_t i = 1; i < children.size(); i++) {
			std::string name;
			if (!name_of(*children[i], name)) {
				return false;
			}
			names.insert(name);
		}
		return true;
	}
	if (filter.GetExpressionType() == ExpressionType::CONJUNCTION_OR &&
		filter.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
		bool first = true;
		for (const auto &child : filter.Cast<BoundConjunctionExpression>().GetChildren()) {
			idx_t at = 0;
			if (!NamesOf(*child, get, at, names) || (!first && at != column)) {
				return false;
			}
			column = at;
			first = false;
		}
		return !first;
	}
	return false;
}

//! `set` narrowed to `names` (the filters are ANDed: an intersection).
void Narrow(bool &by, std::set<std::string> &set, const std::set<std::string> &names) {
	if (!by) {
		by = true;
		set = names;
		return;
	}
	std::set<std::string> both;
	for (const auto &n : names) {
		if (set.count(n)) {
			both.insert(n);
		}
	}
	set = std::move(both);
}

//! Task 16e: the query's filters on the listing's name columns narrow the objects the model is built
//! for. Every filter stays in `filters`, so DuckDB still applies it: the scope only decides what is
//! described, never which rows are returned -- a filter misread here costs work, not rows.
template <Listing L>
void PushdownNames(ClientContext &, LogicalGet &get, FunctionData *bind_data_p,
				   vector<unique_ptr<Expression>> &filters) {
	auto &data = bind_data_p->Cast<CatalogListBindData>();
	const auto columns = ListingColumns(L);
	for (const auto &filter : filters) {
		idx_t column = 0;
		std::set<std::string> names;
		if (!NamesOf(*filter, get, column, names) || column >= columns.size()) {
			continue;
		}
		const std::string name = columns[column].name;
		if (name == "schema_name") {
			Narrow(data.scope.by_schema, data.scope.schemas, names);
		} else if (name == "table_name") {
			Narrow(data.scope.by_table, data.scope.tables, names);
		} else if (name == "view_name") {
			Narrow(data.scope.by_view, data.scope.views, names);
		}
	}
}

//! The scope as EXPLAIN shows it (task 16e): what the call describes, so a narrowing can be seen.
InsertionOrderPreservingMap<string> ScopeToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> result;
	if (!input.bind_data) {
		return result;
	}
	const CatalogScope &scope = input.bind_data->Cast<CatalogListBindData>().scope;
	auto names = [](const std::set<std::string> &set) {
		std::string out;
		for (const auto &n : set) {
			out += (out.empty() ? "" : ", ") + n;
		}
		return "{" + out + "}";
	};
	std::string text;
	auto part = [&text](const std::string &p) { text += (text.empty() ? "" : "; ") + p; };
	if (scope.by_schema) {
		part("schemas " + names(scope.schemas));
	}
	if (scope.no_tables) {
		part("no tables");
	} else if (scope.by_table) {
		part("tables " + names(scope.tables));
	}
	if (scope.no_views) {
		part("no views");
	} else if (scope.by_view) {
		part("views " + names(scope.views));
	}
	result["Describes"] = text.empty() ? "every table and view" : text;
	return result;
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
	const auto &data = input.bind_data->Cast<CatalogListBindData>();
	auto state = make_uniq<CatalogListState>();
	try {
		state->catalog =
			OpenBackupCatalog(context, std::vector<std::string>(data.paths.begin(), data.paths.end()), true, data.scope,
							  std::vector<std::string>(data.diff.begin(), data.diff.end()), data.at);
		RequireRecoveryOfLogVersion(*state->catalog, data.recovery, FunctionName(data.listing));
		if (data.recovery) {
			// Spec 090 PR 2 (D10): the final catalog's objects -- a table created in the tail listed, one dropped not.
			// The copy's tables and its model for the call's scope kept first, for a table one recovery does not cover
			// (RecoveryStatus, #813); an unfiltered listing's holds every table -- an attached backup's model is its
			// ATTACH's, cut by its filters --, so the whole model is never built.
			state->copy.Set(state->catalog->pages->store.get(), state->catalog->tables, state->catalog->model,
							data.scope.EveryTable() && !state->catalog->FilteredByAttach());
			state->stage = RecoverCatalog(context, *state->catalog, FunctionName(data.listing));
		}
		if (data.listing == Listing::Indexes) {
			// The listed tables' indexes, the final catalog's under recovery (an index made or dropped in the tail).
			BindFiles bound(state->catalog->Binding());
			std::unordered_set<int32_t> objects;
			for (const auto &t : state->catalog->Model().tables) {
				if (data.Wants(t)) {
					objects.insert(t.object_id);
				}
			}
			state->indexes = state->stage
								 ? ReadIndexCatalog(*state->stage->store, *state->stage->tables, &objects)
								 : ReadIndexCatalog(*state->catalog->pages->store, *state->catalog->tables, &objects);
		}
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", FunctionName(data.listing), e.what());
	}
	state->column_ids = input.column_ids;
	if (data.listing == Listing::Tables) {
		// Only the columns asked for cost what they cost: the D11 status columns the log tail's read, fuzzy_status
		// under recovery each table's recovery (review of #743: a `SELECT table_name` recovered every table).
		const std::vector<Column> columns = TableColumns();
		state->wants_tail = state->wants_status = state->wants_counts = state->wants_rows = state->wants_decodable =
			false;
		for (column_t id : state->column_ids) {
			if (id >= columns.size()) {
				continue;
			}
			const std::string name = columns[id].name;
			state->wants_rows = state->wants_rows || name == "row_count";
			state->wants_decodable = state->wants_decodable || name == "decodable" || name == "reason";
			state->wants_status = state->wants_status || name == "fuzzy_status";
			state->wants_counts = state->wants_counts || name == "open_transactions" || name == "stale_transactions";
			state->wants_tail = state->wants_tail || name == "fuzzy_status" || name == "open_transactions" ||
								name == "stale_transactions" || name == "raw_status";
		}
	} else if (data.listing == Listing::Views) {
		const column_t row_count = ColumnAt(ViewColumns(), "row_count");
		state->wants_rows =
			std::find(state->column_ids.begin(), state->column_ids.end(), row_count) != state->column_ids.end();
	}
	return std::move(state);
}

//! The backup's log tail (D11, stage 5), read at the first table row, inside the statement's binding; none
//! when it cannot be read (TailOrWarn: the status columns NULL).
const FuzzySummary *Fuzzy(ClientContext &context, const CatalogListBindData &data, CatalogListState &state) {
	if (!state.fuzzy_read) {
		// Spec 090 C2a: a log version has no copy of its own time for D11's status to judge (its last log backup's
		// records against its base's pages say nothing): raw_status NULL, its status recovery's.
		state.fuzzy = state.catalog->opened.backup->IsLogVersion()
						  ? nullptr
						  : TailOrWarn(context, state.catalog->opened, FunctionName(data.listing));
		state.fuzzy_read = true;
	}
	return state.fuzzy;
}

void ExecuteListing(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	const auto &data = input.bind_data->Cast<CatalogListBindData>();
	auto &state = input.global_state->Cast<CatalogListState>();
	BindFiles bound(state.catalog->Binding());	// a view's off-row definition is read here
	const CatalogModel &model = state.catalog->Model();
	if (data.listing == Listing::Indexes) {
		idx_t count = 0;
		while (state.next < model.tables.size() && count < STANDARD_VECTOR_SIZE) {
			const CatalogTable &t = model.tables[state.next];
			const auto &indexes = state.indexes.Of(t.object_id);
			if (!data.Wants(t) || state.next_index >= indexes.size()) {
				state.next++;
				state.next_index = 0;
				continue;
			}
			if (state.next_index == 0) {
				// D4's pick, the table's indexes judged together, once per table (a doubted table's not judged).
				auto doubt = state.indexes.doubtful.find(t.object_id);
				state.key =
					PickRowKey(t, indexes, doubt == state.indexes.doubtful.end() ? std::string() : doubt->second);
			}
			EmitRow(output, count, state.column_ids, IndexRow(t, indexes[state.next_index], state.key));
			state.next_index++;
			count++;
		}
		output.SetChildCardinality(count);
		return;
	}
	if (data.listing == Listing::Columns) {
		idx_t count = 0;
		while (state.next < model.tables.size() && count < STANDARD_VECTOR_SIZE) {
			const CatalogTable &t = model.tables[state.next];
			if (!data.Wants(t) || state.next_column >= t.columns.size()) {
				state.next++;
				state.next_column = 0;
				continue;
			}
			EmitRow(output, count, state.column_ids, ColumnRow(t, t.columns[state.next_column], data.forms));
			state.next_column++;
			count++;
		}
		output.SetChildCardinality(count);
		return;
	}
	// D11's status read only for a status column (review of #743), at the first table row (not for a listing of
	// none), its units' records through the tail's map, what judging them holds reserved as it grows.
	const FuzzySummary *tail = nullptr;
	UnitRecords records;
	const uint64_t page_budget = OpenedBackup::ShowingPageBudget(context);
	ReservedBytes memory(BufferManager::GetBufferManager(context),
						 std::string(FunctionName(data.listing)) + ": a table's fuzzy status");
	const auto hold = OpenedBackup::ShowingHold(context, memory);
	const size_t total = data.listing == Listing::Tables  ? model.tables.size()
						 : data.listing == Listing::Views ? model.views.size()
														  : model.schemas.size();
	idx_t count = 0;
	bool prefetched = false;
	while (state.next < total && count < STANDARD_VECTOR_SIZE) {
		if (data.listing == Listing::Tables && state.wants_tail && !tail) {
			tail = Fuzzy(context, data, state);
			if (tail && !records) {
				records = state.catalog->opened.backup->UnitRecordsOf(context);
			}
		}
		if (tail && !prefetched) {
			// The chunk's tables' units worked out together, their tail records read once (review of #748: one
			// table's at a time, a block holding twenty tables' records was read twenty times). A second read that
			// fails on what it reads is the tail's failure: said, the status NULL (it ended the listing). A file that
			// changed under the listing is an error (review of #755).
			prefetched = true;
			std::vector<uint64_t> units;
			for (size_t i = state.next; i < total && i < state.next + STANDARD_VECTOR_SIZE; i++) {
				const auto table_units = BaseUnitsOf(model.tables[i]);
				units.insert(units.end(), table_units.begin(), table_units.end());
			}
			try {
				state.catalog->opened.backup->Fuzziness().Prefetch(*tail, units, *state.catalog->pages->store, records,
																   page_budget, hold);
			} catch (FileChangedError &e) {
				// The listing's rows are not given from a file that changed under it (review of #755).
				throw InvalidInputException("%s: %s", FunctionName(data.listing), e.what());
			} catch (FormatError &e) {
				DUCKDB_LOG_WARNING(context, "%s: the backup's log tail is not read, its fuzzy status unknown: %s",
								   FunctionName(data.listing), e.what());
				tail = state.fuzzy = nullptr;
			}
		}
		if (data.listing == Listing::Tables && state.wants_decodable && !state.sealed_asked &&
			model.tables[state.next].memory_optimized && model.tables[state.next].decodable) {
			try {
				state.in_memory_unread = InMemoryUnread(context, state.catalog->opened);
			} catch (FileChangedError &e) {
				throw InvalidInputException("%s: %s", FunctionName(data.listing), e.what());
			}
			state.sealed_asked = true;
		}
		std::string unread;
		if (state.sealed_asked && model.tables[state.next].memory_optimized && model.tables[state.next].decodable) {
			unread = !state.in_memory_unread.empty()
						 ? state.in_memory_unread
						 : state.catalog->opened.backup->InMemoryKeyless(model.tables[state.next].object_id);
		}
		std::vector<Value> row =
			data.listing == Listing::Tables ? TableRow(model.tables[state.next], tail, *state.catalog->pages->store,
													   state.catalog->opened.backup->Fuzziness(), records, page_budget,
													   hold, data.forms, state.catalog->opened.backup->Headers().Tde(),
													   ListedStatus(context, state, model.tables[state.next]), unread)
			: data.listing == Listing::Views
				// Under recovery a view's definition is the final catalog's, read through the recovered pages.
				? ViewRow(state.stage ? *state.stage->store : *state.catalog->pages->store, model,
						  model.views[state.next], state.off_row_bytes)
				: SchemaRow(model, model.schemas[state.next]);
		if (data.listing == Listing::Tables && state.wants_rows) {
			// Spec 090 (row counts): under recovery a recovered table's rows as RESTORE counts them; without it the
			// catalog's, but a clustered columnstore's whose delete bitmap has to be read for them.
			static const idx_t ROW_COUNT = ColumnAt(TableColumns(), "row_count");
			int64_t rows = 0;
			bool exact = true;
			const CatalogTable &t = model.tables[state.next];
			try {
				const VersionedCount versioned =
					ROW_COUNT < row.size() && !t.memory_optimized
						? CountVersioned(context, state.catalog->opened, state.stage, *state.catalog->pages->store,
										 *state.catalog->tables, t, rows)
						: VersionedCount::Catalog;
				if (versioned != VersionedCount::Catalog) {
					row[ROW_COUNT] =
						versioned == VersionedCount::Counted ? Value::BIGINT(rows) : Value(LogicalType::BIGINT);
				} else if (ROW_COUNT < row.size() && state.stage) {
					if (RecoveredRowCount(context, state.catalog->opened, state.stage, t, rows, exact)) {
						row[ROW_COUNT] = exact ? Value::BIGINT(rows) : Value(LogicalType::BIGINT);
					} else if (t.row_count_known && !t.row_count_exact &&
							   LiveDeletedRowsUnderRecovery(context, state.catalog->opened, state.stage, t, rows) &&
							   rows <= t.row_count) {
						row[ROW_COUNT] = Value::BIGINT(t.row_count - rows);
					}
				} else if (ROW_COUNT < row.size() && t.row_count_known && !t.row_count_exact &&
						   LiveDeletedRows(*state.catalog->pages->store, *state.catalog->tables, t, rows) &&
						   rows <= t.row_count) {
					row[ROW_COUNT] = Value::BIGINT(t.row_count - rows);
				}
			} catch (FileChangedError &e) {
				throw InvalidInputException("%s: %s", FunctionName(data.listing), e.what());
			} catch (FormatError &e) {
				// A page the count needs cannot be read: no count. (The table's status, when asked for, reads it too
				// and throws, above.)
				DUCKDB_LOG_WARNING(context, "%s: the rows of %s.%s are not counted: %s", FunctionName(data.listing),
								   t.schema_name, t.name, e.what());
				row[ROW_COUNT] = Value(LogicalType::BIGINT);
			}
		} else if (data.listing == Listing::Views && state.wants_rows) {
			// An indexed view's rows are kept as a table's are: aborted transactions' among them.
			const CatalogView &v = model.views[state.next];
			const CatalogTable *stored = v.indexed ? model.FindIndexedView(v.schema_name, v.name) : nullptr;
			static const idx_t VIEW_ROW_COUNT = ColumnAt(ViewColumns(), "row_count");
			int64_t rows = 0;
			try {
				// Its index is always clustered rowstore, so a count of its own (Counted, a columnstore's) never comes.
				if (stored && CountVersioned(context, state.catalog->opened, state.stage, *state.catalog->pages->store,
											 *state.catalog->tables, *stored, rows) == VersionedCount::Unknown) {
					row[VIEW_ROW_COUNT] = Value(LogicalType::BIGINT);
				}
			} catch (FileChangedError &e) {
				throw InvalidInputException("%s: %s", FunctionName(data.listing), e.what());
			} catch (FormatError &e) {
				// As a table's: a page its recovery needs cannot be read.
				DUCKDB_LOG_WARNING(context, "%s: the rows of %s.%s are not counted: %s", FunctionName(data.listing),
								   v.schema_name, v.name, e.what());
				row[VIEW_ROW_COUNT] = Value(LogicalType::BIGINT);
			}
		}
		EmitRow(output, count, state.column_ids, row);
		state.next++;
		count++;
	}
	output.SetChildCardinality(count);
}

void Execute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	try {
		ExecuteListing(context, input, output);
	} catch (FormatError &e) {
		// A read that fails while the rows are made -- a view's definition from a file that changed under the listing,
		// a table's recovery status -- named with the function, as Init's are; it left as DuckDB's "Invalid Error"
		// with no name (review of #755's fix).
		throw InvalidInputException("%s: %s", FunctionName(input.bind_data->Cast<CatalogListBindData>().listing),
									e.what());
	}
}

template <Listing L>
void Register(ExtensionLoader &loader, const char *description, std::vector<std::string> examples) {
	TableFunctionSet set(FunctionName(L));
	const vector<LogicalType> arguments{LogicalType(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR)};
	auto add = [&](vector<LogicalType> args) {
		TableFunction f(FunctionName(L), std::move(args), Execute, Bind<L>, Init);
		AddDiffParameter(f);
		AddVersionParameters(f);
		AddRecoveryParameter(f);
		f.pushdown_complex_filter = PushdownNames<L>;
		f.projection_pushdown = true;  // mssql_backup_tables: the status columns cost the tail's read and recovery
		f.to_string = ScopeToString;
		set.AddFunction(std::move(f));
	};
	for (const auto &argument : arguments) {
		add({argument});
		if (TakesNames(L)) {
			// (path, schema) and (path, schema, table).
			add({argument, LogicalType::VARCHAR});
			add({argument, LogicalType::VARCHAR, LogicalType::VARCHAR});
		}
	}
	mssql::RegisterDocumentedFunction(loader, std::move(set), {{}, description, std::move(examples), {"backup"}});
}

}  // namespace

void RegisterBackupTablesFunctions(ExtensionLoader &loader) {
	Register<Listing::Tables>(
		loader,
		"Lists the user tables in a SQL Server full backup (.bak), read from the file alone: schema, name, "
		"shape (heap / clustered / columnstore), compression, partitions, rows, dates, whether the reader can "
		"scan it (and why not), and per table its columns (SQL Server types, the DuckDB types TYPE mssql reads them "
		"as with native types off, collations, flags) and "
		"allocation units. The path is one file, a glob, or a list: every family (stripe) of one media set. "
		"Under recovery := true (spec 090) the catalog as RESTORE ... WITH RECOVERY gives it -- a table created in the "
		"backup's log tail listed, one dropped not --, fuzzy_status recovered or unrecoverable.",
		{"SELECT schema_name, table_name, row_count FROM mssql_backup_tables('/backups/sales_full.bak')",
		 "SELECT table_name, fuzzy_status FROM mssql_backup_tables('/backups/sales_full.bak', recovery := true)",
		 "SELECT c.name, c.sql_type, c.duckdb_type FROM (SELECT unnest(columns) AS c FROM "
		 "mssql_backup_tables('/backups/sales_full.bak') WHERE table_name = 'orders')"});
	Register<Listing::Views>(
		loader,
		"Lists the views in a SQL Server full backup (.bak), with their T-SQL definitions as stored (NULL for "
		"a view created WITH ENCRYPTION, which the reader does not de-obfuscate), read from the file alone.",
		{"SELECT schema_name, view_name, definition FROM mssql_backup_views('/backups/sales_full.bak')"});
	Register<Listing::Columns>(
		loader,
		"Lists every column of the user tables in a SQL Server full backup (.bak), one row each, with its state at "
		"a glance (sql_type as declared, an alias type by its name, system_type the type underneath): converted (read "
		"as duckdb_type), stored_bytes (read as its stored bytes until its type's "
		"conversion comes), not_stored (a "
		"computed column not persisted, a column set), and why. Optionally "
		"one schema's or one table's (names as stored). The path is one file, a glob, or a list: every family of "
		"one media set.",
		{"SELECT table_name, column_name, state, reason FROM mssql_backup_columns('/backups/sales_full.bak') "
		 "WHERE state <> 'converted'",
		 "SELECT column_name, sql_type, duckdb_type FROM mssql_backup_columns('/backups/sales_full.bak', 'sales', "
		 "'orders')"});
	Register<Listing::Indexes>(
		loader,
		"Lists the indexes of every table in a SQL Server backup (.bak), the system and internal ones too, one row "
		"each, as sys.indexes and sys.index_columns give them (a heap's row included): type, unique, primary key, "
		"unique constraint, filtered, disabled, hypothetical, the key columns with their direction, the included "
		"columns -- read from sysidxstats and sysiscols: the copy's, which a backup taken under DDL can hold stale "
		"(mssql_backup_tables' fuzzy_status of them says so), or the final catalog's under recovery := true, the "
		"reliable form. is_row_key marks the index whose key spec 089 D4 matches the table's rows by in an import "
		"built at this version (a unique clustered index, else the primary key, else a unique index; every key "
		"column NOT NULL and read one to one); row_key_reason says why a unique index cannot be it. Optionally one "
		"schema's or one table's. The path is one file, a glob, or a list: every family of one media set.",
		{"SELECT table_name, index_name, type, key_columns FROM mssql_backup_indexes('/backups/sales_full.bak')",
		 "SELECT table_name, index_name FROM mssql_backup_indexes('/backups/sales_full.bak') WHERE is_row_key",
		 "SELECT index_name, is_unique, row_key_reason FROM mssql_backup_indexes('/backups/sales_full.bak', 'sales', "
		 "'orders')"});
	Register<Listing::Schemas>(
		loader,
		"Lists the schemas of the database in a SQL Server full backup (.bak), as sys.schemas does (the system "
		"schemas and the roles' included), with the user tables and views in each, read from the file alone.",
		{"SELECT schema_name, table_count, view_count FROM mssql_backup_schemas('/backups/sales_full.bak')"});
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
