//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_table_changes_function.cpp
//
// Spec 085 task 24d (PR 4c-3, DQ-47): mssql_backup_table_changes / _insertions / _deletions -- a table's
// row changes between two states of a backup history, read as mssql_backup_scan reads the table
// (backup_scan_internal.hpp). [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_change_collector.hpp"
#include "backup/backup_scan_function.hpp"
#include "backup/backup_scan_internal.hpp"

#include "backup/backup_changes_function.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_hash.hpp"
#include "backup/backup_in_memory_rows.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_reservation.hpp"
#include "backup/backup_schema_changes.hpp"
#include "backup/columnstore/cs_rowgroup.hpp"
#include "connection/mssql_settings.hpp"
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

//===----------------------------------------------------------------------===//
// Row changes (spec 085 task 24d, DQ-47): mssql_backup_table_changes / _insertions / _deletions
//===----------------------------------------------------------------------===//

const char *ChangeName(ChangeKind kind) {
	switch (kind) {
	case ChangeKind::Insert:
		return "insert";
	case ChangeKind::Delete:
		return "delete";
	case ChangeKind::Preimage:
		return "update_preimage";
	default:
		return "update_postimage";
	}
}

//! The name a listing is called by, for its errors.
const char *ChangesFunction(ChangeListing listing);

//! The call's state: the collection's units, claimed by DuckDB's tasks one at a time (as the scan's).
struct TableChangesState : public GlobalTableFunctionState {
	std::unique_ptr<ChangeSide> old_side, new_side;
	std::unique_ptr<CollectMemory> memory;
	std::unique_ptr<ChangeCollector> collector;
	std::atomic<size_t> next_unit{0};
	idx_t max_threads = 1;
	TypeWarnings type_warnings;					  // spec 093 T8
	std::atomic<bool> unread_file_warned{false};  // a FILESTREAM value read as NULL said once (spec 101 E8)
	//! Spec 089 PR 1d: a columnstore's primary dictionaries its rowgroups' readers share (the scan's), a cache a state
	//! (the newer's, the older's: a primary is decoded as its state's table reads the column -- review of 1d), and
	//! what they could not read, each said once (D5, as the scan's SayRowgroupNotes).
	columnstore::PrimaryDictionaries primaries[2];
	std::mutex noted_lock;
	std::set<std::string> noted;
	//! D17, as the scan's: a chunk's staging reserved for the call that stages it, by side (the newer, the
	//! older -- whose values are staged and then cast: twice), against half of memory_limit.
	std::unique_ptr<ReservationGate> gate;
	uint64_t chunk_bytes[2] = {0, 0};
	uint64_t chunk_allowance[2] = {0, 0};
	uint64_t virtual_row = 0;
	//! Spec 090 C3 speed-ups: the step touched no page of the table (StepTouch::Untouched): no rows, nothing read.
	bool untouched = false;

	idx_t MaxThreads() const override {
		return max_threads;
	}
};

//! A task's state: the changes of the unit it claimed, returned a chunk at a time (`batch` its index; the
//! pairing's past every unit).
struct TableChangesLocal : public LocalTableFunctionState {
	std::shared_ptr<CollectTask> task;	// the collector's buffers (NewTask)
	std::vector<ChangeItem> queue;		// by side, partition, page, slot
	size_t pos = 0;
	idx_t batch = 0;
	bool entered = false, done = false;	 // claimed units (Enter), and found none left (Leave)
	bool pairing = false;				 // the last to leave: it pairs what every unit left
	bool placed = false;				 // its rows paired into partitions by place (PlaceAll)
	idx_t place_next = 0;				 // the lists of them returned (each its own batch index)
	uint64_t held_items = 0;			 // the bytes of the partition it returns (TakePlaced)
	std::unique_ptr<RecordStager> new_stager, old_stager;
	LobPageFetch new_fetch, old_fetch;
	DataChunk old_values;  // the older state's columns, before their cast to the newer state's types
	//! Spec 089 PR 1d: the compressed rowgroup job being returned (ChangeItem::WHOLE_JOB), its rowgroup read a chunk at
	//! a time, its listed tuples beside it.
	struct CompressedStream {
		size_t job = DConstants::INVALID_INDEX;
		std::unique_ptr<columnstore::RowgroupReader> reader;
		DataChunk chunk;
		std::unique_ptr<CompressedChanges::ListCursor> list;
		bool listed = false;  // `next` holds the next listed tuple
		uint32_t next = 0;
	} compressed;
	//! Spec 101 part 2 step B-3: the memory-optimized table's job being returned, read again: its rows, those of them
	//! listed kept, each with its item's place in the queue.
	struct InMemoryStream {
		size_t job = DConstants::INVALID_INDEX;
		std::unique_ptr<CollectMemoryHold> versions;  // what the reader's choice of rows holds (InMemoryStep::Open)
		std::unique_ptr<InMemoryUnitReader> reader;
		std::unique_ptr<InMemoryValueReader> values;
		std::vector<InMemoryRow> rows;
		std::vector<size_t> items;
		size_t next = 0;	 // of `rows`, the first not returned
		uint64_t place = 0;	 // rows read
		size_t match = 0;	 // the queue's next item to find
	} in_memory;
};

//! The call's arguments: the files, the table, the two versions.
void ReadChangesArguments(ClientContext &context, TableChangesBindData &data, TableFunctionBindInput &input) {
	data.paths = PathsOf(input.inputs[0], data.function);
	// Spec 089 D2: the call's recovery :=, else an attached name's ATTACH option.
	data.recovery = RecoveryParameterOf(context, input.named_parameters,
										std::vector<std::string>(data.paths.begin(), data.paths.end()));
	data.diff = DiffPathsOf(input.named_parameters, data.function);
	const auto call = BackupAtOf(input.named_parameters, data.function);
	data.strict_layout = call.strict_layout;
	data.validate_cache = call.validate_cache;
	data.position = call.position;
	data.diff_position = call.diff_position;
	data.position_given = call.position_given;
	data.diff_position_given = call.diff_position_given;
	if (input.inputs[1].IsNull() || input.inputs[2].IsNull()) {
		throw InvalidInputException("%s: the schema and the table must not be NULL", data.function);
	}
	data.schema = input.inputs[1].ToString();
	data.table = input.inputs[2].ToString();
	data.fuzzy = FuzzyParameterOf(input.named_parameters, data.function);
	// Spec 093 T8 / T8c: the call's geometry_as and datetime2_7_as, else the ATTACH's, else (datetime2_7_as)
	// the setting.
	data.forms =
		TypeFormsOf(TypeFormOptionsOf(context, input.named_parameters, data.paths, data.function), data.function);
	for (const auto &kv : input.named_parameters) {
		if (kv.first == "start_version") {
			data.start = kv.second;
		} else if (kv.first == "end_version") {
			data.end = kv.second;
		} else if (kv.first == "rid_moves") {
			// Spec 089 PR 1c; NULL (an attached catalog's table_changes() passes it unset) is false.
			data.rid_moves = !kv.second.IsNull() && kv.second.GetValue<bool>();
		}
	}
	if (!data.diff.empty() && (!data.start.IsNull() || !data.end.IsNull())) {
		throw InvalidInputException(
			"%s: diff := names its two states (the full, and the full with the "
			"differential): start_version / end_version do not go beside it",
			data.function);
	}
}

//! The newer state's table names the columns, whatever the states (one state: no rows; OpenTwoStates
//! opened it).
void FindNewTable(TableChangesBindData &data) {
	const CatalogModel &new_model = data.states.new_catalog->Model();
	data.new_table = new_model.FindTable(data.schema, data.table);
	if (!data.new_table) {
		throw InvalidInputException("%s: the newer state has no table %s.%s (mssql_backup_tables lists them)",
									data.function, data.schema, data.table);
	}
	if (!data.new_table->decodable) {
		throw InvalidInputException("%s: %s.%s is not read: %s", data.function, data.schema, data.table,
									data.new_table->reason);
	}
}

//! The older state's table: by object id (a rename is a rename), by name across a break.
bool IsOlderTable(const TableChangesBindData &data, const CatalogTable &t) {
	if (data.states.history_break) {
		return t.schema_name == data.new_table->schema_name && t.name == data.new_table->name;
	}
	return t.object_id == data.new_table->object_id;
}

