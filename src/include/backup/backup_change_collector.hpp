//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_change_collector.hpp
//
// Spec 085 task 24d (PR 4c-3, DQ-47): what mssql_backup_table_changes (backup_table_changes_function.cpp)
// and its collector (backup_change_collector.cpp) share -- the call's bind data, a row to return, a
// state's side, the memory the pairing holds, and the collector's interface. Internal. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_changes_function.hpp"
#include "backup/backup_hash.hpp"
#include "backup/backup_in_memory_step.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_scan_internal.hpp"
#include "backup/backup_schema_changes.hpp"
#include "backup/backup_versions.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

constexpr const char *CHANGES_FUNCTION = "mssql_backup_table_changes";

enum class ChangeKind : uint8_t { Insert, Delete, Preimage, Postimage };

//! Spec 089 PR 1c (D3): why a row is removed, when its rowset is read whole -- a TRUNCATE emptied it, or a SWITCH OUT
//! took it to another table (_mssql_cause); none for every other row.
enum class ChangeCause : uint8_t { None, Truncate, SwitchOut };

//! Which rows a call returns: every change, the rows an importer inserts (inserts and postimages), or
//! those it deletes (deletes and preimages).
enum class ChangeListing : uint8_t { All, Insertions, Deletions };

//! A row to return: its state (the older or the newer), partition (of that state's table), place, and
//! what it is. Spec 089 PR 1d: a clustered columnstore's compressed tuple is no page's -- `page.file` is
//! COMPRESSED_FILE, `partition` the collector's rowgroup job (CompressedJob), `page.page` its rowgroup's id and `slot`
//! its tuple, or WHOLE_JOB for every tuple the job names (returned as its rowgroup is read, none listed). A
//! memory-optimized table's row (spec 101 part 2) is no page's either: `page.file` is IN_MEMORY_FILE, `partition` the
//! step's job (InMemoryStep::Jobs) and `slot` its place among the job's rows, or WHOLE_JOB for every one.
struct ChangeItem {
	static constexpr uint16_t COMPRESSED_FILE = 0xFFFF;
	static constexpr uint16_t IN_MEMORY_FILE = 0xFFFE;
	static constexpr uint32_t WHOLE_JOB = 0xFFFFFFFFu;
	bool old_side = false;
	size_t partition = 0;
	PagePointer page;
	uint32_t slot = 0;
	ChangeKind kind = ChangeKind::Insert;
	//! Its page's place among the collection's pages (ChangeCollector's work list, in page order): where a row
	//! that moved is returned from once paired (PlacedChanges).
	uint64_t work = 0;
	ChangeCause cause = ChangeCause::None;
	//! Spec 089 PR 1c: the postimage of a move (rid_moves := true, a row paired by its values with one of another
	//! _mssql_rid): that row's _mssql_rid (_mssql_old_rid); empty for every other row.
	std::string old_rid;

	bool Compressed() const {
		return page.file == COMPRESSED_FILE;
	}
	bool InMemory() const {
		return page.file == IN_MEMORY_FILE;
	}
};

//! Spec 089 PR 1d: a clustered columnstore state's columnstore, as its scan reads it (StatementColumnstore: the copy's,
//! or the recovered stage's), its rowgroups, segments and dictionaries by partition.
struct ColumnstoreSide {
	std::shared_ptr<const columnstore::ColumnstoreMetadata> metadata;
	columnstore::ColumnstoreIndex index;
	//! By index partition: its delete bitmap's in-row unit, layout (two int columns, (rowgroup, tuple)) and pages; no
	//! unit for a partition with no bitmap.
	struct Bitmap {
		const SysAllocUnit *unit = nullptr;
		RowsetLayout layout;
		std::shared_ptr<const std::vector<PagePointer>> pages;
	};
	std::vector<Bitmap> bitmaps;
};

//! One state's side of the comparison: the table, read as the scan reads it (BuildPartition, RowId). A clustered
//! columnstore's cursors are its delta stores' (BuildDeltaCursor), its compressed rowgroups `columnstore`'s.
struct ChangeSide {
	ScanBindData data;
	std::vector<PartitionCursor>
		cursors;  // a rowstore's by partition index of data.entry; a columnstore's delta stores
	std::shared_ptr<const ColumnstoreSide> columnstore;
	//! A memory-optimized table's step between the two states, the newer side's alone (OpenInMemoryStep).
	std::shared_ptr<const InMemoryStep> in_memory;
};

