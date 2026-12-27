//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_changes_function.cpp
//
// Spec 085 task 24c (PR 4c-3, DQ-47): mssql_backup_schema_changes(source [, start_version :=,
// end_version :=, diff :=]) -- the schema changes from one state of a history to another, as an importer
// applies them before the rows.
//===----------------------------------------------------------------------===//

#include "backup/backup_changes_function.hpp"

#include "backup/backup_files.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_key_secret.hpp"
#include "backup/backup_log_truncates.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_schema_changes.hpp"
#include "backup/backup_snapshots_function.hpp"
#include "connection/mssql_settings.hpp"
#include "mssql_function_docs.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "mssql_reserved_bytes.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *FUNCTION = "mssql_backup_schema_changes";

//! A key's columns: each one's id, stored name and the name the scan reads it under (review of #816: on a
//! case-sensitive database `ID` and `id` are two columns, which the lake's names tell apart).
LogicalType KeyColumnsType() {
	child_list_t<LogicalType> fields;
	fields.emplace_back("column_id", LogicalType::INTEGER);
	fields.emplace_back("name", LogicalType::VARCHAR);
	fields.emplace_back("duckdb_name", LogicalType::VARCHAR);
	return LogicalType::LIST(LogicalType::STRUCT(std::move(fields)));
}

std::vector<std::pair<const char *, LogicalType>> Columns() {
	return {{"start_version", LogicalType::BIGINT},
			{"end_version", LogicalType::BIGINT},
			{"change_type", LogicalType::VARCHAR},
			{"object_type", LogicalType::VARCHAR},
			{"type", LogicalType::VARCHAR},
			{"is_ms_shipped", LogicalType::BOOLEAN},
			{"object_id", LogicalType::INTEGER},
			{"old_object_id", LogicalType::INTEGER},
			{"schema_name", LogicalType::VARCHAR},
			{"name", LogicalType::VARCHAR},
			{"old_schema_name", LogicalType::VARCHAR},
			{"old_name", LogicalType::VARCHAR},
			{"column_id", LogicalType::INTEGER},
			{"column_name", LogicalType::VARCHAR},
			{"old_column_name", LogicalType::VARCHAR},
			{"sql_type", LogicalType::VARCHAR},
			{"old_sql_type", LogicalType::VARCHAR},
			{"is_nullable", LogicalType::BOOLEAN},
			{"old_is_nullable", LogicalType::BOOLEAN},
			{"definition", LogicalType::VARCHAR},
			{"old_definition", LogicalType::VARCHAR},
			{"partitions", LogicalType::LIST(LogicalType::INTEGER)},
			{"reason", LogicalType::VARCHAR},
			// Spec 089 PR 1b: table_key_changed's key columns in each state (an empty list: keyless).
			{"key_columns", KeyColumnsType()},
			{"old_key_columns", KeyColumnsType()}};
}

//! A bound of the range: a version's number (an integer, a whole decimal, or a string that reads as one,
//! as DuckLake's METADATA_PARAMETERS sends it -- ResolveVersion checks it is whole), or a time (the last
//! version finished by it): a TIMESTAMP, a DATE, or a string that reads as a time.
BackupAt BoundOf(const Value &value) {
	BackupAt at;
	if (value.IsNull()) {
		return at;
	}
	at.value = value;
	const auto id = value.type().id();
	const bool numeric = value.type().IsNumeric();
	const bool reads_as_number =
		id == LogicalTypeId::VARCHAR && value.DefaultTryCastAs(LogicalType::DOUBLE, nullptr, true).has_value();
	at.unit = numeric || reads_as_number ? "version" : "timestamp";
	return at;
}

BackupAt Version(uint64_t number) {
	BackupAt at;
	at.unit = "version";
	at.value = Value::BIGINT(static_cast<int64_t>(number));
	return at;
}

struct ChangesBindData : public TableFunctionData {
	vector<std::string> paths;
	vector<std::string> diff;
	Value start, end;
	int8_t strict_layout = -1;				   // spec 097 D2
	int8_t validate_cache = -1;				   // spec 090 C3 PR 3b: validate_external_file_cache :=
	uint32_t position = 1, diff_position = 1;  // spec 101 D1 / D3
	bool position_given = false, diff_position_given = false;
	//! Spec 090 PR 2 (D10, owner 2026-12-03): the states as RESTORE gives them -- one state's copy against its final
	//! catalog (what the tail's committed DDL changed), two states each recovered. The call's, else an attached name's.
	bool recovery = false;
	//! Spec 089 D4 (review of #816): the call's `keys :=`, the key each table is matched by.
	bool has_keys = false;
	KeptKeys keys;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<ChangesBindData>();
		copy->recovery = recovery;
		copy->has_keys = has_keys;
		copy->keys = keys;
		copy->paths = paths;
		copy->diff = diff;
		copy->start = start;
		copy->end = end;
		copy->strict_layout = strict_layout;
		copy->validate_cache = validate_cache;
		copy->position = position;
		copy->diff_position = diff_position;
		copy->position_given = position_given;
		copy->diff_position_given = diff_position_given;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other_p) const override {
		const auto &other = other_p.Cast<ChangesBindData>();
		// NULL-safe: a bound is NULL by default, and Value's == is not defined on NULL.
		auto same = [](const Value &a, const Value &b) {
			return a.IsNull() == b.IsNull() && (a.IsNull() || (a.type() == b.type() && a == b));
		};
		return paths == other.paths && diff == other.diff && same(start, other.start) && same(end, other.end) &&
			   strict_layout == other.strict_layout && validate_cache == other.validate_cache &&
			   position == other.position && diff_position == other.diff_position && recovery == other.recovery &&
			   has_keys == other.has_keys && keys == other.keys;
	}
	//! Every EXECUTE binds again: the files, and a history's versions, are read at init.
	bool SupportStatementCache() const override {
		return false;
	}
};

struct ChangesState : public GlobalTableFunctionState {
	vector<vector<Value>> rows;
	idx_t next = 0;
};

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
							  vector<Identifier> &names) {
	auto data = make_uniq<ChangesBindData>();
	data->paths = PathsOf(input.inputs[0], FUNCTION);
	data->recovery = RecoveryParameterOf(context, input.named_parameters,
										 std::vector<std::string>(data->paths.begin(), data->paths.end()));
	data->diff = DiffPathsOf(input.named_parameters, FUNCTION);
	const auto call = BackupAtOf(input.named_parameters, FUNCTION);
	data->strict_layout = call.strict_layout;
	data->validate_cache = call.validate_cache;
	data->position = call.position;
	data->diff_position = call.diff_position;
	data->position_given = call.position_given;
	data->diff_position_given = call.diff_position_given;
	data->has_keys = KeptKeysOf(input.named_parameters, FUNCTION, data->keys);
	for (const auto &kv : input.named_parameters) {
		if (kv.first == "start_version") {
			data->start = kv.second;
		} else if (kv.first == "end_version") {
			data->end = kv.second;
		}
	}
	if (!data->diff.empty() && (!data->start.IsNull() || !data->end.IsNull())) {
		throw InvalidInputException(
			"%s: diff := names its two states (the full, and the full with the "
			"differential): start_version / end_version do not go beside it",
			FUNCTION);
	}
	for (const auto &column : Columns()) {
		names.emplace_back(column.first);
		return_types.push_back(column.second);
	}
	return std::move(data);
}

Value Text(const std::string &s) {
	return s.empty() ? Value(LogicalType::VARCHAR) : Value(s);
}

Value Id(int32_t id) {
	return id == 0 ? Value(LogicalType::INTEGER) : Value::INTEGER(id);
}

