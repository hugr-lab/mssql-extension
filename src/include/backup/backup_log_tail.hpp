//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_log_tail.hpp
//
// Spec 085 task 26 (PR 5): the log tail a data backup carries -- the MQTL streams' bytes, the log
// from the set's FirstLSN to its LastLSN (E3§2) -- read as SQL Server writes it: log blocks in sector
// order, each block's 512-byte sectors put back (sector parity), its records through the slot array,
// each record's header (E3§6, checked against fn_dump_dblog record by record). What D11's fuzzy status
// needs: every record's LSN, operation, transaction, page and allocation unit; the record's contents
// are spec 090's. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_lsn.hpp"
#include "backup/backup_mtf.hpp"

#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! Log operations (E3§6, verified against fn_dblog / fn_dump_dblog): what D11 tells apart.
namespace log_op {
constexpr uint8_t FORMAT_PAGE = 0x01;
constexpr uint8_t INSERT_ROWS = 0x02;
constexpr uint8_t DELETE_ROWS = 0x03;
constexpr uint8_t MODIFY_ROW = 0x04;
constexpr uint8_t MODIFY_COLUMNS = 0x06;
constexpr uint8_t SET_BITS = 0x07;
constexpr uint8_t DELETE_SPLIT = 0x0b;
constexpr uint8_t EXPUNGE_ROWS = 0x0d;
constexpr uint8_t BEGIN_XACT = 0x80;
constexpr uint8_t COMMIT_XACT = 0x81;
constexpr uint8_t ABORT_XACT = 0x82;
}  // namespace log_op

//! The contexts the fuzzy status reads beside the row contexts (fn_dump_dblog's LCX_ codes).
namespace log_context {
constexpr uint8_t IAM = 0x0a;
}  // namespace log_context

//! An operation that changes a row a reader sees (D11: what flags (iii) and (iv) count): INSERT_ROWS,
//! DELETE_ROWS, MODIFY_ROW, MODIFY_COLUMNS, DELETE_SPLIT. Not FORMAT_PAGE, which lays out an empty page,
//! nor EXPUNGE_ROWS, which removes a ghost (a row already deleted): measured on the load fixture, 37 pages
//! formatted after CheckpointLSN, none in the image, held no row of the restored table (E3's redo needs
//! both, spec 090; the status does not). A FORMAT_PAGE that carries the page's image (a bulk load's) and
//! extents freed from a unit's IAM page are the status's too (backup_fuzzy, fixture tail_window).
bool IsRowOperation(uint8_t op);

//! A context in which a row operation changes the rows of a data or LOB page (E3§6, fn_dump_dblog's names):
//! LCX_HEAP (also a B-tree leaf's FORMAT_PAGE), LCX_CLUSTERED, LCX_INDEX_LEAF, LCX_TEXT_MIX, LCX_TEXT_TREE,
//! LCX_MARK_AS_GHOST. Not LCX_INDEX_INTERIOR (keys above the leaves), LCX_PFS (an allocation, logged as a
//! MODIFY_ROW under the unit allocated), LCX_SCHEMA_VERSION and the allocation pages' others: measured on the
//! load fixture, they named the table's unit on pages that hold none of its rows.
bool IsRowContext(uint8_t context);

//! One log record's header.
struct LogRecord {
	//! (the block's VLF sequence, its block id, the record's place in the block's slot array from 1).
	Lsn lsn;
	uint8_t op = 0;
	uint8_t context = 0;
	//! The transaction id as fn_dblog prints it high:low, here (u16 high) << 32 | (u32 low); 0 for
	//! records of no transaction (checkpoints, system work).
	uint64_t transaction = 0;
	//! The page the record changes (@24, its file @28); a record whose fixed part is shorter than 30 bytes has
	//! none. Its slot (@30) only in a fixed part of 32 bytes or more: LOP_MIGRATE_LOCKS has a page and no
	//! slot (30 bytes, measured on 2017; fn_dump_dblog gives the page).
	bool has_page = false;
	bool has_slot = false;
	uint16_t file = 0;
	uint32_t page = 0;
	uint16_t slot = 0;
	//! m_indexId << 48 | m_objId << 16 (as PageHeader::AllocationUnit), when the fixed part holds it
	//! (48 bytes or more).
	bool has_allocation_unit = false;
	uint64_t allocation_unit = 0;
	//! The previous record of its transaction (@4), zero for the first; a compensation record's (COMPENSATION) the
	//! record its rollback undoes next -- ARIES's undo-next LSN (measured on 2025: never the transaction's previous
	//! record).
	Lsn previous;
	//! The header's flag bits (@14). COMPENSATION: a compensation record, a rollback's (measured on 2025: every record
	//! of a rolled-back transaction's undo, and a ROLLBACK TO a savepoint's in a committed one).
	uint16_t flags = 0;
	static constexpr uint16_t COMPENSATION = 0x0001;
	//! The record's bytes, its header first, up to the next record (or the slot array): valid only while
	//! the record is visited (ForEach) or until the cursor's next record (LogTailCursor::Next).
	const uint8_t *bytes = nullptr;
	uint16_t length = 0;
	uint16_t fixed_length = 0;
	//! The bytes of the record's log block: the next block's id is this one's plus its sectors.
	uint16_t block_size = 0;
};

