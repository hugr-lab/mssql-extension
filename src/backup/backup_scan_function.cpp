//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_scan_function.cpp
//
// Spec 085 PR 2d, task 16: mssql_backup_scan(path, schema, table). The table's columns as ReadingOf
// reads them (D6's types; a type still to be converted as its stored bytes; a computed column that is
// not persisted is not a column of the scan, having no stored value), plus the virtual _mssql_page,
// _mssql_rid and _mssql_page_lsn (D8). Projection pushdown; no filter pushdown (§ SQL surface).
// Cardinality from the catalog's row count. Parallel over units (PR 2e, task 16b, § Scan): each
// partition's in-row allocation unit lists its pages through its IAM chain (DQ-40), when its first unit
// is claimed; the list, in page order (file, then page), is cut into units of UNIT_PAGES pages (more
// for few rows a page), and a task claims one unit at a time. A chunk holds one unit's rows and
// carries the unit's place in that order as its batch index, so DuckDB can keep
// the single-threaded order (partition, then page) where order is preserved. `max_threads` bounds the
// tasks (D17; DuckDB's `threads` by default, a value above it clamped to it with a WARNING). The backup
// is opened at bind -- the columns are the file's -- and every EXECUTE binds again. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_scan_function.hpp"
#include "backup/backup_iam.hpp"
#include "backup/backup_pass_search.hpp"
#include "backup/backup_scan_internal.hpp"
#include "backup/backup_versions.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/callback_async_task.hpp"
#include "duckdb/parallel/scan_read_ahead.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include "backup/backup_changes_function.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_hash.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_reservation.hpp"
#include "backup/backup_schema_changes.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_rowgroup.hpp"
#include "codec/clr/ssclrt_wkb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/radix_partitioning.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/types/column/partitioned_column_data.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "mssql_function_docs.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

const char *const FUNCTION = "mssql_backup_scan";
//! The scan of a table of schema sys, under the name a catalog mirror calls it by.
const char *const CATALOG_FUNCTION = "mssql_backup_catalog";

const column_t PAGE_COLUMN = VIRTUAL_COLUMN_START;
const column_t RID_COLUMN = VIRTUAL_COLUMN_START + 1;
const column_t PAGE_LSN_COLUMN = VIRTUAL_COLUMN_START + 2;
//! PR 3 (task 20, DQ-46): the row's values stored off row and their trees (backup_lob_map), NULL when
//! it has none.
const column_t LOB_COLUMN = VIRTUAL_COLUMN_START + 3;
//! The columns the scan cannot read (no stored value: a computed one not persisted, a column set) are
//! virtual from here on: `SELECT *` leaves them out, and naming one refuses the query by name, with
//! its reason (owner, review of #552).
const column_t UNREAD_COLUMN_START = VIRTUAL_COLUMN_START + 16;

//! The scan's model: the one table, or view of the name (task 16e: the bind described every table of
//! the database for it; 16f: an indexed view's rows are read as a table's).
CatalogScope TableScope(const std::string &schema, const std::string &table) {
	CatalogScope scope;
	scope.by_schema = true;
	scope.schemas = {schema};
	scope.by_table = true;
	scope.tables = {table};
	scope.by_view = true;
	scope.views = {table};
	return scope;
}

// Spec 090 restore mode, decided at bind: recovered when every base unit of the table is (D7: one recovery could not
// make exact makes it unrecoverable) or is guarded with no record in the tail (KeepsFromRecovery: exact as copied, spec
// 090 PR 4); one recovery does not cover -- a guarded unit the tail changed, an internal table's -- is read as copied,
// D11's status deciding (the guards apply "with tail records"). A table not recovered is bound against the copy's
// catalog, its schema as copied: the final catalog's description of a table whose rows recovery did not redo would
// misread the copy's records (an ALTER in the tail).
void BindCoverage(ClientContext &context, ScanBindData &data, const BootstrapTables *copy_tables,
				  const std::shared_ptr<const CatalogModel> &copy_model) {
	{
		// Spec 090 D11: the table recovered alone, now -- its units' records through the tail's log map.
		BindFiles bound(data.catalog->Binding());
		if (!data.entry->memory_optimized) {
			data.table_recovery = StatementRecoveredTable(context, data.catalog->opened, data.stage, *data.entry);
		}
	}
	const RecoveryCoverage coverage = CoverageOf(*data.stage, data.table_recovery.get(), *data.entry);
	if (coverage.Covered()) {
		return;
	}
	data.unrecoverable = coverage.unrecoverable;
	data.not_recovered = coverage.not_recovered;
	if (data.catalog->opened.backup->IsLogVersion()) {
		// Spec 090 C2a (owner, 2026-12-18): a log version's copy is its base's, another time's -- refused by name under
		// any fuzzy, never read as copied.
		throw InvalidInputException(
			"%s: %s.%s is not recovered in this log version (%s): its pages as copied are its base's, of another time",
			data.function.c_str(), data.schema, data.table,
			data.unrecoverable.empty() ? data.not_recovered : data.unrecoverable);
	}
	std::shared_ptr<const CatalogModel> searched = copy_model;
	const CatalogTable *copied = FindByObject(*searched, data.entry->object_id);
	if (!copied) {
		// The copy's model was built for the name the call gave (TableScope) or an ATTACH's filters: a table renamed
		// in the tail has another name there. Its whole model searched by object id (review of PR 2).
		BindFiles bound(data.catalog->Binding());
		auto whole = std::make_shared<CatalogModel>();
		try {
			*whole = BuildCatalogModel(
				*data.catalog->pages->store, *copy_tables,
				[](const SqlVariant &v, const std::string &what) { (void)SqlVariantValue(v, what); }, CatalogScope());
		} catch (FormatError &e) {
			throw InvalidInputException("%s: %s.%s: %s", data.function.c_str(), data.schema, data.table, e.what());
		}
		searched = std::move(whole);
		copied = FindByObject(*searched, data.entry->object_id);
	}
	if (!copied) {
		throw InvalidInputException(
			"%s: %s.%s was made in the backup's log tail, and recovery does not recover it (%s): "
			"the backup's copy holds none of it",
			data.function.c_str(), data.schema, data.table,
			data.unrecoverable.empty() ? data.not_recovered : data.unrecoverable);
	}
	// The tail changed how the table is described and recovery does not cover its rows: read as copied it is not what
	// RESTORE gives, whatever D11 says of its rows (review of PR 2). A small table's TRUNCATE keeps its units and
	// columns: D11's status decides, as in PR 1 (review of #738). The change listing's status says the same (#811).
	RecoveryCoverage judged = coverage;
	JudgeAsCopied(judged, copied, *data.entry);
	data.unrecoverable = judged.unrecoverable;
	data.not_recovered = judged.not_recovered;
	data.catalog->tables = copy_tables;
	data.catalog->model = searched;
	data.entry = copied;
}

// The backup on `paths` opened and `schema`.`table` found; its columns into `data`.
void BindTable(ClientContext &context, ScanBindData &data, vector<Identifier> *names) {
	if (data.attached) {
		// An attached backup's table (bk.dbo.t): read under its ATTACH's layout, unless the setting turned strict
		// since (spec 097 D2); named as its catalog is now (a rename since).
		RequireAttachedLayout(
			context, *data.attached,
			data.table_entry ? data.table_entry->ParentCatalog().GetName().GetIdentifierName() : data.attached->name,
			data.at);
	}
	try {
		data.catalog = std::shared_ptr<OpenedCatalog>(
			data.attached ? OpenAttachedCatalog(context, *data.attached, data.at.validate_cache, data.fuzzy).release()
						  : OpenBackupCatalog(context, std::vector<std::string>(data.paths.begin(), data.paths.end()),
											  true, TableScope(data.schema, data.table),
											  std::vector<std::string>(data.diff.begin(), data.diff.end()), data.at,
											  LogSteps(), data.fuzzy)
								.release());
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", data.function.c_str(), e.what());
	}
	RequireRecoveryOfLogVersion(*data.catalog, data.recovery, data.function);
	// The copy's catalog, which a table recovery does not cover is bound against.
	const BootstrapTables *copy_tables = data.catalog->tables;
	const std::shared_ptr<const CatalogModel> copy_model = data.catalog->model;
	if (data.recovery) {
		// Spec 090 PR 2 (D10): the table as RESTORE gives it, so in the final catalog's terms -- recovered now, at bind
		// (once per opened backup, owner 2026-12-03), so a DESCRIBE gives the columns it has at LastLSN, a table
		// created in the tail is found and one dropped is not.
		try {
			data.stage = RecoverCatalog(context, *data.catalog, data.function);
		} catch (FormatError &e) {
			throw InvalidInputException("%s: %s.%s: %s", data.function.c_str(), data.schema, data.table, e.what());
		}
	}
	data.entry = data.catalog->Model().FindTable(data.schema, data.table);
	if (!data.entry) {
		// An indexed view's clustered index, read as a clustered table's (task 16f); a view without one
		// stores no rows.
		data.entry = data.catalog->Model().FindIndexedView(data.schema, data.table);
	}
	if (data.recovery && data.entry) {
		try {
			BindCoverage(context, data, copy_tables, copy_model);
		} catch (FormatError &e) {
			throw InvalidInputException("%s: %s.%s: %s", data.function.c_str(), data.schema, data.table, e.what());
		}
	}
	if (!data.entry && data.catalog->Model().FindView(data.schema, data.table)) {
		throw InvalidInputException(
			"%s: %s.%s is a view that stores no rows: only an indexed view's (a unique "
			"clustered index on it) are read (mssql_backup_views says which)",
			data.function.c_str(), data.schema, data.table);
	}
	if (!data.entry) {
		auto attached = data.attached ? data.attached : FindAttachedBackup(context, data.paths.front(), data.at);
		if (attached && data.paths.size() == 1) {
			throw InvalidInputException(
				"%s: the backup attached as %s has no table or indexed view %s.%s that its filters keep "
				"(schema_filter / table_filter, schema_exclude / table_exclude; mssql_backup_tables('%s') and "
				"mssql_backup_views('%s') list them)",
				data.function.c_str(), attached->name, data.schema, data.table, attached->name, attached->name);
		}
		throw InvalidInputException(
			"%s: the backup has no table or indexed view %s.%s (mssql_backup_tables and "
			"mssql_backup_views list them)",
			data.function.c_str(), data.schema, data.table);
	}
	if (!data.entry->decodable) {
		throw InvalidInputException("%s: %s.%s is not read: %s", data.function.c_str(), data.schema, data.table,
									data.entry->reason);
	}
	if (data.entry->memory_optimized && data.catalog->opened.backup->IsLogVersion()) {
		throw InvalidInputException("%s: %s.%s is not read in a log version: %s", data.function.c_str(), data.schema,
									data.table, IN_MEMORY_LOG_VERSION);
	}
	ScanColumns columns = ScanColumnsOf(*data.entry, data.Forms());
	data.column_ids = std::move(columns.column_ids);
	data.types = std::move(columns.types);
	data.names = std::move(columns.names);
	data.unread = std::move(columns.unread);
	if (names) {
		for (const auto &n : data.names) {
			names->emplace_back(n);
		}
	}
}

//! The scan of table `table` of schema `schema` of the backup on `paths` (a path, a list, an attached name),
//! with the call's named parameters: mssql_backup_scan's, and mssql_backup_catalog's (schema sys).
unique_ptr<FunctionData> BindScan(ClientContext &context, const char *function, const Value &paths, const Value &schema,
								  const Value &table, TableFunctionBindInput &input, vector<LogicalType> &return_types,
								  vector<Identifier> &names) {
	auto data = make_uniq<ScanBindData>();
	data->function = function;
	data->paths = PathsOf(paths, function);
	data->diff = DiffPathsOf(input.named_parameters, function);
	data->at = BackupAtOf(input.named_parameters, function);
	if (data->paths.size() == 1) {
		// Over an attached backup, the version pinned now by its files (task 24b, owner 2026-11-19).
		PinAttachedVersion(context, data->paths.front(), data->at);
	}
	// Spec 097 D2: the layout serialized with the plan is the one bound (review of PR 1: not the setting where it is
	// deserialized).
	ResolveLayout(context, data->paths, data->at);
	if (schema.IsNull() || table.IsNull()) {
		throw InvalidInputException("%s: the schema and the table must not be NULL", function);
	}
	data->schema = schema.ToString();
	data->table = table.ToString();
	data->fuzzy = FuzzyParameterOf(input.named_parameters, function);
	if (data->fuzzy.empty() && data->paths.size() == 1) {
		// Over an attached name, the ATTACH's fuzzy option before the setting, as its tables' scans take it.
		data->fuzzy = AttachedFuzzy(context, data->paths.front());
	}
	// Spec 093 T8 / T8c: the call's geometry_as and datetime2_7_as, else the ATTACH's, else (datetime2_7_as)
	// the setting; checked now.
	data->form_options = TypeFormOptionsOf(context, input.named_parameters, data->paths, function);
	data->Forms();
	// Spec 090: the call's recovery :=, else (over an attached name) the ATTACH's.
	auto recovery = input.named_parameters.find("recovery");
	if (recovery != input.named_parameters.end() && !recovery->second.IsNull()) {
		data->recovery = recovery->second.GetValue<bool>();
	} else if (data->paths.size() == 1) {
		data->recovery = AttachedRecovery(context, data->paths.front());
	}
	data->at.recovery = data->recovery ? 1 : 0;	 // spec 090 C2a: a log version under recovery only
	for (const auto &kv : input.named_parameters) {
		if (kv.first == "max_threads" && !kv.second.IsNull()) {
			if (kv.second.GetValue<int64_t>() < 1) {
				throw InvalidInputException("%s: max_threads must be at least 1, not %s", function,
											kv.second.ToString());
			}
			data->max_threads = static_cast<idx_t>(kv.second.GetValue<int64_t>());
			const idx_t threads = static_cast<idx_t>(context.db->NumberOfThreads());
			if (data->max_threads > threads) {
				DUCKDB_LOG_WARNING(context, "%s: max_threads %llu is above DuckDB's threads (%llu): clamped to it",
								   function, static_cast<unsigned long long>(data->max_threads),
								   static_cast<unsigned long long>(threads));
			}
		}
	}
	for (const auto &kv : input.named_parameters) {
		if (kv.first == "max_memory" && !kv.second.IsNull()) {
			// DuckDB's own syntax ('2GB', '512MiB'), or bytes as a bare number; an unlimited one ('-1',
			// 'none', any case) is DuckDB's limit. Any other '-...' is refused, not read as unlimited.
			const std::string given = StringUtil::Lower(StringUtil::Replace(kv.second.ToString(), " ", ""));
			optional_idx bytes;
			bool parsed = !given.empty() && (given[0] != '-' || given == "-1");
			if (parsed && given.size() <= 19 &&
				std::all_of(given.begin(), given.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) {
				bytes = optional_idx(std::stoull(given));  // 19 digits fit in 64 bits
			} else if (parsed) {
				try {
					bytes = DBConfig::ParseMemoryLimit(given);
				} catch (std::exception &) {
					parsed = false;
				}
			}
			if (!parsed) {
				throw InvalidInputException("%s: max_memory '%s' is not a size (as memory_limit takes, e.g. '2GB')",
											function, kv.second.ToString());
			}
			if (bytes.IsValid() && bytes.GetIndex() == 0) {
				throw InvalidInputException("%s: max_memory must be more than 0", function);
			}
			data->max_memory = bytes.IsValid() ? bytes.GetIndex() : 0;
			// Spec 099 DQ-5: the sizes the scan picks are clamped to the statement's operator budget (memory_limit, or
			// operator_memory_limit within it); D17's gate, what one reservation may take, stays on memory_limit (D11),
			// and the warning says which (review of #790: it said "clamped" of both).
			const idx_t limit = mssql::OperatorBudget(context);
			if (data->max_memory > limit) {
				const idx_t gate =
					MinValue<idx_t>(data->max_memory, BufferManager::GetBufferManager(context).GetMaxMemory());
				DUCKDB_LOG_WARNING(
					context,
					"%s: max_memory %s is above DuckDB's memory_limit or operator_memory_limit (%s): the "
					"scan's sizes are clamped to it; its reservations stay within %s (memory_limit's)",
					function, StringUtil::BytesToHumanReadableString(data->max_memory),
					StringUtil::BytesToHumanReadableString(limit), StringUtil::BytesToHumanReadableString(gate));
			}
		}
	}
	{
		// Under max_threads := 1 the open's reads one after another too (its rank checks, its catalog's warm-up and
		// extent windows), as the scan's and its columnstore metadata's are (the review of #719).
		SerialSideBySide serial(data->max_threads == 1);
		BindTable(context, *data, &names);
	}
	return_types = data->types;
	return std::move(data);
}

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
							  vector<Identifier> &names) {
	return BindScan(context, FUNCTION, input.inputs[0], input.inputs[1], input.inputs[2], input, return_types, names);
}

//! mssql_backup_catalog(path, base_table): the table of schema sys, read by the scan as any table (owner,
//! 2026-11-22: one reader for every table; a system base table, an internal one). An MS-shipped table of another
//! schema (cdc.*) is mssql_backup_scan's, with its schema.
unique_ptr<FunctionData> CatalogBind(ClientContext &context, TableFunctionBindInput &input,
									 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return BindScan(context, CATALOG_FUNCTION, input.inputs[0], Value("sys"), input.inputs[1], input, return_types,
					names);
}

void Serialize(Serializer &serializer, const optional_ptr<FunctionData> bind_data_p, const BoundTableFunction &) {
	const auto &data = bind_data_p->Cast<ScanBindData>();
	serializer.WriteProperty(100, "paths", data.paths);
	serializer.WriteProperty(101, "schema", data.schema);
	serializer.WriteProperty(102, "table", data.table);
	serializer.WriteProperty(103, "types", data.types);
	serializer.WriteProperty(104, "names", data.names);
	vector<std::string> unread;
	for (const auto &u : data.unread) {
		unread.push_back(u.name);
	}
	serializer.WriteProperty(105, "unread", unread);
	serializer.WritePropertyWithDefault<idx_t>(106, "max_threads", data.max_threads, 0);
	serializer.WritePropertyWithDefault<idx_t>(107, "max_memory", data.max_memory, 0);
	serializer.WritePropertyWithDefault<vector<std::string>>(108, "diff", data.diff);
	serializer.WritePropertyWithDefault<std::string>(109, "at_unit", data.at.unit);
	serializer.WritePropertyWithDefault<Value>(110, "at_value", data.at.value, Value());
	serializer.WritePropertyWithDefault<std::string>(111, "at_key", data.at.key);
	serializer.WritePropertyWithDefault<std::string>(112, "fuzzy", data.fuzzy);
	serializer.WritePropertyWithDefault<std::string>(113, "function", data.function, FUNCTION);
	serializer.WritePropertyWithDefault<std::string>(114, "geometry_as", data.form_options.geometry_as);
	serializer.WritePropertyWithDefault<std::string>(115, "datetime2_7_as", data.form_options.datetime2_7_as);
	serializer.WritePropertyWithDefault<std::string>(116, "json_as", data.form_options.json_as);
	serializer.WritePropertyWithDefault<int8_t>(117, "strict_layout", data.at.strict_layout, int8_t(-1));
	serializer.WritePropertyWithDefault<bool>(118, "recovery", data.recovery, false);
	serializer.WritePropertyWithDefault<int8_t>(119, "at_recovery", data.at.recovery, int8_t(-1));
	serializer.WritePropertyWithDefault<uint32_t>(120, "position", data.at.position, 1);
	serializer.WritePropertyWithDefault<uint32_t>(121, "diff_position", data.at.diff_position, 1);
	// Whether the call named them: a plan deserialized must not say "with no position := its first is read" over a
	// call that named one (review of the rebase onto C2a).
	serializer.WritePropertyWithDefault<bool>(122, "position_given", data.at.position_given, false);
	serializer.WritePropertyWithDefault<bool>(123, "diff_position_given", data.at.diff_position_given, false);
	serializer.WritePropertyWithDefault<int8_t>(124, "validate_external_file_cache", data.at.validate_cache,
												int8_t(-1));
}

