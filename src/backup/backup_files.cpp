#include "backup/backup_files.hpp"

#include "backup/backup_pass_search.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <map>
#include <utility>

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/callback_async_task.hpp"
#include "duckdb/parallel/task_executor.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/external_file_cache/external_file_cache.hpp"
#include "mssql_reserved_bytes.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

StatementFiles::StatementFiles(ClientContext &context, std::unique_ptr<ByteSource> source)
	: context_(context), source_(std::move(source)) {
	for (size_t i = 0; i < source_->FileCount(); i++) {
		accesses_.emplace_back(new SourceAccess(*source_, i));
	}
}

bool StatementFiles::Kept(size_t file) const {
	return source_->KeepsReads(context_, file);
}

bool StatementFiles::KeepsReads() const {
	for (size_t i = 0; i < source_->FileCount(); i++) {
		if (!Kept(i)) {
			return false;
		}
	}
	return true;
}

//! DuckDB's threads: RunOnAsyncPool reads one after another under 1.
static bool OneThread(ClientContext &context) {
	return TaskScheduler::GetScheduler(context).NumberOfThreads() <= 1;
}

void StatementFiles::FetchEdges(const std::vector<size_t> &files) const {
	// One after another (max_threads 1, DuckDB's threads 1) the header reads fetch them in turn; a file whose reads
	// nothing keeps they would fetch again (the review of #725).
	if (IsSerialSideBySide() || OneThread(context_)) {
		return;
	}
	constexpr uint64_t EDGE = 4096;
	std::vector<ByteRange> edges;
	for (const size_t i : files) {
		const uint64_t size = source_->FileSize(i);
		if (!source_->IsRemote(i) || size == 0 || !Kept(i)) {
			continue;
		}
		ByteRange head;
		head.family = static_cast<uint32_t>(i);
		head.offset = 0;
		head.length = std::min(size, EDGE);
		edges.push_back(head);
		if (size > EDGE) {
			ByteRange tail = head;
			tail.offset = size - EDGE;
			tail.length = EDGE;
			edges.push_back(tail);
		}
	}
	if (edges.size() > 1) {
		CoalescePolicy policy;
		policy.max_gap = 0;
		auto batch = make_shared_ptr<FetchBatch>(Coalesce(edges, policy));
		source_->FetchNow(context_, batch);
	}
}

size_t StatementFiles::FileOf(const std::string &path) const {
	for (size_t i = 0; i < source_->FileCount(); i++) {
		if (source_->Path(i) == path) {
			return i;
		}
	}
	return source_->FileCount();
}

//! The innermost binding scope of this thread.
static thread_local const BindFiles *innermost = nullptr;

BindFiles::BindFiles(const FileBinding &binding) : binding_(binding), previous_(innermost) {
	innermost = this;
}

BindFiles::~BindFiles() {
	innermost = previous_;
}

std::vector<const FileBinding *> BindFiles::Current() {
	std::vector<const FileBinding *> out;
	for (const BindFiles *scope = innermost; scope; scope = scope->previous_) {
		out.insert(out.begin(), &scope->binding_);
	}
	return out;
}

namespace {

//! The calling thread's bindings bound on a pool thread, outermost first so the innermost wins as it does there, and
//! ended innermost first however the scope is left (the review of #719: a vector's destructor ends them front first,
//! which would leave the thread's innermost pointing at a scope already gone).
class BoundScopes {
public:
	explicit BoundScopes(const std::vector<const FileBinding *> &bindings) {
		scopes_.reserve(bindings.size());
		try {
			for (const FileBinding *b : bindings) {
				std::unique_ptr<BindFiles> scope(new BindFiles(*b));
				scopes_.push_back(std::move(scope));  // reserved: no throw
			}
		} catch (...) {
			Unwind();  // a bad_alloc part way: those made ended innermost first, as the destructor ends them
			throw;
		}
	}
	~BoundScopes() {
		Unwind();
	}
	BoundScopes(const BoundScopes &) = delete;
	BoundScopes &operator=(const BoundScopes &) = delete;

private:
	void Unwind() {
		while (!scopes_.empty()) {
			scopes_.pop_back();
		}
	}