//! Whether `reached`, the last record a tail read holds before its LastLSN `last` (in the block of
//! `block_size` bytes), is the one LastLSN follows: the record before it in its block, or the last of the
//! block before it -- or of the VLF before LastLSN's, whose end is not known here. A tail that stops
//! short of it was not read whole (review of #591).
bool TailReachesLast(const Lsn &reached, uint16_t block_size, const Lsn &last);

//! One element of a record's row-log contents.
struct LogElement {
	const uint8_t *data = nullptr;
	uint16_t length = 0;
};

//! The record's row-log contents (E3§6, checked against fn_dump_dblog's RowLog Contents): after its fixed
//! part, u16 n, n u16 lengths, then the n elements, each from a 4-byte boundary of the record. None when
//! the record ends with its fixed part. Contents that run past the record are a FormatError naming `where`.
std::vector<LogElement> RowLogElements(const LogRecord &record, const std::string &where);

class LogTailReader;

//! Spec 090 D11: a run of a tail's log blocks lying one after another -- block id k at `offset` + (k - `first`) x 512
//! -- in the address space of the stream the tail is read through (a family's data set, or the file). Each MQTL stream
//! holds one VLF, its blocks contiguous (measured: 13 streams, 332 blocks), so a run is a stream's, or the part of one
//! where its blocks follow one another; a record's position is then its LSN (LogRuns::Find).
struct LogRun {
	uint32_t vlf = 0;
	uint32_t first = 0;
	uint64_t offset = 0;
	uint64_t length = 0;  // to its last block's end
};

//! The runs of a tail in log order, as a first pass over it records them (LogTailCursor::Runs).
class LogRuns {
public:
	//! Block `id` of VLF `vlf`, `size` bytes at `offset`: the last run grown by it when it follows that run's last
	//! block there, else a run of its own.
	void Add(uint32_t vlf, uint32_t id, uint64_t offset, uint32_t size);
	//! The run holding block `id` of VLF `vlf`, null when none does.
	const LogRun *Find(uint32_t vlf, uint32_t id) const;
	const std::vector<LogRun> &Runs() const {
		return runs_;
	}
	uint64_t MemoryBytes() const {
		return runs_.capacity() * sizeof(LogRun);
	}

private:
	std::vector<LogRun> runs_;
};

//! Spec 090 D11: block `id` of VLF `vlf` read again from `stream` through `runs` into `out` -- its header's VLF, id and
//! size checked against the run (a FormatError naming the stream and the offset when they disagree: the runs are
//! another stream's), its sector parity restored. False when no run holds the block.
bool ReadLogBlockAt(const RandomAccess &stream, const LogRuns &runs, size_t header_bytes, uint32_t vlf, uint32_t id,
					std::vector<uint8_t> &out);
//! The record at `lsn` read again: its block into `block`, which `out`'s bytes point into while it is kept. False when
//! no run holds its block or the block has no record at its slot.
bool ReadLogRecordAt(const RandomAccess &stream, const LogRuns &runs, size_t header_bytes, const Lsn &lsn,
					 std::vector<uint8_t> &block, LogRecord &out);

//! Spec 090 D11 step 1.4: a tail's log blocks read again by position (ReadLogBlockAt) and kept decoded -- their sector
//! parity restored, their records parsed -- up to `capacity` bytes, the least recently used dropped past it: what a
//! scan making recovered pages again reads each page's records through. For concurrent use (a scan's tasks share one):
//! a block is read outside the lock, so two tasks missing the same block both read it, and the second's is dropped.
class LogBlockCache {
public:
	LogBlockCache(const RandomAccess &stream, const LogRuns &runs, size_t header_bytes, uint64_t capacity);
	//! The record at `lsn` into `out`, its bytes valid while `hold` is kept. A FormatError when no run holds its block,
	//! or its block has no record at its slot.
	void RecordAt(const Lsn &lsn, LogRecord &out, std::shared_ptr<const void> &hold) const;
	uint64_t Capacity() const {
		return capacity_;
	}
	//! The blocks read from the stream so far (each miss): a test's, a counter's.
	uint64_t Reads() const;