//! A reload (DQ-47): the table recreated, a partition switched in, a break -- its whole content.
bool IsReload(const TableChangesBindData &data, const CatalogModel &old_model, const CatalogModel &new_model) {
	bool reload = !data.old_table || data.states.history_break;
	if (!reload) {
		// Against the whole models: a partition switched in is a rowset another table owned, one an
		// ATTACH's filters leave out too.
		const ViewDefinition none = [](bool, const CatalogView &) { return std::string(); };
		for (const auto &c : CompareCatalogs(old_model, new_model, false, none, data.states.old_whole.get(),
											 data.states.new_whole.get())) {
			reload = reload || (c.change_type == "table_reload" && c.object_id == data.new_table->object_id);
		}
	}
	return reload;
}

void FindOldTable(TableChangesBindData &data) {
	const CatalogModel &old_model = data.states.old_catalog->Model();
	for (const auto &t : old_model.tables) {
		if (IsOlderTable(data, t)) {
			data.old_table = &t;
		}
	}
	const bool reload = IsReload(data, old_model, data.states.new_catalog->Model());
	data.all_inserts = reload;
	if (!reload && !data.old_table->decodable) {
		throw InvalidInputException("%s: %s.%s is not read in the older state: %s", data.function, data.schema,
									data.table, data.old_table->reason);
	}
}

//! Spec 089 D2: both states as RESTORE ... WITH RECOVERY leaves them -- each one's catalog stage read (once per
//! opened backup: OpenedBackup::Recovered), its final catalog put in place of the copy's, so the table and its columns
//! are found as they are at LastLSN -- and the older one's W, past which a page is compared. A rowset's owner is
//! found in the final catalogs whole (a switch in from a table an ATTACH's filters leave out), as schema_changes finds
//! it. The tables' own recovery is the init's (RecoverSide).
void RecoverStates(ClientContext &context, TableChangesBindData &data) {
	TwoStates &states = data.states;
	data.new_stage = RecoverCatalog(context, *states.new_catalog, data.function);
	if (states.same) {
		return;
	}
	states.new_whole = data.new_stage->model;
	data.old_stage = RecoverCatalog(context, *states.old_catalog, data.function);
	states.old_whole = data.old_stage->model;
	states.old_watermark = data.old_stage->watermark;
	// Spec 090 C3: the step's written pages are read at init (StepWritten), not here: a DESCRIBE reads no log for them.
}

//! The two states opened, and the table found in each.
void OpenChangesStates(ClientContext &context, TableChangesBindData &data) {
	try {
		data.states =
			OpenTwoStates(context, std::vector<std::string>(data.paths.begin(), data.paths.end()),
						  std::vector<std::string>(data.diff.begin(), data.diff.end()), data.start, data.end,
						  data.function, true, data.recovery, data.strict_layout, data.position, data.diff_position,
						  data.position_given, data.diff_position_given, data.validate_cache, data.fuzzy);
		if (data.recovery) {
			RecoverStates(context, data);
		}
		FindNewTable(data);
		if (!data.states.same) {
			FindOldTable(data);
		}
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", data.function, e.what());
	}
}

//! The call's fuzzy mode.
FuzzyMode ChangesFuzzyMode(ClientContext &context, const TableChangesBindData &data) {
	std::string fuzzy = data.fuzzy;
	if (fuzzy.empty() && data.paths.size() == 1) {
		// Over an attached name, the ATTACH's fuzzy option before the setting, as the scan takes it.
		fuzzy = AttachedFuzzy(context, data.paths.front());
	}
	return FuzzyModeOf(context, fuzzy, data.function);
}

//! D11 for the change listing (review of #591: it read a dirty or stale state without a word, and under
//! mssql_backup_fuzzy = 'error' too): each state's table checked against that state's log tail, as the scan
//! checks the one it reads -- a WARNING each under 'warn', refused by name under 'error'. One state: nothing
//! is read, nothing checked. At init, as the scan's: a DESCRIBE reads no tail (review of #591).
void CheckChangesFuzzy(ClientContext &context, const TableChangesBindData &data) {
	if (data.states.same) {
		return;
	}
	const FuzzyMode mode = ChangesFuzzyMode(context, data);
	const std::string given = data.schema + "." + data.table;
	if (data.recovery) {
		// Both states are what RESTORE gives, or the call is refused (RecoverSide): but for the aborted transactions
		// not known, or their versions.
		RequireResolved(*data.states.new_catalog, given, mode, data.function, true);
		RequireResolved(*data.states.old_catalog, given, mode, data.function, true);
		return;
	}
	const std::string name = data.new_table->schema_name + "." + data.new_table->name;
	CheckStatementFuzzy(context, *data.states.new_catalog, BaseUnitsOf(*data.new_table), name + " (the newer state)",
						given, mode, data.function);
	if (data.old_table && !data.all_inserts) {
		CheckStatementFuzzy(context, *data.states.old_catalog, BaseUnitsOf(*data.old_table),
							data.old_table->schema_name + "." + data.old_table->name + " (the older state)", given,
							mode, data.function);
	}
}

//! A page of either state that became live while its backup ran: its rows are in that backup's log tail
//! only. The scan passes such a page over; a change listing cannot -- a row moved onto it would read as
//! deleted -- so it is refused whatever fuzzy := says, and said so. A zero copy (2017) is told from a
//! misplaced one by the tail of the state that holds it: the state whose page store met the page (both
//! states have the same page numbers; review of #607), named in the message.
//! `global`, when given: the call's sides, whose stores are a recovered state's under recovery (spec 089 D2).
[[noreturn]] void ThrowChangesError(ClientContext &context, const TableChangesBindData &data, const FormatError &e,
									const TableChangesState *global = nullptr) {
	std::string what = e.what();
	const auto *pending_page = dynamic_cast<const PendingPageError *>(&e);
	const auto *zero = dynamic_cast<const ZeroCopyError *>(&e);
	const PageStore *store = pending_page ? pending_page->store : zero ? zero->store : nullptr;
	// Whether `store` is a state's: its copies', or its side's (a recovered table's store).
	auto holds = [store](const std::shared_ptr<OpenedCatalog> &catalog, const std::unique_ptr<ChangeSide> *side) {
		return store && ((catalog && catalog->pages->store.get() == store) ||
						 (side && *side && &(*side)->data.Store() == store));
	};
	const OpenedCatalog *state = nullptr;
	const char *which = "";
	if (holds(data.states.new_catalog, global ? &global->new_side : nullptr)) {
		state = data.states.new_catalog.get();
		which = " (the newer state)";
	} else if (holds(data.states.old_catalog, global ? &global->old_side : nullptr)) {
		state = data.states.old_catalog.get();
		which = " (the older state)";
	}
	bool pending = pending_page != nullptr;
	// The state that met the page; a store of neither (no reader has one today) asks both, as before.
	const OpenedCatalog *newer = data.states.new_catalog.get();
	const OpenedCatalog *older = data.states.old_catalog.get();
	for (const OpenedCatalog *catalog : {state ? state : newer, state ? nullptr : older}) {
		if (!zero || pending || !catalog) {
			continue;
		}
		try {
			BindFiles bound(catalog->Binding());
			ThrowPendingOrFormat(context, catalog->opened, *zero);
		} catch (PendingPageError &p) {
			pending = true;
			what = p.what();
		} catch (FormatError &f) {
			what = f.what();
		}
	}
	const auto *value = dynamic_cast<const PendingValueError *>(&e);
	if (value && value->file) {
		throw InvalidInputException("%s: %s.%s: %s (fuzzy := 'error'; under 'warn' the value is read as NULL)",
									data.function, data.schema, data.table, what);
	}
	if (pending) {
		throw InvalidInputException(
			"%s: %s.%s%s: %s. A table's changes cannot be told past such a page (a row moved onto it would read as "
			"deleted), so it is not passed over, whatever fuzzy := says; mssql_backup_scan reads the table's other "
			"pages",
			data.function, data.schema, data.table, which, what);
	}
	throw InvalidInputException("%s: %s%s", data.function, what, which);
}

