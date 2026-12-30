//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_snapshots_function.cpp
//
// Spec 085 task 24b (PR 4c-2, DQ-48): mssql_backup_snapshots -- one row per version of a backup history:
// an attached backup's (its catalog's history), or the files' (each one's header read, nothing else).
// Spec 090 C1: a log version's row too, its base's files and its path's (log_files).
//===----------------------------------------------------------------------===//

#include "backup/backup_snapshots_function.hpp"
#include "backup/backup_key_secret.hpp"
#include "duckdb/common/error_data.hpp"

#include "backup/backup_function_common.hpp"
#include "backup/backup_opened.hpp"
#include "catalog/backup/mssql_backup_catalog.hpp"
#include "mssql_function_docs.hpp"

#include <algorithm>
#include "duckdb/common/types/date.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *FUNCTION = "mssql_backup_snapshots";

struct Column {
	const char *name;
	LogicalType type;
};

std::vector<Column> Columns() {
	return {
		{"snapshot_id", LogicalType::BIGINT},
		{"snapshot_time", LogicalType::TIMESTAMP},
		{"backup_type", LogicalType::VARCHAR},
		{"is_copy_only", LogicalType::BOOLEAN},
		{"backup_start_date", LogicalType::TIMESTAMP},
		// Spec 089: the LSNs and the family GUID an importer's registry keeps per version, its last backup's (the
		// differential's for a differential), in mssql_backup_info's order.
		{"first_lsn", LogicalType::DECIMAL(25, 0)},
		{"last_lsn", LogicalType::DECIMAL(25, 0)},
		{"checkpoint_lsn", LogicalType::DECIMAL(25, 0)},
		{"database_backup_lsn", LogicalType::DECIMAL(25, 0)},
		{"differential_base_lsn", LogicalType::DECIMAL(25, 0)},
		{"backup_set_guid", LogicalType::UUID},
		{"differential_base_guid", LogicalType::UUID},
		{"recovery_fork_id", LogicalType::UUID},
		{"family_guid", LogicalType::UUID},
		{"history_break", LogicalType::BOOLEAN},
		{"is_default", LogicalType::BOOLEAN},
		{"database_name", LogicalType::VARCHAR},
		{"full_files", LogicalType::LIST(LogicalType::VARCHAR)},
		{"diff_files", LogicalType::LIST(LogicalType::VARCHAR)},
		{"log_files", LogicalType::LIST(LogicalType::VARCHAR)},
		// Spec 101 D4: which backup set of its files each backup is (RESTORE's FILE = n), beside them.
		{"full_position", LogicalType::INTEGER},
		{"diff_position", LogicalType::INTEGER},
		{"log_positions", LogicalType::LIST(LogicalType::INTEGER)},
		// Spec 101 E12: the backups the version's other data files are read from; NULL for one that carries them all.
		{"part_files", LogicalType::LIST(LogicalType::VARCHAR)}};
}

Value Timestamp(const MtfDate &d) {
	if (d.IsZero() || !Date::IsValid(d.year, d.month, d.day) || d.hour > 23 || d.minute > 59 || d.second > 59) {
		return Value(LogicalType::TIMESTAMP);
	}
	return Value::TIMESTAMP(d.year, d.month, d.day, d.hour, d.minute, d.second, 0);
}

//! An LSN in RESTORE HEADERONLY's numeric form; NULL when zero (not recorded).
Value LsnOrNull(const Lsn &lsn) {
	return lsn.IsZero() ? Value(LogicalType::DECIMAL(25, 0)) : LsnValue(lsn);
}

Value Uuid(const Guid &guid) {
	return guid.IsZero() ? Value(LogicalType::UUID) : Value::UUID(guid.ToString());
}

Value Files(const std::vector<std::string> &paths) {
	vector<Value> values;
	for (const auto &p : paths) {
		values.emplace_back(p);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(values));
}

struct SnapshotsBindData : public TableFunctionData {
	vector<vector<Value>> rows;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<SnapshotsBindData>();
		copy->rows = rows;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other) const override {
		// Not `==`: Value's throws on a NULL, and most rows hold some.
		const auto &other_rows = other.Cast<SnapshotsBindData>().rows;
		return std::equal(rows.begin(), rows.end(), other_rows.begin(), other_rows.end(),
						  [](const vector<Value> &a, const vector<Value> &b) {
							  return std::equal(a.begin(), a.end(), b.begin(), b.end(), Value::NotDistinctFrom);
						  });
	}
	//! Every EXECUTE binds again: an ATTACH OR REPLACE, or a file added, changes the versions.
	bool SupportStatementCache() const override {
		return false;
	}
};