unique_ptr<FunctionData> Deserialize(Deserializer &deserializer, BoundTableFunction &) {
	auto data = make_uniq<ScanBindData>();
	data->paths = deserializer.ReadProperty<vector<std::string>>(100, "paths");
	data->schema = deserializer.ReadProperty<std::string>(101, "schema");
	data->table = deserializer.ReadProperty<std::string>(102, "table");
	const auto types = deserializer.ReadProperty<vector<LogicalType>>(103, "types");
	const auto names = deserializer.ReadProperty<vector<std::string>>(104, "names");
	const auto unread = deserializer.ReadProperty<vector<std::string>>(105, "unread");
	data->max_threads = deserializer.ReadPropertyWithExplicitDefault<idx_t>(106, "max_threads", 0);
	data->max_memory = deserializer.ReadPropertyWithExplicitDefault<idx_t>(107, "max_memory", 0);
	data->diff = deserializer.ReadPropertyWithDefault<vector<std::string>>(108, "diff");
	data->at.unit = deserializer.ReadPropertyWithDefault<std::string>(109, "at_unit");
	data->at.value = deserializer.ReadPropertyWithExplicitDefault<Value>(110, "at_value", Value());
	data->at.key = deserializer.ReadPropertyWithDefault<std::string>(111, "at_key");
	data->fuzzy = deserializer.ReadPropertyWithDefault<std::string>(112, "fuzzy");
	data->function = deserializer.ReadPropertyWithExplicitDefault<std::string>(113, "function", FUNCTION);
	data->form_options.geometry_as = deserializer.ReadPropertyWithDefault<std::string>(114, "geometry_as");
	data->form_options.datetime2_7_as = deserializer.ReadPropertyWithDefault<std::string>(115, "datetime2_7_as");
	data->form_options.json_as = deserializer.ReadPropertyWithDefault<std::string>(116, "json_as");
	data->at.strict_layout = deserializer.ReadPropertyWithExplicitDefault<int8_t>(117, "strict_layout", int8_t(-1));
	data->recovery = deserializer.ReadPropertyWithExplicitDefault<bool>(118, "recovery", false);
	data->at.recovery = deserializer.ReadPropertyWithExplicitDefault<int8_t>(119, "at_recovery", int8_t(-1));
	data->at.position = deserializer.ReadPropertyWithExplicitDefault<uint32_t>(120, "position", 1);
	data->at.diff_position = deserializer.ReadPropertyWithExplicitDefault<uint32_t>(121, "diff_position", 1);
	data->at.position_given = deserializer.ReadPropertyWithExplicitDefault<bool>(122, "position_given", false);
	data->at.diff_position_given =
		deserializer.ReadPropertyWithExplicitDefault<bool>(123, "diff_position_given", false);
	data->at.validate_cache =
		deserializer.ReadPropertyWithExplicitDefault<int8_t>(124, "validate_external_file_cache", int8_t(-1));
	{
		SerialSideBySide serial(data->max_threads == 1);  // as BindScan opens it (the review of #725)
		BindTable(deserializer.Get<ClientContext &>(), *data, nullptr);
	}
	// The plan's column positions and vectors are those it was bound with: a file at the same path that
	// reads otherwise now (a nightly backup replaced: a column added, dropped, renamed or retyped) is
	// refused, never read into positions or vectors of other columns.
	vector<std::string> now_unread;
	for (const auto &u : data->unread) {
		now_unread.push_back(u.name);
	}
	if (data->types != types || data->names != names || now_unread != unread) {
		throw InvalidInputException(
			"%s: %s.%s in the backup at the same path reads otherwise than when the "
			"query was planned (the file changed): plan the query again",
			data->function.c_str(), data->schema, data->table);
	}
	return std::move(data);
}

unique_ptr<NodeStatistics> Cardinality(ClientContext &, const FunctionData *bind_data) {
	if (!bind_data) {
		return nullptr;
	}
	const auto &data = bind_data->Cast<ScanBindData>();
	if (!data.entry->row_count_known) {
		return nullptr;	 // a count the catalog does not know is no estimate (not 0 rows)
	}
	// An estimate, never a maximum: the count is the catalog's (approximate, and behind the pages in a
	// backup taken under writes), and a maximum below a LIMIT lets DuckDB drop the LIMIT.
	return make_uniq<NodeStatistics>(static_cast<idx_t>(data.entry->row_count));
}

virtual_column_map_t VirtualColumns(ClientContext &, optional_ptr<FunctionData> bind_data) {
	static const std::vector<UnreadColumn> none;
	return ScanVirtualColumns(bind_data ? bind_data->Cast<ScanBindData>().unread : none);
}

//! The pages of a unit (§ Scan): what a task claims at once, and what one batch index covers. Cut from
//! the IAM chain's list, so a unit's pages may include some with no row of the table (not live, an IAM
//! page, an upper index level), skipped as the unit is read. A chunk holds one unit's rows, so where the
//! catalog's rows per page are too few for UNIT_PAGES pages to fill a vector (wide rows: one a page), a unit is
//! cut longer, up to MAX_UNIT_PAGES (review: 64-row chunks otherwise). 256 pages, 32 extents: spec 097 D8's piece,
//! read block after block through a container with one search (measured, t10m MS_XPRESS on 8 threads: 1.06 s at 64
//! pages, 0.22 s at 256 with the chain's next block and the search's prefix decode).
constexpr size_t UNIT_PAGES = 256;
constexpr size_t MAX_UNIT_PAGES = 2048;

//! Spec 097 task 4 part 2: a unit of pages cut ahead of its decode (ScanReadAhead's job): its partition's cursor and
//! its pages [next_page, end_page) in the cursor's list.
struct UnitAhead {
	std::shared_ptr<const PartitionCursor> cursor;
	size_t next_page = 0;
	size_t end_page = 0;
};
using UnitJob = ScanReadAheadJobWrapper<UnitAhead>;

// What every task shares: the projection (built at init, then only read), and where the next unit is
// cut, under `claim`: the partition being cut, its next page and unit length, the next partition to
// list, and the next batch index. A partition's pages are listed when its first unit is claimed, so
// only the lists of the partitions being read are held (review: every list at init cost the memory of
// all of them and one thread's walk of every IAM chain before the first row).
//! Spec 097 task 10 (5, A), for tests (SetScanSweepAtFirstUnit): the sweep asked at a task's first unit, and run to its
//! end before the scan's state stops it.
static std::atomic<bool> scan_sweep_at_first_unit{false};

struct ScanGlobalState : public GlobalTableFunctionState {
	std::vector<int32_t> staged;		// catalog column ids the stager reads, in output order
	std::vector<idx_t> stager_outputs;	// output positions of the stager's columns
	idx_t page_output = DConstants::INVALID_INDEX;
	idx_t rid_output = DConstants::INVALID_INDEX;
	idx_t lsn_output = DConstants::INVALID_INDEX;
	idx_t lob_output = DConstants::INVALID_INDEX;
	std::vector<idx_t> empty_outputs;  // COLUMN_IDENTIFIER_EMPTY (count(*)): a constant NULL
	TypeWarnings type_warnings;		   // spec 093 T8

	//! Spec 088 (D4): a clustered columnstore's units, in partition then rowgroup order -- a COMPRESSED rowgroup
	//! (one unit, RowgroupReader), or an OPEN / CLOSED rowgroup's delta store (a rowstore, cut into units of pages
	//! as a partition is). Its metadata read at init, with its segments and dictionaries; its partitions' delete
	//! bitmaps when their first rowgroup is claimed.
	struct ColumnstorePiece {
		size_t partition = 0;					 // in data.entry->partitions
		size_t index_partition = 0;				 // in columnstore->partitions
		size_t rowgroup = 0;					 // in its rowgroups
		const CatalogRowgroup *delta = nullptr;	 // a delta store's, with its checked layout; null: compressed
	};
	bool columnstore = false;
	std::unique_ptr<columnstore::ColumnstoreIndex> columnstore_index;
	std::vector<ColumnstorePiece> pieces;
	//! Spec 088 task 7 (D4): the primary dictionaries the scan's rowgroup readers share, each decoded once while held.
	columnstore::PrimaryDictionaries primaries;
	//! Spec 088 task 7c: the rows of the compressed rowgroups the query's filters ruled out (out of the progress's
	//! count), less their partition's deleted tuples: at least as few as they hold.
	uint64_t ruled_out_rows = 0;
	size_t next_piece = 0;
	std::map<size_t, std::shared_ptr<const columnstore::DeleteBitmap>> bitmaps;	 // by index partition, under claim
	//! D5: a column (or a rowgroup's own case) said once a scan.
	std::mutex noted_lock;
	std::set<std::string> noted;

	//! Spec 101 part 2: a memory-optimized table's rows, its units a checkpoint file each and the log's tail; null for
	//! any other table's scan. Its side (InMemoryScan's hold) stays reserved while the scan runs.
	std::unique_ptr<ReservedBytes> in_memory_held;
	std::unique_ptr<LogTailReader> in_memory_tail;
	std::unique_ptr<InMemoryScan> in_memory;
	size_t next_in_memory_unit = 0;

	std::mutex claim;
	std::shared_ptr<const PartitionCursor> cutting;	 // the partition units are being cut from
	size_t cut_page = 0;
	size_t unit_pages = UNIT_PAGES;
	size_t next_partition = 0;
	idx_t next_batch = 0;
	idx_t max_threads = 1;
	//! Spec 097 task 4 part 2: units claimed ahead of their decode and their blocks read meanwhile, on DuckDB's ASYNC
	//! pool (ScanReadAhead: its depth DuckDB's read_ahead_depth, its backlog bounded by a memory reservation); null
	//! where it does not pay (ReadAheadPays).
	std::unique_ptr<ScanReadAhead> read_ahead;
	//! Spec 097 task 10 (1): a value's or a blob's leaves read ahead of its walk (LeavesAheadFor, over the store the
	//! walk reads); not where it does not pay (LeavesAheadPay).
	bool leaves_ahead = false;
	//! One WARNING a scan for its reads ahead that fail, whatever its threads and rowgroups (ReportWarmUpErrors).
	std::shared_ptr<std::atomic<bool>> said_leaves_error = std::make_shared<std::atomic<bool>>(false);
	bool off_row_units = false;	 // the table has units its values off row lie in (Init)
	//! Spec 097 task 10 (5, A): the automatic sweep asked with the table's extents once `sweep_after` units are taken
	//! and a task comes back for its second (ScheduleSweepForScan), once (`sweep_asked`); 0: never asked. The LOB
	//! units' extents counted where the scan reads a large value (`sweep_lob`: a MAX type, text, ntext, image), the
	//! row-overflow units' where it reads any variable-length one (`sweep_row_overflow`).
	uint64_t sweep_after = 0;
	bool sweep_lob = false;
	bool sweep_row_overflow = false;
	//! Spec 097 task 10 (1, step 2): the scan reads a MAX type's values, which may lie off row behind in-row roots: a
	//! page's are read ahead together (ReadPageValuesAhead). Not for text, ntext or image alone, behind root pointers
	//! the page's read ahead leaves to their walks (ReadValuesLeavesAhead; the review of #744).
	bool max_values = false;
	std::atomic<uint64_t> units_taken{0};
	std::atomic<bool> sweep_asked{false};
	//! The sweep's own ASYNC executor (ScheduleSweepForScan): not the read ahead's, whose jobs' drains run its queued
	//! tasks inline -- on a scan's thread, or at an early teardown before the stop is set (the review).
	std::unique_ptr<TaskExecutor> sweep_executor;
	//! Set as the scan's state goes (the scan done or ended early): a unit's reads ahead stop at their next extent, so
	//! the read-ahead's drain (~ScanReadAhead) waits for no unit read through (the review of task 4 part 2). Ctrl-C
	//! stops them at once (IsInterrupted). On any other early end -- an error, max_execution_time, a result closed
	//! early -- DuckDB tears a parked task down first (Executor::CancelTasks), and its job's drain runs queued reads
	//! inline until its own are done, this still unset; ~ScanReadAhead cancels the rest. Measured on t10m, no GET and
	//! no time more (the review of #731, spec 097).
	std::shared_ptr<std::atomic<bool>> read_ahead_stop = std::make_shared<std::atomic<bool>>(false);
	//! D17: a chunk's decoding is reserved before it runs (`chunk_bytes`, ChunkBound), against half
	//! of the call's max_memory and DuckDB's memory (the EXTENSION tag), and released after it.
	std::unique_ptr<ReservationGate> gate;
	uint64_t chunk_bytes = 0;
	uint64_t chunk_allowance = 0;	  // RecordStager::LimitBytes: 0 when a vector of the widest rows fits
	size_t off_row_slots = 0;		  // ScanLocalState::OffRowExtents' slots, reserved with the chunk
	uint64_t off_row_slot_bytes = 0;  // their bytes, part of chunk_bytes
	uint64_t budget = 0;			  // the reservations' (half of max_memory)
	uint64_t virtual_row = 0;
	idx_t max_memory = 0;  // the call's, clamped: for the refusal's words

	//! For the progress bar: rows staged by every task, and the catalog's count (-1 unknown).
	std::atomic<uint64_t> rows_read{0};
	//! A page taken into use while the backup ran met by any task: said once per scan.
	mutable std::atomic<bool> pending_warned{false};
	mutable std::atomic<bool> unreadable_warned{false};	 // a TDE page that did not verify said once (#670)
	//! A value stored off row on a Pending page, read as NULL, said once a scan too (its own WARNING).
	mutable std::atomic<bool> pending_values_warned{false};
	mutable std::atomic<bool> unresolved_warned{false};			// a row whose earlier version was not found
	mutable std::atomic<bool> unreadable_values_warned{false};	// a value on a page that did not decrypt (#670)
	int64_t row_count = -1;

	idx_t MaxThreads() const override {
		return max_threads;
	}

	~ScanGlobalState() override {
		if (sweep_executor && scan_sweep_at_first_unit.load(std::memory_order_relaxed)) {
			try {
				sweep_executor->WorkOnTasks();	// tests: the sweep run to its end, whatever the scan's pace
			} catch (...) {
			}
		}
		read_ahead_stop->store(true);
		if (sweep_executor) {
			sweep_executor->CancelAndDrain();  // a sweep not started does not run; a running one stops at its next wave
		}
		read_ahead.reset();	 // its reads drained while what they read through is still here
	}
};

// One task's place: the unit it reads, its page, and the chunk's virtual values.
struct ScanLocalState : public LocalTableFunctionState {
	std::unique_ptr<RecordStager> stager;
	uint64_t units_taken = 0;			   // through the read ahead (ClaimUnitAhead; spec 097 task 10, item 5)
	const RowsetLayout *layout = nullptr;  // the stager's (UseLayout), to switch only between partitions
	LobPageFetch off_row_fetch;			   // the stager's pages for values stored off row (live ones only)
	//! Spec 097 D8 (values off row): the extents their pages lie in, each read and decoded once while the chunk
	//! needs it -- a tree's pages, and the next rows', lie in few extents -- and dropped with the chunk (no cache).
	struct OffRowExtents {
		static constexpr size_t SLOTS = 8;	// 512 KB a task at most
		ExtentCopy slots[SLOTS];
		uint64_t used[SLOTS] = {};
		uint64_t clock = 0;
		size_t count = SLOTS;  // the slots the budget leaves room for (ScanGlobalState::off_row_slots); 0: none
		void Clear() {
			for (auto &slot : slots) {
				slot.copied = false;
			}
		}
	};
	std::shared_ptr<OffRowExtents> off_row_extents = std::make_shared<OffRowExtents>();

	std::atomic<bool> *pending_warned = nullptr;	 // the scan's: a Pending page said once (ScanGlobalState)
	std::atomic<bool> *unreadable_warned = nullptr;	 // and a page that did not decrypt
	std::shared_ptr<const PartitionCursor> cursor;	 // of the unit being read
	idx_t batch = 0;								 // the unit's batch index
	//! Spec 097 task 4 part 2: the unit claimed whose reads this task waits for (parked: BLOCKED), and the call's
	//! input (for ScanReadAhead to park the task through), valid while Execute runs.
	unique_ptr<UnitJob> job;
	TableFunctionInput *input = nullptr;
	bool have_unit = false;
	size_t next_page = 0;
	size_t end_page = 0;
	Page page;
	bool have_page = false;
	//! Spec 097 D8: the extent of the page being read, read once (PageStore::LoadExtent): its other pages come
	//! from it, with no read and, in a container, no second decode of its block (64 KB a task).
	ExtentCopy extent;
	bool have_extent = false;
	uint16_t next_slot = 0;
	//! The stager's PendingValues as of its last appended row: a row prepared and then left for the next
	//! chunk (no reservation) is not one the WARNING may name (review of #591).
	idx_t pending_appended = 0;
	idx_t unreadable_appended = 0;	// and the stager's UnreadableValues so
	CdRecord cd_record;				// a ROW-compressed rowset's record and its values (spec 086 PR 1), reused
	CdRow cd_row;
	PageCompression page_ci;		// a PAGE page's compression information (spec 086 PR 2); not present on a ROW page
	std::vector<bool> cd_needed;	// the layout's columns this scan reads: the stager's, the key's
	PageVersions versions;			// the rows' earlier versions, under accelerated database recovery
	ResolvedRecord resolved;		// the one the current row is read from
	std::string unresolved;			// the first row whose version was not found
	std::vector<uint16_t> offsets;	// the current page's slot offsets, a freed slot as 0
	std::vector<uint16_t> bounds;	// where each slot's record must end (the next record's start)

	// Spec 088: the unit claimed is a columnstore's COMPRESSED rowgroup (global.pieces[piece]), read by `rowgroup`,
	// opened at the first call that reads it, its chunk in `rowgroup_chunk`; its notes said up to `notes_said`.
	bool compressed = false;
	size_t piece = 0;
	std::shared_ptr<const columnstore::DeleteBitmap> bitmap;
	std::unique_ptr<columnstore::RowgroupReader> rowgroup;
	DataChunk rowgroup_chunk;
	size_t notes_said = 0;

	// Spec 101 part 2: the unit claimed of a memory-optimized table, its rows read and not staged yet (from
	// `in_memory_next` on), and the values stored off row.
	size_t in_memory_unit = 0;
	std::unique_ptr<InMemoryUnitReader> in_memory;	// opened at the first call that reads the unit
	std::unique_ptr<InMemoryValueReader> in_memory_values;
	std::vector<InMemoryRow> in_memory_rows;
	size_t in_memory_next = 0;

	// The chunk's virtual values, row by row (only those projected are filled).
	std::vector<std::string> page_keys;
	std::vector<std::string> rids;
	std::vector<hugeint_t> lsns;
	std::vector<std::string> lob_maps;	// empty: NULL
};

}  // namespace

// Partition `p`'s cursor: its in-row unit, the pages its IAM chain lists (in page order, each once),
// and the layout indexes of its clustered key.
PartitionCursor BuildPartition(const ScanBindData &data, const CatalogPartition &p) {
	const PageStore &store = data.Store();
	PartitionCursor cursor;
	cursor.partition = &p;
	cursor.off_row.files = &data.catalog->pages->files;
	for (const auto &u : data.entry->units) {
		if (u.unit.owner_id != p.rowset_id) {
			continue;
		}
		// Each kind once: a rowset's in-row, LOB and row-overflow units (E21: a rebuilt partition owns
		// its own, a LOB unit kept), the units a pointer of its rows may name.
		const char *kind = u.unit.type == 1	  ? "in-row"
						   : u.unit.type == 2 ? "LOB"
						   : u.unit.type == 3 ? "row-overflow"
											  : nullptr;
		if (!kind) {
			continue;
		}
		const bool twice = (u.unit.type == 1 && cursor.unit) || (u.unit.type == 2 && cursor.off_row.lob) ||
						   (u.unit.type == 3 && cursor.off_row.row_overflow);
		if (twice) {
			throw FormatError("backup: " + data.schema + "." + data.table + "'s partition " +
							  std::to_string(p.partition_number) + " has two " + kind + " allocation units");
		}
		if (u.unit.type == 1) {
			cursor.unit = &u.unit;
		} else {
			if (u.unit.type == 2) {
				cursor.off_row.lob = u.unit.auid;
			} else {
				cursor.off_row.row_overflow = u.unit.auid;
			}
			cursor.off_row_units.push_back(&u.unit);
		}
	}
	if (!cursor.unit) {
		throw FormatError("backup: " + data.schema + "." + data.table + "'s partition " +
						  std::to_string(p.partition_number) + " has no in-row allocation unit");
	}
	const RowsetLayout &layout = data.entry->Layout(p);
	cursor.layout = &layout;
	std::vector<std::pair<int16_t, size_t>> key;
	for (size_t i = 0; i < layout.columns.size(); i++) {
		const PhysicalColumn &c = layout.columns[i];
		if (c.Uniquifier()) {
			cursor.has_uniquifier = true;
			cursor.uniquifier = i;
		} else if (!c.Dropped() && c.ordkey > 0) {
			key.emplace_back(c.ordkey, i);
		}
	}
	std::sort(key.begin(), key.end());
	for (const auto &k : key) {
		cursor.key.push_back(k.second);
	}
	cursor.pages = ListUnitPages(data, *cursor.unit);
	return cursor;
}

std::shared_ptr<const std::vector<PagePointer>> ListUnitPages(const ScanBindData &data, const SysAllocUnit &unit) {
	if (data.recovered) {
		// Spec 090: the unit's pages through the recovered store -- its IAM chain, with
		// the pages the tail laid out for it, less those it freed or gave away (UnitPages), in page order, each once.
		// Not the copies' cached list: a unit made in the tail (a REBUILD's) has none there.
		return std::make_shared<const std::vector<PagePointer>>(UnitPages(data.Store(), unit));
	}
	const PageStore &store = *data.catalog->pages->store;
	auto list = [&store, &unit]() {
		// Page order (§ Scan): the IAM chain lists its single pages before its extents, so its order is
		// not the pages'; a page's rows stay together either way.
		std::vector<PagePointer> pages = UnitPages(store, unit);
		std::sort(pages.begin(), pages.end(), [](const PagePointer &x, const PagePointer &y) {
			return x.file != y.file ? x.file < y.file : x.page < y.page;
		});
		// A page an IAM chain lists twice (a single page that is also in an extent run) is read once:
		// its rows would otherwise be handed out twice (review of #552).
		pages.erase(std::unique(pages.begin(), pages.end(),
								[](const PagePointer &x, const PagePointer &y) {
									return x.file == y.file && x.page == y.page;
								}),
					pages.end());
		return pages;
	};
	return data.catalog->unit_pages ? data.catalog->unit_pages->Get(unit.auid, list)
									: std::make_shared<const std::vector<PagePointer>>(list());
}

