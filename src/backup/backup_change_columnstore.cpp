//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_change_columnstore.cpp
//
// Spec 089 PR 1d: a clustered columnstore's row changes between two states -- its side (its delta stores as rowstore
// cursors, its compressed rowgroups and delete bitmaps) and its compressed changes (CompressedChanges: a job a
// rowgroup, built from both states' bitmaps through DuckDB's Sort). [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_change_collector.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_hash.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_scan_internal.hpp"
#include "backup/backup_system_tables.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/physical_operator_states.hpp"
#include "duckdb/function/create_sort_key.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/callback_async_task.hpp"
#include "duckdb/parallel/interrupt.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

#include <algorithm>
#include <exception>
#include <map>
#include <mutex>
#include <set>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

using columnstore::RowgroupState;

//! A bitmap entry as sorted: (columnstore rowset, rowgroup, tuple, of the newer state).
vector<LogicalType> EntryTypes() {
	return {LogicalType::UBIGINT, LogicalType::INTEGER, LogicalType::UINTEGER, LogicalType::BOOLEAN};
}

//! The bitmaps' entries through DuckDB's Sort: sunk by the tasks that read the pages (a local state each), read back
//! once in (rowset, rowgroup, tuple, state) order -- external past the operator budget, its runs in the buffer
//! manager's blocks.
class EntrySort {
public:
	explicit EntrySort(ClientContext &context) : context_(context) {
		vector<BoundOrderByNode> orders;
		const auto types = EntryTypes();
		for (idx_t c = 0; c < types.size(); c++) {
			orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
								make_uniq<BoundReferenceExpression>(types[c], c));
		}
		sort_ = make_uniq<Sort>(context, orders, types, vector<idx_t>());
		sink_ = sort_->GetGlobalSinkState(context);
	}

	//! A task's sink: its own thread and local state.
	class Sink {
	public:
		explicit Sink(EntrySort &sort)
			: sort_(sort), thread_(sort.context_), execution_(sort.context_, thread_, nullptr) {
			local_ = sort.sort_->GetLocalSinkState(execution_);
			chunk_.Initialize(Allocator::Get(sort.context_), EntryTypes());
		}
		void Add(uint64_t rowset, int32_t rowgroup, uint32_t tuple, bool newer) {
			const idx_t k = chunk_.size();
			FlatVector::GetDataMutable<uint64_t>(chunk_.data[0])[k] = rowset;
			FlatVector::GetDataMutable<int32_t>(chunk_.data[1])[k] = rowgroup;
			FlatVector::GetDataMutable<uint32_t>(chunk_.data[2])[k] = tuple;
			FlatVector::GetDataMutable<bool>(chunk_.data[3])[k] = newer;
			chunk_.SetChildCardinality(k + 1);
			if (chunk_.size() == STANDARD_VECTOR_SIZE) {
				Flush();
			}
		}
		//! What it holds, into the sort's global state.
		void Finish() {
			Flush();
			InterruptState interrupt;
			OperatorSinkCombineInput combine{*sort_.sink_, *local_, interrupt};
			std::lock_guard<std::mutex> guard(sort_.lock_);
			sort_.sort_->Combine(execution_, combine);
		}
		uint64_t added = 0;

	private:
		void Flush() {
			if (chunk_.size() == 0) {
				return;
			}
			InterruptState interrupt;
			OperatorSinkInput input{*sort_.sink_, *local_, interrupt};
			sort_.sort_->Sink(execution_, chunk_, input);
			added += chunk_.size();
			std::lock_guard<std::mutex> guard(sort_.lock_);
			sort_.sunk_ += chunk_.size();
			chunk_.Reset();
		}

		EntrySort &sort_;
		ThreadContext thread_;
		ExecutionContext execution_;
		unique_ptr<LocalSinkState> local_;
		DataChunk chunk_;
	};

	//! Every task's sink finished: sorted, to be read (Next).
	void Finish() {
		if (sunk_ == 0) {
			return;
		}
		ThreadContext thread(context_);
		ExecutionContext execution(context_, thread, nullptr);
		InterruptState interrupt;
		OperatorSinkFinalizeInput finalize{*sink_, interrupt};
		if (context_.IsInterrupted()) {
			throw InterruptException();
		}
		sort_->Finalize(context_, finalize);
		source_ = sort_->GetGlobalSourceState(context_, *sink_);
		thread_ = make_uniq<ThreadContext>(context_);
		execution_ = make_uniq<ExecutionContext>(context_, *thread_, nullptr);
		local_source_ = sort_->GetLocalSourceState(*execution_, *source_);
		chunk_.Initialize(Allocator::Get(context_), EntryTypes());
	}

	struct Entry {
		uint64_t rowset = 0;
		int32_t rowgroup = 0;
		uint32_t tuple = 0;
		bool newer = false;
	};

	//! The next entry in order; false after the last.
	bool Next(Entry &out) {
		while (read_ >= chunk_.size()) {
			if (!source_ || finished_) {
				return false;
			}
			chunk_.Reset();
			read_ = 0;
			if (context_.IsInterrupted()) {
				throw InterruptException();
			}
			InterruptState interrupt;
			OperatorSourceInput input{*source_, *local_source_, interrupt};
			const SourceResultType result = sort_->GetData(*execution_, chunk_, input);
			if (result == SourceResultType::BLOCKED) {
				throw InternalException("mssql backup: the sort of a columnstore's delete bitmaps blocked");
			}
			finished_ = result == SourceResultType::FINISHED;
		}
		const idx_t k = read_++;
		out.rowset = FlatVector::GetData<uint64_t>(chunk_.data[0])[k];
		out.rowgroup = FlatVector::GetData<int32_t>(chunk_.data[1])[k];
		out.tuple = FlatVector::GetData<uint32_t>(chunk_.data[2])[k];
		out.newer = FlatVector::GetData<bool>(chunk_.data[3])[k];
		return true;
	}

