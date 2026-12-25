// Spec 085 task 26 (PR 5): the log tail's blocks and record headers (backup_log_tail.hpp).

#include "backup/backup_log_tail.hpp"

#include "backup/backup_bytes.hpp"
#include "connection/mssql_server_edition.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

//! A log block's header: u16 record count @2, u16 end of the slot array @4, u16 size @6, u32 VLF
//! sequence @12, u32 block id @16; its first record at 72 (E3§6), at 48 on SQL Server 2017
//! (LogBlockHeaderBytes).
constexpr size_t LONGEST_BLOCK_HEADER = 72;
constexpr size_t SHORTEST_BLOCK_HEADER = 48;
constexpr size_t SECTOR = 512;
//! A record's header up to its page and file (@24 .. @29), its slot (@30 .. @31), and its allocation unit's
//! high part (@46).
constexpr size_t RECORD_WITH_PAGE = 30;
constexpr size_t RECORD_WITH_SLOT = 32;
constexpr size_t RECORD_WITH_UNIT = 48;
//! The tail is read in chunks of this many bytes, a block never cut across two.
constexpr size_t CHUNK = 4u << 20;
//! Spec 101 parts 4-5 (E2, E3): the unit SQL Server reads its log in for a backup, 64 KB in every backup measured.
constexpr uint64_t LOG_READ_UNIT = 64u << 10;
static_assert(CHUNK + (1u << 16) <= LOG_CURSOR_BYTES, "a cursor's chunk and one block (a u16 size) within it");

uint16_t U16(const uint8_t *p) {
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
		   (static_cast<uint32_t>(p[3]) << 24);
}

bool AllZero(const uint8_t *p, size_t n) {
	for (size_t i = 0; i < n; i++) {
		if (p[i]) {
			return false;
		}
	}
	return true;
}

}  // namespace

bool IsRowOperation(uint8_t op) {
	switch (op) {
	case log_op::INSERT_ROWS:
	case log_op::DELETE_ROWS:
	case log_op::MODIFY_ROW:
	case log_op::MODIFY_COLUMNS:
	case log_op::DELETE_SPLIT:
		return true;
	default:
		return false;
	}
}

bool IsRowContext(uint8_t context) {
	switch (context) {
	case 0x01:	// LCX_HEAP
	case 0x02:	// LCX_CLUSTERED
	case 0x03:	// LCX_INDEX_LEAF
	case 0x05:	// LCX_TEXT_MIX
	case 0x06:	// LCX_TEXT_TREE
	case 0x13:	// LCX_MARK_AS_GHOST
		return true;
	default:
		return false;
	}
}

//! fn_dblog's names of the operations and contexts the reader has met (checked against fn_dump_dblog on
//! the committed samples and the load / fuzzy fixtures); another is spelled by its code.
namespace {

struct CodeName {
	uint8_t code;
	const char *name;
};

const CodeName OPERATION_NAMES[] = {
	{0x01, "LOP_FORMAT_PAGE"},
	{0x02, "LOP_INSERT_ROWS"},
	{0x03, "LOP_DELETE_ROWS"},
	{0x04, "LOP_MODIFY_ROW"},
	{0x05, "LOP_MODIFY_HEADER"},
	{0x06, "LOP_MODIFY_COLUMNS"},
	{0x07, "LOP_SET_BITS"},
	{0x0a, "LOP_SET_FREE_SPACE"},
	{0x0b, "LOP_DELETE_SPLIT"},
	{0x0d, "LOP_EXPUNGE_ROWS"},
	{0x10, "LOP_FILE_HDR_MODIFY"},
	{0x11, "LOP_CLEAR_GAM_BITS"},  // met on 2017 (fn_dump_dblog of log.trn)
	{0x12, "LOP_COUNT_DELTA"},
	{0x13, "LOP_ROOT_CHANGE"},
	{0x14, "LOP_COMPRESSION_INFO"},	 // met on 2017-2025 (page_window: a PAGE page's CI, spec 090 PR 4c)
	{0x15, "LOP_ENCRYPT_PAGE"},		 // spec 101 part 5: TDE's encryption scan (fn_dump_dblog names it, 2025)
	{0x16, "LOP_INSYSXACT"},
	{0x7b, "LOP_REVERT_ROW"},  // accelerated database recovery's, with those below (fn_dump_dblog, adr_chain, adr_on)
	{0x7d, "LOP_STRIP_VERSION_INFO"},
	{0x80, "LOP_BEGIN_XACT"},
	{0x81, "LOP_COMMIT_XACT"},
	{0x82, "LOP_ABORT_XACT"},
	{0x83, "LOP_PREP_XACT"},
	{0x84, "LOP_MARK_SAVEPOINT"},  // met on 2025 (fixture tail_window: a SAVE TRANSACTION)
	{0x85, "LOP_FORGET_XACT"},
	{0x86, "LOP_CREATE_FILE"},	// spec 101 E16: a data file added (fn_dump_dblog names it, 2017 - 2025: added_files)
	{0x87, "LOP_DROP_FILE"},	// a data file removed (added_files)
	{0x89, "LOP_HOBT_DDL"},		// met on 2025 (tail_window: an index rebuilt, a column altered)
	{0x8c, "LOP_HOBT_DELTA"},
	{0x8d, "LOP_LOCK_XACT"},
	{0x8e, "LOP_CREATE_STREAMFILE"},  // a memory-optimized filegroup's container added (added_mem)
	{0x8f, "LOP_MIGRATE_LOCKS"},
	{0x92, "LOP_MODIFY_STREAMFILE_HDR"},  // spec 101 part 2 (E4): a memory-optimized filegroup's container
	{0x95, "LOP_COPY_VERSION_INFO"},	  // met on 2017 - 2025 (versioned_chain; fn_dump_dblog names it, 2022)
	{0x96, "LOP_BEGIN_CKPT"},
	{0x98, "LOP_XACT_CKPT"},
	{0x99, "LOP_END_CKPT"},
	{0x9a, "LOP_BUF_WRITE"},  // met on 2019 / 2022 (fn_dump_dblog of the load fixture's log)
	{0xb0, "LOP_CREATE_ALLOCCHAIN"},
	{0xd3, "LOP_SHRINK_NOOP"},			// met on 2017 - 2025 (backup_options: the first log backup of a new database)
	{0xd6, "LOP_BULK_EXT_ALLOCATION"},	// met on 2017, 2022, 2025 (tail_window: rollback_grown)
	{0xdc, "LOP_RANGE_INSERT"},			// met on 2022 (added_reused; fn_dump_dblog names it)
	{0xdd, "LOP_INVALIDATE_CACHE"},		// met on 2025 (tail_window: DDL)
	{0xdf, "LOP_CSI_ROWGROUP"},			// met on 2019 - 2025 (columnstore_window: a rowgroup's state changed)
	{0xe1, "LOP_CSI_DBMP_INVALIDATION"},
	{0xe6, "LOP_HK"},			// spec 101 part 2 (E4): a memory-optimized table's changes, 2022 / 2025
	{0xe9, "LOP_HK_DEPLOYED"},	// spec 101 part 2 (E4): In-Memory OLTP set up in the database
	{0xf2, "LOP_SLOG_CKPT"},
	{0xf4, "LOP_CTR_NEST_ABORT"},  // accelerated database recovery: a rollback to a savepoint (fn_dblog, 2022)
};

const CodeName CONTEXT_NAMES[] = {
	{0x00, "LCX_NULL"},
	{0x01, "LCX_HEAP"},
	{0x02, "LCX_CLUSTERED"},
	{0x03, "LCX_INDEX_LEAF"},
	{0x04, "LCX_INDEX_INTERIOR"},
	{0x05, "LCX_TEXT_MIX"},
	{0x06, "LCX_TEXT_TREE"},
	{0x07, "LCX_DIAGNOSTICS"},	// met on 2025 (bulk_logged: fn_dump_dblog names it)
	{0x08, "LCX_GAM"},
	{0x09, "LCX_SGAM"},	 // met on 2022 (fixture tail_window)
	{0x0a, "LCX_IAM"},
	{0x0b, "LCX_PFS"},
	{0x0d, "LCX_OBJECT_ID"},  // met on 2025 (tail_window: an index rebuilt)
	{0x11, "LCX_FILE_HEADER"},
	{0x12, "LCX_SCHEMA_VERSION"},
	{0x13, "LCX_MARK_AS_GHOST"},
	{0x14, "LCX_BOOT_PAGE"},	// met on 2025 (bulk_logged: fn_dump_dblog names it)
	{0x16, "LCX_CTR_ABORTED"},	// accelerated database recovery's, with the two below (fn_dblog, 2022; fixture adr)
	{0x17, "LCX_BOOT_PAGE_CKPT"},
	{0x18, "LCX_DIFF_MAP"},
	{0x19, "LCX_ML_MAP"},  // met on 2025 (bulk_logged: the bulk-changed map, fn_dump_dblog names it)
	{0x1a, "LCX_REMOVE_VERSION_INFO"},
	{0x1c, "LCX_UNLINKED_REORG_PAGE"},	 // met on 2017 - 2025 (chain_c05: DBCC SHRINKFILE's LOP_INSYSXACT records)
	{0x1d, "LCX_BULK_OPERATION_PAGE"},	 // met on 2017, 2022, 2025 (tail_window: rollback_grown)
	{0x1f, "LCX_ENCRYPT_UNALLOC_PAGE"},	 // spec 101 part 5: TDE's encryption scan (fn_dump_dblog names it, 2025)
	{0x23, "LCX_OFF_ROW_PVS"},			 // a row of the persistent version store
	{0x24, "LCX_CTR_XACT_CLEANUP"},
	{0x25, "LCX_TRY_TRANSITION_TO_NON_CTR"},
	{0x26, "LCX_CTR_NEST_ABORTED"},
	{0x28, "LCX_LEDGER_TRANSACTIONS"},	// met on 2022, 2025 (table_kinds: a ledger database's LOP_XACT_CKPT)
};

//! `code`'s name among `names`, or `prefix` and the code in hex (LOP_0x9B) for one not met.
template <size_t N>
std::string NameOfCode(const CodeName (&names)[N], uint8_t code, const char *prefix) {
	for (const CodeName &n : names) {
		if (n.code == code) {
			return n.name;
		}
	}
	char buf[16];
	snprintf(buf, sizeof(buf), "%s0x%02X", prefix, code);
	return buf;
}

}  // namespace