PartitionCursor BuildDeltaCursor(const ScanBindData &data, const CatalogPartition &p, const CatalogRowgroup &g,
								 const columnstore::ColumnstorePartition &columnstore) {
	const BootstrapTables &tables = *data.catalog->tables;
	const std::string what = data.schema + "." + data.table + " partition " + std::to_string(p.partition_number) +
							 " rowgroup " + std::to_string(g.id) + "'s delta store";
	PartitionCursor cursor;
	cursor.partition = &p;
	if (g.layout == CatalogRowgroup::NO_LAYOUT || g.layout >= data.entry->layouts.size()) {
		throw FormatError("backup: " + what + " has no layout the catalog could check");
	}
	cursor.layout = &data.entry->layouts[g.layout];
	cursor.unit = &tables.InRowUnit(g.delta_store, what);
	for (const SysAllocUnit *u : tables.UnitsOf(g.delta_store)) {
		if (u->type == 2) {
			cursor.off_row.lob = u->auid;
		} else if (u->type == 3) {
			cursor.off_row.row_overflow = u->auid;
		}
	}
	cursor.delta_store = true;
	cursor.columnstore_rowset = columnstore.columnstore;
	cursor.off_row.columnstore = columnstore.lob_unit;
	cursor.rowgroup = g.id;
	bool found = false;
	for (size_t k = 0; k < cursor.layout->columns.size(); k++) {
		if (cursor.layout->columns[k].rscolid == 0 && !cursor.layout->columns[k].Dropped()) {
			cursor.hidden_key = k;
			found = true;
		}
	}
	if (!found) {
		throw FormatError("backup: " + what + " has no hidden key (rscolid 0)");
	}
	cursor.pages = ListUnitPages(data, *cursor.unit);
	return cursor;
}

// How many pages a unit takes: UNIT_PAGES (spec 097 D8's piece), shorter -- an extent at least -- where the partition
// has too few pages to give each of the scan's `threads` tasks one (a table of few in-row pages whose values lie off
// row is mostly its values' work: read by one task it was 2.4x slower, measured); more where its rows per page (the
// catalog's rows over the pages its IAM chain lists) would leave a unit short of a vector.
size_t UnitPagesOf(int64_t rows, size_t pages, uint64_t off_row_pages, idx_t threads) {
	// Values stored off row on at least as many pages as the rows' own: a unit is a task's share of the in-row pages
	// (one unit a task, UNIT_PAGES at most) -- no vector's floor: a chunk of heavy rows closes on its bytes. Measured:
	// a table of 81 in-row pages and 30,000 LOB pages was 5 units by its rows, 5 tasks of 16 reading the values one GET
	// after another (7.5 s through a 100 ms lab link; 3.1 s in shares). Finer units, by the LOB pages' count, measured
	// slower on a small compressible table (its values a few cache blocks: more units, more searches, no more GETs in
	// flight).
	if (pages > 0 && off_row_pages >= pages) {
		const uint64_t share = (pages + std::max<idx_t>(threads, 1) - 1) / std::max<idx_t>(threads, 1);
		return static_cast<size_t>(std::max<uint64_t>(1, std::min<uint64_t>(UNIT_PAGES, share)));
	}
	uint64_t base = UNIT_PAGES;
	uint64_t share_pages = UINT64_MAX;	// a task's share, whole extents: no unit larger, so no task is left idle
	if (pages > 0 && threads > 1) {
		const uint64_t share = (pages + threads - 1) / threads;
		const uint64_t extents = (share + PAGES_PER_EXTENT - 1) / PAGES_PER_EXTENT;
		share_pages = std::max<uint64_t>(1, extents) * PAGES_PER_EXTENT;
		base = std::min<uint64_t>(UNIT_PAGES, share_pages);
	}
	if (rows <= 0 || pages == 0) {
		return static_cast<size_t>(base);  // unknown or empty: nothing more to size by
	}
	// ceil(vector * pages / rows) pages hold about a vector's rows -- at most a task's share (review of #702: 200 pages
	// of 1000 rows on two tasks wanted 410, one unit the whole partition, a task idle).
	const uint64_t want = (static_cast<uint64_t>(STANDARD_VECTOR_SIZE) * pages + static_cast<uint64_t>(rows) - 1) /
						  static_cast<uint64_t>(rows);
	return static_cast<size_t>(
		std::max<uint64_t>(base, std::min<uint64_t>(std::min<uint64_t>(MAX_UNIT_PAGES, want), share_pages)));
}

namespace {

// The pages a partition's values stored off row lie on, for UnitPagesOf: its LOB and row-overflow units' IAM chains
// counted, an empty unit's none -- by the scan alone, when it cuts the partition, and kept with an attached backup
// (UnitPageCache::PageCount; review of #711: every BuildPartition walked them, the change listing's too). An estimate:
// a chain that cannot be read counts nothing here (the values' walks say why), but a file changed under the scan is
// said now.
uint64_t OffRowPages(const ScanBindData &data, const PartitionCursor &cursor) {
	// The copies' IAM chains, as the shared count holds them for every scan (an estimate: a recovered scan's off-row
	// units may have grown in the tail; review of #724).
	const PageStore &store = *data.catalog->pages->store;
	uint64_t pages = 0;
	for (const auto *unit : cursor.off_row_units) {
		if (unit->first_iam.IsNull()) {
			continue;
		}
		auto count = [&store, unit]() -> uint64_t {
			try {
				return ReadIamChain(store, unit->first_iam, unit->auid).PageCount();
			} catch (FileChangedError &) {
				throw;
			} catch (FormatError &) {
				return 0;
			}
		};
		pages += data.catalog->unit_pages ? data.catalog->unit_pages->PageCount(unit->auid, count) : count();
	}
	return pages;
}

// What the scan's own virtual values hold a row, for the reservation: a page key (a std::string, 14
// characters in place), a rid (its std::string with a key of 1,700 bytes at most, a shape byte and a
// uniquifier), an LSN. Their vectors' string heaps, like the table columns', are DuckDB's own
// allocations, which it accounts itself.
uint64_t VirtualRowBytes(const ScanGlobalState &global) {
	uint64_t bytes = 0;
	if (global.page_output != DConstants::INVALID_INDEX) {
		bytes += sizeof(std::string);
	}
	if (global.rid_output != DConstants::INVALID_INDEX) {
		bytes += sizeof(std::string) + 1 + 1700 + 4;
	}
	if (global.lsn_output != DConstants::INVALID_INDEX) {
		bytes += sizeof(hugeint_t);
	}
	if (global.lob_output != DConstants::INVALID_INDEX) {
		// The map's entries for a row of in-row roots and row-overflow pointers; a deep tree's nodes are
		// reserved with its value (S4).
		bytes += sizeof(std::string) + 256;
	}
	return bytes;
}

//! Spec 088 task 7c: whether the query's filters rule compressed rowgroup `g` of `p` out -- one of them false or NULL
//! for every value its segment's min and max allow (SegmentBounds, `bounds[i]` filter i's; DuckDB's own check, as for
//! its row groups' zone maps). A column with no segment, or a segment of no such bounds, rules nothing out.
bool RowgroupRuledOut(ClientContext &context, const ScanBindData &data, const columnstore::ColumnstorePartition &p,
					  const columnstore::Rowgroup &g, const std::map<int32_t, int32_t> &hbcolid,
					  std::vector<unique_ptr<columnstore::SegmentBounds>> &bounds) {
	for (size_t i = 0; i < data.rowgroup_filters.size(); i++) {
		const RowgroupFilter &f = data.rowgroup_filters[i];
		auto h = hbcolid.find(f.column_id);
		const columnstore::Segment *s = h == hbcolid.end() ? nullptr : p.FindSegment(g.id, h->second);
		if (!s || s->row_count != g.row_count) {
			continue;
		}
		const unique_ptr<BaseStatistics> stats = bounds[i]->Statistics(*s);
		if (!stats) {
			continue;
		}
		const FilterPropagateResult result = ExpressionFilter::CheckExpressionStatistics(context, *f.expr, *stats);
		if (result == FilterPropagateResult::FILTER_ALWAYS_FALSE ||
			result == FilterPropagateResult::FILTER_FALSE_OR_NULL) {
			return true;
		}
	}
	return false;
}

//! Spec 088 (D4): a clustered columnstore's units into `global`: its metadata read (segments and dictionaries), each
//! partition's rowgroups in id order, a COMPRESSED one a unit, an OPEN / CLOSED one's delta store a rowstore cut into
//! units of pages; TOMBSTONE and INVISIBLE ones skipped (their rows are in the rowgroups that replaced them). Task 7c:
//! a COMPRESSED one the query's filters rule out not listed (RowgroupRuledOut), its rows out of the progress's count.
void ListColumnstorePieces(ClientContext &context, const ScanBindData &data, ScanGlobalState &global) {
	BindFiles bound(data.catalog->Binding());
	const BootstrapTables &tables = *data.catalog->tables;
	const std::string name = data.schema + "." + data.table;
	try {
		// Read once an opened backup, and kept (spec 088 task 7b; its memory reserved with DuckDB); one read after
		// another under max_threads := 1, as its blobs are.
		SerialSideBySide serial(data.max_threads == 1);
		// Spec 090 PR 4: a recovered table's over restore mode's catalog, as RESTORE gives its rowgroups (the tables
		// are the final catalog's then, BindCoverage), its blobs read through the recovered store (RowgroupReader
		// below).
		const auto metadata =
			StatementColumnstore(context, data.catalog->opened, data.recovered ? data.stage.get() : nullptr);
		global.columnstore_index.reset(
			new columnstore::ColumnstoreIndex(metadata->IndexOf(tables, data.entry->object_id, name)));
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s: its columnstore metadata: %s", data.function.c_str(), name, e.what());
	}
	global.columnstore = true;
	const auto &index = *global.columnstore_index;
	std::vector<bool> listed(index.partitions.size(), false);
	uint64_t compressed = 0, ruled_out = 0;
	std::vector<unique_ptr<columnstore::SegmentBounds>> bounds;	 // one a filter, for every rowgroup of every partition
	bounds.reserve(data.rowgroup_filters.size());
	for (const auto &f : data.rowgroup_filters) {
		bounds.push_back(make_uniq<columnstore::SegmentBounds>(*data.entry, f.column_id, data.Forms()));
	}
	for (size_t p = 0; p < data.entry->partitions.size(); p++) {
		const CatalogPartition &cp = data.entry->partitions[p];
		bool found = false;
		if (!cp.left_out.empty()) {
			for (size_t ip = 0; ip < index.partitions.size(); ip++) {
				listed[ip] = listed[ip] || index.partitions[ip].partition_number == cp.partition_number;
			}
			continue;  // not in the backup: said once, at init
		}
		for (size_t ip = 0; ip < index.partitions.size(); ip++) {
			if (index.partitions[ip].partition_number != cp.partition_number) {
				continue;
			}
			found = true;
			listed[ip] = true;
			const auto &rowgroups = index.partitions[ip].rowgroups;
			const std::map<int32_t, int32_t> hbcolid =
				data.rowgroup_filters.empty()
					? std::map<int32_t, int32_t>()
					: columnstore::HbColIds(tables, data.entry->object_id, index.partitions[ip].columnstore);
			uint64_t ruled_out_rows = 0;  // their stored rows, the deleted ones among them
			for (size_t g = 0; g < rowgroups.size(); g++) {
				const columnstore::RowgroupState state = rowgroups[g].State();
				ScanGlobalState::ColumnstorePiece piece;
				piece.partition = p;
				piece.index_partition = ip;
				piece.rowgroup = g;
				if (state == columnstore::RowgroupState::Compressed) {
					compressed++;
					if (!data.rowgroup_filters.empty() &&
						RowgroupRuledOut(context, data, index.partitions[ip], rowgroups[g], hbcolid, bounds)) {
						ruled_out++;  // no row of it can pass the query's filters (task 7c)
						ruled_out_rows += static_cast<uint64_t>(std::max<int64_t>(rowgroups[g].row_count, 0));
						continue;
					}
					global.pieces.push_back(piece);
					continue;
				}
				if (state == columnstore::RowgroupState::Invisible || state == columnstore::RowgroupState::Tombstone) {
					continue;  // being built, or compressed into another: no rows of its own to read
				}
				if ((state != columnstore::RowgroupState::Open && state != columnstore::RowgroupState::Closed) ||
					rowgroups[g].delta_store == 0) {
					// D5 (review of #705): a state the reader does not know, or a delta rowgroup with no delta store,
					// is said, not passed over in silence.
					const bool delta =
						state == columnstore::RowgroupState::Open || state == columnstore::RowgroupState::Closed;
					const std::string why = delta ? std::string("a delta rowgroup with no delta store")
												  : "rowgroup state " + std::to_string(static_cast<int>(state)) +
														", which the reader does not know";
					DUCKDB_LOG_WARNING(context, "%s: %s partition %d rowgroup %d: %s: its rows are not read",
									   data.function.c_str(), name, cp.partition_number, rowgroups[g].id, why.c_str());
					continue;
				}
				for (const auto &cg : cp.rowgroups) {
					piece.delta = cg.id == rowgroups[g].id ? &cg : piece.delta;
				}
				if (!piece.delta) {
					throw InvalidInputException("%s: %s partition %d rowgroup %d: the catalog does not list it",
												data.function.c_str(), name, cp.partition_number, rowgroups[g].id);
				}
				global.pieces.push_back(piece);
			}
			// The progress counts the table's rows, its delete bitmap's tuples not among them; which rowgroup holds
			// them is not known here, so the ruled out ones are taken to hold every one (none ruled out where unknown):
			// the rows left to read are never undercounted (review of the rebased 7c).
			if (ruled_out_rows > 0 && index.partitions[ip].delete_bitmap != 0) {
				uint64_t deleted = ruled_out_rows;
				for (const SysRowset *r : tables.RowsetsOf(data.entry->object_id)) {
					if (r->rowset_id == index.partitions[ip].delete_bitmap && r->rows >= 0) {
						deleted = static_cast<uint64_t>(r->rows);
					}
				}
				ruled_out_rows -= std::min(deleted, ruled_out_rows);
			}
			global.ruled_out_rows += ruled_out_rows;
		}
		if (!found) {
			// D5: what cannot be read is said; a partition the columnstore metadata does not describe has no rowgroup
			// to read.
			DUCKDB_LOG_WARNING(context,
							   "%s: %s: partition %d has no rowgroups in the columnstore metadata: none is read",
							   data.function.c_str(), name, cp.partition_number);
		}
	}
	for (size_t ip = 0; ip < index.partitions.size(); ip++) {
		if (!listed[ip]) {
			DUCKDB_LOG_WARNING(context,
							   "%s: %s: the columnstore metadata's partition %d is none of the table's: its rowgroups "
							   "are not read",
							   data.function.c_str(), name, index.partitions[ip].partition_number);
		}
	}
	if (!data.rowgroup_filters.empty()) {
		DUCKDB_LOG_INFO(context, "%s: %s: %llu of %llu compressed rowgroups ruled out by the query's filters",
						data.function.c_str(), name, static_cast<unsigned long long>(ruled_out),
						static_cast<unsigned long long>(compressed));
	}
}

//! The column `expr` reads as the input's first (DuckDB's statistics check takes a reference by position, not a
//! binding).
void ReferenceFirstInput(unique_ptr<Expression> &expr) {
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		expr = make_uniq<BoundReferenceExpression>(expr->GetReturnType(), storage_t(0));
		return;
	}
	ExpressionIterator::EnumerateChildren(*expr, [](unique_ptr<Expression> &child) { ReferenceFirstInput(child); });
}

//! Spec 088 task 7c: the query's filters read, not taken: every one stays in the plan, DuckDB applying it to every
//! row as before. One that reads one column of the table, nothing volatile and no parameter, is kept (RowgroupFilter)
//! for Init to rule out a clustered columnstore's compressed rowgroups none of whose rows it can pass.
void PushdownComplexFilter(ClientContext &context, LogicalGet &get, FunctionData *bind_data_p,
						   vector<unique_ptr<Expression>> &filters) {
	(void)context;
	auto &data = bind_data_p->Cast<ScanBindData>();
	const auto &column_ids = get.GetColumnIds();
	for (const auto &filter : filters) {
		if (filter->IsVolatile() || filter->HasParameter()) {
			continue;
		}
		bool single = true;
		optional_idx column;
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
			*filter, [&](const BoundColumnRefExpression &ref) {
				const ColumnBinding &b = ref.Binding();
				const idx_t at = b.column_index.GetIndex();
				if (b.table_index != get.table_index || at >= column_ids.size() ||
					(column.IsValid() && column.GetIndex() != at)) {
					single = false;
					return;
				}
				column = at;
			});
		if (!single || !column.IsValid()) {
			continue;
		}
		const ColumnIndex &index = column_ids[column.GetIndex()];
		if (!index.HasPrimaryIndex() || index.IsVirtualColumn() || index.HasChildren() ||
			index.GetPrimaryIndex() >= data.column_ids.size()) {
			continue;  // a virtual column (D3's locators) or a field of one: no segment holds it
		}
		RowgroupFilter kept;
		kept.column_id = data.column_ids[index.GetPrimaryIndex()];
		kept.expr = filter->Copy();
		ReferenceFirstInput(kept.expr);
		bool seen = false;	// the optimizer may push the same filters more than once
		for (const auto &f : data.rowgroup_filters) {
			seen = seen || (f.column_id == kept.column_id && f.expr->Equals(*kept.expr));
		}
		if (!seen) {
			data.rowgroup_filters.push_back(std::move(kept));
		}
	}
}

static bool ReadsAhead(const ScanBindData &data);

//! Spec 097 task 4 part 2: whether reading a unit's blocks ahead of its decode pays -- a rowstore's units (a
//! columnstore's rowgroups read their blobs side by side, 088 7b), more than one task, a remote file among the
//! backup's (a local file's read costs what the decode's own does), and every file's reads kept for the decode that
//! follows (StatementWarmUpsPay; the review of #725: nothing keeping them, each range was fetched twice). Test-only:
//! MSSQL_TEST_BACKUP_READ_AHEAD=1 counts a local file too, so the backup SQL tests run through the read-ahead
//! (make test-backup-read-ahead, a CI lane).
bool ReadAheadPays(const ScanBindData &data, const ScanGlobalState &state) {
	if (state.columnstore || state.in_memory || state.max_threads <= 1) {
		return false;
	}
	return ReadsAhead(data);
}

//! Spec 097 task 10 (1): whether a value's or a blob's leaves are read ahead of its walk -- the call reads side by side
//! (not max_threads := 1, DuckDB's threads more than 1, ASYNC threads; one task may read them, a table of few rows or
//! rowgroups), and as ReadAheadPays reads: a remote file whose reads are kept, a container read by the search.
bool LeavesAheadPay(ClientContext &context, const ScanBindData &data) {
	auto &scheduler = TaskScheduler::GetScheduler(context);
	if (data.max_threads == 1 || scheduler.NumberOfThreads() <= 1 || scheduler.NumberOfAsyncThreads() == 0) {
		return false;  // with no ASYNC threads a window is read on the walk's thread: the map's round for nothing
	}
	return ReadsAhead(data);
}

//! ReadAheadPays' and LeavesAheadPay's common part: the files and the layout.
static bool ReadsAhead(const ScanBindData &data) {
	// A container's blocks under strict_layout are read through its chain's walk, which decodes: nothing is read
	// ahead for them (PageIndex::PrefetchExtent), and a job would cost its scheduling for nothing.
	const PageIndex &index = data.catalog->pages->index;
	for (size_t f = 0; data.catalog->opened.backup->StrictLayout() && f < index.FamilyCount(); f++) {
		if (index.Family(f).container) {
			return false;
		}
	}
	BindFiles bound(data.catalog->Binding());
	if (!StatementWarmUpsPay()) {
		return false;
	}
	if (ReadsAheadLocally()) {
		return true;
	}
	for (const FileBinding *b = &data.catalog->Binding(); b; b = b->also) {
		for (size_t i = 0; b->files && i < b->files->Source().FileCount(); i++) {
			if (b->files->Source().IsRemote(i)) {
				return true;
			}
		}
	}
	return false;
}