	struct Block;

private:
	const RandomAccess &stream_;
	const LogRuns &runs_;
	const size_t header_bytes_;
	const uint64_t capacity_;
	mutable std::mutex lock_;
	//! Most recently used first; each entry its key ((vlf << 32) | block id) and its block.
	mutable std::list<std::pair<uint64_t, std::shared_ptr<const Block>>> order_;
	mutable std::unordered_map<uint64_t, std::list<std::pair<uint64_t, std::shared_ptr<const Block>>>::iterator> at_;
	mutable uint64_t bytes_ = 0;
	mutable uint64_t reads_ = 0;
};

//! What a cursor holds while it reads: the chunk it reads the stream by (4 MiB, a block never cut across
//! two) and one block beside it, for the memory its caller reserves (D17).
constexpr uint64_t LOG_CURSOR_BYTES = (4ull << 20) + (64ull << 10);

//! The tail's records one at a time, in ForEach's order: what a table function returns a chunk of per
//! call. Reads through the reader's stream as it goes (a chunk of 4 MiB at a time), telling it where before each
//! chunk, so the layer below reads ahead of it where that pays (spec 097 task 5).
class LogTailCursor {
public:
	explicit LogTailCursor(const LogTailReader &tail);
	//! The next record, false after the last; its bytes are valid until the next call. After the last, what its
	//! stream holds read ahead is let go.
	bool Next(LogRecord &out);
	//! Spec 090 D11: the runs of the blocks read so far (all of the tail's once Next returned false).
	const LogRuns &Runs() const {
		return runs_;
	}
	//! Spec 097 task 5: what its stream holds read ahead let go, for a reader that stops before the tail's end and
	//! keeps the cursor (restore mode's first pass stops at LastLSN while the second reads); reading on reads without.
	void StopReadingAhead() {
		ahead_.reset();
	}

private:
	bool NextBlock();

	const LogTailReader &tail_;
	size_t span_ = 0;
	uint64_t at_ = 0;  // within the span: the chunk's start
	std::vector<uint8_t> chunk_;
	size_t in_ = 0;	 // within the chunk: the next block
	bool span_ended_ = false;
	//! The block before the next one: each must follow it (NextBlock).
	bool has_previous_ = false;
	uint32_t previous_vlf_ = 0;
	uint32_t previous_id_ = 0;
	uint16_t previous_size_ = 0;
	std::vector<uint8_t> block_;
	std::vector<LogRecord> records_;
	size_t next_ = 0;
	//! Spec 097 task 5: the tail, every stream's, read in order (RandomAccess::ReadInOrder), told before each chunk;
	//! asked once, at the first chunk.
	std::unique_ptr<InOrderReads> ahead_;
	bool ahead_asked_ = false;
	LogRuns runs_;
};

//! The log tail of one backup file: its MQTL streams' data (each less its 2-byte lead-in), in file
//! order, as one sequence of log blocks. `stream` and `layout` are kept by reference.
class LogTailReader {
public:
	//! `block_header`: its blocks' header size, LogBlockHeaderBytes of the backup's SQL Server version.
	LogTailReader(const RandomAccess &stream, const MtfLayout &layout, size_t block_header);

	//! The tail's bytes.
	uint64_t Bytes() const {
		return bytes_;
	}
	//! Every record in log order (blocks as stored, a block's records by slot). A block that is not one
	//! -- a size that is no multiple of 512, a slot array or a record outside it -- is a FormatError
	//! naming the file and the offset. A block header of zeros ends its stream's blocks (the stream's
	//! unused end).
	void ForEach(const std::function<void(const LogRecord &)> &visit) const;

private:
	friend class LogTailCursor;
	struct Span {
		uint64_t offset;
		uint64_t length;
	};
	const RandomAccess &stream_;
	size_t block_header_;
	std::vector<Span> spans_;
	uint64_t bytes_ = 0;
};

//! The records of one log block of `size` bytes at `block` (sector parity already put back), each
//! given to `visit`; `where` names the block in a FormatError. What ForEach does per block: the
//! fuzz harness's entry point.
void ParseLogBlock(const uint8_t *block, size_t size, size_t header_bytes, const std::string &where,
				   const std::function<void(const LogRecord &)> &visit);
//! The size of a log block's header in a backup SQL Server `software_major` wrote (SSET): 72 bytes, the
//! first record after it (E3§6), from SQL Server 2019 (15) on; 48 on 2017 (14) and before.
size_t LogBlockHeaderBytes(uint8_t software_major);

//! Puts back the first byte of every 512-byte sector after the first, which the log overwrites with
//! its parity byte and keeps at `block[size - 1 - k]` (E3§6: 1.6 % of records misparsed without it).
void RestoreSectorParity(uint8_t *block, size_t size);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
