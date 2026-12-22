//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_in_memory_table.hpp
//
// Spec 101 part 2 step B (E5): a database's memory-optimized tables as RESTORE gives them -- the checkpoint the boot
// page names, and every later transaction of In-Memory OLTP the backup's log tail commits (LOP_HK) -- and one table's
// live rows, a checkpoint file at a time. What is held is by side: the row versions ended by the tail, a DATA file's
// DELTA, and where the values stored off row lie (a range of handles a block of 64 KB); never the rows. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "backup/backup_checkpoint.hpp"
#include "backup/backup_in_memory.hpp"
#include "backup/backup_log_tail.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

//! The backup's log, for a reader of its LOP_HK records.
struct InMemoryLog {
	const LogTailReader *tail = nullptr;
	const RandomAccess *stream = nullptr;
	size_t block_header = 0;
	//! The backup's LastLSN: RESTORE takes the records before it.
	Lsn last;
};

//! Called every few thousand records: throws to stop.
using InMemoryPoll = std::function<void()>;

//! Row versions: (the BeginTs, the sequence number in its transaction).
using RowVersion = std::pair<uint64_t, uint32_t>;

//! The memory-optimized tables of a backup.
class InMemoryTables {
public:
	//! `files`: the containers' (AddContainerFiles, every family's); `root`: the boot page's GUID.
	InMemoryTables(ContainerFiles files, const std::string &root, const InMemoryLog &log, const InMemoryPoll &poll);

	const ContainerFiles &Files() const {
		return files_;
	}
	const CheckpointRoot &Root() const {
		return root_;
	}
	//! Whether RESTORE applies the records of commit timestamp `ts`: past the checkpoint, its transaction committed.
	bool Applies(uint64_t ts) const {
		return ts > root_.upper_ts && uncommitted_.count(ts) == 0;
	}
	//! Whether the tail changes any of `xtp_ids`' rows.
	bool TailChanges(const std::set<uint32_t> &xtp_ids) const;
	//! Table `object_id`'s versions, the current one first (CheckpointRoot::Versions); empty when it has none -- a
	//! table dropped in the tail, or a database whose root does not list it.
	std::vector<const CheckpointTable *> Versions(int32_t object_id) const {
		return root_.Versions(object_id);
	}
	//! Whether the tail dropped it: it has no version now, and had one.
	bool Dropped(int32_t object_id) const;
	uint64_t MemoryBytes() const;

private:
	struct Transaction;
	void Apply(const Transaction &transaction);

	ContainerFiles files_;
	CheckpointRoot root_;  // the checkpoint's, its tables with the tail's changes
	std::set<uint64_t> uncommitted_;
	std::set<uint32_t> changed_;
};

//! Where the values stored off row lie: a block of a checkpoint file, or a LOP_HK record, and the handles in it. The
//! engine counts handles up over the whole database (measured), so few blocks hold a handle's neighbourhood.
class InMemoryValueIndex {
public:
	struct Block {
		const ContainerFile *file = nullptr;  // null: a LOP_HK record, at `lsn`
		uint64_t offset = 0;				  // its first chunk's header
		uint32_t size = 0;
		uint64_t segment = 0;  // the segment it lies in
		bool pieces = false;   // a LARGE DATA file's
		Lsn lsn;
		uint64_t first = ~static_cast<uint64_t>(0);	 // the handles, lowest and highest
		uint64_t last = 0;
		//! The end of the highest handle's last piece here, which ends the value when `closed`.
		uint64_t value_end = 0;
		bool closed = false;
	};

	//! Blocks may be added side by side until Seal.
	void Add(std::vector<Block> blocks);
	void Seal();
	//! The blocks that may hold `handle`.
	void Find(uint64_t handle, std::vector<const Block *> &out) const;
	uint64_t MemoryBytes() const {
		return blocks_.capacity() * (sizeof(Block) + sizeof(uint64_t));
	}

private:
	std::mutex lock_;
	std::vector<Block> blocks_;		 // by `first`
	std::vector<uint64_t> highest_;	 // the highest `last` of the blocks up to each
};

//! One table's rows: what its readers share.
class InMemoryScan {
public:
	//! `columns`: those read. `hold` is told the bytes the scan holds as they grow, and throws where they may not.
	InMemoryScan(std::shared_ptr<const InMemoryTables> tables, int32_t object_id, std::vector<InMemoryColumn> columns,
				 const InMemoryLog &log, InMemoryPoll poll, const std::function<void(uint64_t)> &hold);

