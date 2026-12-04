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

#include "backup/backup_open_pass.hpp"
#include "backup/backup_source.hpp"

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
//! Spec 097 task 5: WarmUpsPay's gate (registered at load) -- files bound on the calling thread, DuckDB's threads more
//! than 1 (RunOnAsyncPool reads side by side) and every bound binding's files' reads kept (KeepsReads).
bool StatementWarmUpsPay();
//! SetWarmUpErrorSink's sink: a warm-up's error that is neither I/O (DuckDB's IO / HTTP) nor an interrupt, logged as
//! a WARNING through the calling thread's statement files' context; whether it was (the second review of #725).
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

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
