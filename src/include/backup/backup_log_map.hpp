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
#include <memory>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! A transaction of the tail as its records say it.
struct LogTransaction {
	//! Its BEGIN_XACT; zero when the tail holds none (begun before it).
	Lsn begin;
	//! Its COMMIT_XACT or ABORT_XACT; zero when the tail holds none.
	Lsn end;
	bool committed = false;
	//! A page split's system transaction (BEGIN_XACT named SplitPage): its inserts move rows.
	bool split = false;
	//! One that moves a clustered index's rows to another page, a split's or another's (IsRowMoveBegin): its inserts
	//! count no row.
	bool moves_rows = false;
	//! The undo-next LSN of its last compensation record (ARIES: what its rollback undoes next); zero when it wrote
	//! none.
	Lsn undo_next;
	//! Its newest record, and how many it wrote.
	Lsn last;
	uint64_t records = 0;
	//! Those of them that are the version cleaner's FORGET_XACT (accelerated database recovery; ABORTED_CLEANED). One
	//! of another context (LCX_TRY_TRANSITION_TO_NON_CTR) says its transaction is about to be undone on its pages:
	//! open.
	uint64_t forgets = 0;

	//! With no end in the tail. Not one the tail only forgets: it ended before the tail, the version cleaner done with
	//! it since (measured on 2019, 2022, 2025: a full taken between its commit and the cleaner).
	bool Open() const {
		return end.IsZero() && !(forgets && forgets == records);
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

//! A page's last FORMAT_PAGE in the tail: the unit it laid the page out for, its LSN, and whether for no rows (an
//! index's interior or nonclustered leaf page, an IAM page: contexts 0x03, 0x04, 0x0a).
struct LogFormat {
	uint64_t unit = 0;
	Lsn lsn;
	bool rowless = false;
};

//! Spec 090 D11: the log map of a tail.
struct LogMap {
	LogRuns runs;
	std::unordered_map<uint64_t, LogTransaction> transactions;
	//! By page, (file << 32) | page: its last FORMAT_PAGE (whose page it is at LastLSN, whatever unit is read).
	std::unordered_map<uint64_t, LogFormat> formats;
	//! The records of the allocation pages recovery redoes beside any unit's rows, in log order: a PFS byte (MODIFY_ROW
	//! in context 0x0b), an IAM page's bits (SET_BITS in context 0x0a) and its layout (FORMAT_PAGE in context 0x0a).
	//! Spec 090 C4: and the boot page's row (IsBootPageRecord), which pass 1 redoes too.
	//! Spec 090 (row counts): and the counters a LOP_HOBT_DELTA logs (IsRowCountRecord), which pass 1 reads.
	std::vector<Lsn> allocation;
	//! By allocation unit (LogRecord::allocation_unit): the spans of blocks holding its records, in log order, and how
	//! many records it has.
	struct Unit {
		std::vector<LogBlockSpan> spans;
		uint64_t records = 0;
	};
	std::unordered_map<uint64_t, Unit> units;
	//! Spec 090 C2a: by transaction, the units whose allocation records (IsAllocationRecord) it wrote -- what a
	//! minimally logged write of it leaves in the log (its rows' pages carried by a log backup, no record of them).
	std::unordered_map<uint64_t, std::vector<uint64_t>> allocating;
	uint64_t records = 0;

	uint64_t MemoryBytes() const;
};

//! Builds a log map from a tail's records in log order (Add), its runs given at the end (Finish). A record at or past
//! `last` (a data backup's LastLSN, the next record after the backup's; zero for no bound) is not the backup's and is
//! passed over, as the fuzzy summary passes it over: a COMMIT there would end a transaction RESTORE rolls back (review
//! of #743).
class LogMapBuilder {
public:
	explicit LogMapBuilder(const Lsn &last = Lsn()) : last_(last) {}
	void Add(const LogRecord &r);
	LogMap Finish(const LogRuns &runs);
	uint64_t MemoryBytes() const {
		return map_.MemoryBytes();
	}

private:
	Lsn last_;
	LogMap map_;
	bool has_block_ = false;
	uint32_t block_vlf_ = 0, block_ = 0;		// the block of the record seen last
	uint32_t previous_vlf_ = 0, previous_ = 0;	// the block with records before it
};

//! Whether `r` is one of the allocation pages' records recovery redoes beside any unit's rows (LogMap::allocation): a
//! PFS byte (MODIFY_ROW in context 0x0b), an IAM page's bits (SET_BITS in context 0x0a), its layout (FORMAT_PAGE) its
//! rows (MODIFY_ROW) or its links (MODIFY_HEADER).
bool IsAllocationRecord(const LogRecord &r);
//! Spec 090 C4 (D12): whether `r` changes the boot page's row -- a MODIFY_ROW on 1:9, of its one slot, in whatever
//! context (measured: 0x14 LCX_BOOT_PAGE, an ALTER DATABASE's and a checkpoint's; 0x17 LCX_BOOT_PAGE_CKPT; 0x0d
//! LCX_OBJECT_ID, the next object id). Among LogMap::allocation's records, so pass 1 reads them with the allocation
//! records: the unit they name (BOOT_PAGE_UNIT) is the allocation pages' too, its spans the whole log's.
bool IsBootPageRecord(const LogRecord &r);
//! Spec 090 (row counts): whether `r` is a LOP_HOBT_DELTA (0x8c) -- a rowset's counters changed in memory (its
//! rowset id at @24; kind @32, 2 its rows, @40 how many: measured on 2019 - 2025, a rebuild's rows) --, which names no
//! unit's page: among LogMap::allocation's records, so pass 1 reads it.
bool IsRowCountRecord(const LogRecord &r);

//! Whether `r` is the BEGIN_XACT of a page split's system transaction (its name SplitPage, UTF-16).
bool IsSplitBegin(const LogRecord &r);
//! Spec 090 (row counts): whether `r` is the BEGIN_XACT of a transaction whose inserts only move rows: a split's, and
//! SwapPage (DBCC SHRINKFILE's and REORGANIZE's: a page's rows put on another as one INSERT_ROWS) and MoveRowsLeft
//! (REORGANIZE's), which log no delete for the page they leave (measured on 2017, 2019, 2022 and 2025).
bool IsRowMoveBegin(const LogRecord &r);

//! Spec 090 D11: records read again through a log map, one at a time in log order (a LogRecordSource's Next): the
//! records of some allocation units along their spans joined (a block several of them share read once), and, when
//! asked, the allocation records, merged by LSN. A record's bytes are valid until the next call.
class MapRecordCursor {
public:
	MapRecordCursor(const RandomAccess &stream, const LogMap &map, size_t header_bytes, std::vector<uint64_t> units,
					bool allocation);
	~MapRecordCursor();
	bool Next(LogRecord &out);
	//! What its sources hold at most -- a block each (a log block is 60 KiB at most) and its records -- for the caller
	//! to reserve (D17).
	uint64_t MemoryBytes() const;
	//! The same, known before one is made (its constructor reads the first blocks): a cursor with `allocation`'s.
	static uint64_t MemoryBound(bool allocation);

	//! One source of records (its units' spans, or the allocation records), a block of them at a time.
	struct Source;

private:
	std::vector<std::unique_ptr<Source>> sources_;
	//! The sources with a record, as a heap on their records' LSNs (the least on top): a partitioned table's many units
	//! merged in O(log n) a record (review).
	std::vector<Source *> heap_;
	Source *last_ = nullptr;  // the source whose record Next gave last: advanced at the next call
};

//! Spec 090 C2a (D12): one file of a log version's path -- its base's data backup (the tail) or a log backup --, its
//! records read again through its own log map: those at or past `from` and before `until` (zero: no bound).
struct ChainFile {
	const RandomAccess *stream = nullptr;
	const LogMap *map = nullptr;
	size_t header_bytes = 0;
	//! The file before it's LastLSN: a log backup begins at the previous one's LastLSN, the first one at or before its
	//! base's (the records the base's tail already gave are not given twice). Zero for the first file.
	Lsn from;
	//! Its own LastLSN: a record at or past it is the next file's (or no version's).
	Lsn until;
};

//! Spec 090 C2a (D12, *One record stream*): the records of a log version's path in LSN order, each once -- each file's
//! through its own map (MapRecordCursor, its units' spans and, asked, the allocation records), the files in path order
//! -- so one recovery runs across the files, its state per record carried from one file into the next. A file's cursor
//! is made when the one before it is done: one is held at a time (MemoryBound).
class ChainRecordCursor {
public:
	ChainRecordCursor(std::vector<ChainFile> files, std::vector<uint64_t> units, bool allocation);
	~ChainRecordCursor();
	bool Next(LogRecord &out);
	static uint64_t MemoryBound(bool allocation) {
		return MapRecordCursor::MemoryBound(allocation);
	}

private:
	std::vector<ChainFile> files_;
	std::vector<uint64_t> units_;
	bool allocation_ = false;
	size_t at_ = 0;
	std::unique_ptr<MapRecordCursor> cursor_;
};

//! Spec 090 C2a: the log map of a log version's path for its recovery's context (RecoveryContext::map) -- `maps` in
//! path order, the base's first: each transaction as the files together say it (its BEGIN from the first file that
//! holds one, its end and outcome from the last; a transaction's id is the database's, one across the files), each
//! page's last layout (the latest FORMAT_PAGE of any file), and each unit's record count (no spans: records are read
//! through each file's own map, ChainRecordCursor), and the units each transaction allocated for. No runs and no
//! allocation records. `from`, when given, each file's ChainFile::from: a layout before it is not taken from that file
//! (a log backup's start can lie before its base's FirstLSN, a layout there older than the base's copies).
LogMap MergeChainMaps(const std::vector<const LogMap *> &maps, const std::vector<Lsn> &from = std::vector<Lsn>());

//! Every record of allocation unit `unit`, read again from `stream` through `map` (its spans' blocks, their other
//! units' records passed over), in log order. A block the runs do not hold, or that is not where the first pass
//! found it, is a FormatError.
void ForEachUnitRecord(const RandomAccess &stream, const LogMap &map, size_t header_bytes, uint64_t unit,
					   const std::function<void(const LogRecord &)> &visit);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