	//! Its units, each read by one InMemoryUnitReader: a checkpoint's DATA files, then the log's tail.
	size_t Units() const {
		return data_.size() + (tail_ ? 1 : 0);
	}
	const std::vector<InMemoryColumn> &Columns() const {
		return columns_;
	}
	//! The columns some version's rows cannot be converted for.
	std::vector<std::string> Unconverted() const;

private:
	friend class InMemoryUnitReader;
	friend class InMemoryValueReader;
	struct DataFile {
		const ContainerFile *file;
		const ContainerFile *delta;
	};
	void ReadTail(std::vector<InMemoryValueIndex::Block> &blocks);
	void IndexFile(const CheckpointFileEntry &entry);
	//! Whether a checkpoint file's row or piece is the checkpoint's: one past it is the tail's to give.
	bool InCheckpoint(uint64_t begin_ts) const {
		return begin_ts <= tables_->Root().upper_ts;
	}
	bool Ended(const RowVersion &version) const;

	std::shared_ptr<const InMemoryTables> tables_;
	std::vector<InMemoryColumn> columns_;
	InMemoryLog log_;
	InMemoryPoll poll_;
	std::map<uint32_t, InMemoryRowLayout> layouts_;	 // by the version's id
	std::set<uint32_t> value_tables_;				 // the off-row tables of the columns read
	std::vector<DataFile> data_;
	bool tail_ = false;
	std::vector<RowVersion> ended_;	 // by the tail, sorted
	InMemoryValueIndex values_;
	LogRuns runs_;
};

//! Reads the values stored off row, some blocks kept. One a thread.
class InMemoryValueReader {
public:
	explicit InMemoryValueReader(const InMemoryScan &scan) : scan_(scan) {}

	//! The bytes of the value `handle` of off-row table `xtp_id`; a FormatError when the backup does not hold it.
	uint64_t Length(uint32_t xtp_id, uint64_t handle);
	//! What the blocks it keeps may hold.
	static constexpr uint64_t HELD_BYTES = 8 * (64ULL << 10);
	//! The value into `out`.
	void Read(uint32_t xtp_id, uint64_t handle, std::string &out);

private:
	struct Piece {
		uint32_t xtp_id;
		uint64_t handle;
		uint64_t offset;
		bool last;
		const uint8_t *data;
		size_t size;
	};
	struct Held {
		const InMemoryValueIndex::Block *block = nullptr;
		uint64_t used = 0;
		std::vector<uint8_t> bytes;
		std::vector<Piece> pieces;	// by handle
	};
	const Held &Load(const InMemoryValueIndex::Block &block);
	//! The value's pieces of `block`, to `visit`.
	void PiecesOf(const InMemoryValueIndex::Block &block, uint32_t xtp_id, uint64_t handle,
				  const std::function<void(const Piece &)> &visit);
	[[noreturn]] void Missing(uint32_t xtp_id, uint64_t handle) const;

	static constexpr size_t KEPT = 8;
	const InMemoryScan &scan_;
	Held held_[KEPT];
	uint64_t clock_ = 0;
	std::vector<const InMemoryValueIndex::Block *> found_;
};

//! A live row, its bytes valid until the reader's next Next.
struct InMemoryRow {
	InMemoryRow(const InMemoryRowLayout &layout_p, const RowVersion &version_p, const uint8_t *data_p, size_t size_p)
		: layout(&layout_p), version(version_p), data(data_p), size(size_p) {}

	const InMemoryRowLayout *layout;
	RowVersion version;
	const uint8_t *data;
	size_t size;
};

//! The live rows of one unit of a scan.
class InMemoryUnitReader {
public:
	InMemoryUnitReader(const InMemoryScan &scan, size_t unit);
	~InMemoryUnitReader();

	//! The next rows, `most` at most, into `rows`; false at the end.
	bool Next(size_t most, std::vector<InMemoryRow> &rows);
	//! What it holds: a segment or the log cursor's chunk, the DELTA's versions.
	uint64_t HeldBytes() const;

private:
	bool NextOfFile(size_t most, std::vector<InMemoryRow> &rows);
	bool NextOfTail(size_t most, std::vector<InMemoryRow> &rows);

	const InMemoryScan &scan_;
	std::unique_ptr<CheckpointReader> file_;
	bool in_segment_ = false;
	std::vector<RowVersion> ended_;	 // the DELTA's, sorted
	std::unique_ptr<LogTailCursor> cursor_;
	std::vector<InMemoryRow> record_rows_;	// the tail record's, from `next_` on not given yet
	size_t next_ = 0;
	uint32_t records_ = 0;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