	std::vector<std::unique_ptr<BindFiles>> scopes_;
};

}  // namespace

bool StatementWarmUpsPay() {
	const std::vector<const FileBinding *> bindings = BindFiles::Current();
	if (bindings.empty() || !bindings.back()->files) {
		return false;  // RunOnAsyncPool's jobs one after another: a warm-up only reads ahead of the reads
	}
	if (OneThread(bindings.back()->files->Context())) {
		return false;
	}
	// Every binding in scope (a differential's names its full's, `also`; a change listing binds two backups): the
	// pages warmed may be any of theirs.
	for (const FileBinding *b : bindings) {
		for (const FileBinding *f = b; f; f = f->also) {
			if (f->files && !f->files->KeepsReads()) {
				return false;
			}
		}
	}
	return true;
}

bool StatementReadsAheadPay() {
	if (IsSerialSideBySide() || !StatementWarmUpsPay()) {
		return false;
	}
	if (ReadsAheadLocally()) {
		return true;
	}
	for (const FileBinding *b : BindFiles::Current()) {
		for (const FileBinding *f = b; f; f = f->also) {
			for (size_t i = 0; f->files && i < f->files->Source().FileCount(); i++) {
				if (f->files->Source().IsRemote(i)) {
					return true;
				}
			}
		}
	}
	return false;
}

bool LogWarmUpError(std::exception_ptr error) {
	const std::vector<const FileBinding *> bindings = BindFiles::Current();
	if (!error || bindings.empty() || !bindings.back()->files) {
		return false;
	}
	ErrorData data;
	try {
		std::rethrow_exception(error);
	} catch (FormatError &) {
		return false;  // damage: the reads that follow meet it, in their own words
	} catch (std::exception &e) {
		data = ErrorData(e);
	} catch (...) {
		data = ErrorData(ExceptionType::UNKNOWN_TYPE, "an error that is no std::exception");
	}
	switch (data.Type()) {
	case ExceptionType::IO:
	case ExceptionType::HTTP:
	case ExceptionType::INTERRUPT:
		return false;  // the reads that follow fetch the range again, or stop
	default:
		break;
	}
	DUCKDB_LOG_WARNING(bindings.back()->files->Context(),
					   "mssql backup: a warm-up gave up (its reads are left to the reads that follow): %s",
					   data.RawMessage());
	return true;
}

void RunOnAsyncPool(std::vector<std::function<void()>> &jobs) {
	const std::vector<const FileBinding *> bindings = BindFiles::Current();
	if (bindings.empty() || !bindings.back()->files) {
		for (auto &job : jobs) {
			job();
		}
		return;
	}
	ClientContext &context = bindings.back()->files->Context();
	// One after another on the calling thread when DuckDB's threads are 1 (the review of #719: SET threads = 1 read
	// side by side all the same); else a task a job, the ASYNC pool's threads bounding the reads, which wait on the
	// source, not the CPU.
	const size_t count = OneThread(context) ? 1 : jobs.size();
	if (count <= 1) {
		for (auto &job : jobs) {
			job();
		}
		return;
	}
	vector<unique_ptr<AsyncTask>> tasks;
	auto *all = &jobs;
	for (size_t t = 0; t < count; t++) {
		tasks.push_back(make_uniq<CallbackAsyncTask>([t, count, all, bindings]() {
			BoundScopes scopes(bindings);
			for (size_t j = t; j < all->size(); j += count) {
				(*all)[j]();
			}
		}));
	}
	auto result = AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
	result.ExecuteTasksSynchronously(context);
}

BoundFile::BoundFile(uint64_t backup, size_t number, std::string path, uint64_t size, const FileBinding *own)
	: backup_(backup), number_(number), path_(std::move(path)), size_(size), own_(own) {}