Value Nullable(int8_t value) {
	return value < 0 ? Value(LogicalType::BOOLEAN) : Value::BOOLEAN(value != 0);
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
	const auto &data = input.bind_data->Cast<ChangesBindData>();
	auto state = make_uniq<ChangesState>();
	const std::vector<std::string> paths(data.paths.begin(), data.paths.end());
	try {
		auto states =
			OpenTwoStates(context, paths, std::vector<std::string>(data.diff.begin(), data.diff.end()), data.start,
						  data.end, FUNCTION, data.recovery, data.recovery, data.strict_layout, data.position,
						  data.diff_position, data.position_given, data.diff_position_given, data.validate_cache);
		// Spec 090 PR 2: the recovered states' stores, from which a view's definition is read.
		std::shared_ptr<const RecoveredBackup> old_stage, new_stage;
		std::shared_ptr<const CatalogModel> old_model;
		// Spec 089 PR 1b: where each state's indexes are read (table_key_changed): its store and tables, the copy's
		// for one state's copy, a recovered stage's under recovery.
		const PageStore *old_index_store = nullptr;
		const BootstrapTables *old_index_tables = nullptr;
		if (data.recovery) {
			// Both models whole (RecoverCatalog keeps an attached backup's filters; the rows are filtered below).
			if (states.same) {
				// One state: its copy against its final catalog -- what the tail's committed DDL changed. The copy's
				// whole model, read before RecoverCatalog turns the catalog's tables to the final ones.
				states.old_catalog = states.new_catalog;
				old_model = WholeModel(*states.new_catalog, FUNCTION);
				old_index_store = states.new_catalog->pages->store.get();
				old_index_tables = states.new_catalog->tables;
			} else {
				old_stage = RecoverCatalog(context, *states.old_catalog, FUNCTION);
				states.old_catalog->model = old_stage->model;
				states.old_whole = old_stage->model;
				states.old_watermark = old_stage->watermark;  // ReadLoggedTruncates' bound for a log version
				old_index_store = old_stage->store.get();
				old_index_tables = old_stage->tables.get();
			}
			new_stage = RecoverCatalog(context, *states.new_catalog, FUNCTION);
			states.new_catalog->model = new_stage->model;
			states.new_whole = new_stage->model;
		} else if (states.same) {
			return std::move(state);  // one state: no change (DQ-47: an empty set, not an error)
		}
		const auto &old_catalog = states.old_catalog;
		const auto &new_catalog = states.new_catalog;
		if (!old_model) {
			old_model = old_catalog->model;
		}
		if (!old_index_store) {
			old_index_store = old_catalog->pages->store.get();
			old_index_tables = old_catalog->tables;
		}
		// Not across a history break, where every table reloads and no key event is made.
		IndexCatalog old_indexes, new_indexes;
		if (!states.history_break) {
			old_indexes = ReadStateIndexes(*old_catalog, *old_index_store, *old_index_tables, "the older state's");
			new_indexes =
				new_stage ? ReadStateIndexes(*new_catalog, *new_stage->store, *new_stage->tables, "the newer state's")
						  : ReadStateIndexes(*new_catalog, *new_catalog->pages->store, *new_catalog->tables,
											 "the newer state's");
		}
		const Value &start_number = states.start;
		const Value &end_number = states.end;
		const bool history_break = states.history_break;
		// Off-row definitions within MAX_CALL_OFF_ROW_BYTES a call, as mssql_backup_views reads them (review of
		// #549): past it a definition is NULL with the reason.
		uint64_t off_row_bytes = 0;
		const ViewDefinition definition = [&](bool old_state, const CatalogView &view) {
			const bool off_row = view.definition.state == ModuleDefinition::State::Deferred;
			if (off_row && off_row_bytes >= MAX_CALL_OFF_ROW_BYTES) {
				throw FormatError("its definition is stored off row, and the call's off-row definitions pass " +
								  std::to_string(MAX_CALL_OFF_ROW_BYTES) + " bytes in all");
			}
			const auto &catalog = old_state ? *old_catalog : *new_catalog;
			const auto &stage = old_state ? old_stage : new_stage;
			BindFiles bound(catalog.Binding());
			auto text = ReadModuleDefinition(stage ? *stage->store : *catalog.pages->store, view.definition,
											 "the definition of view " + view.name);
			if (off_row) {
				off_row_bytes += text.size();
			}
			return text;
		};
		// Under recovery the two models are whole: an attached backup's filters keep the objects they keep.
		std::shared_ptr<const std::function<bool(const std::string &, const std::string &)>> wants;
		if (data.recovery && paths.size() == 1) {
			const auto attached = FindAttachedBackup(context, paths.front());
			if (attached) {
				wants = attached->objects;
			}
		}
		// Spec 089 PR 1c (review of #823): the TRUNCATEs the logs between the states hold -- read only when a rowset
		// could hide one (#826).
		std::shared_ptr<const LoggedTruncates> truncates;
		if (!states.same && !states.history_break) {
			const PageStore &new_store = new_stage ? *new_stage->store : *new_catalog->pages->store;
			std::string asking;
			truncates = StepNeedsLoggedTruncates(states, states.written.get(), old_stage.get(), new_stage.get(),
												 new_store, *old_model, new_catalog->Model(), asking)
							? ReadLoggedTruncates(context, states, FUNCTION, asking)
							: NoLoggedTruncates(context, FUNCTION);
		}
		for (const auto &c : CompareCatalogs(
				 *old_model, new_catalog->Model(), history_break, definition, states.old_whole.get(),
				 states.new_whole.get(), history_break ? nullptr : &old_indexes, history_break ? nullptr : &new_indexes,
				 data.has_keys ? &data.keys : nullptr, truncates.get())) {
			if (wants && !(*wants)(c.schema_name, c.name) &&
				(c.old_name.empty() || !(*wants)(c.old_schema_name, c.old_name))) {
				continue;
			}
			vector<Value> row;
			row.push_back(start_number);
			row.push_back(end_number);
			row.emplace_back(c.change_type);
			row.emplace_back(c.object_type);
			row.emplace_back(c.type);
			row.push_back(Value::BOOLEAN(c.is_ms_shipped));
			row.push_back(Id(c.object_id));
			row.push_back(Id(c.old_object_id));
			row.push_back(Text(c.schema_name));
			row.push_back(Text(c.name));
			row.push_back(Text(c.old_schema_name));
			row.push_back(Text(c.old_name));
			row.push_back(Id(c.column_id));
			row.push_back(Text(c.column_name));
			row.push_back(Text(c.old_column_name));
			row.push_back(Text(c.sql_type));
			row.push_back(Text(c.old_sql_type));
			row.push_back(Nullable(c.is_nullable));
			row.push_back(Nullable(c.old_is_nullable));
			row.push_back(c.has_definition ? Value(c.definition) : Value(LogicalType::VARCHAR));
			row.push_back(c.has_old_definition ? Value(c.old_definition) : Value(LogicalType::VARCHAR));
			if (c.partitions.empty()) {
				row.push_back(Value(LogicalType::LIST(LogicalType::INTEGER)));
			} else {
				vector<Value> numbers;
				for (const auto n : c.partitions) {
					numbers.push_back(Value::INTEGER(n));
				}
				row.push_back(Value::LIST(LogicalType::INTEGER, std::move(numbers)));
			}
			row.push_back(Text(c.reason));
			auto names = [&c](const std::vector<SchemaChange::KeyColumn> &list, bool judged) {
				const LogicalType type = KeyColumnsType();
				if (!c.has_keys || !judged) {
					return Value(type);
				}
				vector<Value> values;
				for (const auto &k : list) {
					child_list_t<Value> f;
					f.emplace_back("column_id", Value::INTEGER(k.column_id));
					f.emplace_back("name", Text(k.name));
					f.emplace_back("duckdb_name", Text(k.duckdb_name));
					values.push_back(Value::STRUCT(std::move(f)));
				}
				return Value::LIST(ListType::GetChildType(type), std::move(values));
			};
			row.push_back(names(c.key_columns, c.key_judged));
			row.push_back(names(c.old_key_columns, c.old_key_judged));
			state->rows.push_back(std::move(row));
		}
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", FUNCTION, e.what());
	}
	return std::move(state);
}

void Execute(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ChangesState>();
	idx_t count = 0;
	while (state.next < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &row = state.rows[state.next++];
		for (idx_t c = 0; c < row.size(); c++) {
			output.data[c].SetValue(count, row[c]);
		}
		count++;
	}
	output.SetChildCardinality(count);
}