//! Spec 097 task 10 (5, A): the extents of the table's partitions -- their units' IAM chains, read side by side, the
//! in-row unit's list kept for the scan (ListUnitPages), an off-row unit's count (UnitPageCache::PageCount) --, each
//! once, into `wanted`: as many as the pass's groups at most (the caller asks only of a pass within the samples' cap).
//! Nothing fails here but an interrupt: a chain that cannot be read is left out, and the scan meets it again in its own
//! words.
static void TableExtents(ClientContext &context, const ScanBindData &data, bool lob, bool row_overflow,
						 std::vector<ExtentId> &wanted) {
	const PageStore &store = *data.catalog->pages->store;
	std::vector<const SysAllocUnit *> units;
	for (const auto &p : data.entry->partitions) {
		for (const auto &u : data.entry->units) {
			const bool read = u.unit.type == 1 || (lob && u.unit.type == 2) || (row_overflow && u.unit.type == 3);
			if (u.unit.owner_id == p.rowset_id && read && !u.unit.first_iam.IsNull()) {
				units.push_back(&u.unit);
			}
		}
	}
	std::vector<std::vector<ExtentId>> found(units.size());
	std::vector<std::exception_ptr> interrupted(units.size());
	std::vector<std::function<void()>> jobs;
	for (size_t i = 0; i < units.size(); i++) {
		jobs.push_back([&, i]() {
			DirectReads direct;	 // for the file layer's cache, not a window of this thread's
			try {
				const SysAllocUnit &unit = *units[i];
				std::vector<ExtentId> &out = found[i];
				if (unit.type == 1) {
					auto pages = ListUnitPages(data, unit);
					for (const auto &page : *pages) {
						ExtentId x;
						x.file = page.file;
						x.extent = page.page / PAGES_PER_EXTENT;
						if (out.empty() || out.back().file != x.file || out.back().extent != x.extent) {
							out.push_back(x);
						}
					}
					return;
				}
				AuPages au = ReadIamChain(store, unit.first_iam, unit.auid);
				if (data.catalog->unit_pages) {
					data.catalog->unit_pages->PageCount(unit.auid, [&au]() { return au.PageCount(); });
				}
				for (const auto &run : au.extents) {
					for (uint32_t e = 0; e < run.count; e++) {
						ExtentId x;
						x.file = run.file;
						x.extent = run.first + e;  // a run counts extents
						out.push_back(x);
					}
				}
				for (const auto &page : au.single_pages) {
					ExtentId x;
					x.file = page.file;
					x.extent = page.page / PAGES_PER_EXTENT;
					out.push_back(x);
				}
			} catch (InterruptException &) {
				interrupted[i] = std::current_exception();
			} catch (...) {
				found[i].clear();  // the scan's own listing says it
				if (context.IsInterrupted()) {
					interrupted[i] = std::make_exception_ptr(InterruptException());	 // one back through ErrorData
				}
			}
		});
	}
	RunSideBySide(jobs);
	for (const auto &e : interrupted) {
		if (e) {
			std::rethrow_exception(e);
		}
	}
	for (const auto &f : found) {
		wanted.insert(wanted.end(), f.begin(), f.end());
	}
	std::sort(wanted.begin(), wanted.end());
	wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
}

//! Spec 097 task 10 (5, A): a scan of a table that is most of a searched pass has the pass swept while it reads (task
//! 6's automatic sweep, SweepWhenWanted, asked with the table's extents): read as ranges side by side, every group kept
//! as a sample, so each later unit's extents are placed with no probe and its blocks lie in the file layer's cache.
//! Before it, each read ahead's unit found its first block by a probe and then read it -- a round trip or two a unit,
//! about 13 cache blocks of a compressed pass in flight (DuckDB charges a job 16 MB at least): a 10 M row table over
//! MS_XPRESS read its 69 blocks in 14 rounds at 100 ms. Asked once `global.sweep_after` units are taken (SweepAfter)
//! and a task comes back for its second -- a LIMIT or an EXISTS ends with the first chunks, each task holding its first
//! --, on that task, while the others decode the units read ahead. Its extents: its partitions' units' IAM chains
//! (TableExtents), the off-row units' where the scan reads values there.
//! Asking fails nothing but an interrupt.
static void SweepForScan(ClientContext &context, const ScanBindData &data, bool lob, bool row_overflow) {
	BindFiles bound(data.catalog->Binding());
	std::vector<ExtentId> wanted;
	TableExtents(context, data, lob, row_overflow, wanted);
	if (!wanted.empty()) {
		SweepWhenWanted(data.catalog->pages->index, wanted);
	}
}

//! The scan's sweep, a task of its own executor.
class ScanSweepTask : public BaseExecutorTask {
public:
	ScanSweepTask(TaskExecutor &executor, std::function<void()> run)
		: BaseExecutorTask(executor), run_(std::move(run)) {}
	void ExecuteTask() override {
		run_();
	}
	string TaskType() const override {
		return "MSSQLBackupScanSweep";
	}

private:
	std::function<void()> run_;
};

//! SweepForScan in the background, a task of the scan's own ASYNC executor (`sweep_executor`): no task of the scan
//! waits for it, so a scan that ends (a LIMIT met, an error, a result closed) does not wait for the pass; the scan's
//! state stops it at its next wave as it goes (`read_ahead_stop`, SweepStopScope) and drains it, a sweep not started
//! not run. Its errors are dropped -- an interrupt too: the scan's own reads meet it. Asked once (`sweep_asked`).
static void ScheduleSweepForScan(ClientContext &context, const ScanBindData &data, ScanGlobalState &global) {
	const ScanBindData *bound = &data;	// outlives the scan's state, whose drain waits for this
	ClientContext *asked = &context;
	std::shared_ptr<std::atomic<bool>> stop = global.read_ahead_stop;
	const bool lob = global.sweep_lob;
	const bool row_overflow = global.sweep_row_overflow;
	global.sweep_executor = make_uniq<TaskExecutor>(context, TaskSchedulerType::ASYNC);
	global.sweep_executor->ScheduleTask(
		make_uniq<ScanSweepTask>(*global.sweep_executor, [bound, asked, stop, lob, row_overflow]() {
			if (stop->load(std::memory_order_relaxed)) {
				return;
			}
			SweepStopScope scope(stop.get());
			try {
				SweepForScan(*asked, *bound, lob, row_overflow);
			} catch (...) {
			}
		}));
}

//! Spec 097 task 10 (5, A): the units a scan takes before it asks for the sweep (SweepForScan) -- an eighth of the
//! units the catalog's count puts in the table, one at least and eight at most --, or 0, never: where the scan does not
//! read ahead (ReadAheadPays: a remote file whose reads are kept, side by side), a columnstore (its blobs read side by
//! side, 088 7b), a restored model (its lists are built anew each time, UnitPages over the recovered store), a
//! differential (its extents lie in its own passes and its full's, which the count would set against the full's
//! groups), or where the searched passes a sweep may read do not fit a quarter of memory_limit (SCAN_SWEEP_SHARE: the
//! file cache would let their blocks go before the scan read them again, every byte read twice) -- their bytes in the
//! file, a container's compressed blocks. No read here.
static uint64_t SweepAfter(ClientContext &context, const ScanBindData &data, const ScanGlobalState &state,
						   idx_t estimated_units) {
	constexpr uint64_t SCAN_SWEEP_SHARE = 4;
	constexpr uint64_t SWEEP_AFTER_UNITS = 8;
	if (!state.read_ahead || state.columnstore || data.recovered || !data.catalog->unit_pages) {
		return 0;
	}
	const PageIndex &index = data.catalog->pages->index;
	if (index.Base()) {
		return 0;
	}
	uint64_t bytes = 0;
	for (const IndexedPass *pass : index.SweepablePasses()) {
		if (pass->groups <= pass->search->MaxSamples()) {
			bytes += pass->search->Medium().End() - pass->search->Medium().Begin();
		}
	}
	const uint64_t max_memory = mssql::OperatorBudget(context);	 // spec 099 D9
	if (bytes == 0 || bytes > max_memory / SCAN_SWEEP_SHARE) {
		return 0;
	}
	return std::max<uint64_t>(1, std::min<uint64_t>(SWEEP_AFTER_UNITS, estimated_units / SWEEP_AFTER_UNITS));
}

//! Spec 101 part 2: a memory-optimized table's rows into `global`: its versions, what the log's tail did to its rows,
//! where the values stored off row that the scan reads lie.
void OpenInMemory(ClientContext &context, const ScanBindData &data, ScanGlobalState &global) {
	BindFiles bound(data.catalog->Binding());
	const std::string name = data.schema + "." + data.table;
	const CatalogTable &t = *data.entry;
	std::vector<InMemoryColumn> columns;
	for (int32_t id : global.staged) {
		for (const auto &c : t.columns) {
			if (c.column_id != id) {
				continue;
			}
			InMemoryColumn column;
			column.column_id = id;
			column.name = c.name;
			if (!InMemoryType::OfCatalog(c.system_type_id, c.precision, c.scale, c.max_length,
										 static_cast<int32_t>(c.collation_id), column.type)) {
				throw InvalidInputException("%s: %s.%s, of type %s in a memory-optimized table, is not read",
											data.function.c_str(), name, c.name, c.type_name);
			}
			columns.push_back(std::move(column));
		}
	}
	try {
		SerialSideBySide serial(data.max_threads == 1);
		const auto tables = StatementInMemory(context, data.catalog->opened);
		if (tables->Versions(t.object_id).empty()) {
			if (!tables->Dropped(t.object_id)) {
				throw FormatError("the In-Memory OLTP checkpoint describes no such table");
			}
			DUCKDB_LOG_WARNING(context,
							   "%s: %s was dropped in the backup's log tail: it has no rows (recovery := true reads "
							   "the catalog without it)",
							   data.function.c_str(), name);
		}
		const auto &headers = data.catalog->opened.backup->Headers();
		global.in_memory_held.reset(
			new ReservedBytes(BufferManager::GetBufferManager(context), "memory-optimized table " + name));
		global.in_memory_tail.reset(new LogTailReader(headers.LogTail()));
		ReservedBytes *held = global.in_memory_held.get();
		global.in_memory.reset(new InMemoryScan(
			tables, t.object_id, std::move(columns), InMemoryLogOf(headers, *global.in_memory_tail),
			[&context]() {
				if (context.IsInterrupted()) {
					throw InterruptException();
				}
			},
			[held](uint64_t bytes) { held->Hold(bytes); }));
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s: %s", data.function.c_str(), name, e.what());
	}
	for (const auto &column : global.in_memory->Unconverted()) {
		DUCKDB_LOG_WARNING(context,
						   "%s: %s: column %s: a conversion the reader does not have: read as NULL, the rows' "
						   "other columns read",
						   data.function.c_str(), name, column);
	}
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
	const auto &data = input.bind_data->Cast<ScanBindData>();
	if (CdRoundTripChecked()) {	 // test-only: what make test-backup-cd-roundtrip checks before its run
		DUCKDB_LOG_DEBUG(context,
						 "mssql_backup: %s.%s: every CD record read is written back and compared with its "
						 "stored bytes (MSSQL_TEST_BACKUP_CD_ROUNDTRIP)",
						 data.schema.c_str(), data.table.c_str());
	}
	// One read at a time under max_threads := 1, as the bind's open (the review of #725): D11's tail and pages (the
	// review of #736's rebase). Restore mode's tail and its whole model -- its warm-ups, an automatic sweep among
	// them (spec 097 task 6) -- are read at bind, under the bind's.
	SerialSideBySide serial(data.max_threads == 1);
	// Spec 090 restore mode: the tail read at bind (BindCoverage), acted on here as D11's status is.
	data.recovered = false;
	const std::string &not_recovered = data.not_recovered;
	if (data.recovery) {
		// Decided at bind (BindCoverage), where a table not recovered was bound against the copy's catalog.
		const std::string &why = data.unrecoverable;
		const FuzzyMode mode = FuzzyModeOf(context, data.fuzzy, data.function.c_str());
		RequireResolved(*data.catalog, data.schema + "." + data.table, mode, data.function.c_str(), true);
		if (!why.empty()) {
			if (mode == FuzzyMode::Error) {
				throw InvalidInputException(
					"%s: %s.%s is unrecoverable: %s (fuzzy := 'error'; under 'warn' it is read as "
					"the backup copied it)",
					data.function, data.schema, data.table, why);
			}
			if (mode == FuzzyMode::Warn) {
				DUCKDB_LOG_WARNING(context, "%s: %s.%s is unrecoverable, read as the backup copied it: %s",
								   data.function.c_str(), data.schema.c_str(), data.table.c_str(), why.c_str());
			}
		} else if (not_recovered.empty()) {
			data.recovered = true;
		}
	}
	// D11 (task 27): the table's status from the backup's log tail, acted on as fuzzy := says -- at init, not
	// bind: without recovery a DESCRIBE or an EXPLAIN reads no tail, and each EXECUTE says it once (review of #591: a
	// PREPARE and two EXECUTEs logged three WARNINGs). A recovered table is what RESTORE gives: no status to act on. An
	// unrecoverable one was said above.
	// A memory-optimized table's rows are RESTORE's without recovery too (its changes in the tail always applied).
	if (!data.entry->memory_optimized && !data.recovered && (!data.recovery || !not_recovered.empty())) {
		CheckStatementFuzzy(context, *data.catalog, BaseUnitsOf(*data.entry),
							data.entry->schema_name + "." + data.entry->name, data.schema + "." + data.table,
							FuzzyModeOf(context, data.fuzzy, data.function.c_str()), data.function.c_str(),
							not_recovered);
	}
	if (data.entry->rows_left_out) {
		const FuzzyMode mode = FuzzyModeOf(context, data.fuzzy, data.function.c_str());
		if (mode == FuzzyMode::Error) {
			throw InvalidInputException("%s: %s.%s: %s (fuzzy := 'error'; under 'warn' what the backup has is read)",
										data.function, data.schema, data.table, data.entry->reason);
		}
		// Rows not here are said at once; a page or a value not here when one is met.
		const auto &parts = data.entry->partitions;
		if (mode == FuzzyMode::Warn &&
			std::any_of(parts.begin(), parts.end(), [](const CatalogPartition &p) { return !p.left_out.empty(); })) {
			DUCKDB_LOG_WARNING(context, "%s: %s.%s: %s", data.function.c_str(), data.schema, data.table,
							   data.entry->reason);
		}
	}
	auto state = make_uniq<ScanGlobalState>();
	std::vector<int32_t> &staged = state->staged;
	for (idx_t c = 0; c < input.column_ids.size(); c++) {
		const column_t id = input.column_ids[c];
		if (id == PAGE_COLUMN) {
			state->page_output = c;
		} else if (id == RID_COLUMN) {
			state->rid_output = c;
		} else if (id == PAGE_LSN_COLUMN) {
			state->lsn_output = c;
		} else if (id == LOB_COLUMN) {
			state->lob_output = c;
		} else if (id == COLUMN_IDENTIFIER_EMPTY) {
			state->empty_outputs.push_back(c);
		} else if (id >= UNREAD_COLUMN_START && id - UNREAD_COLUMN_START < data.unread.size()) {
			const UnreadColumn &u = data.unread[id - UNREAD_COLUMN_START];
			if (u.column_id != 0) {
				staged.push_back(u.column_id);
				state->stager_outputs.push_back(c);
				continue;
			}
			throw InvalidInputException("%s: %s.%s.%s is not read: %s", data.function.c_str(), data.schema, data.table,
										u.name, u.reason);
		} else if (id < data.column_ids.size()) {
			staged.push_back(data.column_ids[id]);
			state->stager_outputs.push_back(c);
		} else {
			throw InternalException("%s: column id %llu is none of the scan's", data.function.c_str(),
									static_cast<unsigned long long>(id));
		}
	}
	if (data.entry->memory_optimized) {
		OpenInMemory(context, data, *state);
	} else if (data.entry->shape == TableShape::Columnstore) {
		ListColumnstorePieces(context, data, *state);
	}
	// D17: DuckDB's threads, or fewer when the call asks for fewer. The units are cut as they are claimed,
	// so their count is estimated from the catalog: a unit holds a vector's rows or more but for the
	// last of a partition (UNIT_PAGES, MAX_UNIT_PAGES), so a task beyond rows / vector + partitions
	// would find none. An unknown count bounds nothing.
	idx_t threads = static_cast<idx_t>(context.db->NumberOfThreads());
	if (data.max_threads != 0) {
		threads = std::min(threads, data.max_threads);
	}
	// Values stored off row: a LOB or row-overflow unit with pages (an IAM chain; review of #711: an empty one, of a
	// table whose values all fit in row, is none).
	bool off_row_units = false;
	for (const auto &u : data.entry->units) {
		off_row_units = off_row_units || ((u.unit.type == 2 || u.unit.type == 3) && !u.unit.first_iam.IsNull());
	}
	state->off_row_units = off_row_units;
	idx_t estimated_units = 64;	 // unknown: as many as puts SweepAfter at its most
	if (data.entry->row_count_known && data.entry->row_count >= 0) {
		state->row_count = data.entry->row_count;
		const idx_t units = static_cast<idx_t>(data.entry->row_count) / STANDARD_VECTOR_SIZE + 1 +
							static_cast<idx_t>(data.entry->partitions.size());
		estimated_units = units;
		// Where values lie off row its units are a task's share of its pages (UnitPagesOf), a vector's rows can be
		// gigabytes (measured: 10,000 rows of 24 KB values held to 6 tasks of 16): a task beyond its rows -- a unit
		// holds a page at least, a page a row -- would find none.
		threads = std::min(threads, off_row_units ? static_cast<idx_t>(data.entry->row_count) +
														static_cast<idx_t>(data.entry->partitions.size())
												  : units);
	}
	if (state->in_memory) {
		threads = std::min<idx_t>(threads, state->in_memory->Units());
	}
	state->max_threads = std::max<idx_t>(1, threads);
	if (ReadAheadPays(data, *state)) {
		state->read_ahead = ScanReadAhead::Create(context);	 // null under read_ahead_depth 0, or with no ASYNC threads
	}
	state->leaves_ahead = LeavesAheadPay(context, data);
	// D17: the call's max_memory, DuckDB's memory_limit at most; half of it for the reservations -- the gate, past
	// which a reservation alone is refused (spec 099 D11: memory_limit, never the operator budget: a row the operator
	// budget cannot hold but memory_limit can is read whole). The sizes the scan picks -- a chunk's reservation, the
	// off-row extents -- come from the operator budget within it (D9, DQ-5).
	auto &buffers = BufferManager::GetBufferManager(context);
	const idx_t limit = buffers.GetMaxMemory();
	state->max_memory = data.max_memory == 0 ? limit : std::min(limit, data.max_memory);
	// A chunk's reservation (§ Resources, decode staging): what the stager holds -- its fixed part, and
	// twice a row's variable values (buffers grow by doubling) -- and the virtual values, for a vector of
	// the widest rows, or CHUNK_RESERVATION_BYTES with the chunk closing on what it staged; never past
	// the budget unless one row is (then refused by name at the first chunk).
	RecordStager probe(*data.entry, state->staged, data.Forms());
	// Values off row the scan reads: a large value's on the LOB units (a MAX type, text, ntext, image), any
	// variable-length one's on the row-overflow units. The `_mssql_lob` column maps trees, their leaves not read.
	state->sweep_row_overflow = off_row_units && probe.HasVarColumns();
	for (int32_t id : state->staged) {
		for (const auto &c : data.entry->columns) {
			if (c.column_id == id &&
				(c.max_length < 0 || c.system_type_id == 34 || c.system_type_id == 35 || c.system_type_id == 99)) {
				state->sweep_lob = off_row_units;
			}
			if (c.column_id == id && c.max_length < 0) {
				state->max_values = off_row_units;
			}
		}
	}
	state->sweep_after = SweepAfter(context, data, *state, estimated_units);
	const uint64_t fixed = probe.FixedStagingBytes();
	const uint64_t virtual_row = VirtualRowBytes(*state);
	const uint64_t row = 2 * probe.VarRowBytes() + virtual_row;
	const uint64_t budget = state->max_memory / 2;
	const uint64_t sizing = std::min<uint64_t>(state->max_memory, mssql::OperatorBudget(context)) / 2;
	const uint64_t vector = fixed + STANDARD_VECTOR_SIZE * row;
	uint64_t chunk = std::min(vector, std::max(CHUNK_RESERVATION_BYTES, fixed + row));
	chunk = std::min(chunk, std::max(sizing, fixed + row));
	// Spec 097 D8: the extents a chunk's values stored off row are read from (ScanLocalState::OffRowExtents),
	// reserved with the chunk where the table has units such values lie in -- the reservation is of the blocks.
	// As many as half the budget past the chunk leaves room for (the rest for the values themselves), up to SLOTS;
	// none under a budget a chunk fills: each page then read alone, as before.
	constexpr uint64_t EXTENT_BYTES = static_cast<uint64_t>(PAGES_PER_EXTENT) * PAGE_SIZE;
	const uint64_t room = sizing > chunk ? (sizing - chunk) / 2 : 0;
	state->off_row_slots =
		off_row_units
			? static_cast<size_t>(std::min<uint64_t>(ScanLocalState::OffRowExtents::SLOTS, room / EXTENT_BYTES))
			: 0;
	state->off_row_slot_bytes = state->off_row_slots * EXTENT_BYTES;
	state->chunk_bytes = chunk + state->off_row_slot_bytes;
	state->budget = budget;
	state->chunk_allowance = chunk < vector ? chunk - fixed : 0;  // the staging's, the extents apart
	state->virtual_row = virtual_row;
	BufferManager *manager = &buffers;
	state->gate = make_uniq<ReservationGate>(
		budget,
		[manager](uint64_t bytes, std::string &why) {
			try {
				manager->ReserveMemory(bytes);
				return true;
			} catch (OutOfMemoryException &e) {
				why = ErrorData(e).RawMessage();
				return false;
			}
		},
		[manager](uint64_t bytes) { manager->FreeReservedMemory(bytes); });
	return std::move(state);
}

