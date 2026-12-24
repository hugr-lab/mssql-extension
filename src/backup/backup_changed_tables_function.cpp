//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_changed_tables_function.cpp
//
// Spec 089 PR 1a (task 2): mssql_backup_changed_tables -- the tables with any change between two states of a backup
// history, so an importer reads the row changes of those alone, not of every table of a database. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_change_collector.hpp"
#include "backup/backup_changes_function.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_fuzzy.hpp"
#include "backup/backup_iam.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_schema_changes.hpp"
#include "backup/backup_system_tables.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_function_docs.hpp"
#include "mssql_reserved_bytes.hpp"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *FUNCTION = "mssql_backup_changed_tables";

//! Candidate pages a unit of work reads the headers of (as the change listing cuts its pages).
constexpr size_t CHUNK_PAGES = 64;

struct ChangedTablesBindData : public TableFunctionData {
	vector<std::string> paths, diff;
	Value start, end;
	int8_t strict_layout = -1;				   // spec 097 D2
	int8_t validate_cache = -1;				   // spec 090 C3 PR 3b: validate_external_file_cache :=
	uint32_t position = 1, diff_position = 1;  // spec 101 D1 / D3
	bool position_given = false, diff_position_given = false;
	bool recovery = false;	// the call's recovery :=, else an attached name's ATTACH option
	//! Spec 089 D4 (review of #816): the call's `keys :=`, the key each table is matched by (schema_events).
	bool has_keys = false;
	KeptKeys keys;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<ChangedTablesBindData>();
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
		copy->recovery = recovery;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other_p) const override {
		const auto &other = other_p.Cast<ChangedTablesBindData>();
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

//! A table of either state, as the listing judges it.
struct TableWork {
	int32_t object_id = 0;	// the newer state's; the older's for a table the newer state no longer has
	std::string schema_name, name, type;
	bool is_ms_shipped = false;
	const CatalogTable *new_table = nullptr;  // in the newer state's model; none: dropped
	const CatalogTable *old_table = nullptr;  // in the older state's; none: created
	//! Created, reloaded (schema_changes' table_reload), or across a history break: its content whole.
	bool reload = false;
	std::vector<std::string> events;  // its schema_changes change_types, in their order
	//! Pages known changed without a read: the newer pages the older table does not list and the older pages the
	//! newer table no longer lists; under recovery the pages the newer state's tail changes, estimated; a reload's
	//! pages, both states'.
	uint64_t known = 0;
	//! The newer state's tail has records of its units (under recovery: its redo writes past W).
	bool tail = false;
	//! The pages both tables list that may have changed, their headers read by the units of work.
	std::vector<PagePointer> candidates;
	//! Those of them written at or past W, or whose liveness differs between the states.
	std::atomic<uint64_t> changed{0};
	//! Its units of work not yet read: the last one read lets `candidates` go.
	std::atomic<size_t> pending{0};
	//! Why its page lists could not be read: listed as changed, its pages unknown.
	std::string unlisted;
	//! Spec 101 E11: a file a state's backup leaves out may hold changes of it (under recovery, `status` 'unknown'),
	//! and which of its partitions are not in which state's backup.
	bool cut = false;
	std::string not_here;
	//! The candidate list's reserved bytes, given back when its last unit is read.
	uint64_t candidate_bytes = 0;
	//! Under recovery, its verdict (Judge): made where the table is known to be listed -- by the task that prepares
	//! it, or the one that reads its last unit -- so the verdicts are judged in parallel (review of #811).
	bool judged = false;
	std::string status, reason;	 // reason empty: none
};

struct Chunk {
	size_t table = 0;
	size_t begin = 0, end = 0;
};

struct ChangedTablesState : public GlobalTableFunctionState {
	TwoStates states;
	std::shared_ptr<const RecoveredBackup> old_stage, new_stage;
	const PageStore *old_store = nullptr;
	const PageStore *new_store = nullptr;
	//! The older state's W (RecoveredBackup::watermark), or its tail's start without recovery (spec 089 D2).
	Lsn watermark;
	bool recovery = false;
	//! Under recovery, whether the older state's tail counts (TailUnits): its recovery rewrites pages no later copy
	//! need show -- a transaction open at its LastLSN undone (W below LastLSN), or, over the full a differential shares
	//! (same_full), a page the differential does not hold. Else its redo of committed changes is what every later
	//! copy holds, at LSNs below W (review of #811).
	bool old_tail_counts = false;
	//! A log version's path (its base and log backups), when the step's written pages by unit are not known: its last
	//! log backup's records alone do not say what the ones before it, past the older state, changed (TailUnits).
	std::unique_ptr<RecoveryInput> old_path, new_path;
	//! Each state's copy as the backup holds it (JudgeRecovery): a table one recovery does not cover found in its
	//! whole model, which the state was opened with.
	CopiedModel old_copy, new_copy;
	std::vector<std::unique_ptr<TableWork>> tables;
	std::atomic<size_t> next_table{0};
	std::mutex lock;  // chunks, next_chunk, memory, held
	std::vector<Chunk> chunks;
	size_t next_chunk = 0;
	//! The candidate lists' memory, reserved with DuckDB as they are made.
	std::unique_ptr<ReservedBytes> memory;
	uint64_t held = 0;
	std::atomic<size_t> active{0};
	std::atomic<bool> finished{false};
	vector<vector<Value>> rows;	 // made by the task that leaves last, which returns them
	idx_t max_threads = 1;

	idx_t MaxThreads() const override {
		return max_threads;
	}
};

struct ChangedTablesLocal : public LocalTableFunctionState {
	bool entered = false;
	bool done = false;
	bool returns = false;  // the task that makes the rows and returns them
	size_t next_row = 0;
};

vector<std::pair<std::string, LogicalType>> Columns() {
	return {{"object_id", LogicalType::INTEGER},
			{"schema_name", LogicalType::VARCHAR},
			{"name", LogicalType::VARCHAR},
			{"type", LogicalType::VARCHAR},
			{"is_ms_shipped", LogicalType::BOOLEAN},
			{"row_changes", LogicalType::BOOLEAN},
			{"schema_events", LogicalType::LIST(LogicalType::VARCHAR)},
			{"est_pages", LogicalType::BIGINT},
			{"status", LogicalType::VARCHAR},
			{"reason", LogicalType::VARCHAR}};
}

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types,
							  vector<Identifier> &names) {
	auto data = make_uniq<ChangedTablesBindData>();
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
			"%s: diff := names its two states (the full, and the full with the differential): start_version / "
			"end_version do not go beside it",
			FUNCTION);
	}
	for (const auto &column : Columns()) {
		names.emplace_back(column.first);
		return_types.push_back(column.second);
	}
	return std::move(data);
}