struct TableChangesBindData : public TableFunctionData {
	vector<std::string> paths, diff;
	std::string schema, table;
	Value start, end;
	int8_t strict_layout = -1;				   // spec 097 D2: strict_layout := as given
	int8_t validate_cache = -1;				   // spec 090 C3 PR 3b: validate_external_file_cache :=
	uint32_t position = 1, diff_position = 1;  // spec 101 D1 / D3: position := / diff_position := as given
	bool position_given = false, diff_position_given = false;
	std::string fuzzy;	// D11: fuzzy := as given, else the ATTACH's option; "" = the setting
	TypeForms forms;	// spec 093 T8: geometry_as := as given, else the ATTACH's option
	//! Spec 089 D2: `recovery :=` as given, else the ATTACH's option: both states as RESTORE ... WITH RECOVERY leaves
	//! them, compared past the older one's W; their catalog stages (OpenedBackup::Recovered), read at bind.
	bool recovery = false;
	std::shared_ptr<const RecoveredBackup> old_stage, new_stage;
	//! Spec 089 PR 1c: `rid_moves :=` -- the changed rows paired by their values first, then by _mssql_rid.
	bool rid_moves = false;
	ChangeListing listing = ChangeListing::All;
	const char *function = CHANGES_FUNCTION;  // ChangesFunction(listing)
	TwoStates states;
	const CatalogTable *new_table = nullptr;  // in states.new_catalog's model
	const CatalogTable *old_table = nullptr;  // in states.old_catalog's; none: created (or a reload)
	bool all_inserts = false;				  // created, or to reload: its whole content inserted
	ScanColumns columns;					  // the newer state's
	std::vector<int32_t> old_staged;		  // the newer state's columns the older state has, in order
	std::vector<idx_t> old_outputs;			  // their places among `columns`

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<TableChangesBindData>();
		copy->paths = paths;
		copy->diff = diff;
		copy->schema = schema;
		copy->table = table;
		copy->start = start;
		copy->end = end;
		copy->strict_layout = strict_layout;
		copy->validate_cache = validate_cache;
		copy->position = position;
		copy->diff_position = diff_position;
		copy->position_given = position_given;
		copy->diff_position_given = diff_position_given;
		copy->fuzzy = fuzzy;
		copy->forms = forms;
		copy->recovery = recovery;
		copy->old_stage = old_stage;
		copy->new_stage = new_stage;
		copy->rid_moves = rid_moves;
		copy->listing = listing;
		copy->function = function;
		copy->states = states;
		copy->new_table = new_table;
		copy->old_table = old_table;
		copy->all_inserts = all_inserts;
		copy->columns = columns;
		copy->old_staged = old_staged;
		copy->old_outputs = old_outputs;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other_p) const override {
		const auto &other = other_p.Cast<TableChangesBindData>();
		auto same = [](const Value &a, const Value &b) {
			return a.IsNull() == b.IsNull() && (a.IsNull() || (a.type() == b.type() && a == b));
		};
		return paths == other.paths && diff == other.diff && schema == other.schema && table == other.table &&
			   same(start, other.start) && same(end, other.end) && strict_layout == other.strict_layout &&
			   validate_cache == other.validate_cache && position == other.position &&
			   diff_position == other.diff_position && fuzzy == other.fuzzy && forms == other.forms &&
			   recovery == other.recovery && rid_moves == other.rid_moves && listing == other.listing;
	}
	//! Every EXECUTE binds again: the files are read at bind.
	bool SupportStatementCache() const override {
		return false;
	}
};

//! What the pairing holds outside DuckDB's buffers (one partition of the rows left unpaired, and its map),
//! reserved in steps of STEP (DuckDB's memory_limit) and given back when the call ends; past what DuckDB
//! can give, refused by name.
class CollectMemory {
public:
	static constexpr uint64_t STEP = 4ull << 20;

	CollectMemory(BufferManager &buffers, std::string what) : buffers_(buffers), what_(std::move(what)) {}
	~CollectMemory() {
		if (reserved_ > 0) {
			buffers_.FreeReservedMemory(reserved_);
		}
	}
	CollectMemory(const CollectMemory &) = delete;
	CollectMemory &operator=(const CollectMemory &) = delete;

	void Add(uint64_t bytes) {
		if (bytes == 0) {
			return;
		}
		std::lock_guard<std::mutex> guard(lock_);
		used_ += bytes;
		while (used_ > reserved_) {
			try {
				buffers_.ReserveMemory(STEP);
			} catch (OutOfMemoryException &e) {
				throw OutOfMemoryException(
					"%s: the row changes held to pair them (%s) pass what DuckDB's memory_limit "
					"leaves: %s",
					what_, StringUtil::BytesToHumanReadableString(used_), ErrorData(e).RawMessage());
			}
			reserved_ += STEP;
		}
	}
	void Release(uint64_t bytes) {
		std::lock_guard<std::mutex> guard(lock_);
		used_ -= std::min(used_, bytes);
	}

private:
	BufferManager &buffers_;
	std::string what_;
	std::mutex lock_;
	uint64_t used_ = 0;
	uint64_t reserved_ = 0;
};