//! Spec 089 PR 1c (review of #823): one backup's TRUNCATEs (TruncateScanner), kept in the opened-file cache beside its
//! entry: small, and its log is read once. One whose log could not be read is kept too, with why (second review of
//! #823: it was opened and read again by every listing); a TDE database's log is not kept unread: with no secret for
//! its DEK the call is refused by name (a secret may be added), one whose DEK the backup does not name reads nothing.
class CachedTruncates : public ObjectCacheEntry {
public:
	explicit CachedTruncates(BackupTruncates truncates_p) : truncates(std::move(truncates_p)) {}
	explicit CachedTruncates(std::string unread_p) : unread(std::move(unread_p)) {}
	static string ObjectType() {
		return "mssql_backup_truncates";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(truncates.MemoryBytes() + unread.size());
	}
	BackupTruncates truncates;
	std::string unread;	 // why the log was not read; empty: read
};

//! The TRUNCATEs of the backup set at `position` of `paths` (TruncateScanner over its log: a log backup's whole, a data
//! backup's tail), its records streamed through the statement's files, a cursor's blocks and what the scan holds
//! reserved with DuckDB; opened under `strict_layout`, the states' (one cache entry, the attached backup's). A TDE
//! database's log is read under its DEK (spec 101 part 5): its key asked once a statement, a cached answer's too (087
//! D4), and with no secret holding it the call is refused by name (MissingBackupKey), as by every reader of that log --
//! when the logs are read: a step no rowset of which could hide a TRUNCATE (#826) opens none, and refuses nothing.
//! A log that cannot be read otherwise (one not whole, one whose DEK the backup does not name) is none, with a WARNING:
//! the units then say what they can (Truncated). A file the storage does not deliver (an I/O or HTTP error: gone,
//! refused, a timeout), at its open here or mid-read, fails the call, as any read of the states' files does: were it
//! a WARNING, an error (a transient one too) would list a TRUNCATE the units cannot tell (its reload took back the
//! page it freed) as updates in place (owner, review of #823).
shared_ptr<CachedTruncates> TruncatesOf(ClientContext &context, const std::vector<std::string> &paths,
										uint32_t position, int8_t strict_layout, const char *function) {
	BackupAt at;
	at.position = position;
	at.position_given = true;
	at.strict_layout = strict_layout;
	auto opened = OpenBackup(context, paths, std::vector<std::string>(), at);
	auto &cache = ObjectCache::GetObjectCache(context);
	const std::string key = opened.cache_key.empty() ? std::string() : "mssql_backup_truncates|" + opened.cache_key;
	auto unread = [&](const std::string &why) {
		DUCKDB_LOG_WARNING(context, "%s: the log of %s is not read for the TRUNCATEs between the states: %s", function,
						   BackupSetName(paths.front(), position), why);
		return shared_ptr<CachedTruncates>();
	};
	try {
		opened.backup->RequireLogKey(context);	// MissingBackupKey (HeldKeyMovedError among them) goes through
	} catch (FormatError &e) {
		return unread(e.what());  // a TDE log the backup names no DEK for
	}
	if (!key.empty()) {
		auto hit = cache.Get<CachedTruncates>(key);
		if (hit) {
			return hit->unread.empty() ? hit : unread(hit->unread);
		}
	}
	const auto &headers = opened.backup->Headers();
	try {
		BindFiles bound(opened.binding);
		ReservedBytes memory(BufferManager::GetBufferManager(context),
							 std::string(function) + ": the TRUNCATEs of a log between the states");
		memory.Hold(LOG_CURSOR_BYTES);
		// The set's log as the other readers take it: a striped set's dealt over its files (spec 101 part 4), not its
		// first file's stream (review of #823, roborev 3047).
		LogTailReader reader = headers.LogTail();
		LogTailCursor cursor(reader);
		TruncateScanner scanner(headers.Set().first_lsn, headers.Set().last_lsn);
		LogRecord r;
		uint64_t read = 0;
		while (cursor.Next(r)) {
			scanner.Add(r);
			if ((++read & 4095) == 0) {
				if (context.IsInterrupted()) {
					throw InterruptException();
				}
				memory.Hold(LOG_CURSOR_BYTES + scanner.Bytes());
			}
		}
		DUCKDB_LOG_DEBUG(context, "mssql_backup: the TRUNCATEs of %s read", BackupSetName(paths.front(), position));
		auto found = make_shared_ptr<CachedTruncates>(scanner.Finish());
		if (!key.empty()) {
			cache.Put(key, found);
		}
		return found;
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &e) {
		if (!key.empty()) {
			cache.Put(key, make_shared_ptr<CachedTruncates>(std::string(e.what())));
		}
		return unread(e.what());
	}
}

}  // namespace

bool ChangedByOpen(ClientContext &context, const OpenedCatalog &catalog, const CatalogTable &table) {
	const FuzzySummary *tail = nullptr;
	try {
		tail = &catalog.opened.backup->Fuzzy(context);
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &) {
		return true;  // the tail does not read: not known, so every page is compared
	} catch (MissingBackupKey &) {
		return true;
	}
	// The table's units first: few tables are in the tail, and its transactions may be many.
	bool changed = false;
	for (const auto &u : table.units) {
		changed = changed || tail->units.count(u.unit.auid) > 0;
	}
	if (!changed) {
		return false;
	}
	for (const auto &t : tail->transactions) {
		if (t.second.state == FuzzySummary::State::Open && t.second.row_operations > 0) {
			return true;
		}
	}
	return false;
}