bool PageLess(const PagePointer &x, const PagePointer &y) {
	return x.file != y.file ? x.file < y.file : x.page < y.page;
}

//! Whether recovery set the allocation of page `p` in `stage` (its PFS byte, the tail's changes of it redone and
//! undone): a page whose liveness may differ from the copies'.
bool AllocationRecovered(const RecoveredBackup *stage, const PagePointer &p) {
	return stage && stage->pages.allocated.count(RecoveredPages::Key(p.file, p.page));
}

//! The tables of the two states, each with its events: every table of the newer state's model (an ATTACH's filters
//! applied), and those of the older state's it no longer has. A table is the same table by its object id, by its name
//! across a history break.
void FindTables(ChangedTablesState &state, const std::vector<SchemaChange> &changes) {
	const CatalogModel &new_model = state.states.new_catalog->Model();
	const CatalogModel &old_model = state.states.old_catalog->Model();
	const bool history_break = state.states.history_break;
	std::map<int32_t, size_t> by_new_id, by_old_id;
	std::map<std::pair<std::string, std::string>, const CatalogTable *> old_by_name;
	for (const auto &t : old_model.tables) {
		old_by_name[std::make_pair(t.schema_name, t.name)] = &t;
	}
	std::map<int32_t, const CatalogTable *> old_by_id;
	for (const auto &t : old_model.tables) {
		old_by_id[t.object_id] = &t;
	}
	std::map<const CatalogTable *, bool> matched;
	for (const auto &t : new_model.tables) {
		auto work = make_uniq<TableWork>();
		work->object_id = t.object_id;
		work->schema_name = t.schema_name;
		work->name = t.name;
		work->type = t.type;
		work->is_ms_shipped = t.is_ms_shipped;
		work->new_table = &t;
		if (history_break) {
			auto o = old_by_name.find(std::make_pair(t.schema_name, t.name));
			work->old_table = o == old_by_name.end() ? nullptr : o->second;
		} else {
			auto o = old_by_id.find(t.object_id);
			work->old_table = o == old_by_id.end() ? nullptr : o->second;
		}
		if (work->old_table) {
			matched[work->old_table] = true;
		}
		work->reload = history_break || !work->old_table;
		by_new_id[t.object_id] = state.tables.size();
		state.tables.push_back(std::move(work));
	}
	for (const auto &t : old_model.tables) {
		if (matched.count(&t)) {
			continue;
		}
		auto work = make_uniq<TableWork>();
		work->object_id = t.object_id;
		work->schema_name = t.schema_name;
		work->name = t.name;
		work->type = t.type;
		work->is_ms_shipped = t.is_ms_shipped;
		work->old_table = &t;
		by_old_id[t.object_id] = state.tables.size();
		state.tables.push_back(std::move(work));
	}
	// A table's events: a drop is the older state's table's; every other event names the newer state's.
	for (const auto &c : changes) {
		if (c.object_type == "view") {
			continue;
		}
		const bool dropped = c.change_type == "table_dropped";
		const auto &ids = dropped ? by_old_id : by_new_id;
		auto it = ids.find(c.object_id);
		if (it == ids.end()) {
			continue;  // an object of no listed table (an indexed view's, one an ATTACH's filters leave out)
		}
		TableWork &t = *state.tables[it->second];
		t.events.push_back(c.change_type);
		t.reload = t.reload || c.change_type == "table_reload" || c.change_type == "table_created";
	}
}