private:
	ClientContext &context_;
	unique_ptr<Sort> sort_;
	unique_ptr<GlobalSinkState> sink_;
	std::mutex lock_;
	uint64_t sunk_ = 0;
	unique_ptr<GlobalSourceState> source_;
	unique_ptr<ThreadContext> thread_;
	unique_ptr<ExecutionContext> execution_;
	unique_ptr<LocalSourceState> local_source_;
	DataChunk chunk_;
	idx_t read_ = 0;
	bool finished_ = false;
};

//! A bitmap page to read: its side, its partition's bitmap.
struct BitmapPage {
	bool newer = false;
	size_t index_partition = 0;
	PagePointer page;
};

//! A bitmap's int column `k` of `row`.
int32_t BitmapValue(const RowsetLayout &layout, const SystemRow &row, size_t k) {
	const SystemValue &v = row.values[k];
	if (v.is_null || v.off_row || v.bytes.size() != 4) {
		throw FormatError("backup: " + layout.table + " holds a value that is no int at " + row.page.ToString() +
						  " slot " + std::to_string(row.slot));
	}
	const auto *b = reinterpret_cast<const uint8_t *>(v.bytes.data());
	return static_cast<int32_t>(static_cast<uint32_t>(b[0]) | static_cast<uint32_t>(b[1]) << 8 |
								static_cast<uint32_t>(b[2]) << 16 | static_cast<uint32_t>(b[3]) << 24);
}