void ReadThroughExtents(const PageStore &store, ScanLocalState::OffRowExtents &e, const PagePointer &at, Page &out,
						const char *what);

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &execution, TableFunctionInitInput &input,
											  GlobalTableFunctionState *global_state) {
	const auto &data = input.bind_data->Cast<ScanBindData>();
	const auto &global = global_state->Cast<ScanGlobalState>();
	auto local = make_uniq<ScanLocalState>();
	local->pending_warned = &global.pending_warned;
	local->unreadable_warned = &global.unreadable_warned;
	local->stager = make_uniq<RecordStager>(*data.entry, global.staged, data.Forms());
	local->stager->LimitBytes(global.chunk_allowance, global.virtual_row);
	const PageStore &store = data.Store();
	const std::string fragment = "a fragment of a value of " + data.schema + "." + data.table + " stored off row";
	// A value's walk asks for interruption every 256 fragments: one 2 GiB value is about 267,000 of
	// them, read between two of the scan's own checks (NextPage's, per in-row page; review of S3). Once asked and
	// interrupted, every later fragment throws: a value's map ahead of its walk (LeavesReadAhead) drops what it meets,
	// and the walk would read 256 more first (the review of #744).
	ClientContext *context = &execution.client;
	auto fetched = std::make_shared<uint32_t>(0);
	auto interrupted = std::make_shared<bool>(false);
	const ScanBindData *bound = &data;
	auto extents = local->off_row_extents;
	extents->count = global.off_row_slots;
	local->off_row_fetch = [&store, fragment, context, fetched, interrupted, bound, extents](const PagePointer &at,
																							 Page &out) {
		if (*interrupted || ((++*fetched & 255) == 0 && context->IsInterrupted())) {
			*interrupted = true;
			throw InterruptException();
		}
		try {
			ReadThroughExtents(store, *extents, at, out, fragment.c_str());
		} catch (ZeroCopyError &e) {
			ThrowPendingOrFormat(*context, bound->catalog->opened, e);
		}
	};
	local->stager->MapOffRow(global.lob_output != DConstants::INVALID_INDEX);
	if (global.leaves_ahead) {
		local->stager->ReadLeavesAhead(
			LeavesAheadFor(execution.client, store, data.max_threads, global.said_leaves_error));
	}
	// A value stored off row on a Pending page, as the policy treats an in-row one: NULL under 'warn'
	// (said once a table and scan) and 'ignore', the scan refused under 'error' (review of #591).
	local->stager->PendingValuesAsNull(FuzzyModeOf(execution.client, data.fuzzy, data.function.c_str()) !=
									   FuzzyMode::Error);
	return std::move(local);
}

// Page `at` through the task's extents (ScanLocalState::OffRowExtents): its extent read once while the chunk needs
// it (ReadIn answers as ReadLive does; a page that is not live, ReadLive's own refusal naming `what`). With no room
// reserved for them, the page alone.
void ReadThroughExtents(const PageStore &store, ScanLocalState::OffRowExtents &e, const PagePointer &at, Page &out,
						const char *what) {
	if (e.count == 0) {
		store.ReadLive(at.file, at.page, out, what);
		return;
	}
	const uint32_t first = at.page - at.page % PAGES_PER_EXTENT;
	size_t pick = 0;
	bool held = false;
	for (size_t i = 0; i < e.count; i++) {
		if (e.slots[i].copied && e.slots[i].file == at.file && e.slots[i].first == first) {
			pick = i;
			held = true;
			break;
		}
		if (!e.slots[i].copied || e.used[i] < e.used[pick]) {
			pick = i;
		}
	}
	e.used[pick] = ++e.clock;
	if (!held && !store.LoadExtent(at.file, at.page, e.slots[pick])) {
		// Not live: LoadExtent left the slot as it was, still valid (review of #711).
		store.ReadLive(at.file, at.page, out, what);  // its refusal, named
		return;
	}
	if (!store.ReadIn(e.slots[pick], at.page, out)) {
		store.ReadLive(at.file, at.page, out, what);
	}
}

// The next unit into `local`; false when every partition is cut. Cut under the claim lock, in
// partition order, then page order, with batch indexes in that order: each task's only grow, as
// DuckDB requires, and DuckDB can give the single-threaded order back where order is kept. The
// partition the next unit needs is listed here (its IAM chain walked), by the task that claims it.
// The walk is I/O under the shared lock, once per partition, on purpose: the units are cut in order,
// so every task waiting on the lock needs this very list for its next unit too. Outside the lock it
// would be walked by each of them, or they would wait on a "being listed" mark instead -- the same
// wait. Tasks holding a unit keep decoding meanwhile; they take the lock only when it is read
// (review of #553).
//! A page taken into use while the backup ran (or one that did not decrypt) met by a columnstore's read, by the
//! scan's policy as a rowstore page is (NextPage): refused under fuzzy := 'error'; else what holds it -- `passed`, a
//! rowgroup's rest or a delete bitmap's page -- passed over, said once a scan (under 'warn'; a page that did not
//! decrypt under any policy).
void PassOverPending(ClientContext &context, const ScanBindData &data, const ScanGlobalState &global,
					 PendingPageError &e, const std::string &passed) {
	const FuzzyMode mode = FuzzyModeOf(context, data.fuzzy, data.function.c_str());
	if (mode == FuzzyMode::Error) {
		throw InvalidInputException(
			"%s: %s.%s: %s (fuzzy := 'error'; under 'warn' the table's other rowgroups are read)",
			data.function.c_str(), data.schema, data.table, e.what());
	}
	if (dynamic_cast<UnreadablePageError *>(&e)) {
		if (!global.unreadable_warned.exchange(true)) {
			DUCKDB_LOG_WARNING(context,
							   "%s: %s.%s: %s; %s is not read, the table's others are (any further such page of the "
							   "table is passed over without another WARNING)",
							   data.function.c_str(), data.schema, data.table, e.what(), passed);
		}
		return;
	}
	if (mode == FuzzyMode::Warn && !global.pending_warned.exchange(true)) {
		DUCKDB_LOG_WARNING(
			context,
			"%s: %s.%s: %s; %s is not read, the rest of the table is (a fuzzy backup: recovery := true replays "
			"the tail; any further such page of the table is passed over without another WARNING)",
			data.function.c_str(), data.schema, data.table, e.what(), passed);
	}
}

//! Under global.claim: the next partition to cut units from, its pages listed (BuildPartition); false when none is
//! left.
bool NextPartitionLocked(const ScanBindData &data, ScanGlobalState &global) {
	while (global.next_partition < data.entry->partitions.size() &&
		   !data.entry->partitions[global.next_partition].left_out.empty()) {
		global.next_partition++;  // not in the backup: said once, at init
	}
	if (global.next_partition >= data.entry->partitions.size()) {
		return false;
	}
	const CatalogPartition &p = data.entry->partitions[global.next_partition++];
	global.cutting = std::make_shared<const PartitionCursor>(BuildPartition(data, p));
	global.cut_page = 0;
	global.unit_pages =
		UnitPagesOf(p.rows, global.cutting->pages->size(), OffRowPages(data, *global.cutting), global.max_threads);
	return true;
}

//! Under global.claim, a partition's pages left to cut: its next unit into `unit`.
void CutLocked(ScanGlobalState &global, UnitAhead &unit) {
	unit.cursor = global.cutting;
	unit.next_page = global.cut_page;
	unit.end_page = std::min(global.cutting->pages->size(), global.cut_page + global.unit_pages);
	global.cut_page = unit.end_page;
}

//! The task reads `unit`, of batch index `batch`, from its first page.
void TakeUnit(ScanLocalState &local, const UnitAhead &unit, idx_t batch) {
	local.cursor = unit.cursor;
	local.batch = batch;
	local.next_page = unit.next_page;
	local.end_page = unit.end_page;
	local.have_page = false;
	local.have_unit = true;
	const RowsetLayout &layout = *local.cursor->layout;
	if (local.layout != &layout) {
		local.stager->UseLayout(layout);
		local.layout = &layout;
		// The columns a compressed row's values are read for: the projected ones and _mssql_rid's (its
		// key and uniquifier, also named in a refusal's words).
		local.stager->MarkNeeded(local.cd_needed);
		for (size_t k : local.cursor->key) {
			local.cd_needed[k] = true;
		}
		if (local.cursor->has_uniquifier) {
			local.cd_needed[local.cursor->uniquifier] = true;
		}
	}
	// Every claim: partitions sharing a layout have units of their own; a columnstore's delta store's values carry
	// a prefix (spec 088).
	local.stager->UseOffRow(&local.off_row_fetch, local.cursor->off_row);
	local.stager->UseValuePrefix(local.cursor->delta_store);
}

bool ClaimUnitAhead(ClientContext &context, const ScanBindData &data, ScanGlobalState &global, ScanLocalState &local);

bool ClaimUnit(ClientContext &context, const ScanBindData &data, ScanGlobalState &global, ScanLocalState &local) {
	if (global.read_ahead) {
		return ClaimUnitAhead(context, data, global, local);
	}
	std::lock_guard<std::mutex> guard(global.claim);
	if (global.in_memory) {
		if (global.next_in_memory_unit >= global.in_memory->Units()) {
			return false;
		}
		local.in_memory_unit = global.next_in_memory_unit++;
		local.batch = global.next_batch++;
		local.have_unit = true;
		return true;
	}
	local.compressed = false;
	local.rowgroup.reset();
	local.bitmap.reset();
	while (!global.cutting || global.cut_page >= global.cutting->pages->size()) {
		global.cutting.reset();
		if (global.columnstore) {
			// Spec 088 (D4): the next piece, a COMPRESSED rowgroup (a unit of its own) or a delta store (cut below).
			if (global.next_piece >= global.pieces.size()) {
				return false;
			}
			const size_t at = global.next_piece++;
			const ScanGlobalState::ColumnstorePiece &piece = global.pieces[at];
			const auto &ip = global.columnstore_index->partitions[piece.index_partition];
			if (piece.delta) {
				global.cutting = std::make_shared<const PartitionCursor>(
					BuildDeltaCursor(data, data.entry->partitions[piece.partition], *piece.delta, ip));
				global.cut_page = 0;
				global.unit_pages = UNIT_PAGES;
				continue;
			}
			// Its partition's delete bitmap, read by the task that claims the partition's first rowgroup: I/O under
			// the shared lock, once a partition, as a partition's IAM walk is (every waiting task needs it too).
			auto &bitmap = global.bitmaps[piece.index_partition];
			if (!bitmap) {
				const PageStore &store = data.Store();
				const std::string what = data.schema + "." + data.table + "'s delete bitmap";
				// Its pages by the scan's policy: one taken into use while the backup ran holds deletes the copy has
				// not (the tail has them): passed over under 'warn' / 'ignore', the rows read as of the copy. A
				// recovered one's (spec 090 PR 4: its records redone) as the rowstore's pages are: a page the tail
				// last laid out for no rows -- the interior page its root's split leaves -- is passed over, not
				// taken for one the copy missed (measured: columnstore_window's cs_bitmap_split, refused under
				// fuzzy := 'error' without it).
				columnstore::DeleteBitmap::PageReader read = [&](const SysAllocUnit &unit, const PagePointer &at,
																 Page &out) {
					try {
						try {
							return ReadUnitDataPage(store, unit, at, what, out);
						} catch (ZeroCopyError &e) {
							ThrowPendingOrFormat(context, data.catalog->opened, e);
						}
					} catch (PendingPageError &e) {
						if (data.recovered && !dynamic_cast<UnreadablePageError *>(&e) &&
							data.Store().Recovered()->Meta().rowless.count(RecoveredPages::Key(at.file, at.page))) {
							return false;
						}
						PassOverPending(context, data, global, e, "a page of its delete bitmap");
					}
					return false;
				};
				bitmap = std::make_shared<const columnstore::DeleteBitmap>(
					columnstore::DeleteBitmap::Read(store, *data.catalog->tables, data.entry->object_id,
													ip.delete_bitmap, data.schema + "." + data.table, read));
			}
			local.compressed = true;
			local.piece = at;
			local.bitmap = bitmap;
			local.notes_said = 0;
			local.cursor.reset();
			local.batch = global.next_batch++;
			local.have_unit = true;
			return true;
		}
		if (!NextPartitionLocked(data, global)) {
			return false;
		}
	}
	UnitAhead unit;
	CutLocked(global, unit);
	TakeUnit(local, unit, global.next_batch++);
	return true;
}

//! Spec 097 task 4 part 2: the blocks of `unit`'s extents read ahead of its decode, on DuckDB's ASYNC pool, into the
//! file layer's cache (ReadAheadPays: kept there for the decode that follows), located as the decode locates them and
//! not decoded (PageStore::PrefetchExtent): each extent once, for its first live page the unit lists, as NextPage
//! reads it. Under recovery := true through the recovered store (spec 090 C3): an extent whose live pages are all
//! recovery's, which the scan does not read, is not read ahead.
unique_ptr<AsyncTask> UnitReads(ClientContext &context, const ScanBindData &data, const ScanGlobalState &global,
								const UnitAhead &unit) {
	constexpr idx_t EXTENT_BYTES = static_cast<idx_t>(PAGES_PER_EXTENT) * PAGE_SIZE;
	const idx_t bytes = (unit.end_page - unit.next_page + PAGES_PER_EXTENT - 1) / PAGES_PER_EXTENT * EXTENT_BYTES;
	std::shared_ptr<OpenedCatalog> catalog = data.catalog;
	const PageStore *store_read = &data.Store();
	const auto table_recovery = data.table_recovery;  // the store's owners, alive while it is read
	const auto stage = data.stage;
	std::shared_ptr<std::atomic<bool>> stop = global.read_ahead_stop;
	ClientContext *asked = &context;  // outlives the reads: the scan's drain waits for them
	const UnitAhead pages = unit;
	return make_uniq<CallbackAsyncTask>(
		[catalog, store_read, table_recovery, stage, stop, asked, pages]() {
			BindFiles bound(catalog->Binding());
			const PageStore &store = *store_read;
			PrefetchCursor cursor;
			bool have = false;
			PagePointer last;
			for (size_t i = pages.next_page; i < pages.end_page; i++) {
				const PagePointer &at = (*pages.cursor->pages)[i];
				if (have && last.file == at.file && last.page / PAGES_PER_EXTENT == at.page / PAGES_PER_EXTENT) {
					continue;
				}
				if (stop->load(std::memory_order_relaxed) || asked->IsInterrupted()) {
					return;	 // the scan ended or was interrupted: nothing past here is read for it
				}
				try {
					if (store.PrefetchExtent(at.file, at.page, cursor)) {
						last = at;
						have = true;
					}
				} catch (...) {
					// The decode reads it again and says what it meets there; not tried again for its other pages.
					last = at;
					have = true;
				}
			}
		},
		bytes);
}

//! Spec 097 task 4 part 2: the next unit cut as a read-ahead job (ScanReadAhead's producer), its reads scheduled.
//! A partition's listing that fails (an IAM chain, a unit) is the scan's error as Execute words it: ScanReadAhead keeps
//! the producer's error and every task waiting on it throws that one, so it is the same, named error for all (the
//! review of task 4 part 2: a FormatError came back from the others untyped, its words raced).
unique_ptr<UnitJob> ProduceUnitJob(ClientContext &context, const ScanBindData &data, ScanGlobalState &global,
								   vector<unique_ptr<AsyncTask>> &reads) {
	auto job = make_uniq<UnitJob>();
	try {
		std::lock_guard<std::mutex> guard(global.claim);
		while (!global.cutting || global.cut_page >= global.cutting->pages->size()) {
			global.cutting.reset();
			if (!NextPartitionLocked(data, global)) {
				return nullptr;
			}
		}
		CutLocked(global, *job);
		job->batch_index = global.next_batch++;	 // dense from 0 in claim order, as ScanReadAhead admits jobs
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", data.function.c_str(), e.what());
	}
	reads.push_back(UnitReads(context, data, global, *job));
	return job;
}

//! ClaimUnit through the read-ahead: the next unit whose reads are done; false when none is left, or when the task
//! parked (local.job, the call BLOCKED) until they are -- the next call takes it.
bool ClaimUnitAhead(ClientContext &context, const ScanBindData &data, ScanGlobalState &global, ScanLocalState &local) {
	ScanReadAhead &ahead = *global.read_ahead;
	if (local.job) {
		ahead.WaitForJob(*local.job);  // resumed: its reads are done
	} else {
		unique_ptr<ScanReadAheadJob> claimed;
		const ScanReadAheadAcquire got = ahead.AcquireJob(
			context, *local.input,
			[&](vector<unique_ptr<AsyncTask>> &reads) -> unique_ptr<ScanReadAheadJob> {
				return ProduceUnitJob(context, data, global, reads);
			},
			claimed);
		if (got == ScanReadAheadAcquire::EXHAUSTED) {
			return false;
		}
		local.job = unique_ptr_cast<ScanReadAheadJob, UnitJob>(std::move(claimed));
		if (got == ScanReadAheadAcquire::PARKED) {
			return false;
		}
	}
	TakeUnit(local, *local.job, local.job->batch_index);
	local.job.reset();
	// Spec 097 task 10 (5, A): asked by a task that comes back for a second unit: a LIMIT or an EXISTS ends with the
	// first chunks, each task holding its first unit, and none comes back.
	local.units_taken++;
	const uint64_t taken = global.units_taken.fetch_add(1) + 1;
	const uint64_t second = scan_sweep_at_first_unit.load(std::memory_order_relaxed) ? 1 : 2;
	if (global.sweep_after != 0 && local.units_taken >= second && taken >= global.sweep_after &&
		!global.sweep_asked.exchange(true)) {
		ScheduleSweepForScan(context, data, global);
	}
	return true;
}

OperatorPartitionData PartitionData(ClientContext &, TableFunctionGetPartitionInput &input) {
	if (input.partition_info.RequiresPartitionColumns()) {
		throw InternalException("%s: partition columns are not supported", FUNCTION);
	}
	return OperatorPartitionData(input.local_state->Cast<ScanLocalState>().batch);
}

double Progress(ClientContext &, const FunctionData *, const GlobalTableFunctionState *global_state) {
	const auto &global = global_state->Cast<ScanGlobalState>();
	if (global.row_count < 0) {
		return -1;	// no count to measure against
	}
	// The rows of the rowgroups the query's filters ruled out (task 7c) are none to read.
	const int64_t rows = global.row_count - static_cast<int64_t>(std::min<uint64_t>(
												global.ruled_out_rows, static_cast<uint64_t>(global.row_count)));
	if (rows == 0) {
		return 100.0;
	}
	// The catalog's count is approximate: capped, never past the end.
	const double done = static_cast<double>(global.rows_read.load()) / static_cast<double>(rows);
	return 100.0 * std::min(1.0, done);
}

std::string PageKey(const PagePointer &p) {
	char buf[16];
	snprintf(buf, sizeof(buf), "01%04X%08X", static_cast<unsigned>(p.file), static_cast<unsigned>(p.page));
	return buf;
}

void PutU16(std::string &out, uint16_t v) {
	out.push_back(static_cast<char>(v & 0xFF));
	out.push_back(static_cast<char>(v >> 8));
}

void PutU32(std::string &out, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
	}
}

void PutU64(std::string &out, uint64_t v) {
	for (int i = 0; i < 8; i++) {
		out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
	}
}

}  // namespace

// Spec 088 D3: a compressed tuple's _mssql_rid, 0x02 ‖ u64 columnstore rowset ‖ u32 rowgroup ‖ u32 tuple.
std::string CompressedRowId(uint64_t columnstore, int32_t rowgroup, uint32_t tuple) {
	std::string rid;
	rid.push_back('\x02');
	PutU64(rid, columnstore);
	PutU32(rid, static_cast<uint32_t>(rowgroup));
	PutU32(rid, tuple);
	return rid;
}

