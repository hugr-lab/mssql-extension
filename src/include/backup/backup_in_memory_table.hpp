//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_in_memory_table.hpp
//
// Spec 101 part 2 step B (E5): a database's memory-optimized tables as RESTORE gives them -- the checkpoint the boot
// page names, and every later transaction of In-Memory OLTP the backup's log tail commits (LOP_HK), or the log backups
// of a log version's path (step B-3) -- and one table's
// live rows, a checkpoint file at a time. What is held is by side: the row versions ended by the tail, a DATA file's
// DELTA, and where the values stored off row lie (a range of handles a block of 64 KB); never the rows. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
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

//! A backup's log, for a reader of its LOP_HK records: a full's or a differential's tail, a log backup's whole log.
struct InMemoryLog {
	std::shared_ptr<const LogTailReader> tail;
	const RandomAccess *stream = nullptr;
	size_t block_header = 0;
	//! The records taken: from the LastLSN of the backup before it on a log version's path (the first log backup
	//! overlaps its base's tail) to its own, which RESTORE stops before.
	Lsn from;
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
	//! Spec 101 part 2 step B-3: a log version's -- `below`, the version before it, and what its log backup's log did.
	//! A log backup carries no checkpoint file, so the checkpoint stays the path's full's or differential's. What the
	//! log does not change is `below`'s own, held once for the whole path.
	InMemoryTables(const InMemoryTables &below, const InMemoryLog &log, const InMemoryPoll &poll);

	const ContainerFiles &Files() const {
		return checkpoint_->files;
	}
	//! The checkpoint's files, as its root lists them.
	const std::vector<CheckpointFileEntry> &RootFiles() const {
		return checkpoint_->entries;
	}
	//! Every transaction at or below it is in the checkpoint's files.
	uint64_t UpperTs() const {
		return checkpoint_->upper_ts;
	}
	//! The checkpoint's tables, with the logs' changes.
	const std::vector<CheckpointTable> &Tables() const {
		return *tables_;
	}
	//! Whether RESTORE applies the records of commit timestamp `ts`: past the checkpoint, its transaction committed.
	bool Applies(uint64_t ts) const {
		auto run = applied_.upper_bound(ts);
		return run != applied_.begin() && ts <= std::prev(run)->second;
	}
	//! Whether the state holds what the transaction of commit timestamp `ts` did: the checkpoint's, or the logs'.
	bool Holds(uint64_t ts) const {
		return ts <= UpperTs() || Applies(ts);
	}
	//! The logs read: one, or a log version's path's.
	size_t Logs() const {
		return logs_.size();
	}
	//! The commit timestamps log `log`'s records carry, the lowest and the highest (the first above the second: none).
	const std::pair<uint64_t, uint64_t> &LogRange(size_t log) const {
		return logs_.at(log)->range;
	}
	//! Whether these logs commit a transaction `older` holds open, its records in a log of both.
	bool CommitsOpenOf(const InMemoryTables &older) const;
	//! The checkpoint's root, by its GUID: two states of one root hold one set of checkpoint files.
	const std::string &RootGuid() const {
		return checkpoint_->guid;
	}
	//! Whether log `log` may change any of `xtp_ids`' rows.
	bool LogChanges(size_t log, const std::set<uint32_t> &xtp_ids) const;
	//! Table `object_id`'s versions, the current one first (CheckpointRoot::Versions); empty when it has none -- a
	//! table dropped in the tail, or a database whose root does not list it.
	std::vector<const CheckpointTable *> Versions(int32_t object_id) const {
		return VersionsOf(*tables_, object_id);
	}
	//! Whether the tail dropped it: it has no version now, and had one.
	bool Dropped(int32_t object_id) const;
	//! What it holds of its own: not what it shares with the version below it, which counts that.
	uint64_t MemoryBytes() const {
		return bytes_;
	}

private:
	//! The path's full's or differential's checkpoint, one for all its versions.
	struct Checkpoint {
		ContainerFiles files;
		std::string guid;
		uint64_t upper_ts = 0;
		std::vector<CheckpointFileEntry> entries;
	};
	//! What a log's records name.
	struct LogSummary {
		std::set<uint32_t> changed;						// the tables
		std::pair<uint64_t, uint64_t> range{~0ULL, 0};	// the commit timestamps
	};
	//! What one transaction did that matters to the tables.
	struct Transaction {
		uint64_t ts = 0;
		struct Description {
			uint32_t xtp_id = 0;
			size_t whole = 0;
			std::string text;
		};
		std::vector<Description> made;
		std::map<uint32_t, std::map<uint32_t, std::string>> pieces;	 // of the descriptions, by table id
		std::set<uint64_t> ended;									 // the created TS of the tables' rows it ended
		std::set<uint32_t> inserted;
	};
	void ReadLog(const InMemoryLog &log, const InMemoryPoll &poll);
	//! `tables`: the state's own copy, made at the log's first change of one.
	void Apply(const Transaction &transaction, std::shared_ptr<std::vector<CheckpointTable>> &tables);

