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

#include "backup/backup_crypto.hpp"
#include "backup/backup_lsn.hpp"
#include "backup/backup_mtf.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_set>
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
//! A PAGE rowset's page given a compression-information record (E26: LOP_COMPRESSION_INFO, context LCX_CLUSTERED, of no
//! transaction, slot -1, a 52-byte fixed part, its kind u32 @48).
constexpr uint8_t COMPRESSION_INFO = 0x14;
//! A rowset's description changed (LOP_HOBT_DDL, of the transaction; a 36-byte fixed part: u32 @24 the rowset's object
//! part, u16 @28 its index part, u16 @30 its partition part, u32 @32 the action -- 2, ALTER_HOBT; measured with
//! fn_dblog on 2017, 2019, 2022 and 2025: a TRUNCATE logs it for each rowset it empties, an ALTER COLUMN too, a DELETE
//! does not).
constexpr uint8_t HOBT_DDL = 0x89;
//! Accelerated database recovery (measured on 2019, 2022, 2025). A row an aborted transaction left changed is put back
//! to its committed version before the next transaction changes it, in a system transaction named
//! BTreeRow::RevertFromVersion: this record (2022 on; 2019 logs a MODIFY_ROW and a MARK_AS_GHOST), whose first element
//! is the whole record the slot then holds; its second an i32, the change of the rowset's row count, empty when none.
constexpr uint8_t REVERT_ROW = 0x7b;
//! The version information dropped off rows of a page (context 0x1a, no transaction, slot -1): u32 @48 the bytes freed,
//! u32 @52 the rows, then their slots as a bitmap; or five elements: that one, the slots of ghosts made rows again,
//! those of rows removed, its rowset's id, and a u64, how many of the removed no row count held (empty:
//! none).
constexpr uint8_t STRIP_VERSIONS = 0x7d;
constexpr uint8_t BEGIN_XACT = 0x80;
constexpr uint8_t COMMIT_XACT = 0x81;
constexpr uint8_t ABORT_XACT = 0x82;
//! A checkpoint's lists of transactions, and a rollback to a savepoint left to ADR's version store (fn_dblog's
//! LOP_CTR_NEST_ABORT): its first and last nested ids u32 @24 and @28 (specs/085-backup-reader-core/research/adr).
constexpr uint8_t XACT_CKPT = 0x98;
constexpr uint8_t ABORT_NESTED = 0xF4;
//! A transaction dropped from ADR's bookkeeping: in context ABORTED_CLEANED, one aborted -- whole or in part -- of
//! which the version cleaner has left no change on any page (2022: logged after the REVERT_ROWs that put its rows
//! back).
constexpr uint8_t FORGET_XACT = 0x85;
//! Spec 101 part 2: a transaction's changes of memory-optimized tables (LOP_HK; backup_in_memory).
constexpr uint8_t HK = 0xE6;
}  // namespace log_op