// _mssql_rid (D8): a heap row's place before it moved (its own, or a forwarded record's back pointer),
// 0x00 ‖ u32 page ‖ u16 file ‖ u16 slot; a clustered row 0x01 ‖ per key column in ordkey order u16
// length ‖ its stored bytes (0xFFFF for NULL; a bit as one byte 0 / 1) ‖ u32 uniquifier when the index
// is not unique (0 when absent). No partition number, which SPLIT / MERGE renumber: a partitioned
// clustered index carries its partitioning column as a key column (measured, 2022: added by the server
// to a non-unique index on another column, ordkey 2 of 3), so rows of two partitions differ in it.
// `at`: where the row lives, a forwarded record's place before it moved (its back pointer).
std::string RowId(const ScanBindData &data, const PartitionCursor &cursor, const RowRecord &row,
				  const RowLocation &at) {
	std::string rid;
	const RowsetLayout &layout = *cursor.layout;
	if (cursor.delta_store) {
		// Spec 088 D3: a columnstore's delta-store row, 0x03 ‖ u64 columnstore rowset ‖ u32 rowgroup ‖ its hidden key's
		// stored bytes (rscolid 0, the B-tree's key).
		const ValueRef key = row.Locate(layout, cursor.hidden_key);
		if (key.state != ValueState::Inline) {
			throw FormatError("backup: " + layout.table + "'s delta store row has no hidden key in the row");
		}
		rid.push_back('\x03');
		PutU64(rid, cursor.columnstore_rowset);
		PutU32(rid, static_cast<uint32_t>(cursor.rowgroup));
		rid.append(reinterpret_cast<const char *>(key.data), key.size);
		return rid;
	}
	if (data.entry->shape == TableShape::Heap) {
		rid.push_back('\x00');
		PutU32(rid, at.page.page);
		PutU16(rid, at.page.file);
		PutU16(rid, at.slot);
		return rid;
	}
	rid.push_back('\x01');
	for (size_t k : cursor.key) {
		const ValueRef v = row.Locate(layout, k);
		const PhysicalColumn &c = layout.columns[k];
		if (v.state == ValueState::Null) {
			PutU16(rid, 0xFFFF);
			continue;
		}
		if (v.state == ValueState::OffRow) {
			throw FormatError("backup: " + layout.table + "." + c.name +
							  ", a key column, holds a value stored off row");
		}
		if (c.xtype == XTYPE_BIT && v.state == ValueState::Inline) {
			// A compressed row's bit is put in its byte as the uncompressed record holds it (CdRow).
			if (!row.cd && c.offset <= 0) {
				throw FormatError("backup: " + layout.table + "." + c.name +
								  ", a bit key column, is not at a fixed offset");
			}
			PutU16(rid, 1);
			rid.push_back(static_cast<char>((v.data[0] >> c.bit_position) & 1));
			continue;
		}
		if (v.size >= 0xFFFF) {
			// 0xFFFF is NULL's length: a value that long is named rather than taken for one (as the
			// catalog's rid; review of #549).
			throw FormatError("backup: " + layout.table + "." + c.name + ", a key column, holds a value of " +
							  std::to_string(v.size) + " bytes, past what _mssql_rid encodes");
		}
		PutU16(rid, static_cast<uint16_t>(v.size));
		rid.append(reinterpret_cast<const char *>(v.data), v.size);
	}
	if (cursor.has_uniquifier) {
		const ValueRef u = row.Locate(layout, cursor.uniquifier);
		uint32_t value = 0;
		if (u.state == ValueState::Inline && u.size == 4) {
			value = static_cast<uint32_t>(u.data[0]) | (static_cast<uint32_t>(u.data[1]) << 8) |
					(static_cast<uint32_t>(u.data[2]) << 16) | (static_cast<uint32_t>(u.data[3]) << 24);
		} else if (u.state == ValueState::Inline && u.size != 0) {
			throw FormatError("backup: " + layout.table + "'s uniquifier holds " + std::to_string(u.size) +
							  " bytes, not 0 or 4");
		} else if (u.state == ValueState::OffRow || u.state == ValueState::Default) {
			// Absent (an empty or missing variable column) is 0; stored off row or as an added default
			// it is no uniquifier the reader knows: named, not taken for 0.
			throw FormatError("backup: " + layout.table + "'s uniquifier is stored " +
							  (u.state == ValueState::OffRow ? "off row" : "as a default"));
		}
		PutU32(rid, value);
	}
	return rid;
}