	std::shared_ptr<const Checkpoint> checkpoint_;
	std::shared_ptr<const std::vector<CheckpointTable>> tables_;
	//! The commit timestamps past the checkpoint whose transactions the logs commit, as runs: first -> last.
	std::map<uint64_t, uint64_t> applied_;
	//! By transaction id, those with no commit yet: the next log backup's may hold it.
	std::map<uint64_t, std::shared_ptr<const Transaction>> open_;
	std::vector<std::shared_ptr<const LogSummary>> logs_;
	uint64_t bytes_ = 0;
};

//! Where the values stored off row lie: a block of a checkpoint file, or a LOP_HK record, and the handles in it. The
//! engine counts handles up over the whole database (measured), so few blocks hold a handle's neighbourhood.
class InMemoryValueIndex {
public:
	struct Block {
		const ContainerFile *file = nullptr;  // null: a LOP_HK record, at `lsn` of log `log`
		size_t log = 0;
		uint64_t offset = 0;  // its first chunk's header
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
	//! Its first `count` blocks kept, before a Seal.
	void Cut(size_t count) {
		blocks_.resize(count);
	}
	size_t Blocks() const {
		return blocks_.size();
	}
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

//! What of a table's logs a scan reads before its rows, for a reader of the changes between two states (InMemoryStep);
//! by default everything: its live rows.
struct InMemoryReading {
	//! The older state: only the logs past `after`, its last one's end, are read (all of them, where a transaction open
	//! there committed since: InMemoryTables::CommitsOpenOf), and of the versions they end those ended by a transaction
	//! it does not hold.
	const InMemoryTables *older = nullptr;
	Lsn after;
	//! No log is read: the caller names the versions it wants.
	bool named = false;
};

//! One table's rows: what its readers share.
class InMemoryScan {
public:
	//! `columns`: those read; `logs`: the tables' (InMemoryTables::Logs). `hold` is told the bytes the scan holds as
	//! they grow, and throws where they may not.
	InMemoryScan(std::shared_ptr<const InMemoryTables> tables, int32_t object_id, std::vector<InMemoryColumn> columns,
				 std::vector<InMemoryLog> logs, InMemoryPoll poll, std::function<void(uint64_t)> hold,
				 const InMemoryReading &reading = InMemoryReading());