//! The contexts the fuzzy status reads beside the row contexts (fn_dump_dblog's LCX_ codes).
namespace log_context {
constexpr uint8_t INDEX_INTERIOR = 0x04;
constexpr uint8_t IAM = 0x0a;
//! ADR's version store: a row of it inserted (LCX_OFF_ROW_PVS).
constexpr uint8_t VERSION_STORE = 0x23;
//! ADR's aborted transactions, whole (a checkpoint's list, an ABORT_XACT not undone on the pages) and in part.
constexpr uint8_t ABORTED = 0x16;
constexpr uint8_t ABORTED_NESTED = 0x26;
//! An aborted transaction the version cleaner is done with (LCX_CTR_XACT_CLEANUP).
constexpr uint8_t ABORTED_CLEANED = 0x24;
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

//! fn_dblog's name of a log record's operation (LOP_INSERT_ROWS) and context (LCX_HEAP), as
//! mssql_backup_transaction_records lists them: the codes the reader has met, another by its code in hex (LOP_0x9B).
std::string LogOperationName(uint8_t op);
std::string LogContextName(uint8_t context);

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
	//! none, nor has one of an operation that names no page (a transaction's, a checkpoint's: NamesNoPage), which
	//! names no slot and no unit either. Its slot (@30) only in a fixed part of 32 bytes or more: LOP_MIGRATE_LOCKS has
	//! a page and no slot (30 bytes, measured on 2017; fn_dump_dblog gives the page).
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

//! Spec 090 C5: the time a BEGIN_XACT (@40), COMMIT_XACT or ABORT_XACT (@24) carries, a datetime (u32 1/300 s, i32 days
//! since 1900-01-01) of the server's local time, in 1/300 s; false for any other record.
bool TransactionTime(const LogRecord &record, int64_t &ticks);

//! Where a RESTORE ... WITH STOPAT = `ticks` stops: at the first of those records whose time is that or later. It is
//! left out, but for a COMMIT at that very time, the last record kept (measured on 2017 - 2025: 87 restores of 87 at
//! times with several commits and rollbacks each, 140 of 140 at a commit's own time).
enum class StopKind : uint8_t { None, Before, After };
StopKind StopsAt(const LogRecord &record, int64_t ticks);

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
//! -- in the address space of the stream the tail is read through (a family's data set, or the file; a striped set's
//! StripedLog, spec 101 part 4). Each MQTL stream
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

//! Spec 101 part 4: what a striped log's read holds beside its caller's bytes, at most: a family's units of the read
//! are read into it a slab at a time and dealt out (StripedLog::ReadAt; oluies's review of #821, (3)).
constexpr uint64_t STRIPED_READ_SCRATCH = 512ull << 10;
//! What a cursor holds while it reads: the chunk it reads the stream by (4 MiB, a block never cut across
//! two), one block beside it, and a striped log's scratch, for the memory its caller reserves (D17).
constexpr uint64_t LOG_CURSOR_BYTES = (4ull << 20) + (64ull << 10) + STRIPED_READ_SCRATCH;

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

//! Spec 101 part 4 (E2): what an MSTL block says of the log its MQTL stream carries -- one VLF's range, the same block
//! in every family of the set. u32 @56 the unit the range is cut into (64 KB), u64 @60 / @68 the range's start and end
//! as offsets in the log file, u32 @92 the VLF's sequence number, u64 @96 its size (a u64: a VLF of 4 831 772 672
//! bytes, measured, has 1 in bytes 100..103), u64 @104 its offset in the log file (sys.dm_db_log_info's
//! vlf_begin_offset). An MSTL of VLF 0 describes no log: not a range.
struct LogRange {
	uint32_t unit = 0;
	uint64_t start = 0;
	uint64_t end = 0;
	uint32_t vlf = 0;
	uint64_t vlf_size = 0;
	uint64_t vlf_begin = 0;
};
//! `bytes` (an MSTL block's first MSTL_HEADER_BYTES, what the walk keeps of it) as a log range into `out`: false for
//! an MSTL of no log (VLF 0). A range that is not one -- ending before it starts, outside its VLF, not in sectors, a
//! unit not a multiple of 512 -- is a FormatError naming `where`. An empty one is taken (OpenedHeaders' StripedLog
//! passes over it).
bool ReadLogRange(const uint8_t *bytes, const std::string &where, LogRange &out);

//! Spec 101 part 4 (E2): a striped set's log in log order. Its families split each VLF's range into units (LogRange::
//! unit, 64 KB) dealt in turn from the first family -- unit j to family j mod N, the (j div N)-th unit of that family's
//! MQTL stream for the range, the range's last unit padded with zeros --, so the log is put back by arithmetic. A range
//! whose streams do not hold that (a TDE database's compressed backup, part 5 E3: its log dealt by whole blocks) is put
//! back from its blocks' headers instead, when they cover it exactly (Range::blocks). Its
//! address space is the ranges one after another, each a span of LogTailReader; a read is served by the families'
//! streams, a family's units of it in one read. Every family must list the same ranges, and each range's stream must
//! hold exactly its share of units (none of an empty range, which is passed over); anything else is a FormatError
//! naming the family's file. `streams` (by family sequence number) are kept by reference; `layouts` are read once.
//! A read's errors name the log's offsets in this address space (Name says so), not a family's.
class StripedLog : public RandomAccess {
public:
	StripedLog(std::vector<const RandomAccess *> streams, std::vector<const MtfLayout *> layouts);