std::string LogOperationName(uint8_t op) {
	return NameOfCode(OPERATION_NAMES, op, "LOP_");
}

std::string LogContextName(uint8_t context) {
	return NameOfCode(CONTEXT_NAMES, context, "LCX_");
}

bool TailReachesLast(const Lsn &reached, uint16_t block_size, const Lsn &last) {
	if (last.slot > 1) {
		return reached.vlf == last.vlf && reached.block == last.block && reached.slot + 1u == last.slot;
	}
	if (reached.vlf != last.vlf) {
		// LastLSN opens the next VLF (a VLF's sequence number is its predecessor's plus one): where this
		// one ends is not in the log. Not met in the fixtures (every tail measured ends in one VLF).
		return reached.vlf + 1u == last.vlf;
	}
	return reached.block + block_size / SECTOR == last.block;
}

void RestoreSectorParity(uint8_t *block, size_t size) {
	const size_t sectors = size / SECTOR;
	for (size_t k = 1; k < sectors; k++) {
		block[SECTOR * k] = block[size - 1 - k];
	}
}

size_t LogBlockHeaderBytes(uint8_t software_major) {
	// SQL Server 2017 and before: records from 48 on (measured in the oracle lane: record 1 of
	// every block of a 2017 backup at 48, where 2019's and later are at 72).
	return software_major != 0 && software_major < mssql::SQL_SERVER_2019 ? SHORTEST_BLOCK_HEADER
																		  : LONGEST_BLOCK_HEADER;
}

namespace {

//! Whether an operation's records name no page, whatever their fixed part's length: a transaction's, a checkpoint's, a
//! rowset's in memory. What they hold where a page's record has its page, slot and unit is their own -- a commit's
//! time, the LSN of the change a LOP_COPY_VERSION_INFO follows. fn_dump_dblog gives them no Page ID, Slot ID or
//! AllocUnitId (measured with 2025's on 76 log backups of the committed fixtures; 0xe1, 0xe9, 0xf2 and 0xf4, not met
//! there, with 2022's and 2025's on logs of their own). LOP_MIGRATE_LOCKS (0x8f) names a
//! page; an operation not met keeps what its length says.
bool NamesNoPage(uint8_t op) {
	switch (op) {
	case log_op::BEGIN_XACT:
	case log_op::COMMIT_XACT:
	case log_op::ABORT_XACT:
	case 0x83:	// LOP_PREP_XACT
	case 0x84:	// LOP_MARK_SAVEPOINT
	case 0x85:	// LOP_FORGET_XACT
	case 0x86:	// LOP_CREATE_FILE
	case 0x87:	// LOP_DROP_FILE
	case log_op::HOBT_DDL:
	case 0x8c:	// LOP_HOBT_DELTA
	case 0x8d:	// LOP_LOCK_XACT
	case 0x8e:	// LOP_CREATE_STREAMFILE
	case 0x92:	// LOP_MODIFY_STREAMFILE_HDR
	case 0x95:	// LOP_COPY_VERSION_INFO
	case 0x96:	// LOP_BEGIN_CKPT
	case log_op::XACT_CKPT:
	case 0x99:	// LOP_END_CKPT
	case 0x9a:	// LOP_BUF_WRITE
	case 0xb0:	// LOP_CREATE_ALLOCCHAIN
	case 0xd3:	// LOP_SHRINK_NOOP
	case 0xd6:	// LOP_BULK_EXT_ALLOCATION
	case 0xdc:	// LOP_RANGE_INSERT
	case 0xdd:	// LOP_INVALIDATE_CACHE
	case 0xdf:	// LOP_CSI_ROWGROUP
	case 0xe1:	// LOP_CSI_DBMP_INVALIDATION
	case 0xe6:	// LOP_HK
	case 0xe9:	// LOP_HK_DEPLOYED
	case 0xf2:	// LOP_SLOG_CKPT
	case 0xf4:	// LOP_CTR_NEST_ABORT
		return true;
	default:
		return false;
	}
}

}  // namespace

