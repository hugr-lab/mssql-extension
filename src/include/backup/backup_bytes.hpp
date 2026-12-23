//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_bytes.hpp
//
// Spec 085 task 1: the bounded reads every backup parser makes. A backup file is untrusted
// input (spec 085, Security): every length, offset and count in it is checked against its
// container before use, and a read past a span is a named error, never a crash. DuckDB-free
// (D15), so the parsers' fuzz harnesses run without libduckdb.
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! A backup file that does not parse: a structure out of bounds, a checksum that does not
//! match, a value the format does not allow. The message names the structure and the offset.
class FormatError : public std::runtime_error {
public:
	explicit FormatError(const std::string &message) : std::runtime_error(message), message_(message) {}
	const char *what() const noexcept override {
		return message_.c_str();
	}
	//! `context` appended to the message, the error kept as it was thrown: a reader that names what it was
	//! reading rethrows with `throw;`, so a subclass a caller tells apart (PendingPageError, ZeroCopyError)
	//! stays one (review of #591: a FormatError built anew lost a ZeroCopyError).
	void AddContext(const std::string &context) {
		message_ += context;
	}

private:
	std::string message_;
};

//! A read that returned fewer bytes than the file held when it was opened: the file rewritten or truncated
//! under the reader. A FormatError, so it is reported as one; told apart where a format error is kept for
//! a file's life (OpenedBackup::Fuzzy): this one may not hold the next time (review of #591's follow-up).
class FileChangedError : public FormatError {
public:
	explicit FileChangedError(const std::string &message) : FormatError(message) {}
};

//! A read-only view of `size` bytes at `data`, named `what` for errors, at `base` in the file
//! (so an error names the file offset, not the offset in the view). Every accessor checks its
//! bounds and throws FormatError past them. Little-endian, as everything SQL Server writes
//! except the MTF date. `what` is a string literal (never null): the view keeps the pointer.
//! The signed reads convert the unsigned value, which every supported compiler wraps (two's
//! complement; implementation-defined before C++20, not undefined).
class ByteReader {
public:
	ByteReader(const uint8_t *data, size_t size, const char *what, uint64_t base = 0)
		: data_(data), size_(size), what_(what), base_(base) {}

	size_t Size() const {
		return size_;
	}
	const uint8_t *Data() const {
		return data_;
	}
	const char *What() const {
		return what_;
	}
	uint64_t Base() const {
		return base_;
	}

	//! True when [offset, offset + count) lies inside the view (overflow-safe).
	bool Has(size_t offset, size_t count) const {
		return offset <= size_ && count <= size_ - offset;
	}
	//! Throws unless [offset, offset + count) lies inside the view.
	void Require(size_t offset, size_t count) const {
		if (!Has(offset, count)) {
			ThrowOutOfBounds(offset, count);
		}
	}

	uint8_t U8(size_t offset) const {
		Require(offset, 1);
		return data_[offset];
	}
	uint16_t U16(size_t offset) const {
		Require(offset, 2);
		return static_cast<uint16_t>(data_[offset] | (data_[offset + 1] << 8));
	}
	uint32_t U32(size_t offset) const {
		Require(offset, 4);
		return static_cast<uint32_t>(data_[offset]) | (static_cast<uint32_t>(data_[offset + 1]) << 8) |
			   (static_cast<uint32_t>(data_[offset + 2]) << 16) | (static_cast<uint32_t>(data_[offset + 3]) << 24);
	}
	uint64_t U64(size_t offset) const {
		Require(offset, 8);
		return static_cast<uint64_t>(U32(offset)) | (static_cast<uint64_t>(U32(offset + 4)) << 32);
	}
	int16_t I16(size_t offset) const {
		return static_cast<int16_t>(U16(offset));
	}
	int32_t I32(size_t offset) const {
		return static_cast<int32_t>(U32(offset));
	}
	int64_t I64(size_t offset) const {
		return static_cast<int64_t>(U64(offset));
	}
	//! `count` bytes at `offset`, as a pointer into the view.
	const uint8_t *Bytes(size_t offset, size_t count) const {
		Require(offset, count);
		return data_ + offset;
	}
	//! The `count` bytes at `offset` as a view of their own, named `what`.
	ByteReader Sub(size_t offset, size_t count, const char *what) const {
		Require(offset, count);
		return ByteReader(data_ + offset, count, what, base_ + offset);
	}

