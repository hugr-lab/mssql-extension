#include "backup/backup_files.hpp"

#include <algorithm>

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parallel/callback_async_task.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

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

bool LogWarmUpError(std::exception_ptr error) {
	const std::vector<const FileBinding *> bindings = BindFiles::Current();
	if (!error || bindings.empty() || !bindings.back()->files) {
		return false;
	}
	ErrorData data;
	try {
		std::rethrow_exception(error);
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

PassMapper BoundPassMapper(const PassScanOptions &options) {
	return [options](const RandomAccess &stream, uint64_t offset, uint64_t length, uint32_t number) {
		auto bound = dynamic_cast<const BoundFile *>(&stream);
		if (!bound) {
			return BuildPassMap(stream, offset, length, number);
		}
		size_t file = 0;
		const auto &files = bound->Files(file);
		return BuildPassMapInRanges(files.Context(), files.Source(), file, offset, length, number, options);
	};
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