void DecodeLogRecord(const uint8_t *r, uint16_t length, LogRecord &record) {
	const uint16_t fixed = U16(r + 2);
	record.bytes = r;
	record.length = length;
	record.fixed_length = fixed;
	record.previous.vlf = U32(r + 4);
	record.previous.block = U32(r + 8);
	record.previous.slot = U16(r + 12);
	record.flags = U16(r + 14);
	record.transaction = (static_cast<uint64_t>(U16(r + 20)) << 32) | U32(r + 16);
	record.op = r[22];
	record.context = r[23];
	const bool names_page = !NamesNoPage(record.op);
	record.has_page = names_page && fixed >= RECORD_WITH_PAGE;
	record.page = record.has_page ? U32(r + 24) : 0;
	record.file = record.has_page ? U16(r + 28) : 0;
	record.has_slot = names_page && fixed >= RECORD_WITH_SLOT;
	record.slot = record.has_slot ? U16(r + 30) : 0;
	record.has_allocation_unit = names_page && fixed >= RECORD_WITH_UNIT;
	record.allocation_unit = record.has_allocation_unit ? (static_cast<uint64_t>(U16(r + 46)) << 48) |
															  (static_cast<uint64_t>(U32(r + 32)) << 16)
														: 0;
}

void ParseLogBlock(const uint8_t *block, size_t size, size_t header_bytes, const std::string &where,
				   const std::function<void(const LogRecord &)> &visit) {
	if (size < header_bytes || size % SECTOR) {
		throw FormatError(where + ": a log block of " + std::to_string(size) + " bytes (a multiple of 512 expected)");
	}
	const uint16_t count = U16(block + 2);
	const uint16_t slot_end = U16(block + 4);
	if (slot_end > size || slot_end < header_bytes + 2u * count) {
		throw FormatError(where + ": a log block whose slot array ends at " + std::to_string(slot_end) + " for " +
						  std::to_string(count) + " records in " + std::to_string(size) + " bytes");
	}
	const size_t records_end = slot_end - 2u * count;
	// Each record runs to the next one in the block, the last to the records' end.
	std::vector<uint16_t> starts(count);
	for (uint16_t i = 0; i < count; i++) {
		starts[i] = U16(block + slot_end - 2u * (i + 1u));
	}
	std::vector<uint16_t> sorted(starts);
	std::sort(sorted.begin(), sorted.end());
	// Two slots at one offset would give one record twice (review of #591).
	const auto twice = std::adjacent_find(sorted.begin(), sorted.end());
	if (twice != sorted.end()) {
		throw FormatError(where + ": two records at " + std::to_string(*twice));
	}
	LogRecord record;
	record.lsn.vlf = U32(block + 12);
	record.lsn.block = U32(block + 16);
	record.block_size = static_cast<uint16_t>(size);
	for (uint16_t i = 0; i < count; i++) {
		// The slot array runs backwards from its end: the first record's offset is its last entry.
		const size_t at = U16(block + slot_end - 2u * (i + 1u));
		const std::string record_where = where + ", record " + std::to_string(i + 1u);
		if (at < header_bytes || at + 4 > records_end) {
			throw FormatError(record_where + " at " + std::to_string(at) + ": outside the block's records (" +
							  std::to_string(header_bytes) + " .. " + std::to_string(records_end) + ")");
		}
		const uint16_t fixed = U16(block + at + 2);
		const size_t header = std::max<size_t>(fixed, 24);
		// The record runs to the next one (the last to the records' end): its fixed part within that, or
		// its page and unit fields would be the next record's bytes (review of #591).
		auto next = std::upper_bound(sorted.begin(), sorted.end(), static_cast<uint16_t>(at));
		const size_t end = next == sorted.end() ? records_end : std::min<size_t>(*next, records_end);
		if (at + header > end) {
			throw FormatError(record_where + ": a fixed part of " + std::to_string(fixed) + " bytes at " +
							  std::to_string(at) + " runs past the record's end (" + std::to_string(end) + ")");
		}
		record.lsn.slot = static_cast<uint16_t>(i + 1u);
		DecodeLogRecord(block + at, static_cast<uint16_t>(end - at), record);
		visit(record);
	}
}

LogTailReader::LogTailReader(const RandomAccess &stream, const MtfLayout &layout, size_t block_header)
	: stream_(stream), block_header_(block_header) {
	for (const auto &block : layout.blocks) {
		for (const auto &s : block.streams) {
			if (s.id != "MQTL" || s.length <= 2) {
				continue;
			}
			if (s.encryption != 0) {
				throw FormatError("backup file \"" + stream.Name() + "\": an encrypted log stream (spec 087)");
			}
			if (s.data_offset + s.length > stream.Size() || s.data_offset + s.length < s.data_offset) {
				throw FormatError("backup file \"" + stream.Name() + "\": a log stream at " +
								  std::to_string(s.data_offset) + " runs past the file's end");
			}
			// A stream's 2-byte lead-in is not log (§ Rules, MTF). Spec 101 part 5 (E3): the log it holds is its MSTL's
			// range, its last unit padded -- with zeros in a plain backup; a TDE database's compressed one holds a unit
			// more, its bytes what the buffer held before ("SPAD" and more, measured on 2025) -- so the range, not a
			// zero header, ends it. Taken where it lies within the stream (a range ReadLogRange takes; a log cut short
			// of LastLSN is caught at the tail's end); else, or with no MSTL, the stream is read to a zero header.
			uint64_t length = s.length - 2;
			LogRange range;
			bool ranged = false;
			if (block.type == "MSTL" && block.header.size() >= MSTL_HEADER_BYTES) {
				try {
					ranged = ReadLogRange(block.header.data(), stream.Name(), range);
				} catch (FormatError &) {
					ranged = false;	 // not E2's form: read as before
				}
			}
			if (ranged) {
				const uint64_t log = range.end - range.start;
				// Only what pads its last 64 KB unit is cut (E2; a TDE database's compressed backup holds a unit more,
				// its MSTL's unit field 4096 there: E3), never whole blocks of log.
				if (log <= length && length - log < 2 * LOG_READ_UNIT) {
					length = log;
				}
			}
			if (length) {
				spans_.push_back(Span{s.data_offset + 2, length});
				bytes_ += length;
			}
		}
	}
}