//! The listed tuples of one side's jobs, appended in order (a job's a run of rows), in a buffer-managed collection.
class ListAppender {
public:
	ListAppender(ClientContext &context, ColumnDataCollection &list) : list_(list) {
		list_.InitializeAppend(state_);
		chunk_.Initialize(Allocator::Get(context), {LogicalType::UINTEGER});
	}
	void Add(uint32_t tuple) {
		FlatVector::GetDataMutable<uint32_t>(chunk_.data[0])[chunk_.size()] = tuple;
		chunk_.SetChildCardinality(chunk_.size() + 1);
		rows_++;
		if (chunk_.size() == STANDARD_VECTOR_SIZE) {
			Flush();
		}
	}
	void Flush() {
		if (chunk_.size() > 0) {
			list_.Append(state_, chunk_);
			chunk_.Reset();
		}
	}
	idx_t Rows() const {
		return rows_;
	}

private:
	ColumnDataCollection &list_;
	ColumnDataAppendState state_;
	DataChunk chunk_;
	idx_t rows_ = 0;
};

//! Page `at` of a bitmap's unit read, false when it holds no row of it: as the collector reads a state's page
//! (ReadSidePage) -- under recovery a page the tail laid out for no rows (a split's interior page) holds none, a zero
//! copy is the tail's question. `compression` is the bitmap's layout's. Put in its state's rows the page still fits 8
//! KB, which its reader takes alone (ForEachPageRow): a bitmap's row is its key, two ints, the same in every version.
bool ReadBitmapPage(ClientContext &context, const ChangeSide &side, const SysAllocUnit &unit, const PagePointer &at,
					int compression, const std::string &what, Page &out) {
	const PageStore &store = side.data.Store();
	PageVersions versions;
	try {
		try {
			return ReadUnitDataPage(store, unit, at, what, out) && PutInState(store, versions, out, compression, what);
		} catch (ZeroCopyError &e) {
			if (!side.data.recovered) {
				throw;
			}
			ThrowPendingOrFormat(context, side.data.catalog->opened, e);
		}
	} catch (PendingPageError &e) {
		if (!side.data.recovered || dynamic_cast<UnreadablePageError *>(&e) ||
			!store.Recovered()->Meta().rowless.count(RecoveredPages::Key(at.file, at.page))) {
			throw;
		}
	}
	return false;
}

//! Whether a rowgroup of one id in both states is one rowgroup: its rows and its segments' blobs the same (a compressed
//! rowgroup's rows never change, 088 D7; a TRUNCATE starts its rowset's ids again).
bool SameRowgroup(const ChangeSide &older, size_t older_partition, size_t older_rowgroup, const ChangeSide &newer,
				  size_t newer_partition, size_t newer_rowgroup) {
	const auto &op = older.columnstore->index.partitions[older_partition];
	const auto &np = newer.columnstore->index.partitions[newer_partition];
	const auto &og = op.rowgroups[older_rowgroup];
	const auto &ng = np.rowgroups[newer_rowgroup];
	if (og.row_count != ng.row_count) {
		return false;
	}
	for (const auto &s : op.segments) {
		if (s.rowgroup != og.id) {
			continue;
		}
		const columnstore::Segment *other = np.FindSegment(ng.id, s.hbcolid);
		if (other && other->data_ptr != s.data_ptr) {
			return false;
		}
	}
	return true;
}

const SysRowset &BitmapRowset(const BootstrapTables &tables, int32_t object_id, uint64_t rowset_id,
							  const std::string &what) {
	for (const SysRowset *r : tables.RowsetsOf(object_id)) {
		if (r->rowset_id == rowset_id) {
			return *r;
		}
	}
	throw FormatError("backup: " + what + ": its delete bitmap, rowset " + std::to_string(rowset_id) +
					  ", is not one of its rowsets");
}

}  // namespace