const FileBinding &BoundFile::Binding() const {
	for (const BindFiles *scope = innermost; scope; scope = scope->previous_) {
		for (const FileBinding *b = &scope->binding_; b; b = b->also) {
			if (b->backup == backup_) {
				return *b;
			}
		}
	}
	if (own_) {
		return *own_;
	}
	throw InternalException("mssql backup: \"%s\" read outside the statement that opened its files", path_);
}

const StatementFiles &BoundFile::Files(size_t &file) const {
	const auto &binding = Binding();
	file = binding.file_of[number_];
	return *binding.files;
}

void BoundFile::ReadAt(uint64_t offset, uint8_t *dest, size_t count) const {
	size_t file = 0;
	Files(file).Access(file).ReadAt(offset, dest, count);
}

//! A remote file's cache block (DuckDB's external_file_cache_remote_max_block_size): the pieces a sweep's waves are
//! fetched in, each then held as the cache block itself.
static uint64_t CacheBlockBytes(ClientContext &context) {
	Value value;
	if (context.TryGetCurrentSetting("external_file_cache_remote_max_block_size", value) && !value.IsNull() &&
		value.GetValue<uint64_t>() > 0) {
		return value.GetValue<uint64_t>();
	}
	return 2ULL << 20;
}

ReadAheadWindow::ReadAheadWindow(ClientContext &context) {
	const uint64_t block = std::max<uint64_t>(PAGES_PER_EXTENT * PAGE_SIZE, CacheBlockBytes(context));
	const uint64_t budget = mssql::OperatorBudget(context);
	stretch_pages = static_cast<uint32_t>(std::min<uint64_t>(block / PAGE_SIZE, 1ull << 20));
	stretches = static_cast<size_t>(std::max<uint64_t>(2, std::min<uint64_t>(128ull << 20, budget / 16) / block));
	most_at_once = static_cast<size_t>(std::max<uint64_t>(stretches, budget / 4 / block));
}

bool ReadsAheadLocally() {
	static const bool local_too = []() {
		const char *env = std::getenv("MSSQL_TEST_BACKUP_READ_AHEAD");
		return env && std::string(env) == "1";
	}();
	return local_too;
}

namespace {

//! A fetch task of a batch (ByteSource::FetchTasks), run by a TaskExecutor: it records its failure in the batch,
//! throwing nothing.
class FetchStep : public BaseExecutorTask {
public:
	FetchStep(TaskExecutor &executor, unique_ptr<AsyncTask> task)
		: BaseExecutorTask(executor), task_(std::move(task)) {}
	void ExecuteTask() override {
		task_->Execute();
	}
	string TaskType() const override {
		return "MSSQLBackupReadInOrder";
	}

private:
	unique_ptr<AsyncTask> task_;
};

//! Spec 097 task 5: BoundFile::ReadInOrder's waves.
class FileReadAhead : public InOrderReads {
public:
	FileReadAhead(const BoundFile &file, ClientContext &context, uint64_t from, uint64_t to, uint64_t piece,
				  uint64_t wave)
		: file_(file), context_(context), to_(to), piece_(piece), wave_(wave), next_(from / piece * piece) {}

	void Before(uint64_t offset, uint64_t count) override {
		if (context_.IsInterrupted()) {
			throw InterruptException();
		}
		// A wave the reads have passed is let go: its pieces stay in the cache, no longer held.
		while (!waves_.empty() && waves_.front().end <= offset) {
			waves_.pop_front();
		}
		if (next_ < offset) {
			next_ = offset / piece_ * piece_;  // the reads moved past what was read ahead: on from them
		}
		// The waves the read touches (more than two only where a read is longer than a wave: a small memory_limit),
		// and one more past them, fetched while the read is parsed. The read waits for no wave: DuckDB's cache makes a
		// read of a block being fetched wait for that fetch (CacheBlockState::LOADING), and fetches one not started
		// itself, which the wave's task then finds loaded -- so it waits for its own pieces only, each fetched once.
		const uint64_t end = offset + count;
		while (next_ < to_ && (next_ < end || waves_.size() < 2)) {
			Schedule();
		}
	}

private:
	struct Wave {
		uint64_t begin = 0;
		uint64_t end = 0;
		//! Its pieces, held while the wave is; after the executor, which goes first (its tasks hold it too).
		shared_ptr<FetchBatch> batch;
		//! Going, it cancels the fetches not started and waits for the others.
		unique_ptr<TaskExecutor> executor;
	};