TwoStates OpenTwoStates(ClientContext &context, const std::vector<std::string> &paths,
						const std::vector<std::string> &diff_paths, const Value &start_value, const Value &end_value,
						const char *function, bool open_same, bool recovery, int8_t strict_layout, uint32_t position,
						uint32_t diff_position, bool position_given, bool diff_position_given, int8_t validate_cache,
						const std::string &fuzzy) {
	TwoStates states;
	// PR 3b: the call's, else an attached backup's ATTACH option -- every file of the pair opened under it.
	states.validate_cache =
		validate_cache >= 0 || paths.size() != 1 ? validate_cache : AttachedValidateCache(context, paths.front());
	FileValidationScope validation(states.validate_cache);
	BackupAt layout;  // spec 097 D2: no version, the call's strict_layout := only
	layout.strict_layout = strict_layout;
	layout.validate_cache = validate_cache;
	states.logged_layout = strict_layout;
	if (!diff_paths.empty()) {
		// The full, and the full with the differential (spec 101: the sets the call names).
		layout.position = position;
		layout.position_given = position_given;
		layout.diff_position_given = diff_position_given;
		states.old_catalog = OpenBackupCatalog(context, paths, true, CatalogScope(), {}, layout, LogSteps(), fuzzy);
		layout.diff_position = diff_position;
		states.new_catalog =
			OpenBackupCatalog(context, paths, true, CatalogScope(), diff_paths, layout, LogSteps(), fuzzy);
		// Spec 089 PR 1c (review of #823): the differential's tail -- from the oldest transaction open at its start, so
		// a commit there whose BEGIN is earlier is no TRUNCATE read here (LoggedTruncates::Merge).
		TwoStates::LoggedSet set;
		set.paths = diff_paths;
		set.position = diff_position;
		states.logged_sets.push_back(std::move(set));
	} else {
		if (position != 1 || diff_position != 1) {
			throw BinderException(
				"%s: start_version := / end_version := pick versions of the files' history, every "
				"backup set of every file among them: position := / diff_position := go with "
				"diff := only",
				function);
		}
		// The history read once: its versions are opened by their files, checked against this read
		// (review: three reads of every header, which could disagree).
		uint64_t default_version = 0;
		bool attached = false;
		const auto history = HistoryOf(context, paths, default_version, &attached);
		if (recovery && !attached) {
			// Spec 090 C3: files' history is read with no log version (HistoryOf); under the call's recovery its
			// default is its latest version whatever its kind, as an attached history's with recovery is.
			BackupHistory readable(*history);
			readable.logs_readable = true;
			default_version = readable.Latest().number;
		}
		bool strict = false;
		bool given = false;
		if (attached && AttachedLayout(context, paths.front(), strict, given)) {
			// Spec 097 D2 (review of PR 1): the attached backup's layout, whatever states the bounds pick -- none
			// opened for one state. The ATTACH's, the same for every version: asked of the catalog the name finds
			// now, as HistoryOf found it; each version opened below is checked by its own layout too.
			RequireLayout(context, paths.front(), strict, given, layout);
			states.logged_layout = strict ? 1 : 0;	// its logs read through the attached backup's entries
		}
		const std::string what = std::string(function) + ": " + paths.front();
		// Spec 090 C3: under the call's recovery a log version is a bound as any other -- named by its number, or the
		// default (unset); without it a log version named by its number is refused by ResolveVersion, which says how
		// to read it, and the default is the full or differential version before it. A time is resolved among the full
		// and differential versions: a bound is a version, not a point in time (C5). The history is read as the call
		// reads it (C2b, review of #814: a history over files is read with no recovery whatever the call's), copied
		// only when that differs.
		std::unique_ptr<BackupHistory> by_number, data_only;
		auto as_read = [&history](bool readable, std::unique_ptr<BackupHistory> &copy) -> const BackupHistory & {
			if (history->logs_readable == readable) {
				return *history;
			}
			if (!copy) {
				copy.reset(new BackupHistory(*history));
				copy->logs_readable = readable;
			}
			return *copy;
		};
		auto resolve = [&](const BackupAt &at, const std::string &which) {
			const BackupHistory &h = at.unit == "version" ? as_read(recovery, by_number) : as_read(false, data_only);
			return ResolveVersion(h, &context, at, what + which);
		};
		const BackupAt end_at = BoundOf(end_value);
		// Unset: the default version -- under recovery whatever it is (C3), else, when it is a log version (the latest
		// or one snapshot_version pinned), the full or differential version before it.
		uint64_t data_default = default_version;
		while (!recovery && data_default > 1 && history->versions[data_default - 1].IsLog()) {
			data_default--;
		}
		const uint64_t end = end_at.IsSet() ? resolve(end_at, ", end_version") : data_default;
		uint64_t start = 0;
		const BackupAt start_at = BoundOf(start_value);
		if (start_at.IsSet()) {
			start = resolve(start_at, ", start_version");
		} else {
			// No start: the end state's full alone (DQ-47), version `end` itself when it is a full.
			const auto &e = history->versions[end - 1];
			for (const auto &v : history->versions) {
				if (v.full == e.full && !v.IsDifferential() && !v.IsLog()) {
					start = v.number;
				}
			}
			if (start == 0) {
				// Spec 101 E13, E15: its full is a backup of some of the files, no version of the history.
				throw InvalidInputException(
					"%s: version %llu is read over \"%s\" and backups of other files, and that "
					"one alone is no version to compare it with: give start_version",
					function, (unsigned long long)end, history->backups[e.full].Name());
			}
		}
		if (start > end) {
			throw InvalidInputException("%s: start_version %llu is after end_version %llu", function,
										(unsigned long long)start, (unsigned long long)end);
		}
		states.start = Value::BIGINT(static_cast<int64_t>(start));
		states.end = Value::BIGINT(static_cast<int64_t>(end));
		for (uint64_t v = start + 1; v <= end; v++) {
			states.history_break = states.history_break || history->versions[v - 1].history_break;
		}
		// Spec 090 C3: a step to or from a log version, or across fulls, reads the pages it wrote from the history's
		// log backups (FindStepWritten, once the older state's W is known), on the newer state's recovery fork.
		if (recovery && start && start != end && !states.history_break) {
			const auto &older = history->versions[start - 1];
			const auto &newer = history->versions[end - 1];
			states.by_logs = older.IsLog() || newer.IsLog() || older.full != newer.full;
			if (states.by_logs) {
				const size_t last = newer.IsLog()			 ? newer.logs.back()
									: newer.IsDifferential() ? newer.diff
															 : newer.full;
				const Guid &fork = history->backups[last].set.recovery_fork_id;
				for (const auto &b : history->backups) {
					if (b.set.kind == BackupKind::Log && b.set.recovery_fork_id.bytes == fork.bytes) {
						states.step_logs.push_back({b.paths, b.position, b.set.first_lsn, b.set.last_lsn,
													b.set.backup_set_guid, b.set.has_bulk_logged_data});
					}
				}
				// By first LSN, the longer of two that start together first (a copy-only log backup beside the one
				// on the path is passed over then).
				std::sort(states.step_logs.begin(), states.step_logs.end(),
						  [](const TwoStates::StepLog &a, const TwoStates::StepLog &b) {
							  if (!(a.first <= b.first && b.first <= a.first)) {
								  return !(b.first <= a.first);
							  }
							  return !(a.last <= b.last);
						  });
			}
		}
		auto open = [&](uint64_t number) {
			if (attached) {
				// By its key in the history read above, not its number: a refresh meanwhile renumbers them.
				BackupAt at = Version(number);
				at.key = AttachedStateKey(*history, number);
				at.strict_layout = layout.strict_layout;  // the call's, for a version opened now (the catalog's Opener)
				const auto backup = FindAttachedBackup(context, paths.front(), at);
				if (!backup) {
					// Detached since HistoryOf read its versions (review of 097 PR 1).
					throw InvalidInputException("%s: %s is no longer attached: run the statement again", function,
												paths.front());
				}
				RequireAttachedLayout(context, *backup, paths.front(), layout);
				std::shared_ptr<OpenedCatalog> catalog(
					OpenAttachedCatalog(context, *backup, layout.validate_cache, fuzzy).release());
				// Every object's model: what rowset owners are found in, between two states only.
				if (backup->objects && start != end) {
					(number == start ? states.old_whole : states.new_whole) =
						WholeModel(*catalog, "attached backup " + backup->name);
				}
				return catalog;
			}
			const auto &v = history->versions[number - 1];
			const auto &full = history->backups[v.full].paths;
			std::vector<std::string> diff;
			// Spec 101 D4: the sets of their files the version's backups are.
			BackupAt sets = layout;
			sets.position = history->backups[v.full].position;
			sets.position_given = sets.diff_position_given = true;	// the history named them
			if (v.IsDifferential()) {
				diff = history->backups[v.diff].paths;
				sets.diff_position = history->backups[v.diff].position;
			}
			// Spec 090 C3: a log version, its path's log backups after them (read under recovery only: resolved above).
			LogSteps logs;
			for (size_t step : v.logs) {
				logs.push_back({history->backups[step].paths, history->backups[step].position});
			}
			std::shared_ptr<OpenedCatalog> catalog(
				OpenBackupCatalog(context, full, true, CatalogScope(), diff, sets, logs, fuzzy, PartsOf(v)).release());
			CheckVersionFiles(*catalog->opened.backup, *history, v, "the backups \"" + paths.front() + "\"", false);
			return catalog;
		};
		if (start == end) {
			// One state: no change, but table_changes names its columns by it (opened from this read, not
			// its number read again).
			states.same = true;
			if (open_same) {
				states.new_catalog = open(end);
			}
			return states;
		}
		// Spec 090 C3's speed-ups (PR 3): both versions' backups -- their fulls, differentials and their paths' log
		// backups -- opened side by side for the query, one round trip over httpfs where each version's path waited on
		// the other's (ByteSource::OpenSideBySide; every open of them later in the query takes these). The step's logs
		// are opened where they are chosen (FindStepWritten).
		{
			vector<std::string> files;	// DuckDB's vector, as OpenSideBySide takes it
			auto add = [&](size_t backup) {
				for (const auto &p : history->backups[backup].paths) {
					files.push_back(p);
				}
			};
			for (uint64_t number : {start, end}) {
				const auto &v = history->versions[number - 1];
				add(v.full);
				if (v.IsDifferential()) {
					add(v.diff);
				}
				for (size_t step : v.logs) {
					add(step);
				}
				for (const auto &part : PartsOf(v)) {
					files.insert(files.end(), part.paths.begin(), part.paths.end());
					files.insert(files.end(), part.diff.begin(), part.diff.end());
				}
			}
			ByteSource::OpenSideBySide(context, files);
		}
		states.old_catalog = open(start);
		states.new_catalog = open(end);
		// Every backup of the history whose records reach the older state's LastLSN and begin before the newer
		// state's: the older state's own (second review of #823: its tail holds the BEGIN of a transaction open at its
		// end, which a TRUNCATE after it may be part of), the log backups between them (and the one holding the newer
		// state's end), the later data backups' tails. A gap in them leaves a TRUNCATE there to the units (Truncated).
		// Of the newer state's database and recovery fork only (review of #823): a restore to a point leaves the
		// abandoned fork's later logs over the same LSNs, their transaction ids again from the restore point.
		// Spec 090 C3 (review): an older log version's transactions open at its end may have begun in an earlier
		// backup of its path, whose records from its base's tail on hold the BEGIN of every one open at it
		// (RecoveredBackup::watermark): its path's backups are taken too -- not another backup ending before its
		// LastLSN (a copy-only log beside the path), which the path covers --, and ReadLoggedTruncates leaves out
		// those ending before its W, known once it is recovered (logged_to_watermark).
		const auto &older = history->versions[start - 1];
		const Lsn after = history->Last(older).set.last_lsn;
		std::vector<bool> on_path(history->backups.size(), false);
		if (older.IsLog()) {
			on_path[older.IsDifferential() ? older.diff : older.full] = true;
			for (size_t step : older.logs) {
				on_path[step] = true;
			}
		}
		states.logged_to_watermark = older.IsLog();
		const auto &upto_set = history->Last(history->versions[end - 1]).set;
		const Lsn upto = upto_set.last_lsn;
		for (size_t i = 0; i < history->backups.size(); i++) {
			const auto &b = history->backups[i];
			if (b.set.recovery_fork_id.bytes != upto_set.recovery_fork_id.bytes ||
				b.set.family_guid.bytes != upto_set.family_guid.bytes) {
				continue;
			}
			if ((on_path[i] || after <= b.set.last_lsn) && !(upto <= b.set.first_lsn)) {
				TwoStates::LoggedSet set;
				set.paths = b.paths;
				set.position = b.position;
				set.last = b.set.last_lsn;
				states.logged_sets.push_back(std::move(set));
			}
		}
		// Spec 101 E15: the backups of the older state's other files, whose tail may be the first on its path.
		for (const auto &part : older.parts) {
			if (older.IsLog() && part.brought && !(upto <= part.Last().set.first_lsn)) {
				TwoStates::LoggedSet set;
				set.paths = part.Last().paths;
				set.position = part.Last().position;
				set.last = part.Last().set.last_lsn;
				states.logged_sets.push_back(std::move(set));
			}
		}
		// A unit's last word is the latest log's (LoggedTruncates::Merge).
		std::stable_sort(states.logged_sets.begin(), states.logged_sets.end(),
						 [](const TwoStates::LoggedSet &a, const TwoStates::LoggedSet &b) {
							 return a.last <= b.last && !(b.last <= a.last);
						 });
	}
	// What the older state holds as of, its copies read as they are (spec 089 D2): the start of its last backup's tail
	// -- a page written since is not below it; and whether the newer state is a differential over the older state's own
	// full.
	const auto &old_backup = *states.old_catalog->opened.backup;
	const auto &new_backup = *states.new_catalog->opened.backup;
	// Without recovery: the copies as read, from the start of the older state's last backup's tail. Under it the caller
	// puts in the older state's recovered W (RecoveredBackup::watermark; a log version's over its path, C2a).
	states.old_watermark = old_backup.Headers().Set().TailStart();
	states.new_last = new_backup.Headers().Set().last_lsn;
	// Two data versions: whether the newer is a differential over the older's full (its own pages then the ones that
	// may have changed). A log version's base is the version below it on its path, not a full: a step with one is
	// read from the log backups (by_logs), else every page compared.
	if (!old_backup.IsLogVersion() && !new_backup.IsLogVersion()) {
		const auto &old_full = old_backup.Base() ? *old_backup.Base() : old_backup;
		states.same_full = new_backup.Base() && new_backup.Base()->Headers().Set().backup_set_guid.bytes ==
													old_full.Headers().Set().backup_set_guid.bytes;
	}
	return states;
}