void AddColumnstoreSide(ClientContext &context, ChangeSide &side, const std::set<uint64_t> &left_out) {
	const CatalogTable &entry = *side.data.entry;
	const BootstrapTables &tables = *side.data.catalog->tables;
	const std::string name = entry.schema_name + "." + entry.name;
	auto cs = std::make_shared<ColumnstoreSide>();
	// As the scan reads it: the copy's syscsrowgroups, or under recovery the stage's (spec 090 PR 4).
	cs->metadata =
		StatementColumnstore(context, side.data.catalog->opened, side.data.recovered ? side.data.stage.get() : nullptr);
	cs->index = cs->metadata->IndexOf(tables, entry.object_id, name);
	auto &partitions = cs->index.partitions;
	partitions.erase(
		std::remove_if(partitions.begin(), partitions.end(),
					   [&](const columnstore::ColumnstorePartition &p) { return left_out.count(p.columnstore) > 0; }),
		partitions.end());
	for (const auto &ip : cs->index.partitions) {
		ColumnstoreSide::Bitmap bitmap;
		if (ip.delete_bitmap != 0) {
			const SysRowset &rowset = BitmapRowset(tables, entry.object_id, ip.delete_bitmap, name);
			bitmap.layout = tables.LayoutOf(entry.object_id, rowset);
			bitmap.layout.table = name + " partition " + std::to_string(ip.partition_number) + "'s delete bitmap";
			if (bitmap.layout.columns.size() != 2) {
				throw FormatError("backup: " + bitmap.layout.table + " has " +
								  std::to_string(bitmap.layout.columns.size()) + " columns, not (rowgroup, tuple)");
			}
			bitmap.unit = &tables.InRowUnit(ip.delete_bitmap, bitmap.layout.table);
			bitmap.pages = ListUnitPages(side.data, *bitmap.unit);
		}
		cs->bitmaps.push_back(std::move(bitmap));
		// Its delta stores, as the scan reads them (ListColumnstorePieces): an OPEN or CLOSED rowgroup's, by its
		// catalog rowgroup's checked layout.
		const CatalogPartition *partition = nullptr;
		for (const auto &p : entry.partitions) {
			partition = p.partition_number == ip.partition_number ? &p : partition;
		}
		if (!partition) {
			continue;  // the scan passes over such a partition with a WARNING; nothing of it is read
		}
		for (const auto &g : ip.rowgroups) {
			const RowgroupState state = g.State();
			if ((state != RowgroupState::Open && state != RowgroupState::Closed) || g.delta_store == 0) {
				continue;
			}
			const CatalogRowgroup *rowgroup = nullptr;
			for (const auto &cg : partition->rowgroups) {
				rowgroup = cg.id == g.id ? &cg : rowgroup;
			}
			if (!rowgroup) {
				throw FormatError("backup: " + name + " partition " + std::to_string(ip.partition_number) +
								  " rowgroup " + std::to_string(g.id) + ": the catalog does not list it");
			}
			side.cursors.push_back(BuildDeltaCursor(side.data, *partition, *rowgroup, ip));
		}
	}
	side.columnstore = std::move(cs);
}