	void Schedule() {
		Wave w;
		w.begin = next_;
		w.end = std::min(to_, next_ + wave_);
		size_t number = 0;
		const auto &files = file_.Files(number);
		// In pieces of one cache block, at its offsets: each held as the cache's block, not copied.
		std::vector<ByteRange> pieces;
		for (uint64_t at = w.begin; at < w.end;) {
			const uint64_t piece_end = std::min(w.end, (at / piece_ + 1) * piece_);
			ByteRange b;
			b.family = static_cast<uint32_t>(number);
			b.offset = at;
			b.length = piece_end - at;
			pieces.push_back(b);
			at = piece_end;
		}
		CoalescePolicy policy;
		policy.max_gap = 0;
		policy.max_length = piece_;
		w.batch = make_shared_ptr<FetchBatch>(Coalesce(pieces, policy));
		w.executor = make_uniq<TaskExecutor>(context_, TaskSchedulerType::ASYNC);
		vector<unique_ptr<BaseExecutorTask>> steps;
		for (auto &task : files.Source().FetchTasks(w.batch)) {
			steps.push_back(make_uniq<FetchStep>(*w.executor, std::move(task)));
		}
		w.executor->ScheduleTasks(std::move(steps));
		next_ = w.end;
		waves_.push_back(std::move(w));
	}

	const BoundFile &file_;
	ClientContext &context_;
	const uint64_t to_;
	const uint64_t piece_;
	const uint64_t wave_;
	uint64_t next_;
	std::deque<Wave> waves_;
};

}  // namespace

std::unique_ptr<InOrderReads> BoundFile::ReadInOrder(uint64_t from, uint64_t to) const {
	return ReadInOrderAmong(from, to, 1);
}

std::unique_ptr<InOrderReads> BoundFile::ReadInOrderAmong(uint64_t from, uint64_t to, uint32_t readers) const {
	size_t number = 0;
	const auto &files = Files(number);
	ClientContext &context = files.Context();
	if (IsSerialSideBySide()) {
		return nullptr;
	}
	const size_t threads = static_cast<size_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	if (threads <= 1 || !(files.Source().IsRemote(number) || ReadsAheadLocally()) ||
		!files.Source().KeepsReads(context, number)) {
		return nullptr;
	}
	to = std::min<uint64_t>(to, files.Source().FileSize(number));
	if (from >= to) {
		return nullptr;
	}
	// The cache's own block for a remote file: a piece across two would be copied, and the blocks let go. A local
	// one (the test lane only) is not cached: its pieces are copies, as large as a remote file's.
	uint64_t piece = files.Source().IsRemote(number)
						 ? ExternalFileCache::Get(context).GetCacheMaxBlockSize(files.Source().Path(number))
						 : CacheBlockBytes(context);
	piece = piece ? piece : (2ULL << 20);
	// Up to 16 ranges of 8 MiB a wave (the sweep's), two waves at most an eighth of the operator budget together
	// (spec 099 D9: memory_limit, or operator_memory_limit within it).
	const uint64_t in_flight = std::min<uint64_t>(16, threads * 2);
	uint64_t wave = std::min<uint64_t>(in_flight * PassScanOptions().range_bytes, mssql::OperatorBudget(context) / 16);
	// Spec 101 part 4: a striped log's families read side by side share one stream's bound, but each keeps a piece at
	// least: under a bound smaller than `readers` pieces the set holds up to readers x 2 pieces ahead, more than one
	// file would (oluies's review of #821, (6)).
	wave /= std::max<uint32_t>(readers, 1);
	wave = std::max<uint64_t>(piece, wave / piece * piece);
	return std::unique_ptr<InOrderReads>(new FileReadAhead(*this, context, from, to, piece, wave));
}