struct SnapshotsState : public GlobalTableFunctionState {
	idx_t next = 0;
};

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
							  vector<Identifier> &names) {
	auto data = make_uniq<SnapshotsBindData>();
	auto paths = PathsOf(input.inputs[0], FUNCTION);
	for (const auto &column : Columns()) {
		names.emplace_back(column.name);
		return_types.push_back(column.type);
	}
	uint64_t default_version = 0;
	std::shared_ptr<const BackupHistory> history;
	try {
		// PR 3b: the call's validate_external_file_cache := -- an attached history's versions were listed at its
		// ATTACH or refresh, under its option.
		FileValidationScope validation(BackupAtOf(input.named_parameters, FUNCTION).validate_cache);
		history = HistoryOf(context, paths, default_version);
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", FUNCTION, e.what());
	} catch (MissingBackupKey &e) {
		throw MissingBackupKey(std::string(FUNCTION) + ": " + ErrorData(e).RawMessage());
	}
	for (const auto &v : history->versions) {
		const auto &full = history->backups[v.full];
		const auto &last = history->Last(v).set;
		vector<Value> row;
		row.push_back(Value::BIGINT(static_cast<int64_t>(v.number)));
		row.push_back(Timestamp(last.backup_finish_date));
		row.push_back(Value(v.IsLog() ? "log" : v.IsDifferential() ? "differential" : "full"));
		row.push_back(Value::BOOLEAN(last.is_copy_only));
		row.push_back(Timestamp(last.backup_start_date));
		row.push_back(LsnOrNull(last.first_lsn));
		row.push_back(LsnOrNull(last.last_lsn));
		row.push_back(LsnOrNull(last.checkpoint_lsn));
		row.push_back(LsnOrNull(last.database_backup_lsn));
		row.push_back(v.IsDifferential() && !v.IsLog() ? LsnOrNull(last.differential_base_lsn)
													   : Value(LogicalType::DECIMAL(25, 0)));
		row.push_back(Uuid(last.backup_set_guid));
		row.push_back(v.IsDifferential() && !v.IsLog() ? Uuid(last.differential_base_guid) : Value(LogicalType::UUID));
		row.push_back(Uuid(last.recovery_fork_id));
		row.push_back(Uuid(last.family_guid));
		row.push_back(Value::BOOLEAN(v.history_break));
		row.push_back(Value::BOOLEAN(v.number == default_version));
		row.push_back(last.database_name.empty() ? Value(LogicalType::VARCHAR) : Value(last.database_name));
		row.push_back(Files(full.paths));
		row.push_back(v.IsDifferential() ? Files(history->backups[v.diff].paths)
										 : Value(LogicalType::LIST(LogicalType::VARCHAR)));
		vector<Value> log_positions;
		if (v.IsLog()) {
			// Its path's files in LSN order, a striped log backup's families side by side; its own last.
			std::vector<std::string> paths;
			for (const auto log : v.logs) {
				const auto &files = history->backups[log].paths;
				paths.insert(paths.end(), files.begin(), files.end());
				for (size_t i = 0; i < files.size(); i++) {
					log_positions.push_back(Value::INTEGER(static_cast<int32_t>(history->backups[log].position)));
				}
			}
			row.push_back(Files(paths));
		} else {
			row.push_back(Value(LogicalType::LIST(LogicalType::VARCHAR)));
		}
		row.push_back(Value::INTEGER(static_cast<int32_t>(full.position)));
		row.push_back(v.IsDifferential() ? Value::INTEGER(static_cast<int32_t>(history->backups[v.diff].position))
										 : Value(LogicalType::INTEGER));
		row.push_back(v.IsLog() ? Value::LIST(LogicalType::INTEGER, std::move(log_positions))
								: Value(LogicalType::LIST(LogicalType::INTEGER)));
		std::vector<std::string> part_files;
		for (const auto &part : PartsOf(v)) {
			part_files.insert(part_files.end(), part.paths.begin(), part.paths.end());
			part_files.insert(part_files.end(), part.diff.begin(), part.diff.end());
		}
		row.push_back(part_files.empty() ? Value(LogicalType::LIST(LogicalType::VARCHAR)) : Files(part_files));
		data->rows.push_back(std::move(row));
	}
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SnapshotsState>();
}

void Execute(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SnapshotsState>();
	const auto &rows = input.bind_data->Cast<SnapshotsBindData>().rows;
	idx_t count = 0;
	while (state.next < rows.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &row = rows[state.next++];
		for (idx_t c = 0; c < row.size(); c++) {
			output.data[c].SetValue(count, row[c]);
		}
		count++;
	}
	output.SetChildCardinality(count);
}