//! Spec 089 D2: under recovery, `t` (the table in `stage`'s final catalog) recovered alone in one state -- as the scan
//! binds one (StatementRecoveredTable: its pages held by the call's state while it runs, and found by any other
//! statement that holds them meanwhile) -- and refused by name when recovery does not cover it there (CoverageOf: a
//! unit not exact, D7; a guarded unit the tail changed; an internal table): under recovery := true only recovered
//! states are compared. Through the statement's files, bound to the thread by the caller.
std::shared_ptr<const RecoveredTable> RecoverSide(ClientContext &context, const TableChangesBindData &data,
												  const OpenedCatalog &catalog,
												  const std::shared_ptr<const RecoveredBackup> &stage,
												  const CatalogTable &t, const char *which) {
	auto own = StatementRecoveredTable(context, catalog.opened, stage, t);
	const RecoveryCoverage coverage = CoverageOf(*stage, own.get(), t);
	if (!coverage.Covered()) {
		throw InvalidInputException(
			"%s: %s.%s is %s in the %s state: %s. Under recovery := true only recovered states are compared "
			"(mssql_backup_changed_tables says which tables; recovery := false compares the copies as they are)",
			data.function, t.schema_name, t.name, coverage.unrecoverable.empty() ? "not recovered" : "unrecoverable",
			which, coverage.unrecoverable.empty() ? coverage.not_recovered : coverage.unrecoverable);
	}
	return own;
}

//! The newer state's columns the older state's table reads too: staged from it, cast to the newer's types.
void PairOldColumns(TableChangesBindData &data) {
	if (!data.old_table || data.all_inserts) {
		return;
	}
	const ScanColumns old_columns = ScanColumnsOf(*data.old_table, data.forms);
	std::set<int32_t> readable(old_columns.column_ids.begin(), old_columns.column_ids.end());
	for (idx_t i = 0; i < data.columns.column_ids.size(); i++) {
		if (readable.count(data.columns.column_ids[i])) {
			data.old_staged.push_back(data.columns.column_ids[i]);
			data.old_outputs.push_back(i);
		}
	}
}

unique_ptr<FunctionData> TableChangesBind(ClientContext &context, TableFunctionBindInput &input,
										  vector<LogicalType> &return_types, vector<Identifier> &names,
										  ChangeListing listing) {
	auto data = make_uniq<TableChangesBindData>();
	data->listing = listing;
	data->function = ChangesFunction(listing);
	ReadChangesArguments(context, *data, input);
	OpenChangesStates(context, *data);
	data->columns = ScanColumnsOf(*data->new_table, data->forms);
	PairOldColumns(*data);
	names.emplace_back("change_type");
	return_types.push_back(LogicalType::VARCHAR);
	for (idx_t i = 0; i < data->columns.names.size(); i++) {
		names.emplace_back(data->columns.names[i]);
		return_types.push_back(data->columns.types[i]);
	}
	names.emplace_back("_mssql_rid");
	return_types.push_back(LogicalType::BLOB);
	// Spec 089 PR 1c: a move's older rid (rid_moves), and why a row of a rowset read whole is removed.
	names.emplace_back("_mssql_old_rid");
	return_types.push_back(LogicalType::BLOB);
	names.emplace_back("_mssql_cause");
	return_types.push_back(LogicalType::VARCHAR);
	return std::move(data);
}

unique_ptr<FunctionData> TableChangesAllBind(ClientContext &context, TableFunctionBindInput &input,
											 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return TableChangesBind(context, input, return_types, names, ChangeListing::All);
}
unique_ptr<FunctionData> TableInsertionsBind(ClientContext &context, TableFunctionBindInput &input,
											 vector<LogicalType> &return_types, vector<Identifier> &names) {
	return TableChangesBind(context, input, return_types, names, ChangeListing::Insertions);
}
unique_ptr<FunctionData> TableDeletionsBind(ClientContext &context, TableFunctionBindInput &input,
											vector<LogicalType> &return_types, vector<Identifier> &names) {
	return TableChangesBind(context, input, return_types, names, ChangeListing::Deletions);
}

//! A memory-optimized table's column with a value that cannot be given in its type, said once a call.
void SayUnreadOnce(ClientContext &context, const TableChangesBindData &data, TableChangesState &global,
				   const std::string &column) {
	std::lock_guard<std::mutex> guard(global.noted_lock);
	if (global.noted.insert(column).second) {
		SayUnreadInMemory(context, data.function, data.schema + "." + data.table, column);
	}
}