//! The jobs a window of pages is fetched in on `threads` threads.
static size_t AheadRuns(size_t threads) {
	return std::min<size_t>(16, std::max<size_t>(1, threads * 2));
}

uint64_t FetchAhead(ClientContext &context, const PageStore &store, const std::vector<PagePointer> &pages, size_t runs,
					std::atomic<bool> *said_error) {
	if (runs == 0) {
		runs = AheadRuns(static_cast<size_t>(TaskScheduler::GetScheduler(context).NumberOfThreads()));
	}
	// Each extent once, with the pages of it the leaves name: the first that is live has it read (a mixed
	// extent's other pages may not be).
	std::vector<std::vector<PagePointer>> extents;
	std::map<std::pair<uint16_t, uint32_t>, size_t> seen;
	for (const auto &p : pages) {
		const auto key = std::make_pair(p.file, p.page - p.page % PAGES_PER_EXTENT);
		auto found = seen.find(key);
		if (found == seen.end()) {
			seen.emplace(key, extents.size());
			extents.push_back({p});
		} else if (!(extents[found->second].back() == p)) {
			extents[found->second].push_back(p);
		}
	}
	const size_t count = std::min(runs, extents.size());
	if (count <= 1) {
		return 0;  // one extent: the reader's own read
	}
	std::atomic<uint64_t> fetched{0};
	std::vector<std::exception_ptr> errors(extents.size());	 // an extent's: a failed fetch hides no later error
	std::vector<std::function<void()>> jobs;
	for (size_t r = 0; r < count; r++) {
		const size_t from = extents.size() * r / count;
		const size_t to = extents.size() * (r + 1) / count;
		jobs.push_back([&context, &store, &extents, &fetched, &errors, from, to]() {
			PrefetchCursor cursor;
			for (size_t i = from; i < to; i++) {
				for (const auto &page : extents[i]) {
					if (context.IsInterrupted()) {
						return;	 // the walk's own check says it
					}
					try {
						if (store.PrefetchExtent(page.file, page.page, cursor)) {
							break;
						}
					} catch (InterruptException &) {
						return;
					} catch (FormatError &) {
						break;	// damage: the reader meets it, in its own words
					} catch (...) {
						errors[i] = std::current_exception();
						break;	// dropped: the walk reads the extent again and meets what failed, in its own words
					}
				}
			}
			fetched += cursor.extents_read;
		});
	}
	RunSideBySide(jobs);
	ReportWarmUpErrors(errors, said_error);
	return fetched;
}

LobLeavesAhead LeavesAheadFor(ClientContext &context, const PageStore &store, idx_t max_threads,
							  std::shared_ptr<std::atomic<bool>> said_error) {
	LobLeavesAhead ahead;
	const uint64_t block = CacheBlockBytes(context);
	// DuckDB's threads, or the call's max_threads where fewer (the review of #744: as the columnstore's blob runner).
	size_t threads = static_cast<size_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	if (max_threads != 0) {
		threads = std::min<size_t>(threads, static_cast<size_t>(max_threads));
	}
	// A window as BoundFile::ReadInOrder's wave, up to 16 ranges' worth of 8 MiB, but every thread's at once a
	// sixteenth of the operator budget at most (spec 099 D9): each of DuckDB's threads may walk a value (the review: a
	// wave is sized for one reader).
	const size_t runs = AheadRuns(threads);
	const uint64_t per_thread = mssql::OperatorBudget(context) / 16 / std::max<size_t>(1, threads);
	const uint64_t window =
		std::max<uint64_t>(block, std::min<uint64_t>(runs * PassScanOptions().range_bytes, per_thread));
	// Three cache blocks or more: the map's round and the leaves' cost less than the blocks one after another (task 10,
	// measured: a columnstore of 10M rows, segments of a block or two, read slower at 20 ms with them).
	ahead.min_bytes = 3 * block;
	ahead.window_pages = static_cast<size_t>(std::max<uint64_t>(2, window / PAGE_SIZE));
	ahead.runs = runs;
	ClientContext *ctx = &context;
	if (!said_error) {
		said_error = std::make_shared<std::atomic<bool>>(false);
	}
	ahead.read = [ctx, &store, runs, said_error](const std::vector<PagePointer> &pages) {
		FetchAhead(*ctx, store, pages, runs, said_error.get());
	};
	return ahead;
}