CompressedChanges::CompressedChanges(ClientContext &context, const ChangeSide &now, const ChangeSide *before,
									 const WholeRowsets &whole) {
	lists_[0] = make_uniq<ColumnDataCollection>(BufferManager::GetBufferManager(context),
												vector<LogicalType>{LogicalType::UINTEGER});
	lists_[1] = make_uniq<ColumnDataCollection>(BufferManager::GetBufferManager(context),
												vector<LogicalType>{LogicalType::UINTEGER});
	const ChangeSide *sides[2] = {before, &now};  // by `newer`
	// Every page of both states' bitmaps.
	std::vector<BitmapPage> pages;
	for (int newer = 0; newer < 2; newer++) {
		const ChangeSide *side = sides[newer];
		if (!side || !side->columnstore) {
			continue;
		}
		for (size_t ip = 0; ip < side->columnstore->bitmaps.size(); ip++) {
			const auto &bitmap = side->columnstore->bitmaps[ip];
			if (!bitmap.unit) {
				continue;
			}
			for (const auto &p : *bitmap.pages) {
				BitmapPage page;
				page.newer = newer == 1;
				page.index_partition = ip;
				page.page = p;
				pages.push_back(page);
			}
		}
	}
	// Read side by side on DuckDB's ASYNC pool, each task's thread bound to both states' files, its entries into a
	// sink of its own; a task's error kept and thrown here, as it was (FormatError, a pending page: the call's).
	EntrySort sort(context);
	const idx_t threads = std::max<idx_t>(1, TaskScheduler::GetScheduler(context).NumberOfThreads());
	const size_t tasks = static_cast<size_t>(std::max<idx_t>(1, std::min<idx_t>(threads, pages.size())));
	std::mutex lock;
	std::exception_ptr failed;
	uint64_t entries = 0;
	auto read = [&](size_t t) {
		try {
			std::unique_ptr<BindFiles> bound[2];
			for (int newer = 0; newer < 2; newer++) {
				if (sides[newer]) {
					bound[newer].reset(new BindFiles(sides[newer]->data.catalog->Binding()));
				}
			}
			EntrySort::Sink sink(sort);
			Page page;
			for (size_t k = t; k < pages.size(); k += tasks) {
				if ((k & 63) == t % 64 && context.IsInterrupted()) {
					throw InterruptException();
				}
				const BitmapPage &at = pages[k];
				const ChangeSide &side = *sides[at.newer ? 1 : 0];
				const auto &ip = side.columnstore->index.partitions[at.index_partition];
				const auto &bitmap = side.columnstore->bitmaps[at.index_partition];
				if (!ReadBitmapPage(context, side, *bitmap.unit, at.page, bitmap.layout.compression,
									bitmap.layout.table, page)) {
					continue;
				}
				ForEachPageRow(page, bitmap.layout, [&](const SystemRow &row) {
					const int32_t rowgroup = BitmapValue(bitmap.layout, row, 0);
					const int32_t tuple = BitmapValue(bitmap.layout, row, 1);
					if (tuple < 0) {
						throw FormatError("backup: " + bitmap.layout.table + " holds tuple " + std::to_string(tuple));
					}
					sink.Add(ip.columnstore, rowgroup, static_cast<uint32_t>(tuple), at.newer);
				});
			}
			sink.Finish();
			std::lock_guard<std::mutex> guard(lock);
			entries += sink.added;
		} catch (...) {
			std::lock_guard<std::mutex> guard(lock);
			if (!failed) {
				failed = std::current_exception();
			}
		}
	};
	if (tasks == 1) {
		read(0);
	} else {
		vector<unique_ptr<AsyncTask>> jobs;
		for (size_t t = 0; t < tasks; t++) {
			jobs.push_back(make_uniq<CallbackAsyncTask>([t, &read]() { read(t); }));
		}
		auto result = AsyncResult::FromTasks(std::move(jobs), TaskSchedulerType::ASYNC);
		result.ExecuteTasksSynchronously(context);
	}
	if (failed) {
		std::rethrow_exception(failed);
	}
	this->entries = entries;
	sort.Finish();

	// Each state's COMPRESSED rowgroups by (columnstore rowset, rowgroup id): a rowgroup's id is unique in its rowset
	// between two TRUNCATEs (088 D3), a rowset kept by a SWITCH, a SPLIT or a MERGE.
	typedef std::pair<uint64_t, int32_t> Key;
	struct Where {
		size_t index_partition = 0;
		size_t rowgroup = 0;
	};
	std::map<Key, Where> compressed[2];
	for (int newer = 0; newer < 2; newer++) {
		if (!sides[newer] || !sides[newer]->columnstore) {
			continue;
		}
		const auto &index = sides[newer]->columnstore->index;
		for (size_t ip = 0; ip < index.partitions.size(); ip++) {
			bool listed = false;  // a partition the catalog does not list is not read, as the scan reads none of it
			for (const auto &p : sides[newer]->data.entry->partitions) {
				listed = listed || p.partition_number == index.partitions[ip].partition_number;
			}
			if (!listed) {
				continue;
			}
			for (size_t g = 0; g < index.partitions[ip].rowgroups.size(); g++) {
				const auto &rowgroup = index.partitions[ip].rowgroups[g];
				if (rowgroup.State() == RowgroupState::Compressed) {
					Where w;
					w.index_partition = ip;
					w.rowgroup = g;
					compressed[newer][Key(index.partitions[ip].columnstore, rowgroup.id)] = w;
				}
			}
		}
	}
	std::vector<Key> keys;
	for (int newer = 0; newer < 2; newer++) {
		for (const auto &c : compressed[newer]) {
			keys.push_back(c.first);
		}
	}
	std::sort(keys.begin(), keys.end());
	keys.erase(std::unique(keys.begin(), keys.end()), keys.end());

	ListAppender older_list(context, *lists_[0]), newer_list(context, *lists_[1]);
	ListAppender *appenders[2] = {&older_list, &newer_list};
	auto open_job = [&](bool newer, const Where &w, bool except, ChangeCause cause) {
		const ChangeSide &side = *sides[newer ? 1 : 0];
		CompressedJob job;
		job.old_side = !newer;
		job.index_partition = w.index_partition;
		job.rowgroup = w.rowgroup;
		job.except = except;
		job.kind = newer ? ChangeKind::Insert : ChangeKind::Delete;
		job.cause = cause;
		job.first_row = appenders[newer ? 1 : 0]->Rows();
		const auto &ip = side.columnstore->index.partitions[w.index_partition];
		job.columnstore = ip.columnstore;
		job.rowgroup_id = ip.rowgroups[w.rowgroup].id;
		job.rows = ip.rowgroups[w.rowgroup].row_count;
		return job;
	};
	auto close_job = [&](CompressedJob &job) {
		job.count = appenders[job.old_side ? 0 : 1]->Rows() - job.first_row;
		if (job.Tuples() > 0) {
			jobs_.push_back(job);
		}
	};
	EntrySort::Entry entry;
	bool have = sort.Next(entry);
	for (const Key &key : keys) {
		// Entries of rowgroups neither state holds COMPRESSED (a TOMBSTONE's, one being built) say nothing here.
		while (have && Key(entry.rowset, entry.rowgroup) < key) {
			have = sort.Next(entry);
		}
		auto p = compressed[0].find(key), q = compressed[1].find(key);
		const bool in_older = p != compressed[0].end(), in_newer = q != compressed[1].end();
		const ChangeCause cause = !in_older								? ChangeCause::None
								  : whole.truncated.count(key.first)	? ChangeCause::Truncate
								  : whole.switched_out.count(key.first) ? ChangeCause::SwitchOut
																		: ChangeCause::None;
		// A rowset read whole (spec 089 PR 1c): its rowgroups' ids start again after a TRUNCATE, so one id in both
		// states is two rowgroups -- each read whole, not compared, nor paired. So are two that are not one rowgroup by
		// their rows or their segments' blobs (review of 1d: a TRUNCATE the units and the log did not tell, its reload
		// compressed), read whole but paired.
		const bool by_cause = cause != ChangeCause::None || (in_newer && whole.truncated.count(key.first));
		const bool apart = by_cause || (in_older && in_newer &&
										!SameRowgroup(*sides[0], p->second.index_partition, p->second.rowgroup,
													  *sides[1], q->second.index_partition, q->second.rowgroup));
		if (in_older && in_newer && !apart) {
			// Its rows the same in both (D7): the bitmap's entries the newer state alone has delete the older tuples,
			// those the older alone has make the newer tuples live again. Each side's list a collection of its own: the
			// two jobs are listed side by side.
			CompressedJob deletes = open_job(false, p->second, false, ChangeCause::None);
			CompressedJob revives = open_job(true, q->second, false, ChangeCause::None);
			while (have && Key(entry.rowset, entry.rowgroup) == key) {
				const uint32_t tuple = entry.tuple;
				bool older = false, newer = false;
				while (have && Key(entry.rowset, entry.rowgroup) == key && entry.tuple == tuple) {
					(entry.newer ? newer : older) = true;
					have = sort.Next(entry);
				}
				if (newer && !older) {
					older_list.Add(tuple);
				} else if (older && !newer) {
					newer_list.Add(tuple);
				}
			}
			close_job(deletes);
			close_job(revives);
			continue;
		}
		// One state's alone (or each its own, read whole): every live tuple deleted from the older, inserted from the
		// newer -- each but the tuples its own bitmap lists.
		CompressedJob older_job, newer_job;
		if (in_older) {
			older_job = open_job(false, p->second, true, cause);
			older_job.whole = by_cause;
		}
		if (in_newer) {
			newer_job = open_job(true, q->second, true, ChangeCause::None);
			newer_job.whole = by_cause;
		}
		for (; have && Key(entry.rowset, entry.rowgroup) == key; have = sort.Next(entry)) {
			if (!entry.newer && in_older) {
				older_list.Add(entry.tuple);
			} else if (entry.newer && in_newer) {
				newer_list.Add(entry.tuple);
			}
		}
		if (in_older) {
			close_job(older_job);
		}
		if (in_newer) {
			close_job(newer_job);
		}
	}
	older_list.Flush();
	newer_list.Flush();
}