unique_ptr<GlobalTableFunctionState> TableChangesInit(ClientContext &context, TableFunctionInitInput &input) {
	const auto &data = input.bind_data->Cast<TableChangesBindData>();
	auto state = make_uniq<TableChangesState>();
	if (data.states.same) {
		return std::move(state);
	}
	CheckChangesFuzzy(context, data);
	try {
		BindFiles bound_new(data.states.new_catalog->Binding());
		BindFiles bound_old(data.states.old_catalog->Binding());
		const bool old_read = data.old_table && !data.all_inserts;
		// Spec 090 C3: the pages the step wrote, a step with a log version or across fulls -- once a pair (the
		// instance's cache), its logs' TRUNCATEs read in the same pass.
		std::shared_ptr<const WrittenPages> written;
		if (data.recovery) {
			written = StepWritten(context, data.states, data.states.old_watermark);
		}
		if (data.recovery && old_read && written && !data.new_table->memory_optimized &&
			TouchOf(written.get(), data.old_stage.get(), data.new_stage.get(), *data.old_table, *data.new_table)
				.Untouched()) {
			// Spec 090 C3 speed-ups: the step wrote no page of the table and the catalogs, RESTORE's, show nothing of
			// it changed, so RESTORE's two states hold its rows alike -- recovered in neither (its recovery in a log
			// version redoes that version's whole log for it), no page or log read. Even where its own recovery would
			// not be exact (an unrecoverable table is refused by name otherwise): the two states are alike whatever
			// they hold.
			DUCKDB_LOG_DEBUG(context,
							 "%s: %s.%s untouched by the step between the states (no page of it written, its catalog "
							 "rows alike): not recovered, no row changed",
							 data.function, data.new_table->schema_name.c_str(), data.new_table->name.c_str());
			state->untouched = true;
			return std::move(state);
		}
		std::shared_ptr<const RecoveredTable> new_own, old_own;
		if (data.recovery) {
			new_own = RecoverSide(context, data, *data.states.new_catalog, data.new_stage, *data.new_table, "newer");
			if (old_read) {
				old_own =
					RecoverSide(context, data, *data.states.old_catalog, data.old_stage, *data.old_table, "older");
			}
		}
		// Spec 101 E11: the partitions whose rows a state's backup leaves out are compared in neither, and said.
		const std::set<uint64_t> left_out = RowsetsNotCompared(*data.new_table, old_read ? data.old_table : nullptr);
		const std::string unknown = UnknownLeftOut(*data.states.new_catalog->pages->store, *data.new_table,
												   old_read ? data.states.old_catalog->pages->store.get() : nullptr,
												   old_read ? data.old_table : nullptr);
		const FuzzyMode mode = ChangesFuzzyMode(context, data);
		const bool may_cross = RowsMayCrossLeftOut(*data.states.new_catalog->pages->store, *data.new_table,
												   old_read ? data.states.old_catalog->pages->store.get() : nullptr,
												   old_read ? data.old_table : nullptr, left_out);
		// 'ignore' takes what the backups have as it is; a row listed as deleted that still exists is said even then.
		if ((mode != FuzzyMode::Ignore && (!left_out.empty() || !unknown.empty())) || may_cross) {
			// What each state's backup leaves out, said once where it is the same.
			std::string left_out_of = data.new_table->rows_left_out ? data.new_table->reason : "";
			if (old_read && data.old_table->rows_left_out && data.old_table->reason != left_out_of) {
				left_out_of +=
					(left_out_of.empty() ? "in the older state " : "; in the older state ") + data.old_table->reason;
			}
			const std::string why =
				!left_out.empty()
					? left_out_of +
						  "; no change of the partitions not here in both states, or rebuilt, merged, split or "
						  "switched since, is listed" +
						  (may_cross
							   ? ", and a row moved between them and the others (its partitioning column updated, "
								 "say) may be listed as deleted or inserted"
							   : "")
					: "some of its pages are, or may be, in " + unknown +
						  ", which the backup leaves out: a page of rows there is refused when the listing meets it, "
						  "and "
						  "a value stored off row changed there alone is not listed";
			if (mode == FuzzyMode::Error) {
				throw InvalidInputException("%s: %s.%s: %s (fuzzy := 'error'; under 'warn' the others are compared)",
											data.function, data.new_table->schema_name, data.new_table->name, why);
			}
			DUCKDB_LOG_WARNING(context, "%s: %s.%s: %s", data.function, data.new_table->schema_name,
							   data.new_table->name, why);
		}
		state->new_side = make_uniq<ChangeSide>(
			MakeSide(context, data.states.new_catalog, *data.new_table, data.new_stage, new_own, left_out));
		if (old_read) {
			state->old_side = make_uniq<ChangeSide>(
				MakeSide(context, data.states.old_catalog, *data.old_table, data.old_stage, old_own, left_out));
		}
		if (data.new_table->memory_optimized) {
			state->new_side->in_memory = OpenInMemoryStep(context, data);
		}
		// Spec 089 PR 1c (D3): the rowsets read whole, their owners in the whole models (a switch out to a table an
		// ATTACH's filters leave out is one too), as schema_changes reports them; the TRUNCATEs the logs between the
		// states hold read here, not at bind (second review of #823: a DESCRIBE reads no log).
		WholeRowsets whole;
		if (old_read && !data.new_table->memory_optimized) {  // no rowset, no TRUNCATE, no SWITCH there
			const CatalogModel &old_whole =
				data.states.old_whole ? *data.states.old_whole : data.states.old_catalog->Model();
			const CatalogModel &new_whole =
				data.states.new_whole ? *data.states.new_whole : data.states.new_catalog->Model();
			// Read only when a rowset of the table could hide one (#826).
			int64_t page_reads_left = MAX_TRUNCATE_PAGE_READS;
			const PageStore &new_store =
				data.new_stage ? *data.new_stage->store : *data.states.new_catalog->pages->store;
			const auto truncates =
				TableNeedsLoggedTruncates(data.states, written.get(), data.old_stage.get(), data.new_stage.get(),
										  new_store, *data.old_table, *data.new_table, page_reads_left)
					? ReadLoggedTruncates(context, data.states, data.function,
										  data.new_table->schema_name + "." + data.new_table->name)
					: NoLoggedTruncates(context, data.function);
			whole = WholeRowsetsOf(*data.old_table, *data.new_table, old_whole, new_whole, truncates.get());
		}
		state->memory = make_uniq<CollectMemory>(BufferManager::GetBufferManager(context), data.function);
		const bool sha256 = StringUtil::CIEquals(MSSQLSettingString(context, "mssql_backup_change_hash"), "sha256");
		state->collector = make_uniq<ChangeCollector>(context, data, *state->new_side, state->old_side.get(), whole,
													  *state->memory, sha256, written);
	} catch (FormatError &e) {
		ThrowChangesError(context, data, e, state.get());
	}
	auto &buffers = BufferManager::GetBufferManager(context);
	// DuckDB's `threads`, but no more tasks than a quarter of the operator budget (memory_limit, or
	// operator_memory_limit within it: spec 099 D9) holds the buffers of: each task adds
	// the rows it leaves unpaired to every partition of them through a chunk it keeps (a block of their values
	// and one of their strings each), and the smaller memory_limit, the more partitions (measured: 16 tasks of
	// 64 partitions under 256 MB were out of memory at once; DuckDB's own operators bound their threads alike).
	const uint64_t per_task = state->collector->LonePartitions() * 2 * buffers.GetBlockAllocSize();
	idx_t tasks = std::max<idx_t>(1, context.db->NumberOfThreads());
	if (per_task > 0) {
		tasks = std::max<idx_t>(1, std::min<idx_t>(tasks, mssql::OperatorBudget(context) / 4 / per_task));
	}
	state->max_threads = tasks;
	// A chunk's reservation, as the scan's (Init): the stager's fixed part and twice a row's variable
	// values plus a rid, for a vector of the widest rows, or CHUNK_RESERVATION_BYTES with the chunk
	// closing on what it staged; never past the budget unless one row is.
	// The gate's budget (what a reservation alone is refused past) is memory_limit's half, as the scan's (spec 099
	// D11); the chunks are sized by the operator budget's (D9).
	const uint64_t budget = buffers.GetMaxMemory() / 2;
	const uint64_t sizing = mssql::OperatorBudget(context) / 2;
	state->virtual_row = sizeof(std::string) + 1 + 1700 + 4;
	auto size_side = [&](int side, const CatalogTable &table, const std::vector<int32_t> &staged, uint64_t copies) {
		RecordStager probe(table, staged, data.forms);
		const uint64_t fixed = probe.FixedStagingBytes();
		const uint64_t row = 2 * probe.VarRowBytes() + state->virtual_row;
		const uint64_t vector = fixed + STANDARD_VECTOR_SIZE * row;
		uint64_t chunk = std::min(vector, std::max(CHUNK_RESERVATION_BYTES, fixed + row));
		chunk = std::min(chunk, std::max(sizing / copies, fixed + row));
		state->chunk_allowance[side] = chunk < vector ? chunk - fixed : 0;
		state->chunk_bytes[side] = copies * chunk;
	};
	size_side(0, *data.new_table, data.columns.column_ids, 1);
	if (data.old_table && !data.all_inserts) {
		size_side(1, *data.old_table, data.old_staged, 2);
	}
	state->collector->LimitReaders(state->chunk_allowance[0], state->chunk_allowance[1]);
	TableChangesState *call = state.get();
	state->collector->SayUnread(
		[&context, &data, call](const std::string &column) { SayUnreadOnce(context, data, *call, column); });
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

//! The changes of `listing`'s kinds, in the order a chunk takes them.
void KeepListed(const TableChangesBindData &data, std::vector<ChangeItem> &items) {
	if (data.listing != ChangeListing::All) {
		const bool insertions = data.listing == ChangeListing::Insertions;
		items.erase(std::remove_if(items.begin(), items.end(),
								   [insertions](const ChangeItem &item) {
									   return (item.kind == ChangeKind::Insert || item.kind == ChangeKind::Postimage) !=
											  insertions;
								   }),
					items.end());
	}
	std::sort(items.begin(), items.end(), [](const ChangeItem &a, const ChangeItem &b) {
		return std::make_tuple(a.old_side, a.partition, a.page.file, a.page.page, a.slot) <
			   std::make_tuple(b.old_side, b.partition, b.page.file, b.page.page, b.slot);
	});
}

//! The next changes to return, into local.queue: the rest of its unit, then a newly claimed unit's, then
//! (for the last task to find none left) the pairing's, paired into partitions by place and returned one at a time.
//! False when none are left.
bool NextChanges(ClientContext &context, const TableChangesBindData &data, TableChangesState &global,
				 TableChangesLocal &local) {
	while (local.pos >= local.queue.size()) {
		local.queue.clear();
		local.pos = 0;
		if (local.pairing) {
			global.collector->ReleaseItems(local.held_items);
			local.held_items = 0;
			if (!local.placed) {
				global.collector->PlaceAll(context);
				local.placed = true;
			}
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			if (!global.collector->TakePlaced(context, local.queue, local.held_items)) {
				local.pairing = false;
				return false;
			}
			local.batch = global.collector->Units() + local.place_next;
			local.place_next++;
			KeepListed(data, local.queue);
			continue;
		}
		if (local.done) {
			return false;
		}
		if (!local.entered) {
			global.collector->Enter();
			local.entered = true;
		}
		const size_t unit = global.next_unit.fetch_add(1);
		if (unit >= global.collector->Units()) {
			local.done = true;
			local.pairing = global.collector->Leave(*local.task);
			continue;
		}
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		global.collector->CollectUnit(*local.task, unit, local.queue);
		local.batch = unit;
		global.collector->HandIn(*local.task);
		KeepListed(data, local.queue);
	}
	return true;
}

OperatorPartitionData TableChangesPartitionData(ClientContext &, TableFunctionGetPartitionInput &input) {
	if (input.partition_info.RequiresPartitionColumns()) {
		throw InternalException("%s: partition columns are not supported", CHANGES_FUNCTION);
	}
	return OperatorPartitionData(input.local_state->Cast<TableChangesLocal>().batch);
}

unique_ptr<LocalTableFunctionState> TableChangesInitLocal(ExecutionContext &execution, TableFunctionInitInput &input,
														  GlobalTableFunctionState *global_state) {
	const auto &data = input.bind_data->Cast<TableChangesBindData>();
	auto local = make_uniq<TableChangesLocal>();
	if (data.states.same || global_state->Cast<TableChangesState>().untouched) {
		return std::move(local);
	}
	ClientContext *context = &execution.client;
	auto fetch_for = [context](const ChangeSide &side) {
		const PageStore *store = &side.data.Store();  // a recovered state's under recovery (spec 089 D2)
		auto fetched = std::make_shared<uint32_t>(0);
		return LobPageFetch([store, context, fetched](const PagePointer &at, Page &out) {
			if ((++*fetched & 255) == 0 && context->IsInterrupted()) {
				throw InterruptException();
			}
			store->ReadLive(at.file, at.page, out, "a fragment of a value stored off row");
		});
	};
	const auto &global = global_state->Cast<TableChangesState>();
	local->task = global.collector->NewTask();
	local->new_stager = make_uniq<RecordStager>(*data.new_table, data.columns.column_ids, data.forms);
	local->new_stager->LimitBytes(global.chunk_allowance[0], global.virtual_row);
	local->new_fetch = fetch_for(*global.new_side);
	const bool files_as_null = ChangesFuzzyMode(*context, data) != FuzzyMode::Error;
	local->new_stager->UnreadFilesAsNull(files_as_null);
	if (data.old_table && !data.all_inserts) {
		local->old_stager = make_uniq<RecordStager>(*data.old_table, data.old_staged, data.forms);
		local->old_stager->LimitBytes(global.chunk_allowance[1], global.virtual_row);
		local->old_fetch = fetch_for(*global.old_side);
		local->old_stager->UnreadFilesAsNull(files_as_null);
		local->old_values.Initialize(Allocator::DefaultAllocator(), local->old_stager->Types());
	}
	return std::move(local);
}

//! The rows of a chunk's items read from one state's pages: the page an item names (kept while the items
//! stay on it, its compression information with it) and the item's record in either form. `row` points
//! into this reader (its CD row or its record view), so the reader outlives every use of it.
struct ChangeRowReader {
	ChangeRowReader(const ChangeSide &side, const PartitionCursor &cursor, const RowsetLayout &layout,
					std::vector<bool> needed_p)
		: side(side),
		  cursor(cursor),
		  layout(layout),
		  store(side.data.Store()),
		  name(side.data.schema + "." + side.data.table),
		  needed(std::move(needed_p)) {}

	//! `item`'s row into `row`, and where it is (or was before it was forwarded) into `at`.
	void Read(const ChangeItem &item, RowRecord &row, RowLocation &at) {
		if (!have || !(page.header.page_id == item.page)) {
			ReadPage(item);
		}
		at.page = page.header.page_id;
		at.slot = item.slot;
		page.FirstPlace(item.slot, at.page, at.slot);
		if (layout.compression == 1 || layout.compression == 2) {
			ReadCompressed(item, row, at);
			return;
		}
		fixed =
			ReadSlot(page.bytes.data(), page.bytes.size(), page.header.slot_count, item.slot, side.data.table.c_str());
		if (fixed.Type() == RECORD_FORWARDED) {
			at = ForwardedFrom(fixed, layout.table);
		}
		row = RowRecord::Fixed(fixed, layout);
	}

	const ChangeSide &side;
	const PartitionCursor &cursor;
	const RowsetLayout &layout;
	const PageStore &store;
	const std::string name;

private:
	void ReadPage(const ChangeItem &item) {
		if (!ReadUnitDataPage(store, *cursor.unit, item.page, name, page)) {
			throw FormatError("backup: page " + item.page.ToString() + " of " + name +
							  " is no longer a data page of the table on its second read");
		}
		PutInState(store, versions, page, layout.compression, name);
		have = true;
		page_ci.present = false;
		if (layout.compression == 2 && (page.header.type_flags & 0x80)) {
			ReadPageCompression(page.bytes.data(), page.bytes.size(), page.bytes.size() - 2u * page.header.slot_count,
								side.data.table.c_str(), page_ci);
		}
	}

	void ReadCompressed(const ChangeItem &item, RowRecord &row, RowLocation &at) {
		const size_t pos = page.bytes.size() - 2 - 2 * static_cast<size_t>(item.slot);
		const uint16_t offset = static_cast<uint16_t>(page.bytes[pos] | (page.bytes[pos + 1] << 8));
		if (page_ci.present && offset < page_ci.end) {
			throw FormatError("backup: page " + item.page.ToString() + " has a record at offset " +
							  std::to_string(offset) + " inside its compression information (to " +
							  std::to_string(page_ci.end) + ")");
		}
		ReadCdRecord(page.bytes.data(), page.bytes.size(), page.bytes.size() - 2u * page.header.slot_count, offset,
					 side.data.table.c_str(), cd);
		if (cd.kind == CdRecord::Kind::Forwarded) {
			cd.BackPointer(at.page.page, at.page.file, at.slot);
		}
		cd_row.Read(cd, layout, &needed, layout.compression == 2 ? &page_ci : nullptr);
		row = RowRecord::Compressed(cd, cd_row);
	}

	Page page;
	PageVersions versions;
	bool have = false;
	std::vector<bool> needed;
	CdRecord cd;
	CdRow cd_row;
	PageCompression page_ci;  // the current page's, a PAGE rowset's (spec 086 PR 2)
	RecordView fixed;
};

//! The columns a compressed row's values are read for: the stager's, and the row's key.
std::vector<bool> NeededForChanges(const RecordStager &stager, const PartitionCursor &cursor) {
	std::vector<bool> needed;
	stager.MarkNeeded(needed);
	for (size_t k : cursor.key) {
		needed[k] = true;
	}
	if (cursor.has_uniquifier) {
		needed[cursor.uniquifier] = true;
	}
	return needed;
}

//! Where the chunk starting at the queue's position ends (a page's items): items of one state and one partition (one
//! layout), STANDARD_VECTOR_SIZE at most.
size_t ChunkEnd(const TableChangesLocal &local) {
	const size_t begin = local.pos;
	size_t end = begin;
	while (end < local.queue.size() && end - begin < STANDARD_VECTOR_SIZE &&
		   local.queue[end].old_side == local.queue[begin].old_side &&
		   local.queue[end].partition == local.queue[begin].partition &&
		   local.queue[end].Compressed() == local.queue[begin].Compressed()) {
		end++;
	}
	return end;
}

//! The vectors the chunk's values are staged into: the output's for the newer state, the local chunk
//! of the older state's own types for the older.
std::vector<Vector *> ChangeTargets(const TableChangesBindData &data, TableChangesLocal &local, DataChunk &output,
									bool old_side) {
	std::vector<Vector *> targets;
	if (old_side) {
		local.old_values.Reset();
		for (idx_t c = 0; c < local.old_values.ColumnCount(); c++) {
			targets.push_back(&local.old_values.data[c]);
		}
	} else {
		for (idx_t c = 0; c < data.columns.types.size(); c++) {
			targets.push_back(&output.data[1 + c]);
		}
	}
	return targets;
}

//! A row's values stored off row (`need`) reserved before it is staged (D17): a refusal with rows staged
//! closes the chunk before this row (false); with none, the chunk's reservation is taken again with it.
//! Refused, the row is named by its place, what it holds off row, and what was asked.
bool ReserveChangeRow(const TableChangesBindData &data, CallReservations &held, RecordStager &stager,
					  const OffRowNeed &need, const ChangeItem &item, uint64_t chunk_bytes) {
	auto refused = [&](uint64_t bytes, const ReservationRefused &e) {
		return OutOfMemoryException(
			"%s: staging the row of %s.%s on page %s slot %u, whose values stored "
			"off row (%s) take %s of the %s reserved: %s",
			data.function, data.schema, data.table, item.page.ToString(), static_cast<unsigned>(item.slot),
			stager.DescribePrepared(), StringUtil::BytesToHumanReadableString(need.Total()),
			StringUtil::BytesToHumanReadableString(bytes), e.what());
	};
	bool fits = need.Total() == 0;
	if (!fits) {
		try {
			fits = held.TryAcquire(need.Total(), need.Ours());
		} catch (ReservationRefused &e) {
			throw refused(need.Total(), e);
		}
	}
	if (fits) {
		return true;
	}
	if (stager.Count() > 0) {
		return false;
	}
	held.ReleaseAll();
	try {
		held.Acquire(chunk_bytes + need.Total(), chunk_bytes + need.Ours());
	} catch (ReservationRefused &e) {
		throw refused(chunk_bytes + need.Total(), e);
	}
	return true;
}

//! The older state's values on the newer state's columns: by column id, cast to the newer types; a
//! column the older state has not is NULL.
void CastOldValues(ClientContext &context, const TableChangesBindData &data, TableChangesLocal &local,
				   DataChunk &output, idx_t count) {
	std::vector<bool> filled(data.columns.types.size(), false);
	for (idx_t c = 0; c < data.old_outputs.size(); c++) {
		Vector &target = output.data[1 + data.old_outputs[c]];
		// An older value the newer type cannot take (the column's type changed) is NULL, said once a
		// chunk; DuckDB's cast, not the server's ALTER COLUMN.
		std::string error;
		if (!VectorOperations::TryCast(context, local.old_values.data[c], target, count, &error)) {
			DUCKDB_LOG_WARNING(context, "%s: %s.%s: an older value of %s is NULL in the newer type: %s", data.function,
							   data.schema, data.table, data.columns.names[data.old_outputs[c]], error);
		}
		filled[data.old_outputs[c]] = true;
	}
	for (idx_t c = 0; c < filled.size(); c++) {
		if (!filled[c]) {
			output.data[1 + c].SetVectorType(VectorType::CONSTANT_VECTOR);
			ConstantVector::SetNull(output.data[1 + c], true);
		}
	}
}

//! The name _mssql_cause gives `cause`, or null for none.
const char *CauseName(ChangeCause cause) {
	switch (cause) {
	case ChangeCause::Truncate:
		return "truncate";
	case ChangeCause::SwitchOut:
		return "switch_out";
	default:
		return nullptr;
	}
}

//! The chunk's change kinds (column 0), then after the table's columns its _mssql_rid, _mssql_old_rid and _mssql_cause
//! values, from the items staged (`items`, in the chunk's order).
void WriteKindsAndRids(const TableChangesBindData &data, DataChunk &output,
					   const std::vector<const ChangeItem *> &items, const std::vector<std::string> &rids,
					   idx_t count) {
	Vector &kind_vector = output.data[0];
	const idx_t rid_column = 1 + data.columns.types.size();
	Vector &rid_vector = output.data[rid_column];
	Vector &old_rid_vector = output.data[rid_column + 1];
	Vector &cause_vector = output.data[rid_column + 2];
	auto *kind_out = FlatVector::GetDataMutable<string_t>(kind_vector);
	auto *rid_out = FlatVector::GetDataMutable<string_t>(rid_vector);
	auto *old_rid_out = FlatVector::GetDataMutable<string_t>(old_rid_vector);
	auto &old_rid_valid = FlatVector::ValidityMutable(old_rid_vector);
	auto *cause_out = FlatVector::GetDataMutable<string_t>(cause_vector);
	auto &cause_valid = FlatVector::ValidityMutable(cause_vector);
	for (idx_t i = 0; i < count; i++) {
		kind_out[i] = StringVector::AddString(kind_vector, ChangeName(items[i]->kind));
		rid_out[i] = StringVector::AddStringOrBlob(rid_vector, rids[i]);
		if (items[i]->old_rid.empty()) {
			old_rid_valid.SetInvalid(i);
		} else {
			old_rid_out[i] = StringVector::AddStringOrBlob(old_rid_vector, items[i]->old_rid);
		}
		const char *cause = CauseName(items[i]->cause);
		if (cause) {
			cause_out[i] = StringVector::AddString(cause_vector, cause);
		} else {
			cause_valid.SetInvalid(i);
		}
	}
}

//! One chunk of the queue's items staged into `output`.
void StageChanges(ClientContext &context, const TableChangesBindData &data, TableChangesState &global,
				  TableChangesLocal &local, DataChunk &output) {
	const size_t begin = local.pos;
	const size_t end = ChunkEnd(local);
	const ChangeItem &first = local.queue[begin];
	const bool old_side = first.old_side;
	// The chunk's staging reserved for this call only (D17, as the scan's Execute).
	const uint64_t chunk_bytes = global.chunk_bytes[old_side ? 1 : 0];
	CallReservations held(*global.gate, [&context]() { return context.IsInterrupted(); });
	held.Acquire(chunk_bytes, chunk_bytes);
	const ChangeSide &side = old_side ? *global.old_side : *global.new_side;
	const PartitionCursor &cursor = side.cursors[first.partition];
	RecordStager &stager = old_side ? *local.old_stager : *local.new_stager;
	const RowsetLayout &layout = *cursor.layout;
	stager.UseLayout(layout);
	stager.UseValuePrefix(cursor.delta_store);	// a delta store's (max) values (spec 088), as the scan's
	stager.UseOffRow(old_side ? &local.old_fetch : &local.new_fetch, cursor.off_row);
	stager.BeginChunk(ChangeTargets(data, local, output, old_side));
	ChangeRowReader reader(side, cursor, layout, NeededForChanges(stager, cursor));
	std::vector<std::string> rids;
	std::vector<const ChangeItem *> staged;
	size_t i = begin;
	for (; i < end && !stager.Full(); i++) {
		const ChangeItem &item = local.queue[i];
		RowLocation at;
		RowRecord row;
		reader.Read(item, row, at);
		const OffRowNeed need = stager.PrepareRow(row);
		if (!ReserveChangeRow(data, held, stager, need, item, chunk_bytes)) {
			break;
		}
		stager.Append(row);
		rids.push_back(RowId(side.data, cursor, row, at));
		staged.push_back(&item);
	}
	local.pos = i;
	const idx_t count = stager.Count();
	stager.FinalizeChunk();
	global.type_warnings.Say(context, data.function, stager.TypeNotes());
	if (stager.UnreadableValues() > 0 && !global.unread_file_warned.exchange(true)) {
		DUCKDB_LOG_WARNING(
			context,
			"%s: %s.%s: a value of a changed row stored outside it is NULL, the row listed: %s (further such "
			"values are NULL without another WARNING; fuzzy := 'error' refuses the call)",
			data.function, data.schema, data.table, stager.FirstUnreadable().c_str());
	}
	if (old_side) {
		CastOldValues(context, data, local, output, count);
	}
	WriteKindsAndRids(data, output, staged, rids, count);
	output.SetChildCardinality(count);
}

//! Spec 089 PR 1d: the next chunk of the compressed rowgroup job at the queue's position (ChangeItem::WHOLE_JOB): its
//! rowgroup read a chunk at a time (RowgroupReader, every tuple), the tuples the job names kept -- the listed, or all
//! but the listed -- and the job's item done once the rowgroup is read. D17 as the scan's: the reader's open and each
//! chunk reserved for the call only.
void StageCompressed(ClientContext &context, const TableChangesBindData &data, TableChangesState &global,
					 TableChangesLocal &local, DataChunk &output) {
	const ChangeItem &item = local.queue[local.pos];
	const bool old_side = item.old_side;
	const ChangeSide &side = old_side ? *global.old_side : *global.new_side;
	const CompressedChanges &changes = *global.collector->Compressed();
	const CompressedJob &job = changes.Jobs()[item.partition];
	const auto &ip = side.columnstore->index.partitions[job.index_partition];
	const auto &g = ip.rowgroups[job.rowgroup];
	const CatalogTable &table = old_side ? *data.old_table : *data.new_table;
	const std::vector<int32_t> &column_ids = old_side ? data.old_staged : data.columns.column_ids;
	const uint64_t chunk_bytes = global.chunk_bytes[old_side ? 1 : 0];
	auto &stream = local.compressed;
	CallReservations held(*global.gate, [&context]() { return context.IsInterrupted(); });
	if (stream.job != item.partition) {
		const auto hbcolid = columnstore::HbColIds(*side.data.catalog->tables, table.object_id, ip.columnstore);
		std::vector<int32_t> hbcolids;
		for (int32_t id : columnstore::StoredColumnsOf(table, column_ids)) {
			auto h = hbcolid.find(id);
			if (h != hbcolid.end()) {
				hbcolids.push_back(h->second);
			}
		}
		const uint64_t open = columnstore::RowgroupReader::OpenBytes(ip, g, hbcolids);
		held.Acquire(chunk_bytes + open, chunk_bytes + open);
		stream.reader.reset(new columnstore::RowgroupReader(side.data.Store(), *side.data.catalog->tables, table, ip, g,
															column_ids, data.forms, nullptr,
															columnstore::BlobPageFetch(), columnstore::BlobReadRunner(),
															LobLeavesAhead(), &global.primaries[old_side ? 1 : 0]));
		// The scan's rule (review of spec 089 PR 1d): where a vector of the side's widest rows passes its chunk's
		// reservation, its encoding-5 values cut a chunk at half the allowance.
		const uint64_t allowance = global.chunk_allowance[old_side ? 1 : 0];
		if (allowance != 0) {
			stream.reader->LimitBytes(std::max<uint64_t>(1, allowance / 2));
		}
		stream.chunk.Destroy();
		stream.chunk.Initialize(Allocator::Get(context), stream.reader->Types());
		stream.list.reset(new CompressedChanges::ListCursor(changes, job));
		stream.listed = stream.list->Next(stream.next);
		stream.job = item.partition;
		held.ReleaseAll();
	}
	columnstore::RowgroupReader &reader = *stream.reader;
	// The job's tuples: every one it names (WHOLE_JOB), or the queue's items of it from here, one a tuple in tuple
	// order (paired: spec 089 PR 1d), each its own kind and _mssql_old_rid.
	const bool whole = item.slot == ChangeItem::WHOLE_JOB;
	auto item_of_job = [&](size_t at) {
		return at < local.queue.size() && local.queue[at].Compressed() && local.queue[at].old_side == old_side &&
			   local.queue[at].partition == item.partition && local.queue[at].slot != ChangeItem::WHOLE_JOB;
	};
	SelectionVector sel(STANDARD_VECTOR_SIZE);
	std::vector<const ChangeItem *> staged;
	std::vector<uint32_t> picked;  // the rows' tuples
	idx_t count = 0;
	bool more = true, done = false;
	while (count == 0 && more && !done) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		held.ReleaseAll();
		const uint64_t values = reader.PeekChunkBytes();
		const uint64_t bytes = chunk_bytes + reader.HeldBytes() + 2 * values;
		held.Acquire(bytes, bytes);
		stream.chunk.Reset();
		more = reader.Next(stream.chunk);
		const auto &tuples = reader.Tuples();
		for (idx_t r = 0; r < stream.chunk.size(); r++) {
			const uint32_t tuple = tuples[r];
			if (whole) {
				while (stream.listed && stream.next < tuple) {
					stream.listed = stream.list->Next(stream.next);
				}
				const bool listed = stream.listed && stream.next == tuple;
				if (listed != job.except) {
					sel.set_index(count++, r);
					staged.push_back(&item);
					picked.push_back(tuple);
				}
				continue;
			}
			if (!item_of_job(local.pos)) {
				done = true;
				break;
			}
			if (local.queue[local.pos].slot < tuple) {
				throw FormatError("backup: rowgroup " + std::to_string(job.rowgroup_id) + " of " + data.schema + "." +
								  data.table + " has no tuple " + std::to_string(local.queue[local.pos].slot) +
								  " on its second read");
			}
			if (local.queue[local.pos].slot == tuple) {
				sel.set_index(count++, r);
				staged.push_back(&local.queue[local.pos]);
				picked.push_back(tuple);
				local.pos++;
			}
		}
		done = done || (!whole && !item_of_job(local.pos));
	}
	global.type_warnings.Say(context, data.function, reader.TypeNotes());
	for (const auto &n : reader.Notes()) {
		bool first = false;
		{
			std::lock_guard<std::mutex> guard(global.noted_lock);
			first = global.noted.insert(n.column.empty() ? "\x01" + n.text : n.column).second;
		}
		if (first) {
			DUCKDB_LOG_WARNING(context, "%s: %s (%s)", data.function, n.text,
							   n.column.empty() ? "further such cases of the table say nothing more"
												: "further such cases of the column are NULL without another WARNING");
		}
	}
	if (!whole && more && !done) {
		done = !item_of_job(local.pos);
	}
	const bool closing = (whole && !more) || (!whole && (done || !more));
	if (closing && !whole && !done && !more && item_of_job(local.pos)) {
		throw FormatError("backup: rowgroup " + std::to_string(job.rowgroup_id) + " of " + data.schema + "." +
						  data.table + " has no tuple " + std::to_string(local.queue[local.pos].slot) +
						  " on its second read");
	}
	if (count > 0) {
		std::vector<Vector *> targets = ChangeTargets(data, local, output, old_side);
		for (idx_t c = 0; c < targets.size(); c++) {
			targets[c]->Slice(stream.chunk.data[c], sel, count);
		}
		if (old_side) {
			local.old_values.SetChildCardinality(count);
			CastOldValues(context, data, local, output, count);
		}
	}
	// 088 D3: a compressed row's _mssql_rid, 0x02 ‖ u64 columnstore rowset ‖ u32 rowgroup ‖ u32 tuple.
	std::vector<std::string> rids;
	for (idx_t r = 0; r < count; r++) {
		rids.push_back(CompressedRowId(job.columnstore, job.rowgroup_id, picked[r]));
	}
	if (closing) {
		// The rowgroup read, or the queue's items of it returned: the job's stream closed (its chunk kept: the output
		// slices it until the next call).
		stream.reader.reset();
		stream.list.reset();
		stream.job = DConstants::INVALID_INDEX;
		if (whole) {
			local.pos++;
		}
	}
	if (count == 0) {
		output.SetChildCardinality(0);
		return;
	}
	WriteKindsAndRids(data, output, staged, rids, count);
	output.SetChildCardinality(count);
}

