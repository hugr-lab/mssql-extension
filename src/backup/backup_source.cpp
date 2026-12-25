#include "backup/backup_source.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/open_file_info.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parallel/callback_async_task.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/storage/external_file_cache/external_file_cache.hpp"

#include "backup/backup_bytes.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <unordered_map>

namespace duckdb {
namespace mssql {
namespace backup {

ByteReader FetchedRange::Reader(const ByteRange &inner, const char *what) const {
	if (inner.family != range_.family || inner.offset < range_.offset || inner.offset > range_.End() ||
		inner.length > range_.End() - inner.offset) {
		throw InternalException("backup: a range read outside the request that fetched it");
	}
	return ByteReader(data_ + (inner.offset - range_.offset), inner.length, what, inner.offset);
}

FetchBatch::FetchBatch(CoalescePlan plan_p) : plan_(std::move(plan_p)) {
	const size_t n = plan_.requests.size();
	fetched_.resize(n);
	errors_.resize(n);
	format_errors_.resize(n);
	done_.assign(n, false);
	size_t wanted = plan_.empty.size();
	for (const auto &request : plan_.requests) {
		wanted += request.members.size();
	}
	request_of_.assign(wanted, static_cast<size_t>(-1));
	for (size_t i = 0; i < n; i++) {
		for (size_t member : plan_.requests[i].members) {
			if (member >= request_of_.size()) {
				throw InternalException("backup: a fetch plan whose members are not 0..n-1");
			}
			request_of_[member] = i;
		}
	}
}

const FetchedRange &FetchBatch::Request(size_t i) const {
	lock_guard<mutex> guard(lock_);
	if (i >= fetched_.size()) {
		throw InternalException("backup: fetch request %llu of %llu", (unsigned long long)i,
								(unsigned long long)fetched_.size());
	}
	if (!format_errors_[i].empty()) {
		throw FormatError(format_errors_[i]);
	}
	if (errors_[i].HasError()) {
		errors_[i].Throw();
	}
	if (!done_[i]) {
		throw InternalException("backup: a fetch request read before its task ran");
	}
	return fetched_[i];
}

size_t FetchBatch::RequestOf(size_t member) const {
	if (member >= request_of_.size() || request_of_[member] == static_cast<size_t>(-1)) {
		throw InternalException("backup: range %llu is in no fetch request (an empty range has no bytes)",
								(unsigned long long)member);
	}
	return request_of_[member];
}

//! What a glob's listing says of `file` (ListedFile::listed).
static std::string ListedAs(const OpenFileInfo &file) {
	if (!file.extended_info || !FileSystem::IsRemoteFile(file.path)) {
		return std::string();
	}
	const auto &options = file.extended_info->options;
	std::string listed;
	for (const char *option : {"etag", "file_size", "last_modified"}) {
		auto it = options.find(option);
		const bool found = it != options.end() && !it->second.IsNull();
		if (!found && std::string(option) != "last_modified") {
			return std::string();
		}
		listed += (found ? it->second.ToString() : std::string()) + '\x1e';
	}
	return listed;
}

vector<std::string> ByteSource::Expand(ClientContext &context, const vector<std::string> &paths) {
	vector<std::string> expanded;
	for (auto &file : List(context, paths)) {
		expanded.push_back(std::move(file.path));
	}
	return expanded;
}

vector<ByteSource::ListedFile> ByteSource::List(ClientContext &context, const vector<std::string> &paths,
												std::set<std::string> *globs) {
	if (paths.empty()) {
		throw InvalidInputException("mssql backup: no file given");
	}
	auto &fs = FileSystem::GetFileSystem(context);
	vector<ListedFile> expanded;
	for (const auto &path : paths) {
		// A path with glob characters that names a file is that file (a name the history found, such as
		// `sales[1].bak`, opened again), else a glob.
		if (FileSystem::HasGlob(path) && ((globs && globs->count(path)) || !fs.FileExists(path))) {
			auto matches = fs.GlobFiles(path, FileGlobOptions::ALLOW_EMPTY);
			if (matches.empty()) {
				throw IOException("mssql backup: no file matches \"%s\"", path);
			}
			vector<ListedFile> files;
			for (auto &match : matches) {
				files.push_back({match.path, ListedAs(match)});
			}
			std::sort(files.begin(), files.end(),
					  [](const ListedFile &a, const ListedFile &b) { return a.path < b.path; });
			expanded.insert(expanded.end(), files.begin(), files.end());
			if (globs) {
				globs->insert(path);
			}
		} else {
			expanded.push_back({path, std::string()});
		}
	}
	std::set<std::string> seen;
	for (const auto &file : expanded) {
		if (!seen.insert(file.path).second) {
			throw InvalidInputException("mssql backup: \"%s\" is given twice", file.path);
		}
	}
	return expanded;
}

static thread_local int8_t file_validation = -1;

FileValidationScope::FileValidationScope(int8_t validate) : previous_(file_validation) {
	if (validate >= 0) {
		file_validation = validate;
	}
}

FileValidationScope::~FileValidationScope() {
	file_validation = previous_;
}

int8_t CurrentFileValidation() {
	return file_validation;
}

namespace {

struct OpenedFile {
	shared_ptr<CachingFileHandle> handle;
	std::exception_ptr error;  // why its open failed
};

//! Spec 090 C3's speed-ups (PR 3): the remote files this statement opened, by path -- each opened once a statement,
//! every later open of it given the same handle. Over httpfs an open is a HEAD (DuckDB's file cache validates a remote
//! file at every open, its blocks cached or not); a local open costs nothing of the kind, and a local handle holds a
//! descriptor, so local files are never kept (a history of thousands of them is opened a batch at a time, review of
//! #579). Its reads are the handle's own as before (DuckDB's caching handle reads at offsets, from any thread). Of one
//! query number (DuckDB gives each statement its own), cleared as one begins and ends: the next statement opens anew,
//! and its checks (a file changed since it was attached, a key dropped) are asked again. A reader called outside a
//! statement (a C++ caller of the readers) opens its files each time.
//! A failed open of OpenSideBySide is kept until an open of its path takes it -- that open fails with it, as it would
//! have failed, not asking again --; until then OpenSideBySide passes over the path, after it the file is asked again:
//! a file out of reach costs the requests it cost before, not one more for every place that opens it (review of #858).
class QueryFileHandles : public ClientContextState {
public:
	void QueryBegin(ClientContext &) override {
		Clear();
	}
	void QueryEnd(ClientContext &) override {
		Clear();
	}
	void Clear() {
		lock_guard<mutex> guard(lock);
		opened.clear();
	}
	mutex lock;
	idx_t query = MAXIMUM_QUERY_ID;	 // the query `opened` is of
	std::unordered_map<std::string, OpenedFile> opened;
};

//! The query running on `context`, MAXIMUM_QUERY_ID with none.
idx_t RunningQuery(ClientContext &context) {
	if (!context.transaction.HasActiveTransaction()) {
		return MAXIMUM_QUERY_ID;
	}
	return context.transaction.GetActiveQuery();
}

//! The registry of the query running on `context`, null with none.
QueryFileHandles *HandlesOf(ClientContext &context) {
	const idx_t query = RunningQuery(context);
	if (query == MAXIMUM_QUERY_ID) {
		return nullptr;
	}
	auto &handles = *context.registered_state->GetOrCreate<QueryFileHandles>("mssql_backup_query_files");
	lock_guard<mutex> guard(handles.lock);
	if (handles.query != query) {
		handles.opened.clear();	 // another query's
		handles.query = query;
	}
	return &handles;
}

//! Kept for the query: a remote path that is no pattern.
bool Keepable(const std::string &path) {
	return FileSystem::IsRemoteFile(path) && !FileSystem::HasGlob(path);
}

//! A kept handle's key: its path and how it was validated (PR 3b) -- a statement that opens one file both ways (two
//! catalogs of it) keeps each open as it asked.
std::string KeyOf(const std::string &path, int8_t validate) {
	return validate < 0 ? path : path + (validate ? "\n1" : "\n0");
}

OpenedFile OpenOne(ClientContext &context, const std::string &path, int8_t validate) {
	OpenedFile out;
	try {
		OpenFileInfo info(path);
		if (validate >= 0) {
			// PR 3b: DuckDB's per-file override of validate_external_file_cache (ExternalFileCacheUtil).
			info.extended_info = make_shared_ptr<ExtendedOpenFileInfo>();
			info.extended_info->options["validate_external_file_cache"] = Value::BOOLEAN(validate == 1);
		}
		out.handle =
			shared_ptr<CachingFileHandle>(CachingFileSystem::Get(context)
											  .OpenFile(QueryContext(context), info, FileFlags::FILE_FLAGS_READ)
											  .release());
	} catch (...) {
		out.error = std::current_exception();
	}
	return out;
}

//! `paths` opened side by side on DuckDB's ASYNC pool, each failure caught as its own; one after another under
//! DuckDB's threads 1 or a serial scope (max_threads := 1: IsSerialSideBySide, as the reads' side by side).
vector<OpenedFile> OpenAll(ClientContext &context, const vector<std::string> &paths, int8_t validate) {
	vector<OpenedFile> results(paths.size());
	if (paths.size() <= 1 || IsSerialSideBySide() || TaskScheduler::GetScheduler(context).NumberOfThreads() <= 1) {
		for (size_t i = 0; i < paths.size(); i++) {
			results[i] = OpenOne(context, paths[i], validate);
		}
		return results;
	}
	vector<unique_ptr<AsyncTask>> tasks;
	auto *out = &results;
	auto *names = &paths;
	ClientContext *ctx = &context;
	for (size_t i = 0; i < paths.size(); i++) {
		// The caller's validation, not the pool thread's scope.
		tasks.push_back(make_uniq<CallbackAsyncTask>(
			[out, names, ctx, i, validate]() { (*out)[i] = OpenOne(*ctx, (*names)[i], validate); }));
	}
	auto result = AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
	result.ExecuteTasksSynchronously(context);
	return results;
}

}  // namespace

void ByteSource::OpenSideBySide(ClientContext &context, const vector<std::string> &paths) {
	auto *registry = HandlesOf(context);
	if (!registry) {
		return;	 // no query running: each open opens its file, as before
	}
	auto &handles = *registry;
	const int8_t validate = CurrentFileValidation();
	vector<std::string> todo;
	{
		lock_guard<mutex> guard(handles.lock);
		std::set<std::string> seen;
		for (const auto &path : paths) {
			if (!Keepable(path) || !seen.insert(path).second) {
				continue;
			}
			// One with an entry is passed over, a failure too: it waits for the open it is of (review of #858).
			if (!handles.opened.count(KeyOf(path, validate))) {
				todo.push_back(path);
			}
		}
	}
	if (todo.empty()) {
		return;
	}
	auto results = OpenAll(context, todo, validate);
	lock_guard<mutex> guard(handles.lock);
	if (handles.query != RunningQuery(context)) {
		return;	 // the query ended meanwhile: nothing kept
	}
	for (size_t i = 0; i < todo.size(); i++) {
		auto &kept = handles.opened[KeyOf(todo[i], validate)];
		if (!kept.handle) {	 // one opened meanwhile stays
			kept = std::move(results[i]);
		}
	}
}

void ByteSource::ForgetFailures(ClientContext &context, const vector<std::string> &paths) {
	auto *handles = HandlesOf(context);
	if (!handles) {
		return;
	}
	lock_guard<mutex> guard(handles->lock);
	for (const auto &path : paths) {
		auto it = handles->opened.find(KeyOf(path, CurrentFileValidation()));
		if (it != handles->opened.end() && !it->second.handle) {
			handles->opened.erase(it);
		}
	}
}

unique_ptr<ByteSource> ByteSource::OpenFiles(ClientContext &context, const vector<std::string> &paths,
											 const std::function<bool(const std::string &path)> *removed,
											 vector<std::string> *gone) {
	// A folder's listing, or a registry, gave the names: one gone meanwhile is not taken for a pattern of others.
	const auto expanded = removed ? paths : Expand(context, paths);
	auto source = make_uniq<ByteSource>();
	source->cache_ = &ExternalFileCache::Get(context);
	source->db_ = context.db.get();
	// Spec 090 C3's speed-ups (PR 3): side by side -- a striped set's families, a history's batch --, a remote file's
	// handle kept for the query taken, its kept failure taken as this open's (not asked again). A history's listing
	// (`removed`) keeps nothing for the query: its batch is opened, read and let go, as it was (review of #579).
	auto *handles = removed ? nullptr : HandlesOf(context);
	const int8_t validate = CurrentFileValidation();
	vector<OpenedFile> got(expanded.size());
	vector<size_t> todo;
	vector<std::string> todo_paths;
	{
		unique_ptr<lock_guard<mutex>> guard;
		if (handles) {
			guard.reset(new lock_guard<mutex>(handles->lock));
		}
		for (size_t i = 0; i < expanded.size(); i++) {
			if (handles && Keepable(expanded[i])) {
				auto it = handles->opened.find(KeyOf(expanded[i], validate));
				if (it != handles->opened.end()) {
					got[i] = it->second;
					if (!got[i].handle) {
						handles->opened.erase(it);	// a failure is taken once: the next open asks again
					}
					continue;
				}
			}
			todo.push_back(i);
			todo_paths.push_back(expanded[i]);
		}
	}
	auto results = OpenAll(context, todo_paths, validate);
	for (size_t k = 0; k < todo.size(); k++) {
		got[todo[k]] = results[k];
	}
	if (handles) {
		lock_guard<mutex> guard(handles->lock);
		if (handles->query == RunningQuery(context)) {
			for (size_t k = 0; k < todo.size(); k++) {
				if (results[k].handle && Keepable(todo_paths[k])) {
					auto &kept = handles->opened[KeyOf(todo_paths[k], validate)];
					if (!kept.handle) {	 // one opened meanwhile stays, a failure does not
						kept = results[k];
					}
				}
			}
		}
	}
	for (size_t i = 0; i < expanded.size(); i++) {
		const auto &path = expanded[i];
		File file;
		file.path = path;
		try {
			if (got[i].error) {
				std::rethrow_exception(got[i].error);
			}
			file.handle = got[i].handle;
		} catch (std::exception &e) {
			// Asked only when the open failed, and never of an interrupt: a file still there fails as it failed.
			if (!removed || ErrorData(e).Type() == ExceptionType::INTERRUPT || !(*removed)(path)) {
				throw;
			}
			gone->push_back(path);
			continue;
		}
		file.size = file.handle->GetFileSize();
		source->files_.push_back(std::move(file));
	}
	return source;
}

unique_ptr<ByteSource> ByteSource::Open(ClientContext &context, const vector<std::string> &paths) {
	return OpenFiles(context, paths, nullptr, nullptr);
}

unique_ptr<ByteSource> ByteSource::Open(ClientContext &context, const vector<std::string> &paths,
										const std::function<bool(const std::string &path)> &removed,
										vector<std::string> &gone) {
	return OpenFiles(context, paths, &removed, &gone);
}

const std::string &ByteSource::Path(size_t file) const {
	return files_.at(file).path;
}

uint64_t ByteSource::FileSize(size_t file) const {
	return files_.at(file).size;
}

std::string ByteSource::VersionTag(size_t file) const {
	auto &handle = *files_.at(file).handle;
	auto tag = handle.GetVersionTag();
	if (!tag.empty()) {
		return tag;
	}
	const auto micros = Timestamp::GetEpochMicroSeconds(handle.GetLastModifiedTime());
	// A file system that gives neither: no version to tell an overwritten file by.
	return micros == 0 ? std::string() : std::to_string(micros);
}

int64_t ByteSource::LastModified(size_t file) const {
	return Timestamp::GetEpochMicroSeconds(files_.at(file).handle->GetLastModifiedTime());
}

bool ByteSource::IsRemote(size_t file) const {
	return files_.at(file).handle->IsRemoteFile();
}

bool ByteSource::Validates(size_t file) const {
	return files_.at(file).handle->Validate();
}

bool ByteSource::KeepsReads(ClientContext &context, size_t file) const {
	const File &f = files_.at(file);
	CachingFileHandle &handle = *f.handle;
	if (!handle.IsRemoteFile()) {
		return true;  // the OS's page cache: a mounted share's latency too, which a warm-up hides
	}
	auto &cache = ExternalFileCache::Get(context);
	if (!cache.IsEnabled() || !cache.ShouldCacheFile(f.path) || handle.IsCacheReuseProhibited()) {
		return false;
	}
	if (!handle.Validate()) {
		return true;
	}
	// A validating handle opened its file when it was made: no request here.
	auto file_handle = handle.GetFileHandle();
	const auto until = file_handle->file_system.GetCacheValidUntil(*file_handle);
	if (until) {
		return Timestamp::GetCurrentTimestamp() < *until;
	}
	return !VersionTag(file).empty();
}

void ByteSource::Check(const ByteRange &range, const char *what) const {
	if (range.family >= files_.size()) {
		throw InternalException("backup: file %llu of %llu", (unsigned long long)range.family,
								(unsigned long long)files_.size());
	}
	const auto &file = files_[range.family];
	if (range.offset > file.size || range.length > file.size - range.offset) {
		throw FormatError("backup file \"" + file.path + "\": " + what + " at offset " + std::to_string(range.offset) +
						  " (" + std::to_string(range.length) + " bytes) runs past the end of the " +
						  std::to_string(file.size) + "-byte file");
	}
}

FetchedRange ByteSource::Fetch(CachingFileHandle &handle, const std::string &path, const ByteRange &range,
							   uint64_t piece, bool aligned) {
	FetchedRange fetched;
	fetched.range_ = range;
	if (range.length == 0) {
		return fetched;
	}
	const bool split = piece > 0 && (aligned ? range.offset / piece != (range.offset + range.length - 1) / piece
											 : range.length > piece);
	if (split) {
		// One request after another (the review of #733), into one contiguous copy, allocated by the buffer manager's
		// allocator so it is counted, as a range across the cache's blocks already was.
		fetched.copy_ = handle.GetBufferAllocator().Allocate(range.length);
		for (uint64_t at = range.offset; at < range.offset + range.length;) {
			const uint64_t step_end = aligned ? (at / piece + 1) * piece : at + piece;
			const uint64_t end = std::min<uint64_t>(range.offset + range.length, step_end);
			ByteRange part_range = range;
			part_range.offset = at;
			part_range.length = end - at;
			FetchedRange part = Fetch(handle, path, part_range);
			std::memcpy(fetched.copy_.get() + (at - range.offset), part.data_, part_range.length);
			at = end;
		}
		fetched.data_ = fetched.copy_.get();
		fetched.size_ = range.length;
		return fetched;
	}
	fetched.group_ = handle.Read(range.length, range.offset);
	const auto &handles = fetched.group_.GetHandles();
	uint64_t total = 0;
	for (const auto &piece : handles) {
		total += piece.length;
	}
	if (total != range.length) {
		// The file is shorter than it was at open (rewritten, truncated): a named error, not the
		// group's internal one.
		throw FileChangedError("backup file \"" + path + "\": a read of " + std::to_string(range.length) +
							   " bytes at offset " + std::to_string(range.offset) + " returned " +
							   std::to_string(total) + ": the file changed while it was open");
	}
	if (handles.size() == 1) {
		fetched.data_ = fetched.group_.Ptr();
	} else {
		// The cache returned the range in pieces (it crosses its blocks): one contiguous copy,
		// allocated by the buffer manager's allocator so it is counted.
		fetched.copy_ = handle.GetBufferAllocator().Allocate(range.length);
		fetched.group_.CopyTo(fetched.copy_.get(), range.length);
		fetched.group_ = FileBufferHandleGroup();
		fetched.data_ = fetched.copy_.get();
	}
	fetched.size_ = range.length;
	return fetched;
}

FetchedRange ByteSource::Read(const ByteRange &range, const char *what) {
	Check(range, what);
	const File &file = files_[range.family];
	bool aligned = false;
	const uint64_t piece = SerialPiece(file.path, aligned);
	return Fetch(*file.handle, file.path, range, piece, aligned);
}

uint64_t ByteSource::SerialPiece(const std::string &path, bool &aligned) const {
	if (!cache_ || !db_ || !(IsSerialSideBySide() || TaskScheduler::GetScheduler(*db_).NumberOfThreads() <= 1) ||
		!cache_->ShouldCacheFile(path)) {
		return 0;
	}
	aligned = cache_->IsEnabled();
	return cache_->GetCacheMaxBlockSize(path);
}

vector<unique_ptr<AsyncTask>> ByteSource::FetchTasks(const shared_ptr<FetchBatch> &batch) {
	{
		lock_guard<mutex> guard(batch->lock_);
		if (batch->scheduled_) {
			// A second run would overwrite ranges a caller may still hold from Request().
			throw InternalException("backup: a fetch batch scheduled twice");
		}
		batch->scheduled_ = true;
	}
	vector<unique_ptr<AsyncTask>> tasks;
	const auto &requests = batch->Plan().requests;
	for (size_t i = 0; i < requests.size(); i++) {
		const auto &range = requests[i].range;
		Check(range, "a coalesced read");
		// The task holds the batch (and so the buffers it fills) and the file's handle, so it does
		// not depend on the caller's frame or the source; it must not outlive the ClientContext.
		auto handle = files_[range.family].handle;
		auto path = files_[range.family].path;
		tasks.push_back(make_uniq<CallbackAsyncTask>(
			[batch, i, range, handle, path]() {
				FetchedRange fetched;
				ErrorData error;
				std::string format_error;
				try {
					fetched = Fetch(*handle, path, range);
				} catch (FormatError &e) {
					format_error = e.what();
				} catch (std::exception &e) {
					error = ErrorData(e);
				}
				lock_guard<mutex> guard(batch->lock_);
				batch->fetched_[i] = std::move(fetched);
				batch->errors_[i] = std::move(error);
				batch->format_errors_[i] = std::move(format_error);
				batch->done_[i] = true;
			},
			range.length));
	}
	return tasks;
}

void ByteSource::FetchNow(ClientContext &context, const shared_ptr<FetchBatch> &batch) {
	auto tasks = FetchTasks(batch);
	if (tasks.empty()) {
		return;
	}
	auto result = AsyncResult::FromTasks(std::move(tasks), TaskSchedulerType::ASYNC);
	result.ExecuteTasksSynchronously(context);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