LogTailReader::LogTailReader(const StripedLog &log, size_t block_header) : LogTailReader(log, log, block_header) {}

LogTailReader::LogTailReader(const RandomAccess &stream, const StripedLog &log, size_t block_header)
	: stream_(stream), block_header_(block_header) {
	for (const auto &r : log.Ranges()) {
		spans_.push_back(Span{r.at, r.length});
		bytes_ += r.length;
	}
}

bool DecryptLogBlock(const ContentKey &key, uint8_t *block, size_t size, size_t header_bytes) {
	if (size < header_bytes || header_bytes < 24 || !(U16(block + 8) & LOG_BLOCK_ENCRYPTED)) {
		return false;
	}
	// E3: the IV is the header's bytes 12-23 -- the VLF, the block id and the u32 after them -- then zeros (3DES takes
	// its first 8); the bytes from the header's end to the last whole cipher block are encrypted, the rest (the sector
	// parity's saved bytes, past the block's records) are not.
	uint8_t iv[16] = {0};
	std::memcpy(iv, block + 12, 12);
	const size_t cipher = key.BlockSize();
	DecryptCbc(key, iv, block + header_bytes, (size - header_bytes) / cipher * cipher);
	block[8] = static_cast<uint8_t>(block[8] & ~LOG_BLOCK_ENCRYPTED);  // in clear now
	return true;
}

void RequireLogBlockInClear(const uint8_t *block, size_t size, size_t header_bytes, const std::string &where) {
	if (header_bytes >= LONGEST_BLOCK_HEADER && size >= header_bytes && (U16(block + 8) & LOG_BLOCK_ENCRYPTED)) {
		throw FormatError(
			where + ": an encrypted log block (TDE, VLF " + std::to_string(U32(block + 12)) +
			") with no DEK for it: its database's DEK not named by the backup, or its TDE turned off since");
	}
}

bool ReadLogDek(const MtfBlock &block, LogDek &out) {
	constexpr size_t AT = 132;
	const auto &h = block.header;
	if (block.type != "MSTL" || h.size() < AT + 28) {
		return false;
	}
	ByteReader r(h.data(), h.size(), "an MSTL block's DEK");
	const uint32_t vlf = r.U32(92);
	const uint32_t wrapped = r.U32(AT + 24);
	if (vlf == 0 || r.U32(AT) != 20 || wrapped < 256 || wrapped > 512 || AT + 28 + wrapped > h.size()) {
		return false;
	}
	LogDek dek;
	dek.vlf = vlf;
	std::memcpy(dek.thumbprint.data(), h.data() + AT + 4, 20);
	if (std::all_of(dek.thumbprint.begin(), dek.thumbprint.end(), [](uint8_t b) { return b == 0; })) {
		return false;
	}
	dek.wrapped.assign(h.begin() + AT + 28, h.begin() + AT + 28 + wrapped);
	out = std::move(dek);
	return true;
}

TdeLog::TdeLog(const RandomAccess &inner, std::function<std::shared_ptr<const ContentKey>(uint32_t vlf)> key)
	: inner_(inner), key_(std::move(key)) {}

void TdeLog::UnsealLogBlock(uint8_t *block, size_t size, size_t header_bytes) const {
	if (size < header_bytes || header_bytes < 24 || !(U16(block + 8) & LOG_BLOCK_ENCRYPTED)) {
		return;
	}
	const uint32_t vlf = U32(block + 12);
	const auto key = key_ ? key_(vlf) : nullptr;
	if (!key) {
		throw FormatError("backup file \"" + Name() + "\": the log block of VLF " + std::to_string(vlf) + " block " +
						  std::to_string(U32(block + 16)) + " is encrypted (TDE) and its DEK was not selected");
	}
	DecryptLogBlock(*key, block, size, header_bytes);
}

bool ReadLogRange(const uint8_t *bytes, const std::string &where, LogRange &out) {
	ByteReader r(bytes, MSTL_HEADER_BYTES, "an MSTL block");
	LogRange range;
	range.vlf = r.U32(92);
	if (range.vlf == 0) {
		return false;
	}
	range.unit = r.U32(56);
	range.start = r.U64(60);
	range.end = r.U64(68);
	range.vlf_size = r.U64(96);
	range.vlf_begin = r.U64(104);
	const std::string vlf = "VLF " + std::to_string(range.vlf) + "'s log range";
	if (range.unit == 0 || range.unit % SECTOR != 0) {
		throw FormatError(where + ": " + vlf + " is cut into units of " + std::to_string(range.unit) +
						  " bytes, not a whole number of sectors");
	}
	// An empty range (start = end: not seen, but a tail whose LastLSN opens a VLF could name it) is taken; its
	// families must hold no unit of it.
	if (range.end < range.start || range.start < range.vlf_begin || range.end - range.vlf_begin > range.vlf_size ||
		(range.start - range.vlf_begin) % SECTOR != 0 || (range.end - range.vlf_begin) % SECTOR != 0) {
		throw FormatError(where + ": " + vlf + ", " + std::to_string(range.start) + " .. " + std::to_string(range.end) +
						  ", is not in sectors within the VLF's " + std::to_string(range.vlf_size) + " bytes at " +
						  std::to_string(range.vlf_begin));
	}
	out = range;
	return true;
}

