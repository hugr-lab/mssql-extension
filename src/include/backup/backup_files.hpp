//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_files.hpp
//
// Spec 085 D9, task 22: what an opened backup reads its files through. An opened backup's parsed
// state -- the chains, the page index and its searches, the allocation bits, the catalog -- can
// outlive a statement (the opened-file cache, an ATTACH); its files cannot: a ByteSource's handles
// keep the opening ClientContext (backup_source.hpp). So the long-lived objects read a family file
// through a BoundFile, which holds the file's name and size only and reads through the statement's
// files bound to the thread (BindFiles), or the backup's own when it was opened for one call.
// [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_lob.hpp"
#include "backup/backup_open_pass.hpp"
#include "backup/backup_source.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace duckdb {
class ClientContext;

namespace mssql {
namespace backup {

//! A backup's files as one statement opened them: its ByteSource and an access per file.
class StatementFiles {
public:
	StatementFiles(ClientContext &context, std::unique_ptr<ByteSource> source);

	ClientContext &Context() const {
		return context_;
	}
	ByteSource &Source() const {
		return *source_;
	}
	const SourceAccess &Access(size_t file) const {
		return *accesses_[file];
	}
	//! The source's file whose path is `path`, or FileCount() when none is.
	size_t FileOf(const std::string &path) const;
	//! Spec 097 task 5: the head and tail of each remote file of `files` -- what reading a file's headers reads
	//! first, the media header and the end (a container's chain end and seek index) -- fetched side by side into the
	//! file layer's cache: one round trip where they took two, one after the other (an open at 100 ms each way:
	//! HEAD + head + tail 0.65 s). Called where the headers are about to be read (FillHeaders, a history's files),
	//! not for a statement over an opened backup it finds cached, which reads neither. Not one after another (under
	//! max_threads 1, DuckDB's threads 1: the header reads fetch them in turn) nor for a file whose reads nothing
	//! keeps (KeepsReads: the review of #725). A failed fetch is the reads' to say.
	void FetchEdges(const std::vector<size_t> &files) const;
	//! Whether what these files read is kept for the reads that follow: every file's, as ByteSource::KeepsReads
	//! decides (a local file's by the OS's page cache, a remote one's where DuckDB's external file cache serves it).
	bool KeepsReads() const;

private:
	//! ByteSource::KeepsReads of file `file` of the source.
	bool Kept(size_t file) const;