	//! A FormatError naming this view, the file offset and `message` (an offset past the view, which
	//! has no file offset, is named as one in the view).
	[[noreturn]] void Fail(size_t offset, const std::string &message) const;

private:
	[[noreturn]] void ThrowOutOfBounds(size_t offset, size_t count) const;

	const uint8_t *data_;
	size_t size_;
	const char *what_;
	uint64_t base_;
};

//! `bytes` bytes of UTF-16LE as UTF-8, trailing NULs dropped (`drop_trailing_nuls`: a header's
//! fixed-width, NUL-padded field) or kept (a column's value, whose every unit is data); an unpaired
//! surrogate becomes U+FFFD (the strings read this way are names and paths, never row data).
std::string Utf16LeToUtf8(const uint8_t *data, size_t bytes, bool drop_trailing_nuls = true);

//! Spec 097 D8: runs every job of `jobs` and returns when all have run -- side by side where the DuckDB layer has
//! registered a runner (SetSideBySideRunner: DuckDB's ASYNC pool, each job's thread bound to the calling thread's
//! statement files), else one after another. A job keeps its own errors (an exception_ptr of its own): none
//! escapes the run.
void RunSideBySide(std::vector<std::function<void()>> &jobs);
typedef void (*SideBySideRunner)(std::vector<std::function<void()>> &jobs);
void SetSideBySideRunner(SideBySideRunner runner);

//! While one lives with `serial`, RunSideBySide on this thread runs its jobs one after another, whatever the runner: a
//! call whose max_threads is 1 reads its metadata so too, as it reads its blobs (the review of #719: under threads 16
//! its columnstore metadata's tables and extent windows still went to the pool). Nested scopes keep the outer one's.
class SerialSideBySide {
public:
	explicit SerialSideBySide(bool serial);
	~SerialSideBySide();
	SerialSideBySide(const SerialSideBySide &) = delete;
	SerialSideBySide &operator=(const SerialSideBySide &) = delete;

private:
	bool previous_;
};
//! True while a SerialSideBySide(true) lives on this thread.
bool IsSerialSideBySide();

//! Spec 097 task 4 part 2: while one lives, a read of a backup's file on this thread is fetched as asked, and none of
//! the thread's read-ahead windows (SourceAccess, four of 256 KiB) is filled, used or kept: the scan's read ahead
//! reads on DuckDB's ASYNC threads for the file layer's cache, not for a later read of the same thread, and a window
//! kept on each such thread is memory no reservation counts (the review of task 4 part 2). Scopes nest.
class DirectReads {
public:
	DirectReads();
	~DirectReads();
	DirectReads(const DirectReads &) = delete;
	DirectReads &operator=(const DirectReads &) = delete;

private:
	bool previous_;
};
//! True while a DirectReads lives on this thread.
bool AreReadsDirect();

//! Spec 097 task 5: whether a warm-up (WarmUnits) pays -- its reads side by side and kept for the reads that follow
//! it. Not under SerialSideBySide; else the DuckDB layer's answer for the calling thread's statement files
//! (SetWarmUpGate: files bound, DuckDB's threads more than 1, each file's reads kept -- StatementFiles::KeepsReads).
//! With no gate (a DuckDB-free test, a fuzz harness) a warm-up runs. Nothing keeping its reads, a warm-up fetched each
//! range twice (the review of #725: a remote file under enable_external_file_cache = false).
bool WarmUpsPay();
typedef bool (*WarmUpGate)();
void SetWarmUpGate(WarmUpGate gate);

//! A warm-up raises none of its errors: the reads that follow read every range again and raise what matters there.
//! One those reads would not meet again -- an internal error only the warm-up's path can raise (BoundFile::Binding's
//! "read outside the statement" on a pool thread), a refused reservation -- would leave the warm-up doing nothing
//! unseen, so its errors are handed to the DuckDB layer (SetWarmUpErrorSink), on the calling
//! thread, in turn until the sink logs one (it returns whether it did: a format error, an I/O error or an interrupt it
//! does not, so a failed fetch does not hide the error after it). Nothing the sink throws escapes: a warm-up fails
//! nothing. Unset (a DuckDB-free test, a fuzz harness): dropped. The second review of #725. With `said`, a caller
//! that reads ahead a window at a time has one logged for all of its windows: set once one is, and no more are
//! handed over (review of #893: an error that recurs was a WARNING a window).
typedef bool (*WarmUpErrorSink)(std::exception_ptr error);
void SetWarmUpErrorSink(WarmUpErrorSink sink);
void ReportWarmUpErrors(const std::vector<std::exception_ptr> &errors, std::atomic<bool> *said = nullptr);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