//! The bytes the listing holds outside DuckDB's buffers -- the tables' page lists while a task compares them, the
//! candidate lists until their units are read -- changed by `delta`, and reserved with DuckDB (D17).
void Account(ChangedTablesState &state, int64_t delta) {
	std::lock_guard<std::mutex> guard(state.lock);
	const uint64_t held = delta < 0 ? state.held - std::min<uint64_t>(state.held, static_cast<uint64_t>(-delta))
									: state.held + static_cast<uint64_t>(delta);
	state.memory->Hold(held);  // a shrink is never refused; a growth refused leaves what is held as it was
	state.held = held;
}

//! A task's page lists of one table, reserved while it holds them: before each is made, at a bound of its size, then
//! put right to what it holds (review of #811: they were made first, outside memory_limit until reserved).
struct ListBytes {
	explicit ListBytes(ChangedTablesState &state) : state(state) {}
	~ListBytes() {
		if (bytes > 0) {
			try {
				Account(state, -static_cast<int64_t>(bytes));
			} catch (...) {	 // NOLINT: a shrink is never refused; nothing may leave a destructor
			}
		}
	}
	//! `pages` page pointers reserved, before a list of them is made.
	void Reserve(uint64_t pages) {
		Change(static_cast<int64_t>(pages * sizeof(PagePointer)));
	}
	//! What was reserved for `reserved` page pointers put right to a list made with `capacity` of them.
	void Settle(uint64_t reserved, uint64_t capacity) {
		Change(static_cast<int64_t>(capacity * sizeof(PagePointer)) -
			   static_cast<int64_t>(reserved * sizeof(PagePointer)));
	}
	ChangedTablesState &state;
	uint64_t bytes = 0;

private:
	void Change(int64_t delta) {
		Account(state, delta);
		bytes = delta < 0 ? bytes - std::min<uint64_t>(bytes, static_cast<uint64_t>(-delta))
						  : bytes + static_cast<uint64_t>(delta);
	}
};

//! The pages the IAM chains of `t`'s base units (its in-row, LOB and row-overflow data; no nonclustered index's) but
//! those the state leaves out (PageStore::LeftOut) list through `store`, sorted, each once. Reserved in `lists` before
//! it is made: each chain read once and checked against what the backup carries (ReadUnitChain: a chain listing more is
//! a FormatError, nothing made), the most pages its units list (UnitPagesBound), twice -- the list, and a unit's own
//! list beside it while it is copied in --, put right once made.
std::vector<PagePointer> TablePages(const PageStore &store, const CatalogTable &t, ListBytes &lists) {
	std::vector<std::pair<const SysAllocUnit *, AuPages>> chains;
	uint64_t count = 0;
	for (const auto &u : t.units) {
		if (u.index_id <= 1 &&
			(u.unit.first_iam.IsNull() || !store.LeftOut(static_cast<uint16_t>(u.unit.first_iam.file)))) {
			chains.emplace_back(&u.unit, ReadUnitChain(store, u.unit));
			count += UnitPagesBound(store, u.unit, chains.back().second);
		}
	}
	lists.Reserve(2 * count);
	std::vector<PagePointer> pages;
	pages.reserve(static_cast<size_t>(count));
	for (const auto &c : chains) {
		auto unit = UnitPages(store, *c.first, c.second);
		pages.insert(pages.end(), unit.begin(), unit.end());
	}
	std::sort(pages.begin(), pages.end(), PageLess);
	pages.erase(
		std::unique(pages.begin(), pages.end(),
					[](const PagePointer &x, const PagePointer &y) { return x.file == y.file && x.page == y.page; }),
		pages.end());
	lists.Settle(2 * count, pages.capacity());
	return pages;
}

//! Spec 089 D2, under recovery: whether a state's tail holds records of `table`'s base units, the pages they touch
//! (estimated) added to `t.known`. The newer state's redo writes those pages past W; the older state's recovery may
//! have rewritten them (a transaction open at its LastLSN undone there and committed later: its pages the full's
//! copies, which no differential over that full holds and no later record touches). Neither table's recovery is built
//! here.
void TailUnits(ClientContext &context, const ChangedTablesState &state, const OpenedCatalog &catalog,
			   const RecoveryInput *path, const CatalogTable &table, TableWork &t) {
	if (path) {
		for (uint64_t unit : BaseUnitsOf(table, true)) {
			RecoveryInput past;	 // the unit's records past the older state: those files' summaries alone
			for (size_t i = 0; i < path->files.size(); i++) {
				if (!(path->files[i].until <= state.watermark) && path->files[i].map->units.count(unit)) {
					past.summaries.push_back(path->summaries[i]);
				}
			}
			if (!past.summaries.empty()) {
				t.tail = true;
				t.known += past.ChangedPages(unit);
			}
		}
		return;
	}
	const LogMap &map = catalog.opened.backup->TailMap(context);
	const FuzzySummary &summary = StatementTail(context, catalog.opened);
	for (uint64_t unit : BaseUnitsOf(table, true)) {
		if (map.units.count(unit)) {
			t.tail = true;
			t.known += summary.ChangedPages(unit);
		}
	}
}