StripedLog::StripedLog(std::vector<const RandomAccess *> streams, std::vector<const MtfLayout *> layouts)
	: streams_(std::move(streams)) {
	const size_t n = streams_.size();
	if (n == 0 || layouts.size() != n) {
		throw FormatError("a striped set's log: " + std::to_string(n) + " families and " +
						  std::to_string(layouts.size()) + " layouts");
	}
	name_ = streams_.front()->Name() + " (the log of its " + std::to_string(n) + " families, in log order)";
	// Each family's ranges in file order, with its MQTL stream for each (null where it holds no unit).
	std::vector<std::vector<std::pair<LogRange, const MtfStream *>>> listed(n);
	for (size_t f = 0; f < n; f++) {
		const RandomAccess &file = *streams_[f];
		const std::string where = "backup file \"" + file.Name() + "\"";
		for (const auto &block : layouts[f]->blocks) {
			if (block.type != "MSTL") {
				continue;
			}
			// The range as the walk kept it with the block's header; read here only for a layout made otherwise.
			uint8_t read[MSTL_HEADER_BYTES];
			const uint8_t *bytes = block.header.data();
			if (block.header.size() < MSTL_HEADER_BYTES) {
				if (block.offset > file.Size() || file.Size() - block.offset < MSTL_HEADER_BYTES) {
					throw FormatError(where + ": the MSTL block at " + std::to_string(block.offset) +
									  " runs past the file's end");
				}
				file.ReadAt(block.offset, read, MSTL_HEADER_BYTES);
				bytes = read;
			}
			LogRange range;
			if (!ReadLogRange(bytes, where + ", the MSTL block at " + std::to_string(block.offset), range)) {
				continue;
			}
			const MtfStream *units = block.Stream("MQTL");
			if (units && units->length <= 2) {
				units = nullptr;
			}
			if (units && units->encryption != 0) {
				throw FormatError(where + ": an encrypted log stream (spec 087)");
			}
			if (units && (units->data_offset > file.Size() || file.Size() - units->data_offset < units->length)) {
				throw FormatError(where + ": a log stream at " + std::to_string(units->data_offset) +
								  " runs past the file's end");
			}
			listed[f].emplace_back(range, units);
		}
	}
	const std::string first = "backup file \"" + streams_.front()->Name() + "\"";
	if (listed.front().empty()) {
		throw FormatError(first + ": a striped set whose log names no range (no MSTL block of a VLF)");
	}
	auto same = [](const LogRange &a, const LogRange &b) {
		return a.unit == b.unit && a.start == b.start && a.end == b.end && a.vlf == b.vlf && a.vlf_size == b.vlf_size &&
			   a.vlf_begin == b.vlf_begin;
	};
	for (size_t i = 0; i < listed.front().size(); i++) {
		const LogRange &log = listed.front()[i].first;
		if (i > 0) {
			const LogRange &before = listed.front()[i - 1].first;
			if (log.vlf < before.vlf || (log.vlf == before.vlf && log.start < before.end)) {
				throw FormatError(first + ": VLF " + std::to_string(log.vlf) + "'s log range follows VLF " +
								  std::to_string(before.vlf) + "'s, not in log order");
			}
		}
		Range range;
		range.log = log;
		range.at = size_;
		range.length = log.end - log.start;
		range.units_at.assign(n, 0);
		std::vector<uint64_t> stream_bytes(n, 0);
		// E2: a range in 64 KB units is dealt by them; E3: a TDE database's compressed backup names 4096 there and
		// deals its log by whole blocks. Measured both ways, no other.
		const bool by_units = log.unit == LOG_READ_UNIT;
		// Not (length + unit - 1) / unit: with a u64 VLF size a range can be near 2^64 long, and that wraps to no unit.
		const uint64_t count = range.length / log.unit + (range.length % log.unit != 0);
		for (size_t f = 0; f < n; f++) {
			const std::string where = "backup file \"" + streams_[f]->Name() + "\"";
			if (listed[f].size() != listed.front().size() || !same(listed[f][i].first, log)) {
				throw FormatError(where + ": its log ranges (MSTL blocks) are not those of " + first +
								  ", the set's first family");
			}
			// Unit j is family j mod n's: this family's share of the range's units, the last padded.
			const uint64_t share = count > f ? (count - f - 1) / n + 1 : 0;
			const MtfStream *units = listed[f][i].second;
			const uint64_t held = units ? units->length - 2 : 0;
			if (by_units && (held % log.unit != 0 || held / log.unit != share)) {
				throw FormatError(where + ": VLF " + std::to_string(log.vlf) + "'s log stream holds " +
								  std::to_string(held) + " bytes, not its " + std::to_string(share) + " units of " +
								  std::to_string(log.unit) + " (a range of " + std::to_string(count) +
								  " units dealt to " + std::to_string(n) + " families)");
			}
			if (units) {
				range.units_at[f] = units->data_offset + 2;	 // past the 2-byte lead-in (§ Rules, MTF)
				stream_bytes[f] = held;
			}
		}
		if (!by_units && range.length) {
			// E3: dealt by whole blocks -- each family's stream its blocks of this VLF in log order (then its padding),
			// put back from their headers when together they cover the range once, block after block.
			const uint32_t first_id = static_cast<uint32_t>((log.start - log.vlf_begin) / SECTOR);
			const uint32_t last_id = static_cast<uint32_t>((log.end - log.vlf_begin) / SECTOR);
			// A family's blocks that follow one another in the log as in its stream are one run, joined as they are
			// read: an entry a run, not one a block, while the range is put together too (a VLF of GBs is millions of
			// blocks; E3's families hold runs of tens) -- the final review of #829.
			std::vector<std::pair<uint32_t, DealtBlock>> found;
			for (size_t f = 0; f < n; f++) {
				uint32_t next_id = first_id;  // in log order: each block past the one before it
				for (uint64_t at = 0; at + 20 <= stream_bytes[f];) {
					uint8_t head[20];
					streams_[f]->ReadAt(range.units_at[f] + at, head, sizeof(head));
					const uint16_t size = U16(head + 6);
					const uint32_t id = U32(head + 16);
					if (size == 0 || size % SECTOR != 0 || U32(head + 12) != log.vlf || id < next_id || id >= last_id ||
						at + size > stream_bytes[f]) {
						// The family's blocks of this VLF end; what follows pads its stream -- leftover buffer bytes,
						// which may begin with an earlier block's header of this VLF: not past the one before it.
						break;
					}
					auto *last = found.empty() || found.back().second.family != f ? nullptr : &found.back();
					if (last && last->first + last->second.length / SECTOR == id) {
						last->second.length += size;
					} else {
						DealtBlock block;
						block.length = size;
						block.family = f;
						block.source = range.units_at[f] + at;
						found.emplace_back(id, block);
					}
					next_id = id + size / SECTOR;
					at += size;
				}
			}
			std::sort(found.begin(), found.end(),
					  [](const std::pair<uint32_t, DealtBlock> &a, const std::pair<uint32_t, DealtBlock> &b) {
						  return a.first < b.first;
					  });
			uint64_t covered = 0;
			bool whole = true;
			for (const auto &b : found) {
				whole = whole && b.first == first_id + covered / SECTOR;
				if (!whole) {
					break;
				}
				DealtBlock block = b.second;
				block.at = covered;
				covered += block.length;
				// Runs of one family adjacent in the log and in its stream (as read, joined above): one entry, read at
				// once.
				DealtBlock *last = range.blocks.empty() ? nullptr : &range.blocks.back();
				if (last && last->family == block.family && last->source + last->length == block.source) {
					last->length += block.length;
				} else {
					range.blocks.push_back(block);
				}
			}
			if (!whole || covered != range.length) {
				throw FormatError(first + ": VLF " + std::to_string(log.vlf) +
								  "'s log range, dealt by blocks (a unit of " + std::to_string(log.unit) +
								  "), is not its families' blocks once, block after block (" + std::to_string(covered) +
								  " of its " + std::to_string(range.length) + " bytes in order)");
			}
		}
		if (range.length) {	 // an empty range holds nothing to read
			if (range.length > UINT64_MAX - size_) {
				throw FormatError(first + ": VLF " + std::to_string(log.vlf) +
								  "'s log range runs the set's log past 2^64 bytes");
			}
			size_ += range.length;
			ranges_.push_back(std::move(range));
		}
	}
}