CompressedChanges::~CompressedChanges() = default;

CompressedChanges::ListCursor::ListCursor(const CompressedChanges &changes, const CompressedJob &job)
	: list_(*changes.lists_[job.old_side ? 0 : 1]), next_(job.first_row), end_(job.first_row + job.count) {
	chunk_.Initialize(Allocator::DefaultAllocator(), {LogicalType::UINTEGER});
}

bool CompressedChanges::ListCursor::Next(uint32_t &tuple) {
	if (next_ >= end_) {
		return false;
	}
	const idx_t chunk = next_ / STANDARD_VECTOR_SIZE;
	if (chunk != loaded_) {
		chunk_.Reset();
		list_.FetchChunk(chunk, chunk_);
		loaded_ = chunk;
	}
	tuple = FlatVector::GetData<uint32_t>(chunk_.data[0])[next_ % STANDARD_VECTOR_SIZE];
	next_++;
	return true;
}

ColumnstoreDigests::ColumnstoreDigests(const TableChangesBindData &data, const std::vector<int32_t> &key, bool sha256)
	: sha256_(sha256) {
	if (data.new_table->memory_optimized) {
		// Read in the listing's columns (OpenInMemoryStep).
		columns_ = data.columns.column_ids;
	}
	// The newer state's stored columns, by id; the older state's values of those it has, a column added in the step
	// NULL in its rows.
	std::set<int32_t> older;
	for (const auto &c : data.old_table->columns) {
		if (!c.is_computed && !IsGraphId(c.graph)) {
			older.insert(c.column_id);
		}
	}
	if (!data.new_table->memory_optimized) {
		for (const auto &c : data.new_table->columns) {
			if (!c.is_computed && !IsGraphId(c.graph)) {
				columns_.push_back(c.column_id);
			}
		}
		std::sort(columns_.begin(), columns_.end());
	} else {
		older = std::set<int32_t>(data.old_staged.begin(), data.old_staged.end());
	}
	for (int32_t id : columns_) {
		if (older.count(id)) {
			older_at_.push_back(older_columns_.size());
			older_columns_.push_back(id);
		} else {
			older_at_.push_back(DConstants::INVALID_INDEX);
		}
	}
	for (int32_t id : key) {
		auto at = std::find(columns_.begin(), columns_.end(), id);
		if (at == columns_.end() ||
			older_at_[static_cast<size_t>(at - columns_.begin())] == DConstants::INVALID_INDEX) {
			key_.clear();  // a key column one state lacks: none to pair by
			break;
		}
		key_.push_back(static_cast<idx_t>(at - columns_.begin()));
	}
	newer_types_ = RecordStager(*data.new_table, columns_, data.forms).Types();
	older_types_ = RecordStager(*data.old_table, older_columns_, data.forms).Types();
}