// mssql_backup_refresh(name): the attached history read again, at execution (not at bind: an EXPLAIN or a
// PREPARE refreshes nothing).
struct RefreshBindData : public TableFunctionData {
	std::string name;
};

struct RefreshState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> RefreshBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
									 vector<Identifier> &names) {
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("mssql_backup_refresh: the name is NULL");
	}
	auto data = make_uniq<RefreshBindData>();
	data->name = input.inputs[0].ToString();
	names = {Identifier("versions_before"), Identifier("versions")};
	return_types = {LogicalType::BIGINT, LogicalType::BIGINT};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> RefreshInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<RefreshState>();
}

void RefreshExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RefreshState>();
	if (state.done) {
		output.SetChildCardinality(0);
		return;
	}
	state.done = true;
	const auto &name = input.bind_data->Cast<RefreshBindData>().name;
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		throw InvalidInputException(
			"mssql_backup_refresh: %s is not a backup attached as a catalog "
			"(ATTACH … (TYPE mssql_backup, history true))",
			name);
	}
	const auto counts = db->GetCatalog().Cast<MSSQLBackupCatalog>().Refresh(context);
	output.data[0].SetValue(0, Value::BIGINT(static_cast<int64_t>(counts.first)));
	output.data[1].SetValue(0, Value::BIGINT(static_cast<int64_t>(counts.second)));
	output.SetChildCardinality(1);
}

}  // namespace

std::shared_ptr<const BackupHistory> HistoryOf(ClientContext &context, const std::vector<std::string> &paths,
											   uint64_t &default_version, bool *attached) {
	if (attached) {
		*attached = false;
	}
	if (paths.size() == 1) {
		auto db = DatabaseManager::Get(context).GetDatabase(Identifier(paths.front()));
		if (db && db->GetCatalog().GetCatalogType() == MSSQLBackupCatalog::TYPE) {
			const auto versions = db->GetCatalog().Cast<MSSQLBackupCatalog>().VersionsOf(context);
			default_version = versions->default_version;
			if (attached) {
				*attached = true;
			}
			return versions->history;
		}
	}
	auto read = std::make_shared<BackupHistory>(ReadBackupHistory(context, paths));
	LogHistorySkipped(context, "the backups \"" + paths.front() + "\"", *read);
	default_version = read->Latest().number;
	return read;
}

void RegisterBackupSnapshotsFunction(ExtensionLoader &loader) {
	{
		TableFunctionSet refresh("mssql_backup_refresh");
		refresh.AddFunction(
			TableFunction("mssql_backup_refresh", {LogicalType::VARCHAR}, RefreshExecute, RefreshBind, RefreshInit));
		mssql::RegisterDocumentedFunction(
			loader, std::move(refresh),
			{{},
			 "Reads again the files of a backup history attached with ATTACH … (TYPE mssql_backup, history true): "
			 "the glob expanded again, the headers of new or changed files read (the others kept), and the "
			 "versions renumbered; a version already read keeps its catalog. Returns the number of versions "
			 "before and after.",
			 {"CALL mssql_backup_refresh('bk')"},
			 {"backup"}});
	}
	TableFunctionSet set(FUNCTION);
	const vector<LogicalType> arguments{LogicalType(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR)};
	for (const auto &argument : arguments) {
		TableFunction function(FUNCTION, {argument}, Execute, Bind, Init);
		// Spec 090 C3's speed-ups, PR 3b: DuckDB's per-file validate_external_file_cache for the files it lists.
		function.GetSignature().AddKeywordOnly("validate_external_file_cache", LogicalType::BOOLEAN,
											   Value(LogicalType::BOOLEAN));
		set.AddFunction(std::move(function));
	}
	mssql::RegisterDocumentedFunction(
		loader, std::move(set),
		{{},
		 "Lists the versions of a history of SQL Server backups, as ducklake_snapshots lists a lake's: each full "
		 "backup, and each differential over a full among the files, a state of the database at its finish, "
		 "numbered in that order. Each log backup a base reaches is a version too (backup_type 'log'): its base "
		 "the nearest full or differential at or before its end (full_files, diff_files), then the log backups "
		 "from there to it (log_files), continuous by LSN; such a version is read under recovery. Takes the "
		 "name of a backup attached with ATTACH … (TYPE mssql_backup) -- whose AT (VERSION => n) / AT "
		 "(TIMESTAMP => t) read these versions, or under recovery the database at that time -- or the files (a glob or "
		 "a list), each read for its header "
		 "only.",
		 {"SELECT snapshot_id, snapshot_time, backup_type FROM mssql_backup_snapshots('bk')",
		  "SELECT * FROM mssql_backup_snapshots('s3://backups/sales/*.bak')"},
		 {"backup"}});
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