	uint64_t Size() const override {
		return size_;
	}
	void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override;
	const std::string &Name() const override {
		return name_;
	}
	//! The families' own reads ahead, each told the parts of [from, to) its stream holds, each a share of one stream's
	//! bound (RandomAccess::ReadInOrderAmong).
	std::unique_ptr<InOrderReads> ReadInOrder(uint64_t from, uint64_t to) const override;

	//! Spec 101 part 5 (E3): a whole log block one family's stream holds, where a range is dealt by blocks.
	struct DealtBlock {
		uint64_t at = 0;  // within its range
		uint64_t length = 0;
		size_t family = 0;
		uint64_t source = 0;  // where it lies in its family's stream
	};
	struct Range {
		LogRange log;
		uint64_t at = 0;  // where it starts in this stream
		uint64_t length = 0;
		//! Per family, where its MQTL stream's units start (past the 2-byte lead-in); unused for a family with none.
		std::vector<uint64_t> units_at;
		//! E3: a TDE database's compressed striped backup deals its log by whole blocks, not by units -- each family's
		//! stream its blocks in log order, the families' together the range, none twice. An entry is a run of a
		//! family's blocks that follow one another in its stream as in the log. Empty for a range dealt by units (E2).
		std::vector<DealtBlock> blocks;
	};
	const std::vector<Range> &Ranges() const {
		return ranges_;
	}

private:
	friend class StripedReadsAhead;
	//! The piece of [offset, offset + count) the stream holds in one place: its family and offset there, its length.
	struct Piece {
		size_t family;
		uint64_t at;
		uint64_t length;
	};
	Piece Locate(uint64_t offset, uint64_t count) const;
	//! The range holding `offset` (< Size()).
	const Range &RangeAt(uint64_t offset) const;

	std::vector<const RandomAccess *> streams_;
	std::vector<Range> ranges_;
	uint64_t size_ = 0;
	std::string name_;
};

//! Spec 101 part 5 (E3): the bit of a log block's u16 flags (@8) that marks it encrypted -- every block of a VLF a
//! TDE database's DEK encrypted (sys.dm_db_log_info's vlf_encryptor_thumbprint); 0x3 a plain block's flags, 0x7 an
//! encrypted one's.
constexpr uint16_t LOG_BLOCK_ENCRYPTED = 0x4;

//! Spec 101 part 5 (E3): the DEK a VLF's log was encrypted under, as its MSTL block names it -- @132 u32 20, the
//! certificate's thumbprint, u32 the wrapped key's length (the modulus', 256 .. 512), the wrapped key: the boot page's
//! FCBFileDEK form, the same bytes as the backup's SFIN in every backup measured. A VLF in clear has zeros there.
struct LogDek {
	uint32_t vlf = 0;
	Thumbprint thumbprint{};
	std::vector<uint8_t> wrapped;
};
//! `block`'s DEK into `out` when it is an MSTL of a VLF naming one (its header kept by the walk, MSTL_KEPT_BYTES);
//! false otherwise.
bool ReadLogDek(const MtfBlock &block, LogDek &out);

//! Spec 101 part 5 (E3): a TDE database's log read through `inner` (a family's stream, or a striped set's StripedLog):
//! the same bytes at the same offsets, and each encrypted block (LOG_BLOCK_ENCRYPTED) decrypted once its sector parity
//! is put back (UnsealLogBlock) -- its header in clear, its bytes from the header's end to the last whole cipher block
//! under its VLF's DEK, CBC, the IV the header's bytes 12-23 (its VLF, its block id, the u32 after them, 1 in every
//! block measured) then zeros -- and its flag cleared, so a block still marked is one no key was given for (the cursor
//! refuses it). A block not marked (a VLF written in clear) is left as it is. `key` gives the DEK of a VLF; null there
//! is a FormatError naming the block. `inner` is kept by reference.
class TdeLog : public RandomAccess {
public:
	TdeLog(const RandomAccess &inner, std::function<std::shared_ptr<const ContentKey>(uint32_t vlf)> key);