const StripedLog::Range &StripedLog::RangeAt(uint64_t offset) const {
	auto next =
		std::upper_bound(ranges_.begin(), ranges_.end(), offset, [](uint64_t at, const Range &r) { return at < r.at; });
	return *(next - 1);	 // offset < size_, so a range starts at or before it
}

StripedLog::Piece StripedLog::Locate(uint64_t offset, uint64_t count) const {
	const Range &r = RangeAt(offset);
	const uint64_t pos = offset - r.at;
	if (!r.blocks.empty()) {
		auto next = std::upper_bound(r.blocks.begin(), r.blocks.end(), pos,
									 [](uint64_t at, const DealtBlock &b) { return at < b.at; });
		const DealtBlock &b = *(next - 1);
		Piece piece;
		piece.family = b.family;
		piece.at = b.source + (pos - b.at);
		piece.length = std::min(count, b.at + b.length - pos);
		return piece;
	}
	const uint64_t unit = r.log.unit;
	const uint64_t j = pos / unit;
	const uint64_t within = pos % unit;
	const size_t n = streams_.size();
	Piece piece;
	piece.family = static_cast<size_t>(j % n);
	piece.at = r.units_at[piece.family] + (j / n) * unit + within;
	piece.length = std::min(count, std::min(unit - within, r.length - pos));
	return piece;
}

void StripedLog::ReadAt(uint64_t offset, uint8_t *dest, size_t count) const {
	if (offset > size_ || count > size_ - offset) {
		throw FormatError("backup file \"" + name_ + "\": a read of " + std::to_string(count) + " bytes at " +
						  std::to_string(offset) + " runs past the log's " + std::to_string(size_) + " bytes");
	}
	const uint64_t n = streams_.size();
	std::vector<uint8_t> held;
	while (count) {
		const Range &r = RangeAt(offset);
		const uint64_t unit = r.log.unit;
		const uint64_t pos = offset - r.at;
		const uint64_t take = std::min<uint64_t>(count, r.length - pos);
		const uint64_t first = pos / unit, last = (pos + take - 1) / unit;
		if (!r.blocks.empty()) {
			// Dealt by blocks (spec 101 part 5, E3): each block's piece read where it lies, straight into place.
			for (uint64_t at = offset; at < offset + take;) {
				const Piece piece = Locate(at, offset + take - at);
				streams_[piece.family]->ReadAt(piece.at, dest + (at - offset), piece.length);
				at += piece.length;
			}
		} else {
			// A family's units of it lie one after another in its stream: read a slab of them at a time (a remote
			// family not read ahead pays a request a slab, not one a unit), dealt out unit by unit. A slab is
			// STRIPED_READ_SCRATCH at most, held within the cursor's reservation (LOG_CURSOR_BYTES); a unit longer than
			// that is read alone, straight into place.
			const uint64_t slab = std::max<uint64_t>(1, STRIPED_READ_SCRATCH / unit);
			for (uint64_t f = 0; f < n; f++) {
				const uint64_t j0 = first + (f + n - first % n) % n;  // its first unit at or after `first`
				if (j0 > last) {
					continue;
				}
				const uint64_t j1 = last - (last % n + n - f) % n;	// its last at or before `last`
				for (uint64_t s0 = j0; s0 <= j1; s0 += slab * n) {
					const uint64_t s1 = std::min(j1, s0 + (slab - 1) * n);	// the slab's last unit
					const uint64_t from = s0 == first ? pos % unit : 0;
					const uint64_t until = s1 == last ? (pos + take - 1) % unit + 1 : unit;
					const uint64_t at = r.units_at[f] + (s0 / n) * unit + from;
					if (s0 == s1) {
						streams_[f]->ReadAt(at, dest + (s0 * unit + from - pos), static_cast<size_t>(until - from));
						continue;
					}
					const uint64_t length = (s1 / n - s0 / n) * unit + until - from;
					held.resize(static_cast<size_t>(length));
					streams_[f]->ReadAt(at, held.data(), static_cast<size_t>(length));
					for (uint64_t j = s0; j <= s1; j += n) {
						const uint64_t lo = j == first ? pos % unit : 0;
						const uint64_t hi = j == last ? (pos + take - 1) % unit + 1 : unit;
						std::memcpy(dest + (j * unit + lo - pos), held.data() + ((j / n - s0 / n) * unit + lo - from),
									static_cast<size_t>(hi - lo));
					}
				}
			}
		}
		offset += take;
		dest += take;
		count -= static_cast<size_t>(take);
	}
}

//! A striped log's reads ahead: each family's own, told the parts of the log its stream holds, in order, and given a
//! share of one stream's bound (ReadInOrderAmong): the set together reads about as far ahead as one file would, but
//! never less than a piece a family (so many families under a small budget hold more; oluies's review of #821, (6)).
//! "In order" per family holds because a unit (64 KB) is longer than any log block (60 KB): the cursor's re-read of a
//! block a chunk cut goes back within one unit, never into a family's earlier one.
class StripedReadsAhead : public InOrderReads {
public:
	StripedReadsAhead(const StripedLog &log, uint64_t from, uint64_t to) : log_(log), ahead_(log.streams_.size()) {
		const size_t n = log.streams_.size();
		std::vector<uint64_t> low(n, UINT64_MAX), high(n, 0);
		// Each family's bounds from the unit layout, range by range: a step a range, not one a unit (oluies's review of
		// #821, (2): a log of a TiB is 16M units).
		for (size_t i = static_cast<size_t>(&log.RangeAt(from) - log.ranges_.data());
			 i < log.ranges_.size() && log.ranges_[i].at < to; i++) {
			const auto &r = log.ranges_[i];
			const uint64_t a = std::max(from, r.at) - r.at, b = std::min(to, r.at + r.length) - r.at;
			if (!r.blocks.empty()) {
				// Dealt by blocks (spec 101 part 5): a family's blocks lie in its stream in log order, so its bounds
				// are its first block's in the window and its last's -- looked for from the window's two ends, stopping
				// once every family is seen (all the window's blocks only where a family has none of it).
				auto at_or_before = [&](uint64_t pos) {
					return static_cast<size_t>(
						std::upper_bound(r.blocks.begin(), r.blocks.end(), pos,
										 [](uint64_t x, const StripedLog::DealtBlock &d) { return x < d.at; }) -
						r.blocks.begin() - 1);
				};
				const size_t i0 = at_or_before(a), i1 = at_or_before(b - 1);
				std::vector<bool> seen_low(n, false), seen_high(n, false);
				size_t found = 0;
				for (size_t k = i0; k <= i1 && found < n; k++) {
					const auto &d = r.blocks[k];
					if (!seen_low[d.family]) {
						seen_low[d.family] = true;
						found++;
						low[d.family] = std::min(low[d.family], d.source + (a > d.at ? a - d.at : 0));
					}
				}
				found = 0;
				for (size_t k = i1 + 1; k-- > i0 && found < n;) {
					const auto &d = r.blocks[k];
					if (!seen_high[d.family]) {
						seen_high[d.family] = true;
						found++;
						high[d.family] = std::max(high[d.family], d.source + std::min(b, d.at + d.length) - d.at);
					}
				}
				continue;
			}
			const uint64_t unit = r.log.unit;
			const uint64_t first = a / unit, last = (b - 1) / unit;
			for (size_t f = 0; f < n; f++) {
				const uint64_t j0 = first + (f + n - first % n) % n;
				if (j0 > last) {
					continue;
				}
				const uint64_t j1 = last - (last % n + n - f) % n;
				const uint64_t lo = r.units_at[f] + (j0 / n) * unit + (j0 == first ? a % unit : 0);
				const uint64_t hi = r.units_at[f] + (j1 / n) * unit + (j1 == last ? (b - 1) % unit + 1 : unit);
				low[f] = std::min(low[f], lo);
				high[f] = std::max(high[f], hi);
			}
		}
		uint32_t readers = 0;
		for (size_t f = 0; f < n; f++) {
			readers += low[f] < high[f] ? 1 : 0;
		}
		for (size_t f = 0; f < n; f++) {
			if (low[f] < high[f]) {
				ahead_[f] = log.streams_[f]->ReadInOrderAmong(low[f], high[f], readers);
			}
		}
	}
	void Before(uint64_t offset, uint64_t count) override {
		const uint64_t end = std::min(offset + count, log_.size_);
		for (uint64_t at = offset; at < end;) {
			const auto piece = log_.Locate(at, end - at);
			if (ahead_[piece.family]) {
				ahead_[piece.family]->Before(piece.at, piece.length);
			}
			at += piece.length;
		}
	}

private:
	const StripedLog &log_;
	std::vector<std::unique_ptr<InOrderReads>> ahead_;
};