std::shared_ptr<const LoggedTruncates> ReadLoggedTruncates(ClientContext &context, const TwoStates &states,
														   const char *function, const std::string &asking) {
	FileValidationScope validation(states.validate_cache);	// PR 3b: as the states' files
	if (states.same || states.history_break || !states.old_catalog || !states.new_catalog) {
		return nullptr;
	}
	std::vector<shared_ptr<CachedTruncates>> held;
	std::vector<const BackupTruncates *> logs;
	auto wanted = [&](const TwoStates::LoggedSet &set) {
		// One ending before the older log version's W holds no BEGIN of a transaction open at it (spec 090 C3).
		return !states.logged_to_watermark || states.old_watermark <= set.last;
	};
	{
		// Spec 090 C3's speed-ups (PR 3): their files opened side by side, once a query.
		vector<std::string> files;
		for (const auto &set : states.logged_sets) {
			if (wanted(set)) {
				files.insert(files.end(), set.paths.begin(), set.paths.end());
			}
		}
		ByteSource::OpenSideBySide(context, files);
	}
	for (const auto &set : states.logged_sets) {
		if (!wanted(set)) {
			continue;
		}
		auto found = TruncatesOf(context, set.paths, set.position, states.logged_layout, function);
		if (found) {
			logs.push_back(&found->truncates);
			held.push_back(std::move(found));
		}
	}
	DUCKDB_LOG_DEBUG(context, "%s: the TRUNCATEs between the states read from %llu backups' logs%s", function,
					 (unsigned long long)held.size(), asking.empty() ? "" : (" (for " + asking + ")").c_str());
	return std::make_shared<LoggedTruncates>(
		LoggedTruncates::Merge(logs, states.old_catalog->opened.backup->Headers().Set().last_lsn,
							   states.new_catalog->opened.backup->Headers().Set().last_lsn));
}

// Spec 090 C3: the contexts of records that write no page of the unit they name -- the allocation maps (GAM, SGAM, IAM,
// PFS, the differential and bulk-changed maps), the boot page's, the file header's, diagnostics.
static bool WritesNoPageOfItsUnit(uint8_t context) {
	switch (context) {
	case 0x07:	// LCX_DIAGNOSTICS
	case 0x08:	// LCX_GAM
	case 0x09:	// LCX_SGAM
	case 0x0a:	// LCX_IAM
	case 0x0b:	// LCX_PFS
	case 0x0d:	// LCX_OBJECT_ID (the boot page's next object id)
	case 0x11:	// LCX_FILE_HEADER
	case 0x14:	// LCX_BOOT_PAGE
	case 0x17:	// LCX_BOOT_PAGE_CKPT
	case 0x18:	// LCX_DIFF_MAP
	case 0x19:	// LCX_ML_MAP
		return true;
	default:
		return false;
	}
}

//! The page types that are no unit's (m_type): GAM, SGAM, PFS, the boot page, the file header, the differential and the
//! bulk-changed map.
static bool IsAllocationMapPage(uint8_t type) {
	return type == 8 || type == 9 || type == 11 || type == 13 || type == 15 || type == 16 || type == 17;
}
static constexpr uint8_t PAGE_TYPE_IAM = 10;

//! Spec 090 C3's speed-ups (PR 6, review of #887): the pages the data section of the log backup of set `set` carries,
//! where a state's version read them already -- its own entry of the path (each version over its base), whose index
//! keeps each page as its header named it (OpenBackupPages, for ChainMap) --; null when neither state's path holds it.
static const PageIndex *CarriedByAVersion(const TwoStates &states, const Guid &set) {
	for (const auto *state : {states.new_catalog.get(), states.old_catalog.get()}) {
		if (!state) {
			continue;
		}
		for (const OpenedBackup *b = state->opened.backup.get(); b && b->IsLogVersion(); b = b->Base().get()) {
			if (b->Headers().Set().backup_set_guid.bytes == set.bytes) {
				return &b->Pages().index;
			}
		}
	}
	return nullptr;
}