	uint64_t Size() const override {
		return inner_.Size();
	}
	void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override {
		inner_.ReadAt(offset, dest, count);
	}
	const std::string &Name() const override {
		return inner_.Name();
	}
	std::unique_ptr<InOrderReads> ReadInOrder(uint64_t from, uint64_t to) const override {
		return inner_.ReadInOrder(from, to);
	}
	std::unique_ptr<InOrderReads> ReadInOrderAmong(uint64_t from, uint64_t to, uint32_t readers) const override {
		return inner_.ReadInOrderAmong(from, to, readers);
	}
	void UnsealLogBlock(uint8_t *block, size_t size, size_t header_bytes) const override;

private:
	const RandomAccess &inner_;
	std::function<std::shared_ptr<const ContentKey>(uint32_t vlf)> key_;
};

//! `block` (`size` bytes, sector parity put back) decrypted in place under `key` when its flags mark it encrypted
//! (TdeLog's rule, E3), the mark cleared; false when they do not. What TdeLog does per block: the fuzz harness's entry
//! point.
bool DecryptLogBlock(const ContentKey &key, uint8_t *block, size_t size, size_t header_bytes);
//! Spec 101 part 5: a block (sector parity put back, unsealed by its stream) that is still marked encrypted -- a TDE
//! database's, read with no DEK for its VLF (a backup naming none, a database whose TDE is off now): a FormatError
//! naming it at `where`, never its ciphertext parsed. Blocks of 72-byte headers (2019 on) only: 2017's is unmeasured.
void RequireLogBlockInClear(const uint8_t *block, size_t size, size_t header_bytes, const std::string &where);

//! The log tail of a backup: its MQTL streams' data (each less its 2-byte lead-in), in file order, as one sequence of
//! log blocks -- a set of one family's, or a striped set's StripedLog ranges (spec 101 part 4). `stream` and `layout`
//! are kept by reference.
class LogTailReader {
public:
	//! `block_header`: its blocks' header size, LogBlockHeaderBytes of the backup's SQL Server version.
	LogTailReader(const RandomAccess &stream, const MtfLayout &layout, size_t block_header);
	//! Spec 101 part 4: a striped set's tail, `log`'s ranges in order (kept by reference).
	LogTailReader(const StripedLog &log, size_t block_header);
	//! Spec 101 part 5: the same ranges read through `stream` -- a TdeLog over `log` (both kept by reference).
	LogTailReader(const RandomAccess &stream, const StripedLog &log, size_t block_header);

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

//! A record's fields from its bytes (`length` of them at `r`, its header first, its fixed part checked to lie within
//! them by whoever cut it from its block): all of LogRecord but its LSN and its block's size.
void DecodeLogRecord(const uint8_t *r, uint16_t length, LogRecord &record);

//! Spec 090 C3's speed-ups (PR 6): the extents a SET_BITS of a bulk-changed map page (page 7 of its file's interval, of
//! 511,232 pages) sets, by key ((file << 32) | extent): from @48 of its fixed part u16 the first bit, u16 their count,
//! u16 the value (0: cleared, none). A bit is 32 past its extent's place in the interval (measured on 2019, 2022 and
//! 2025: every extent marked, so read, is in the log backup's data). False, none added, when it does not read.
bool AddMarkedExtents(const LogRecord &r, std::unordered_set<uint64_t> &marked);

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