namespace {

// The next live data page of the unit into local.page; false when the unit has no more.
bool NextPage(ClientContext &context, const ScanBindData &data, ScanLocalState &local) {
	const PageStore &store = data.Store();
	while (local.next_page < local.end_page) {
		// A unit of pages with no live row (ghosts, freed pages) is walked here without a row to return:
		// Ctrl-C is asked page by page.
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		const PagePointer at = (*local.cursor->pages)[local.next_page++];
		try {
			try {
				const std::string table = data.schema + "." + data.table;
				const uint32_t first = at.page - at.page % PAGES_PER_EXTENT;
				if (!local.have_extent || local.extent.file != at.file || local.extent.first != first) {
					local.have_extent = false;
					try {
						if (!store.LoadExtent(at.file, at.page, local.extent)) {
							continue;  // not live: in one of the unit's extents, not in use
						}
					} catch (FormatError &e) {
						e.AddContext(" (reading " + table + ")");
						throw;
					}
					local.have_extent = true;
				}
				if (!ReadUnitDataPageIn(store, local.extent, *local.cursor->unit, at, table, local.page)) {
					continue;
				}
			} catch (ZeroCopyError &e) {
				ThrowPendingOrFormat(context, data.catalog->opened, e);
			}
		} catch (PendingPageError &e) {
			// Spec 090: a recovered table's row pages are all among the recovered pages -- redo lays out every page
			// the tail puts its rows on, or makes the table unrecoverable --, so a page taken into use while the
			// backup ran that recovery holds no state of had none of its rows changed in the tail: an index's
			// interior page a split laid out (no row record; D2 redoes none of those), or an empty page. Passed over
			// (fixture load_full on 2022, the oracle lane: a scan with fuzzy := 'error' was refused on one). Only a
			// page the tail last laid out for no rows (RecoveredPages::rowless: an index's interior or nonclustered
			// leaf page, an IAM page); a bulk operation's page, or one that does not decrypt, is no such page (review
			// of #724).
			if (data.recovered && !dynamic_cast<UnreadablePageError *>(&e) &&
				data.Store().Recovered()->Meta().rowless.count(RecoveredPages::Key(at.file, at.page))) {
				continue;
			}
			// A page that became live while the backup ran: its rows are in the log tail only (spec 090
			// replays it). Until then the table's other pages are read as of the copy, as every fuzzy table
			// is -- what was committed when the backup began is in them -- and the page is named: refused
			// under fuzzy := 'error', said under 'warn', passed over under 'ignore'.
			const FuzzyMode mode = FuzzyModeOf(context, data.fuzzy, data.function.c_str());
			if (mode == FuzzyMode::Error) {
				throw InvalidInputException(
					"%s: %s.%s: %s (fuzzy := 'error'; under 'warn' the table's other pages "
					"are read)",
					data.function.c_str(), data.schema, data.table, e.what());
			}
			// A page that does not decrypt (review of #670) is no fuzziness: said under 'ignore' too, once a scan.
			if (dynamic_cast<UnreadablePageError *>(&e)) {
				if (local.unreadable_warned && !local.unreadable_warned->exchange(true)) {
					DUCKDB_LOG_WARNING(context,
									   "%s: %s.%s: %s; its rows are not read, the table's other pages are (any "
									   "further such page of the table is passed over without another WARNING)",
									   data.function.c_str(), data.schema, data.table, e.what());
				}
				continue;
			}
			// One WARNING per table and scan, as for the table's status (review of #591): the first page met.
			if (mode == FuzzyMode::Warn && local.pending_warned && !local.pending_warned->exchange(true)) {
				DUCKDB_LOG_WARNING(context,
								   "%s: %s.%s: %s; its rows are not read, the table's other pages are (a fuzzy "
								   "backup: recovery := true replays the tail; any further such page of the table is "
								   "passed over without another WARNING)",
								   data.function.c_str(), data.schema, data.table, e.what());
			}
			continue;
		}
		const uint16_t slots = local.page.header.slot_count;
		if (static_cast<size_t>(slots) * 2 + PAGE_HEADER_SIZE > PAGE_SIZE) {
			throw FormatError("backup: page " + at.ToString() + " has " + std::to_string(slots) +
							  " slots, more than an 8 KB page holds");
		}
		local.offsets.assign(slots, 0);
		std::vector<uint16_t> live;
		for (uint16_t s = 0; s < slots; s++) {
			const size_t pos = PAGE_SIZE - 2 - 2 * static_cast<size_t>(s);
			const uint16_t offset = static_cast<uint16_t>(local.page.bytes[pos] | (local.page.bytes[pos + 1] << 8));
			if (offset >= PAGE_HEADER_SIZE) {
				local.offsets[s] = offset;
				live.push_back(offset);
			}
		}
		// Two slots at one record would hand its row out twice.
		std::sort(live.begin(), live.end());
		if (std::adjacent_find(live.begin(), live.end()) != live.end()) {
			throw FormatError("backup: page " + at.ToString() + " has two slots pointing to one record");
		}
		// Where each slot's record must end: the next record's start, or the slot array (records lie
		// apart, as PageRows checks for the system tables; review of #549). Checked per record in Execute
		// against RecordView::End, with no second read of the record.
		local.bounds.assign(slots, 0);
		const uint16_t slot_array = static_cast<uint16_t>(PAGE_SIZE - 2u * slots);
		for (uint16_t s = 0; s < slots; s++) {
			if (local.offsets[s] != 0) {
				auto next = std::upper_bound(live.begin(), live.end(), local.offsets[s]);
				local.bounds[s] = next == live.end() ? slot_array : *next;
			}
		}
		// PAGE compression (spec 086 PR 2): a page with header flag 0x80 holds its compression information at
		// offset 96, which every record follows; a page without it is a ROW page of the rowset.
		local.page_ci.present = false;
		if (local.cursor->layout->compression == 2 && (local.page.header.type_flags & 0x80)) {
			ReadPageCompression(local.page.bytes.data(), PAGE_SIZE, slot_array, data.table.c_str(), local.page_ci);
			if (!live.empty() && live.front() < local.page_ci.end) {
				throw FormatError("backup: page " + at.ToString() + " has a record at offset " +
								  std::to_string(live.front()) + " inside its compression information (to " +
								  std::to_string(local.page_ci.end) + ")");
			}
		}
		local.next_slot = 0;
		local.have_page = true;
		return true;
	}
	return false;
}

void WriteVirtual(const ScanGlobalState &global, ScanLocalState &local, DataChunk &output, idx_t count) {
	if (global.page_output != DConstants::INVALID_INDEX) {
		Vector &v = output.data[global.page_output];
		auto *out = FlatVector::GetDataMutable<string_t>(v);
		for (idx_t i = 0; i < count; i++) {
			out[i] = StringVector::AddString(v, local.page_keys[i]);
		}
	}
	if (global.rid_output != DConstants::INVALID_INDEX) {
		Vector &v = output.data[global.rid_output];
		auto *out = FlatVector::GetDataMutable<string_t>(v);
		for (idx_t i = 0; i < count; i++) {
			out[i] = StringVector::AddStringOrBlob(v, local.rids[i]);
		}
	}
	if (global.lsn_output != DConstants::INVALID_INDEX) {
		auto *out = FlatVector::GetDataMutable<hugeint_t>(output.data[global.lsn_output]);
		for (idx_t i = 0; i < count; i++) {
			out[i] = local.lsns[i];
		}
	}
	if (global.lob_output != DConstants::INVALID_INDEX) {
		Vector &v = output.data[global.lob_output];
		auto *out = FlatVector::GetDataMutable<string_t>(v);
		auto &validity = FlatVector::ValidityMutable(v);
		for (idx_t i = 0; i < count; i++) {
			if (local.lob_maps[i].empty()) {
				validity.SetInvalid(i);
			} else {
				out[i] = StringVector::AddStringOrBlob(v, local.lob_maps[i]);
			}
		}
	}
}

hugeint_t LsnNumber(const Lsn &lsn) {
	return hugeint_t(static_cast<int64_t>(lsn.vlf)) * hugeint_t(static_cast<int64_t>(1000000000000000LL)) +
		   hugeint_t(static_cast<int64_t>(lsn.block)) * hugeint_t(static_cast<int64_t>(100000)) +
		   hugeint_t(static_cast<int64_t>(lsn.slot));
}

//! What a call is reserving, for a refusal's words: a chunk's decoding (`row` empty), or the row whose
//! values stored off row are being reserved, as a refusal names it.
struct Reserving {
	std::string row;
	uint64_t bytes = 0;
};

//! The row being reserved, named only when refused: by its _mssql_rid and place, and what it holds off row.
void DescribeReserving(const ScanBindData &data, const ScanLocalState &local, const RowRecord &row,
					   const RowLocation &at, uint16_t slot, uint64_t bytes, Reserving &reserving) {
	static const char *digits = "0123456789ABCDEF";
	std::string rid = "0x";
	for (unsigned char b : RowId(data, *local.cursor, row, at)) {
		rid.push_back(digits[b >> 4]);
		rid.push_back(digits[b & 15]);
	}
	reserving.row = "the row of _mssql_rid " + rid + " (page " + local.page.header.page_id.ToString() + " slot " +
					std::to_string(slot) + "), whose values stored off row (" + local.stager->DescribePrepared() + "),";
	reserving.bytes = bytes;
}

//! What the scan does next: a slot to read, something to look at again (the next page, the next unit),
//! or the chunk's end.
enum class SlotStep { Row, Again, Stop };

bool ReadScanRow(const ScanBindData &data, ScanLocalState &local, const RowsetLayout &layout, uint16_t slot,
				 RecordView &fixed, RowRecord &row, RowLocation &at);

//! Spec 097 task 10 (1, step 2): the values off row of the page the task has just taken, read ahead before its rows are
//! staged (RecordStager::ReadValuesAhead): every live slot's row read once more for its pointers, the values mapped
//! side by side and their leaves read ahead together, one window. Where the leaves are read ahead (LeavesAheadPay) and
//! the scan reads a MAX type's values (`max_values`); a row the read refuses is the staging's to refuse (its pointers
//! stop the collection).
void ReadPageValuesAhead(ClientContext &context, const ScanBindData &data, const ScanGlobalState &global,
						 ScanLocalState &local) {
	if (!global.leaves_ahead || !global.max_values) {
		return;	 // no MAX value projected (a row-overflow value is at most 8,000 bytes, text / image behind root
				 // pointers left to their walks): no row read twice
	}
	std::vector<std::string> pointers;
	try {
		const RowsetLayout &layout = *local.cursor->layout;
		for (uint16_t slot = 0; slot < local.offsets.size(); slot++) {
			RowLocation at;
			RecordView fixed;
			RowRecord row;
			if (local.offsets[slot] != 0 && ReadScanRow(data, local, layout, slot, fixed, row, at)) {
				local.stager->CollectOffRow(row, pointers);
			}
		}
	} catch (...) {
		// The staging reads the row again and says what is wrong with it.
	}
	const PageStore &store = data.Store();
	ClientContext *ctx = &context;
	// The maps' pages read on DuckDB's ASYNC threads: for the file layer's cache, not a window of the thread's (the
	// review: as PrefetchExtent's), and an interrupt asked at each (the maps of a page of values of gigabytes): a map
	// it stops drops it, as every error of a map, so it is asked again once they are done (the review of #744).
	const LobPageFetch fetch = [&store, ctx](const PagePointer &at, Page &out) {
		if (ctx->IsInterrupted()) {
			throw InterruptException();
		}
		DirectReads direct;
		store.ReadLive(at.file, at.page, out, "a value read ahead");
	};
	try {
		local.stager->ReadValuesAhead(pointers, fetch);
	} catch (...) {
		// Advisory: what it could not do the walks do (an allocation of the pool's, say).
	}
	if (context.IsInterrupted()) {
		throw InterruptException();
	}
}

//! The next slot of the unit being read into `slot`.
SlotStep NextSlot(ClientContext &context, const ScanBindData &data, ScanGlobalState &global, ScanLocalState &local,
				  uint16_t &slot) {
	if (!local.have_unit) {
		// A chunk holds one unit's rows: its batch index is the unit's. The next unit is claimed
		// by the next call, after DuckDB has taken this chunk's index.
		if (local.stager->Count() > 0 || !ClaimUnit(context, data, global, local) || local.compressed) {
			return SlotStep::Stop;	// a columnstore's COMPRESSED rowgroup is Execute's to read
		}
	}
	if (!local.have_page) {
		if (!NextPage(context, data, local)) {
			local.have_unit = false;
			return SlotStep::Again;
		}
		ReadPageValuesAhead(context, data, global, local);
	}
	if (local.next_slot >= local.offsets.size()) {
		local.have_page = false;
		return SlotStep::Again;
	}
	slot = local.next_slot++;
	return local.offsets[slot] == 0 ? SlotStep::Again : SlotStep::Row;	// 0: a freed slot
}

//! Accelerated database recovery: the record of `slot`, when it has a version tag, as its row is without the aborted
//! transactions: false for no row, `rebuilt` when it is in `local.resolved`. One whose version is not found is read as
//! its page has it, counted for WarnUnresolved. `at` becomes a deleted moved row's first place.
bool ResolveVersion(const ScanBindData &data, ScanLocalState &local, uint16_t slot, TaggedForm form, bool &rebuilt,
					RowLocation &at, const PageCompression *ci = nullptr) {
	const uint8_t *record = local.page.bytes.data() + local.offsets[slot];
	VersionResolver *resolver = PageVersions::Tagged(record, form) ? local.versions.Of(local.page) : nullptr;
	if (!resolver) {
		return true;
	}
	RecordPlace place;
	place.file = local.page.header.page_id.file;
	place.page = local.page.header.page_id.page;
	place.slot = slot;
	resolver->Resolve(record, PAGE_SIZE - 2u * local.page.header.slot_count - local.offsets[slot], form,
					  data.table.c_str(), local.resolved, &place, ci);
	if (local.resolved.outcome == ResolvedRecord::Outcome::NotFound && local.unresolved.empty()) {
		local.unresolved = "page " + local.page.header.page_id.ToString() + " slot " + std::to_string(slot) + ": " +
						   local.resolved.why;
	}
	rebuilt = local.resolved.outcome == ResolvedRecord::Outcome::Rebuilt;
	if (rebuilt && local.resolved.moved) {
		at.page.file = local.resolved.home.file;
		at.page.page = local.resolved.home.page;
		at.slot = local.resolved.home.slot;
	}
	return local.resolved.outcome != ResolvedRecord::Outcome::NoRow;
}

//! The record of `slot` as a row (`row` points into `fixed` or the local state's CD row): false for one
//! that is no live row. `at` is where the row is, or was before it was forwarded.
bool ReadScanRow(const ScanBindData &data, ScanLocalState &local, const RowsetLayout &layout, uint16_t slot,
				 RecordView &fixed, RowRecord &row, RowLocation &at) {
	at.page = local.page.header.page_id;
	at.slot = slot;
	uint32_t record_end = 0;
	if (layout.compression == 1 || layout.compression == 2) {
		// ROW compression (spec 086 PR 1): a CD record, its values put in the uncompressed form; PAGE (PR 2)
		// the same, its symbols and prefixes resolved through the page's compression information.
		CdRecord &cd = local.cd_record;
		ReadCdRecord(local.page.bytes.data(), PAGE_SIZE, PAGE_SIZE - 2u * local.page.header.slot_count,
					 local.offsets[slot], data.table.c_str(), cd);
		if (CdRoundTripChecked()) {	 // test-only (spec 090 PR 4c): the writer and the PAGE encoder against the server's
			CheckCdRoundTrip(cd, layout.compression == 2 ? &local.page_ci : nullptr, data.table.c_str());
		}
		record_end = cd.end;
		if (cd.kind == CdRecord::Kind::Forwarded) {
			cd.BackPointer(at.page.page, at.page.file, at.slot);
		}
		bool rebuilt = false;
		if (!ResolveVersion(data, local, slot, TaggedForm::Compressed, rebuilt, at,
							layout.compression == 2 ? &local.page_ci : nullptr)) {
			return false;
		}
		if (rebuilt) {
			ReadCdBytes(local.resolved.bytes.data(), local.resolved.bytes.size(), data.table.c_str(), cd);
		}
		if (cd.kind == CdRecord::Kind::Ghost || cd.kind == CdRecord::Kind::Stub) {
			return false;  // ghosts, stubs (the row is read where it lives)
		}
		const bool page_form = layout.compression == 2 && !(rebuilt && local.resolved.row_form);
		local.cd_row.Read(cd, layout, &local.cd_needed, page_form ? &local.page_ci : nullptr);
		row = RowRecord::Compressed(cd, local.cd_row);
	} else {
		fixed = ReadSlot(local.page.bytes.data(), PAGE_SIZE, local.page.header.slot_count, slot, data.table.c_str());
		record_end = fixed.End();
		if (fixed.Type() == RECORD_FORWARDED) {
			at = ForwardedFrom(fixed, layout.table);
		}
		bool rebuilt = false;
		if (!ResolveVersion(data, local, slot, TaggedForm::FixedVar, rebuilt, at)) {
			return false;
		}
		if (rebuilt) {
			fixed = ReadRecordBytes(local.resolved.bytes.data(), local.resolved.bytes.size(), 0, data.table.c_str());
		}
		if (fixed.Type() != RECORD_PRIMARY && fixed.Type() != RECORD_FORWARDED) {
			return false;  // ghosts, stubs (the row is read where it lives), index and LOB records
		}
		row = RowRecord::Fixed(fixed, layout);
	}
	if (static_cast<uint32_t>(local.offsets[slot]) + record_end > local.bounds[slot]) {
		throw FormatError("backup: page " + local.page.header.page_id.ToString() + " has a record at offset " +
						  std::to_string(local.offsets[slot]) + " that runs past the next record's start (" +
						  std::to_string(local.bounds[slot]) + ")");
	}
	return true;
}

//! A row's values stored off row (`need`) reserved before it is staged (D17, PR 3 S4). Never while
//! waiting holding another reservation: a refusal with rows staged closes the chunk before this row
//! (false: its slot is read again by the next call); with none, the chunk's reservation is given back
//! and taken again with the row's, in one wait.
bool ReserveOffRow(const ScanBindData &data, const ScanGlobalState &global, ScanLocalState &local,
				   CallReservations &held, const OffRowNeed &need, const RowRecord &row, const RowLocation &at,
				   uint16_t slot, Reserving &reserving) {
	bool fits = false;
	try {
		// False is "not now": others hold or wait, or DuckDB has no room (alone, the Acquire
		// below names it); a row past the whole budget throws ReservationRefused instead,
		// since no release can make room: named here.
		fits = held.TryAcquire(need.Total(), need.Ours());
	} catch (ReservationRefused &) {
		DescribeReserving(data, local, row, at, slot, need.Total(), reserving);
		throw;
	}
	if (fits) {
		return true;
	}
	if (local.stager->Count() > 0) {
		local.next_slot = slot;
		return false;
	}
	// Alone: the chunk's extents (a cache of the blocks its values are read from) given up for this chunk when the row
	// fits the budget only without them -- its values then read page by page -- so the slots never refuse a value
	// that fits (review of #711: the largest readable value had shrunk by them, up to 512 KB).
	uint64_t chunk = global.chunk_bytes;
	if (global.off_row_slot_bytes > 0 && chunk + need.Total() > global.budget) {
		chunk -= global.off_row_slot_bytes;
		local.off_row_extents->Clear();
		local.off_row_extents->count = 0;
	}
	DescribeReserving(data, local, row, at, slot, chunk + need.Total(), reserving);
	held.ReleaseAll();
	held.Acquire(chunk + need.Total(), chunk + need.Ours());
	reserving.row.clear();
	reserving.bytes = chunk;
	return true;
}

//! The virtual columns' values of the row just staged, kept for WriteVirtual.
void KeepVirtual(const ScanBindData &data, const ScanGlobalState &global, ScanLocalState &local, const RowRecord &row,
				 const RowLocation &at) {
	if (global.page_output != DConstants::INVALID_INDEX) {
		local.page_keys.push_back(PageKey(local.page.header.page_id));
	}
	if (global.rid_output != DConstants::INVALID_INDEX) {
		local.rids.push_back(RowId(data, *local.cursor, row, at));
	}
	if (global.lsn_output != DConstants::INVALID_INDEX) {
		local.lsns.push_back(LsnNumber(local.page.header.lsn));
	}
	if (global.lob_output != DConstants::INVALID_INDEX) {
		local.lob_maps.push_back(local.stager->LastRowLobMap());
	}
}

//! Rows staged until the chunk is full, its unit is read, or a row's off-row values must wait.
void StageRows(ClientContext &context, const ScanBindData &data, ScanGlobalState &global, ScanLocalState &local,
			   CallReservations &held, Reserving &reserving) {
	while (!local.stager->Full()) {
		uint16_t slot = 0;
		const SlotStep step = NextSlot(context, data, global, local, slot);
		if (step == SlotStep::Stop) {
			break;
		}
		if (step == SlotStep::Again) {
			continue;
		}
		const RowsetLayout &layout = *local.cursor->layout;
		RowLocation at;
		RecordView fixed;
		RowRecord row;
		if (!ReadScanRow(data, local, layout, slot, fixed, row, at)) {
			continue;
		}
		const OffRowNeed need = local.stager->PrepareRow(row);
		if (need.Total() > 0 && !ReserveOffRow(data, global, local, held, need, row, at, slot, reserving)) {
			break;
		}
		local.stager->Append(row);
		local.pending_appended = local.stager->PendingValues();
		local.unreadable_appended = local.stager->UnreadableValues();
		KeepVirtual(data, global, local, row, at);
	}
}

//! Once a scan: a value stored off row on a Pending page was read as NULL (fuzzy := 'warn'); and, under any
//! policy that reads it, one on a TDE page that did not verify (review of #670).
void WarnPendingValues(ClientContext &context, const ScanBindData &data, ScanGlobalState &global,
					   const ScanLocalState &local) {
	if (local.unreadable_appended > 0 && !global.unreadable_values_warned.exchange(true)) {
		DUCKDB_LOG_WARNING(context,
						   "%s: %s.%s: a value stored off row is read as NULL, its row read: %s (further such values "
						   "of the table are NULL without another WARNING; fuzzy := 'error' refuses the table)",
						   data.function.c_str(), data.schema, data.table, local.stager->FirstUnreadable().c_str());
	}
	if (local.pending_appended > 0 && !global.pending_values_warned.load() &&
		FuzzyModeOf(context, data.fuzzy, data.function.c_str()) == FuzzyMode::Warn &&
		!global.pending_values_warned.exchange(true)) {
		DUCKDB_LOG_WARNING(
			context,
			"%s: %s.%s: a value stored off row is read as NULL, its row read: %s (a fuzzy backup: "
			"recovery := true replays the tail; further such values of the table are NULL without another "
			"WARNING; fuzzy := 'error' refuses the table)",
			data.function.c_str(), data.schema, data.table, local.stager->FirstPending().c_str());
	}
}

//! Once a scan: a row an aborted transaction changed was read as its page has it, its version before not found; the
//! scan refused under fuzzy := 'error'.
void WarnUnresolved(ClientContext &context, const ScanBindData &data, ScanGlobalState &global,
					const ScanLocalState &local) {
	if (local.unresolved.empty()) {
		return;
	}
	const FuzzyMode mode = FuzzyModeOf(context, data.fuzzy, data.function.c_str());
	if (mode == FuzzyMode::Ignore) {
		return;
	}
	if (mode == FuzzyMode::Error) {
		throw InvalidInputException(
			"%s: %s.%s: a row an aborted transaction changed (accelerated database recovery), its version before not "
			"found: %s (fuzzy := 'error'; under 'warn' it is read as its page has it)",
			data.function, data.schema, data.table, local.unresolved);
	}
	if (!global.unresolved_warned.exchange(true)) {
		DUCKDB_LOG_WARNING(context,
						   "%s: %s.%s: a row an aborted transaction changed (accelerated database recovery) is read as "
						   "its page has it, its version before not found: %s (further such rows of the table without "
						   "another WARNING; fuzzy := 'error' refuses the table)",
						   data.function.c_str(), data.schema, data.table, local.unresolved.c_str());
	}
}

//! A reservation refused, in the scan's words: past the scan's budget (InvalidInput), or DuckDB with no
//! room for it (OutOfMemory).
[[noreturn]] void ThrowRefused(ClientContext &context, const ScanBindData &data, const ScanGlobalState &global,
							   const Reserving &reserving, const ReservationRefused &e) {
	auto &buffers = BufferManager::GetBufferManager(context);
	const std::string temp =
		buffers.HasTemporaryDirectory() ? "'" + buffers.GetTemporaryDirectory() + "'" : "none (nothing spills)";
	const std::string need = StringUtil::BytesToHumanReadableString(reserving.bytes);
	const std::string what = reserving.row.empty() ? std::string("decoding a chunk") : reserving.row;
	const std::string max = StringUtil::BytesToHumanReadableString(global.max_memory);
	if (e.past_budget) {
		throw InvalidInputException(
			"%s: %s.%s: %s need%s up to %s, past the scan's half (%s) of "
			"max_memory %s; raise max_memory or memory_limit (temp_directory %s)",
			data.function.c_str(), data.schema, data.table, what, reserving.row.empty() ? "s" : "", need,
			StringUtil::BytesToHumanReadableString(global.gate->Budget()), max, temp);
	}
	throw OutOfMemoryException(
		"%s: %s.%s: %s need%s up to %s and DuckDB cannot make room for it "
		"with nothing else of the scan held (max_memory %s, temp_directory %s): %s",
		data.function.c_str(), data.schema, data.table, what, reserving.row.empty() ? "s" : "", need, max, temp,
		e.duckdb_reason);
}

//! D5: what the task's rowgroup reader could not read, one WARNING a column (or a rowgroup's own case) a scan; and its
//! kernels' notes, as the stager's (TypeWarnings).
void SayRowgroupNotes(ClientContext &context, const ScanBindData &data, ScanGlobalState &global,
					  ScanLocalState &local) {
	const columnstore::RowgroupReader &reader = *local.rowgroup;
	const auto &notes = reader.Notes();
	for (; local.notes_said < notes.size(); local.notes_said++) {
		const columnstore::RowgroupNote &n = notes[local.notes_said];
		bool first = false;
		{
			std::lock_guard<std::mutex> guard(global.noted_lock);
			first = global.noted.insert(n.column.empty() ? "\x01" + n.text : n.column).second;
		}
		if (first) {
			DUCKDB_LOG_WARNING(context, "%s: %s (%s)", data.function.c_str(), n.text,
							   n.column.empty() ? "further such cases of the table say nothing more"
												: "further such cases of the column are NULL without another WARNING");
		}
	}
	global.type_warnings.Say(context, data.function.c_str(), reader.TypeNotes());
}

//! Spec 088: the next chunk of the COMPRESSED rowgroup the task holds into `output`; false when it is read (or passed
//! over: a page of it taken into use while the backup ran, under fuzzy := 'warn' / 'ignore'). D17, for the call only as
//! every reservation of the scan (a task between calls holds none): its reader's blobs and decoded dictionaries
//! (their stored sizes while it opens, what it holds once open), the chunk's staging, and twice the bytes of the
//! chunk's encoding-5 values (PeekChunkBytes: a value stored off row is resolved, then staged), reserved in one wait
//! before the chunk is read.
bool ReadRowgroupChunk(ClientContext &context, const ScanBindData &data, ScanGlobalState &global, ScanLocalState &local,
					   DataChunk &output, Reserving &reserving) {
	const ScanGlobalState::ColumnstorePiece &piece = global.pieces[local.piece];
	const auto &ip = global.columnstore_index->partitions[piece.index_partition];
	const auto &g = ip.rowgroups[piece.rowgroup];
	const std::string rowgroup =
		"rowgroup " + std::to_string(g.id) + " of partition " + std::to_string(ip.partition_number);
	CallReservations held(*global.gate, [&context]() { return context.IsInterrupted(); });
	try {
		try {
			if (!local.rowgroup) {
				const std::map<int32_t, int32_t> hbcolid =
					columnstore::HbColIds(*data.catalog->tables, data.entry->object_id, ip.columnstore);
				std::vector<int32_t> hbcolids;
				for (int32_t id : columnstore::StoredColumnsOf(*data.entry, global.staged)) {
					auto h = hbcolid.find(id);
					if (h != hbcolid.end()) {
						hbcolids.push_back(h->second);
					}
				}
				size_t blobs = 0;
				uint64_t dictionaries = 0;
				const uint64_t open = columnstore::RowgroupReader::OpenBytes(ip, g, hbcolids, &blobs, &dictionaries);
				reserving.row = rowgroup + ", opening its projected columns (" +
								StringUtil::BytesToHumanReadableString(open) + "),";
				reserving.bytes = global.chunk_bytes + open;
				held.Acquire(reserving.bytes, reserving.bytes);
				// Its blobs opened side by side (7b) only with room for what that holds beyond one at a time (the
				// review of #719): each running read of a dictionary holds a stored copy beside the unwrapped one --
				// another `dictionaries` at most; a segment's is its head and window, counted -- and each of the reads'
				// two extents. One after another when DuckDB's threads, or the call's max_threads, are 1; at most
				// max_threads (clamped to DuckDB's threads) at once when the call gives it; else every blob at once,
				// the ASYNC pool's threads bounding the reads, which wait on the source, not the CPU. With no room, one
				// after another as before.
				constexpr uint64_t EXTENT_BYTES = static_cast<uint64_t>(PAGES_PER_EXTENT) * PAGE_SIZE;
				const idx_t threads = TaskScheduler::GetScheduler(context).NumberOfThreads();
				const idx_t limit = data.max_threads != 0 ? std::min<idx_t>(data.max_threads, threads) : threads;
				const size_t parallel =
					limit <= 1 ? 1 : static_cast<size_t>(data.max_threads != 0 ? std::min<idx_t>(blobs, limit) : blobs);
				bool side_by_side = parallel > 1;
				if (side_by_side) {
					const uint64_t extra = dictionaries + parallel * 2 * EXTENT_BYTES;
					try {
						side_by_side = held.TryAcquire(extra, extra);
					} catch (ReservationRefused &) {
						side_by_side = false;  // past the whole budget: one after another
					}
				}
				// Its blobs' pages through the task's extents (spec 088 task 7b, as values off row: each block of a
				// compressed or encrypted backup decoded once, not once a page).
				const PageStore &store = data.Store();
				auto extents = local.off_row_extents;
				columnstore::BlobPageFetch fetch = [&store, extents](const PagePointer &at, Page &out,
																	 const std::string &name) {
					ReadThroughExtents(store, *extents, at, out, name.c_str());
				};
				// Its columns' blobs read side by side on DuckDB's ASYNC pool (7b): `parallel` tasks, each taking every
				// parallel-th blob, its thread bound to the statement's files, with extents of its own (two: a blob's
				// pages follow one another).
				ClientContext *ctx = &context;
				const FileBinding *binding = &data.catalog->Binding();
				columnstore::BlobReadRunner run = nullptr;
				if (side_by_side) {
					run = [ctx, binding, &store,
						   parallel](std::vector<std::function<void(const columnstore::BlobPageFetch &)>> &jobs) {
						vector<unique_ptr<AsyncTask>> tasks;
						const size_t count = std::min(parallel, jobs.size());
						auto *all = &jobs;
						for (size_t t = 0; t < count; t++) {
							tasks.push_back(make_uniq<CallbackAsyncTask>([t, count, all, binding, &store]() {
								BindFiles bound(*binding);
								auto own = std::make_shared<ScanLocalState::OffRowExtents>();
								own->count = 2;
								columnstore::BlobPageFetch job_fetch = [&store, own](const PagePointer &at, Page &out,
																					 const std::string &name) {
									ReadThroughExtents(store, *own, at, out, name.c_str());
								};
								for (size_t j = t; j < all->size(); j += count) {
									(*all)[j](job_fetch);  // each job catches its own errors (RowgroupReader)
								}
							}));
						}
						auto result = AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
						result.ExecuteTasksSynchronously(*ctx);
					};
				}
				local.rowgroup.reset(new columnstore::RowgroupReader(
					store, *data.catalog->tables, *data.entry, ip, g, global.staged, data.Forms(), local.bitmap,
					std::move(fetch), std::move(run),
					global.leaves_ahead ? LeavesAheadFor(context, store, data.max_threads, global.said_leaves_error)
										: LobLeavesAhead(),
					&global.primaries));
				if (global.chunk_allowance != 0) {
					// A vector of the table's widest rows passes the chunk's reservation: its encoding-5 values cut
					// the chunk at half the allowance (resolved, then staged).
					local.rowgroup->LimitBytes(std::max<uint64_t>(1, global.chunk_allowance / 2));
				}
				local.rowgroup_chunk.Destroy();
				local.rowgroup_chunk.Initialize(Allocator::Get(context), local.rowgroup->Types());
				held.ReleaseAll();
			}
			columnstore::RowgroupReader &reader = *local.rowgroup;
			bool more = true;
			do {
				// Each chunk reserved anew (one whose rows were all deleted is empty: the next is read in this call).
				held.ReleaseAll();
				const uint64_t values = reader.PeekChunkBytes();
				reserving.row = rowgroup + ", its blobs and dictionaries (" +
								StringUtil::BytesToHumanReadableString(reader.HeldBytes()) + ") and a chunk of " +
								StringUtil::BytesToHumanReadableString(values) + " of values,";
				reserving.bytes = global.chunk_bytes + reader.HeldBytes() + 2 * values;
				held.Acquire(reserving.bytes, reserving.bytes);
				more = reader.Next(local.rowgroup_chunk);
			} while (more && local.rowgroup_chunk.size() == 0);
			SayRowgroupNotes(context, data, global, local);
			if (!more) {
				return false;
			}
		} catch (ZeroCopyError &e) {
			ThrowPendingOrFormat(context, data.catalog->opened, e);
		}
	} catch (PendingPageError &e) {
		PassOverPending(context, data, global, e, "the rest of " + rowgroup);
		if (local.rowgroup) {
			SayRowgroupNotes(context, data, global, local);
		}
		return false;
	}
	reserving.row.clear();
	columnstore::RowgroupReader &reader = *local.rowgroup;
	const idx_t count = local.rowgroup_chunk.size();
	for (idx_t i = 0; i < global.stager_outputs.size(); i++) {
		output.data[global.stager_outputs[i]].Reference(local.rowgroup_chunk.data[i]);
	}
	// D3: a compressed row's _mssql_page is its rowgroup key, 02 ‖ 16 hex digits of the columnstore rowset ‖ 8 of
	// the rowgroup; its _mssql_rid 0x02 ‖ u64 rowset ‖ u32 rowgroup ‖ u32 tuple. It has no page LSN and no value in
	// a rowstore LOB tree: NULL.
	if (global.page_output != DConstants::INVALID_INDEX) {
		char key[32];
		snprintf(key, sizeof(key), "02%016llX%08X", static_cast<unsigned long long>(ip.columnstore),
				 static_cast<unsigned>(g.id));
		output.data[global.page_output].Reference(Value(key), count_t(count));
	}
	if (global.rid_output != DConstants::INVALID_INDEX) {
		Vector &v = output.data[global.rid_output];
		auto *out = FlatVector::GetDataMutable<string_t>(v);
		for (idx_t r = 0; r < count; r++) {
			out[r] = StringVector::AddStringOrBlob(v, CompressedRowId(ip.columnstore, g.id, reader.Tuples()[r]));
		}
	}
	for (idx_t c : {global.lsn_output, global.lob_output}) {
		if (c != DConstants::INVALID_INDEX) {
			output.data[c].SetVectorType(VectorType::CONSTANT_VECTOR);
			ConstantVector::SetNull(output.data[c], true);
		}
	}
	for (idx_t c : global.empty_outputs) {
		output.data[c].SetVectorType(VectorType::CONSTANT_VECTOR);
		ConstantVector::SetNull(output.data[c], true);
	}
	output.SetChildCardinality(count);
	global.rows_read += count;
	return true;
}

//! What `row`'s values stored off row take while they are staged: their bytes read, and the staging's, which doubles.
uint64_t OffRowBytes(const InMemoryScan &scan, InMemoryValueReader &values, const InMemoryRow &row) {
	uint64_t bytes = 0;
	std::string none;
	for (size_t c = 0; c < scan.Columns().size(); c++) {
		if (row.layout->OffRowTable(c) == 0) {
			continue;
		}
		const InMemoryValue v = row.layout->Value(row.data, row.size, c, none);
		if (v.state == InMemoryValue::State::OffRow) {
			bytes += 3 * values.Length(v.off_row_table_id, v.handle);
		}
	}
	return bytes;
}

//! How many of the next `most` rows the chunk takes, the bytes of their values stored off row reserved (D17); 0: the
//! next call's chunk begins with them. As ReserveOffRow: never waiting while holding another reservation.
size_t ReserveInMemoryRows(const ScanGlobalState &global, ScanLocalState &local, size_t most, uint64_t chunk,
						   CallReservations &held, Reserving &reserving) {
	const InMemoryScan &scan = *global.in_memory;
	size_t count = 0;
	uint64_t bytes = 0;
	const InMemoryRow *rows = local.in_memory_rows.data() + local.in_memory_next;
	for (; count < most; count++) {
		const uint64_t row = OffRowBytes(scan, *local.in_memory_values, rows[count]);
		if (count > 0 && bytes + row > codec::staging::STAGING_CHUNK_PAYLOAD_BUDGET_BYTES) {
			break;
		}
		bytes += row;
	}
	while (bytes > 0) {
		reserving.row = "a row's values stored off row";
		reserving.bytes = bytes;
		try {
			if (held.TryAcquire(bytes, bytes)) {
				break;
			}
		} catch (ReservationRefused &) {
			if (count == 1 && local.stager->Count() == 0) {
				throw;	// past the whole budget alone
			}
		}
		if (count > 1) {
			count /= 2;
			bytes = 0;
			for (size_t i = 0; i < count; i++) {
				bytes += OffRowBytes(scan, *local.in_memory_values, rows[i]);
			}
			continue;
		}
		if (local.stager->Count() > 0) {
			return 0;
		}
		reserving.bytes = chunk + bytes;
		held.ReleaseAll();
		held.Acquire(reserving.bytes, reserving.bytes);
		break;
	}
	reserving.row.clear();
	reserving.bytes = chunk;
	return count;
}

//! `count` of the unit's rows staged, a column at a time.
void StageInMemoryRows(ClientContext &context, const ScanBindData &data, ScanGlobalState &global, ScanLocalState &local,
					   size_t count) {
	const InMemoryScan &scan = *global.in_memory;
	const InMemoryRow *rows = local.in_memory_rows.data() + local.in_memory_next;
	const uint8_t *values[STANDARD_VECTOR_SIZE];
	uint32_t sizes[STANDARD_VECTOR_SIZE];
	bool nulls[STANDARD_VECTOR_SIZE];
	std::vector<std::string> converted(count);
	std::vector<std::string> off_row;
	for (size_t c = 0; c < scan.Columns().size(); c++) {
		bool unread = false;
		for (size_t i = 0; i < count; i++) {
			InMemoryValue v = rows[i].layout->Value(rows[i].data, rows[i].size, c, converted[i]);
			if (v.state == InMemoryValue::State::OffRow) {
				off_row.resize(count);
				local.in_memory_values->Read(v.off_row_table_id, v.handle, off_row[i]);
				const auto *bytes = reinterpret_cast<const uint8_t *>(off_row[i].data());
				v.state = rows[i].layout->OffRowValue(c, bytes, off_row[i].size(), converted[i], v.data, v.size)
							  ? InMemoryValue::State::Value
							  : InMemoryValue::State::Unread;
			}
			nulls[i] = v.state != InMemoryValue::State::Value;
			unread = unread || v.state == InMemoryValue::State::Unread;
			values[i] = v.data;
			sizes[i] = v.size;
		}
		if (unread) {
			std::lock_guard<std::mutex> guard(global.noted_lock);
			if (global.noted.insert(scan.Columns()[c].name).second) {
				DUCKDB_LOG_WARNING(context,
								   "%s: %s.%s: column %s holds values of a type before its ALTER that cannot be given "
								   "in its type, read as NULL, their rows read",
								   data.function.c_str(), data.schema, data.table, scan.Columns()[c].name);
			}
		}
		local.stager->StageColumnBytes(c, values, sizes, nulls, count);
		off_row.clear();
	}
	local.stager->CommitColumns(count);
	if (global.rid_output != DConstants::INVALID_INDEX) {
		for (size_t i = 0; i < count; i++) {
			// 0x04 ‖ u64 the BeginTs ‖ u32 the row's sequence number in its transaction: a version's own identity.
			std::string rid(1, '\x04');
			PutU64(rid, rows[i].version.first);
			PutU32(rid, rows[i].version.second);
			local.rids.push_back(std::move(rid));
		}
	}
}

//! Spec 101 part 2: the next chunk of the memory-optimized table's unit the task holds into `output`; false when it is
//! read.
bool ReadInMemoryChunk(ClientContext &context, const ScanBindData &data, ScanGlobalState &global, ScanLocalState &local,
					   DataChunk &output, Reserving &reserving) {
	const InMemoryScan &scan = *global.in_memory;
	if (!local.in_memory) {
		local.in_memory.reset(new InMemoryUnitReader(scan, local.in_memory_unit));
		local.in_memory_rows.clear();
		local.in_memory_next = 0;
	}
	if (!local.in_memory_values) {
		local.in_memory_values.reset(new InMemoryValueReader(scan));
	}
	CallReservations held(*global.gate, [&context]() { return context.IsInterrupted(); });
	const uint64_t chunk = global.chunk_bytes + local.in_memory->HeldBytes() + InMemoryValueReader::HELD_BYTES;
	reserving.bytes = chunk;
	held.Acquire(chunk, chunk);
	std::vector<Vector *> targets;
	for (idx_t c : global.stager_outputs) {
		targets.push_back(&output.data[c]);
	}
	local.stager->BeginChunk(targets);
	local.rids.clear();
	while (const idx_t room = local.stager->Room()) {
		if (local.in_memory_next >= local.in_memory_rows.size()) {
			local.in_memory_next = 0;
			if (!local.in_memory->Next(STANDARD_VECTOR_SIZE, local.in_memory_rows)) {
				break;
			}
		}
		const size_t most = std::min<size_t>(room, local.in_memory_rows.size() - local.in_memory_next);
		const size_t count = ReserveInMemoryRows(global, local, most, chunk, held, reserving);
		if (count == 0) {
			break;
		}
		StageInMemoryRows(context, data, global, local, count);
		local.in_memory_next += count;
	}
	const idx_t count = local.stager->Count();
	local.stager->FinalizeChunk();
	global.type_warnings.Say(context, data.function.c_str(), local.stager->TypeNotes());
	if (count == 0) {
		return false;
	}
	if (global.rid_output != DConstants::INVALID_INDEX) {
		Vector &v = output.data[global.rid_output];
		auto *out = FlatVector::GetDataMutable<string_t>(v);
		for (idx_t r = 0; r < count; r++) {
			out[r] = StringVector::AddStringOrBlob(v, local.rids[r]);
		}
	}
	// It has no page, no page LSN and no rowstore LOB tree.
	auto none = global.empty_outputs;
	for (idx_t c : {global.page_output, global.lsn_output, global.lob_output}) {
		if (c != DConstants::INVALID_INDEX) {
			none.push_back(c);
		}
	}
	for (idx_t c : none) {
		output.data[c].SetVectorType(VectorType::CONSTANT_VECTOR);
		ConstantVector::SetNull(output.data[c], true);
	}
	output.SetChildCardinality(count);
	global.rows_read += count;
	return true;
}

void Execute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	const auto &data = input.bind_data->Cast<ScanBindData>();
	auto &global = input.global_state->Cast<ScanGlobalState>();
	auto &local = input.local_state->Cast<ScanLocalState>();
	local.input = &input;
	// Every page this call reads, through the statement's files (the backup's state may be cached, D9); one read
	// after another under max_threads := 1, as its open's -- a pass mapped by its headers at a lookup included
	// (PageIndex::FallBack; the follow-ups of #725).
	BindFiles bound(data.catalog->Binding());
	SerialSideBySide serial(data.max_threads == 1);
	Reserving reserving;
	reserving.bytes = global.chunk_bytes;
	try {
		// Until a chunk has rows or no unit is left: a call that returns none ends the task's scan.
		while (true) {
			// A unit first: the call that finds none left returns no rows and reserves nothing.
			if (!local.have_unit && !ClaimUnit(context, data, global, local)) {
				output.SetChildCardinality(0);
				return;
			}
			if (global.in_memory) {
				if (ReadInMemoryChunk(context, data, global, local, output, reserving)) {
					return;
				}
				local.have_unit = false;
				local.in_memory.reset();
				continue;
			}
			if (local.compressed) {
				// Spec 088: a columnstore's COMPRESSED rowgroup, a unit of its own.
				const bool rows = ReadRowgroupChunk(context, data, global, local, output, reserving);
				local.off_row_extents->Clear();	 // the chunk's own, as below (D8; the review of #719)
				local.off_row_extents->count = global.off_row_slots;  // a lone row's chunk may have given them up
				if (rows) {
					return;
				}
				local.have_unit = false;
				local.compressed = false;
				local.rowgroup.reset();
				continue;
			}
			// The chunk's decoding reserved for this call only: a task between calls holds no reservation,
			// so one blocked in DuckDB's pipeline (an order-keeping sink waiting for an earlier batch) never
			// keeps one the task reading that batch waits for. What it keeps unaccounted between calls is
			// its staging's capacity, at most about its reservation (buffers keep capacity across chunks).
			CallReservations held(*global.gate, [&context]() { return context.IsInterrupted(); });
			held.Acquire(global.chunk_bytes, global.chunk_bytes);
			local.off_row_extents->Clear();	 // the chunk's own: decoded blocks live for the chunk only (D8)
			local.off_row_extents->count = global.off_row_slots;  // a lone row's chunk may have given them up
			std::vector<Vector *> targets;
			for (idx_t c : global.stager_outputs) {
				targets.push_back(&output.data[c]);
			}
			local.stager->BeginChunk(targets);
			local.page_keys.clear();
			local.rids.clear();
			local.lsns.clear();
			local.lob_maps.clear();
			StageRows(context, data, global, local, held, reserving);
			const idx_t count = local.stager->Count();
			global.rows_read += count;
			WarnPendingValues(context, data, global, local);
			WarnUnresolved(context, data, global, local);
			local.stager->FinalizeChunk();
			global.type_warnings.Say(context, data.function.c_str(), local.stager->TypeNotes());
			if (count == 0 && local.compressed) {
				continue;  // a columnstore's delta store read, its next unit a COMPRESSED rowgroup (NextSlot)
			}
			WriteVirtual(global, local, output, count);
			for (idx_t c : global.empty_outputs) {
				output.data[c].SetVectorType(VectorType::CONSTANT_VECTOR);
				ConstantVector::SetNull(output.data[c], true);
			}
			output.SetChildCardinality(count);
			return;
		}
	} catch (PendingValueError &e) {
		// A value stored off row on a Pending page under fuzzy := 'error' (the stager reads it as NULL
		// otherwise). Any other Pending page met here (an IAM page) is the FormatError below.
		throw InvalidInputException("%s: %s.%s: %s (fuzzy := 'error'; under 'warn' the value is read as NULL)",
									data.function.c_str(), data.schema, data.table, e.what());
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", data.function.c_str(), e.what());
	} catch (ReservationInterrupted &) {
		throw InterruptException();
	} catch (ReservationRefused &e) {
		ThrowRefused(context, data, global, reserving, e);
	}
}