//! Spec 101 part 2 step B-3: the next chunk of the memory-optimized table's job at the queue's position: its unit read
//! again, the rows listed (the queue's items of it from here, or every one: ChangeItem::WHOLE_JOB) staged as the scan
//! stages them. D17 as the scan's.
void StageInMemory(ClientContext &context, const TableChangesBindData &data, TableChangesState &global,
				   TableChangesLocal &local, DataChunk &output) {
	const ChangeItem &item = local.queue[local.pos];
	const bool old_side = item.old_side;
	const size_t job = item.partition;
	const bool whole = item.slot == ChangeItem::WHOLE_JOB;
	const InMemoryStep &step = *global.new_side->in_memory;
	const InMemoryScan &scan = step.Scan(old_side);
	auto &stream = local.in_memory;
	auto item_of_job = [&](size_t at) {
		return at < local.queue.size() && local.queue[at].old_side == old_side && local.queue[at].partition == job;
	};
	if (stream.job != job) {
		stream = TableChangesLocal::InMemoryStream();
		stream.versions.reset(new CollectMemoryHold(*global.memory));
		CollectMemoryHold *hold = stream.versions.get();
		stream.reader = step.Open(job, [hold](uint64_t bytes) { hold->Hold(bytes); });
		stream.values.reset(new InMemoryValueReader(scan));
		stream.job = job;
		stream.match = local.pos;
	}
	CallReservations held(*global.gate, [&context]() { return context.IsInterrupted(); });
	const uint64_t chunk = global.chunk_bytes[old_side ? 1 : 0] + (stream.reader ? stream.reader->HeldBytes() : 0) +
						   InMemoryValueReader::HELD_BYTES;
	held.Acquire(chunk, chunk);
	RecordStager &stager = old_side ? *local.old_stager : *local.new_stager;
	stager.BeginChunk(ChangeTargets(data, local, output, old_side));
	std::vector<std::string> rids;
	std::vector<const ChangeItem *> staged;
	std::string what;
	uint64_t asked = 0;
	bool done = false;
	while (const idx_t room = stager.Room()) {
		if (stream.next >= stream.rows.size()) {
			stream.next = 0;
			stream.items.clear();
			if (!stream.reader || (!whole && !item_of_job(stream.match)) ||
				!stream.reader->Next(STANDARD_VECTOR_SIZE, stream.rows)) {
				stream.rows.clear();
				done = true;
				break;
			}
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			if (!whole) {
				// Those listed, in the queue's order.
				size_t kept = 0;
				for (size_t r = 0; r < stream.rows.size() && item_of_job(stream.match); r++) {
					if (local.queue[stream.match].slot == stream.place + r) {
						stream.rows[kept++] = stream.rows[r];
						stream.items.push_back(stream.match++);
					}
				}
				stream.place += stream.rows.size();
				stream.rows.erase(stream.rows.begin() + static_cast<std::ptrdiff_t>(kept), stream.rows.end());
				continue;
			}
		}
		const InMemoryRow *rows = stream.rows.data() + stream.next;
		const size_t count =
			ReserveInMemoryRows(scan, *stream.values, rows, std::min<size_t>(room, stream.rows.size() - stream.next),
								chunk, held, stager.Count() > 0, what, asked);
		if (count == 0) {
			break;
		}
		StageInMemoryRows(scan, *stream.values, rows, count, stager,
						  [&](const std::string &column) { SayUnreadOnce(context, data, global, column); });
		for (size_t r = 0; r < count; r++) {
			rids.push_back(InMemoryRowId(rows[r].version));
			staged.push_back(whole ? &item : &local.queue[stream.items[stream.next + r]]);
		}
		stream.next += count;
	}
	// The queue's last item of the job may fill the chunk: the next queue's items are matched from its own start.
	done = done || (!whole && stream.next >= stream.rows.size() && !item_of_job(stream.match));
	const idx_t count = stager.Count();
	stager.FinalizeChunk();
	if (count > 0) {
		global.type_warnings.Say(context, data.function, stager.TypeNotes());
		if (old_side) {
			CastOldValues(context, data, local, output, count);
		}
		WriteKindsAndRids(data, output, staged, rids, count);
	}
	output.SetChildCardinality(count);
	if (done) {
		if (!whole && item_of_job(stream.match)) {
			throw FormatError("backup: " + data.schema + "." + data.table + " gave fewer rows on its second read");
		}
		stream = TableChangesLocal::InMemoryStream();
		local.pos = whole ? local.pos + 1 : local.pos + count;
	} else if (!whole) {
		local.pos += count;
	}
}

void TableChangesExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	const auto &data = input.bind_data->Cast<TableChangesBindData>();
	auto &global = input.global_state->Cast<TableChangesState>();
	auto &local = input.local_state->Cast<TableChangesLocal>();
	if (data.states.same || global.untouched) {
		output.SetChildCardinality(0);
		return;
	}
	try {
		BindFiles bound_new(data.states.new_catalog->Binding());
		BindFiles bound_old(data.states.old_catalog->Binding());
		// A compressed job may end with no row left to return (its tuples in a chunk read before): the next changes
		// then.
		while (true) {
			if (!NextChanges(context, data, global, local)) {
				output.SetChildCardinality(0);
				return;
			}
			if (local.queue[local.pos].Compressed()) {
				StageCompressed(context, data, global, local, output);
			} else if (local.queue[local.pos].InMemory()) {
				StageInMemory(context, data, global, local, output);
			} else {
				StageChanges(context, data, global, local, output);
			}
			if (output.size() > 0) {
				return;
			}
		}
	} catch (FormatError &e) {
		ThrowChangesError(context, data, e, &global);
	} catch (ReservationInterrupted &) {
		throw InterruptException();
	} catch (ReservationRefused &e) {
		throw OutOfMemoryException("%s: staging a chunk of %s.%s's changes: %s", data.function, data.schema, data.table,
								   e.what());
	}
}