//! What one holder has of it, changed as it grows and given back with it.
class CollectMemoryHold {
public:
	explicit CollectMemoryHold(CollectMemory &memory) : memory_(memory) {}
	~CollectMemoryHold() {
		memory_.Release(bytes_);
	}
	CollectMemoryHold(const CollectMemoryHold &) = delete;
	CollectMemoryHold &operator=(const CollectMemoryHold &) = delete;
	void Hold(uint64_t bytes) {
		memory_.Release(bytes_);
		bytes_ = 0;
		memory_.Add(bytes);
		bytes_ = bytes;
	}

private:
	CollectMemory &memory_;
	uint64_t bytes_ = 0;
};

//! One state's side of a table, read as the scan reads it: its partitions' cursors. Spec 089 D2: with `stage`, the
//! table recovered (its pages read through `table`'s store, or the stage's when recovery plans none of its units and
//! none keeps it from being recovered), as a recovered scan reads it. Spec 089 PR 1d: a clustered columnstore's delta
//! stores (OPEN and CLOSED rowgroups) its cursors, its columnstore read as the scan reads it. Spec 101 E11: a partition
//! of `left_out` (by rowset: one either state's backup leaves out, RowsetsNotCompared) is read on neither side.
ChangeSide MakeSide(ClientContext &context, const std::shared_ptr<OpenedCatalog> &catalog, const CatalogTable &entry,
					const std::shared_ptr<const RecoveredBackup> &stage = nullptr,
					const std::shared_ptr<const RecoveredTable> &table = nullptr,
					const std::set<uint64_t> &left_out = std::set<uint64_t>());

//! Spec 101 E11: the rowsets of the table's partitions either state's backup leaves out (`old_table` null: the newer's
//! alone). With one, every rowset only one state has is among them too: a rebuilt partition's rows are in another
//! rowset, and a MERGE or a SPLIT moves rows between a partition left out and one that is here, whose rows would read
//! as deleted or inserted.
std::set<uint64_t> RowsetsNotCompared(const CatalogTable &new_table, const CatalogTable *old_table);

//! Spec 101 E11: whether a row may have moved between the partitions compared and those `left_out` (RowsetsNotCompared)
//! -- an UPDATE of its partitioning column, say --, so that it reads as deleted or inserted though it exists. Not when
//! both states leave each of them out in a filegroup read-only since one LSN: they hold the same rows in both.
bool RowsMayCrossLeftOut(const PageStore &new_store, const CatalogTable &new_table, const PageStore *old_store,
						 const CatalogTable *old_table, const std::set<uint64_t> &left_out);

//! Spec 101 E11: a file a state's backup leaves out where pages of the table's base units are, or may be, and may
//! differ between the states, in words, or "": a file both leave out, read-only since one LSN in both, holds the same
//! pages.
std::string UnknownLeftOut(const PageStore &new_store, const CatalogTable &new_table, const PageStore *old_store,
						   const CatalogTable *old_table);

//! Spec 089 PR 1d: the delta stores (OPEN and CLOSED rowgroups) of clustered columnstore `side`'s table as its cursors,
//! and its columnstore -- rowgroups, segments, dictionaries, delete bitmaps -- as its scan reads them; the partitions
//! of `left_out` (MakeSide) are none of it.
void AddColumnstoreSide(ClientContext &context, ChangeSide &side, const std::set<uint64_t> &left_out);

//! Spec 089 PR 1d: a compressed rowgroup's tuples that changed between the states -- those listed, or every one but
//! those listed (`except`: a rowgroup one state alone has, its bitmap's tuples the listed) -- deleted from the older
//! state's rowgroup or inserted from the newer's.
struct CompressedJob {
	bool old_side = false;
	size_t index_partition = 0;	 // in that side's ColumnstoreSide::index.partitions
	size_t rowgroup = 0;		 // in that partition's rowgroups
	uint64_t columnstore = 0;	 // its columnstore rowset (088 D3's _mssql_rid)
	int32_t rowgroup_id = 0;
	int64_t rows = 0;  // its rows (syscsrowgroups)
	bool except = false;
	//! Read whole and paired with no row (spec 089 PR 1c: a rowset a TRUNCATE emptied or a SWITCH OUT took, either
	//! state's rows).
	bool whole = false;
	ChangeKind kind = ChangeKind::Insert;
	ChangeCause cause = ChangeCause::None;
	//! Its listed tuples, ascending: `count` rows of that side's list from `first_row`.
	idx_t first_row = 0, count = 0;
	//! The tuples it names: its rowgroup's rows less the listed, or the listed.
	uint64_t Tuples() const {
		const uint64_t all = static_cast<uint64_t>(std::max<int64_t>(0, rows));
		return except ? all - std::min<uint64_t>(all, count) : count;
	}
};