	ClientContext &context_;
	std::unique_ptr<ByteSource> source_;
	std::vector<std::unique_ptr<SourceAccess>> accesses_;
};

//! Which statement files one opened backup reads: for each of the backup's files (its number in the
//! backup, BoundFile::Number) the file of `files` that is it.
struct FileBinding {
	uint64_t backup = 0;
	const StatementFiles *files = nullptr;
	std::vector<size_t> file_of;
	//! Task 24: a differential's binding names its full's too, so one BindFiles binds both.
	const FileBinding *also = nullptr;
};

//! Binds `binding` to this thread for the scope's life: a BoundFile of its backup read on the thread
//! reads through it. Scopes nest (a scan of one backup inside a call of another); the innermost
//! binding of a backup wins.
class BindFiles {
public:
	explicit BindFiles(const FileBinding &binding);
	~BindFiles();
	//! The bindings in scope on this thread, outermost first (RunOnAsyncPool binds them again on its threads).
	static std::vector<const FileBinding *> Current();
	BindFiles(const BindFiles &) = delete;
	BindFiles &operator=(const BindFiles &) = delete;

private:
	const FileBinding &binding_;
	const BindFiles *previous_;
	friend class BoundFile;
};

//! Spec 097 D8: RunSideBySide's runner (registered at load): `jobs` as AsyncTasks on DuckDB's ASYNC pool, run side
//! by side with the calling thread (ExecuteTasksSynchronously, the innermost binding's statement's context), each
//! job's thread bound to the calling thread's files (BindFiles::Current), the bindings ended innermost first. With
//! no files bound, or DuckDB's threads 1: one after another on the calling thread.
void RunOnAsyncPool(std::vector<std::function<void()>> &jobs);
//! Spec 097 task 4 part 2, task 5: test-only, MSSQL_TEST_BACKUP_READ_AHEAD=1 -- a local file read ahead as a remote one
//! is (the scan's units, a log tail read in order), so the backup SQL tests run through the read-ahead
//! (make test-backup-read-ahead, a CI lane).
bool ReadsAheadLocally();
//! Spec 097 task 10 (1): the read-ahead of a value's or a blob's leaves for the walks over `store` on this statement
//! (RecordStager::ReadLeavesAhead, the columnstore's RowgroupReader): a value of three cache blocks or more, its leaves
//! a window at a time, as BoundFile::ReadInOrder's wave but every thread's at once a sixteenth of memory_limit at most.
//! Its read: the extents a window's leaves lie in, each once, cut into runs read side by side (RunSideBySide: DuckDB's
//! ASYNC pool, each run's thread bound to the calling thread's files), a run's extents located and read in turn as the
//! decode locates them and not decoded (PageStore::PrefetchExtent), kept for the walk by DuckDB's external file cache.
//! It fails nothing -- the walk meets its errors again (FetchAhead) -- and a run stops at an interrupt. Its runs and
//! its window follow DuckDB's threads, or the call's `max_threads` where fewer (0: none asked). Where it pays is the
//! caller's to decide. `said_error`: the latch its reads share with the scan's others (FetchAhead), its own if none.
LobLeavesAhead LeavesAheadFor(ClientContext &context, const PageStore &store, idx_t max_threads = 0,
							  std::shared_ptr<std::atomic<bool>> said_error = nullptr);
//! LeavesAheadFor's read by itself: the extents `pages` lie in read ahead side by side, in `runs` jobs at most (0: as
//! many as DuckDB's threads allow), each once; how many were read (none for a single extent, the reader's own read, nor
//! for one whose pages are all recovered). What fails is the reader's to meet; of a call's errors that are no damage,
//! I/O or interrupt the first is logged (ReportWarmUpErrors), of all the calls that share `said_error` one.
uint64_t FetchAhead(ClientContext &context, const PageStore &store, const std::vector<PagePointer> &pages,
					size_t runs = 0, std::atomic<bool> *said_error = nullptr);
//! Spec 097 task 5: WarmUpsPay's gate (registered at load) -- files bound on the calling thread, DuckDB's threads more
//! than 1 (RunOnAsyncPool reads side by side) and every bound binding's files' reads kept (KeepsReads).
bool StatementWarmUpsPay();
//! Spec 090 C3: whether pages a statement is about to read one at a time (a table's redo) are worth fetching ahead side
//! by side: StatementWarmUpsPay, and a file bound on the calling thread is remote (or ReadsAheadLocally, test-only).
bool StatementReadsAheadPay();
//! What such a window fetches at most: 16 ranges of 8 MiB, a sixteenth of the operator budget (as a sweep's), counted
//! in blocks of DuckDB's external file cache, which reads a whole one (2 MiB) for an extent: by the stretches of a data
//! file, each a block's worth of pages, that the window's pages lie in (a compressed backup holds one in less; a
//! striped one, or a differential over its full, may hold one in a block of each file). Two blocks at least.
struct ReadAheadWindow {
	explicit ReadAheadWindow(ClientContext &context);
	uint64_t StretchOf(uint16_t file, uint32_t page) const {
		return (static_cast<uint64_t>(file) << 32) | (page / stretch_pages);
	}
	uint32_t stretch_pages;
	size_t stretches;	  // a window's
	size_t most_at_once;  // what is fetched before any of it is read: a quarter of the budget
};
//! SetWarmUpErrorSink's sink: a warm-up's error that is no damage (FormatError), I/O (DuckDB's IO / HTTP) or
//! interrupt, logged as a WARNING through the calling thread's statement files' context; whether it was (the second
//! review of #725).
bool LogWarmUpError(std::exception_ptr error);

//! One file of an opened backup, as its long-lived objects read it: through the binding of its backup
//! on the reading thread, else through `own` (a backup opened for one call keeps its statement's
//! files, and its objects never outlive them). A read with neither is an internal error: the reader
//! was called outside the statement that bound the files.
class BoundFile final : public RandomAccess {
public:
	BoundFile(uint64_t backup, size_t number, std::string path, uint64_t size, const FileBinding *own);

