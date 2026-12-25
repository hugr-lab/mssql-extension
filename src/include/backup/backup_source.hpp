//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_source.hpp
//
// Spec 085 task 2, D3 / D3a: the backup's files -- every family (stripe) of one media set --
// read through DuckDB's file system only, so s3://, https://, az:// and the rest work with the
// user's DuckDB secrets. Reads are byte ranges through CachingFileSystem (a remote file's ranges
// are cached in buffer-managed blocks, D17), coalesced (backup_ranges) and fetched either
// synchronously or as AsyncTasks for DuckDB's ASYNC I/O pool. The parsers above take the
// fetched bytes as ByteReader spans and never see DuckDB (D15). [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>

#include "backup/backup_bytes.hpp"
#include "backup/backup_ranges.hpp"

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/storage/external_file_cache/caching_file_system.hpp"
#include "duckdb/storage/external_file_cache/file_buffer_handle_group.hpp"

#include <set>
#include <string>

namespace duckdb {
class ClientContext;
class DatabaseInstance;
class ExternalFileCache;

namespace mssql {
namespace backup {

//! Bytes fetched from one family file, contiguous, pinned while this object lives: the cache's
//! buffers when they hold the range in one piece, else a copy in a buffer-manager allocation
//! (so it is counted against memory_limit too).
class FetchedRange {
public:
	FetchedRange() = default;
	FetchedRange(FetchedRange &&) = default;
	FetchedRange &operator=(FetchedRange &&) = default;

	const uint8_t *Data() const {
		return data_;
	}
	size_t Size() const {
		return size_;
	}
	const ByteRange &Range() const {
		return range_;
	}
	//! True when the cache returned the range in pieces and this holds a contiguous copy.
	bool Copied() const {
		return copy_.get() != nullptr;
	}
	//! The bytes as a span for the parsers; errors name `what` at the file offset.
	ByteReader Reader(const char *what) const {
		return ByteReader(data_, size_, what, range_.offset);
	}
	//! The bytes of `inner` (which this range contains) as a span.
	ByteReader Reader(const ByteRange &inner, const char *what) const;

private:
	friend class ByteSource;

	ByteRange range_;
	const uint8_t *data_ = nullptr;
	size_t size_ = 0;
	FileBufferHandleGroup group_;
	AllocatedData copy_;
};

//! The requests of one CoalescePlan, filled by the fetch tasks; each request's bytes, or the
//! error that stopped it, are read back after the tasks ran.
class FetchBatch {
public:
	explicit FetchBatch(CoalescePlan plan_p);

	const CoalescePlan &Plan() const {
		return plan_;
	}
	//! The fetched bytes of request `i`; rethrows the error its fetch hit.
	const FetchedRange &Request(size_t i) const;
	//! The request holding wanted range `member`, and where it lies in it (set up by the plan).
	size_t RequestOf(size_t member) const;

private:
	friend class ByteSource;

	CoalescePlan plan_;
	vector<FetchedRange> fetched_;
	vector<ErrorData> errors_;
	//! A task's FormatError, kept as one: ErrorData would rethrow it as a DuckDB Exception, past
	//! every catch (FormatError &) above (a fallback, a file named).
	vector<std::string> format_errors_;
	vector<bool> done_;
	vector<size_t> request_of_;
	bool scheduled_ = false;
	mutable mutex lock_;
};

//! Lifetime: the file handles keep the opening ClientContext's file system and query context
//! (CachingFileHandle reopens through them), so a ByteSource -- and every task it made -- must
//! not outlive the ClientContext that opened it. What outlives a statement (spec 085 D9's
//! opened-file cache, OpenedBackup) keeps the parsed state, not the source: each statement opens its
//! own (StatementFiles) and its reads go through it (BoundFile, backup_files.hpp).
//! Spec 090 C3's speed-ups, PR 3b: how the files opened on this thread are validated -- DuckDB's per-file option
//! `validate_external_file_cache` (OpenFileInfo's extended_info), over the session's setting: -1 not given (the
//! setting), 0 not validated (a file whose blocks DuckDB's file cache holds is read with no request -- over httpfs no
//! HEAD --, its size and version tag the cached ones), 1 validated (VALIDATE_ALL). Set by the call's
//! `validate_external_file_cache :=`, else the ATTACH's option of the backup it names, around what opens its files: a
//! scope of -1 keeps the one around it. Read where files are opened (ByteSource::Open, OpenSideBySide), on the
//! caller's thread, and handed to the opens it runs side by side.
class FileValidationScope {
public:
	explicit FileValidationScope(int8_t validate);
	~FileValidationScope();
	FileValidationScope(const FileValidationScope &) = delete;
	FileValidationScope &operator=(const FileValidationScope &) = delete;

private:
	int8_t previous_;
};
int8_t CurrentFileValidation();

class ByteSource {
public:
	//! The files of `paths`, each a path or a glob (expanded in sorted order; a glob that matches
	//! nothing is an error naming it), opened read-only. Duplicates are refused. The order is the
	//! caller's; which file is which family is the MTF header's to say.
	static unique_ptr<ByteSource> Open(ClientContext &context, const vector<std::string> &paths);
	//! As Open, but a file whose open fails and that `removed` says is no longer there -- asked only then, never
	//! of an interrupt -- is left out and named in `gone` (a history's folder: a file removed between the listing
	//! and its open, spec 090 C1). `paths` are names here, none a pattern, whatever characters they hold.
	static unique_ptr<ByteSource> Open(ClientContext &context, const vector<std::string> &paths,
									   const std::function<bool(const std::string &path)> &removed,
									   vector<std::string> &gone);
	//! `paths` expanded as Open expands them, opening nothing.
	static vector<std::string> Expand(ClientContext &context, const vector<std::string> &paths);
	//! A file as Expand finds it, and what a store's listing says of it: its ETag, size and time in one text, compared
	//! with an earlier listing's only (a version tag may be another thing than the listing's ETag: a GCS generation).
	//! Empty for a path given by name, a local file, and a listing with no ETag or size.
	struct ListedFile {
		std::string path;
		std::string listed;
	};
	//! `globs`: patterns known to name no file of their own, which is not asked again; those expanded are added.
	static vector<ListedFile> List(ClientContext &context, const vector<std::string> &paths,
								   std::set<std::string> *globs = nullptr);
	//! Spec 090 C3's speed-ups (PR 3): the remote ones of `paths` opened for this statement, side by side on DuckDB's
	//! ASYNC pool (one after another under DuckDB's threads 1 or a serial scope), each kept for the statement's later
	//! opens of it (Open takes it, its size and version tag the statement's); a path opened already is not opened
	//! again, a failed open is kept until an open of the path takes it as its own failure (the path is passed over here
	//! until then, asked again after), a pattern is passed over. Over httpfs an open is a HEAD, a round trip: a version
	//! opens its path's backups, the change functions two versions and a step's logs. A local file is opened where it
	//! is read, as before (no request, and its handle a descriptor). Outside a statement, nothing.
	static void OpenSideBySide(ClientContext &context, const vector<std::string> &paths);
	//! The failures kept of `paths` dropped, so a later open asks again: for a caller that opened them ahead, met one
	//! failure and goes on without them.
	static void ForgetFailures(ClientContext &context, const vector<std::string> &paths);

