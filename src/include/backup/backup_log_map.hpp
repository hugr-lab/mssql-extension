//===----------------------------------------------------------------------===//
//                         DuckDB
//
// backup/backup_log_map.hpp
//
// Spec 090 D11: what the first pass over a backup's log tail keeps to read it again by position -- the
// transaction table and, for each allocation unit, the blocks holding its records --, never a record's bytes.
// DuckDB-free (spec 085 D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_log_tail.hpp"
#include "backup/backup_lsn.hpp"

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! A transaction of the tail as its records say it.
struct LogTransaction {
	//! Its BEGIN_XACT; zero when the tail holds none (begun before it).
	Lsn begin;
	//! Its COMMIT_XACT or ABORT_XACT; zero when it is open at the tail's end.
	Lsn end;
	bool committed = false;
	//! A page split's system transaction (BEGIN_XACT named SplitPage): its inserts move rows.
	bool split = false;
	//! The undo-next LSN of its last compensation record (ARIES: what its rollback undoes next); zero when it wrote
	//! none.
	Lsn undo_next;
	//! Its newest record, and how many it wrote.
	Lsn last;
	uint64_t records = 0;

	bool Open() const {
		return end.IsZero();
	}
};

//! A unit's records lie in the blocks from `first` to `last` (block ids, in log order), each block between them read
//! when the span is (its other records are other units').
struct LogBlockSpan {
	uint32_t first_vlf = 0;
	uint32_t first_block = 0;
	uint32_t last_vlf = 0;
	uint32_t last_block = 0;
};

//! Spec 090 D11: the log map of a tail.
struct LogMap {
	LogRuns runs;
	std::unordered_map<uint64_t, LogTransaction> transactions;
	//! By allocation unit (LogRecord::allocation_unit): the spans of blocks holding its records, in log order, and how
	//! many records it has.
	struct Unit {
		std::vector<LogBlockSpan> spans;
		uint64_t records = 0;
	};
	std::unordered_map<uint64_t, Unit> units;
	uint64_t records = 0;

	uint64_t MemoryBytes() const;
};

//! Builds a log map from a tail's records in log order (Add), its runs given at the end (Finish).
class LogMapBuilder {
public:
	void Add(const LogRecord &r);
	LogMap Finish(const LogRuns &runs);
	uint64_t MemoryBytes() const {
		return map_.MemoryBytes();
	}

private:
	LogMap map_;
	bool has_block_ = false;
	uint32_t block_vlf_ = 0, block_ = 0;		// the block of the record seen last
	uint32_t previous_vlf_ = 0, previous_ = 0;	// the block with records before it
};

//! Whether `r` is the BEGIN_XACT of a page split's system transaction (its name SplitPage, UTF-16).
bool IsSplitBegin(const LogRecord &r);

//! Every record of allocation unit `unit`, read again from `stream` through `map` (its spans' blocks, their other
//! units' records passed over), in log order. A block the runs do not hold, or that is not where the first pass
//! found it, is a FormatError.
void ForEachUnitRecord(const RandomAccess &stream, const LogMap &map, size_t header_bytes, uint64_t unit,
					   const std::function<void(const LogRecord &)> &visit);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