	//! Its units, each read by one InMemoryUnitReader: a checkpoint's DATA files, then the logs that change it.
	size_t Units() const {
		return data_.size() + changing_.size();
	}
	const std::vector<InMemoryColumn> &Columns() const {
		return columns_;
	}
	//! The columns some version's rows cannot be converted for.
	std::vector<std::string> Unconverted() const;

private:
	friend class InMemoryUnitReader;
	friend class InMemoryValueReader;
	friend class InMemoryStep;
	struct DataFile {
		const ContainerFile *file;
		const ContainerFile *delta;
		const CheckpointFileEntry *entry;
	};
	//! Log `log`'s pieces of values into `blocks`, the versions it ends into `ended` when given.
	void ReadLog(size_t log, std::vector<InMemoryValueIndex::Block> &blocks, std::vector<RowVersion> *ended) const;
	//! Where the values stored off row lie, read when the first is asked for: a scan of rows with none reads no LARGE
	//! DATA file.
	const InMemoryValueIndex &Values() const;
	uint64_t HeldBytes() const;
	void IndexFile(const CheckpointFileEntry &entry) const;
	//! Whether a checkpoint file's row or piece is the checkpoint's: one past it is the tail's to give.
	bool InCheckpoint(uint64_t begin_ts) const {
		return begin_ts <= tables_->UpperTs();
	}
	bool Ended(const RowVersion &version) const;

	std::shared_ptr<const InMemoryTables> tables_;
	std::vector<InMemoryColumn> columns_;
	std::vector<InMemoryLog> logs_;
	InMemoryPoll poll_;
	std::map<uint32_t, InMemoryRowLayout> layouts_;	 // by the version's id
	std::set<uint32_t> value_tables_;				 // the off-row tables of the columns read
	std::vector<DataFile> data_;
	std::function<void(uint64_t)> hold_;
	const InMemoryTables *older_ = nullptr;
	bool named_ = false;
	std::vector<size_t> changing_;	 // the logs that may change the table, those past InMemoryReading::after
	std::vector<size_t> unread_;	 // the logs before it that may hold its values, read with them
	std::vector<RowVersion> ended_;	 // by them, sorted
	mutable std::mutex values_lock_;
	mutable bool values_read_ = false;
	mutable InMemoryValueIndex values_;
	mutable std::vector<LogRuns> runs_;	 // by log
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

//! The versions a DELTA file ends, sorted.
std::vector<RowVersion> ReadCheckpointEnded(const ContainerFile &file);

//! A live row, its bytes valid until the reader's next Next.
struct InMemoryRow {
	InMemoryRow(const InMemoryRowLayout &layout_p, const RowVersion &version_p, const uint8_t *data_p, size_t size_p)
		: layout(&layout_p), version(version_p), data(data_p), size(size_p) {}

	const InMemoryRowLayout *layout;
	RowVersion version;
	const uint8_t *data;
	size_t size;
};

//! Which rows of a unit a reader gives, by the table version (its id) and the row version; none: the live ones.
using InMemoryKeep = std::function<bool(uint32_t xtp_id, const RowVersion &version)>;

//! The live rows of one unit of a scan.
class InMemoryUnitReader {
public:
	InMemoryUnitReader(const InMemoryScan &scan, size_t unit);
	//! Those of them `keep` takes; `every`: whether live or not (`keep` knows).
	InMemoryUnitReader(const InMemoryScan &scan, size_t unit, InMemoryKeep keep, bool every);
	~InMemoryUnitReader();

	//! The next rows, `most` at most, into `rows`; false at the end.
	bool Next(size_t most, std::vector<InMemoryRow> &rows);
	//! What it holds: a segment or the log cursor's chunk, the DELTA's versions.
	uint64_t HeldBytes() const;

private:
	bool NextOfFile(size_t most, std::vector<InMemoryRow> &rows);
	bool NextOfLog(size_t most, std::vector<InMemoryRow> &rows);

	const InMemoryScan &scan_;
	InMemoryKeep keep_;
	bool every_ = false;
	const CheckpointFileEntry *entry_ = nullptr;
	std::unique_ptr<CheckpointReader> file_;
	bool in_segment_ = false;
	std::vector<RowVersion> ended_;	 // the DELTA's, sorted
	const InMemoryLog *log_ = nullptr;
	std::unique_ptr<LogTailCursor> cursor_;
	std::vector<InMemoryRow> record_rows_;	// the log record's, from `next_` on not given yet
	size_t next_ = 0;
	uint32_t records_ = 0;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