//! Spec 089 D2, under recovery: `t`'s recovery verdict in each state it is read in, as the scan gives it --
//! JudgeRecovery over its verdict alone (RecoveredTableOf with no pages): CoverageOf, then, for a table one recovery
//! does not cover, the copy's description against the final one (JudgeAsCopied; review of #811), unrecoverable in a
//! log version (#813) -- "recovered", "unrecoverable" (a unit not exact, D7, or a table read as copied the tail
//! described anew), "not_recovered" (a guarded unit the tail changed, an internal table) or "unknown" (accelerated
//! database recovery: which rows are an aborted transaction's is not known; MakeRows gives it too, spec 101 E11, to a
//! table whose changes may be in a file a state's backup leaves out), and why, by state.
void Judge(ClientContext &context, ChangedTablesState &state, TableWork &t) {
	std::string unrecoverable, not_recovered, unresolved;
	auto judge = [&](const OpenedCatalog &catalog, const std::shared_ptr<const RecoveredBackup> &stage,
					 CopiedModel &copy, const CatalogTable &table, const char *which) {
		RecoveryCoverage coverage;
		try {
			const auto own = StatementRecoveredTable(context, catalog.opened, stage, table, false);
			coverage = JudgeRecovery(*stage, own.get(), table, catalog.opened.backup->IsLogVersion(), copy);
		} catch (FileChangedError &) {
			throw;
		} catch (FormatError &e) {
			coverage.unrecoverable = e.what();
		}
		auto add = [which](std::string &into, const std::string &why) {
			if (!why.empty()) {
				into += (into.empty() ? "" : "; ") + std::string(which) + ": " + why;
			}
		};
		add(unrecoverable, coverage.unrecoverable);
		add(not_recovered, coverage.not_recovered);
		add(unresolved, catalog.recovered_unresolved);
	};
	if (t.new_table) {
		judge(*state.states.new_catalog, state.new_stage, state.new_copy, *t.new_table, "the newer state");
	}
	if (t.old_table && (!t.new_table || !t.reload)) {
		judge(*state.states.old_catalog, state.old_stage, state.old_copy, *t.old_table, "the older state");
	}
	if (!unrecoverable.empty()) {
		t.status = "unrecoverable";
		t.reason = std::move(unrecoverable);
	} else if (!not_recovered.empty()) {
		t.status = "not_recovered";
		t.reason = std::move(not_recovered);
	} else {
		t.status = StatusUnderDoubt("recovered", unresolved);
		if (!unresolved.empty()) {
			t.reason = "rows of aborted transactions (accelerated database recovery) may be read: " + unresolved;
		}
	}
	t.judged = true;
}

//! Whether `t` is listed whatever its candidate pages say (MakeRows' rule less the pages read): with events, or with
//! pages or tail records known.
bool ListedSoFar(const TableWork &t) {
	return !t.events.empty() || (t.new_table && (t.known > 0 || t.tail || t.cut || !t.unlisted.empty()));
}

//! Judge on a task, beside the other tasks' recoveries: one whose reservation memory_limit refuses is left to MakeRows,
//! which judges the tables left one at a time, as before the verdicts went to the tasks (review of #811).
void JudgeOnTask(ClientContext &context, ChangedTablesState &state, TableWork &t) {
	try {
		Judge(context, state, t);
	} catch (OutOfMemoryException &) {
		t.judged = false;
	}
}

//! The partitions of `t` the backup of its state leaves out, in words, or "".
std::string PartitionsNotHere(const CatalogTable &t, const char *which) {
	std::string numbers;
	for (const auto &p : t.partitions) {
		if (!p.left_out.empty()) {
			numbers += (numbers.empty() ? "" : ", ") + std::to_string(p.partition_number);
		}
	}
	if (numbers.empty()) {
		return "";
	}
	const std::string subject = t.partitions.size() == 1				 ? "its rows are"
								: numbers.find(',') == std::string::npos ? "partition " + numbers + " is"
																		 : "partitions " + numbers + " are";
	return subject + " not in the " + which + " state's backup";
}