struct ColumnstoreDigests::Scratch {
	DataChunk cast;	   // the newer types
	DataChunk key;	   // the key's columns, referenced
	DataChunk common;  // those both states have, referenced
	BytesHash hash;
};

std::shared_ptr<ColumnstoreDigests::Scratch> ColumnstoreDigests::NewScratch(ClientContext &context) const {
	auto scratch = std::make_shared<Scratch>();
	scratch->cast.Initialize(Allocator::Get(context), newer_types_);
	vector<LogicalType> key_types;
	for (idx_t k : key_) {
		key_types.push_back(newer_types_[k]);
	}
	if (!key_types.empty()) {
		scratch->key.Initialize(Allocator::Get(context), key_types);
	}
	vector<LogicalType> common_types;
	for (idx_t c = 0; c < columns_.size(); c++) {
		if (older_at_[c] != DConstants::INVALID_INDEX) {
			common_types.push_back(newer_types_[c]);
		}
	}
	if (!common_types.empty()) {
		scratch->common.Initialize(Allocator::Get(context), common_types);
	}
	if (sha256_) {
		scratch->hash.UseSha256();
	}
	return scratch;
}

void ColumnstoreDigests::Of(ClientContext &context, Scratch &scratch, bool old_side, DataChunk &values, idx_t count,
							std::vector<Digest> &full, std::vector<std::string> &key,
							std::vector<Digest> *common) const {
	full.clear();
	if (common) {
		common->clear();
	}
	key.clear();
	if (count == 0) {
		return;
	}
	DataChunk &cast = scratch.cast;
	cast.Reset();
	for (idx_t c = 0; c < columns_.size(); c++) {
		if (!old_side) {
			cast.data[c].Reference(values.data[c]);
			continue;
		}
		const idx_t at = older_at_[c];
		if (at == DConstants::INVALID_INDEX) {
			cast.data[c].SetVectorType(VectorType::CONSTANT_VECTOR);  // added in the step: NULL in the older rows
			ConstantVector::SetNull(cast.data[c], true);
		} else if (older_types_[at] == newer_types_[c]) {
			cast.data[c].Reference(values.data[at]);
		} else {
			// An older value the newer type cannot take is NULL, as the listing casts it (CastOldValues).
			std::string error;
			VectorOperations::TryCast(context, values.data[at], cast.data[c], count, &error);
		}
	}
	cast.SetChildCardinality(count);
	auto digest_rows = [&](DataChunk &rows, std::vector<Digest> &out) {
		const vector<OrderModifiers> modifiers(rows.ColumnCount(),
											   OrderModifiers(OrderType::ASCENDING, OrderByNullType::NULLS_LAST));
		Vector sort_keys(LogicalType::BLOB, count);
		CreateSortKeyHelpers::CreateSortKey(rows, modifiers, sort_keys);
		const auto *keys = FlatVector::GetData<string_t>(sort_keys);
		for (idx_t r = 0; r < count; r++) {
			scratch.hash.Update(keys[r].GetData(), keys[r].GetSize());
			out.push_back(scratch.hash.Finish());
		}
	};
	digest_rows(cast, full);
	if (common && !older_columns_.empty()) {
		DataChunk &both = scratch.common;
		both.Reset();
		idx_t at = 0;
		for (idx_t c = 0; c < columns_.size(); c++) {
			if (older_at_[c] != DConstants::INVALID_INDEX) {
				both.data[at++].Reference(cast.data[c]);
			}
		}
		both.SetChildCardinality(count);
		digest_rows(both, *common);
	}
	if (!key_.empty()) {
		DataChunk &k = scratch.key;
		k.Reset();
		for (idx_t i = 0; i < key_.size(); i++) {
			k.data[i].Reference(cast.data[key_[i]]);
		}
		k.SetChildCardinality(count);
		std::vector<Digest> keys;
		digest_rows(k, keys);
		for (const auto &d : keys) {
			key.emplace_back(reinterpret_cast<const char *>(d.bytes), sizeof(d.bytes));
		}
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