	uint64_t Size() const override {
		return size_;
	}
	void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override;
	const std::string &Name() const override {
		return path_;
	}
	size_t Number() const {
		return number_;
	}
	//! The statement files this file reads through on this thread, and its file there.
	const StatementFiles &Files(size_t &file) const;
	//! Spec 097 task 5: [from, to) of the file read in order (a log tail; a container's, the bytes of its chain's tail)
	//! read ahead of the reads: two waves, each of up to 16 ranges of 8 MiB and at most a sixteenth of memory_limit,
	//! fetched side by side on DuckDB's ASYNC pool (a TaskExecutor) in pieces of the cache's block and held in DuckDB's
	//! external file cache until the reads pass them -- the next wave fetched while the reads parse this one, so a tail
	//! of terabytes holds two waves whatever its length. A read waits only for its own pieces, in the cache (a block
	//! being fetched is waited for, not fetched again); a wave's failed fetch is dropped, the read meeting it again.
	//! Where it pays: a remote file (a local one's reads cost what fetching them does; test-only,
	//! MSSQL_TEST_BACKUP_READ_AHEAD=1 counts a local one too) whose reads DuckDB's external file cache keeps
	//! (KeepsReads: else each range was fetched twice), not one after another (a serial scope, DuckDB's threads 1).
	//! Else null. Lives in the statement that read it, on the thread whose files are bound; going, it cancels the
	//! fetches not started and waits for the others (at most one piece a thread of the pool).
	std::unique_ptr<InOrderReads> ReadInOrder(uint64_t from, uint64_t to) const override;
	//! Spec 101 part 4: as ReadInOrder, its waves a `readers`-th as long (at least a piece), for a family of a striped
	//! log read beside the others.
	std::unique_ptr<InOrderReads> ReadInOrderAmong(uint64_t from, uint64_t to, uint32_t readers) const override;

private:
	const FileBinding &Binding() const;

	const uint64_t backup_;
	const size_t number_;
	const std::string path_;
	const uint64_t size_;
	const FileBinding *own_;
};

//! A PassMapper for BuildPageIndex that keeps no context: a family whose stream is a BoundFile is
//! scanned in ranges through the statement files it reads on the thread (BuildPassMapInRanges), any
//! other (a container's decoded data set) through BuildPassMap. Kept by the page index for a fallback
//! (task 16c), which then runs in whatever statement reads the index.
PassMapper BoundPassMapper(const PassScanOptions &options = PassScanOptions());

//! Spec 097 task 6 (*Many tables*): the sweepable passes of `index` (PageIndex::SweepablePasses: its own and its
//! full's) swept (PassSearch::Sweep): read whole as waves of 8 MiB ranges, each wave fetched through the statement's
//! files and held while its ranges are walked side by side -- in pieces of one cache block each, so each piece is a
//! cache block held, not a copy -- where DuckDB's external file cache keeps a remote file's reads. A wave holds at most
//! an eighth of `memory_limit`, as BuildPassMapInRanges' waves do. `wanted` null: every such pass (the setting, the
//! ATTACH option), a local file's too, but not a remote file's whose reads nothing keeps (KeepsReads: read whole, kept
//! by nothing; a WARNING once a pass, noted where the log takes it: NoteSweepSkipped); else the automatic sweep: a
//! remote file's passes that SweepWanted(`wanted`).
//! Under max_threads 1 or DuckDB's threads 1 (only an explicit sweep: the automatic one waits for warm-ups that pay) a
//! wave is one range, its pieces fetched one after another and its walk on the calling thread: one request at a time.
//! Nothing fails here but an interrupt (asked once a wave -- up to 16 ranges, ~128 MiB, none asked inside a range's
//! walk -- and at each piece fetched one after another), which ends the caller's open: a pass whose sweep fails
//! is given up (GiveUpSweep) and left to its searches, the first error that is neither a format error, I/O nor HTTP
//! logged as a WARNING. True when a pass was swept.
bool SweepSearchedPasses(ClientContext &context, const PageIndex &index, const std::vector<ExtentId> *wanted = nullptr);
//! Spec 097 task 6: the PassSweeper (SetPassSweeper) -- the automatic sweep where warm-ups pay (WarmUpsPay: files
//! bound, side by side and not under a serial scope, every file's reads kept).
bool SweepWherePays(const PageIndex &index, const std::vector<ExtentId> &wanted);

//! Spec 097 task 10 (5, A): while it lives, a sweep this thread asks for (SweepSearchedPasses) stops at its next wave
//! once `stop` is set -- a scan's sweep run in the background, its scan ended --, the pass left unswept, not given up.
class SweepStopScope {
public:
	explicit SweepStopScope(const std::atomic<bool> *stop);
	~SweepStopScope();
	SweepStopScope(const SweepStopScope &) = delete;
	SweepStopScope &operator=(const SweepStopScope &) = delete;

private:
	const std::atomic<bool> *previous_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