//! What is known of `t` without reading a page, and the pages both states list that may have changed (its
//! candidates, reserved). A table whose page lists cannot be read is listed as changed, with why (read the maximum:
//! the other tables are listed).
void PrepareLists(ClientContext &context, ChangedTablesState &state, TableWork &t) {
	if (!t.new_table) {
		return;	 // dropped: its events say it
	}
	if (t.new_table->memory_optimized || (t.old_table && t.old_table->memory_optimized)) {
		// Spec 101 part 2: its changes are no page's -- left out where its logs and files say no row of it changed,
		// never for want of pages.
		const std::string why =
			"it is memory-optimized (its rows are in In-Memory OLTP's checkpoint files and log records)";
		if (t.reload || !t.old_table || !t.old_table->memory_optimized || !t.new_table->memory_optimized) {
			t.unlisted = why;
			return;
		}
		const OpenedCatalog &newer = *state.states.new_catalog, &older = *state.states.old_catalog;
		std::string unread = InMemoryUnread(context, newer.opened);
		if (unread.empty()) {
			unread = InMemoryUnread(context, older.opened);
		}
		if (!unread.empty()) {
			t.unlisted = why + ", " + unread;
			return;
		}
		try {
			if (InMemoryMayHaveChanged(context, FUNCTION, newer, *t.new_table, older, *t.old_table)) {
				t.unlisted = why;
			}
		} catch (FileChangedError &) {
			throw;
		} catch (FormatError &e) {
			t.unlisted = why + ": " + e.what();
		} catch (OutOfMemoryException &) {
			t.unlisted = why;  // its checkpoint and logs do not fit memory_limit: it may have changed
		}
		return;
	}
	const CatalogTable *old_table = t.reload ? nullptr : t.old_table;
	const std::string left_out = UnknownLeftOut(*state.new_store, *t.new_table, state.old_store, old_table);
	t.cut = !left_out.empty() || RowsMayCrossLeftOut(*state.new_store, *t.new_table, state.old_store, old_table,
													 RowsetsNotCompared(*t.new_table, old_table));
	if (t.cut) {
		t.not_here = PartitionsNotHere(*t.new_table, "newer");
		const std::string older = old_table ? PartitionsNotHere(*old_table, "older") : "";
		t.not_here += (t.not_here.empty() || older.empty() ? "" : "; ") + older;
	}
	if (!left_out.empty()) {
		t.unlisted = "some are, or may be, in " + left_out + ", which the backup leaves out";
		return;
	}
	ListBytes lists(state);
	std::vector<PagePointer> new_pages, old_pages;
	try {
		new_pages = TablePages(*state.new_store, *t.new_table, lists);
		if (t.old_table) {
			old_pages = TablePages(*state.old_store, *t.old_table, lists);
		}
	} catch (FileChangedError &) {
		throw;	// a file changed under the statement: no page of it is an answer
	} catch (FormatError &e) {
		t.unlisted = e.what();
		return;
	}
	if (t.reload || !t.old_table) {
		t.known = new_pages.size() + old_pages.size();	// the newer state's rows inserted, the older's deleted
		return;
	}
	const uint64_t bound = std::min(new_pages.size(), old_pages.size());
	lists.Reserve(bound);
	std::vector<PagePointer> both;
	both.reserve(static_cast<size_t>(bound));
	std::set_intersection(new_pages.begin(), new_pages.end(), old_pages.begin(), old_pages.end(),
						  std::back_inserter(both), PageLess);
	lists.Settle(bound, both.capacity());
	// A page one table lists and the other does not: allocated or freed between them (rows put on it, or taken off).
	t.known = (new_pages.size() - both.size()) + (old_pages.size() - both.size());
	if (state.recovery) {
		TailUnits(context, state, *state.states.new_catalog, state.new_path.get(), *t.new_table, t);
		if (state.old_tail_counts) {
			TailUnits(context, state, *state.states.old_catalog, state.old_path.get(), *t.old_table, t);
		}
	}
	if (state.states.written && state.states.written->units_known) {
		// Spec 090 chain mode (C3): the step's own written set in place of the LSN read (the lists' difference, which
		// a free that writes no data page makes, counted above).
		for (uint64_t unit : BaseUnitsOf(*t.new_table, true)) {
			auto w = state.states.written->by_unit.find(unit);
			t.known += w == state.states.written->by_unit.end() ? 0 : w->second.size();
		}
		return;
	}
	// The pages that may have changed: a differential's own when it lies over the older state's full (the rest are
	// the full's, unchanged) -- and under recovery one whose allocation either recovery set; every page otherwise.
	// Counted first, so the list is reserved at its size before it is made.
	const PageIndex &own = state.states.new_catalog->pages->index;
	const bool every = !state.states.same_full || ((state.new_store->Undone() || state.old_store->Undone()) &&
												   ChangedByOpen(context, *state.states.old_catalog, *t.old_table));
	auto may_change = [&](const PagePointer &p) {
		PageLocation location;
		return every || own.LocateOwn(p.file, p.page, location) ||
			   (state.recovery &&
				(AllocationRecovered(state.old_stage.get(), p) || AllocationRecovered(state.new_stage.get(), p)));
	};
	uint64_t count = 0;
	for (const auto &p : both) {
		count += may_change(p);
	}
	if (count == 0) {
		return;
	}
	// Held until its last unit is read (ReadChunk); units are read before another table is prepared (Work).
	Account(state, static_cast<int64_t>(count * sizeof(PagePointer)));
	t.candidate_bytes = count * sizeof(PagePointer);
	t.candidates.reserve(static_cast<size_t>(count));
	const uint64_t made = t.candidates.capacity() * sizeof(PagePointer);
	Account(state, static_cast<int64_t>(made) - static_cast<int64_t>(t.candidate_bytes));
	t.candidate_bytes = made;
	for (const auto &p : both) {
		if (may_change(p)) {
			t.candidates.push_back(p);
		}
	}
}