PassMapper BoundPassMapper(const PassScanOptions &options) {
	return [options](const RandomAccess &stream, uint64_t offset, uint64_t length, uint32_t number) {
		auto bound = dynamic_cast<const BoundFile *>(&stream);
		if (!bound) {
			return BuildPassMap(stream, offset, length, number, options.keep_pages);
		}
		size_t file = 0;
		const auto &files = bound->Files(file);
		return BuildPassMapInRanges(files.Context(), files.Source(), file, offset, length, number, options);
	};
}

//! The statement's files `file` (a BoundFile of an opened backup) reads through, and its number among them; null for
//! another access (a test's).
static const StatementFiles *StatementFilesOf(const RandomAccess &file, size_t &number) {
	auto bound = dynamic_cast<const BoundFile *>(&file);
	return bound ? &bound->Files(number) : nullptr;
}

namespace {

//! The stop of the sweep this thread asks for (SweepStopScope), and what a wave throws when it is set.
thread_local const std::atomic<bool> *sweep_stop = nullptr;
struct SweepStopped {};

}  // namespace

SweepStopScope::SweepStopScope(const std::atomic<bool> *stop) : previous_(sweep_stop) {
	sweep_stop = stop;
}

SweepStopScope::~SweepStopScope() {
	sweep_stop = previous_;
}