//! Spec 090 C3's speed-ups (PR 2): the pages a step wrote (WrittenPages), or why they are not known, kept in the
//! instance's object cache by the step -- its log backups' sets, the older state's W, the newer state's LastLSN, the
//! layout they are opened under: the files of a set do not change under one key (a replaced file is another set,
//! another history). Weighed by its lists (the cache reserves them with DuckDB's pool; the build's own reservation is
//! let go once kept). Not kept: what a missing key, the storage or memory_limit refused (the next call may read it).
class CachedStepWritten : public ObjectCacheEntry {
public:
	CachedStepWritten(std::shared_ptr<const WrittenPages> written_p, std::string unknown_p, uint64_t bytes_p)
		: written(std::move(written_p)), unknown(std::move(unknown_p)), bytes(bytes_p) {}
	static string ObjectType() {
		return "mssql_backup_step_written";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(bytes + unknown.size() + 64);
	}
	std::shared_ptr<const WrittenPages> written;
	std::string unknown;  // why the step's pages are not known; empty: known
	uint64_t bytes;
};

std::shared_ptr<const WrittenPages> StepWritten(ClientContext &context, const TwoStates &states, const Lsn &watermark) {
	FileValidationScope validation(states.validate_cache);	// PR 3b: as the states' files
	if (!states.by_logs) {
		return nullptr;
	}
	auto less = [](const Lsn &a, const Lsn &b) { return !(b <= a); };
	// The log backups covering [W, the newer state's LastLSN), each starting where the ones before it reached; a hole
	// (a log backup missing from the files) leaves the step's pages unknown.
	std::vector<const TwoStates::StepLog *> chosen;
	Lsn reached = watermark;
	for (const auto &l : states.step_logs) {
		if (!less(reached, states.new_last)) {
			break;
		}
		if (!less(reached, l.last)) {
			continue;  // ends where the range is already covered (a copy-only log backup beside the path, say)
		}
		if (less(reached, l.first)) {
			break;	// a hole
		}
		chosen.push_back(&l);
		reached = l.last;
	}
	if (less(reached, states.new_last)) {
		DUCKDB_LOG_DEBUG(context,
						 "mssql_backup: the step's pages not read from its log backups: none of them starts at LSN %s",
						 reached.ToDecimal().c_str());
		return nullptr;
	}
	// The layout the logs are opened under (the call's, else the setting's: StrictLayoutOf), as OpenBackup takes it.
	BackupAt layout;
	layout.strict_layout = states.logged_layout;
	std::string key = std::string("mssql_backup_step_written|") + (StrictLayoutOf(context, layout) ? "1" : "0") + "|" +
					  watermark.ToDecimal() + "|" + states.new_last.ToDecimal();
	for (const TwoStates::StepLog *l : chosen) {
		key += "|" + l->set_guid.ToString() + "@" + std::to_string(l->position);
		for (const auto &path : l->paths) {
			key += "\t" + path;
		}
	}
	// mssql_backup_cache = false: every call reads anew (as every other cached entry of the reader).
	const bool keeping = MSSQLSettingBool(context, "mssql_backup_cache");
	auto &cache = ObjectCache::GetObjectCache(context);
	vector<std::string> files;
	for (const TwoStates::StepLog *l : chosen) {
		files.insert(files.end(), l->paths.begin(), l->paths.end());
	}
	auto unknown = [&](const std::string &why, bool keep) -> std::shared_ptr<const WrittenPages> {
		// The statement goes on without these logs: what failed to open ahead is not a later reader's failure
		// (ReadLoggedTruncates, which asks for the logs again; review of #858).
		ByteSource::ForgetFailures(context, files);
		DUCKDB_LOG_DEBUG(context, "mssql_backup: the step's pages not read from its log backups: %s", why.c_str());
		if (keep && keeping) {
			cache.Put(key, make_shared_ptr<CachedStepWritten>(nullptr, why, 0));
		}
		return nullptr;
	};
	auto open_log = [&](const TwoStates::StepLog &l) {
		BackupAt at;
		at.strict_layout = states.logged_layout;  // the states' layout: an attached backup's, else the call's
		at.position = l.position;
		at.position_given = true;
		return OpenBackup(context, l.paths, std::vector<std::string>(), at);
	};
	auto hit = keeping ? cache.Get<CachedStepWritten>(key) : nullptr;
	if (hit) {
		if (!hit->written) {
			// A step known not to be read from its logs: no page of it kept, nothing to open (review of #855).
			DUCKDB_LOG_DEBUG(context, "mssql_backup: the step's pages not read from its log backups: %s (kept)",
							 hit->unknown.c_str());
			return nullptr;
		}
		ByteSource::OpenSideBySide(context, files);	 // the key check opens each (PR 3)
		// 087 D4: what was kept is served to a statement whose session holds every key its logs need -- each opened as
		// a miss opens it (RequireKeysHeld: an encrypted backup's certificate) and its log's DEK asked (a TDE log) --,
		// never past a DROP SECRET or to another session. Under the miss's policy (review of #855): a log gone or out
		// of reach since, one that does not read, a key missing -- the step's pages unknown, every page compared, as a
		// first call would have found; a file changed under the statement and an interrupt go on.
		try {
			for (const TwoStates::StepLog *l : chosen) {
				open_log(*l).backup->RequireLogKey(context);
			}
		} catch (FileChangedError &) {
			throw;
		} catch (FormatError &e) {
			return unknown(e.what(), false);
		} catch (MissingBackupKey &e) {
			return unknown(e.what(), false);
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &e) {
			ErrorData data(e);
			const auto type = data.Type();
			if (type == ExceptionType::INTERRUPT || context.IsInterrupted()) {
				throw InterruptException();
			}
			if (type != ExceptionType::IO && type != ExceptionType::HTTP && type != ExceptionType::OUT_OF_MEMORY) {
				throw;
			}
			return unknown(data.RawMessage(), false);
		}
		DUCKDB_LOG_DEBUG(context,
						 "mssql_backup: the step's pages from %llu log backups: %llu pages of %llu units (kept)",
						 (unsigned long long)chosen.size(), (unsigned long long)hit->written->pages.size(),
						 (unsigned long long)hit->written->by_unit.size());
		return hit->written;
	}
	// Spec 090 C3's speed-ups (PR 3): the chosen logs opened side by side, once a statement (most are the newer
	// version's path's, opened already).
	ByteSource::OpenSideBySide(context, files);
	// Built under a reservation of its own; kept, it is the cache's to weigh.
	auto written = std::make_shared<WrittenPages>();
	written->memory.reset(new ReservedBytes(BufferManager::GetBufferManager(context),
											"the pages a step between two versions wrote (spec 090 C3)"));
	std::unordered_map<uint64_t, std::unordered_set<uint64_t>> unit_pages;	// by_unit's, each page once per unit
	uint64_t bytes = 0;
	auto write_page = [&](uint64_t page_key, bool has_unit, uint64_t unit) {
		if (written->pages.insert(page_key).second) {
			bytes += 48;
		}
		if (has_unit && unit_pages[unit].insert(page_key).second) {
			written->by_unit[unit].push_back(
				PagePointer{static_cast<uint32_t>(page_key), static_cast<uint16_t>(page_key >> 32)});
			bytes += 48;
		}
	};
	try {
		for (const TwoStates::StepLog *l : chosen) {
			OpenedForStatement opened = open_log(*l);
			if (opened.backup->Headers().Set().backup_set_guid.bytes != l->set_guid.bytes) {
				// Not the backup the history read (a file replaced since): the step's pages unknown.
				return unknown("\"" + l->paths.front() + "\" is not the backup set the history read", false);
			}
			// Spec 090 C3's speed-ups (c): the same pass reads the log's TRUNCATEs (TruncatesOf's, kept as it keeps
			// them), so the change functions' ReadLoggedTruncates does not read the log again.
			const std::string truncates_key =
				opened.cache_key.empty() ? std::string() : "mssql_backup_truncates|" + opened.cache_key;
			std::unique_ptr<TruncateScanner> scanner;
			if (!truncates_key.empty() && !cache.Get<CachedTruncates>(truncates_key)) {
				const auto &set = opened.backup->Headers().Set();
				scanner.reset(new TruncateScanner(set.first_lsn, set.last_lsn));
			}
			ReservedBytes scanning(BufferManager::GetBufferManager(context),
								   "the TRUNCATEs of a log between the states, read with the step's pages");
			uint64_t read = 0;
			std::unordered_set<uint64_t> marked;  // the extents its minimally logged operations marked, by key
			ReservedBytes marking(BufferManager::GetBufferManager(context),
								  "the extents a log's minimally logged operations marked");
			BindFiles bound(opened.binding);
			opened.backup->TailRecordsOf(context)([&](const LogRecord &r) {
				if (scanner) {
					scanner->Add(r);
					if ((++read & 4095) == 0) {
						scanning.Hold(scanner->Bytes());
					}
				}
				if (!r.has_page || !less(r.lsn, states.new_last)) {
					return;
				}
				if (r.context == 0x19 && r.op == 0x07) {
					// LOP_SET_BITS in LCX_ML_MAP: a minimally logged operation marks its extents in the bulk-changed
					// map: its pages are in the log backup's data (below). One marked before W too: a later operation
					// may write it with no mark of its own. A log backup clearing the map (LOP_CLEAR_GAM_BITS) writes
					// no page of a unit.
					if (!AddMarkedExtents(r, marked)) {
						throw FormatError("a record of the bulk-changed map at LSN " + r.lsn.ToDecimal() +
										  " does not read");
					}
					marking.Hold(marked.size() * 48);
				}
				if (less(r.lsn, watermark)) {
					return;
				}
				const uint64_t key = (static_cast<uint64_t>(r.file) << 32) | r.page;
				if (r.op == log_op::FORMAT_PAGE && written->formatted.insert(key).second) {
					bytes += 48;  // an IAM page's too: before the allocation maps' records are left out
				}
				// A write of a page of the unit it names -- its rows, an index's pages, a bulk operation's page --,
				// not an allocation map's that names it, nor a system transaction's marker.
				if (WritesNoPageOfItsUnit(r.context) || r.op == 0x16) {
					return;
				}
				write_page(key, r.has_allocation_unit, r.allocation_unit);
				if (bytes >= written->memory->Held() + (1u << 20)) {
					written->memory->Hold(bytes);
				}
			});
			if (scanner) {
				DUCKDB_LOG_DEBUG(context, "mssql_backup: the TRUNCATEs of %s read with the step's pages",
								 BackupSetName(l->paths.front(), l->position));
				cache.Put(truncates_key, make_shared_ptr<CachedTruncates>(scanner->Finish()));
			}
			if (l->bulk || !marked.empty()) {
				// Spec 090 C3's speed-ups (PR 6): what a minimally logged operation wrote no record says: the extents
				// it marked are the log backup's data (E25), each page's header naming its unit and its LSN -- one
				// below W holds what the older state does (an extent is carried whole, and again by the next log backup
				// after a copy-only one). A page written past the newer state's end is kept, its content in the step
				// not told; in an extent marked before that end its unit in the step is not either (a table dropped
				// since, its extent another's now): units_known. An extent marked and not carried: the step's pages not
				// known.
				marking.Hold(2 * marked.size() * 48);  // and those not seen carried yet
				uint64_t taken = 0;
				std::unordered_set<uint64_t> missing(marked);
				auto take = [&](const CarriedPage &c) {
					const uint64_t page_key = (static_cast<uint64_t>(c.file) << 32) | c.page;
					const uint64_t extent = (static_cast<uint64_t>(c.file) << 32) | (c.page / PAGES_PER_EXTENT);
					missing.erase(extent);
					if (!c.unformatted && (IsAllocationMapPage(c.type) || less(c.lsn, watermark))) {
						return;
					}
					const bool later = c.unformatted || !less(c.lsn, states.new_last);
					if (later && marked.count(extent)) {
						written->units_known = false;
					}
					// Laid out by the operation, with no FORMAT_PAGE.
					if (written->formatted.insert(page_key).second) {
						bytes += 48;
					}
					if (c.type != PAGE_TYPE_IAM) {
						write_page(page_key, !c.unformatted, c.unit);
					}
					taken++;
					if (bytes >= written->memory->Held() + (1u << 20)) {
						written->memory->Hold(bytes);
					}
				};
				const PageIndex *read_already = CarriedByAVersion(states, l->set_guid);
				if (read_already) {
					for (size_t p = 0; p < read_already->PassCount(); p++) {
						for (const CarriedPage &c : read_already->Pass(p).map.pages) {
							take(c);
						}
					}
				} else {
					ReservedBytes listing(BufferManager::GetBufferManager(context),
										  "the pages of a log backup's data (BULK_LOGGED)");
					for (const CarriedPage &c :
						 CarriedPagesOf(opened.backup->Headers(), [&](uint64_t hold) { listing.Hold(hold); })) {
						take(c);
					}
				}
				if (!missing.empty()) {
					return unknown("\"" + l->paths.front() + "\" does not carry " + std::to_string(missing.size()) +
									   " of the extents its minimally logged operations marked",
								   true);
				}
				DUCKDB_LOG_DEBUG(
					context, "mssql_backup: %llu of the step's pages from the data of \"%s\" (minimally logged%s)%s",
					(unsigned long long)taken, l->paths.front().c_str(), read_already ? "; read for its version" : "",
					written->units_known ? "" : "; the unit of some not known");
			}
		}
		written->memory->Hold(bytes);  // inside the try: an OutOfMemoryException here falls back too
	} catch (FileChangedError &) {
		throw;	// a file changed under the statement: no answer from it
	} catch (FormatError &e) {
		// A log backup on neither version's path that does not read: the step's pages unknown, every page compared.
		return unknown(e.what(), true);
	} catch (MissingBackupKey &e) {
		// An encrypted one with no key (a copy-only log backup under another certificate, say) -- one ending before
		// the older state's LastLSN: one past it refuses the call when its TRUNCATEs are read (ReadLoggedTruncates,
		// TruncatesOf: only when a rowset could hide one, #826). Not kept: a secret may be added.
		return unknown(e.what(), false);
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &e) {
		// A typed exception, or one a read-ahead fetch's ErrorData rethrew as a plain Exception of its type (as
		// backup_files' sweep reads it).
		ErrorData data(e);
		const auto type = data.Type();
		if (type == ExceptionType::INTERRUPT || context.IsInterrupted()) {
			throw InterruptException();
		}
		if (type != ExceptionType::IO && type != ExceptionType::HTTP && type != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
		// One gone or out of reach since the history was listed (a local file, or s3:// / https://), or more pages
		// than memory_limit leaves room for (review of C3): the versions themselves may read, every page compared. Not
		// kept: the next call may read it.
		return unknown(data.RawMessage(), false);
	}
	DUCKDB_LOG_DEBUG(context, "mssql_backup: the step's pages from %llu log backups: %llu pages of %llu units",
					 (unsigned long long)chosen.size(), (unsigned long long)written->pages.size(),
					 (unsigned long long)written->by_unit.size());
	std::shared_ptr<const WrittenPages> kept;
	if (keeping) {
		written->memory.reset();  // the cache weighs it now
		kept = std::move(written);
		cache.Put(key, make_shared_ptr<CachedStepWritten>(kept, std::string(), bytes));
	} else {
		kept = std::move(written);	// held by the call, under its own reservation
	}
	return kept;
}

std::shared_ptr<const LoggedTruncates> NoLoggedTruncates(ClientContext &context, const char *function) {
	DUCKDB_LOG_DEBUG(context, "%s: no rowset could hide a TRUNCATE between the states: their logs are not read",
					 function);
	return nullptr;
}

bool TableNeedsLoggedTruncates(const TwoStates &states, const WrittenPages *written, const RecoveredBackup *old_stage,
							   const RecoveredBackup *new_stage, const PageStore &new_store, const CatalogTable &old_t,
							   const CatalogTable &new_t, int64_t &page_reads_left) {
	// The copies compared as they are: a TRUNCATE in the newer backup's own tail, after its data pass copied the page
	// it took back, leaves that copy below the older state's W -- only the logs tell it. Under recovery with a catalog
	// not exact, a unit's row may be the copy's.
	if (!old_stage || !new_stage || !StorageRowsExact(*old_stage) || !StorageRowsExact(*new_stage)) {
		return true;
	}
	return AsksLoggedTruncates(old_t, new_t, [&](const PagePointer &first, bool) {
		// With the step's records known: whether a FORMAT_PAGE laid the page out in it (a write in place does not).
		if (written) {
			return written->formatted.count((static_cast<uint64_t>(first.file) << 32) | first.page) > 0;
		}
		// Else the newer recovered state's page: its LSN below the older state's W holds what the older state does (a
		// page laid out after its copy is Pending there). A read each, serial: past the call's budget the logs are
		// read instead, cached per backup.
		if (page_reads_left <= 0) {
			return true;
		}
		page_reads_left--;
		try {
			BindFiles bound(states.new_catalog->Binding());
			Page page;
			const auto fetched = new_store.Fetch(first.file, first.page, page);
			if (fetched == PageState::Pending && new_store.Recovered()) {
				// Laid out after its copy (on a log version, anywhere on its path since the base): by the LSN of its
				// last FORMAT_PAGE, so a table loaded before the step does not ask on every later one (review of #853).
				const auto &laid_out_at = new_store.Recovered()->Meta().laid_out_at;
				auto at = laid_out_at.find((static_cast<uint64_t>(first.file) << 32) | first.page);
				return at == laid_out_at.end() || states.old_watermark <= at->second;
			}
			if (fetched != PageState::Present) {
				return true;
			}
			return states.old_watermark <= page.header.lsn;
		} catch (FileChangedError &) {
			throw;	// a file changed under the statement: no answer from it
		} catch (FormatError &) {
			return true;
		}
	});
}

bool StepNeedsLoggedTruncates(const TwoStates &states, const WrittenPages *written, const RecoveredBackup *old_stage,
							  const RecoveredBackup *new_stage, const PageStore &new_store,
							  const CatalogModel &old_model, const CatalogModel &new_model, std::string &asking) {
	// The tables CompareCatalogs compares partitions of: an indexed view's rows it asks nothing of (review of #853).
	std::unordered_map<int32_t, const CatalogTable *> old_tables;
	for (const auto &t : old_model.tables) {
		old_tables[t.object_id] = &t;
	}
	int64_t page_reads_left = MAX_TRUNCATE_PAGE_READS;
	for (const auto &t : new_model.tables) {
		auto o = old_tables.find(t.object_id);
		if (o != old_tables.end() && TableNeedsLoggedTruncates(states, written, old_stage, new_stage, new_store,
															   *o->second, t, page_reads_left)) {
			asking = t.schema_name + "." + t.name;
			return true;
		}
	}
	return false;
}

bool StorageRowsExact(const RecoveredBackup &stage) {
	return stage.unrecoverable.empty() && (!stage.rows || stage.rows->defining.empty());
}

void FindStepWritten(ClientContext &context, TwoStates &states, const Lsn &watermark) {
	if (!states.written) {
		states.written = StepWritten(context, states, watermark);
	}
}

StepTouch TouchOf(const WrittenPages *written_pages, const RecoveredBackup *old_stage, const RecoveredBackup *new_stage,
				  const CatalogTable &old_t, const CatalogTable &new_t) {
	StepTouch touch;
	touch.known = written_pages && written_pages->units_known;
	touch.catalogs_exact = old_stage && new_stage && StorageRowsExact(*old_stage) && StorageRowsExact(*new_stage);
	std::unordered_map<uint64_t, const SysAllocUnit *> old_units;
	for (const auto &u : old_t.units) {
		old_units[u.unit.auid] = &u.unit;
	}
	auto written = [&](uint64_t auid) { return written_pages && written_pages->by_unit.count(auid) > 0; };

	std::unordered_set<uint64_t> seen;
	for (const auto &u : new_t.units) {
		const uint64_t auid = u.unit.auid;
		seen.insert(auid);
		if (written(auid)) {
			touch.written_units.push_back(auid);
		}
		auto o = old_units.find(auid);
		if (o == old_units.end() || o->second->type != u.unit.type || o->second->owner_id != u.unit.owner_id ||
			!(o->second->first_page == u.unit.first_page) || !(o->second->root_page == u.unit.root_page) ||
			!(o->second->first_iam == u.unit.first_iam)) {
			touch.changed_units.push_back(auid);
		}
	}
	for (const auto &u : old_t.units) {
		if (seen.count(u.unit.auid)) {
			continue;
		}
		if (written(u.unit.auid)) {
			touch.written_units.push_back(u.unit.auid);
		}
		touch.changed_units.push_back(u.unit.auid);	 // gone from the newer state
	}
	bool otherwise = !SameDescription(old_t, new_t) || old_t.partitions.size() != new_t.partitions.size();
	for (size_t i = 0; !otherwise && i < new_t.partitions.size(); i++) {
		const CatalogPartition &a = old_t.partitions[i], &b = new_t.partitions[i];
		otherwise = a.rowset_id != b.rowset_id || a.partition_number != b.partition_number ||
					a.delete_bitmap != b.delete_bitmap || a.rowgroups.size() != b.rowgroups.size();
		for (size_t g = 0; !otherwise && g < b.rowgroups.size(); g++) {
			const CatalogRowgroup &x = a.rowgroups[g], &y = b.rowgroups[g];
			otherwise = x.id != y.id || x.state != y.state || x.delta_store != y.delta_store;
		}
	}
	touch.described_otherwise = otherwise;
	return touch;
}

void RegisterBackupChangesFunctions(ExtensionLoader &loader) {
	TableFunctionSet set(FUNCTION);
	const vector<LogicalType> arguments{LogicalType(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR)};
	for (const auto &argument : arguments) {
		TableFunction f(FUNCTION, {argument}, Execute, Bind, Init);
		f.GetSignature().AddKeywordOnly("start_version", LogicalType::ANY, Value());
		f.GetSignature().AddKeywordOnly("end_version", LogicalType::ANY, Value());
		AddDiffParameter(f);
		AddLayoutParameter(f);
		AddRecoveryParameter(f);
		AddKeptKeysParameter(f);
		set.AddFunction(f);
	}
	mssql::RegisterDocumentedFunction(
		loader, std::move(set),
		{{},
		 "The schema changes between two states of a SQL Server backup history, as an importer applies them "
		 "before the rows: tables created, dropped, renamed, truncated, a partition switched out, or to "
		 "reload (recreated under a new object id, a partition switched in, the database restored between the "
		 "two), columns added, dropped, renamed, retyped or "
		 "of another nullability, a table's key changed (table_key_changed: the key an import matches the table by "
		 "-- each state's spec 089 D4 pick, mssql_backup_indexes' is_row_key -- on other columns in the newer state, "
		 "or a column of it of another type; keys := MAP {object_id: [column ids]} gives the key an importer holds, "
		 "kept while a usable unique index of the newer state is on exactly its columns, else that state's D4 pick; "
		 "key_columns and old_key_columns list them (column_id, name, duckdb_name), NULL for every other event, "
		 "an empty list keyless), views created, dropped, renamed, redefined "
		 "(their T-SQL old and new), indexed "
		 "or unindexed -- compared by object id and column id, so a rename is a rename. Every table is compared, "
		 "the system (type S) and internal (IT) ones too: type and is_ms_shipped tell them from the user's. "
		 "The states are versions "
		 "of an attached history or of the files (start_version / end_version: a number, or a time; by default "
		 "the default version, and its full alone; NULL for diff :=), or a full and the differential diff := names. "
		 "One state: no rows -- but under recovery := true (spec 090) one full backup's copied catalog against the one "
		 "its log tail's committed DDL leaves.",
		 {"SELECT change_type, name, column_name FROM mssql_backup_schema_changes('bk', start_version := 3, "
		  "end_version := 7)",
		  "FROM mssql_backup_schema_changes('/backups/sales_full.bak', diff := '/backups/sales_diff.bak')",
		  "FROM mssql_backup_schema_changes('/backups/sales_full.bak', recovery := true)",
		  "SELECT name, key_columns, reason FROM mssql_backup_schema_changes('bk', start_version := 3, end_version := "
		  "7, keys := MAP {1977058079: [1]}) WHERE change_type = 'table_key_changed'"},
		 {"backup"}});
}

IndexCatalog ReadStateIndexes(const OpenedCatalog &catalog, const PageStore &store, const BootstrapTables &tables,
							  const char *which) {
	BindFiles bound(catalog.Binding());
	try {
		return ReadIndexCatalog(store, tables);
	} catch (FileChangedError &) {
		throw;	// a file changed under the statement, said as such
	} catch (FormatError &e) {
		throw FormatError(std::string(which) + " indexes (sysidxstats, sysiscols): " + e.what());
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