std::unique_ptr<InOrderReads> StripedLog::ReadInOrder(uint64_t from, uint64_t to) const {
	to = std::min(to, size_);
	if (from >= to) {
		return nullptr;
	}
	return std::unique_ptr<InOrderReads>(new StripedReadsAhead(*this, from, to));
}

bool TransactionTime(const LogRecord &record, int64_t &ticks) {
	size_t at;
	if (record.op == log_op::BEGIN_XACT) {
		at = 40;
	} else if (record.op == log_op::COMMIT_XACT || record.op == log_op::ABORT_XACT) {
		at = 24;
	} else {
		return false;
	}
	if (record.fixed_length < at + 8 || record.length < at + 8) {
		return false;
	}
	uint32_t time = 0, days = 0;
	for (size_t i = 0; i < 4; i++) {
		time |= static_cast<uint32_t>(record.bytes[at + i]) << (8 * i);
		days |= static_cast<uint32_t>(record.bytes[at + 4 + i]) << (8 * i);
	}
	ticks = static_cast<int64_t>(static_cast<int32_t>(days)) * 24 * 3600 * 300 + time;
	return true;
}

StopKind StopsAt(const LogRecord &record, int64_t ticks) {
	int64_t time;
	if (!TransactionTime(record, time) || time < ticks) {
		return StopKind::None;
	}
	return record.op == log_op::COMMIT_XACT && time == ticks ? StopKind::After : StopKind::Before;
}

std::vector<LogElement> RowLogElements(const LogRecord &record, const std::string &where) {
	std::vector<LogElement> elements;
	const size_t fixed = record.fixed_length;
	if (!record.bytes || fixed + 2 > record.length) {
		return elements;
	}
	const uint16_t n = U16(record.bytes + fixed);
	if (fixed + 2 + 2u * n > record.length) {
		throw FormatError(where + ": a record of " + std::to_string(record.length) + " bytes lists " +
						  std::to_string(n) + " elements past its end");
	}
	size_t at = (fixed + 2 + 2u * n + 3) & ~static_cast<size_t>(3);
	for (uint16_t i = 0; i < n; i++) {
		const uint16_t length = U16(record.bytes + fixed + 2 + 2u * i);
		if (at + length > record.length) {
			throw FormatError(where + ": element " + std::to_string(i) + " of " + std::to_string(length) +
							  " bytes runs past its record (" + std::to_string(record.length) + " bytes)");
		}
		LogElement e;
		e.data = record.bytes + at;
		e.length = length;
		elements.push_back(e);
		at = (at + length + 3) & ~static_cast<size_t>(3);
	}
	return elements;
}

void LogRuns::Add(uint32_t vlf, uint32_t id, uint64_t offset, uint32_t size) {
	if (!runs_.empty()) {
		LogRun &last = runs_.back();
		if (last.vlf == vlf && last.length % SECTOR == 0 && id == last.first + last.length / SECTOR &&
			offset == last.offset + last.length) {
			last.length += size;
			return;
		}
	}
	LogRun run;
	run.vlf = vlf;
	run.first = id;
	run.offset = offset;
	run.length = size;
	runs_.push_back(run);
}

const LogRun *LogRuns::Find(uint32_t vlf, uint32_t id) const {
	// In log order: by VLF, then by first block.
	auto after = std::upper_bound(runs_.begin(), runs_.end(), std::make_pair(vlf, id),
								  [](const std::pair<uint32_t, uint32_t> &key, const LogRun &run) {
									  return key.first != run.vlf ? key.first < run.vlf : key.second < run.first;
								  });
	if (after == runs_.begin()) {
		return nullptr;
	}
	const LogRun &run = *(after - 1);
	if (run.vlf != vlf || id < run.first || (static_cast<uint64_t>(id) - run.first) * SECTOR >= run.length) {
		return nullptr;
	}
	return &run;
}

bool ReadLogBlockAt(const RandomAccess &stream, const LogRuns &runs, size_t header_bytes, uint32_t vlf, uint32_t id,
					std::vector<uint8_t> &out) {
	const LogRun *run = runs.Find(vlf, id);
	if (!run) {
		return false;
	}
	const uint64_t at = run->offset + (static_cast<uint64_t>(id) - run->first) * SECTOR;
	const std::string where = "backup file \"" + stream.Name() + "\", the log block at " + std::to_string(at);
	out.resize(header_bytes);
	stream.ReadAt(at, out.data(), header_bytes);
	const uint16_t size = U16(out.data() + 6);
	if (U32(out.data() + 12) != vlf || U32(out.data() + 16) != id || size < header_bytes ||
		at + size > run->offset + run->length) {
		throw FormatError(where + ": not VLF " + std::to_string(vlf) + " block " + std::to_string(id) +
						  " as the tail's first read found it there");
	}
	out.resize(size);
	stream.ReadAt(at, out.data(), size);
	if (size % SECTOR == 0) {
		RestoreSectorParity(out.data(), size);
		stream.UnsealLogBlock(out.data(), size, header_bytes);	// a TDE database's block decrypted (spec 101 part 5)
		RequireLogBlockInClear(out.data(), size, header_bytes, where);
	}
	return true;
}