//! mssql_backup_scan's table function over `path`'s type; `catalog`: mssql_backup_catalog's (schema sys, its
//! table the second argument), the same scan.
TableFunction MakeScanFunction(const LogicalType &path, bool catalog = false) {
	TableFunction f =
		catalog ? TableFunction(CATALOG_FUNCTION, {path, LogicalType::VARCHAR}, Execute, CatalogBind, Init, InitLocal)
				: TableFunction(FUNCTION, {path, LogicalType::VARCHAR, LogicalType::VARCHAR}, Execute, Bind, Init,
								InitLocal);
	// NULL (the default): DuckDB's threads.
	f.GetSignature().AddKeywordOnly("max_threads", LogicalType::BIGINT, Value(LogicalType::BIGINT));
	// NULL (the default): DuckDB's memory_limit. A size as memory_limit takes it ('2GB').
	f.GetSignature().AddKeywordOnly("max_memory", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	// Spec 090 restore mode; NULL (the default): off, the pages as copied with D11's status.
	f.GetSignature().AddKeywordOnly("recovery", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
	AddDiffParameter(f);
	AddFuzzyParameter(f);
	// Spec 093 T8: TYPE mssql's geometry_as; NULL (the default): the ATTACH's, else 'geometry'.
	f.GetSignature().AddKeywordOnly("geometry_as", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	// Spec 093 T8c: TYPE mssql's datetime2_7_as; NULL (the default): the ATTACH's, else the setting.
	f.GetSignature().AddKeywordOnly("datetime2_7_as", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	// Spec 086 PR 6: a json column as 'json' (its server's text, the default) or 'variant'; NULL: the ATTACH's.
	f.GetSignature().AddKeywordOnly("json_as", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	AddVersionParameters(f);
	f.projection_pushdown = true;
	// Spec 088 task 7c: read for the rowgroup elimination; no filter taken (filter_pushdown stays off).
	f.pushdown_complex_filter = PushdownComplexFilter;
	f.get_partition_data = PartitionData;
	f.table_scan_progress = Progress;
	f.get_virtual_columns = VirtualColumns;
	f.cardinality = Cardinality;
	f.serialize = Serialize;
	f.deserialize = Deserialize;
	return f;
}

}  // namespace

void TypeWarnings::Say(ClientContext &context, const char *function, const std::vector<RecordStager::TypeNote> &notes) {
	for (const auto &n : notes) {
		std::lock_guard<std::mutex> guard(lock_);
		if (n.spatial.not_geometry > 0 && said_.insert(n.name + "|curve").second) {
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (%s) holds values a GEOMETRY cannot hold (a CircularString, "
							   "CompoundCurve, CurvePolygon or FullGlobe, or collections nested deeper than 15), "
							   "read as NULL, their rows read; geometry_as 'wkb' (ISO WKB, the curves included) or "
							   "'native' (the stored bytes), on the call or as an ATTACH option, reads them",
							   function, n.name.c_str(), n.type.c_str());
		}
		if (n.spatial.malformed > 0 && said_.insert(n.name + "|malformed").second) {
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (%s) holds values whose stored bytes cannot be read as %s (the "
							   "first: %s), read as NULL, their rows read; geometry_as 'native' reads the stored "
							   "bytes",
							   function, n.name.c_str(), n.type.c_str(), n.type.c_str(),
							   codec::ssclrt::DescribeStatus(n.spatial.first_malformed));
		}
		// Spec 086 PR 6: a json value whose stored bytes are no json document, NULL.
		if (n.json.malformed > 0 && said_.insert(n.name + "|json").second) {
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (json) holds values whose stored bytes cannot be read as a json document "
							   "(the first: %s), read as NULL, their rows read",
							   function, n.name.c_str(), n.json.first_malformed.c_str());
		}
		// Spec 086 PR 4: an xml value whose stored bytes are no MS-BINXML the reader takes, NULL.
		if (n.xml.malformed > 0 && said_.insert(n.name + "|xml").second) {
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (xml) holds values whose stored bytes cannot be read as binary XML "
							   "(the first: %s), read as NULL, their rows read",
							   function, n.name.c_str(), n.xml.first_malformed.c_str());
		}
		// Spec 093 T8c: a datetime2(7) outside TIMESTAMP_NS's range, NULL, as TYPE mssql says it (D8).
		if (n.out_of_range > 0 && said_.insert(n.name + "|datetime2").second) {
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (datetime2(7)) holds values outside 1677-09-21 .. 2262-04-11, which "
							   "TIMESTAMP_NS cannot hold, read as NULL, their rows read; datetime2_7_as 'timestamp' "
							   "(TIMESTAMP over 0001-9999, the 100 ns digit truncated) reads them: as an ATTACH "
							   "option, on the call, or SET mssql_datetime2_7_as = 'timestamp' before the ATTACH (or "
							   "before a call over files)",
							   function, n.name.c_str());
		}
		if (n.hierarchyid.malformed > 0 && said_.insert(n.name + "|hierarchyid").second) {
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (hierarchyid) holds values whose stored bytes cannot be read as a "
							   "hierarchyid (the first: %s), read as NULL, their rows read",
							   function, n.name.c_str(),
							   codec::hierarchyid::DescribeStatus(n.hierarchyid.first_malformed));
		}
		// Spec 093 T8d: a vector's stored value that is no vector of the column's shape, NULL.
		if (n.vector.malformed > 0 && said_.insert(n.name + "|vector").second) {
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (vector) holds values whose stored bytes are no vector of its "
							   "declared shape (the first: %s), read as NULL, their rows read",
							   function, n.name.c_str(), codec::sql_vector::DescribeStatus(n.vector.first_malformed));
		}
		// Spec 093 T8b: a sql_variant's value that is not one, NULL; a string the VARIANT cannot hold as
		// text (TYPE mssql's rule, LogVariantNotes), its bytes.
		if (n.variant.malformed > 0 && said_.insert(n.name + "|variant").second) {
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (sql_variant) holds values whose stored bytes cannot be read as a "
							   "sql_variant (the first: %s), read as NULL, their rows read",
							   function, n.name.c_str(), n.variant.first_malformed.c_str());
		}
		if (n.variant.unknown_collation + n.variant.invalid_utf8 > 0 && said_.insert(n.name + "|variant_text").second) {
			const char *why = n.variant.unknown_collation && n.variant.invalid_utf8
								  ? "under a collation this build has no code page for, or under a UTF-8 collation "
									"with bytes that are not UTF-8"
							  : n.variant.unknown_collation ? "under a collation this build has no code page for"
															: "under a UTF-8 collation with bytes that are not UTF-8";
			DUCKDB_LOG_WARNING(context,
							   "%s: column %s (sql_variant) holds char / varchar values %s, read as their bytes (a "
							   "BLOB inside the VARIANT)",
							   function, n.name.c_str(), why);
		}
	}
}

ScanColumns ScanColumnsOf(const CatalogTable &table, const TypeForms &forms) {
	ScanColumns result;
	std::vector<UnreadColumn> unread;
	for (const auto &c : table.columns) {
		const ColumnReading reading = ReadingOf(c, forms);
		if (!reading.readable) {
			unread.push_back(
				UnreadColumn{c.DuckDBName(), reading.type, reading.note, reading.by_name ? c.column_id : 0});
			continue;
		}
		result.column_ids.push_back(c.column_id);
		result.types.push_back(reading.type);
		result.names.push_back(c.DuckDBName());
	}
	// An unread column is a virtual one only when its name is no other column's: a readable column and
	// the service columns win, and the binder must not pick among equal names (review of #552).
	auto taken = [&](const std::string &name) {
		for (const char *service : {"_mssql_page", "_mssql_rid", "_mssql_page_lsn", "_mssql_lob"}) {
			if (StringUtil::CIEquals(name, service)) {
				return true;
			}
		}
		for (const auto &n : result.names) {
			if (StringUtil::CIEquals(name, n)) {
				return true;
			}
		}
		return false;
	};
	for (auto &u : unread) {
		if (!taken(u.name)) {
			result.unread.push_back(std::move(u));
		}
	}
	return result;
}

virtual_column_map_t ScanVirtualColumns(const std::vector<UnreadColumn> &unread) {
	virtual_column_map_t result;
	for (size_t i = 0; i < unread.size(); i++) {
		result.insert(make_pair(UNREAD_COLUMN_START + i, TableColumn(Identifier(unread[i].name), unread[i].type)));
	}
	// count(*) projects this one rather than the table's first column, which may not be readable.
	result.insert(make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn("", LogicalType::BOOLEAN)));
	result.insert(make_pair(PAGE_COLUMN, TableColumn("_mssql_page", LogicalType::VARCHAR)));
	result.insert(make_pair(RID_COLUMN, TableColumn("_mssql_rid", LogicalType::BLOB)));
	result.insert(make_pair(PAGE_LSN_COLUMN, TableColumn("_mssql_page_lsn", LogicalType::DECIMAL(25, 0))));
	result.insert(make_pair(LOB_COLUMN, TableColumn("_mssql_lob", LogicalType::BLOB)));
	return result;
}

TableFunction AttachedScanFunction(ClientContext &context, TableCatalogEntry &entry,
								   std::shared_ptr<const AttachedBackup> attached, const std::string &key,
								   const std::string &schema, const std::string &table, const std::string &fuzzy,
								   bool recovery, const TypeFormOptions &form_options,
								   unique_ptr<FunctionData> &bind_data) {
	auto data = make_uniq<ScanBindData>();
	data->paths = {attached->name};
	// A plan deserialized finds the version again by its backups and files, not its number.
	data->at.key = key;
	data->schema = schema;
	data->table = table;
	data->table_entry = &entry;
	data->fuzzy = fuzzy;
	data->recovery = recovery;
	data->form_options = form_options;
	data->attached = std::move(attached);
	BindTable(context, *data, nullptr);
	bind_data = std::move(data);
	TableFunction f = MakeScanFunction(LogicalType::VARCHAR);
	// The binder names a table entry's columns -- D8's virtual ones included -- through it.
	f.get_table_entry = [](optional_ptr<const FunctionData> data_p) -> optional_ptr<TableCatalogEntry> {
		return data_p ? data_p->Cast<ScanBindData>().table_entry : nullptr;
	};
	return f;
}

void SetScanSweepAtFirstUnit(bool first) {
	scan_sweep_at_first_unit.store(first);
}

void RegisterBackupScanFunction(ExtensionLoader &loader) {
	TableFunctionSet set(FUNCTION);
	const vector<LogicalType> paths{LogicalType(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR)};
	for (const auto &path : paths) {
		set.AddFunction(MakeScanFunction(path));
	}
	RegisterBackupTableChangesFunctions(loader, paths);
	TableFunctionSet catalog(CATALOG_FUNCTION);
	for (const auto &path : paths) {
		catalog.AddFunction(MakeScanFunction(path, true));
	}
	mssql::RegisterDocumentedFunction(
		loader, std::move(catalog),
		{{},
		 "Reads a table of schema sys of a SQL Server full backup -- a system base table (the catalog's own, as "
		 "sysschobjs) or an internal one (Query Store's, a queue's messages, ...) -- as "
		 "mssql_backup_scan(path, 'sys', table) reads it: its rows typed as TYPE mssql reads them and the same "
		 "virtual columns. A table of another schema, MS-shipped or not (cdc.*), is mssql_backup_scan's. "
		 "mssql_backup_tables lists every table, of every kind (its type column).",
		 {"SELECT id, name, type FROM mssql_backup_catalog('/backups/sales_full.bak', 'sysschobjs')",
		  "SELECT * FROM mssql_backup_catalog('/backups/sales_full.bak', 'plan_persist_query_text')"},
		 {"backup"}});
	mssql::RegisterDocumentedFunction(
		loader, std::move(set),
		{{},
		 "Reads a table's rows from a SQL Server full backup, with no SQL Server, typed as TYPE mssql reads "
		 "them, values stored off row (LOBs, row-overflow, text) included; a type whose conversion is still to "
		 "come is its stored bytes. Virtual columns: _mssql_page (the row's page), _mssql_rid (its identity: a "
		 "heap row's original place, a clustered row's key), _mssql_page_lsn (the page's last change) and "
		 "_mssql_lob (the row's off-row values and their trees, NULL when it has none). Parallel on DuckDB's threads; "
		 "max_threads := n uses fewer, "
		 "max_memory := '2GB' bounds what it "
		 "reserves for decoding.",
		 {"SELECT * FROM mssql_backup_scan('/backups/sales_full.bak', 'dbo', 'orders')",
		  "SELECT count(*) FROM mssql_backup_scan('/backups/sales_full.bak', 'dbo', 'orders', max_threads := 2)",
		  "SELECT _mssql_page, _mssql_rid, id FROM mssql_backup_scan('/backups/sales_full.bak', 'dbo', 'orders')"},
		 {"backup"}});
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