//! Phase one for table `index`: PrepareLists, the verdict of a table known to be listed (Judge), then its candidates
//! cut into units of work -- after the verdict, so the task that reads its last unit sees whether it was judged.
void Prepare(ClientContext &context, ChangedTablesState &state, size_t index) {
	TableWork &t = *state.tables[index];
	PrepareLists(context, state, t);
	if (state.recovery && ListedSoFar(t)) {
		JudgeOnTask(context, state, t);
	}
	if (t.candidates.empty()) {
		return;
	}
	t.pending.store((t.candidates.size() + CHUNK_PAGES - 1) / CHUNK_PAGES);
	std::lock_guard<std::mutex> guard(state.lock);
	for (size_t begin = 0; begin < t.candidates.size(); begin += CHUNK_PAGES) {
		Chunk c;
		c.table = index;
		c.begin = begin;
		c.end = std::min(t.candidates.size(), begin + CHUNK_PAGES);
		state.chunks.push_back(c);
	}
}

//! Page `p`'s state in `store`; a copy that does not read (a pending page, one that does not verify) is no answer.
bool FetchState(const PageStore &store, const PagePointer &p, Page &out, PageState &st) {
	try {
		st = store.Fetch(p.file, p.page, out);
		return true;
	} catch (FileChangedError &) {
		throw;	// a file changed under the statement: no page of it is an answer
	} catch (FormatError &) {
		return false;
	}
}

//! Whether candidate `p` changed between the states: written at or past W in the newer state, or live in one state
//! and not the other. A copy that cannot be read counts as changed (the change listing reads it and says why).
bool PageChanged(const ChangedTablesState &state, const PagePointer &p, Page &page) {
	PageState newer;
	if (!FetchState(*state.new_store, p, page, newer)) {
		return true;
	}
	if (newer == PageState::Present) {
		if (state.watermark <= page.header.lsn) {
			return true;
		}
		// Not written since; live in both unless a recovery set its allocation (a bulk load undone in one state).
		if (!state.recovery ||
			(!AllocationRecovered(state.old_stage.get(), p) && !AllocationRecovered(state.new_stage.get(), p))) {
			return false;
		}
	} else if (newer != PageState::NotLive) {
		return true;  // pending: its rows are in the tail only
	}
	PageState older;
	if (!FetchState(*state.old_store, p, page, older)) {
		return true;
	}
	return (newer == PageState::NotLive) != (older == PageState::NotLive);
}

//! Phase two: one unit of candidate pages, their headers read.
void ReadChunk(ClientContext &context, ChangedTablesState &state, const Chunk &c) {
	TableWork &t = *state.tables[c.table];
	Page page;
	uint64_t changed = 0;
	for (size_t i = c.begin; i < c.end; i++) {
		if ((i & 15) == 0 && context.IsInterrupted()) {
			throw InterruptException();
		}
		changed += PageChanged(state, t.candidates[i], page);
	}
	t.changed.fetch_add(changed);
	if (t.pending.fetch_sub(1) == 1) {
		std::vector<PagePointer>().swap(t.candidates);
		Account(state, -static_cast<int64_t>(t.candidate_bytes));
		// Its last unit: listed now only if a page changed, and judged here if Prepare did not.
		if (state.recovery && !t.judged && t.changed.load() > 0) {
			JudgeOnTask(context, state, t);
		}
	}
}

Value Text(const std::string &s) {
	return s.empty() ? Value(LogicalType::VARCHAR) : Value(s);
}