bool SweepSearchedPasses(ClientContext &context, const PageIndex &index, const std::vector<ExtentId> *wanted) {
	// The passes to sweep first: asked by every statement over an opened backup (the automatic sweep), the answer is
	// mostly none, and costs a pass's flags then.
	std::vector<const IndexedPass *> targets;
	// The passes an explicit sweep skips, with their files: said below.
	std::vector<std::pair<const IndexedPass *, std::string>> skipped;
	for (const IndexedPass *pass : index.SweepablePasses()) {
		auto container = dynamic_cast<const ContainerPassMedium *>(&pass->search->Medium());
		size_t number = 0;
		const StatementFiles *files = container ? StatementFilesOf(container->File(), number) : nullptr;
		if (!wanted) {
			// An explicit sweep: not of a remote file whose reads nothing keeps (DuckDB's external file cache off, the
			// file not cacheable; the second review of #736) -- it would read the pass whole and keep only its map, the
			// scans then reading the bytes again --, where the automatic sweep is not asked either (WarmUpsPay).
			if (files && files->Source().IsRemote(number) && !files->Source().KeepsReads(files->Context(), number)) {
				skipped.emplace_back(pass, files->Source().Path(number));
				continue;
			}
		} else {
			// The automatic sweep: a remote file's pass only (a local file has no cache blocks to count), and only
			// where it is wanted.
			if (!files || !files->Source().IsRemote(number)) {
				continue;
			}
			try {
				if (!PageIndex::SweepWanted(*pass, *wanted)) {
					continue;
				}
			} catch (InterruptException &) {
				throw;
			} catch (std::exception &) {
				if (context.IsInterrupted()) {
					throw InterruptException();	 // one that came back through a read's ErrorData
				}
				continue;  // the share reads the pass's tail: the reads that follow say what fails
			}
		}
		targets.push_back(pass);
	}
	if (!skipped.empty()) {
		// Asked for and not run: said once a pass (the owner, 2026-12-06) -- noted only where the log takes it, so a
		// log turned on later still says it --, every file skipped for the first time named, a log that fails failing
		// nothing.
		try {
			if (Logger::Get(context).ShouldLog(DefaultLogType::NAME, LogLevel::LOG_WARNING)) {
				std::vector<std::string> named;
				for (const auto &s : skipped) {
					if (s.first->search->NoteSweepSkipped() &&
						std::find(named.begin(), named.end(), s.second) == named.end()) {
						named.push_back(s.second);
					}
				}
				if (!named.empty()) {
					std::string files_named;
					for (const auto &path : named) {
						files_named += (files_named.empty() ? "\"" : ", \"") + path + "\"";
					}
					DUCKDB_LOG_WARNING(
						context,
						"mssql backup: %s not swept: DuckDB's external file cache does not keep its reads "
						"(enable_external_file_cache off, or a file it does not cache), so a sweep would "
						"read its data whole and keep nothing",
						files_named);
				}
			}
		} catch (...) {
		}
	}
	if (targets.empty()) {
		return false;
	}
	const uint64_t block = CacheBlockBytes(context);
	uint64_t range_bytes = PassScanOptions().range_bytes;
	const size_t threads = static_cast<size_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	// One request at a time under max_threads 1 or DuckDB's threads 1 (the review of #733): a range a wave, and its
	// cache blocks fetched one after another.
	const bool serial = IsSerialSideBySide() || threads <= 1;
	size_t in_flight = serial ? 1 : std::min<size_t>(16, threads * 2);
	// A wave holds at most an eighth of the operator budget (spec 099 D9), as BuildPassMapInRanges' waves: a range's
	// cache blocks, two more
	// where it does not start or end on one; a range that alone would pass it is shrunk.
	const uint64_t budget = mssql::OperatorBudget(context) / 8;
	const uint64_t per_range = range_bytes + 2 * block;
	if (per_range > budget) {
		range_bytes = budget > 2 * block ? budget - 2 * block : block;
		in_flight = 1;
	} else {
		in_flight = std::max<size_t>(1, std::min<size_t>(in_flight, static_cast<size_t>(budget / per_range)));
	}
	const std::atomic<bool> *stop = sweep_stop;
	const PassSearch::SweepFetch fetch = [serial, stop](const RandomAccess &file,
														const std::vector<std::pair<uint64_t, uint64_t>> &ranges) {
		std::shared_ptr<void> none;
		if (stop && stop->load(std::memory_order_relaxed)) {
			throw SweepStopped();  // once a wave: the scan that asked for it ended (task 10, item 5)
		}
		size_t number = 0;
		const StatementFiles *files = StatementFilesOf(file, number);
		if (files && files->Context().IsInterrupted()) {
			throw InterruptException();	 // once a wave, a local file's sweep too
		}
		// Held only where the walks read them again from DuckDB's external file cache: elsewhere they read the file
		// once themselves.
		if (!files || !files->Source().IsRemote(number) || !files->Source().KeepsReads(files->Context(), number)) {
			return none;
		}
		// The cache's own block for this file: a piece across two would be fetched side by side.
		const uint64_t piece_block =
			ExternalFileCache::Get(files->Context()).GetCacheMaxBlockSize(files->Source().Path(number));
		// In pieces of one cache block, at its offsets: each piece comes back as the cache's block, held, not copied
		// (a piece across two blocks would be copied, and the blocks let go).
		std::vector<ByteRange> wanted_ranges;
		for (const auto &r : ranges) {
			for (uint64_t at = r.first; at < r.first + r.second;) {
				const uint64_t piece_end = std::min(r.first + r.second, (at / piece_block + 1) * piece_block);
				ByteRange b;
				b.family = static_cast<uint32_t>(number);
				b.offset = at;
				b.length = piece_end - at;
				wanted_ranges.push_back(b);
				at = piece_end;
			}
		}
		if (wanted_ranges.empty()) {
			return none;
		}
		CoalescePolicy policy;
		policy.max_gap = 0;
		policy.max_length = piece_block;
		// Side by side, one batch; under a serial scope a batch a piece, one after another. Every batch held until the
		// token is dropped.
		auto batches = new std::vector<shared_ptr<FetchBatch>>();
		std::shared_ptr<void> token(
			batches, [](void *held) { delete static_cast<std::vector<shared_ptr<FetchBatch>> *>(held); });
		if (serial) {
			for (const auto &piece : wanted_ranges) {
				if (files->Context().IsInterrupted()) {
					throw InterruptException();
				}
				batches->push_back(make_shared_ptr<FetchBatch>(Coalesce(std::vector<ByteRange>{piece}, policy)));
				files->Source().FetchNow(files->Context(), batches->back());
				try {
					batches->back()->Request(0);
				} catch (...) {
					// A fetch task's error comes back through ErrorData, an interrupt as a plain Exception of its type:
					// asked of the context, it ends the sweep.
					if (files->Context().IsInterrupted()) {
						throw InterruptException();
					}
					break;	// a piece that failed: the walk reads it, and says why; the rest not fetched in vain
				}
			}
		} else {
			batches->push_back(make_shared_ptr<FetchBatch>(Coalesce(wanted_ranges, policy)));
			files->Source().FetchNow(files->Context(), batches->back());
		}
		return token;
	};
	bool swept = false;
	bool logged = false;
	for (const IndexedPass *pass : targets) {
		try {
			swept = pass->search->Sweep(range_bytes, in_flight, fetch) || swept;
		} catch (SweepStopped &) {
			return swept;  // the pass left unswept, not given up: a later statement may sweep it
		} catch (OrderBroken &) {
			// Given up by the sweep: the searches meet the break where they read, and give the pass up there. (A
			// differential's set at odds with the pass they would not meet: it is marked refuted, and they ask that.)
		} catch (InterruptException &) {
			throw;
		} catch (FormatError &) {
			pass->search->GiveUpSweep();  // the read that meets it names it, as a warm-up's
		} catch (std::exception &e) {
			ErrorData data(e);
			const auto type = data.Type();
			// An interrupt that came back through a fetch's or a walk's ErrorData is a plain Exception of its type: it
			// ends the sweep, the pass not given up.
			if (type == ExceptionType::INTERRUPT || context.IsInterrupted()) {
				throw InterruptException();
			}
			// Not tried again: a statement would read the pass to the failure every time. The reads that follow read
			// what they need, and say what fails there (as a warm-up's errors are left). The first logged, a log that
			// fails failing nothing (ReportWarmUpErrors' rule).
			pass->search->GiveUpSweep();
			if (!logged && type != ExceptionType::IO && type != ExceptionType::HTTP) {
				logged = true;
				try {
					DUCKDB_LOG_WARNING(
						context, "mssql backup: a sweep gave up (its reads are left to the reads that follow): %s",
						data.RawMessage());
				} catch (...) {
				}
			}
		}
	}
	return swept;
}

bool SweepWherePays(const PageIndex &index, const std::vector<ExtentId> &wanted) {
	if (!WarmUpsPay()) {
		return false;
	}
	// The statement's context through its files: none bound, nothing to sweep through (a gate that says yes without
	// them, as a test's does).
	const std::vector<const FileBinding *> bindings = BindFiles::Current();
	if (bindings.empty() || !bindings.back()->files) {
		return false;
	}
	try {
		return SweepSearchedPasses(bindings.back()->files->Context(), index, &wanted);
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &e) {
		// PassSweeper's contract, which WarmUnits -- DuckDB-free, it cannot name an interrupt -- takes on its word:
		// nothing escapes but an interrupt (the review of #736). A debug build says where it does not hold.
#ifdef DEBUG
		throw InternalException("backup: the sweeper raised what is no interrupt: %s", e.what());
#else
		throw;
#endif
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