const char *ChangesFunction(ChangeListing listing) {
	switch (listing) {
	case ChangeListing::Insertions:
		return "mssql_backup_table_insertions";
	case ChangeListing::Deletions:
		return "mssql_backup_table_deletions";
	default:
		return CHANGES_FUNCTION;
	}
}

TableFunction MakeTableChangesFunction(const char *name, const LogicalType &path, table_function_bind_t bind) {
	TableFunction f(name, {path, LogicalType::VARCHAR, LogicalType::VARCHAR}, TableChangesExecute, bind,
					TableChangesInit, TableChangesInitLocal);
	f.get_partition_data = TableChangesPartitionData;
	f.GetSignature().AddKeywordOnly("start_version", LogicalType::ANY, Value());
	f.GetSignature().AddKeywordOnly("end_version", LogicalType::ANY, Value());
	AddDiffParameter(f);
	AddLayoutParameter(f);
	AddFuzzyParameter(f);
	AddRecoveryParameter(f);  // spec 089 D2
	// Spec 089 PR 1c: the changed rows paired by their values first, then by _mssql_rid.
	f.GetSignature().AddKeywordOnly("rid_moves", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
	// Spec 093 T8 / T8c: as mssql_backup_scan's.
	f.GetSignature().AddKeywordOnly("geometry_as", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	f.GetSignature().AddKeywordOnly("datetime2_7_as", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	f.GetSignature().AddKeywordOnly("json_as", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	return f;
}

}  // namespace

void RegisterBackupTableChangesFunctions(ExtensionLoader &loader, const vector<LogicalType> &paths) {
	struct ChangesFunction {
		const char *name;
		table_function_bind_t bind;
		const char *description;
	};
	const ChangesFunction CHANGES[] = {
		{"mssql_backup_table_changes", TableChangesAllBind,
		 "The row changes of a table between two states of a SQL Server backup history, as DuckLake's "
		 "table_changes names them: change_type insert, delete, update_preimage, update_postimage, then the "
		 "table's columns in the newer state's schema, _mssql_rid (the row's key: a clustered table's key, a "
		 "heap row's place), _mssql_old_rid and _mssql_cause. The newer state's pages written since the older state "
		 "are read with their older versions (a differential's own pages when it lies over the older state's full), "
		 "and the older state's pages the table no longer has; rows paired by _mssql_rid and compared as stored (by "
		 "their values when the two states lay records out differently: a REBUILD, ROW or PAGE compression); when LOB "
		 "pages changed, every row's value tree is walked too. rid_moves := true pairs the changed rows by their "
		 "values "
		 "first, then by _mssql_rid: a row a REBUILD or a shrink moved is an update_preimage at its older rid and an "
		 "update_postimage whose _mssql_old_rid names it; each value's rows streamed through DuckDB's sort, "
		 "which spills past the operator budget. A rowset a TRUNCATE emptied or a SWITCH OUT took is read "
		 "whole: its older rows deleted, _mssql_cause 'truncate' or 'switch_out', a truncated one's newer rows "
		 "inserted, none paired with another row; where the history holds the log between the states, a TRUNCATE "
		 "is read from it too (one whose reload took back the page it freed leaves the catalog as it was). A "
		 "created or reloaded table: its rows inserted. The states as "
		 "mssql_backup_schema_changes takes them. Under recovery := true (else an attached backup's ATTACH option) "
		 "both states as RESTORE ... WITH RECOVERY leaves them, the pages written past the older one's watermark "
		 "compared (the lower of its LastLSN and its oldest open transaction's BEGIN); a table recovery does not cover "
		 "in a state it is read in is refused by name, unless the step between them, read from log backups, touched "
		 "none of it (no page of it written, its catalog rows alike): no rows then, nothing recovered or read."},
		{"mssql_backup_table_insertions", TableInsertionsBind,
		 "The rows an importer inserts for a table between two states of a backup history: the inserts and the "
		 "updates' new rows (mssql_backup_table_changes' insert and update_postimage)."},
		{"mssql_backup_table_deletions", TableDeletionsBind,
		 "The rows an importer deletes for a table between two states of a backup history: the deletes and the "
		 "updates' old rows (mssql_backup_table_changes' delete and update_preimage), their key and values."}};
	for (const auto &c : CHANGES) {
		TableFunctionSet changes(c.name);
		for (const auto &path : paths) {
			changes.AddFunction(MakeTableChangesFunction(c.name, path, c.bind));
		}
		mssql::RegisterDocumentedFunction(
			loader, std::move(changes),
			{{},
			 c.description,
			 {std::string("FROM ") + c.name +
				  "('bk', 'dbo', 'orders', start_version := 41, end_version := 42, recovery := true)",
			  std::string("FROM ") + c.name +
				  "('/backups/sales_full.bak', 'dbo', 'orders', diff := '/backups/sales_diff.bak')",
			  std::string("FROM ") + c.name +
				  "('bk', 'dbo', 'events_heap', start_version := 41, end_version := 42, rid_moves := true)"},
			 {"backup"}});
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