	size_t FileCount() const {
		return files_.size();
	}
	const std::string &Path(size_t file) const;
	uint64_t FileSize(size_t file) const;
	//! The cache key's version: the ETag of a remote file, else its last-modified time (D9); empty when
	//! the file system gives neither (such a file is never cached).
	std::string VersionTag(size_t file) const;
	bool IsRemote(size_t file) const;
	//! Whether the file's size and version tag are its own now; false where the open may answer from DuckDB's file
	//! cache unasked (validate_external_file_cache off).
	bool Validates(size_t file) const;
	//! Its last-modified time in microseconds of the epoch; 0 when the file system gives none.
	int64_t LastModified(size_t file) const;
	//! Whether `file`'s reads are kept for the reads that follow (a warm-up pays only then: spec 097 task 5). A local
	//! file's are, by the OS's page cache. A remote one's are where DuckDB's CachingFileHandle reads through its
	//! external file cache (its CanUseCache, which is private), asked through what it makes public: the cache on and
	//! for this file, reuse not prohibited (an HTTP no-store / private / Vary); validated, a freshness deadline the
	//! file system gives (Cache-Control, Expires) decides whatever the validators, else an ETag or a last-modified
	//! time. Not validated (NO_VALIDATION), CanUseCache asks the cached entry's deadline, which is not public (nor is
	//! whether the handle opened its file, which asking would cost a request there): kept, so a file whose deadline
	//! has passed (a no-cache response) is warmed and its ranges fetched twice. The review of #725.
	bool KeepsReads(ClientContext &context, size_t file) const;

	//! `range`, fetched now on this thread. A range past the file's end is a FormatError naming
	//! the file: a structure in the backup pointed outside it.
	FetchedRange Read(const ByteRange &range, const char *what);

	//! One AsyncTask per request of `batch`, each fetching its range into the batch, for
	//! AsyncResult::FromTasks(…, TaskSchedulerType::ASYNC) or to run in place. A failed fetch is
	//! recorded in the batch, not thrown from the task. A batch is scheduled once.
	vector<unique_ptr<AsyncTask>> FetchTasks(const shared_ptr<FetchBatch> &batch);

	//! Every request of `batch` fetched now, side by side on the caller's thread and the ASYNC
	//! pool (AsyncResult::ExecuteTasksSynchronously): for callers that cannot return BLOCKED.
	void FetchNow(ClientContext &context, const shared_ptr<FetchBatch> &batch);

private:
	struct File {
		std::string path;
		shared_ptr<CachingFileHandle> handle;
		uint64_t size = 0;
	};

	//! The two Opens: `removed` null fails on any file that cannot be opened.
	static unique_ptr<ByteSource> OpenFiles(ClientContext &context, const vector<std::string> &paths,
											const std::function<bool(const std::string &path)> *removed,
											vector<std::string> *gone);

	//! `range` of `path` through `handle`, in requests of at most `piece` bytes one after another where `piece` is not
	//! 0 (SerialPiece): at `piece`'s multiples where `aligned` (DuckDB's cache blocks), else from the range's start.
	static FetchedRange Fetch(CachingFileHandle &handle, const std::string &path, const ByteRange &range,
							  uint64_t piece = 0, bool aligned = false);
	//! Spec 097 task 10 (6): one request at a time where a read would be several at once -- under the serial scope
	//! (SerialSideBySide) or DuckDB's threads 1, a file DuckDB's external file cache serves (ShouldCacheFile: it
	//! fetches the blocks a read misses side by side, and with the cache off splits a read longer than a block alike):
	//! its block (GetCacheMaxBlockSize, read at each fetch), `aligned` where the cache is on. 0: no split (a local
	//! file, which DuckDB reads in one request; a read side by side by design).
	uint64_t SerialPiece(const std::string &path, bool &aligned) const;
	void Check(const ByteRange &range, const char *what) const;

	vector<File> files_;
	//! The opening instance's (Open): they outlive the source, as its handles do.
	const ExternalFileCache *cache_ = nullptr;
	DatabaseInstance *db_ = nullptr;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