//! Spec 089 PR 1d: a clustered columnstore's compressed changes between two states (088 D7: a rowgroup's rows never
//! change; its bitmap's entries do, and rowgroups appear and go), as jobs a rowgroup each. Built from both states'
//! delete bitmaps, read whole -- their pages read side by side on DuckDB's ASYNC pool, their entries through DuckDB's
//! Sort (external past the operator budget) by (columnstore rowset, rowgroup, tuple, state) -- and their rowgroups; the
//! listed tuples kept in a buffer-managed collection a side (evicted past memory_limit), not in memory.
class CompressedChanges {
public:
	//! `whole`: the rowsets read whole (spec 089 PR 1c: a TRUNCATE's, a SWITCH OUT's), their rowgroups' live tuples
	//! all deleted (with the cause) or inserted, whatever the other state holds under their ids.
	CompressedChanges(ClientContext &context, const ChangeSide &now, const ChangeSide *before,
					  const WholeRowsets &whole);
	~CompressedChanges();
	const std::vector<CompressedJob> &Jobs() const {
		return jobs_;
	}
	//! A job's listed tuples, read in order a chunk of the list at a time.
	class ListCursor {
	public:
		ListCursor(const CompressedChanges &changes, const CompressedJob &job);
		//! The next listed tuple; false past the last.
		bool Next(uint32_t &tuple);

	private:
		const ColumnDataCollection &list_;
		idx_t next_, end_;
		idx_t loaded_ = DConstants::INVALID_INDEX;
		DataChunk chunk_;
	};
	//! The bitmaps' entries read (both states'), for the tests.
	uint64_t entries = 0;

private:
	std::vector<CompressedJob> jobs_;
	unique_ptr<ColumnDataCollection> lists_[2];	 // the older side's jobs' listed tuples, the newer's
};

//! Spec 101 part 2 step B-3: a memory-optimized table's step between the states `data` compares, its rows read in the
//! listing's columns (`columns`, `old_staged`). What it holds is reserved with DuckDB while it lives.
std::shared_ptr<const InMemoryStep> OpenInMemoryStep(ClientContext &context, const TableChangesBindData &data);

//! Whether a memory-optimized table's rows may have changed between two states, no row read: false only where they have
//! not (no log record of it between them over one checkpoint, no file of its rows).
bool InMemoryMayHaveChanged(ClientContext &context, const char *function, const OpenedCatalog &newer,
							const CatalogTable &new_table, const OpenedCatalog &older, const CatalogTable &old_table);

//! Spec 089 PR 1d: a clustered columnstore's changed rows digested by their values as DuckDB holds them, whatever
//! stores them (a delta-store record, a compressed tuple): the newer state's stored columns, by column id, the older
//! state's values cast to the newer state's types -- a column added in the step NULL in its rows (review of 1d: an
//! update of an added column is a change; a moved row whose added column holds a default other than NULL reads as an
//! update to the same values, which an applier applies as none) --, put in DuckDB's sort-key form and hashed
//! (BytesHash), so the tuple mover's row is one digest in its delta store and in the rowgroup it went to. With `key`
//! (D4's pick, the same columns in both states), the key's values digested apart, which the rows pair by. A
//! memory-optimized table's rows the same way, over the columns the listing reads (spec 101 part 2).
class ColumnstoreDigests {
public:
	ColumnstoreDigests(const TableChangesBindData &data, const std::vector<int32_t> &key, bool sha256);
	//! The column ids a side's rows are staged or read with for a digest, in its order: the newer state's, and the
	//! older state's (those of them it has).
	const std::vector<int32_t> &Columns(bool old_side) const {
		return old_side ? older_columns_ : columns_;
	}
	bool Keyed() const {
		return !key_.empty();
	}
	//! A task's buffers.
	struct Scratch;
	std::shared_ptr<Scratch> NewScratch(ClientContext &context) const;
	//! The digests of `values`' first `count` rows (a side's Columns(old_side), in that side's types): `full` each
	//! row's, and when Keyed() `key` each row's key's (its 16 bytes); into `common`, when given, each row's over the
	//! columns both states have.
	void Of(ClientContext &context, Scratch &scratch, bool old_side, DataChunk &values, idx_t count,
			std::vector<Digest> &full, std::vector<std::string> &key, std::vector<Digest> *common = nullptr) const;
	//! The newer state has a column the older has not.
	bool Added() const {
		return older_columns_.size() < columns_.size();
	}

private:
	std::vector<int32_t> columns_;		  // the newer state's
	std::vector<int32_t> older_columns_;  // those the older state has, in order
	std::vector<idx_t> older_at_;		  // by place in columns_: its place in older_columns_, or INVALID_INDEX
	std::vector<idx_t> key_;			  // places in columns_
	vector<LogicalType> newer_types_, older_types_;
	bool sha256_;
};