//! The rows, once every table is prepared and every unit read: a table with row changes or schema events, in name
//! order.
void MakeRows(ClientContext &context, ChangedTablesState &state) {
	std::vector<TableWork *> listed;
	for (const auto &t : state.tables) {
		const uint64_t pages = t->known + t->changed.load();
		const bool row_changes = t->new_table && (pages > 0 || t->tail || t->cut || !t->unlisted.empty());
		if (row_changes || !t->events.empty()) {
			listed.push_back(t.get());
		}
	}
	std::sort(listed.begin(), listed.end(), [](TableWork *a, TableWork *b) {
		return std::tie(a->schema_name, a->name, a->object_id) < std::tie(b->schema_name, b->name, b->object_id);
	});
	for (TableWork *t : listed) {
		const uint64_t pages = t->new_table ? t->known + t->changed.load() : 0;
		vector<Value> row;
		row.push_back(Value::INTEGER(t->object_id));
		row.push_back(Text(t->schema_name));
		row.push_back(Text(t->name));
		row.push_back(Text(t->type));
		row.push_back(Value::BOOLEAN(t->is_ms_shipped));
		row.push_back(Value::BOOLEAN(t->new_table && (pages > 0 || t->tail || t->cut || !t->unlisted.empty())));
		if (t->events.empty()) {
			row.push_back(Value(LogicalType::LIST(LogicalType::VARCHAR)));
		} else {
			vector<Value> events;
			for (const auto &e : t->events) {
				events.emplace_back(e);
			}
			row.push_back(Value::LIST(LogicalType::VARCHAR, std::move(events)));
		}
		row.push_back(t->unlisted.empty() ? Value::BIGINT(static_cast<int64_t>(pages)) : Value(LogicalType::BIGINT));
		Value status(LogicalType::VARCHAR), reason(LogicalType::VARCHAR);
		if (state.recovery) {
			if (!t->judged) {
				Judge(context, state, *t);	// one the tasks' memory left (JudgeOnTask), alone now
			}
			status = Value(t->cut && t->status == "recovered" ? "unknown" : t->status);
			if (!t->reason.empty()) {
				reason = Value(t->reason);
			}
		}
		if (!t->unlisted.empty()) {
			// Its pages unknown: listed as changed, est_pages NULL, why beside recovery's verdict.
			const std::string why = "its pages are not listed: " + t->unlisted;
			reason = Value(reason.IsNull() ? why : reason.ToString() + "; " + why);
		}
		if (!t->not_here.empty()) {
			reason = Value(reason.IsNull() ? t->not_here : reason.ToString() + "; " + t->not_here);
		}
		row.push_back(status);
		row.push_back(reason);
		state.rows.push_back(std::move(row));
	}
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
	const auto &data = input.bind_data->Cast<ChangedTablesBindData>();
	auto state = make_uniq<ChangedTablesState>();
	state->recovery = data.recovery;
	const std::vector<std::string> paths(data.paths.begin(), data.paths.end());
	try {
		state->states =
			OpenTwoStates(context, paths, std::vector<std::string>(data.diff.begin(), data.diff.end()), data.start,
						  data.end, FUNCTION, false, data.recovery, data.strict_layout, data.position,
						  data.diff_position, data.position_given, data.diff_position_given, data.validate_cache);
		if (state->states.same) {
			state->finished = true;	 // one state: no change
			return std::move(state);
		}
		TwoStates &states = state->states;
		if (data.recovery) {
			// Both states as RESTORE gives them (spec 089 D2): their final catalogs, their allocation, the older one's
			// W. Their copies' tables and models kept first, for a table one recovery does not cover (Judge): a model
			// of every table, so the whole one is not built again -- the state's own (OpenTwoStates opens files
			// unfiltered), or, for an attached backup's filtered one, the copy's whole model OpenTwoStates built
			// (old_whole / new_whole, before RecoverCatalog; review of #840).
			const auto keep = [](CopiedModel &copy, const OpenedCatalog &catalog,
								 const std::shared_ptr<const CatalogModel> &whole) {
				const bool filtered = catalog.FilteredByAttach();
				copy.Set(catalog.pages->store.get(), catalog.tables, filtered && whole ? whole : catalog.model,
						 !filtered || whole);
			};
			keep(state->old_copy, *states.old_catalog, states.old_whole);
			keep(state->new_copy, *states.new_catalog, states.new_whole);
			state->old_stage = RecoverCatalog(context, *states.old_catalog, FUNCTION);
			state->new_stage = RecoverCatalog(context, *states.new_catalog, FUNCTION);
			states.old_whole = state->old_stage->model;
			states.new_whole = state->new_stage->model;
			state->watermark = state->old_stage->watermark;
			states.old_watermark = state->watermark;  // ReadLoggedTruncates' bound for a log version (spec 090 C3)
			FindStepWritten(context, states,
							state->watermark);	// spec 090 C3: a step with a log version, or across fulls
			const Lsn &old_last = states.old_catalog->opened.backup->Headers().Set().last_lsn;
			state->old_tail_counts = states.same_full || !(old_last <= state->watermark);
			if (!states.written || !states.written->units_known) {
				const auto path_of = [&](const OpenedCatalog &catalog) {
					const auto &backup = *catalog.opened.backup;
					if (!backup.IsLogVersion()) {
						return std::unique_ptr<RecoveryInput>();
					}
					BindFiles bound(catalog.Binding());
					return std::unique_ptr<RecoveryInput>(new RecoveryInput(backup.RecoveryInputOf(context)));
				};
				state->old_path = path_of(*states.old_catalog);
				state->new_path = path_of(*states.new_catalog);
			}
			state->old_store = state->old_stage->store.get();
			state->new_store = state->new_stage->store.get();
		} else {
			state->watermark = states.old_watermark;
			state->old_store = states.old_catalog->pages->store.get();
			state->new_store = states.new_catalog->pages->store.get();
		}
		const ViewDefinition none = [](bool, const CatalogView &) { return std::string(); };
		// Spec 089 PR 1b: the states' indexes, so a key change is one of a table's events (table_key_changed): through
		// the stores and tables the models were read through (RecoverCatalog's under recovery). None across a history
		// break, where every table reloads.
		IndexCatalog old_indexes, new_indexes;
		if (!states.history_break) {
			old_indexes = ReadStateIndexes(*states.old_catalog, *state->old_store, *states.old_catalog->tables,
										   "the older state's");
			new_indexes = ReadStateIndexes(*states.new_catalog, *state->new_store, *states.new_catalog->tables,
										   "the newer state's");
		}
		// Spec 089 PR 1c (review of #823): the TRUNCATEs the logs between the states hold -- read only when a rowset
		// could hide one (#826).
		std::shared_ptr<const LoggedTruncates> truncates;
		if (!states.same && !states.history_break) {
			std::string asking;
			truncates = StepNeedsLoggedTruncates(states, states.written.get(), state->old_stage.get(),
												 state->new_stage.get(), *state->new_store, states.old_catalog->Model(),
												 states.new_catalog->Model(), asking)
							? ReadLoggedTruncates(context, states, FUNCTION, asking)
							: NoLoggedTruncates(context, FUNCTION);
		}
		FindTables(*state, CompareCatalogs(states.old_catalog->Model(), states.new_catalog->Model(),
										   states.history_break, none, states.old_whole.get(), states.new_whole.get(),
										   states.history_break ? nullptr : &old_indexes,
										   states.history_break ? nullptr : &new_indexes,
										   data.has_keys ? &data.keys : nullptr, truncates.get()));
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", FUNCTION, e.what());
	}
	state->memory = make_uniq<ReservedBytes>(BufferManager::GetBufferManager(context),
											 std::string(FUNCTION) + ": the pages to read");
	state->max_threads = std::max<idx_t>(1, context.db->NumberOfThreads());
	return std::move(state);
}

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &,
											  GlobalTableFunctionState *) {
	return make_uniq<ChangedTablesLocal>();
}