bool ReadLogRecordAt(const RandomAccess &stream, const LogRuns &runs, size_t header_bytes, const Lsn &lsn,
					 std::vector<uint8_t> &block, LogRecord &out) {
	if (!ReadLogBlockAt(stream, runs, header_bytes, lsn.vlf, lsn.block, block)) {
		return false;
	}
	bool found = false;
	ParseLogBlock(block.data(), block.size(), header_bytes,
				  "backup file \"" + stream.Name() + "\", the log block of LSN " + lsn.ToDecimal(),
				  [&](const LogRecord &r) {
					  if (r.lsn.slot == lsn.slot) {
						  out = r;
						  found = true;
					  }
				  });
	return found;
}

LogTailCursor::LogTailCursor(const LogTailReader &tail) : tail_(tail) {}

bool LogTailCursor::NextBlock() {
	const auto &stream = tail_.stream_;
	while (span_ < tail_.spans_.size()) {
		const auto &span = tail_.spans_[span_];
		if (span_ended_ || at_ + in_ + tail_.block_header_ > span.length) {
			span_++;
			at_ = 0;
			in_ = 0;
			chunk_.clear();
			span_ended_ = false;
			continue;
		}
		if (in_ + tail_.block_header_ > chunk_.size()) {
			// A chunk from the next block on: whole blocks are parsed from it.
			at_ += in_;
			in_ = 0;
			const size_t take = static_cast<size_t>(std::min<uint64_t>(CHUNK, span.length - at_));
			if (!ahead_asked_) {
				// Spec 097 task 5: the rest of the tail is read in order, start to end (chunks only move on).
				ahead_asked_ = true;
				const auto &last = tail_.spans_.back();
				ahead_ = stream.ReadInOrder(span.offset + at_, last.offset + last.length);
			}
			if (ahead_) {
				ahead_->Before(span.offset + at_, take);
			}
			chunk_.resize(take);
			stream.ReadAt(span.offset + at_, chunk_.data(), take);
			if (take < tail_.block_header_) {
				span_ended_ = true;
				continue;
			}
		}
		const uint8_t *head = chunk_.data() + in_;
		const uint16_t size = U16(head + 6);
		const std::string where =
			"backup file \"" + stream.Name() + "\", the log block at " + std::to_string(span.offset + at_ + in_);
		if (size == 0) {
			if (!AllZero(head, tail_.block_header_)) {
				throw FormatError(where + ": a block of size 0");
			}
			span_ended_ = true;	 // the stream's unused end
			continue;
		}
		if (at_ + in_ + size > span.length) {
			throw FormatError(where + ": a block of " + std::to_string(size) + " bytes runs past its stream");
		}
		if (in_ + size > chunk_.size()) {
			if (in_ == 0) {
				// No block whole in a full chunk: only a block larger than CHUNK, which a u16 size cannot be.
				throw FormatError(where + ": a block larger than the tail reads at once");
			}
			at_ += in_;	 // read again from this block
			in_ = 0;
			chunk_.clear();
			continue;
		}
		// Each block follows the one before it, across the streams too: the next in its VLF (its id plus the
		// sectors before it), or one of the next VLF (review of #591: a tail with its middle missing was
		// summarised). Caught: a block missing within a VLF, a VLF skipped, a block twice, an older one. Not
		// caught: a VLF's blocks cut short where the next stream starts the next VLF -- where a VLF ends is
		// not in the backup; LastLSN's check catches it at the tail's end only. A stream ends in zeros after
		// its last block, in a VLF reused too (measured on 2025 with a log wrapped twelve VLF sequences: no
		// earlier generation's blocks there); tail_window's log is wrapped so the lane reads such a tail on
		// every version.
		const uint32_t vlf = U32(head + 12);
		const uint32_t id = U32(head + 16);
		if (has_previous_ &&
			!(vlf == previous_vlf_ ? id == previous_id_ + previous_size_ / SECTOR : vlf == previous_vlf_ + 1u)) {
			auto name = [](uint32_t v, uint32_t b) {
				return "VLF " + std::to_string(v) + " block " + std::to_string(b);
			};
			throw FormatError(where + ": " + name(vlf, id) + " does not follow " + name(previous_vlf_, previous_id_) +
							  " of " + std::to_string(previous_size_) + " bytes before it: the tail is not read whole");
		}
		has_previous_ = true;
		previous_vlf_ = vlf;
		previous_id_ = id;
		previous_size_ = size;
		runs_.Add(vlf, id, span.offset + at_ + in_, size);
		block_.assign(head, head + size);
		in_ += size;
		if (size % SECTOR == 0) {
			RestoreSectorParity(block_.data(), size);
			stream.UnsealLogBlock(block_.data(), size, tail_.block_header_);  // TDE (spec 101 part 5)
			RequireLogBlockInClear(block_.data(), size, tail_.block_header_, where);
		}
		records_.clear();
		next_ = 0;
		ParseLogBlock(block_.data(), size, tail_.block_header_, where,
					  [&](const LogRecord &r) { records_.push_back(r); });
		if (!records_.empty()) {
			return true;
		}
	}
	return false;
}

bool LogTailCursor::Next(LogRecord &out) {
	while (next_ >= records_.size()) {
		if (!NextBlock()) {
			ahead_.reset();	 // the tail read: its last waves let go
			return false;
		}
	}
	out = records_[next_++];
	return true;
}

bool AddMarkedExtents(const LogRecord &r, std::unordered_set<uint64_t> &marked) {
	constexpr uint32_t INTERVAL_EXTENTS = 511232 / 8, FIRST_BIT = 32;
	if (!r.bytes || r.fixed_length < 54) {
		return false;
	}
	auto u16 = [&](size_t at) { return static_cast<uint32_t>(r.bytes[at] | r.bytes[at + 1] << 8); };
	const uint32_t first = u16(48), count = u16(50);
	if (u16(52) == 0) {
		return true;
	}
	if (first < FIRST_BIT || count == 0 || first - FIRST_BIT + count > INTERVAL_EXTENTS) {
		return false;
	}
	const uint32_t base = r.page / 8 / INTERVAL_EXTENTS * INTERVAL_EXTENTS + first - FIRST_BIT;
	for (uint32_t k = 0; k < count; k++) {
		marked.insert((static_cast<uint64_t>(r.file) << 32) | (base + k));
	}
	return true;
}

void LogTailReader::ForEach(const std::function<void(const LogRecord &)> &visit) const {
	LogTailCursor cursor(*this);
	LogRecord record;
	while (cursor.Next(record)) {
		visit(record);
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