//! A task's buffers, reused unit to unit (backup_change_collector.cpp).
struct CollectTask;

//! The row changes of a table between two states, collected over units of its pages by DuckDB's tasks:
//! each unit's changes returned by the task that collected it, the rows left unpaired paired at the end
//! (backup_change_collector.cpp).
class ChangeCollector {
public:
	//! `whole`: spec 089 PR 1c (D3), the rowsets read whole (WholeRowsetsOf), by rowset id. `written`: spec 090 C3, the
	//! pages the step between the states wrote when the pair knows them (StepWritten), else null.
	ChangeCollector(ClientContext &context, const TableChangesBindData &data, const ChangeSide &now,
					const ChangeSide *before, const WholeRowsets &whole, CollectMemory &memory, bool sha256,
					std::shared_ptr<const WrittenPages> written = nullptr);
	~ChangeCollector();
	ChangeCollector(const ChangeCollector &) = delete;
	ChangeCollector &operator=(const ChangeCollector &) = delete;

	//! The units of 64 pages the work is cut into.
	size_t Units() const;
	//! A task's buffers.
	std::shared_ptr<CollectTask> NewTask() const;
	//! Unit `unit`'s changes into `items`, the rows it leaves unpaired kept by `task`.
	void CollectUnit(CollectTask &task, size_t unit, std::vector<ChangeItem> &items);
	//! A unit's rows left unpaired, put with the task's others.
	void HandIn(CollectTask &task);
	//! A task about to claim units.
	void Enter();
	//! The partitions the rows left unpaired are kept in (each task adds to every one).
	idx_t LonePartitions() const;
	//! A task that found no unit left: true for the one that pairs what every unit left.
	bool Leave(CollectTask &task);
	//! Every row left unpaired paired, into partitions by place (the pairing's task, once).
	void PlaceAll(ClientContext &context);
	//! The next list of the paired rows, held (`bytes`) until ReleaseItems; false when none is left.
	bool TakePlaced(ClientContext &context, std::vector<ChangeItem> &items, uint64_t &bytes);
	void ReleaseItems(uint64_t bytes);
	//! Spec 089 PR 1d: a clustered columnstore's compressed changes (the jobs a compressed item's `partition` names);
	//! none for a rowstore.
	const CompressedChanges *Compressed() const;
	//! Told a column of a memory-optimized table with a value that cannot be given in its type (StageInMemoryRows), by
	//! any task. Before any task runs.
	void SayUnread(std::function<void(const std::string &)> say);
	//! The chunk allowance of each side's stager (the newer state's, the older's; sized over the columns it stages;
	//! 0: a vector of its widest rows fits): its compressed rowgroups' readers cut a chunk by their encoding-5 values
	//! at half of it, as the scan's (review of spec 089 PR 1d). Before any task runs.
	void LimitReaders(uint64_t new_allowance, uint64_t old_allowance);

private:
	class Impl;
	std::unique_ptr<Impl> impl_;
};

//! Accelerated database recovery: a rowset's page as its state has it, in place of the page as it lies -- each row in
//! the version the state has (no row where it has none), without version tags --, so that two states of a page compare
//! as any other database's: a version the server cleaned is no change, a row whose transaction committed since is one.
//! A page whose rows no longer fit 8 KB is laid out in 64 KB (Page::bytes), which not every page reader takes.
//! True always; nothing done where the state undoes no transaction and the page holds no copy a moved row has left
//! (VersionResolver::Left), which is no row either. `store` is what the page was read from, `versions` the
//! caller's, kept from a page to the next (the pages it reads beside them), `compression` is its
//! layout's. A version not found, or a page its rows no longer fit, is a FormatError naming `what`: a change listed
//! from the row as it lies would be a change no transaction made.
bool PutInState(const PageStore &store, PageVersions &versions, Page &page, int compression, const std::string &what);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