//! A task's share of the work: tables to prepare, then units of pages, until none is left; the last task to leave
//! makes the rows.
void Work(ClientContext &context, ChangedTablesState &state, ChangedTablesLocal &local) {
	try {
		BindFiles bound_new(state.states.new_catalog->Binding());
		BindFiles bound_old(state.states.old_catalog->Binding());
		while (true) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			// Units of pages before another table: the candidate lists held are those of the tables in hand, not of
			// every table at once.
			Chunk c;
			bool have = false;
			{
				std::lock_guard<std::mutex> guard(state.lock);
				if (state.next_chunk < state.chunks.size()) {
					c = state.chunks[state.next_chunk++];
					have = true;
				}
			}
			if (have) {
				ReadChunk(context, state, c);
				continue;
			}
			const size_t t = state.next_table.fetch_add(1);
			if (t >= state.tables.size()) {
				break;
			}
			Prepare(context, state, t);
		}
		local.done = true;
		// Every table is claimed and no unit is left to claim: a task still preparing one reads its own units. The last
		// task to leave finds every one done.
		if (state.active.fetch_sub(1) == 1 && !state.finished.exchange(true)) {
			local.returns = true;
			MakeRows(context, state);
		}
	} catch (FormatError &e) {
		throw InvalidInputException("%s: %s", FUNCTION, e.what());
	}
}

void Execute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ChangedTablesState>();
	auto &local = input.local_state->Cast<ChangedTablesLocal>();
	if (!local.entered) {
		local.entered = true;
		if (state.finished) {
			local.done = true;	// one state, or the work was done before this task came
		} else {
			state.active.fetch_add(1);
		}
	}
	if (!local.done) {
		Work(context, state, local);
	}
	idx_t count = 0;
	if (local.returns) {
		while (local.next_row < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
			const auto &row = state.rows[local.next_row++];
			for (idx_t c = 0; c < row.size(); c++) {
				output.data[c].SetValue(count, row[c]);
			}
			count++;
		}
	}
	output.SetChildCardinality(count);
}

}  // namespace

void RegisterBackupChangedTablesFunction(ExtensionLoader &loader) {
	TableFunctionSet set(FUNCTION);
	const vector<LogicalType> arguments{LogicalType(LogicalType::VARCHAR), LogicalType::LIST(LogicalType::VARCHAR)};
	for (const auto &argument : arguments) {
		TableFunction f(FUNCTION, {argument}, Execute, Bind, Init, InitLocal);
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
		 "The tables with any change between two states of a SQL Server backup history, one row each: its object id, "
		 "schema, name, type and is_ms_shipped; row_changes, whether some page of it was written between them (or "
		 "allocated or freed); schema_events, its mssql_backup_schema_changes events; est_pages, about how many pages "
		 "it differs by (a reload's both states'; NULL when its pages could not be listed, why in reason); and under "
		 "recovery := true (else an attached backup's ATTACH "
		 "option) status and reason, recovery's verdict on it in each state (recovered, unrecoverable, "
		 "not_recovered). A table with neither row changes nor events is not listed. The states, and keys := (the key "
		 "an importer holds, for table_key_changed), as mssql_backup_schema_changes takes them.",
		 {"FROM mssql_backup_changed_tables('bk', start_version := 41, end_version := 42, recovery := true) WHERE "
		  "NOT is_ms_shipped",
		  "FROM mssql_backup_changed_tables('/backups/sales_full.bak', diff := '/backups/sales_diff.bak')"},
		 {"backup"}});
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
