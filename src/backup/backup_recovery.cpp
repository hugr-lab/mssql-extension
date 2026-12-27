#include "backup/backup_recovery.hpp"

#include "backup/backup_versions.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_cd_record.hpp"
#include "backup/backup_cd_writer.hpp"
#include "backup/backup_gam.hpp"
#include "backup/backup_page_index.hpp"
#include "backup/backup_record.hpp"
#include "backup/backup_system_tables.hpp"

#include <algorithm>
#include <bitset>
#include <cstring>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <unordered_set>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

// The contexts restore mode redoes (spec 090 § Rules, fn_dump_dblog's LCX_ codes): a heap's and a clustered index's
// leaf rows, LOB fragments, a row ghosted; and a PFS byte.
constexpr uint8_t CONTEXT_HEAP = 0x01;
constexpr uint8_t CONTEXT_CLUSTERED = 0x02;
constexpr uint8_t CONTEXT_TEXT_MIX = 0x05;
constexpr uint8_t CONTEXT_TEXT_TREE = 0x06;
constexpr uint8_t CONTEXT_PFS = 0x0b;
constexpr uint8_t CONTEXT_IAM = 0x0a;
// SET_BITS' fixed part (spec 090 PR 2, measured on tail_window, 2025): u16 @48 the first bit, counted from the start of
// the record on the record's slot (@30: an IAM page's bitmap, slot 1 -- its 4-byte record header the first 32 bits),
// u16 @50 their count, u16 @52 the value set (1 an extent allocated to the unit, 0 freed); bits least significant
// first, as the reader takes them (ReadIamChain).
constexpr uint16_t SET_BITS_FIXED = 54;
constexpr uint8_t CONTEXT_MARK_AS_GHOST = 0x13;

// What a row keeps after its version tag (the bytes an update replaced, or a short row's whole record before), by the
// tag's own count (VersionTag::Length). 0 with none, or one that runs past `available`.
constexpr size_t VERSION_TAG_SIZE = 14;
size_t VersionKeptBytes(const uint8_t *tag, size_t available) {
	const VersionTag t = ReadVersionTag(tag);
	const VersionTag::Kind kind = t.Which();
	// None beside a stored one, and none of a form not known.
	const bool beside = kind == VersionTag::Kind::Same || kind == VersionTag::Kind::Difference;
	return beside && available >= VERSION_TAG_SIZE + t.Length() ? t.Length() : 0;
}

bool IsDataContext(uint8_t c) {
	return c == CONTEXT_HEAP || c == CONTEXT_CLUSTERED || c == CONTEXT_TEXT_MIX || c == CONTEXT_TEXT_TREE ||
		   c == CONTEXT_MARK_AS_GHOST;
}

bool IsRedone(uint8_t op) {
	return op == log_op::FORMAT_PAGE || op == log_op::INSERT_ROWS || op == log_op::DELETE_ROWS ||
		   op == log_op::MODIFY_ROW || op == log_op::MODIFY_COLUMNS || op == log_op::DELETE_SPLIT ||
		   op == log_op::EXPUNGE_ROWS || op == log_op::COMPRESSION_INFO || op == log_op::REVERT_ROW;
}

// Spec 090 D12 (C2a): a page's header changed (LOP_MODIFY_HEADER, op 0x05; measured on the chain fixture, 2025, and
// E25: a 62-byte fixed part, u16 @56 the header offset, its elements the bytes before and after) -- a page's
// previous / next pointers (8, 16), its pminlen (14), its type (1: a bulk operation's page made a data or index page;
// a page a shrink moved, its old place 0x13). Redone at any offset on a page recovery holds (owner, 2026-12-18): the
// render sets the slot count, the free counts and the LSN after.
constexpr uint8_t MODIFY_HEADER = 0x05;
constexpr uint16_t MODIFY_HEADER_OFFSET_AT = 56;
// The page header's links to the pages before and after it (a page id, u32 and u16, and two bytes no link's).
constexpr size_t HEADER_LINKS_AT = 8;
constexpr size_t HEADER_LINKS_END = 22;
// An IAM page's FORMAT_PAGE (measured on 2017 - 2025, against the rows SHRINKFILE writes whole and the pages of later
// backups): the page before it in its chain, the first page it maps, its number in the chain. The page's two records:
// the header row, of 94 bytes with that number, that page and the single pages, and the bitmap.
constexpr size_t FORMAT_IAM_PREV_AT = 52;
constexpr size_t FORMAT_IAM_START_AT = 68;
constexpr size_t FORMAT_IAM_SEQUENCE_AT = 76;
constexpr size_t FORMAT_IAM_BYTES = 80;
constexpr size_t PAGE_ID_BYTES = 6;
constexpr size_t IAM_HEADER_ROW_BYTES = 94;
constexpr size_t IAM_BITMAP_ROW_BYTES = 7992;
constexpr uint32_t IAM_INTERVAL_PAGES = 511232;
// A bulk operation's page (LCX_BULK_OPERATION_PAGE): laid out by a FORMAT_PAGE of no image (88 bytes), its rows then
// inserted in its unit's own context and its type set by a MODIFY_HEADER (E25 §5 as corrected by D12).
constexpr uint8_t CONTEXT_BULK_OPERATION_PAGE = 0x1d;
// A page REORGANIZE moves another's rows to (LCX_UNLINKED_REORG_PAGE; measured on 2017 - 2025): laid out by a
// FORMAT_PAGE of no image as a page of type 0x13, of no table's rows; made a data page by a MODIFY_HEADER, the rows
// inserted in their own context, the page they were on made one of 0x13 (SHRINKFILE's page move ends so too).
constexpr uint8_t CONTEXT_UNLINKED_REORG_PAGE = 0x1c;
constexpr uint8_t PAGE_TYPE_UNLINKED_REORG = 0x13;
// Accelerated database recovery: a page's rows cleaned of their versions (log_op::STRIP_VERSIONS), a row of the version
// store inserted (its pages are followed by address, so redone as any other's).
constexpr uint8_t CONTEXT_VERSION_CLEANUP = 0x1a;
constexpr uint8_t CONTEXT_VERSION_STORE = log_context::VERSION_STORE;

// A record redo applies to a page of a planned unit: D2's seven row operations (and PAGE's eighth) on its rows'
// contexts, a bulk operation's page laid out, and a page's header changed there or on such a page (D12).
bool IsRedoneRecord(const LogRecord &r) {
	if (IsDataContext(r.context)) {
		return IsRedone(r.op) || r.op == MODIFY_HEADER;
	}
	if (r.context == CONTEXT_VERSION_CLEANUP) {
		return r.op == log_op::STRIP_VERSIONS;
	}
	if (r.context == CONTEXT_VERSION_STORE) {
		return r.op == log_op::INSERT_ROWS;
	}
	return (r.context == CONTEXT_BULK_OPERATION_PAGE || r.context == CONTEXT_UNLINKED_REORG_PAGE) &&
		   (r.op == log_op::FORMAT_PAGE || r.op == MODIFY_HEADER);
}

// A MODIFY_HEADER of a page's type alone: what a page move (SwapPage) under way at LastLSN is undone by, with its
// inserts -- the page the rows left is a data page again.
bool ChangesPageType(const LogRecord &r) {
	return r.op == MODIFY_HEADER && IsRedoneRecord(r) && r.fixed_length >= MODIFY_HEADER_OFFSET_AT + 2 &&
		   r.bytes[MODIFY_HEADER_OFFSET_AT] == 1 && r.bytes[MODIFY_HEADER_OFFSET_AT + 1] == 0;
}

bool IsUndone(uint8_t op) {
	return op == log_op::INSERT_ROWS || op == log_op::DELETE_ROWS || op == log_op::MODIFY_ROW ||
		   op == log_op::MODIFY_COLUMNS;
}

// The operations met on a data or LOB context that change no row (D2's ignored list, measured on 2019 - 2025 over
// every fixture: MODIFY_HEADER, SET_BITS, SET_FREE_SPACE, COUNT_DELTA, ROOT_CHANGE, INSYSXACT, HOBT_DELTA; and
// ENCRYPT_PAGE, below). Any other is an operation of unknown effect: its unit is unrecoverable (the guard of spec 090
// § Guards).
// sysallocunits' ROOT_CHANGE is the exception, applied once pass 1 plans that table (RootChangeAsModify). Spec 101
// part 5 (E3): ENCRYPT_PAGE, TDE's encryption scan writing a page encrypted, its rows as they were (measured: a log
// that turns TDE on, its log version recovered equal to the database).
constexpr uint8_t ROOT_CHANGE = 0x13;
constexpr uint8_t ENCRYPT_PAGE = 0x15;
// Spec 090 (row counts): a rowset's counters changed in memory (IsRowCountRecord).
constexpr uint8_t HOBT_DELTA = 0x8c;

bool IsIgnoredOnRows(uint8_t op) {
	return op == 0x05 || op == log_op::SET_BITS || op == 0x0a || op == 0x12 || op == ROOT_CHANGE || op == 0x16 ||
		   op == 0x8c || op == ENCRYPT_PAGE;
}

// The contexts a row operation names a recovered unit in besides its rows' (measured as above): its index's interior
// and nonclustered leaf pages, its IAM page laid out, the allocation pages (GAM, SGAM, PFS, the differential and
// bulk maps), a bulk load's pages, its schema version. Any other: an operation of unknown effect on the unit.
bool IsIgnoredContext(uint8_t c) {
	return c == 0x03 || c == 0x04 || c == 0x08 || c == 0x09 || c == 0x0a || c == CONTEXT_PFS || c == 0x12 ||
		   c == 0x18 || c == 0x19 || c == 0x1d;
}

// RecordKindOf by the operation and context alone: a record not of the boot page's row.
RecordKind RecordKindByContext(const LogRecord &r) {
	if (r.op == log_op::MODIFY_ROW && r.context == CONTEXT_PFS) {
		return RecordKind::Pfs;
	}
	if ((r.op == log_op::SET_BITS || r.op == log_op::MODIFY_ROW || r.op == MODIFY_HEADER) && r.context == CONTEXT_IAM) {
		return RecordKind::Iam;
	}
	if (IsRedoneRecord(r)) {
		return RecordKind::Redone;
	}
	if ((IsDataContext(r.context) && !IsRedone(r.op) && !IsIgnoredOnRows(r.op)) ||
		(IsRedone(r.op) && !IsDataContext(r.context) && !IsIgnoredContext(r.context))) {
		return RecordKind::Refused;
	}
	return RecordKind::Ignored;
}

// Longest record a page holds: the page less its header and one slot.
constexpr size_t MAX_RECORD_BYTES = PAGE_SIZE - PAGE_HEADER_SIZE - 2;
// The pages of a PFS interval.
constexpr uint32_t PFS_INTERVAL_PAGES = 8088;

bool Less(const Lsn &a, const Lsn &b) {
	return !(b <= a);
}

uint16_t U16(const uint8_t *p) {
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

void PutU16(uint8_t *p, uint16_t v) {
	p[0] = static_cast<uint8_t>(v);
	p[1] = static_cast<uint8_t>(v >> 8);
}

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
		   (static_cast<uint32_t>(p[3]) << 24);
}

void PutU32(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		p[i] = static_cast<uint8_t>(v >> (8 * i));
	}
}

// A record's type: a FixedVar record's bits 1-3, a CD record's bits 2-4 (`cd`: a ROW-compressed rowset's in-row
// record, spec 090 PR 4b; E22).
uint8_t RecordType(const std::string &record, bool cd) {
	if (record.empty()) {
		return 0xff;
	}
	const uint8_t b = static_cast<uint8_t>(record[0]);
	return static_cast<uint8_t>(cd ? (b >> 2) & 7 : (b >> 1) & 7);
}

// Spec 090 (row counts), accelerated database recovery: the rows a record of the version cleaner adds to its rowset's
// count or takes off it (measured on 2019, 2022 and 2025, fixture adr_counts: the server's counts after it). A
// STRIP_VERSIONS the ghosts it makes rows again, less the rows it removes: its second and third bitmaps of slots; of
// those removed, the ones no count holds (put on new pages by an INSERT ... SELECT rolled back, whose LOP_HOBT_DELTA
// the rollback took back) are its fifth element, a u64, empty when none. A REVERT_ROW (from 2022 on; 2019 logs plain
// row records) what its second element says, an i32, none when empty.
int RowsCleaned(const LogRecord &r) {
	if (r.op == log_op::REVERT_ROW && r.context != CONTEXT_HEAP && r.context != CONTEXT_CLUSTERED) {
		return 0;
	}
	std::vector<LogElement> els;
	try {
		els = RowLogElements(r, "a record of the version cleaner");
	} catch (FormatError &) {
		return 0;  // its redo says so, of its unit
	}
	if (r.op == log_op::REVERT_ROW) {
		return els.size() > 1 && els[1].length == 4 ? static_cast<int32_t>(U32(els[1].data)) : 0;
	}
	int again = 0, removed = 0;
	for (size_t e = 1; e < 3 && e < els.size(); e++) {
		for (size_t i = 0; i < els[e].length; i++) {
			(e == 1 ? again : removed) += static_cast<int>(std::bitset<8>(els[e].data[i]).count());
		}
	}
	if (els.size() > 4 && els[4].length == 8 && !U32(els[4].data + 4) &&
		U32(els[4].data) <= static_cast<uint32_t>(removed)) {
		removed -= static_cast<int>(U32(els[4].data));
	}
	return again - removed;
}

// Whether RowsChanged may be other than 0 for a record of this operation.
bool MayChangeRows(uint8_t op) {
	return op == log_op::INSERT_ROWS || op == log_op::DELETE_ROWS || op == log_op::STRIP_VERSIONS ||
		   op == log_op::REVERT_ROW;
}

// Spec 090 (row counts): the rows a row record of an in-row unit inserts (+1) or deletes (-1; a row made a ghost,
// MARK_AS_GHOST, too) as SQL Server counts a rowset's rows. The record says when it changes no count: bit 0x80 of its
// byte 60 (measured on 2017, 2019, 2022 and 2025, the same records on each) -- a row an INSERT ... SELECT puts on a new
// page, counted in the LOP_HOBT_DELTA the statement logs at its end (NoteLoggedRows); a forwarded record inserted, its
// row's stub staying; a stub deleted, its forwarded record's own delete the row's --, and the bit is on the
// compensation that undoes each. The version cleaner's records as RowsCleaned says. 0 for any other record.
int RowsChanged(const LogRecord &r) {
	if (r.op == log_op::STRIP_VERSIONS || r.op == log_op::REVERT_ROW) {
		return RowsCleaned(r);
	}
	if (r.op != log_op::INSERT_ROWS && r.op != log_op::DELETE_ROWS) {
		return 0;
	}
	const bool ghosting = r.op == log_op::DELETE_ROWS && r.context == CONTEXT_MARK_AS_GHOST;
	if (!ghosting && r.context != CONTEXT_HEAP && r.context != CONTEXT_CLUSTERED) {
		return 0;
	}
	if (r.length > 60 && (r.bytes[60] & 0x80)) {
		return 0;
	}
	return r.op == log_op::INSERT_ROWS ? 1 : -1;
}

uint64_t U64(const uint8_t *p) {
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) {
		v = (v << 8) | p[i];
	}
	return v;
}

bool IsGhost(const std::string &record, bool cd) {
	return RecordType(record, cd) == (cd ? CD_TYPE_GHOST : RECORD_GHOST_DATA);
}

// The record made a ghost, as a DELETE_ROWS of the MARK_AS_GHOST context makes it: its type 3 (a CD record's too: E26).
std::string Ghosted(const std::string &record, bool cd) {
	std::string out = record;
	const uint8_t b = static_cast<uint8_t>(out[0]);
	out[0] = static_cast<char>(cd ? (b & ~0x1c) | (CD_TYPE_GHOST << 2) : (b & ~0x0e) | (RECORD_GHOST_DATA << 1));
	return out;
}

// `ghost` is `row` ghosted: the same bytes but the record type.
bool IsGhostOf(const std::string &ghost, const std::string &row, bool cd) {
	return !row.empty() && ghost.size() == row.size() && Ghosted(row, cd) == ghost;
}

// A version ghost (a row deleted under row versioning: no row, its header and version tag; E20, E22) by its first byte.
bool IsVersionGhost(uint8_t b, bool cd) {
	return cd ? (b & 0x01) && ((b >> 2) & 7) == CD_TYPE_GHOST_VERSION : ((b >> 1) & 7) == RECORD_GHOST_VERSION;
}

// The flag of a record's version tag, in its first byte.
uint8_t VersionFlag(bool cd) {
	return cd ? CD_VERSION_TAG : 0x40;
}

// Where a record's own bytes end: before its version tag. A LOB fragment, a ghost of one too, says its length at +2.
// `what` names the record that asks.
size_t BodyEnd(const std::string &record, bool cd, bool lob, const char *what) {
	const uint8_t status = static_cast<uint8_t>(record[0]);
	const size_t tag = status & VersionFlag(cd) ? VERSION_TAG_SIZE : 0;
	size_t end = 0;
	try {
		if (lob) {
			end = record.size() >= 4 ? U16(reinterpret_cast<const uint8_t *>(record.data()) + 2) + tag : 0;
		} else if (cd) {
			// Read with a tag whether it has one or not: one without is padded to 9 bytes, and its end is the padding's
			// (measured on 2019: a tag is laid at the values' end, a row of 7 bytes made a ghost is one of 21).
			std::string tagged = record;
			if (!tag) {
				tagged[0] = static_cast<char>(status | CD_VERSION_TAG);
				tagged.append(VERSION_TAG_SIZE, '\0');
			}
			CdRecord r;
			ReadCdBytes(reinterpret_cast<const uint8_t *>(tagged.data()), tagged.size(), what, r);
			end = IsVersionGhost(status, true) ? 0 : r.end - (tag ? 0 : VERSION_TAG_SIZE);
		} else {
			// ReadRecord reads a record of a page: past its header.
			const std::string page = std::string(PAGE_HEADER_SIZE, '\0') + record;
			end = ReadRecord(reinterpret_cast<const uint8_t *>(page.data()), page.size(), page.size(),
							 static_cast<uint16_t>(PAGE_HEADER_SIZE), what)
					  .End();
		}
	} catch (FormatError &) {
		end = 0;
	}
	if (end <= tag || end > record.size()) {
		throw FormatError(std::string(what) + " of a record that does not read");
	}
	return end - tag;
}

// The record without its version tag and what the tag keeps in the row.
std::string WithoutVersion(const std::string &record, bool cd, const char *what, bool lob = false) {
	if (record.empty() || !(static_cast<uint8_t>(record[0]) & VersionFlag(cd))) {
		return record;
	}
	std::string out = record.substr(0, BodyEnd(record, cd, lob, what));
	out[0] = static_cast<char>(static_cast<uint8_t>(out[0]) & ~VersionFlag(cd));
	if (cd && out.size() < 9) {
		out.resize(9, '\0');  // every CD record is padded to 9 bytes (E22)
	}
	return out;
}

// The record with `tag` (a version tag, and what it keeps) in the place of its own: at the record's end, a CD record's
// before its padding.
std::string WithVersion(const std::string &record, const LogElement &tag, bool cd, const char *what, bool lob) {
	std::string out = record.substr(0, BodyEnd(record, cd, lob, what));
	out[0] = static_cast<char>(static_cast<uint8_t>(out[0]) | VersionFlag(cd));
	return out.append(reinterpret_cast<const char *>(tag.data), tag.length);
}

// Whether a record has a version tag that names a transaction of `undone`: a final delete's names none
// (TakeVersionTag).
bool NamesTransaction(const std::string &record, bool cd, bool lob, const UndoneTransactions &undone) {
	if (!(static_cast<uint8_t>(record[0]) & VersionFlag(cd))) {
		return false;
	}
	try {
		const size_t xid = BodyEnd(record, cd, lob, "a ghost") + VERSION_TAG_SIZE - 6;
		return xid + 6 > record.size() ||
			   undone.Names(ReadVersionTag(reinterpret_cast<const uint8_t *>(record.data()) + xid - 8).transaction);
	} catch (FormatError &) {
		return true;  // not known to be gone
	}
}

bool IsTextContext(uint8_t context) {
	return context == CONTEXT_TEXT_MIX || context == CONTEXT_TEXT_TREE;
}

// The bytes after a LOB fragment's own, its version tag and what that keeps: none on a fragment without one.
size_t FragmentTail(uint8_t context, const std::string &record) {
	if (!IsTextContext(context) || record.size() < 4 || !(static_cast<uint8_t>(record[0]) & 0x40)) {
		return 0;
	}
	const size_t length = U16(reinterpret_cast<const uint8_t *>(record.data()) + 2);
	return length < record.size() ? record.size() - length : 0;
}

// A LOB fragment rewritten in place keeps its own length at +2 (21 LOB values wrong otherwise, E6§5), its `tail` left
// out.
void FixBlobLength(uint8_t context, std::string &record, size_t tail = 0) {
	if (IsTextContext(context) && record.size() >= 4 + tail && RecordType(record, false) == RECORD_BLOB_FRAGMENT) {
		PutU16(reinterpret_cast<uint8_t *>(&record[2]), static_cast<uint16_t>(record.size() - tail));
	}
}

std::string Bytes(const LogElement &e) {
	return std::string(reinterpret_cast<const char *>(e.data), e.length);
}

// A row record kept for undo: the record's bytes owned (a cursor's are valid until its next record).
struct HeldRecord {
	Lsn lsn;
	uint64_t transaction = 0;
	//! A compensation record (LogRecord::COMPENSATION), and the record its rollback undoes next: the transaction's
	//! records after that one are undone already.
	bool compensation = false;
	Lsn undo_next;
	uint8_t op = 0;
	uint8_t context = 0;
	uint16_t file = 0;
	uint32_t page = 0;
	uint16_t slot = 0;
	uint64_t unit = 0;
	uint16_t fixed_length = 0;
	std::string bytes;

	LogRecord View() const {
		LogRecord r;
		r.lsn = lsn;
		r.op = op;
		r.context = context;
		r.has_page = true;
		r.has_slot = true;
		r.file = file;
		r.page = page;
		r.slot = slot;
		r.has_allocation_unit = true;
		r.allocation_unit = unit;
		r.bytes = reinterpret_cast<const uint8_t *>(bytes.data());
		r.length = static_cast<uint16_t>(bytes.size());
		r.fixed_length = fixed_length;
		r.transaction = transaction;
		r.flags = compensation ? LogRecord::COMPENSATION : 0;
		r.previous = undo_next;
		return r;
	}
};

// Spec 090 C2b: a redo stage's bytes (RecoveryRun::Save), handed to the sink a buffer at a time; read back in the same
// order (Load). Values in the host's byte order: a stage is read back by the process that wrote it.
class StageWriter {
public:
	explicit StageWriter(const StageSink &sink) : sink_(sink) {
		buffer_.reserve(BUFFER);
	}
	void Raw(const void *data, size_t size) {
		const uint8_t *p = static_cast<const uint8_t *>(data);
		while (size) {
			const size_t n = std::min(size, BUFFER - buffer_.size());
			buffer_.insert(buffer_.end(), p, p + n);
			p += n;
			size -= n;
			if (buffer_.size() == BUFFER) {
				Flush();
			}
		}
	}
	template <class T>
	void Put(T v) {
		static_assert(std::is_arithmetic<T>::value, "a stage's value is a number");
		Raw(&v, sizeof(v));
	}
	void Str(const std::string &v) {
		Put<uint64_t>(v.size());
		Raw(v.data(), v.size());
	}
	void PutLsn(const Lsn &v) {
		Put(v.vlf);
		Put(v.block);
		Put(v.slot);
	}
	void Flush() {
		if (!buffer_.empty()) {
			sink_(buffer_.data(), buffer_.size());
			buffer_.clear();
		}
	}

private:
	static constexpr size_t BUFFER = 64 << 10;
	const StageSink &sink_;
	std::vector<uint8_t> buffer_;
};

class StageReader {
public:
	explicit StageReader(const StageSource &source) : source_(source) {}
	void Raw(void *out, size_t size) {
		if (size) {
			source_(static_cast<uint8_t *>(out), size);
		}
	}
	template <class T>
	T Get() {
		static_assert(std::is_arithmetic<T>::value, "a stage's value is a number");
		T v;
		Raw(&v, sizeof(v));
		return v;
	}
	// A count or a length: bounded, so a damaged stage fails by name rather than allocating without end.
	uint64_t Count() {
		const uint64_t n = Get<uint64_t>();
		if (n > (uint64_t(1) << 40)) {
			throw FormatError("backup: a redo stage that does not read (a count of " + std::to_string(n) + ")");
		}
		return n;
	}
	std::string Str() {
		std::string v(static_cast<size_t>(Count()), '\0');
		Raw(&v[0], v.size());
		return v;
	}
	Lsn GetLsn() {
		Lsn v;
		v.vlf = Get<uint32_t>();
		v.block = Get<uint32_t>();
		v.slot = Get<uint16_t>();
		return v;
	}

private:
	const StageSource &source_;
};

// What a redo stage begins and ends with, and its form's version: a stage of another form is not read.
constexpr uint32_t STAGE_MAGIC = 0x53324332;  // "2C2S"
constexpr uint32_t STAGE_FORM = 4;

class Recovery {
	friend void backup::RedoRowRecord(RecoveredPage &page, const LogRecord &r, const RecoveryUnit &unit);
	friend void backup::UndoRowRecord(RecoveredPage &page, const LogRecord &r);

public:
	Recovery(const PageFetch &fetch, const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow,
			 const LogMap *map, const std::unordered_map<uint64_t, bool> *allocated, PageSpill *spill,
			 const std::unordered_map<uint64_t, Lsn> *row_count_base = nullptr)
		: fetch_(fetch),
		  units_(plan.units),
		  defining_(plan.defining),
		  guarded_(plan.guarded),
		  allocation_(plan.allocation),
		  row_counts_unit_(plan.row_counts_unit),
		  rowset_id_at_(plan.rowset_id_at),
		  row_count_at_(plan.row_count_at),
		  row_count_base_(row_count_base),
		  grow_(grow),
		  map_(map),
		  seed_allocated_(allocated),
		  spill_(plan.allocation ? nullptr : spill) {
		for (const auto &u : units_) {
			by_rowset_.emplace(u.second.rowset_id, u.first);
			by_object_.emplace(u.second.object_id, u.first);
		}
		if (map_) {
			// Spec 090 D11: each page's last layout as of LastLSN, every unit's -- the records read are some units'.
			for (const auto &f : map_->formats) {
				state_.owner[f.first] = f.second.unit;
				state_.laid_out_at[f.first] = f.second.lsn;
				if (f.second.rowless) {
					state_.rowless.insert(f.first);
				}
			}
		}
	}

	// Spec 090 D11: a transaction's outcome -- the map's when the records come through one (no BEGIN or COMMIT among
	// them), else what the records read so far said.
	const LogTransaction *TransactionOf(uint64_t t) const {
		auto it = map_->transactions.find(t);
		return it == map_->transactions.end() ? nullptr : &it->second;
	}
	//! Begun in the tail and open (as of the records read so far; with a map, at LastLSN).
	bool BegunOpen(uint64_t t) const {
		if (map_) {
			const LogTransaction *x = TransactionOf(t);
			return x && !x->begin.IsZero() && x->Open();
		}
		return begun_.count(t) != 0;
	}
	//! No BEGIN in the tail (so far; with a map, none at all and open at LastLSN -- one that ends is no undo's).
	bool Unbegun(uint64_t t) const {
		if (map_) {
			const LogTransaction *x = TransactionOf(t);
			return !x || (x->begin.IsZero() && x->Open());
		}
		return !begun_.count(t);
	}
	bool IsSplitTransaction(uint64_t t) const {
		if (map_) {
			const LogTransaction *x = TransactionOf(t);
			return x && x->split;
		}
		return splits_.count(t) != 0;
	}
	bool MovesRows(uint64_t t) const {
		if (map_) {
			const LogTransaction *x = TransactionOf(t);
			return x && x->moves_rows;
		}
		return row_moves_.count(t) != 0;
	}

	RecoveredState Run(const LogRecordSource &next, const TailBounds &bounds) {
		Redo(next, bounds);
		return Finish(bounds);
	}

	// A ghost is dropped where no undone transaction made it (RenderSlots): with the set forgotten, every one would be,
	// the rows whose delete was undone with them.
	static void RequireUndone(const TailBounds &bounds) {
		if (bounds.row_versions && !bounds.undone) {
			throw std::logic_error("backup: a recovery under row versions without the transactions it undoes");
		}
	}

	// The records of `next` before `bounds.last` redone; what is done at LastLSN is Finish's. Spec 090 C2b: a log
	// version's redo stage is the state between the two (Save, Load).
	void Redo(const LogRecordSource &next, const TailBounds &bounds) {
		RequireUndone(bounds);
		undone_ = bounds.undone.get();
		LogRecord r;
		uint64_t seen = 0;
		while (next(r)) {
			if (!Less(r.lsn, bounds.last)) {
				break;	// what RESTORE stops at: the backup's LastLSN
			}
			// Spec 090 (row counts): pass 1 notes where the log set each rowset's count and the rows it logs; the
			// rows' pass counts the rows each record inserts and deletes after that.
			if (allocation_) {
				if (r.op == HOBT_DELTA) {
					NoteLoggedRows(r);
				} else if (row_counts_unit_ && r.has_allocation_unit && r.allocation_unit == row_counts_unit_) {
					NoteRowCountSet(r);	 // a COUNT_DELTA rewritten into the MODIFY_ROW it is
				}
			} else {
				CountRows(r);
			}
			reached_ = r.lsn;
			failing_now_ = r.lsn;  // a unit given up now gives up its redo from here on (Skipped)
			failing_from_ = &failing_now_;
			if (IsBootPageRecord(r) && units_.count(BOOT_PAGE_UNIT)) {
				if (r.has_allocation_unit && r.allocation_unit == BOOT_PAGE_UNIT && r.has_slot) {
					// Spec 090 C4 (D12): the boot page's row, its one slot, redone and undone as a heap's row is,
					// whatever its context (an ALTER DATABASE's, a checkpoint's, the next object id's).
					r.context = CONTEXT_HEAP;
				} else {
					// A record of 1:9 naming another unit, or no slot (not seen): the boot page is not redone, and the
					// record is no unit's (Planned).
					Fail(BOOT_PAGE_UNIT,
						 "a MODIFY_ROW on the boot page at " + r.lsn.ToDecimal() + " naming " +
							 (r.has_allocation_unit ? "allocation unit " + std::to_string(r.allocation_unit)
													: std::string("no allocation unit")) +
							 (r.has_slot ? std::string() : ", no slot"));
				}
			}
			reached_block_size_ = r.block_size;
			saw_checkpoint_ = saw_checkpoint_ || (r.lsn <= bounds.checkpoint && bounds.checkpoint <= r.lsn);
			if (r.op == ROOT_CHANGE && Planned(r) && r.has_page && r.has_slot && IsDataContext(r.context)) {
				auto u = units_.find(r.allocation_unit);
				if (u != units_.end() && !RootChangeAsModify(r, u->second)) {
					Fail(r.allocation_unit, "a ROOT_CHANGE of a layout not known (at " + r.lsn.ToDecimal() + ")");
				}
			}
			if (!map_ && r.op == log_op::FORMAT_PAGE && r.has_page && r.has_allocation_unit) {
				const uint64_t key = RecoveredState::PageKey(r.file, r.page);
				state_.owner[key] = r.allocation_unit;
				state_.laid_out_at[key] = r.lsn;
				if (r.context == 0x03 || r.context == 0x04 || r.context == 0x0a) {
					state_.rowless.insert(key);	 // an index's interior or nonclustered leaf page, an IAM page
				} else {
					state_.rowless.erase(key);
				}
			}
			if (allocation_ && r.op == log_op::FORMAT_PAGE && r.context == CONTEXT_IAM && r.has_page) {
				NoteLaidOutIam(r);
			}
			Track(r);
			NoteTailCi(r);
			// A split's moves matter to undo only after an open transaction's first change of the unit (its record says
			// where the row was then): noted from there on (review: a split-heavy tail kept every move).
			if (r.op == log_op::INSERT_ROWS && r.has_page && r.has_allocation_unit &&
				IsSplitTransaction(r.transaction) && IsDataContext(r.context) && held_units_.count(r.allocation_unit)) {
				NoteMoves(r);
			}
			if (IsUndone(r.op) && (r.context == CONTEXT_CLUSTERED || r.context == CONTEXT_MARK_AS_GHOST) &&
				r.has_allocation_unit) {
				auto d = defining_.find(r.allocation_unit);
				if (d != defining_.end() && IsSplitTransaction(r.transaction) && r.op == log_op::INSERT_ROWS) {
					// A split's move (its INSERT_ROWS, then its DELETE_SPLIT: measured) is judged once the transaction
					// shows it is one: a DELETE_SPLIT of it drops it, its end without one judges it (a transaction a
					// user named SplitPage).
					// Judged now or dropped as a move: a compensation of the transaction that names no row undoes a
					// change accounted for either way (review of #724: a rolled-back SplitPage failed every table).
					judged_.insert(r.transaction);
					HeldRecord h = Hold(r);
					held_bytes_ += h.bytes.size() + sizeof(HeldRecord);
					split_moves_[r.transaction].push_back(std::move(h));
				} else if (d != defining_.end()) {
					NoteDefining(r, d->second);
				}
			}
			const bool planned = Planned(r);
			if (!planned && r.has_allocation_unit && IsRedone(r.op) && IsDataContext(r.context) &&
				guarded_.count(r.allocation_unit)) {
				state_.changed_guarded.insert(r.allocation_unit);
			}
			// Spec 090 C4: one choice per record (RecordKindOf), log_record_kinds.txt's for every kind the lane meets.
			// The boot page's row is a heap's once its context was made one above (pass 1 plans it); else it is taken
			// by its context, as any record (no unit's, or refused where a unit of its names is planned: not seen).
			RecordKind kind = RecordKindOf(r);
			if (kind == RecordKind::BootPage && r.context != CONTEXT_HEAP) {
				kind = RecordKindByContext(r);
			}
			switch (kind) {
			case RecordKind::Pfs:
				if (r.has_page) {
					RedoPfs(r);
				}
				break;
			case RecordKind::Iam:
				if (allocation_ && r.has_page && r.has_slot) {
					RedoIam(r);
				}
				break;
			case RecordKind::BootPage:
			case RecordKind::Redone:
				if (planned && r.has_page && r.has_slot) {
					if (spill_) {
						Defer(r);
					} else {
						Redo(r);
					}
				}
				break;
			case RecordKind::Refused:
				if (planned && IsDataContext(r.context)) {
					Fail(r.allocation_unit, "an operation of unknown effect on its rows (" + OpName(r.op) + " at " +
												r.lsn.ToDecimal() + ")");
				} else if (planned) {
					Fail(r.allocation_unit, OpName(r.op) + " at " + r.lsn.ToDecimal() +
												" in a context of unknown effect (" + std::to_string(r.context) + ")");
				}
				break;
			case RecordKind::Ignored:
				break;
			}
			if (++seen % 1024 == 0) {
				Grow();
			}
		}
		failing_from_ = nullptr;
	}

	// What is done at LastLSN, after the records: the tail's checks, the split moves judged, the transactions open
	// there undone, the pages rendered.
	RecoveredState Finish(const TailBounds &bounds) {
		RequireUndone(bounds);
		undone_ = bounds.undone.get();
		failing_from_ = nullptr;  // what is given up from here on was given up after the heap's redo
		const Lsn &reached = reached_;
		// A tail not read whole would recover a state RESTORE never gives (a transaction committed past where it stops
		// undone): refused, as SummarizeLogTail refuses it for D11's status (review of #591).
		// Spec 090 D11: through a map, its own pass checked it (SummarizeLogTail).
		if (!map_ && !bounds.checkpoint.IsZero() && bounds.first <= bounds.checkpoint &&
			!(bounds.last <= bounds.checkpoint) && !saw_checkpoint_) {
			throw FormatError("backup: the log tail (" + bounds.first.ToDecimal() + " to " + bounds.last.ToDecimal() +
							  ") holds no record at its CheckpointLSN " + bounds.checkpoint.ToDecimal() +
							  ": it is not read whole, so it is not recovered");
		}
		if (!map_ && !bounds.last.IsZero() && !(bounds.last <= bounds.first) &&
			(reached.IsZero() || !TailReachesLast(reached, reached_block_size_, bounds.last))) {
			throw FormatError("backup: the log tail (" + bounds.first.ToDecimal() + " to " + bounds.last.ToDecimal() +
							  ") ends at " +
							  (reached.IsZero() ? std::string("no record") : "the record " + reached.ToDecimal()) +
							  ", not at the record its LastLSN follows: it is not read whole, so it is not recovered");
		}
		if (spill_) {
			// The records deferred by page: each page redone once, the undo's pages kept on the heap. Before the checks
			// that follow, as the heap's redo comes before them (a unit's first cause the same).
			RedoByPage();
			failing_from_ = nullptr;
		}
		// A page split under way at LastLSN: undo would take the rows it moved off the new page, and its DELETE_SPLIT
		// is not undone -- the rows on neither page. Its unit is not recovered.
		for (const auto &t : unundoable_) {
			if (BegunOpen(t.first)) {
				for (const auto &u : t.second) {
					Fail(u.first, "a page split under way at LastLSN (its " + OpName(log_op::DELETE_SPLIT) + " at " +
									  u.second.ToDecimal() + "): the rows it moved would be on neither page");
				}
			}
		}
		// A SplitPage transaction open at LastLSN with no DELETE_SPLIT: its inserts judged as any other's.
		for (const auto &t : split_moves_) {
			JudgeMoves(t.second);
			held_bytes_ -= HeldBytes(t.second);
		}
		split_moves_.clear();
		// A transaction that changed a unit with no BEGIN in the tail and no end: the tail starts at the oldest open
		// transaction's BEGIN, so one open at LastLSN has its BEGIN here. Its changes cannot be undone: not recovered.
		for (const auto &t : unbegun_) {
			for (const auto &u : t.second) {
				Fail(u.first, "a transaction with no BEGIN in the log tail and no end changed it at " +
								  u.second.ToDecimal() + ": the tail does not start where its open transactions do");
			}
		}
		// The transactions open at LastLSN: begun in the tail and not ended (one with no BEGIN here began before the
		// tail, which starts at the oldest open transaction's: it ended before).
		std::vector<const HeldRecord *> undo;
		for (const auto &t : held_) {
			if (BegunOpen(t.first)) {
				state_.open_transactions++;
				for (const auto &h : t.second) {
					undo.push_back(&h);
				}
			}
		}
		std::sort(undo.begin(), undo.end(),
				  [](const HeldRecord *a, const HeldRecord *b) { return Less(b->lsn, a->lsn); });
		// Newest first, as RESTORE undoes them (ARIES): a compensation record -- a ROLLBACK TO a savepoint, a statement
		// rolled back, a rollback under way at LastLSN -- is not undone, and the records of its transaction after the
		// one it says is undone next are passed over (undone already; the first such record met has the lowest).
		std::unordered_map<uint64_t, Lsn> undone_after;
		std::set<std::pair<uint64_t, uint64_t>> versioned;	// (transaction, unit): its rows carry their versions
		if (bounds.versions_on) {
			for (const HeldRecord *h : undo) {
				if (h->context != CONTEXT_PFS && h->context != CONTEXT_IAM && WritesVersionTag(*h)) {
					versioned.emplace(h->transaction, h->unit);
				}
			}
		}
		uint64_t undone_records = 0;
		for (const HeldRecord *h : undo) {
			auto limit = undone_after.find(h->transaction);
			if (h->compensation) {
				if (limit == undone_after.end() || Less(h->undo_next, limit->second)) {
					undone_after[h->transaction] = h->undo_next;
				}
				continue;
			}
			if (limit != undone_after.end() && Less(limit->second, h->lsn)) {
				continue;
			}
			if (!versioned.count({h->transaction, h->unit})) {
				Undo(*h);
			}
			UncountRows(*h);
			// A large open transaction reserved for and interruptible as redo is (each page's growth counted, Grew).
			if (++undone_records % 256 == 0) {
				Grow();
			}
		}
		FinishLoggedRows();
		// A page changed with no base it could be redone over, allocated at the end (by the tail's PFS bytes, else
		// its copy's): its rows are not known.
		for (const auto &u : unbased_) {
			// Pass 1's bits first when given (whole, after its undo), a table's own run reading its units' PFS records
			// only; else the tail's as read here; else the copy's.
			bool known = false, live = false;
			if (seed_allocated_) {
				auto s = seed_allocated_->find(u.first);
				known = s != seed_allocated_->end();
				live = known && s->second;
			}
			if (!known) {
				auto a = state_.allocated.find(u.first);
				known = a != state_.allocated.end();
				live = known && a->second;
			}
			Page copy;
			if (!known) {
				live = CopyOf(static_cast<uint16_t>(u.first >> 32), static_cast<uint32_t>(u.first), copy) !=
					   PageState::NotLive;
			}
			// A page another unit laid out since is that unit's, and one the tail last laid out for no rows (an
			// interior page of the same index: the oracle lane's 2017 load_xpress, a leaf emptied, freed and taken
			// again) holds none: this one's change of it is not its row any more.
			auto o = state_.owner.find(u.first);
			const bool retaken = (o != state_.owner.end() && o->second != u.second) || state_.rowless.count(u.first);
			// (A unit already given up keeps its cause: no page is asked for again for another.)
			if (live && !retaken && !state_.pages.count(u.first) && !handled_keys_.count(u.first) &&
				!state_.unrecoverable.count(u.second)) {
				const PagePointer at{static_cast<uint32_t>(u.first), static_cast<uint16_t>(u.first >> 32)};
				std::string why;
				try {
					fetch_(at.file, at.page, copy, false);	// asked again: a copy that does not read says why
				} catch (FileChangedError &) {
					throw;
				} catch (FormatError &e) {
					why = std::string(" (") + e.what() + ")";
				} catch (...) {
					// Asked for the wording alone: the page has no copy, whatever this one says. A statement
					// interrupted ends here all the same.
					Grow();
				}
				Fail(u.second, "page " + at.ToString() + " changed by the tail with no copy to redo it over" + why);
			}
		}
		if (spill_) {
			EmitPages();
			Grow();
			return std::move(state_);
		}
		// The pages a unit could not be recovered on are left as they are: its table is unrecoverable, read as the
		// copy holds it under the scan's policy (D7). Whose each page is stays known to the others' page lists.
		// A page whose last FORMAT_PAGE was another unit's (one not recovered) is that unit's now: its state under
		// recovery, this unit's earlier rows, is dropped, and the owner the tail gave it kept.
		for (auto it = state_.pages.begin(); it != state_.pages.end();) {
			const uint64_t unit = it->second.allocation_unit;
			// An IAM page (pass 1's) freed and laid out again since as another page, of its own unit's among them (an
			// interior page): its state is of the earlier use (review of #894). Laid out as an IAM page again, it is
			// made anew (NoteLaidOutIam), no older than its layout.
			if (it->second.header[1] == 10) {
				auto at = state_.laid_out_at.find(it->first);
				if (at != state_.laid_out_at.end() && Less(it->second.lsn, at->second)) {
					it = state_.pages.erase(it);
					continue;
				}
			}
			auto o = state_.owner.find(it->first);
			if (o != state_.owner.end() && unit && o->second != unit) {
				it = state_.pages.erase(it);
				continue;
			}
			if (o == state_.owner.end() && unit) {
				state_.owner.emplace(it->first, unit);
			}
			++it;
		}
		for (auto it = state_.pages.begin(); it != state_.pages.end();) {
			it = state_.unrecoverable.count(it->second.allocation_unit) ? state_.pages.erase(it) : std::next(it);
		}
		std::vector<uint8_t> rendered;
		std::vector<uint64_t> rendering;  // in key order, as redo by page names them
		for (const auto &p : state_.pages) {
			rendering.push_back(p.first);
		}
		std::sort(rendering.begin(), rendering.end());
		for (uint64_t key : rendering) {
			auto &p = state_.pages.at(key);
			p.undone = bounds.undone.get();
			std::string why;
			if (!p.Render(rendered, &why)) {
				Fail(p.allocation_unit,
					 "page " + p.id.ToString() + "'s records " +
						 (why.empty() ? "do not fit it" : "do not encode against its CI (" + why + ")") +
						 " after recovery");
			} else if (p.paged && !p.ci.empty()) {
				p.rendered = rendered;	// encoded once: the heap path's render hands these (D8)
				pages_bytes_ += rendered.capacity();
			}
		}
		for (auto it = state_.pages.begin(); it != state_.pages.end();) {
			it = state_.unrecoverable.count(it->second.allocation_unit) ? state_.pages.erase(it) : std::next(it);
		}
		Grow();
		return std::move(state_);
	}

	// Spec 090 C2b: the state after Redo, as a redo stage (RecoveryRun::Save). Each page's layout is not written: a
	// run through a map takes it from its map (the constructor), and the run that loads the stage has its own.
	void Save(const StageSink &sink) const {
		StageWriter w(sink);
		w.Put(STAGE_MAGIC);
		w.Put(STAGE_FORM);
		w.Put(PlanPrint());
		w.Put<uint64_t>(state_.pages.size());
		for (const auto &e : state_.pages) {
			const RecoveredPage &p = e.second;
			w.Put(e.first);
			w.Put(p.id.page);
			w.Put(p.id.file);
			w.Raw(p.header.data(), p.header.size());
			w.Put<uint64_t>(p.slots.size());
			for (const auto &slot : p.slots) {
				w.Str(slot);
			}
			w.PutLsn(p.lsn);
			w.Put(p.allocation_unit);
			w.Put<uint8_t>((p.formatted ? 1 : 0) | (p.cd ? 2 : 0) | (p.paged ? 4 : 0));
			w.Str(p.ci);
		}
		w.Put<uint64_t>(state_.allocated.size());
		for (const auto &e : state_.allocated) {
			w.Put(e.first);
			w.Put<uint8_t>(e.second ? 1 : 0);
		}
		w.Put<uint64_t>(state_.formatted.size());
		for (const auto &e : state_.formatted) {
			w.Put(e.first);
			w.Put<uint64_t>(e.second.size());
			for (const auto &p : e.second) {
				w.Put(p.page);
				w.Put(p.file);
			}
		}
		SaveSet(w, state_.laid_out_iam);
		SaveSet(w, state_.changed_guarded);
		w.Put<uint64_t>(state_.unrecoverable.size());
		for (const auto &e : state_.unrecoverable) {
			w.Put(e.first);
			w.Str(e.second);
		}
		w.Put(state_.redone);
		w.Put(state_.undone);
		w.Put<uint64_t>(state_.open_transactions);
		SaveSet(w, judged_);
		SaveSet(w, splits_);
		SaveSet(w, begun_);
		for (const auto *m : {&unundoable_, &unbegun_}) {
			w.Put<uint64_t>(m->size());
			for (const auto &t : *m) {
				w.Put(t.first);
				w.Put<uint64_t>(t.second.size());
				for (const auto &u : t.second) {
					w.Put(u.first);
					w.PutLsn(u.second);
				}
			}
		}
		for (const auto *m : {&split_moves_, &held_}) {
			w.Put<uint64_t>(m->size());
			for (const auto &t : *m) {
				w.Put(t.first);
				w.Put<uint64_t>(t.second.size());
				for (const auto &h : t.second) {
					SaveHeld(w, h);
				}
			}
		}
		w.Put<uint64_t>(unbased_.size());
		for (const auto &e : unbased_) {
			w.Put(e.first);
			w.Put(e.second);
		}
		w.Put<uint64_t>(moved_.size());
		for (const auto &u : moved_) {
			w.Put(u.first);
			w.Put<uint64_t>(u.second.size());
			for (const auto &k : u.second) {
				w.Str(k.first);
				w.Put<uint64_t>(k.second.size());
				for (const auto &m : k.second) {
					w.Put(m.page);
					w.PutLsn(m.at);
				}
			}
		}
		w.Put<uint64_t>(tail_ci_.size());
		for (const auto &e : tail_ci_) {
			w.Put(e.first);
			w.Str(e.second.ci);
			w.Put(e.second.unit);
			w.PutLsn(e.second.since);
		}
		SaveSet(w, copies_read_);
		SaveSet(w, pfs_read_);
		SaveSet(w, gam_read_);
		// Spec 090 (row counts): pass 1's bases, the HOBT_DELTA rows read so far and the bases of transactions open
		// where read (FinishLoggedRows decides them at its LastLSN).
		w.Put<uint64_t>(state_.row_count_base.size());
		for (const auto &e : state_.row_count_base) {
			w.Put(e.first);
			w.PutLsn(e.second);
		}
		w.Put<uint64_t>(logged_rows_.size());
		for (const auto &l : logged_rows_) {
			w.Put(l.rowset);
			w.PutLsn(l.lsn);
			w.Put(l.transaction);
			w.Put(static_cast<uint64_t>(l.rows));
		}
		w.Put<uint64_t>(pending_bases_.size());	 // the bases of transactions open where read (FinishLoggedRows)
		for (const auto &p : pending_bases_) {
			w.Put(p.rowset);
			w.PutLsn(p.lsn);
			w.Put(p.transaction);
			w.PutLsn(p.previous);
			w.PutLsn(p.rolled_back);
		}
		w.Put<uint64_t>(failed_from_.size());
		for (const auto &e : failed_from_) {
			w.Put(e.first);
			w.PutLsn(e.second);
		}
		w.Put(formatted_entries_);
		w.PutLsn(reached_);
		w.Put(reached_block_size_);
		w.Put<uint8_t>(saw_checkpoint_ ? 1 : 0);
		w.Put(STAGE_MAGIC);
		w.Flush();
	}

	// Spec 090 C2b: a redo stage of an earlier version on this run's path taken as its state (RecoveryRun::Load),
	// before any record of its own: the state a run over the whole path has there, under this run's map, whose end is
	// later.
	// - A transaction that ended since is no undo's: its held records dropped, its DELETE_SPLITs and its changes with
	// no
	//   BEGIN no failure. The units held for are those of the records kept, and a split's move and a page's kept CI
	//   are kept from the first held record of their unit on: the whole path's run notes them from there (NoteMoves,
	//   NoteTailCi), the earlier run from its own first, which a transaction ended since may have made earlier.
	// - Each page's layout is this run's map's (the constructor's), never the stage's.
	// False, the run spent, when the stage is not this run's to resume from: another plan's, or one holding state of a
	// page `carried` names -- a log backup after it carries a copy of the page, as new as any state of it before (D1),
	// which the whole path's run redoes from: what the stage did over the older copy (a redo counted, a unit given
	// up) would not be undone by dropping its state. The caller then resumes from a stage further down, or reads the
	// whole path.
	bool Load(const StageSource &source, const std::function<bool(uint64_t)> &carried) {
		if (!map_ || !state_.pages.empty() || state_.redone) {
			throw std::logic_error("backup: a redo stage loaded into a run without a map, or one that has redone");
		}
		StageReader in(source);
		if (in.Get<uint32_t>() != STAGE_MAGIC || in.Get<uint32_t>() != STAGE_FORM) {
			throw FormatError("backup: a redo stage of another form");
		}
		if (in.Get<uint64_t>() != PlanPrint()) {
			return false;
		}
		uint64_t entries = 0;
		auto tick = [this, &entries]() {
			if (++entries % 4096 == 0) {
				Grow();	 // reserved as it is read, as Redo reserves as it grows
			}
		};
		for (uint64_t n = in.Count(); n; n--) {
			const uint64_t key = in.Get<uint64_t>();
			RecoveredPage p;
			p.id.page = in.Get<uint32_t>();
			p.id.file = in.Get<uint16_t>();
			in.Raw(p.header.data(), p.header.size());
			p.slots.resize(static_cast<size_t>(in.Count()));
			for (auto &slot : p.slots) {
				slot = in.Str();
			}
			p.lsn = in.GetLsn();
			p.allocation_unit = in.Get<uint64_t>();
			const uint8_t flags = in.Get<uint8_t>();
			p.formatted = (flags & 1) != 0;
			p.cd = (flags & 2) != 0;
			p.paged = (flags & 4) != 0;
			p.ci = in.Str();
			if (carried(key)) {
				return false;
			}
			pages_bytes_ += p.MemoryBytes();
			state_.pages[key] = std::move(p);
			tick();
		}
		for (uint64_t n = in.Count(); n; n--) {
			const uint64_t key = in.Get<uint64_t>();
			state_.allocated[key] = in.Get<uint8_t>() != 0;
			tick();
		}
		for (uint64_t n = in.Count(); n; n--) {
			auto &pages = state_.formatted[in.Get<uint64_t>()];
			pages.resize(static_cast<size_t>(in.Count()));
			for (auto &p : pages) {
				p.page = in.Get<uint32_t>();
				p.file = in.Get<uint16_t>();
			}
			tick();
		}
		LoadSet(in, state_.laid_out_iam);
		LoadSet(in, state_.changed_guarded);
		for (uint64_t n = in.Count(); n; n--) {
			const uint64_t unit = in.Get<uint64_t>();
			state_.unrecoverable[unit] = in.Str();
		}
		state_.redone = in.Get<uint64_t>();
		state_.undone = in.Get<uint64_t>();
		state_.open_transactions = static_cast<size_t>(in.Get<uint64_t>());
		LoadSet(in, judged_);
		LoadSet(in, splits_);
		LoadSet(in, begun_);
		for (auto *m : {&unundoable_, &unbegun_}) {
			for (uint64_t n = in.Count(); n; n--) {
				auto &units = (*m)[in.Get<uint64_t>()];
				for (uint64_t k = in.Count(); k; k--) {
					const uint64_t unit = in.Get<uint64_t>();
					units[unit] = in.GetLsn();
				}
			}
		}
		for (auto *m : {&split_moves_, &held_}) {
			for (uint64_t n = in.Count(); n; n--) {
				const uint64_t transaction = in.Get<uint64_t>();
				// A transaction that ended since is no undo's (pruned below): its held records read past, never
				// kept (review of #820).
				std::vector<HeldRecord> *records =
					m == &held_ && !BegunOpen(transaction) ? nullptr : &(*m)[transaction];
				for (uint64_t k = in.Count(); k; k--) {
					HeldRecord h = LoadHeld(in);
					tick();
					if (records) {
						held_bytes_ += h.bytes.size() + sizeof(HeldRecord);
						records->push_back(std::move(h));
					}
				}
			}
		}
		for (uint64_t n = in.Count(); n; n--) {
			const uint64_t key = in.Get<uint64_t>();
			unbased_.emplace(key, in.Get<uint64_t>());
		}
		for (uint64_t n = in.Count(); n; n--) {
			auto &keys = moved_[in.Get<uint64_t>()];
			for (uint64_t k = in.Count(); k; k--) {
				auto &pages = keys[in.Str()];
				pages.resize(static_cast<size_t>(in.Count()));
				for (auto &m : pages) {
					m.page = in.Get<uint64_t>();
					m.at = in.GetLsn();
				}
				tick();
			}
		}
		for (uint64_t n = in.Count(); n; n--) {
			const uint64_t key = in.Get<uint64_t>();
			TailCi &e = tail_ci_[key];
			e.ci = in.Str();
			e.unit = in.Get<uint64_t>();
			e.since = in.GetLsn();
		}
		LoadSet(in, copies_read_);
		LoadSet(in, pfs_read_);
		LoadSet(in, gam_read_);
		for (uint64_t n = in.Count(); n; n--) {
			const uint64_t rowset = in.Get<uint64_t>();
			state_.row_count_base[rowset] = in.GetLsn();
		}
		for (uint64_t n = in.Count(); n; n--) {
			LoggedRows l;
			l.rowset = in.Get<uint64_t>();
			l.lsn = in.GetLsn();
			l.transaction = in.Get<uint64_t>();
			l.rows = static_cast<int64_t>(in.Get<uint64_t>());
			logged_rows_.push_back(l);
		}
		for (uint64_t n = in.Count(); n; n--) {
			PendingBase p;
			p.rowset = in.Get<uint64_t>();
			p.lsn = in.GetLsn();
			p.transaction = in.Get<uint64_t>();
			p.previous = in.GetLsn();
			p.rolled_back = in.GetLsn();
			pending_bases_.push_back(p);
		}
		for (uint64_t n = in.Count(); n; n--) {
			const uint64_t unit = in.Get<uint64_t>();
			failed_from_[unit] = in.GetLsn();
		}
		formatted_entries_ = in.Get<uint64_t>();
		reached_ = in.GetLsn();
		reached_block_size_ = in.Get<uint16_t>();
		saw_checkpoint_ = in.Get<uint8_t>() != 0;
		if (in.Get<uint32_t>() != STAGE_MAGIC) {
			throw FormatError("backup: a redo stage that does not end where its form says");
		}
		for (const auto &u : unbased_) {
			if (carried(u.first)) {
				return false;
			}
		}
		for (uint64_t key : state_.laid_out_iam) {
			if (carried(key)) {
				return false;
			}
		}
		// A unit given up on a page's copy with no state of the page made (review of #820): the whole path's run,
		// over the later copy, may not give it up.
		for (uint64_t key : copies_read_) {
			if (carried(key)) {
				return false;
			}
		}
		// A page's liveness the run took from its interval's PFS page, and its extent's from its GAM interval's GAM and
		// SGAM pages (AllocationMap::IsLive): a later log backup carrying one of them (a BULK_LOGGED one carries its
		// interval's) changes what the whole path's run fetches, where the stage keeps no key of the page (review of
		// #820).
		for (uint64_t k : pfs_read_) {
			const uint32_t interval = static_cast<uint32_t>(k);
			if (carried(RecoveredState::PageKey(static_cast<uint16_t>(k >> 32),
												interval == 0 ? 1 : interval * PFS_INTERVAL_PAGES))) {
				return false;
			}
		}
		for (uint64_t k : gam_read_) {
			const uint32_t gam = GamPageOf(static_cast<uint32_t>(k));  // its SGAM page after it
			const uint16_t file = static_cast<uint16_t>(k >> 32);
			if (carried(RecoveredState::PageKey(file, gam)) || carried(RecoveredState::PageKey(file, gam + 1))) {
				return false;
			}
		}
		// The later end: a transaction that ended since is no undo's.
		for (auto it = held_.begin(); it != held_.end();) {
			it = BegunOpen(it->first) ? std::next(it) : held_.erase(it);
		}
		for (auto it = unundoable_.begin(); it != unundoable_.end();) {
			it = BegunOpen(it->first) ? std::next(it) : unundoable_.erase(it);
		}
		for (auto it = unbegun_.begin(); it != unbegun_.end();) {
			it = Unbegun(it->first) ? std::next(it) : unbegun_.erase(it);
		}
		// The units held for, and from where: the whole path's run notes a unit's moves and kept CIs from its first
		// held record on.
		std::unordered_map<uint64_t, Lsn> held_from;
		held_units_.clear();
		held_bytes_ = 0;
		for (const auto &t : held_) {
			for (const auto &h : t.second) {
				held_units_.insert(h.unit);
				auto f = held_from.find(h.unit);
				if (f == held_from.end() || Less(h.lsn, f->second)) {
					held_from[h.unit] = h.lsn;
				}
			}
			held_bytes_ += HeldBytes(t.second);
		}
		for (const auto &t : split_moves_) {
			held_bytes_ += HeldBytes(t.second);
		}
		moved_bytes_ = 0;
		for (auto u = moved_.begin(); u != moved_.end();) {
			auto f = held_from.find(u->first);
			if (f == held_from.end()) {
				u = moved_.erase(u);
				continue;
			}
			for (auto k = u->second.begin(); k != u->second.end();) {
				auto &pages = k->second;
				// In LSN order: the moves before the unit's first held record are a prefix.
				size_t drop = 0;
				while (drop < pages.size() && Less(pages[drop].at, f->second)) {
					drop++;
				}
				pages.erase(pages.begin(), pages.begin() + static_cast<std::ptrdiff_t>(drop));
				if (pages.empty()) {
					k = u->second.erase(k);
					continue;
				}
				moved_bytes_ += 96 + (k->first.size() > 15 ? k->first.size() : 0) + pages.size() * sizeof(MovedTo);
				++k;
			}
			u = u->second.empty() ? moved_.erase(u) : std::next(u);
		}
		for (auto it = tail_ci_.begin(); it != tail_ci_.end();) {
			auto f = held_from.find(it->second.unit);
			if (f == held_from.end() || Less(it->second.since, f->second)) {
				it = tail_ci_.erase(it);
				continue;
			}
			moved_bytes_ += TAIL_CI_ENTRY_BYTES + it->second.ci.size();
			++it;
		}
		moved_bytes_ += (copies_read_.size() + pfs_read_.size() + gam_read_.size()) * 32;  // as they are counted
		Grow();
		return true;
	}

	// What the plan holds, as a redo stage records it: a stage is loaded only by a run of the same plan (Load).
	uint64_t PlanPrint() const {
		uint64_t h = 1469598103934665603ull;  // FNV-1a
		auto mix = [&h](uint64_t v) {
			for (int i = 0; i < 8; i++) {
				h ^= (v >> (8 * i)) & 0xff;
				h *= 1099511628211ull;
			}
		};
		mix(allocation_ ? 1 : 0);
		for (const auto &u : units_) {
			mix(u.first);
			mix(static_cast<uint64_t>(u.second.kind) | (u.second.cd ? 0x100 : 0) | (u.second.paged ? 0x200 : 0));
			mix(u.second.key.size());
			mix(u.second.rowset_id);
			mix(static_cast<uint32_t>(u.second.object_id));
		}
		mix(~0ull);
		for (const auto &d : defining_) {
			mix(d.first);
			mix(static_cast<uint64_t>(d.second.id) | static_cast<uint64_t>(d.second.owner) << 8);
			mix(static_cast<uint64_t>(d.second.ignored_from) | static_cast<uint64_t>(d.second.ignored_to) << 16 |
				static_cast<uint64_t>(d.second.owner_at) << 32);
		}
		mix(~0ull);
		for (const auto &g : guarded_) {
			mix(g.first);
		}
		return h;
	}

private:
	static void SaveSet(StageWriter &w, const std::unordered_set<uint64_t> &set) {
		w.Put<uint64_t>(set.size());
		for (uint64_t v : set) {
			w.Put(v);
		}
	}
	static void LoadSet(StageReader &in, std::unordered_set<uint64_t> &set) {
		for (uint64_t n = in.Count(); n; n--) {
			set.insert(in.Get<uint64_t>());
		}
	}
	static void SaveHeld(StageWriter &w, const HeldRecord &h) {
		w.PutLsn(h.lsn);
		w.Put(h.transaction);
		w.Put<uint8_t>(h.compensation ? 1 : 0);
		w.PutLsn(h.undo_next);
		w.Put(h.op);
		w.Put(h.context);
		w.Put(h.file);
		w.Put(h.page);
		w.Put(h.slot);
		w.Put(h.unit);
		w.Put(h.fixed_length);
		w.Str(h.bytes);
	}
	static HeldRecord LoadHeld(StageReader &in) {
		HeldRecord h;
		h.lsn = in.GetLsn();
		h.transaction = in.Get<uint64_t>();
		h.compensation = in.Get<uint8_t>() != 0;
		h.undo_next = in.GetLsn();
		h.op = in.Get<uint8_t>();
		h.context = in.Get<uint8_t>();
		h.file = in.Get<uint16_t>();
		h.page = in.Get<uint32_t>();
		h.slot = in.Get<uint16_t>();
		h.unit = in.Get<uint64_t>();
		h.fixed_length = in.Get<uint16_t>();
		h.bytes = in.Str();
		if (h.bytes.size() > 0xffff) {
			throw FormatError("backup: a redo stage's held record longer than a log record");
		}
		return h;
	}

	// A record of a planned unit. The boot page's unit is the allocation pages' too (BOOT_PAGE_UNIT): of its records
	// only the boot page's row is (review of #824) -- a PFS, GAM, map or file header record naming it is no planned
	// unit's --, and a record on 1:9 that is not that row is no unit's (given up by name in Run).
	bool Planned(const LogRecord &r) const {
		if (!r.has_allocation_unit || !units_.count(r.allocation_unit)) {
			return false;
		}
		if (!units_.count(BOOT_PAGE_UNIT)) {
			return true;  // the rows' pass: the boot page is pass 1's
		}
		if (IsBootPageRecord(r)) {
			return r.allocation_unit == BOOT_PAGE_UNIT && r.has_slot;
		}
		return r.allocation_unit != BOOT_PAGE_UNIT;
	}

	// ------------------------------------------------------------------ transactions
	void Track(const LogRecord &r) {
		if (r.transaction == 0) {
			return;
		}
		if (!map_ && r.op == log_op::BEGIN_XACT) {
			begun_.insert(r.transaction);
			if (IsSplitBegin(r)) {
				splits_.insert(r.transaction);
			}
			if (!allocation_ && IsRowMoveBegin(r)) {
				row_moves_.insert(r.transaction);
			}
		} else if (!map_ && (r.op == log_op::COMMIT_XACT || r.op == log_op::ABORT_XACT)) {
			auto moves = split_moves_.find(r.transaction);
			if (moves != split_moves_.end()) {
				JudgeMoves(moves->second);	// ended with no DELETE_SPLIT: no split's move
				held_bytes_ -= HeldBytes(moves->second);
				split_moves_.erase(moves);
			}
			begun_.erase(r.transaction);
			splits_.erase(r.transaction);
			row_moves_.erase(r.transaction);
			judged_.erase(r.transaction);
			unundoable_.erase(r.transaction);
			unbegun_.erase(r.transaction);
			auto h = held_.find(r.transaction);
			if (h != held_.end()) {
				held_bytes_ -= HeldBytes(h->second);
				held_.erase(h);
			}
		} else if (r.op == log_op::DELETE_SPLIT) {
			// The inserts into the same unit before it were the split's move (measured: INSERT_ROWS, then the
			// DELETE_SPLIT off the old page, in the clustered context; any of the deferral's contexts taken); those
			// into another unit wait still.
			auto moves = split_moves_.find(r.transaction);
			if (moves != split_moves_.end() && IsDataContext(r.context) && r.has_allocation_unit) {
				auto &v = moves->second;
				for (auto it = v.begin(); it != v.end();) {
					if (it->unit == r.allocation_unit) {
						held_bytes_ -= it->bytes.size() + sizeof(HeldRecord);
						it = v.erase(it);
					} else {
						++it;
					}
				}
				if (v.empty()) {
					split_moves_.erase(moves);
				}
			}
			if (IsDataContext(r.context) && Planned(r) && BegunOpen(r.transaction)) {
				unundoable_[r.transaction].emplace(r.allocation_unit, r.lsn);
			}
		} else if (IsUndone(r.op) && IsDataContext(r.context) && Planned(r) && Unbegun(r.transaction)) {
			unbegun_[r.transaction].emplace(r.allocation_unit, r.lsn);
		} else if (((((IsUndone(r.op) && IsDataContext(r.context)) || ChangesPageType(r)) && r.has_slot &&
					 Planned(r)) ||
					(r.op == log_op::MODIFY_ROW && r.context == CONTEXT_PFS) ||
					(allocation_ && r.context == CONTEXT_IAM && r.has_slot && ChangesIamPage(r))) &&
				   r.has_page && BegunOpen(r.transaction)) {
			HeldRecord h = Hold(r);
			held_bytes_ += h.bytes.size() + sizeof(HeldRecord);
			held_units_.insert(h.unit);
			held_[r.transaction].push_back(std::move(h));
		}
	}

	static uint64_t HeldBytes(const std::vector<HeldRecord> &v) {
		uint64_t bytes = 0;
		for (const auto &h : v) {
			bytes += h.bytes.size() + sizeof(HeldRecord);
		}
		return bytes;
	}

	void Grow() {
		if (grow_) {
			// The page maps beside the pages: a crafted PFS after image names thousands of pages (review of #724).
			const uint64_t maps =
				(state_.allocated.size() + unbased_.size() + begun_.size() + splits_.size() + row_moves_.size() +
				 judged_.size() + state_.rowless.size()) *
					32 +
				state_.owner.size() * 40 + state_.formatted.size() * 64 + formatted_entries_ * sizeof(PagePointer) +
				(unbegun_.size() + unundoable_.size() + split_moves_.size()) * 96 +	 // split moves' bytes: held_bytes_
				// Spec 090 (row counts): the bases, the HOBT_DELTA rows read, the units' counts.
				(state_.row_count_base.size() + state_.row_delta.size()) * 48 +
				logged_rows_.size() * sizeof(LoggedRows) + pending_bases_.size() * sizeof(PendingBase);
			// Step 1.5b's bookkeeping: the pages handed (by unit and as a set), the bucket's pages under redo.
			const uint64_t spilling = handled_keys_.size() * 112 + bucket_bytes_ + bucket_pages_count_ * 40 +
									  (spill_ ? spill_->HeapBytes() : 0);
			grow_(pages_bytes_ + held_bytes_ + moved_bytes_ + maps + spilling);
		}
	}

	// A record kept with its bytes (a held record's form: undo's, a split's move deferred).
	static HeldRecord Hold(const LogRecord &r) {
		HeldRecord h;
		h.lsn = r.lsn;
		h.transaction = r.transaction;
		h.compensation = (r.flags & LogRecord::COMPENSATION) != 0;
		h.undo_next = r.previous;
		h.op = r.op;
		h.context = r.context;
		h.file = r.file;
		h.page = r.page;
		h.slot = r.slot;
		h.unit = r.has_allocation_unit ? r.allocation_unit : 0;
		h.fixed_length = r.fixed_length;
		h.bytes.assign(reinterpret_cast<const char *>(r.bytes), r.length);
		return h;
	}

	void JudgeMoves(const std::vector<HeldRecord> &moves) {
		for (const auto &h : moves) {
			auto d = defining_.find(h.unit);
			if (d != defining_.end()) {
				LogRecord r = h.View();
				r.flags = h.compensation ? LogRecord::COMPENSATION : 0;
				NoteDefining(r, d->second);
			}
		}
	}

	// A row of a catalog base table that says how a table is stored, changed by the tail (spec 090's guard "DDL in the
	// tail"): the tables its key names are unrecoverable. Since PR 2 the guard of a catalog unit pass 1 could not
	// recover (PlanCatalogRecovery: its records not applied, its layout not known): the final catalog would hold that
	// table's old rows. Committed, rolled back or open, whatever the catalog page's copy holds. Its key: a modify's key
	// element (2: 0x16, then the key columns), else the row (element 0: the key columns at 4). A compensation record
	// may carry neither (measured on tail_window, 2025: a rolled-back TRUNCATE's sysallocunits change undone by a
	// MODIFY_ROW with no before image and no key): it undoes a change of its transaction's, judged when it was made. A
	// page split's moves are no change of a row. Any other record whose key cannot be read names every table.
	void NoteDefining(const LogRecord &r, const DefiningUnit &d) {
		if (r.op == log_op::MODIFY_ROW && r.fixed_length >= 60 && d.ignored_to > d.ignored_from) {
			const uint32_t offset = U16(r.bytes + 56), size = U16(r.bytes + 58);
			if (offset >= d.ignored_from && offset + size <= d.ignored_to) {
				judged_.insert(r.transaction);
				return;
			}
		}
		std::vector<LogElement> els;
		try {
			els = RowLogElements(r, "a catalog row of the log tail");
		} catch (FormatError &) {
		}
		const bool modify = r.op == log_op::MODIFY_ROW || r.op == log_op::MODIFY_COLUMNS;
		const LogElement *e = modify ? (els.size() > 2 ? &els[2] : nullptr) : (els.empty() ? nullptr : &els[0]);
		const size_t at = modify ? 1 : 4;
		const size_t width = d.id == DefiningUnit::Id::Object ? 4 : 8;
		const std::string why = "its row of " + d.table + " changed by the log tail at LSN " + r.lsn.ToDecimal() +
								" (DDL in the tail: a TRUNCATE, an index rebuild, an ALTER; redo of the catalog is "
								"not built)";
		if (!e || e->length < at + width) {
			if ((r.flags & LogRecord::COMPENSATION) && judged_.count(r.transaction)) {
				return;	 // the change it undoes was judged when it was made
			}
			for (const auto &u : units_) {
				Fail(u.first, "a row of " + d.table + " changed by the log tail at LSN " + r.lsn.ToDecimal() +
								  " names no table (DDL in the tail; redo of the catalog is not built)");
			}
			return;
		}
		judged_.insert(r.transaction);
		if (NameBy(d.id, e->data + at, why) == 0 && r.op == log_op::INSERT_ROWS && d.owner_at > 0 &&
			e->length >= static_cast<size_t>(d.owner_at) + 8) {
			// A row made in the tail -- a rowset, a unit -- for a table the plan holds: named by its owner.
			NameBy(d.owner, e->data + d.owner_at, why);
		}
	}

	// The units an id of kind `kind` at `k` names -- an allocation unit, a rowset, an object (with its index id after
	// it for ObjectIndex: one above 1 names nothing read) --, each made unrecoverable with `why`; how many.
	size_t NameBy(DefiningUnit::Id kind, const uint8_t *k, const std::string &why) {
		uint64_t id = 0;
		std::memcpy(&id, k, kind == DefiningUnit::Id::Object || kind == DefiningUnit::Id::ObjectIndex ? 4 : 8);
		size_t named = 0;
		auto name = [&](uint64_t unit) {
			Fail(unit, why);
			named++;
		};
		switch (kind) {
		case DefiningUnit::Id::AllocationUnit:
			if (units_.count(id)) {
				name(id);
			}
			break;
		case DefiningUnit::Id::Rowset:
			for (auto range = by_rowset_.equal_range(id); range.first != range.second; ++range.first) {
				name(range.first->second);
			}
			break;
		case DefiningUnit::Id::ObjectIndex: {
			int32_t index = 0;
			std::memcpy(&index, k + 4, 4);
			if (index > 1) {
				break;	// a nonclustered index's or statistics': not read
			}
		}
			// fall through
		case DefiningUnit::Id::Object:
			for (auto range = by_object_.equal_range(static_cast<int32_t>(id)); range.first != range.second;
				 ++range.first) {
				name(range.first->second);
			}
			break;
		}
		return named;
	}

	// ------------------------------------------------------------------ pages
	// A FORMAT_PAGE's elements that are a page's image: the page whole, or its head (the 96-byte header and its
	// records) and its slot array (two bytes a slot of the header's count), which together fit a page.
	static bool HoldsImage(const std::vector<LogElement> &els) {
		if (els.empty() || els[0].length < PAGE_HEADER_SIZE) {
			return false;
		}
		if (els[0].length == PAGE_SIZE) {
			return true;
		}
		return els.size() == 2 && static_cast<size_t>(els[0].length) + els[1].length <= PAGE_SIZE &&
			   els[1].length == 2u * ReadPageHeader(els[0].data).slot_count;
	}
	// The page a FORMAT_PAGE's image lays out (HoldsImage), the free space between its head and slot array zero.
	static Page ImageOf(const std::vector<LogElement> &els) {
		Page image;
		image.bytes.assign(PAGE_SIZE, 0);
		std::memcpy(image.bytes.data(), els[0].data, els[0].length);
		if (els[0].length < PAGE_SIZE) {
			std::memcpy(image.bytes.data() + PAGE_SIZE - els[1].length, els[1].data, els[1].length);
		}
		image.header = ReadPageHeader(image.bytes.data());
		return image;
	}
	// Spec 090 PR 4c: a page's CI (header flag 0x80: the anchor record and the dictionary at offset 96) as its bytes;
	// false with none. A FormatError for one that does not read.
	static bool CiOf(const Page &page, std::string &ci) {
		if (!(page.header.type_flags & 0x80)) {
			return false;
		}
		PageCompression read;
		ReadPageCompression(page.bytes.data(), PAGE_SIZE, PAGE_SIZE - 2u * page.header.slot_count, "a page's CI", read);
		ci.assign(reinterpret_cast<const char *>(page.bytes.data()) + PAGE_HEADER_SIZE, read.end - PAGE_HEADER_SIZE);
		return true;
	}

	void Fail(uint64_t unit, const std::string &why) {
		auto u = units_.find(unit);
		auto f = failed_from_.find(unit);
		if (!state_.unrecoverable.count(unit)) {
			state_.unrecoverable[unit] = (u != units_.end() ? u->second.table + ": " : std::string()) + why;
			if (failing_from_) {
				failed_from_.emplace(unit, *failing_from_);	 // step 1.5b: where its redo stops (Skipped)
			}
		} else if (failing_from_ && f != failed_from_.end() && Less(*failing_from_, f->second)) {
			// Step 1.5b: a cause earlier in the log found after a later one (redo by page runs once the records were
			// read): the earliest is the unit's cause, as the heap's redo, record by record, finds it first.
			state_.unrecoverable[unit] = (u != units_.end() ? u->second.table + ": " : std::string()) + why;
			f->second = *failing_from_;
		}
	}

	// Step 1.5b: whether redo by page passes over record `r` as the heap's redo would have: its unit given up at or
	// before it in the log (by a record read before it, or by a record redone before it in RedoByPage), not after the
	// records were all read (the heap's redo had applied them all by then).
	bool Skipped(const LogRecord &r) const {
		if (!state_.unrecoverable.count(r.allocation_unit)) {
			return false;
		}
		auto f = failed_from_.find(r.allocation_unit);
		return f != failed_from_.end() && !Less(r.lsn, f->second);
	}

	// A page's copy as the store gives it; Pending for a live page the backup carries no copy of its own of -- a zero
	// or pad copy (a backup of one data pass: a page taken into use in the tail), one that does not decrypt or verify,
	// one the index does not find -- which recovery takes as a page with no base, never as the end of the whole file's
	// recovery (D7; review). A file changed under the read is not that.
	PageState CopyOf(uint16_t file, uint32_t page, Page &out, bool whatever_allocated = false) {
		if (!whatever_allocated) {
			// Spec 090 C2b: the allocation pages its liveness is read from, for a redo stage's Load.
			NoteRead(pfs_read_, (static_cast<uint64_t>(file) << 32) | (page / PFS_INTERVAL_PAGES));
			NoteRead(gam_read_, (static_cast<uint64_t>(file) << 32) | (page / GAM_INTERVAL_PAGES));
		}
		try {
			return fetch_(file, page, out, whatever_allocated);
		} catch (FileChangedError &) {
			throw;
		} catch (FormatError &) {
			return PageState::Pending;
		}
	}

	// The page's state under recovery, made from its copy when the copy is older than `lsn`; null when the copy is as
	// new (nothing to redo) or the backup carries none. `cd`: its unit's records are CD records (RecoveryUnit::cd).
	RecoveredPage *Base(uint16_t file, uint32_t page, bool *carried, bool cd, bool paged) {
		const uint64_t key = RecoveredState::PageKey(file, page);
		if (RecoveredPage *held = Resident(key)) {
			*carried = true;
			return held;
		}
		Page copy;
		if (CopyOf(file, page, copy) != PageState::Present) {
			*carried = false;
			return nullptr;
		}
		*carried = true;
		RecoveredPage base = RecoveredPage::FromCopy(copy, cd, paged);	// one that does not read leaves no page behind
		auto &p = state_.pages[key];
		p = std::move(base);
		pages_bytes_ += p.MemoryBytes();
		return &p;
	}

	// ------------------------------------------------------------------ redo by page (spec 090 D11 step 1.5b)
	// Page `key`'s state on the heap; null when it has none. Under a spill, undo reaching a page redone and handed
	// already would read its copy as if the tail had not changed it: the undo's pages are kept (UndoCandidates).
	RecoveredPage *Resident(uint64_t key) {
		auto it = state_.pages.find(key);
		if (it != state_.pages.end()) {
			return &it->second;
		}
		if (spill_ && handled_keys_.count(key)) {
			// Not reached (undo reaches only UndoCandidates' pages, kept): were it, the table is given up, not the
			// process (review of #743).
			throw FormatError("recovery reached page " +
							  PagePointer{static_cast<uint32_t>(key), static_cast<uint16_t>(key >> 32)}.ToString() +
							  " after it was redone and handed");
		}
		return nullptr;
	}

	// A row record of one unit on a page whose state is another unit's, not laid out by the record: the tail lays a
	// page out again before another unit's rows go on it, so such a record is not this page's -- its unit is given up
	// rather than its row put on another table's page (found by fuzz_backup_recovery: redo by page and the heap's then
	// kept different pages).
	bool OtherUnits(uint64_t page_unit, const LogRecord &r) {
		if (r.op == log_op::FORMAT_PAGE || page_unit == r.allocation_unit) {
			return false;
		}
		Fail(r.allocation_unit, "a record at " + r.lsn.ToDecimal() + " on page " +
									PagePointer{r.page, r.file}.ToString() + ", which is allocation unit " +
									std::to_string(page_unit) + "'s");
		return true;
	}

	// An entry of a bucket: the page's key, the record as recovery read it (LogRecord, its bytes pointer put back when
	// read), then its bytes: what the cursor gave, never derived again from the bytes.
	static constexpr size_t ENTRY_HEADER = 8 + sizeof(LogRecord);
	static_assert(std::is_trivially_copyable<LogRecord>::value, "a deferred record is copied as its bytes");

	// By the page's extent: its pages redone in one bucket, so a compressed backup's block, which holds an extent, is
	// mostly decoded once for them (while it is among the last PageIndex keeps: a bucket is redone in log order).
	static size_t BucketOf(uint64_t key, size_t buckets) {
		return static_cast<size_t>(((key / PAGES_PER_EXTENT) * 0x9E3779B97F4A7C15ull) >> 32) % buckets;
	}

	// A record redo needs, kept in its page's bucket: the non-page part of Redo done now (a unit given up, a page laid
	// out for the unit's list), its page's part when the pages are redone one at a time (RedoByPage).
	void Defer(const LogRecord &r) {
		const uint64_t unit = r.allocation_unit;
		if (state_.unrecoverable.count(unit)) {
			return;
		}
		if (r.op == log_op::FORMAT_PAGE) {
			state_.formatted[unit].push_back(PagePointer{r.page, r.file});
			formatted_entries_++;
		}
		const uint64_t key = RecoveredState::PageKey(r.file, r.page);
		entry_.resize(ENTRY_HEADER + r.length);
		uint8_t *e = entry_.data();
		std::memcpy(e, &key, 8);
		std::memcpy(e + 8, &r, sizeof(LogRecord));
		if (r.length) {	 // a record of no bytes (a built one) has no pointer to copy from
			std::memcpy(e + ENTRY_HEADER, r.bytes, r.length);
		}
		const size_t bucket = BucketOf(key, spill_->Buckets());
		if (read_ahead_) {
			bucket_pages_.resize(spill_->Buckets());
			bucket_pages_count_ += bucket_pages_[bucket].insert(key).second ? 1 : 0;
		}
		spill_->Keep(bucket, entry_.data(), entry_.size());
	}

public:
	// RecoveryContext::read_ahead, set before the records are read.
	void ReadAheadBy(const std::function<void(std::vector<PagePointer> &&)> &read_ahead) {
		read_ahead_ = read_ahead;
	}

private:
	// Spec 090 C3: the pages bucket `b`'s records name handed to read_ahead_, once, before their redo.
	void ReadBucketAhead(size_t b) {
		if (!read_ahead_ || b >= bucket_pages_.size() || bucket_pages_[b].empty()) {
			return;
		}
		std::vector<PagePointer> pages;
		pages.reserve(bucket_pages_[b].size());
		for (uint64_t key : bucket_pages_[b]) {
			pages.push_back(PagePointer{static_cast<uint32_t>(key), static_cast<uint16_t>(key >> 32)});
		}
		bucket_pages_count_ -= pages.size();
		std::unordered_set<uint64_t>().swap(bucket_pages_[b]);
		read_ahead_(std::move(pages));
	}

	// The pages undo may reach: the open transactions' records' pages, and those a split moved their rows to. Kept on
	// the heap after their redo, for undo; every other page handed to the spill as soon as it is redone.
	std::unordered_set<uint64_t> UndoCandidates() const {
		std::unordered_set<uint64_t> pages;
		for (const auto &t : held_) {
			if (BegunOpen(t.first)) {
				for (const auto &h : t.second) {
					pages.insert(RecoveredState::PageKey(h.file, h.page));
				}
			}
		}
		for (const auto &u : moved_) {
			for (const auto &k : u.second) {
				for (const auto &m : k.second) {
					pages.insert(m.page);
				}
			}
		}
		return pages;
	}

	// A page of a bucket under redo: its state once made, and its copy's answer once asked (the copy itself fetched
	// again when the state is made from it: a page kept only as long as its bucket is redone).
	struct BucketPage {
		RecoveredPage page;
		bool has = false;
		bool copy_read = false;
		PageState copy_state = PageState::NotLive;
		Lsn copy_lsn;
	};

	// Each bucket streamed back, its records over its pages' states in the order kept (LSN order), each page redone as
	// Redo does it record by record; then its pages kept (undo's) or handed, in key order. The heap holds one bucket's
	// pages: the buckets are as many as keep that within a budget (RecoverySpill), whatever a page's record count.
	void RedoByPage() {
		const auto candidates = UndoCandidates();
		std::vector<uint8_t> carry;
		uint64_t streamed = 0;
		for (size_t b = 0; b < spill_->Buckets(); b++) {
			std::unordered_map<uint64_t, BucketPage> pages;
			bucket_bytes_ = 0;
			carry.clear();
			ReadBucketAhead(b);
			spill_->Read(b, [&](const uint8_t *data, size_t size) {
				// An entry cut by the piece before is finished from this one's head; the rest parsed in place, an
				// entry cut at this piece's end kept for the next (review: copying every piece cost a memcpy each).
				size_t at = 0;
				if (!carry.empty()) {
					if (carry.size() < ENTRY_HEADER) {
						const size_t take = std::min(ENTRY_HEADER - carry.size(), size);
						carry.insert(carry.end(), data, data + take);
						at = take;
						if (carry.size() < ENTRY_HEADER) {
							return;
						}
					}
					const size_t length = EntryLength(carry.data());
					const size_t take = std::min(ENTRY_HEADER + length - carry.size(), size - at);
					carry.insert(carry.end(), data + at, data + at + take);
					at += take;
					if (carry.size() < ENTRY_HEADER + length) {
						return;
					}
					Entry(carry.data(), pages, streamed);
					carry.clear();
				}
				while (at + ENTRY_HEADER <= size) {
					const size_t length = EntryLength(data + at);
					if (at + ENTRY_HEADER + length > size) {
						break;
					}
					Entry(data + at, pages, streamed);
					at += ENTRY_HEADER + length;
				}
				carry.assign(data + at, data + size);
			});
			std::vector<uint64_t> keys;
			keys.reserve(pages.size());
			for (const auto &p : pages) {
				if (p.second.has) {
					keys.push_back(p.first);
				}
			}
			std::sort(keys.begin(), keys.end());
			for (uint64_t key : keys) {
				auto &bp = pages[key];
				if (candidates.count(key)) {
					pages_bytes_ += bp.page.MemoryBytes();
					state_.pages[key] = std::move(bp.page);
				} else {
					EmitPage(key, bp.page);
				}
			}
			bucket_bytes_ = 0;
			Grow();
		}
	}

	// The record bytes' length of a bucket's entry whose header is at `entry`.
	static size_t EntryLength(const uint8_t *entry) {
		LogRecord r;
		std::memcpy(&r, entry + 8, sizeof(LogRecord));
		return r.length;
	}

	// A bucket's entry at `entry` ([key][LogRecord][bytes]) redone over its page's state in the bucket.
	void Entry(const uint8_t *entry, std::unordered_map<uint64_t, BucketPage> &pages, uint64_t &streamed) {
		uint64_t key;
		std::memcpy(&key, entry, 8);
		LogRecord r;
		std::memcpy(&r, entry + 8, sizeof(LogRecord));
		r.bytes = entry + ENTRY_HEADER;
		RedoEntry(pages[key], key, r);
		if (++streamed % 1024 == 0) {
			Grow();
		}
	}

	// Record `r` redone over page `key`'s state in its bucket, as Redo does it over the heap's.
	void RedoEntry(BucketPage &bp, uint64_t key, const LogRecord &r) {
		const uint64_t unit = r.allocation_unit;
		if (Skipped(r)) {
			return;
		}
		failing_now_ = r.lsn;  // a unit given up while this record is redone: from its LSN on
		failing_from_ = &failing_now_;
		if (!bp.has) {
			Page copy;
			if (!bp.copy_read) {
				bp.copy_state = CopyOf(r.file, r.page, copy);
				bp.copy_lsn = copy.header.lsn;
				bp.copy_read = true;
			}
			if (bp.copy_state == PageState::Present && !Less(bp.copy_lsn, r.lsn)) {
				return;	 // already in the copy
			}
			if (bp.copy_state == PageState::Present && r.op != log_op::FORMAT_PAGE) {
				if (copy.bytes.empty()) {
					CopyOf(r.file, r.page, copy);  // fetched again: the same copy, its answer kept
				}
				if (OtherUnits(copy.header.AllocationUnit(), r)) {
					return;	 // no state made for a record that is not this page's
				}
				try {
					bp.page = RecoveredPage::FromCopy(copy, units_.at(unit).cd, units_.at(unit).paged);
				} catch (FormatError &err) {
					if (r.op == MODIFY_HEADER) {
						return;	 // no row changed: the page read as copied, as before C2a
					}
					Fail(unit, "redo of the " + OpName(r.op) + " at " + r.lsn.ToDecimal() + ": " + err.what());
					return;
				}
			} else if (r.op == log_op::FORMAT_PAGE) {
				bp.page = RecoveredPage();
				bp.page.id = PagePointer{r.page, r.file};
				bp.page.allocation_unit = unit;
			} else if (r.op == MODIFY_HEADER) {
				return;	 // a page with no state nor copy: its header no row reads (an index's page, one freed)
			} else {
				unbased_.emplace(key, unit);  // judged at the end, by the page's allocation then
				return;
			}
			bp.has = true;
			bucket_bytes_ += bp.page.MemoryBytes();
		}
		if (!Less(bp.page.lsn, r.lsn)) {
			return;
		}
		if (OtherUnits(bp.page.allocation_unit, r)) {
			return;
		}
		try {
			const uint64_t before = bp.page.MemoryBytes();
			Apply(bp.page, r, units_.at(unit));
			bp.page.lsn = r.lsn;
			bucket_bytes_ += bp.page.MemoryBytes();
			bucket_bytes_ -= std::min(bucket_bytes_, before);
			state_.redone++;
		} catch (FormatError &err) {
			Fail(unit, "redo of the " + OpName(r.op) + " at " + r.lsn.ToDecimal() + " on page " +
						   bp.page.id.ToString() + ": " + err.what());
		}
	}

	// A page recovery is done with, as the heap's end does them: one another unit laid out since is that unit's (its
	// state dropped), one of a unit not recovered dropped, the rest rendered and handed to the spill; one that does
	// not fit fails its unit.
	void EmitPage(uint64_t key, RecoveredPage &page) {
		const uint64_t unit = page.allocation_unit;
		handled_keys_.insert(key);
		auto o = state_.owner.find(key);
		if (o != state_.owner.end() && unit && o->second != unit) {
			return;
		}
		if (o == state_.owner.end() && unit) {
			state_.owner.emplace(key, unit);
		}
		if (state_.unrecoverable.count(unit)) {
			return;
		}
		std::string why;
		page.undone = undone_;
		if (!page.Render(rendered_, &why)) {
			// Named at the end, with the heap's (review: a cause here, before undo and the checks after the records,
			// came ahead of theirs and stopped the unit's redo early).
			render_failures_.emplace_back(key, std::make_pair(unit, page.id));
			if (!why.empty()) {
				render_failure_why_[key] = why;
			}
			return;
		}
		spill_->Emit(key, rendered_);
		emitted_[unit].push_back(key);
	}

	// The end with a spill: the heap's pages (the undo's) handed as the others were, and the pages of a unit given up
	// after they were handed taken back.
	void EmitPages() {
		std::vector<uint64_t> keys;
		keys.reserve(state_.pages.size());
		for (const auto &p : state_.pages) {
			keys.push_back(p.first);
		}
		std::sort(keys.begin(), keys.end());
		for (uint64_t key : keys) {
			auto it = state_.pages.find(key);
			EmitPage(key, it->second);
			pages_bytes_ -= std::min(pages_bytes_, it->second.MemoryBytes());
			state_.pages.erase(it);
		}
		// The pages that did not fit, in key order as the heap's end names them.
		std::sort(render_failures_.begin(), render_failures_.end(),
				  [](const std::pair<uint64_t, std::pair<uint64_t, PagePointer>> &x,
					 const std::pair<uint64_t, std::pair<uint64_t, PagePointer>> &y) { return x.first < y.first; });
		for (const auto &f : render_failures_) {
			auto why = render_failure_why_.find(f.first);
			Fail(f.second.first,
				 "page " + f.second.second.ToString() + "'s records " +
					 (why == render_failure_why_.end() ? std::string("do not fit it")
													   : "do not encode against its CI (" + why->second + ")") +
					 " after recovery");
		}
		for (const auto &e : emitted_) {
			if (state_.unrecoverable.count(e.first)) {
				for (uint64_t key : e.second) {
					spill_->Retract(key);
				}
			}
		}
	}

	// A page's allocation as of LastLSN is the after image of the tail's last record of its PFS byte, whatever the PFS
	// page's copy holds: every change of it is logged. Taken even when that copy is newer, because the copy is not
	// what makes the page live: the allocation map reads the GAM page too, which may be copied before the extent was
	// taken (fixture load_full, 2025: a PFS page copied after the tail's allocations, its GAM page before; 106 rows
	// on pages the copy then held as not live).
	void RedoPfs(const LogRecord &r) {
		try {
			SetPfsBytes(r, r.file, r.page, 1);
		} catch (FormatError &e) {
			FailPfs(r, e);
		}
		if (state_.allocated.size() >= allocated_at_grow_ + 65536) {
			allocated_at_grow_ = state_.allocated.size();
			Grow();	 // one record names up to 8,088 pages: counted before the next 1,024 records
		}
	}

	// A PFS record whose contents do not parse: the pages it stands for are not known, so the unit it names is not
	// recovered (a unit recovery does not hold: nothing).
	void FailPfs(const LogRecord &r, const FormatError &e) {
		// Spec 090 C4: a PFS record names the boot page's unit (BOOT_PAGE_UNIT, the allocation pages'), whose row it
		// does not change.
		if (r.has_allocation_unit && r.allocation_unit != BOOT_PAGE_UNIT && units_.count(r.allocation_unit)) {
			Fail(r.allocation_unit, "the PFS record at " + r.lsn.ToDecimal() + ": " + e.what());
		}
	}

	//! The allocation bits a PFS record's element `image` (0 its before image, 1 its after) gives the pages its bytes
	//! stand for: MODIFY_ROW's offset (u16 @56) into the PFS page's record, whose byte 4 + i is page i of its interval
	//! (one byte for a page, eight for an extent taken or freed at once: measured on tail_window, 2025).
	void SetPfsBytes(const LogRecord &r, uint16_t file, uint32_t pfs_page, size_t image) {
		if (r.fixed_length < 58) {
			return;
		}
		const auto els = RowLogElements(r, "a PFS record of the log tail");
		if (els.size() < 2 || els[image].length == 0 || els[0].length != els[1].length) {
			return;
		}
		const uint16_t offset = U16(r.bytes + 56);
		if (offset < 4) {
			return;
		}
		// A PFS page (page 1, then every 8,088th) and bytes within its interval: anything else would mark pages of
		// other intervals live or free.
		if (pfs_page != 1 && (pfs_page == 0 || pfs_page % PFS_INTERVAL_PAGES != 0)) {
			throw FormatError("a PFS record on page " + std::to_string(pfs_page) + ", which is no PFS page");
		}
		if (static_cast<size_t>(offset) - 4 + els[image].length > PFS_INTERVAL_PAGES) {
			throw FormatError("a PFS record past its interval's " + std::to_string(PFS_INTERVAL_PAGES) + " pages");
		}
		const uint32_t first = (pfs_page == 1 ? 0 : pfs_page) + offset - 4;
		for (uint32_t i = 0; i < els[image].length; i++) {
			state_.allocated[RecoveredState::PageKey(file, first + i)] = (els[image].data[i] & 0x40) != 0;
		}
	}

	void Redo(const LogRecord &r) {
		const uint64_t unit = r.allocation_unit;
		if (state_.unrecoverable.count(unit)) {
			return;
		}
		const uint64_t key = RecoveredState::PageKey(r.file, r.page);
		if (r.op == log_op::FORMAT_PAGE) {
			// The unit's page whether or not the copy holds it as laid out: its IAM chain as copied may be older.
			state_.formatted[unit].push_back(PagePointer{r.page, r.file});
			formatted_entries_++;
		}
		RecoveredPage *p = Resident(key);
		if (!p) {
			Page copy;
			const PageState state = CopyOf(r.file, r.page, copy);
			if (state == PageState::Present && !Less(copy.header.lsn, r.lsn)) {
				return;	 // already in the copy
			}
			if (state == PageState::Present && r.op != log_op::FORMAT_PAGE) {
				if (OtherUnits(copy.header.AllocationUnit(), r)) {
					NoteCopyRead(key);
					return;	 // no state made for a record that is not this page's
				}
				RecoveredPage base;
				try {
					base = RecoveredPage::FromCopy(copy, units_.at(unit).cd, units_.at(unit).paged);
				} catch (FormatError &e) {
					NoteCopyRead(key);	// decided from the copy, no state kept (review of #820)
					if (r.op == MODIFY_HEADER) {
						return;	 // no row changed: the page read as copied, as before C2a
					}
					Fail(unit, "redo of the " + OpName(r.op) + " at " + r.lsn.ToDecimal() + ": " + e.what());
					return;
				}
				p = &state_.pages[key];
				*p = std::move(base);
			} else if (r.op == log_op::FORMAT_PAGE) {
				p = &state_.pages[key];
				p->id = PagePointer{r.page, r.file};
				p->allocation_unit = unit;	// erased with its unit if the layout fails
			} else if (r.op == MODIFY_HEADER) {
				return;	 // a page with no state nor copy: its header no row reads (an index's page, one freed)
			} else {
				// No base: a page the copy holds free (the tail may free it before its end, its rows then no one's) or
				// a zero copy the tail did not lay out first. Judged at the end, by the page's allocation then.
				unbased_.emplace(key, unit);
				return;
			}
			pages_bytes_ += p->MemoryBytes();
		}
		if (!Less(p->lsn, r.lsn)) {
			return;
		}
		if (OtherUnits(p->allocation_unit, r)) {
			return;
		}
		try {
			const uint64_t before = p->MemoryBytes();
			Apply(*p, r, units_.at(unit));
			p->lsn = r.lsn;
			Grew(*p, before);
			state_.redone++;
		} catch (FormatError &e) {
			Fail(unit, "redo of the " + OpName(r.op) + " at " + r.lsn.ToDecimal() + " on page " + p->id.ToString() +
						   ": " + e.what());
		}
	}

	static std::string OpName(uint8_t op) {
		switch (op) {
		case log_op::FORMAT_PAGE:
			return "FORMAT_PAGE";
		case log_op::INSERT_ROWS:
			return "INSERT_ROWS";
		case log_op::DELETE_ROWS:
			return "DELETE_ROWS";
		case log_op::MODIFY_ROW:
			return "MODIFY_ROW";
		case log_op::MODIFY_COLUMNS:
			return "MODIFY_COLUMNS";
		case log_op::DELETE_SPLIT:
			return "DELETE_SPLIT";
		case log_op::EXPUNGE_ROWS:
			return "EXPUNGE_ROWS";
		case log_op::COMPRESSION_INFO:
			return "COMPRESSION_INFO";
		default:
			return "operation " + std::to_string(op);
		}
	}

	static std::string KeyOf(const RecoveryUnit &u, const std::string &record) {
		return RecoveryKeyOf(u, record);
	}

	// A clustered INSERT_ROWS that takes the slot of a ghost of its key rather than going in before it: u16 @58 of its
	// fixed part, bit 0x2 (E27, the same on 2019, 2022 and 2025: a row re-inserted after its delete, equal in bytes
	// or only under its collation, and a rollback's compensation; 0 for a row inserted before a ghost of another key).
	static bool ReusesGhost(const LogRecord &r) {
		return r.fixed_length >= 60 && (U16(r.bytes + 58) & 0x0002) != 0;
	}

	// The key element of a MODIFY_ROW / MODIFY_COLUMNS on a clustered index (element 2): an index record of the key's
	// columns (E6, E27: its fixed columns in key order, a null bitmap of them, its variable ones, the uniquifier last).
	static std::string IndexKey(const RecoveryUnit &u, const LogElement &e) {
		return RecoveryIndexKey(u, e.data, e.length);
	}

	// ------------------------------------------------------------------ row counts (spec 090)
	static constexpr uint8_t COUNT_DELTA = 0x12;

	// A LOP_HOBT_DELTA's rows (kind 2 at @32, how many at @40), by its rowset (@24): kept for FinishLoggedRows.
	void NoteLoggedRows(const LogRecord &r) {
		if (r.length < 48 || U32(r.bytes + 32) != 2) {
			return;	 // a page counter's (kind 0), or not read whole
		}
		LoggedRows l;
		l.rowset = U64(r.bytes + 24);
		l.lsn = r.lsn;
		l.transaction = r.transaction;
		l.rows = static_cast<int64_t>(U64(r.bytes + 40));
		logged_rows_.push_back(l);
	}

	// A record of sysrowsets that sets a rowset's count: a checkpoint's LOP_COUNT_DELTA (kind 1 at @48, the rowset at
	// @56, the count at @80, written at the row's offset @88: measured on 2019 - 2025), rewritten into the MODIFY_ROW
	// of eight bytes it is, so redo writes the count into the row; a new rowset's row inserted (its count with it); a
	// row changed where its count is. Its LSN noted as the rowset's base (RecoveredState::row_count_base), whether redo
	// applies it or the copy holds it already; one of a transaction open at LastLSN kept pending (FinishLoggedRows).
	void NoteRowCountSet(LogRecord &r) {
		uint64_t rowset = 0;
		if (r.op == COUNT_DELTA) {
			if (r.length < 96 || U32(r.bytes + 48) != 1 || U32(r.bytes + 88) != row_count_at_ || r.transaction ||
				!units_.count(row_counts_unit_)) {
				// Another catalog table's counters, a field not the count, one in a transaction (a checkpoint's has
				// none), sysrowsets not recovered (guarded): passed over as before (not seen).
				return;
			}
			rowset = U64(r.bytes + 56);
			modify_.assign(reinterpret_cast<const char *>(r.bytes), 56);
			modify_.resize(84, '\0');
			auto *b = reinterpret_cast<uint8_t *>(&modify_[0]);
			b[22] = log_op::MODIFY_ROW;
			PutU16(b + 56, row_count_at_);
			PutU16(b + 58, 8);
			PutU16(b + 60, 2);	// the row-log contents at the fixed length (60): two elements of 8 bytes
			PutU16(b + 62, 8);
			PutU16(b + 64, 8);
			std::memcpy(b + 76, r.bytes + 80, 8);  // the after image (the before image, never undone, zeros)
			r.op = log_op::MODIFY_ROW;
			r.bytes = b;
			r.length = 84;
			r.fixed_length = 60;
		} else if (r.op == log_op::INSERT_ROWS && !IsSplitTransaction(r.transaction)) {
			try {
				const auto els = RowLogElements(r, "a sysrowsets row inserted");
				if (!els.empty() && els[0].length >= static_cast<size_t>(rowset_id_at_) + 8) {
					rowset = U64(els[0].data + rowset_id_at_);
				}
			} catch (FormatError &) {
				return;	 // redo names it
			}
		} else if (r.op == log_op::MODIFY_ROW && r.fixed_length >= 60) {
			const uint16_t offset = U16(r.bytes + 56), size = U16(r.bytes + 58);
			if (offset >= row_count_at_ + 8 || offset + size <= row_count_at_) {
				return;	 // not its count
			}
			if (r.flags & LogRecord::COMPENSATION) {
				NoteRowCountRolledBack(r);	// it carries no key element
				return;
			}
			try {
				const auto els = RowLogElements(r, "a sysrowsets row changed");
				if (els.size() > 2 && els[2].length >= 9) {
					rowset = U64(els[2].data + 1);	// its key element: the rowsetid after the status byte
				}
			} catch (FormatError &) {
				return;
			}
		}
		if (rowset && r.transaction && map_ && BegunOpen(r.transaction)) {
			// A change undone at this LastLSN (a TRUNCATE left open): the count it set does not stand here. Kept for a
			// later version built over this one's stage, which reads the transaction's end and none of these records
			// again: FinishLoggedRows decides it at each LastLSN (review of #827).
			pending_bases_.push_back(PendingBase{rowset, r.lsn, r.transaction, r.previous, Lsn()});
			return;
		}
		if (rowset) {
			auto &base = state_.row_count_base[rowset];
			if (base.IsZero() || Less(base, r.lsn)) {
				base = r.lsn;
			}
			if (r.op == log_op::MODIFY_ROW && r.transaction && r.fixed_length >= 60) {
				ended_bases_.push_back(PendingBase{rowset, r.lsn, r.transaction, r.previous, Lsn()});
			}
		}
	}

	// A rollback's record (to a savepoint, a statement's, a whole transaction's) that gives a rowset's count back: the
	// count as it stood before the change it undoes, the one whose previous record is the one undone next. What a
	// checkpoint set between the two is gone, so the base is the change again.
	void NoteRowCountRolledBack(const LogRecord &r) {
		for (auto it = pending_bases_.rbegin(); it != pending_bases_.rend(); ++it) {
			if (it->transaction == r.transaction && it->rolled_back.IsZero() && SameLsn(it->previous, r.previous)) {
				it->rolled_back = r.lsn;  // decided at LastLSN (FinishLoggedRows)
				return;
			}
		}
		for (auto it = ended_bases_.rbegin(); it != ended_bases_.rend(); ++it) {
			if (it->transaction == r.transaction && it->rolled_back.IsZero() && SameLsn(it->previous, r.previous)) {
				it->rolled_back = r.lsn;
				LowerRowCountBase(it->rowset, it->lsn);
				return;
			}
		}
	}

	static bool SameLsn(const Lsn &a, const Lsn &b) {
		return !Less(a, b) && !Less(b, a);
	}

	void LowerRowCountBase(uint64_t rowset, const Lsn &to) {
		auto base = state_.row_count_base.find(rowset);
		if (base != state_.row_count_base.end() && Less(to, base->second)) {
			base->second = to;
		}
	}

	// The rows' pass: the rows a record of an in-row unit inserts or deletes after its rowset's base, a page's
	// rows moved to another passed over (IsRowMoveBegin).
	void CountRows(const LogRecord &r) {
		if (!MayChangeRows(r.op) || !r.has_allocation_unit) {
			return;
		}
		auto u = units_.find(r.allocation_unit);
		if (u == units_.end() || u->second.kind == RecoveryUnit::Kind::Lob || MovesRows(r.transaction)) {
			return;
		}
		const int rows = RowsChanged(r);
		if (row_count_base_) {
			auto b = row_count_base_->find(u->second.rowset_id);
			if (b != row_count_base_->end() && !Less(b->second, r.lsn)) {
				return;	 // in the count the log set after it
			}
		}
		if (rows) {
			state_.row_delta[r.allocation_unit] += rows;
		}
	}

	// A record undone: its rows taken back, whether counted after the base or in the count the log set before it (an
	// open transaction's rows are in the count a checkpoint wrote while it ran).
	void UncountRows(const HeldRecord &h) {
		if (allocation_ || !MayChangeRows(h.op)) {
			return;
		}
		auto u = units_.find(h.unit);
		if (u == units_.end() || u->second.kind == RecoveryUnit::Kind::Lob || MovesRows(h.transaction)) {
			return;
		}
		const int rows = RowsChanged(h.View());
		if (rows) {
			state_.row_delta[h.unit] -= rows;
		}
	}

	// Pass 1's HOBT_DELTA rows after each rowset's base. A transaction's open at LastLSN is undone: its rows are in no
	// count but the one a checkpoint set while it ran (a TABLOCK load's, measured on the chain fixture's T0), taken
	// back from it.
	void FinishLoggedRows() {
		// The bases of transactions open where they were read: theirs once the transaction ended by this LastLSN (a
		// version over an earlier one's stage), by the same rule as NoteRowCountSet's.
		for (const auto &p : pending_bases_) {
			if (BegunOpen(p.transaction)) {
				continue;  // still open here: undone, below
			}
			auto &base = state_.row_count_base[p.rowset];
			if (base.IsZero() || Less(base, p.lsn)) {
				base = p.lsn;
			}
		}
		// Spec 090 C5 (chain_open_ddl read inside its second log backup): one undone -- by the transaction's own
		// rollback, or here, as it is open -- gives the count back as it stood at that record, whatever a checkpoint
		// set between it and its undo: the base is that record. The transaction holds the table (a TRUNCATE's lock), so
		// what is logged between the two is its own, undone with it. A base after its rollback stands.
		for (const auto &p : pending_bases_) {
			auto base = state_.row_count_base.find(p.rowset);
			if (base != state_.row_count_base.end() &&
				(p.rolled_back.IsZero() ? BegunOpen(p.transaction) : Less(base->second, p.rolled_back))) {
				LowerRowCountBase(p.rowset, p.lsn);
			}
		}
		pending_bases_.clear();
		ended_bases_.clear();
		for (const auto &l : logged_rows_) {
			if (BegunOpen(l.transaction)) {
				auto set = state_.row_count_base.find(l.rowset);
				if (set != state_.row_count_base.end() && !Less(set->second, l.lsn)) {
					state_.rows_logged[l.rowset] -= l.rows;
				}
				continue;
			}
			auto b = state_.row_count_base.find(l.rowset);
			if (b != state_.row_count_base.end() && !Less(b->second, l.lsn)) {
				continue;
			}
			state_.rows_logged[l.rowset] += l.rows;
		}
		logged_rows_.clear();
	}

	// LOP_ROOT_CHANGE on sysallocunits' rows, a planned unit of pass 1 (review of PR 2): a hobt's root, first page or
	// first IAM page set in its row -- a new unit's first pages, a root split --, where no MODIFY_ROW sets them
	// (measured against RESTORE's sys.system_internals_allocation_units: 4 of ddl_window's 262 units were short of
	// them without it). Its layout, the same on 2019, 2022 and 2025: @48 u32 the field (0 root, 1 first page, 2 first
	// IAM; 3-5 and 6-8 the same three at the same offsets, what field / 3 tells apart not known -- seen: 3-5 in
	// committed records of 2025, a shrink moving a unit's first IAM page (chain's c05) and a clustered columnstore
	// index made under BULK_LOGGED (chain's c12), until then sysallocunits went unrecovered in such a log version; 6-8
	// on 2022 and 2025, a primary XML index REBUILT in a tail (xml_window; issue #813: until then pass 1 gave
	// sysallocunits up there, and the final catalog listed no unit of the index's nodes); the offset at @88 checked
	// against the field's is what guards the layout; a compensation of one and its undo, not seen, are taken as 0-2's
	// are), @64 u32 and @68 u16 the row's auid -- its key, as a page header's object and index ids --, @72 the new page
	// pointer, @80 the old one, @88 u32 the field's offset in the record (33, 27, 39); a compensation the same, its new
	// pointer the one it gives back. Rewritten into the MODIFY_ROW of six bytes it is -- before, after and the key
	// element (0x16, the key, its count and null bitmap) -- so redo, undo by key and a rollback take it as one. Any
	// other unit's is left to the ignored list (measured: none). False for a layout not known.
	bool RootChangeAsModify(LogRecord &r, const RecoveryUnit &u) {
		if (u.table != "sys.sysallocunits") {
			return true;
		}
		static const uint16_t FIELD_OFFSETS[] = {33, 27, 39};
		if (r.fixed_length < 92 || r.length < 92 || u.key.size() != 1 || u.key[0].offset != 4 || u.key[0].length != 8) {
			return false;
		}
		const uint32_t field = U32(r.bytes + 48) % 3;
		if (U32(r.bytes + 48) > 8 || U32(r.bytes + 88) != FIELD_OFFSETS[field]) {
			return false;
		}
		modify_.assign(reinterpret_cast<const char *>(r.bytes), 56);
		modify_.resize(96, '\0');
		auto *b = reinterpret_cast<uint8_t *>(&modify_[0]);
		b[22] = log_op::MODIFY_ROW;
		PutU16(b + 56, FIELD_OFFSETS[field]);
		PutU16(b + 58, 6);
		PutU16(b + 60, 3);	// the row-log contents at the fixed length (60): three elements of 6, 6 and 12 bytes
		PutU16(b + 62, 6);
		PutU16(b + 64, 6);
		PutU16(b + 66, 12);
		std::memcpy(b + 68, r.bytes + 80, 6);  // before, from the first 4-byte boundary past the lengths
		std::memcpy(b + 76, r.bytes + 72, 6);  // after
		b[84] = 0x16;						   // the key: the auid's low 16 bits zero, its object and index ids
		std::memcpy(b + 87, r.bytes + 64, 6);
		PutU16(b + 93, 1);
		r.op = log_op::MODIFY_ROW;
		r.bytes = b;
		r.length = 96;
		r.fixed_length = 60;
		return true;
	}

	// Spec 090 PR 4b / 4c (E26 and its follow-up, the same on 2022 and 2025): the row records of a compressed unit
	// redone and undone, as the matrix of § Rules' *Compressed rowsets* has them, by the operation, the unit's level
	// and the fixed part's byte 61. ROW: an INSERT_ROWS, DELETE_ROWS, MODIFY_ROW or EXPUNGE_ROWS of byte 61 0x00 (its
	// images and ranges on the stored record, which is the ROW form). PAGE: an INSERT_ROWS of 0x00 (a ROW-form image)
	// or 0x10 (a split's moves in PAGE form, decoded against the page's CI: checked where the page is, Apply), a
	// DELETE_ROWS or EXPUNGE_ROWS of 0x00, a MODIFY_COLUMNS of 0x20 and a heap's MODIFY_ROW of 0x20 (ranges on the ROW
	// form). Either: a DELETE_SPLIT (a shorter fixed part, by slot). Every other combination makes the unit
	// unrecoverable (D7): none has been seen.
	static void CheckCdRecord(const LogRecord &r, const RecoveryUnit &u) {
		if (!u.cd) {
			return;
		}
		const char *level = u.paged ? "PAGE" : "ROW";
		auto byte61 = [&]() {
			if (r.fixed_length < 62) {
				throw FormatError(std::string("a row record of a ") + level +
								  "-compressed rowset with a fixed part of " + std::to_string(r.fixed_length) +
								  " bytes, short of its byte 61");
			}
			return r.bytes[61];
		};
		auto refuse = [&](uint8_t b) {
			throw FormatError(std::string("a ") + OpName(r.op) + " of a " + level + "-compressed " +
							  (u.kind == RecoveryUnit::Kind::Heap ? "heap" : "clustered rowset") +
							  " whose byte 61 is " + std::to_string(b) + " (E26 did not see it)");
		};
		switch (r.op) {
		case log_op::INSERT_ROWS: {
			const uint8_t b = byte61();
			if (b != 0 && !(u.paged && b == 0x10 && u.kind == RecoveryUnit::Kind::Clustered)) {
				refuse(b);
			}
			break;
		}
		case log_op::DELETE_ROWS:
		case log_op::EXPUNGE_ROWS: {
			const uint8_t b = byte61();
			if (b != 0) {
				refuse(b);
			}
			break;
		}
		case log_op::MODIFY_ROW: {
			const uint8_t b = byte61();
			// 0x40: a whole record in the place of the whole one -- a delete that leaves its ghost, a row put in a
			// ghost's place --, in ROW form on PAGE (0x60) too (measured on 2022 under accelerated database recovery).
			const bool whole = b == (u.paged ? 0x60 : 0x40) && U16(r.bytes + 56) == 0;
			// On PAGE, a rollback's compensation has 0x00 (measured on 2017 - 2025): what it puts back in ROW form all
			// the same, at the offset of the modify it undoes.
			const bool put_back =
				b == 0 && u.paged && u.kind == RecoveryUnit::Kind::Heap && (r.flags & LogRecord::COMPENSATION);
			if (!whole && !put_back && (u.paged ? b != 0x20 : b != 0)) {
				refuse(b);
			}
			break;
		}
		case log_op::MODIFY_COLUMNS: {
			// On ROW, under accelerated database recovery (2022: byte 61 zero, its ranges as on uncompressed rows).
			const uint8_t b = byte61();
			if (b != (u.paged ? 0x20 : 0)) {
				refuse(b);
			}
			break;
		}
		default:
			break;
		}
	}

	// Spec 090 PR 4c (§ Rules, COMPRESSION_INFO; E26): Compress_Page (kind 1) and Copy_CompressionInfo (3) give the
	// page the CI they carry after the fixed part (u16 1, u16 length, the CI), which becomes its CI and sets its
	// header's 0x80; Reset_PageModCnt (0) changes nothing a reader reads. A heap's page gets one too, when the rows
	// SHRINKFILE moves fill it (kind 1; measured on 2017 - 2025). Another kind or payload is refused.
	static void SetCompressionInfo(RecoveredPage &p, const LogRecord &r, const RecoveryUnit &u) {
		if (!u.paged) {
			throw FormatError("a COMPRESSION_INFO on a page of a rowset that is not PAGE-compressed");
		}
		if (r.fixed_length < 52 || r.length < 52) {
			throw FormatError("a COMPRESSION_INFO with a fixed part of " + std::to_string(r.fixed_length) + " bytes");
		}
		const uint32_t kind = U32(r.bytes + 48);
		if (kind == 0) {
			return;	 // Reset_PageModCnt: the CI's modification count, which no reader decodes by
		}
		if (kind != 1 && kind != 3) {
			throw FormatError("a COMPRESSION_INFO of kind " + std::to_string(kind) + " (E26 saw 0, 1 and 3)");
		}
		const size_t at = r.fixed_length;
		if (r.length < at + 4 || U16(r.bytes + at) != 1) {
			throw FormatError("a COMPRESSION_INFO whose payload does not start with its CI's length");
		}
		const size_t size = U16(r.bytes + at + 2);
		if (r.length < at + 4 + size) {
			throw FormatError("a COMPRESSION_INFO whose CI of " + std::to_string(size) + " bytes runs past it");
		}
		LoneCompressionInfo check;	// read now, so a CI that does not read fails the unit here, not at the render
		check.Read(r.bytes + at + 4, size, "a COMPRESSION_INFO's CI");
		p.ci.assign(reinterpret_cast<const char *>(r.bytes + at + 4), size);
		p.header[2] |= 0x80;
	}

	// A record in PAGE form (a split's move, byte 61 0x10) in the ROW form a PAGE page's state holds, against `ci`.
	static std::string RowForm(const LogElement &element, const PageCompression &ci) {
		CdRecord stored;
		ReadCdBytes(element.data, element.length, "a split's moved record", stored);
		const uint8_t type = (stored.header >> 2) & 7;
		if (type == CD_TYPE_STUB || type == CD_TYPE_GHOST_VERSION) {
			return Bytes(element);	// no values: kept whole, as the render keeps it
		}
		std::vector<uint8_t> out;
		std::vector<std::vector<uint8_t>> scratch;
		CdRecordRowForm(stored, &ci, out, scratch, "a split's moved record");
		return std::string(reinterpret_cast<const char *>(out.data()), out.size());
	}

	// A heap's delete under row versioning logs, after the row, what it leaves in the slot (measured on 2022 under
	// ADR): the deleting transaction's tag alone -- the row stays, a ghost with that tag --, or the record in its
	// place, a version ghost or a moved row's ghost with its back pointer, each with the tag.
	// A LOB fragment's the same. Under READ_COMMITTED_SNAPSHOT or ALLOW_SNAPSHOT_ISOLATION alone the record says that
	// it leaves one (bit 0x04 of its byte 59) and not what (measured on 2017 - 2025): a version ghost here, no row.
	static bool LeavesGhost(std::string &slot, const LogRecord &r, bool cd) {
		const auto els = RowLogElements(r, "a row record of the log tail");
		if (els.size() == 2 && r.fixed_length >= 60 && (r.bytes[59] & 0x04)) {
			slot.assign(1 + VERSION_TAG_SIZE, '\0');
			slot[0] = static_cast<char>(VersionFlag(cd) |
										(cd ? 0x01 | (CD_TYPE_GHOST_VERSION << 2) : RECORD_GHOST_VERSION << 1));
			return true;
		}
		if (els.size() < 3 || els[1].length < VERSION_TAG_SIZE) {
			return false;
		}
		if (els[1].length == VERSION_TAG_SIZE) {
			slot = Ghosted(slot, cd);
			TakeVersionTag(slot, r, cd);
			return true;
		}
		if (!(els[1].data[0] & VersionFlag(cd))) {
			throw FormatError("a delete that leaves a record of a form not known");
		}
		if (els[1].length > MAX_RECORD_BYTES) {
			throw FormatError("a delete that leaves a record longer than a page");
		}
		slot = Bytes(els[1]);
		return true;
	}

	// Redo of one row record over its page (RedoRowRecord): no state of the recovery read or written.
	// A row made a ghost under row versioning takes the deleting transaction's version tag, logged after its image
	// (measured on 2019 - 2025 under ADR: the second element, 14 bytes), in the place of the versions it had.
	static void TakeVersionTag(std::string &ghost, const LogRecord &r, bool cd) {
		const auto els = RowLogElements(r, "a row record of the log tail");
		if (els.size() >= 3 && els[1].length != 0 && els[1].length != VERSION_TAG_SIZE &&
			(static_cast<uint8_t>(ghost[0]) & VersionFlag(cd))) {
			throw FormatError("a delete whose version tag is of a form not known");	 // never taken for a final one
		}
		if (els.size() < 3 || els[1].length != VERSION_TAG_SIZE) {
			// Deleted with no version kept (the cleaner's, 2019: the last row of a page left as its ghost): gone for
			// every reader, so the tag it still has names no transaction any more -- its version may be cleaned away,
			// and another row's put in the place it names. Its size stays, as later records count it.
			if (static_cast<uint8_t>(ghost[0]) & VersionFlag(cd)) {
				const size_t tag = BodyEnd(ghost, cd, IsTextContext(r.context), "a delete");
				std::fill_n(ghost.begin() + static_cast<std::ptrdiff_t>(tag + VERSION_TAG_SIZE - 6), 6, '\0');
			}
			return;
		}
		ghost = WithVersion(ghost, els[1], cd, "a delete", IsTextContext(r.context));
	}

	static void Apply(RecoveredPage &p, const LogRecord &r, const RecoveryUnit &u) {
		CheckCdRecord(r, u);
		// Only the operations that carry row-log elements: what follows a DELETE_SPLIT's fixed part is none (measured
		// on 2025, a catalog page's split in ddl_window), nor is an EXPUNGE_ROWS' or a DELETE_ROWS' needed.
		const bool with_elements = r.op == log_op::FORMAT_PAGE || r.op == log_op::INSERT_ROWS ||
								   r.op == log_op::MODIFY_ROW || r.op == log_op::MODIFY_COLUMNS ||
								   r.op == MODIFY_HEADER || r.op == log_op::REVERT_ROW ||
								   r.op == log_op::STRIP_VERSIONS;
		const auto els = with_elements ? RowLogElements(r, "a row record of the log tail") : std::vector<LogElement>();
		const size_t s = r.slot;
		auto need = [](bool ok, const char *what) {
			if (!ok) {
				throw FormatError(what);
			}
		};
		switch (r.op) {
		case log_op::FORMAT_PAGE: {
			const PagePointer id = p.id;
			if (HoldsImage(els)) {
				// A page logged whole (an INSERT ... WITH (TABLOCK) into a heap, an index built or rebuilt): its image,
				// as of this record (measured on tail_window, 2025: element 0, 8,192 bytes; a page not full, the last
				// of a load, as its head -- header and records -- and its slot array, elements 0 and 1, the free space
				// between them not logged).
				p = RecoveredPage::FromCopy(ImageOf(els), u.cd, u.paged);
				p.id = id;
				p.formatted = true;
			} else {
				// An image of a form not met (a third element, a head whose slot array is not the rest) would lay the
				// page out empty and drop its rows: refused (review of #724). A page laid out empty logs none.
				// Measured on 2019 - 2025 over every fixture: one with no image carries no element.
				need(els.empty(), "a FORMAT_PAGE image of a form not known");
				const uint8_t type = r.context == CONTEXT_TEXT_MIX				? 3
									 : r.context == CONTEXT_TEXT_TREE			? 4
									 : r.context == CONTEXT_UNLINKED_REORG_PAGE ? PAGE_TYPE_UNLINKED_REORG
																				: 1;
				p = RecoveredPage::Formatted(id, r.allocation_unit, type, r.lsn);  // no CI: its 0x80 flag clear
				p.cd = u.cd;
				p.paged = u.paged;
			}
			break;
		}
		case log_op::COMPRESSION_INFO:
			SetCompressionInfo(p, r, u);
			break;
		case MODIFY_HEADER: {
			// D12: the header's bytes at the offset as the record leaves them (its second element; the first is what
			// they were).
			need(r.fixed_length >= MODIFY_HEADER_OFFSET_AT + 2, "a MODIFY_HEADER with no header offset");
			need(els.size() == 2 && els[0].length == els[1].length && els[1].length > 0,
				 "a MODIFY_HEADER whose bytes before and after do not pair");
			const size_t at = U16(r.bytes + MODIFY_HEADER_OFFSET_AT);
			const size_t end = at + els[1].length;
			need(end <= RECOVERED_HEADER_BYTES, "a MODIFY_HEADER past the page header");
			// The page's identity -- its index id (6), its object id (24), its page id (32), its LSN (40) -- is not a
			// field a header change was measured to set: refused by name, never a page made another unit's (review
			// of C2a).
			auto overlaps = [at, end](size_t from, size_t to) { return at < to && from < end; };
			need(!overlaps(6, 8) && !overlaps(24, 28) && !overlaps(32, 50),
				 "a MODIFY_HEADER of the page's identity (its index, object or page id, or its LSN)");
			std::memcpy(p.header.data() + at, els[1].data, els[1].length);
			break;
		}
		case log_op::INSERT_ROWS: {
			// [row..., '', lock]: a split moves many rows in one record.
			const size_t rows = els.size() >= 3 ? els.size() - 2 : std::min<size_t>(els.size(), 1);
			// Spec 090 PR 4c: a split's moves into a page with a CI arrive in PAGE form (byte 61 0x10, E26), decoded
			// against the page's current CI into the ROW form the page's state holds.
			const bool page_form = u.paged && r.fixed_length >= 62 && r.bytes[61] == 0x10;
			LoneCompressionInfo moved_ci;
			if (page_form) {
				need(!p.ci.empty(), "a split's moves in PAGE form (byte 61 0x10) into a page with no CI");
				moved_ci.Read(reinterpret_cast<const uint8_t *>(p.ci.data()), p.ci.size(), "the page's CI");
			}
			for (size_t i = 0; i < rows; i++) {
				const size_t k = s + i;
				need(els[i].length <= MAX_RECORD_BYTES, "a record longer than a page");
				std::string row = page_form ? RowForm(els[i], moved_ci.Info()) : Bytes(els[i]);
				if (r.context == CONTEXT_CLUSTERED) {
					const std::string row_key = u.key.empty() ? std::string() : KeyOf(u, row);
					// A CD record whose key does not decode is refused, not taken for a unit with no key (spec 090
					// PR 4b: CdKeyOf gives no key for a value it cannot read).
					need(!u.cd || u.key.empty() || !row_key.empty(), "an inserted CD row whose key does not read");
					// Re-inserted over its own ghost (a ghosting delete compensated): by the key -- its NULL flags with
					// it, so a NULL of zero bytes is not a ghost of key 0 (#724's fourth review: the page a slot short,
					// every later record of it a slot off), and two NULLs are one key of a unique index whatever bytes
					// they keep --, or, a unit of no key, a compensation whose row is the ghost's (review of #724:
					// inserted beside it, every later record of the page landed a slot off).
					// First by the server's own mark (E27): a row that takes the slot of a ghost of its key -- equal
					// under the key's collation too, a case or a trailing-space variant, whose bytes differ -- is
					// logged so.
					const auto same_key = [&](const std::string &ghost) {
						const std::string ghost_key = KeyOf(u, ghost);
						need(!ghost_key.empty(), "a record that does not hold its key's columns");
						return ghost_key == row_key;
					};
					const bool reuses = rows == 1 && ReusesGhost(r);
					need(!reuses || (k < p.slots.size() && IsGhost(p.slots[k], u.cd)),
						 "an insert into a ghost's slot that holds no ghost");
					const bool own_ghost =
						reuses ||
						(k < p.slots.size() && IsGhost(p.slots[k], u.cd) &&
						 (row_key.empty() ? (r.flags & LogRecord::COMPENSATION) && IsGhostOf(p.slots[k], row, u.cd)
										  : same_key(p.slots[k])));
					if (own_ghost) {
						p.slots[k] = std::move(row);
					} else {
						need(k <= p.slots.size() && p.slots.size() < RECOVERED_MAX_SLOTS,
							 "an insert past the page's slots");
						p.slots.insert(p.slots.begin() + static_cast<std::ptrdiff_t>(k), std::move(row));
					}
				} else {
					need(k < RECOVERED_MAX_SLOTS, "an insert past a page's slot array");
					if (p.slots.size() <= k) {
						p.slots.resize(k + 1);
					}
					p.slots[k] = std::move(row);
				}
			}
			break;
		}
		case log_op::DELETE_ROWS:
			need(s < p.slots.size() && !p.slots[s].empty(), "a delete of an empty slot");
			if ((r.context == CONTEXT_HEAP || IsTextContext(r.context)) && LeavesGhost(p.slots[s], r, u.cd)) {
				break;
			}
			if (r.context == CONTEXT_MARK_AS_GHOST) {
				p.slots[s] = Ghosted(p.slots[s], u.cd);
				TakeVersionTag(p.slots[s], r, u.cd);
			} else if (r.context == CONTEXT_CLUSTERED) {
				p.slots.erase(p.slots.begin() + static_cast<std::ptrdiff_t>(s));
			} else {
				p.slots[s].clear();
			}
			break;
		case log_op::MODIFY_ROW: {
			need(r.fixed_length >= 60 && els.size() >= 2, "a MODIFY_ROW too short");
			// `size` (u16 @58), not the before image's length: a compensation record's is empty (E6§5).
			const uint16_t offset = U16(r.bytes + 56), size = U16(r.bytes + 58);
			need(s < p.slots.size() && !p.slots[s].empty(), "a modify of an empty slot");
			std::string &rec = p.slots[s];
			const uint8_t form = r.fixed_length >= 62 ? r.bytes[61] : 0;
			if (u.cd && (form & 0x40)) {
				need(els[1].length <= MAX_RECORD_BYTES, "a record longer than a page");
				rec = Bytes(els[1]);  // the whole record, in ROW form (CheckCdRecord): a row put in a ghost's place
				break;
			}
			need(static_cast<size_t>(offset) + size <= rec.size(), "a modify past the record");
			// A clustered PAGE row's is of the whole record alone (measured on 2019: a row put back).
			need(!u.paged || u.kind == RecoveryUnit::Kind::Heap || (offset == 0 && size == rec.size()),
				 "a modify of a part of a PAGE-compressed row");
			const size_t tail = FragmentTail(r.context, rec);
			// A record grows by its after image only up to a page (a zero `size` repeated grows it without bound).
			need(rec.size() - size + els[1].length <= MAX_RECORD_BYTES, "a modify past a page's record length");
			rec = rec.substr(0, offset) + Bytes(els[1]) + rec.substr(offset + size);
			if (offset > 2 || offset + els[1].length < 4) {	 // else the image has the fragment's length in it
				FixBlobLength(r.context, rec, tail);
			}
			if (IsTextContext(r.context) && (form & 0x80)) {
				// Its version tag with it, under accelerated database recovery: the one it had (element 4), the new
				// one.
				need(els.size() >= 6 && els[5].length >= VERSION_TAG_SIZE, "a modify without its version tag");
				rec = WithVersion(rec, els[5], false, "a modify", true);
				need(rec.size() <= MAX_RECORD_BYTES, "a modify past a page's record length");
			}
			break;
		}
		case log_op::REVERT_ROW: {
			// The row's committed version, whole; none: the row removed (an aborted insert's).
			need(!els.empty(), "a row put back with no record");
			need(els[0].length <= MAX_RECORD_BYTES, "a record longer than a page");
			// A heap's and a LOB unit's slot numbers are their rows' places (a LOB fragment is pointed at by its slot):
			// none moves. Measured on 2022 for the LOB pages: slots 0, 1, 2 emptied by one record each, in that order.
			const bool places = u.kind != RecoveryUnit::Kind::Clustered;
			if (els[0].length && p.slots.size() <= s && places && s < RECOVERED_MAX_SLOTS) {
				p.slots.resize(s + 1);	// a slot past the page's last one
			}
			need(s < p.slots.size(), "a row put back past the page's slots");
			// A PAGE rowset's in ROW form (byte 61 zero, as an insert's says), which its state is held in (D8).
			need(!u.paged || (r.fixed_length >= 62 && r.bytes[61] == 0), "a row put back in a form not known");
			if (els[0].length) {
				p.slots[s] = Bytes(els[0]);
			} else if (places) {
				p.slots[s].clear();
			} else {
				p.slots.erase(p.slots.begin() + static_cast<std::ptrdiff_t>(s));  // its slot with it (097, 2022)
			}
			break;
		}
		case log_op::STRIP_VERSIONS: {
			// Measured on 2019, 2022 and 2025 over uncompressed, ROW and PAGE rows, delete bitmaps and delta stores:
			// one element, or five, whose first three are bitmaps of slots as they were before the record -- rows whose
			// versions are dropped, ghosts of aborted deletes made rows again, rows of aborted inserts removed with
			// their slots (never met on a heap or a LOB page, where whether the slot's two bytes count is not known).
			need(r.fixed_length >= 56, "a cleanup of versions too short");
			need(els.size() == 1 || els.size() == 5, "a cleanup of versions of a form not known");
			const uint32_t freed = U32(r.bytes + 48), rows = U32(r.bytes + 52);
			uint32_t met = 0;
			size_t bytes = 0;
			size_t slots_freed = 0;
			std::vector<size_t> removed;
			for (size_t e = 0; e < std::min<size_t>(els.size(), 3); e++) {
				for (size_t i = 0; i < els[e].length * size_t(8); i++) {
					if (!((els[e].data[i / 8] >> (i % 8)) & 1)) {
						continue;
					}
					need(i < p.slots.size() && !p.slots[i].empty(), "versions cleaned off an empty slot");
					met++;
					if (e == 2) {
						bytes += p.slots[i].size();
						slots_freed += 2;  // its slot too
						removed.push_back(i);
						continue;
					}
					const bool lob = u.kind == RecoveryUnit::Kind::Lob;
					std::string row = WithoutVersion(p.slots[i], u.cd, "a cleanup of versions", lob);
					bytes += p.slots[i].size() - row.size();
					if (e == 1) {
						need(IsGhost(row, u.cd), "a row made a row again that is no ghost");
						row[0] = static_cast<char>((static_cast<uint8_t>(row[0]) & ~(u.cd ? 0x1c : 0x0e)) |
												   (lob ? RECORD_BLOB_FRAGMENT << 1 : 0));
					}
					p.slots[i] = std::move(row);
				}
			}
			for (size_t k = removed.size(); k-- > 0;) {
				if (u.kind != RecoveryUnit::Kind::Clustered) {
					p.slots[removed[k]].clear();  // its slot number is the row's place (REVERT_ROW): none moves
				} else {
					p.slots.erase(p.slots.begin() + static_cast<std::ptrdiff_t>(removed[k]));
				}
			}
			// The bytes of a PAGE row are of its stored form, which is not held here (D8).
			const bool counted =
				bytes + slots_freed == freed || (u.kind != RecoveryUnit::Kind::Clustered && bytes == freed);
			if (met != rows || (!counted && !(u.paged && !p.ci.empty()))) {
				throw FormatError("a cleanup of versions off " + std::to_string(rows) + " rows, " +
								  std::to_string(freed) + " bytes, that frees " + std::to_string(bytes + slots_freed) +
								  " off " + std::to_string(met));
			}
			break;
		}
		case log_op::MODIFY_COLUMNS: {
			need(els.size() >= 2 && els[1].length % 2 == 0, "a MODIFY_COLUMNS without its ranges");
			const size_t n = els[1].length / 2;
			need(els[0].length >= 4 * n && els.size() >= 6 + 2 * (n ? n - 1 : 0),
				 "a MODIFY_COLUMNS short of its images");
			need(s < p.slots.size() && !p.slots[s].empty(), "a modify of an empty slot");
			std::string rec = p.slots[s];
			for (size_t i = n; i-- > 0;) {	// last range first
				const uint16_t offset = U16(els[0].data + 4 * i);
				const uint16_t length = U16(els[1].data + 2 * i);
				need(static_cast<size_t>(offset) + length <= rec.size(), "a modify past the record");
				need(rec.size() - length + els[5 + 2 * i].length <= MAX_RECORD_BYTES,
					 "a modify past a page's record length");
				rec = rec.substr(0, offset) + Bytes(els[5 + 2 * i]) + rec.substr(offset + length);
			}
			p.slots[s] = std::move(rec);
			break;
		}
		case log_op::DELETE_SPLIT: {
			need(r.fixed_length >= 56, "a DELETE_SPLIT too short");
			const uint16_t rows = U16(r.bytes + 54);
			need(s + rows <= p.slots.size(), "a delete split past the slots");
			p.slots.erase(p.slots.begin() + static_cast<std::ptrdiff_t>(s),
						  p.slots.begin() + static_cast<std::ptrdiff_t>(s + rows));
			break;
		}
		case log_op::EXPUNGE_ROWS:
			need(s < p.slots.size(), "an expunge past the slots");
			if (r.context == CONTEXT_CLUSTERED || r.context == CONTEXT_MARK_AS_GHOST) {
				p.slots.erase(p.slots.begin() + static_cast<std::ptrdiff_t>(s));
			} else {
				p.slots[s].clear();
			}
			break;
		default:
			break;
		}
	}

	// ------------------------------------------------------------------ undo
	// Under accelerated database recovery: whether the record writes its transaction's version tag -- the transaction's
	// six bytes end it --, so the row keeps the version before (measured on 2019, 2022, 2025: every rowset's rows but
	// sysrowsets', sysallocunits' and sysrscols', which are undone as ever: never asked by their bytes, where a small
	// transaction id is a column's value as well).
	static bool WritesVersionTag(const HeldRecord &h) {
		if (h.unit == 3ull << 16 || h.unit == 5ull << 16 || h.unit == 7ull << 16) {
			return false;  // sysrscols, sysrowsets, sysallocunits: fixed units in every database
		}
		uint8_t id[6];
		PutU32(id, static_cast<uint32_t>(h.transaction));
		PutU16(id + 4, static_cast<uint16_t>(h.transaction >> 32));
		const LogRecord r = h.View();
		if (r.op != log_op::INSERT_ROWS && r.op != log_op::DELETE_ROWS && r.op != log_op::MODIFY_ROW &&
			r.op != log_op::MODIFY_COLUMNS) {
			return false;
		}
		try {
			for (const auto &e : RowLogElements(r, "a row record of the log tail")) {
				const uint8_t *end = e.data + e.length;
				for (const uint8_t *at = e.data; (at = std::search(at, end, id, id + sizeof(id))) != end; at++) {
					// The tag's eight bytes before the id: its form's kind is 1, 2 or 3. A modify's image may begin
					// inside the tag.
					const size_t before = static_cast<size_t>(at - e.data);
					if (before < 8) {
						if (r.op == log_op::MODIFY_ROW || r.op == log_op::MODIFY_COLUMNS) {
							return true;
						}
						continue;
					}
					const uint8_t kind = at[-4] & 0x1f;
					if (kind >= 1 && kind <= 3) {
						return true;
					}
				}
			}
		} catch (FormatError &) {
			// Undo names it.
		}
		return false;
	}

	void Undo(const HeldRecord &h) {
		if (h.context == CONTEXT_PFS) {
			UndoPfs(h);
			return;
		}
		if (h.context == CONTEXT_IAM) {
			UndoIam(h);
			return;
		}
		if (state_.unrecoverable.count(h.unit)) {
			return;
		}
		const RecoveryUnit &u = units_.at(h.unit);
		const LogRecord r = h.View();
		try {
			CheckCdRecord(r, u);  // undone only in the forms redo takes (a record the copy holds was not redone)
			if (u.paged && r.op == log_op::INSERT_ROWS && r.fixed_length >= 62 && r.bytes[61] == 0x10) {
				// A split's moves belong to its own system transaction; one under way at LastLSN fails its unit first.
				throw FormatError(
					"a split's moves in PAGE form (byte 61 0x10) to undo, which no tail was seen to need");
			}
			const auto els = RowLogElements(r, "a row record of the log tail");
			if (h.op != MODIFY_HEADER && (h.context == CONTEXT_CLUSTERED || h.context == CONTEXT_MARK_AS_GHOST)) {
				UndoClustered(h, u, els);
			} else {
				bool carried = false;
				RecoveredPage *p = Base(h.file, h.page, &carried, u.cd, u.paged);
				if (!p) {
					return;	 // a heap / LOB record on a page the backup does not carry: nothing of it to undo
				}
				const uint64_t before = p->MemoryBytes();
				UndoPhysical(*p, r, els);
				Grew(*p, before);
			}
			state_.undone++;
		} catch (FileChangedError &) {
			throw;	// a file changed under the read: not this unit's state, and not kept
		} catch (FormatError &e) {
			Fail(h.unit, "undo of the " + OpName(h.op) + " at " + h.lsn.ToDecimal() + " on page " +
							 PagePointer{h.page, h.file}.ToString() + ": " + e.what());
		}
	}

	// A page undo changed: its growth counted (D17).
	// Both ways (review of step 1.5b: a page's shrinking -- a split's delete, an erase -- left in the count made the
	// spill's budget out of reach, every page parked after every record).
	void Grew(const RecoveredPage &p, uint64_t before) {
		const uint64_t after = p.MemoryBytes();
		pages_bytes_ += after;
		pages_bytes_ -= std::min(pages_bytes_, before);
	}

	// An allocation the open transaction made or freed (its PFS byte's before image, element 0): a page its bulk load
	// took is free again, one its TRUNCATE freed is live again (fixtures parallel_open, open_truncated).
	void UndoPfs(const HeldRecord &h) {
		const LogRecord r = h.View();
		try {
			SetPfsBytes(r, h.file, h.page, 0);
			state_.undone++;
		} catch (FormatError &e) {
			FailPfs(r, e);
		}
	}

	// ------------------------------------------------------------------ IAM pages (pass 1)
	// An IAM page's bits set or cleared by the tail (an extent taken or freed: a TRUNCATE, a REBUILD's old unit, a
	// bulk load), redone over the page's copy when the copy is older, so the chain lists the extents RESTORE's does --
	// and undone for a transaction open at LastLSN (an open TRUNCATE's extents back on its unit). An IAM page the tail
	// laid out is made from its FORMAT_PAGE (NoteLaidOutIam).
	void RedoIam(const LogRecord &r) {
		const uint64_t key = RecoveredState::PageKey(r.file, r.page);
		try {
			if (state_.laid_out_iam.count(key)) {
				return;	 // not made (NoteLaidOutIam): the chain stops before it
			}
			RecoveredPage *p = nullptr;
			auto it = state_.pages.find(key);
			if (it != state_.pages.end()) {
				p = &it->second;
			} else {
				Page copy;
				// Whatever its allocation as copied: an IAM page a TRUNCATE frees is given back by its rollback.
				if (CopyOf(r.file, r.page, copy, true) != PageState::Present || !Less(copy.header.lsn, r.lsn)) {
					return;	 // no page to change, or already in the copy
				}
				// Parsed before it is kept: a copy that does not parse leaves no empty page served in its place
				// (review of #738).
				RecoveredPage parsed = RecoveredPage::FromCopy(copy);
				if (parsed.header[1] != 10) {
					throw FormatError("a SET_BITS in the IAM context on a page that is not an IAM page (type " +
									  std::to_string(parsed.header[1]) + ")");	// never kept (review of #738)
				}
				p = &state_.pages[key];
				*p = std::move(parsed);
				pages_bytes_ += p->MemoryBytes();
			}
			if (!Less(p->lsn, r.lsn)) {
				return;
			}
			ChangeIam(*p, r, false);
			p->lsn = r.lsn;
			state_.redone++;
		} catch (FormatError &e) {
			FailIam(r, e);
			if (!state_.pages.count(key)) {
				NoteCopyRead(key);	// its copy refused, no state made
			}
		}
	}

	// Spec 090 C2b (review of #820): a page whose copy decided something with no state of it kept -- a unit given up on
	// a copy that does not read or an IAM record's page that is not one, a record passed over on a copy of another
	// unit or a MODIFY_HEADER's copy that does not read, a split's moves read against the copy's CI. A redo stage
	// holding one is not resumed from when a later log backup carries the page (Load): the whole path's run, over that
	// copy, may decide otherwise.
	void NoteCopyRead(uint64_t key) {
		NoteRead(copies_read_, key);
	}
	void NoteRead(std::unordered_set<uint64_t> &set, uint64_t key) {
		if (set.insert(key).second) {
			moved_bytes_ += 32;
		}
	}

	void UndoIam(const HeldRecord &h) {
		const LogRecord r = h.View();
		try {
			const uint64_t key = RecoveredState::PageKey(h.file, h.page);
			if (state_.laid_out_iam.count(key)) {
				return;
			}
			RecoveredPage *p = nullptr;
			auto it = state_.pages.find(key);
			if (it != state_.pages.end()) {
				p = &it->second;
			} else {
				// Whatever its allocation as copied: an open TRUNCATE frees the IAM page whose bits it undoes.
				Page copy;
				if (CopyOf(h.file, h.page, copy, true) != PageState::Present) {
					return;	 // no page to change
				}
				RecoveredPage parsed = RecoveredPage::FromCopy(copy);
				if (parsed.header[1] != 10) {
					throw FormatError("a SET_BITS in the IAM context on a page that is not an IAM page (type " +
									  std::to_string(parsed.header[1]) + ")");
				}
				p = &state_.pages[key];
				*p = std::move(parsed);
				pages_bytes_ += p->MemoryBytes();
			}
			ChangeIam(*p, r, true);
			state_.undone++;
		} catch (FormatError &e) {
			FailIam(r, e);
		}
	}

	// An IAM page's FORMAT_PAGE: laid out after its copy (or with none), the copy is an earlier use's page; one the
	// copy holds already is redone over as any other. The page is made from the record, listing nothing yet: what it
	// lists is set by the records after it -- its bits, the single pages a chain's new first page is given, the rows of
	// a page SHRINKFILE moves, written whole --, pages the tail does not touch among them, which a chain that ended
	// before the page would lose with no error. One whose record does not say what it maps is Pending (laid_out_iam).
	void NoteLaidOutIam(const LogRecord &r) {
		const uint64_t key = RecoveredState::PageKey(r.file, r.page);
		Page copy;
		if (CopyOf(r.file, r.page, copy, true) == PageState::Present && !Less(copy.header.lsn, r.lsn)) {
			return;
		}
		auto it = state_.pages.find(key);
		if (it != state_.pages.end()) {	 // an earlier use's (a page freed and taken again)
			pages_bytes_ -= std::min<uint64_t>(pages_bytes_, it->second.MemoryBytes());
			state_.pages.erase(it);
		}
		const uint8_t *start = r.bytes + FORMAT_IAM_START_AT;
		if (!r.has_allocation_unit || r.fixed_length < FORMAT_IAM_BYTES || r.length < FORMAT_IAM_BYTES ||
			U16(start + 4) == 0 || U32(start) % IAM_INTERVAL_PAGES != 0) {
			state_.laid_out_iam.insert(key);
			return;
		}
		state_.laid_out_iam.erase(key);
		RecoveredPage p = RecoveredPage::Formatted(PagePointer{r.page, r.file}, r.allocation_unit, 10, r.lsn);
		std::memcpy(p.header.data() + HEADER_LINKS_AT, r.bytes + FORMAT_IAM_PREV_AT, PAGE_ID_BYTES);
		std::string row(IAM_HEADER_ROW_BYTES, '\0');
		row[2] = static_cast<char>(IAM_HEADER_ROW_BYTES);
		row.replace(4, 4, reinterpret_cast<const char *>(r.bytes) + FORMAT_IAM_SEQUENCE_AT, 4);
		row.replace(40, PAGE_ID_BYTES, reinterpret_cast<const char *>(start), PAGE_ID_BYTES);
		std::string bitmap(IAM_BITMAP_ROW_BYTES, '\0');
		bitmap[2] = static_cast<char>(IAM_BITMAP_ROW_BYTES & 0xff);
		bitmap[3] = static_cast<char>(IAM_BITMAP_ROW_BYTES >> 8);
		p.slots = {std::move(row), std::move(bitmap)};
		pages_bytes_ += p.MemoryBytes();
		state_.pages[key] = std::move(p);
		state_.redone++;
	}

	// What an IAM page's records change of it: the extents' bits, its header (links), the single pages of its header
	// row. A row written whole is a page SHRINKFILE moves, under way at LastLSN: not undone, for no page links to it
	// then.
	static bool ChangesIamPage(const LogRecord &r) {
		return r.op == log_op::SET_BITS || r.op == MODIFY_HEADER ||
			   (r.op == log_op::MODIFY_ROW && r.fixed_length >= 60 && U16(r.bytes + 56) != 0);
	}

	// Such a change on the page, or `undo` it from its images.
	static void ChangeIam(RecoveredPage &p, const LogRecord &r, bool undo) {
		if (r.op == log_op::SET_BITS) {
			SetIamBits(p, r, undo);
			return;
		}
		if (p.header[1] != 10) {
			throw FormatError("a change in the IAM context on a page that is not an IAM page (type " +
							  std::to_string(p.header[1]) + ")");
		}
		const auto els = RowLogElements(r, "an IAM page's change");
		if (els.size() < 2 || r.fixed_length < 60) {
			throw FormatError("an IAM page's change without its images");
		}
		const LogElement &to = els[undo ? 0 : 1];
		const size_t at = U16(r.bytes + 56);
		const size_t end = at + to.length;
		if (r.op == MODIFY_HEADER) {
			// The links of its chain; no other field of the header says what the page lists.
			if (at < HEADER_LINKS_END && end > HEADER_LINKS_AT) {
				if (at < HEADER_LINKS_AT || end > HEADER_LINKS_END) {
					throw FormatError("a change of an IAM page's links and more");
				}
				std::memcpy(p.header.data() + at, to.data, to.length);
			}
			return;
		}
		if (r.slot >= p.slots.size() || to.length != U16(r.bytes + 58) || end > p.slots[r.slot].size()) {
			throw FormatError("a change of an IAM page's row that does not fit it");
		}
		p.slots[r.slot].replace(at, to.length, reinterpret_cast<const char *>(to.data), to.length);
	}

	// The bits of a SET_BITS (SET_BITS_FIXED's layout) on its record; `undo` sets them to the other value.
	static void SetIamBits(RecoveredPage &p, const LogRecord &r, bool undo) {
		// An IAM page's bitmap record (slot 1, measured on every SET_BITS of 2017-2025's tails), never another page's
		// record (review of #738: the PFS path checks its page too).
		if (p.header[1] != 10 || r.slot != 1) {
			throw FormatError(
				"a SET_BITS in the IAM context on " +
				std::string(p.header[1] != 10 ? "a page that is not an IAM page" : "a slot that is not the bitmap's") +
				" (type " + std::to_string(p.header[1]) + ", slot " + std::to_string(r.slot) + ")");
		}
		if (r.fixed_length < SET_BITS_FIXED || r.slot >= p.slots.size() || p.slots[r.slot].empty()) {
			throw FormatError("a SET_BITS on no record of its IAM page");
		}
		const uint32_t first = U16(r.bytes + 48), count = U16(r.bytes + 50);
		const bool value = (U16(r.bytes + 52) != 0) != undo;
		std::string &rec = p.slots[r.slot];
		if ((static_cast<size_t>(first) + count + 7) / 8 > rec.size()) {
			throw FormatError("a SET_BITS past its record");
		}
		for (uint32_t b = first; b < first + count; b++) {
			const char bit = static_cast<char>(1 << (b % 8));
			rec[b / 8] = value ? static_cast<char>(rec[b / 8] | bit) : static_cast<char>(rec[b / 8] & ~bit);
		}
	}

	// An IAM record that cannot be applied: its unit's pages are not known, so its table is not recovered.
	void FailIam(const LogRecord &r, const FormatError &e) {
		if (r.has_allocation_unit) {
			Fail(r.allocation_unit, "the IAM record at " + r.lsn.ToDecimal() + " on page " +
										PagePointer{r.page, r.file}.ToString() + ": " + e.what());
		}
	}

	// Undo of one heap / LOB record over its page from its images (UndoRowRecord): no state of the recovery read.
	static void UndoPhysical(RecoveredPage &p, const LogRecord &r, const std::vector<LogElement> &els) {
		const size_t s = r.slot;
		switch (r.op) {
		case log_op::INSERT_ROWS: {
			const size_t rows = els.size() >= 3 ? els.size() - 2 : std::min<size_t>(els.size(), 1);
			for (size_t i = 0; i < rows && s + i < p.slots.size(); i++) {
				p.slots[s + i].clear();
			}
			break;
		}
		case log_op::DELETE_ROWS:
			if (els.empty() || els[0].length > MAX_RECORD_BYTES) {
				throw FormatError("a delete without its before image");
			}
			if (s >= RECOVERED_MAX_SLOTS) {
				throw FormatError("a delete past a page's slot array");
			}
			if (p.slots.size() <= s) {
				p.slots.resize(s + 1);
			}
			p.slots[s] = Bytes(els[0]);
			break;
		case log_op::MODIFY_ROW: {
			if (els.size() < 2 || r.fixed_length < 60 || s >= p.slots.size() || p.slots[s].empty()) {
				throw FormatError("a modify to undo on an empty slot");
			}
			const uint16_t offset = U16(r.bytes + 56);
			std::string &rec = p.slots[s];
			if (static_cast<size_t>(offset) + els[1].length > rec.size()) {
				throw FormatError("an undo past the record");
			}
			if (rec.size() - els[1].length + els[0].length > MAX_RECORD_BYTES) {
				throw FormatError("an undo past a page's record length");
			}
			rec = rec.substr(0, offset) + Bytes(els[0]) + rec.substr(offset + els[1].length);
			FixBlobLength(r.context, rec);
			break;
		}
		case log_op::MODIFY_COLUMNS:
			if (s >= p.slots.size() || p.slots[s].empty()) {
				throw FormatError("a modify to undo on an empty slot");
			}
			p.slots[s] = RevertColumns(p.slots[s], els);
			break;
		case MODIFY_HEADER:	 // of the page's type (ChangesPageType)
			if (els.size() != 2 || els[0].length != 1) {
				throw FormatError("a page's type to undo without its before image");
			}
			p.header[1] = els[0].data[0];
			break;
		default:
			break;
		}
	}

	static std::string RevertColumns(std::string rec, const std::vector<LogElement> &els) {
		if (els.size() < 2 || els[1].length % 2 != 0) {
			throw FormatError("a MODIFY_COLUMNS without its ranges");
		}
		const size_t n = els[1].length / 2;
		if (els[0].length < 4 * n || els.size() < 6 + 2 * (n ? n - 1 : 0)) {
			throw FormatError("a MODIFY_COLUMNS short of its images");
		}
		for (size_t i = n; i-- > 0;) {
			const uint16_t offset = U16(els[0].data + 4 * i + 2);
			const LogElement &before = els[4 + 2 * i], &after = els[5 + 2 * i];
			if (static_cast<size_t>(offset) + after.length > rec.size()) {
				throw FormatError("an undo past the record");
			}
			if (rec.size() - after.length + before.length > MAX_RECORD_BYTES) {
				throw FormatError("an undo past a page's record length");
			}
			rec = rec.substr(0, offset) + Bytes(before) + rec.substr(offset + after.length);
		}
		return rec;
	}

	// The page and slot of the row of `key` (a ghost when `ghost`): the logged page first, then -- only when it is not
	// there -- the pages a split moved the key to since (moved_, newest first). Only a split moves a row off its page
	// (200 rows on E6's F), and the tail logs every split's move, so the unit's other pages need no search (owner
	// 2026-12-06: no index of the whole table).
	bool Find(uint64_t unit, const RecoveryUnit &u, uint64_t hint, const std::string &key, bool ghost,
			  RecoveredPage *&page, size_t &slot) {
		if (FindOn(unit, u, hint, key, ghost, page, slot)) {
			return true;
		}
		auto m = moved_.find(unit);
		if (m == moved_.end()) {
			return false;
		}
		auto it = m->second.find(key);
		if (it == m->second.end()) {
			return false;
		}
		for (auto k = it->second.rbegin(); k != it->second.rend(); ++k) {
			if (k->page != hint && FindOn(unit, u, k->page, key, ghost, page, slot)) {
				return true;
			}
		}
		return false;
	}

	// Spec 090 PR 4c: the CI a split's moves into a page of a PAGE unit (INSERT_ROWS of byte 61 0x10) are encoded
	// against, from the record that gives the page its CI to the moves after it: what NoteMoves decodes their keys by.
	// Measured on 2019 and 2025 (page_window): a split lays its new page out, gives it the old page's CI -- a
	// Copy_CompressionInfo, kind 3, of no transaction -- and moves the rows into it as the very next record; a
	// Compress_Page (kind 1) is followed by an ordinary record, never a move. So a page's CI is kept only from a
	// Copy_CompressionInfo, or from the image of a split's FORMAT_PAGE that carries one (as redo takes it: review of
	// #797), replaced by a later COMPRESSION_INFO of the page, until the page's first other record that changes it --
	// anything redone but a move in PAGE form --, and only where NoteMoves notes moves: a keyed clustered unit a
	// transaction not ended changed (held_units_). Bounded by the splits whose new page the tail changes no further,
	// never by the pages it compresses or lays out from images (review of #797: a load into a PAGE table held one CI a
	// page, on the heap, by-page path or not). Counted in moved_bytes_.
	void NoteTailCi(const LogRecord &r) {
		if (!r.has_page || !IsRedone(r.op)) {
			return;
		}
		const uint64_t key = RecoveredState::PageKey(r.file, r.page);
		if (r.op == log_op::INSERT_ROWS && r.fixed_length >= 62 && r.bytes[61] == 0x10) {
			return;	 // a move: the page's CI kept for the moves after it
		}
		auto kept = tail_ci_.find(key);
		if (kept != tail_ci_.end() && r.op != log_op::COMPRESSION_INFO) {
			moved_bytes_ -= TAIL_CI_ENTRY_BYTES + kept->second.ci.size();
			tail_ci_.erase(kept);
			kept = tail_ci_.end();
		}
		const bool has_kept = kept != tail_ci_.end();
		if (!r.has_allocation_unit || !held_units_.count(r.allocation_unit)) {
			return;
		}
		auto u = units_.find(r.allocation_unit);
		if (u == units_.end() || !u->second.paged || u->second.kind != RecoveryUnit::Kind::Clustered ||
			u->second.key.empty()) {
			return;
		}
		std::string ci;
		bool keeps_alone = true;  // a Compress_Page only updates an entry kept (TailCi::since)
		if (r.op == log_op::FORMAT_PAGE) {
			if (!IsSplitTransaction(r.transaction)) {
				return;	 // a load's or a rebuild's page: no split's move follows it
			}
			try {
				const auto els = RowLogElements(r, "a FORMAT_PAGE of the log tail");
				if (!HoldsImage(els) || !(ReadPageHeader(els[0].data).type_flags & 0x80) || !CiOf(ImageOf(els), ci)) {
					return;	 // laid out with no CI
				}
			} catch (FormatError &) {
				return;	 // redo names it
			}
		} else if (r.op == log_op::COMPRESSION_INFO && r.fixed_length >= 52 && r.length >= r.fixed_length + 4) {
			const uint32_t kind = U32(r.bytes + 48);
			const size_t size = U16(r.bytes + r.fixed_length + 2);
			if ((kind != 3 && (kind != 1 || !has_kept)) || r.length < r.fixed_length + 4 + size) {
				return;	 // no move follows a Compress_Page of a page with none kept; another kind, redo names it
			}
			ci.assign(reinterpret_cast<const char *>(r.bytes + r.fixed_length + 4), size);
			keeps_alone = kind == 3;
		} else {
			return;
		}
		TailCi &entry = tail_ci_[key];
		moved_bytes_ -= entry.ci.size();
		moved_bytes_ += (has_kept ? 0 : TAIL_CI_ENTRY_BYTES) + ci.size();
		entry.ci = std::move(ci);
		entry.unit = r.allocation_unit;
		if (keeps_alone) {
			entry.since = r.lsn;
		}
	}

	// A split's INSERT_ROWS on a planned clustered unit: the keys of the rows it moves, and the page they move to.
	void NoteMoves(const LogRecord &r) {
		auto u = units_.find(r.allocation_unit);
		if (u == units_.end() || u->second.kind != RecoveryUnit::Kind::Clustered || u->second.key.empty()) {
			return;
		}
		std::vector<LogElement> els;
		try {
			els = RowLogElements(r, "a split's INSERT_ROWS");
		} catch (FormatError &) {
			return;	 // redo names it (Fail)
		}
		const uint64_t to = RecoveredState::PageKey(r.file, r.page);
		// Spec 090 PR 4c: a PAGE unit's moves in PAGE form (byte 61 0x10) read in their ROW form against the CI the
		// tail gave the page before them (a Copy_CompressionInfo, E26), or the copy's: a key column's prefix or symbol
		// is not its value. With neither the key is not noted, as for a record whose key does not read.
		LoneCompressionInfo moved_ci;
		bool page_form = u->second.paged && r.fixed_length >= 62 && r.bytes[61] == 0x10;
		if (page_form) {
			try {
				auto kept = tail_ci_.find(to);
				Page copy;
				std::string copied;
				const std::string *ci = kept != tail_ci_.end() ? &kept->second.ci : nullptr;
				if (!ci) {
					NoteCopyRead(to);  // the copy's CI reads the keys (review of #820)
					if (CopyOf(r.file, r.page, copy) == PageState::Present && CiOf(copy, copied)) {
						ci = &copied;
					}
				}
				if (!ci) {
					return;
				}
				moved_ci.Read(reinterpret_cast<const uint8_t *>(ci->data()), ci->size(), "a page's CI");
			} catch (FormatError &) {
				return;	 // redo names it
			}
		}
		const size_t rows = els.size() >= 3 ? els.size() - 2 : std::min<size_t>(els.size(), 1);
		auto &keys = moved_[r.allocation_unit];
		for (size_t i = 0; i < rows; i++) {
			std::string row;
			try {
				row = page_form ? RowForm(els[i], moved_ci.Info()) : Bytes(els[i]);
			} catch (FormatError &) {
				continue;  // redo names it
			}
			const std::string key = KeyOf(u->second, row);
			if (key.empty()) {
				continue;
			}
			auto &pages = keys[key];
			if (pages.empty()) {
				moved_bytes_ += 96 + (key.size() > 15 ? key.size() : 0);  // the node, the key, the first entry
			}
			if (pages.empty() || pages.back().page != to) {
				MovedTo m;
				m.page = to;
				pages.push_back(m);
				moved_bytes_ += sizeof(MovedTo);
			}
			pages.back().at = r.lsn;  // the latest move there (a stage loaded later keeps it from that LSN on)
		}
	}

	bool FindOn(uint64_t unit, const RecoveryUnit &u, uint64_t k, const std::string &key, bool ghost,
				RecoveredPage *&page, size_t &slot) {
		RecoveredPage *p = BaseOf(k, unit);
		if (!p) {
			return false;  // another unit's page holds none of this unit's rows (review of #724)
		}
		for (size_t i = 0; i < p->slots.size(); i++) {
			const std::string &rec = p->slots[i];
			if (!rec.empty() && IsGhost(rec, u.cd) == ghost && KeyOf(u, rec) == key) {
				page = p;
				slot = i;
				return true;
			}
		}
		return false;
	}

	// Whether page `key` under recovery is unit `unit`'s: its own allocation unit, and the tail laid it out for no
	// other since (state_.owner: the last FORMAT_PAGE's).
	bool IsUnits(const RecoveredPage &p, uint64_t key, uint64_t unit) const {
		auto o = state_.owner.find(key);
		const uint8_t type = p.header[1];  // a row's page: data, TEXT_MIX, TEXT_TREE -- not the unit's IAM page, whose
										   // state pass 1 keeps under the same unit (RedoIam; review of PR 2)
		return (type == 1 || type == 3 || type == 4) && p.allocation_unit == unit &&
			   (o == state_.owner.end() || o->second == unit) &&
			   !state_.rowless.count(key);	// laid out again for no rows (an interior page): none of its rows
	}

	// Page `key` under recovery when it is unit `unit`'s (IsUnits), its copy taken into the state only then -- so undo
	// never brings another unit's copy into the recovered pages (review of #724); null otherwise.
	RecoveredPage *BaseOf(uint64_t key, uint64_t unit) {
		auto o = state_.owner.find(key);
		if ((o != state_.owner.end() && o->second != unit) || state_.rowless.count(key)) {
			return nullptr;
		}
		if (RecoveredPage *held = Resident(key)) {
			return IsUnits(*held, key, unit) ? held : nullptr;
		}
		Page copy;
		if (CopyOf(static_cast<uint16_t>(key >> 32), static_cast<uint32_t>(key), copy) != PageState::Present ||
			copy.header.AllocationUnit() != unit) {
			return nullptr;
		}
		bool carried = false;
		auto u = units_.find(unit);
		return Base(static_cast<uint16_t>(key >> 32), static_cast<uint32_t>(key), &carried,
					u != units_.end() && u->second.cd, u != units_.end() && u->second.paged);
	}

	// The key of a row undo looks for: refused when the record is shorter than the key (a damaged tail), so no key is
	// compared or matched short (review: CompareKeys read past a short one).
	static std::string FullKey(const RecoveryUnit &u, const std::string &record, const char *what) {
		std::string key = KeyOf(u, record);
		if (key.empty()) {
			throw FormatError(std::string(what) + " does not hold its key");
		}
		return key;
	}

	void UndoClustered(const HeldRecord &h, const RecoveryUnit &u, const std::vector<LogElement> &els) {
		if (u.key.empty()) {
			throw FormatError("a clustered key undo does not read (its layout gives a key column no place)");
		}
		const uint64_t hint = RecoveredState::PageKey(h.file, h.page);
		RecoveredPage *p = nullptr;
		size_t slot = 0;
		switch (h.op) {
		case log_op::INSERT_ROWS: {
			const size_t rows = els.size() >= 3 ? els.size() - 2 : std::min<size_t>(els.size(), 1);
			for (size_t i = 0; i < rows; i++) {
				const std::string key = FullKey(u, Bytes(els[i]), "the inserted row");
				if (!Find(h.unit, u, hint, key, false, p, slot)) {
					throw FormatError("the inserted row is on no page of its unit");
				}
				// A ghost, as the server's compensation (a DELETE_ROWS marking it) leaves it: a delete of its key
				// undone after it then finds its ghost there -- a string key's too, which is never re-inserted by order
				// -- whether or not the insert carried the ghost-slot mark (review of #773: a version that logs no
				// mark, 2017's unmeasured, would have lost the ghost). A ghost is no row: the rows read are the same.
				const uint64_t was = p->MemoryBytes();
				p->slots[slot] = Ghosted(p->slots[slot], u.cd);
				Grew(*p, was);
			}
			break;
		}
		case log_op::DELETE_ROWS: {
			if (els.empty() || els[0].length > MAX_RECORD_BYTES) {
				throw FormatError("a delete without its before image");
			}
			const std::string before = Bytes(els[0]);
			const std::string key = FullKey(u, before, "the deleted row");
			if (Find(h.unit, u, hint, key, true, p, slot)) {
				const uint64_t was = p->MemoryBytes();
				p->slots[slot] = before;
				Grew(*p, was);
				break;
			}
			// The ghost is gone (expunged, or the delete did not ghost): re-inserted on the logged page in key order.
			p = BaseOf(hint, h.unit);
			if (!p) {
				throw FormatError("the deleted row's page is not in the backup, or is another unit's now");
			}
			if (p->slots.size() >= RECOVERED_MAX_SLOTS) {
				throw FormatError("the deleted row's page has no slot left");
			}
			// In the index's order (E27): a key column of a string type undo does not order refuses it by name.
			size_t at = 0;
			for (const auto &rec : p->slots) {
				const std::string k = rec.empty() ? std::string() : KeyOf(u, rec);
				if (!k.empty() && CompareRecoveryKeys(u, k, key) < 0) {
					at++;
				}
			}
			const uint64_t was = p->MemoryBytes();
			p->slots.insert(p->slots.begin() + static_cast<std::ptrdiff_t>(at), before);
			Grew(*p, was);
			MovedTo m;	// where a later find of the key looks after its logged page
			m.page = hint;
			m.at = h.lsn;
			moved_[h.unit][key].push_back(m);
			break;
		}
		case log_op::MODIFY_ROW:
		case log_op::MODIFY_COLUMNS: {
			if (els.size() < 3) {
				throw FormatError("a modify without its key element");
			}
			const std::string key = IndexKey(u, els[2]);
			if (key.empty() || !Find(h.unit, u, hint, key, false, p, slot)) {
				throw FormatError("the modified row is on no page of its unit");
			}
			std::string &rec = p->slots[slot];
			if (h.op == log_op::MODIFY_ROW) {
				const LogRecord r = h.View();
				if (r.fixed_length < 60 || els.size() < 2) {
					throw FormatError("a MODIFY_ROW too short");
				}
				const uint16_t offset = U16(r.bytes + 56);
				if (static_cast<size_t>(offset) + els[1].length > rec.size()) {
					throw FormatError("an undo past the record");
				}
				if (rec.size() - els[1].length + els[0].length > MAX_RECORD_BYTES) {
					throw FormatError("an undo past a page's record length");
				}
				const uint64_t before = p->MemoryBytes();
				rec = rec.substr(0, offset) + Bytes(els[0]) + rec.substr(offset + els[1].length);
				Grew(*p, before);
			} else {
				const uint64_t before = p->MemoryBytes();
				rec = RevertColumns(rec, els);
				Grew(*p, before);
			}
			break;
		}
		default:
			break;
		}
	}

	const PageFetch &fetch_;
	const std::map<uint64_t, RecoveryUnit> &units_;
	const std::map<uint64_t, DefiningUnit> &defining_;
	const std::map<uint64_t, std::string> &guarded_;
	const bool allocation_;
	//! Spec 090 (row counts): pass 1's sysrowsets unit and its rows' offsets (RecoveryPlan); the rows' pass's bases
	//! (pass 1's RecoveredState::row_count_base).
	const uint64_t row_counts_unit_;
	const uint16_t rowset_id_at_;
	const uint16_t row_count_at_;
	const std::unordered_map<uint64_t, Lsn> *row_count_base_;
	std::unordered_multimap<uint64_t, uint64_t> by_rowset_;
	std::unordered_multimap<int32_t, uint64_t> by_object_;
	//! The transactions whose catalog changes NoteDefining judged (keyed, or counters only), for their compensation
	//! records; the page splits' system transactions.
	std::unordered_set<uint64_t> judged_;
	std::unordered_set<uint64_t> splits_;
	//! The rows' pass with no log map: the open transactions whose inserts move rows (IsRowMoveBegin).
	std::unordered_set<uint64_t> row_moves_;
	const std::function<void(uint64_t)> &grow_;
	const LogMap *map_;
	const std::unordered_map<uint64_t, bool> *seed_allocated_;
	RecoveredState state_;
	std::unordered_set<uint64_t> begun_;
	//! The open transactions' DELETE_SPLITs (unit -> LSN), which undo cannot reverse; the changes of transactions with
	//! no BEGIN in the tail (unit -> LSN), until their end.
	std::unordered_map<uint64_t, std::map<uint64_t, Lsn>> unundoable_;
	std::unordered_map<uint64_t, std::map<uint64_t, Lsn>> unbegun_;
	//! A SplitPage transaction's inserts into a defining unit, until its DELETE_SPLIT shows them a split's move.
	std::unordered_map<uint64_t, std::vector<HeldRecord>> split_moves_;
	// (page, unit): every unit that changed the page with no base, each judged (review of step 1.5b: the first unit
	// alone let another escape its verdict, and redo by page meets a page's records in another order across units).
	std::set<std::pair<uint64_t, uint64_t>> unbased_;
	std::string modify_;  // the record RootChangeAsModify or NoteRowCountSet rewrote, while it is visited
	//! Spec 090 (row counts): pass 1's HOBT_DELTA rows as read (FinishLoggedRows sums them).
	struct LoggedRows {
		uint64_t rowset;
		Lsn lsn;
		uint64_t transaction;
		int64_t rows;
	};
	std::vector<LoggedRows> logged_rows_;
	//! Spec 090 (row counts, review of #827): a rowset's base set by a transaction open at LastLSN where it was read,
	//! decided at each LastLSN (FinishLoggedRows) and kept in a redo stage for the versions built over it.
	struct PendingBase {
		uint64_t rowset;
		Lsn lsn;
		uint64_t transaction;
		Lsn previous;	  //!< its transaction's record before it
		Lsn rolled_back;  //!< the rollback's record that undid it, zero for none
	};
	std::vector<PendingBase> pending_bases_;
	//! The same of transactions that ended by LastLSN, whose rollback may still give the count back (this run's only).
	std::vector<PendingBase> ended_bases_;
	std::unordered_map<uint64_t, std::vector<HeldRecord>> held_;
	std::unordered_set<uint64_t> held_units_;  // the units an open transaction's record was held for (NoteMoves)
	//! Where the tail's splits moved each planned clustered unit's rows (unit -> key -> pages, in LSN order): what undo
	//! looks a row up in when it is not on its logged page (Find). Each with the LSN of its move (spec 090 C2b: a redo
	//! stage loaded at a later end keeps the moves the whole path's run notes, Load).
	struct MovedTo {
		uint64_t page = 0;
		Lsn at;
	};
	std::unordered_map<uint64_t, std::unordered_map<std::string, std::vector<MovedTo>>> moved_;
	uint64_t pages_bytes_ = 0;
	uint64_t formatted_entries_ = 0;
	size_t allocated_at_grow_ = 0;
	uint64_t held_bytes_ = 0;
	uint64_t moved_bytes_ = 0;
	//! Step 1.5b: where the records are deferred by page and the pages handed; the pages handed, by unit and as a set;
	//! the entry being built and the page being rendered; the bucket read now.
	PageSpill *spill_ = nullptr;
	//! RecoveryContext::read_ahead, and, with it, the pages each bucket's records name (their number in all).
	std::function<void(std::vector<PagePointer> &&)> read_ahead_;
	std::vector<std::unordered_set<uint64_t>> bucket_pages_;
	uint64_t bucket_pages_count_ = 0;
	//! Where each unit given up while the records were read, or while they were redone by page, was given up (the LSN
	//! of the record then): redo by page stops there, as the heap's did (Skipped).
	std::unordered_map<uint64_t, Lsn> failed_from_;
	Lsn failing_now_;
	const Lsn *failing_from_ = nullptr;
	std::unordered_map<uint64_t, std::vector<uint64_t>> emitted_;
	//! Pages that did not fit when handed (key, unit, page): named at the end.
	std::vector<std::pair<uint64_t, std::pair<uint64_t, PagePointer>>> render_failures_;
	std::unordered_map<uint64_t, std::string> render_failure_why_;	// a page's record that did not encode, by page
	// Spec 090 PR 4c: the CI a split's moves in PAGE form (0x10) into a page are encoded against, kept from the record
	// that gives it to the page's next other change (NoteTailCi), so NoteMoves notes their keys in ROW form. Counted in
	// moved_bytes_, TAIL_CI_ENTRY_BYTES and the CI's an entry.
	static constexpr uint64_t TAIL_CI_ENTRY_BYTES = 64;
	//! A page's kept CI, the unit of the record that gave it and its LSN (spec 090 C2b, as moved_'s).
	struct TailCi {
		std::string ci;
		uint64_t unit = 0;
		//! The last record that kept it on its own -- a split's FORMAT_PAGE with a CI, a Copy_CompressionInfo (kind
		//! 3) --, not a Compress_Page (kind 1), which only updates an entry kept: the whole path's run, whose held
		//! units may start later, has it exactly when this is at or after its unit's first held record (Load's trim;
		//! review of #820).
		Lsn since;
	};
	std::unordered_map<uint64_t, TailCi> tail_ci_;
	//! The pages whose copy the run decided from with no state of them made (NoteCopyRead); the PFS and GAM intervals
	//! liveness was read from (CopyOf), by (file << 32) | interval.
	std::unordered_set<uint64_t> copies_read_;
	std::unordered_set<uint64_t> pfs_read_;
	std::unordered_set<uint64_t> gam_read_;
	//! Every page redo by page was done with -- handed, or dropped (another unit's, its unit given up, not fitting):
	//! its state existed, as the heap's would at the end (the unbased judgment), and undo must not reach it.
	std::unordered_set<uint64_t> handled_keys_;
	std::vector<uint8_t> entry_;
	std::vector<uint8_t> rendered_;
	uint64_t bucket_bytes_ = 0;
	// The last record read and whether the CheckpointLSN's was among them: a tail read without a map is checked whole
	// at its end (Finish).
	Lsn reached_;
	uint16_t reached_block_size_ = 0;
	bool saw_checkpoint_ = false;
	const UndoneTransactions *undone_ = nullptr;  // TailBounds::undone
};

}  // namespace

RecordKind RecordKindOf(const LogRecord &r) {
	if (IsBootPageRecord(r)) {
		return RecordKind::BootPage;  // 1:9's row, in whatever context (an ALTER DATABASE's, a checkpoint's)
	}
	return RecordKindByContext(r);
}

const char *RecordKindName(RecordKind kind) {
	switch (kind) {
	case RecordKind::Redone:
		return "redone";
	case RecordKind::Pfs:
		return "pfs";
	case RecordKind::Iam:
		return "iam";
	case RecordKind::BootPage:
		return "boot page";
	case RecordKind::Refused:
		return "refused";
	case RecordKind::Ignored:
		return "ignored";
	}
	return "ignored";
}

namespace {

// One key column's value appended to a key (RecoveryKeyOf's form): `data` / `size` its stored bytes, `null` its flag.
// False when a uniquifier is neither absent nor four bytes, or a variable value is longer than a key holds.
bool AppendKeyValue(const RecoveryKeyColumn &c, bool null, const uint8_t *data, size_t size, std::string &key) {
	key.push_back(null ? 1 : 0);
	if (null) {
		return true;
	}
	if (c.uniquifier) {
		if (size != 0 && size != 4) {
			return false;
		}
		key.append(4, '\0');
		if (size) {
			std::memcpy(&key[key.size() - 4], data, 4);
		}
	} else if (c.offset < 0) {
		if (size > MAX_RECORD_BYTES) {
			return false;
		}
		const char length[2] = {static_cast<char>(size & 0xff), static_cast<char>(size >> 8)};
		key.append(length, 2);
		key.append(reinterpret_cast<const char *>(data), size);
	} else if (c.bit_column) {
		key.push_back(static_cast<char>((data[0] >> c.bit_position) & 1));
	} else {
		key.append(reinterpret_cast<const char *>(data), size);
	}
	return true;
}

// A record's variable columns (header bit 0x20): the count and where their end offsets and their data start; false
// when the record does not hold them.
struct VariableColumns {
	uint16_t count = 0;
	size_t ends = 0;
	size_t data = 0;

	bool Read(const uint8_t *b, size_t size, size_t at) {
		if ((b[0] & 0x20) == 0) {
			return true;
		}
		if (at + 2 > size) {
			return false;
		}
		count = static_cast<uint16_t>(b[at] | (b[at + 1] << 8));
		ends = at + 2;
		data = ends + 2 * static_cast<size_t>(count);
		return data <= size;
	}
	//! Column `n`'s bytes (1-based); an absent one (past the count: left out of the record) is empty. False when its
	//! offsets do not lie in the record, or it is stored off row (a key column never is).
	bool Get(const uint8_t *b, size_t size, uint16_t n, size_t &from, size_t &to) const {
		from = to = 0;
		if (n == 0 || n > count) {
			return true;
		}
		const size_t end_at = ends + 2 * static_cast<size_t>(n - 1);
		const uint16_t end = static_cast<uint16_t>(b[end_at] | (b[end_at + 1] << 8));
		from = n == 1 ? data : static_cast<size_t>((b[end_at - 2] | (b[end_at - 1] << 8)) & 0x7fff);
		to = end & 0x7fff;
		return (end & 0x8000) == 0 && from >= data && from <= to && to <= size;
	}
};

// Spec 090 PR 4b: a CD unit's key from a CD record -- a row of a page (`element` false: its columns by the unit's
// layout) or a modify's key element (the key's columns in key order, by its key layout) -- each value put in the
// uncompressed form by 086's CdRow, so the key is the one an uncompressed record of the row gives. A uniquifier absent
// or NULL is 0, as in a FixedVar record; a fixed type's value of another width than the column's, or one stored off
// row, holds no key. The decoder's buffers kept per thread (undo reads a page's every key to find one).
std::string CdKeyOf(const RecoveryUnit &unit, const uint8_t *data, size_t size, bool element) {
	const RowsetLayout *layout = element ? unit.key_layout.get() : unit.layout.get();
	if (!layout) {
		return std::string();
	}
	struct Scratch {
		CdRecord record;
		CdRow row;
		std::vector<bool> needed;
	};
	static thread_local Scratch scratch;
	try {
		ReadCdBytes(data, size, element ? "a key element" : "a record under recovery", scratch.record, element);
		if (!element && scratch.record.kind != CdRecord::Kind::Row && scratch.record.kind != CdRecord::Kind::Ghost) {
			return std::string();  // a stub or a forwarded record: a heap's, never a clustered row
		}
		scratch.needed.assign(layout->columns.size(), element);
		if (!element) {
			for (const auto &c : unit.key) {
				if (c.index < scratch.needed.size()) {
					scratch.needed[c.index] = true;
				}
			}
		}
		scratch.row.Read(scratch.record, *layout, &scratch.needed);
	} catch (FormatError &) {
		return std::string();
	}
	std::string key;
	for (size_t i = 0; i < unit.key.size(); i++) {
		const RecoveryKeyColumn &c = unit.key[i];
		const size_t k = element ? i : c.index;
		if (k >= scratch.row.Size()) {
			return std::string();
		}
		const ValueRef &v = scratch.row.Value(k);
		if (v.state == ValueState::OffRow) {
			return std::string();
		}
		const bool null = v.state == ValueState::Null && !c.uniquifier;
		const size_t width = v.state == ValueState::Null ? 0 : v.size;
		if (!null && !c.uniquifier && c.offset > 0 && width != (c.bit_column ? 1u : c.length)) {
			return std::string();
		}
		if (!AppendKeyValue(c, null, v.data, width, key)) {
			return std::string();
		}
	}
	return key;
}

}  // namespace

std::string RecoveryKeyOf(const RecoveryUnit &unit, const std::string &record) {
	if (unit.cd && !unit.key.empty()) {
		return CdKeyOf(unit, reinterpret_cast<const uint8_t *>(record.data()), record.size(), false);
	}
	if (unit.key.empty() || record.size() < 4) {
		return std::string();
	}
	const uint8_t *b = reinterpret_cast<const uint8_t *>(record.data());
	const size_t size = record.size();
	const size_t fixed_end = static_cast<size_t>(b[2] | (b[3] << 8));
	if (fixed_end < 4 || fixed_end > size) {
		return std::string();
	}
	// The null bitmap (header bit 0x10; a record of none holds no NULL), then the variable columns.
	const bool bitmap = (b[0] & 0x10) != 0;
	size_t at = fixed_end;
	uint16_t columns = 0;
	if (bitmap) {
		if (fixed_end + 2 > size) {
			return std::string();
		}
		columns = static_cast<uint16_t>(b[fixed_end] | (b[fixed_end + 1] << 8));
		at = fixed_end + 2 + (static_cast<size_t>(columns) + 7) / 8;
		if (at > size) {
			return std::string();
		}
	}
	VariableColumns vars;
	if (!vars.Read(b, size, at)) {
		return std::string();
	}
	std::string key;
	for (const auto &c : unit.key) {
		// A column past the record's own count holds no value of its own (added after the row was written): not
		// NULL here, and a clustered key's columns are in every record of its index (review of #745).
		const uint16_t bit = c.null_bit;
		const bool null =
			bit && bitmap && bit <= columns && ((b[fixed_end + 2 + (bit - 1) / 8] >> ((bit - 1) % 8)) & 1) != 0;
		size_t from = 0, to = 0;
		if (c.offset > 0) {
			from = static_cast<size_t>(c.offset);
			to = from + c.length;
			if (c.length == 0 || to > fixed_end) {
				return std::string();
			}
		} else if (!vars.Get(b, size, static_cast<uint16_t>(-c.offset), from, to)) {
			return std::string();
		}
		if (!AppendKeyValue(c, null, b + from, to - from, key)) {
			return std::string();
		}
	}
	return key;
}

std::string RecoveryIndexKey(const RecoveryUnit &unit, const uint8_t *element, size_t size) {
	if (unit.cd && !unit.key.empty()) {
		return CdKeyOf(unit, element, size, true);
	}
	if (unit.key.empty() || size < 1) {
		return std::string();
	}
	const uint8_t *b = element;
	// The fixed columns in key order, the key's bit columns packed into one byte where the first falls (E27).
	std::vector<size_t> place(unit.key.size(), 0);
	size_t at = 1, bit_byte = 0;
	uint8_t bits = 8;
	for (size_t i = 0; i < unit.key.size(); i++) {
		const RecoveryKeyColumn &c = unit.key[i];
		if (c.offset <= 0) {
			continue;
		}
		if (c.bit_column) {
			if (bits == 8) {
				bit_byte = at++;
				bits = 0;
			}
			place[i] = bit_byte;
			bits++;
		} else {
			place[i] = at;
			at += c.length;
		}
	}
	const size_t fixed_end = at;
	if (fixed_end > size) {
		return std::string();
	}
	// The null bitmap of the key's columns (bit i the key's i-th), then its variable columns in key order.
	const bool bitmap = (b[0] & 0x10) != 0;
	uint16_t columns = 0;
	if (bitmap) {
		if (fixed_end + 2 > size) {
			return std::string();
		}
		columns = static_cast<uint16_t>(b[fixed_end] | (b[fixed_end + 1] << 8));
		at = fixed_end + 2 + (static_cast<size_t>(columns) + 7) / 8;
		if (at > size) {
			return std::string();
		}
	}
	VariableColumns vars;
	if (!vars.Read(b, size, at)) {
		return std::string();
	}
	std::string key;
	uint16_t variable = 0;
	uint8_t bit_at = 0;
	for (size_t i = 0; i < unit.key.size(); i++) {
		RecoveryKeyColumn c = unit.key[i];
		const bool null = c.null_bit && bitmap && i < columns && ((b[fixed_end + 2 + i / 8] >> (i % 8)) & 1) != 0;
		size_t from = 0, to = 0;
		if (c.offset > 0) {
			from = place[i];
			to = from + (c.bit_column ? 1 : c.length);
			if (c.bit_column) {
				c.bit_position = static_cast<uint8_t>(bit_at++ % 8);
			}
		} else if (!vars.Get(b, size, ++variable, from, to)) {
			return std::string();
		}
		if (!AppendKeyValue(c, null, b + from, to - from, key)) {
			return std::string();
		}
	}
	return key;
}

namespace {

// The width of key column `c`'s value at `at` in a key (RecoveryKeyOf's form, its NULL flag before it); 0 when the
// key ends short.
size_t KeyValueWidth(const RecoveryKeyColumn &c, const std::string &key, size_t at) {
	size_t n = c.uniquifier ? 4 : c.bit_column ? 1 : c.length;
	if (!c.uniquifier && c.offset < 0) {
		if (at + 2 > key.size()) {
			return 0;
		}
		n = 2 + (static_cast<uint8_t>(key[at]) | (static_cast<size_t>(static_cast<uint8_t>(key[at + 1])) << 8));
	}
	return at + n <= key.size() ? n : 0;
}

int Sign(int64_t v) {
	return v < 0 ? -1 : v > 0 ? 1 : 0;
}

// An unsigned little-endian integer of `n` bytes (n <= 8) against another: from the most significant byte.
int CompareUnsigned(const uint8_t *x, const uint8_t *y, size_t n) {
	for (size_t i = n; i-- > 0;) {
		if (x[i] != y[i]) {
			return x[i] < y[i] ? -1 : 1;
		}
	}
	return 0;
}

// A signed little-endian integer of `n` bytes against another: the sign bit flips the most significant byte's order.
int CompareSigned(const uint8_t *x, const uint8_t *y, size_t n) {
	if (x[n - 1] != y[n - 1]) {
		return (x[n - 1] ^ 0x80) < (y[n - 1] ^ 0x80) ? -1 : 1;
	}
	return CompareUnsigned(x, y, n - 1);
}

// Two vardecimals (E22: no byte for zero; else a sign bit, set when positive, over a 7-bit exponent, and the digits
// from the first that is not 0, ten bits a group of three, trailing zero bits not stored) by their values.
int CompareVardecimals(const uint8_t *x, size_t n, const uint8_t *y, size_t m) {
	const auto side = [](const uint8_t *v, size_t size) { return size == 0 ? 0 : (v[0] & 0x80) ? 1 : -1; };
	const int xs = side(x, n), ys = side(y, m);
	if (xs != ys || xs == 0) {
		return Sign(xs - ys);
	}
	for (size_t i = 0; i < std::max(n, m); i++) {
		const int a = i < n ? x[i] : 0, b = i < m ? y[i] : 0;
		if (a != b) {
			return a < b ? -xs : xs;  // a negative's magnitudes ordered in reverse
		}
	}
	return 0;
}

// Two values of key column `c`, not NULL, in its type's order (RecoveryKeyColumn::order; E27). `x` / `y` are the
// values as a key holds them, `n` / `m` their widths (a variable one's length prefix included).
int CompareKeyValues(const RecoveryKeyColumn &c, const uint8_t *x, size_t n, const uint8_t *y, size_t m) {
	// The widths each order reads (a key comes from an untrusted file: its column's length is the catalog's).
	size_t least = 1;
	switch (c.order) {
	case 'p':
	case 'h':
	case 'v':
		least = 2;	// the length before the bytes
		break;
	case 'g':
		least = 16;
		break;
	case 'd':
		least = 2;
		break;
	case 't':
		least = 8;
		break;
	case 'm':
		least = 4;
		break;
	case '2':
		least = 6;
		break;
	case 'o':
		least = 8;
		break;
	default:
		break;
	}
	// Variable (a length before the bytes): varbinary, hierarchyid, a vardecimal, and a string's, which only equal
	// bytes compare.
	const bool variable = c.order == 'p' || c.order == 'h' || c.order == 'v' || c.order == '?';
	if (n < least || m < least || (!variable && n != m)) {
		throw FormatError("a key value of another width than its column's type");
	}
	switch (c.order) {
	case 's':
		return CompareSigned(x, y, n);
	case 'u':
		return CompareUnsigned(x, y, n);
	case 'b':
		return Sign(std::memcmp(x, y, n));
	case 'p':
	case 'h': {
		x += 2, y += 2, n -= 2, m -= 2;
		const int head = Sign(std::memcmp(x, y, std::min(n, m)));
		if (head != 0 || n == m) {
			return head;
		}
		if (c.order == 'h') {
			return n < m ? -1 : 1;	// a prefix first: hierarchyid's depth-first order
		}
		// varbinary: the shorter padded with zero bytes (0x01 = 0x0100).
		const uint8_t *rest = n < m ? y + n : x + m;
		for (size_t i = 0; i < (n < m ? m - n : n - m); i++) {
			if (rest[i] != 0) {
				return n < m ? -1 : 1;
			}
		}
		return 0;
	}
	case 'v':
		return CompareVardecimals(x + 2, n - 2, y + 2, m - 2);
	case 'g': {
		// The server's byte groups: 10-15, 8-9, 6-7, 4-5, 0-3, each in stored order.
		static const uint8_t GROUPS[16] = {10, 11, 12, 13, 14, 15, 8, 9, 6, 7, 4, 5, 0, 1, 2, 3};
		for (uint8_t i : GROUPS) {
			if (x[i] != y[i]) {
				return x[i] < y[i] ? -1 : 1;
			}
		}
		return 0;
	}
	case 'd': {
		// A sign byte (1 positive, 0 negative), then the magnitude; a negative's order reversed.
		if (x[0] != y[0]) {
			return x[0] < y[0] ? -1 : 1;
		}
		const int magnitude = CompareUnsigned(x + 1, y + 1, n - 1);
		return x[0] == 1 ? magnitude : -magnitude;
	}
	case 'f': {
		// IEEE 754, little-endian: a negative's bits ordered in reverse.
		const bool xn = (x[n - 1] & 0x80) != 0, yn = (y[n - 1] & 0x80) != 0;
		if (xn != yn) {
			return xn ? -1 : 1;
		}
		const int bits = CompareUnsigned(x, y, n);
		return xn ? -bits : bits;
	}
	case 't': {
		// datetime: the days (int32 at 4), then the 1/300 s ticks (u32 at 0).
		const int days = CompareSigned(x + 4, y + 4, 4);
		return days != 0 ? days : CompareUnsigned(x, y, 4);
	}
	case 'm': {
		// smalldatetime: the days (u16 at 2), then the minutes (u16 at 0).
		const int days = CompareUnsigned(x + 2, y + 2, 2);
		return days != 0 ? days : CompareUnsigned(x, y, 2);
	}
	case '2':
	case 'o': {
		// datetime2: the time (its scale's 3-5 bytes), then the date (3 bytes); datetimeoffset the same at UTC and
		// a 2-byte offset after them, which two values equal at UTC may differ by.
		const size_t time = n - (c.order == 'o' ? 5 : 3);
		const int date = CompareUnsigned(x + time, y + time, 3);
		return date != 0 ? date : CompareUnsigned(x, y, time);
	}
	default:
		if (n == m && std::memcmp(x, y, n) == 0) {
			return 0;  // the same bytes are the same value in any collation
		}
		throw FormatError(
			"a row to re-insert by a key of a type whose order undo does not reproduce (a string's "
			"collation, sql_variant)");
	}
}

}  // namespace

int CompareRecoveryKeys(const RecoveryUnit &unit, const std::string &a, const std::string &b) {
	size_t i = 0, j = 0;
	for (const auto &c : unit.key) {
		if (i >= a.size() || j >= b.size()) {
			throw FormatError("a key ends short of its columns");
		}
		const bool an = a[i++] != 0, bn = b[j++] != 0;
		int cmp = 0;
		if (an || bn) {
			cmp = an == bn ? 0 : an ? -1 : 1;  // a NULL first
		}
		if (!an && !bn) {
			const size_t n = KeyValueWidth(c, a, i), m = KeyValueWidth(c, b, j);
			if (n == 0 || m == 0) {
				throw FormatError("a key ends short of its columns");
			}
			cmp = CompareKeyValues(c, reinterpret_cast<const uint8_t *>(a.data()) + i, n,
								   reinterpret_cast<const uint8_t *>(b.data()) + j, m);
			i += n;
			j += m;
		}
		if (cmp != 0) {
			return c.descending ? -cmp : cmp;
		}
	}
	return 0;
}

namespace {

// How undo orders a key column of `c`'s type (RecoveryKeyColumn::order; E27, measured on every type below).
// `fixed`: the column fixed in the key's form (RecoveryKeyColumn::offset > 0) -- a FixedVar record's at a fixed
// offset, a CD unit's of a fixed type (spec 090 PR 4b: its offsets are CD indexes, never > 0).
char KeyOrder(const PhysicalColumn &c, bool fixed) {
	if (c.Uniquifier()) {
		return 'u';
	}
	switch (c.xtype) {
	case XTYPE_TINYINT:
	case XTYPE_BIT:
	case XTYPE_DATE:
	case XTYPE_TIME:
		return 'u';
	case XTYPE_SMALLINT:
	case XTYPE_INT:
	case XTYPE_BIGINT:
	case XTYPE_MONEY:
	case XTYPE_SMALLMONEY:
		return 's';
	case XTYPE_BINARY:
	case XTYPE_TIMESTAMP:
	case XTYPE_VARBINARY:
		// Fixed, the bytes as they are; variable (varbinary, a binary under ANSI_PADDING OFF), zero-padded.
		return fixed ? 'b' : 'p';
	case XTYPE_CLR:
		return fixed ? 'b' : 'h';  // a fixed-length user type's bytes as they are
	case XTYPE_UNIQUEIDENTIFIER:
		return 'g';
	case XTYPE_DECIMAL:
	case XTYPE_NUMERIC:
		return fixed ? 'd' : 'v';  // variable: the vardecimal storage format
	case XTYPE_FLOAT:
	case XTYPE_REAL:
		return 'f';
	case XTYPE_DATETIME:
		return 't';
	case XTYPE_SMALLDATETIME:
		return 'm';
	case XTYPE_DATETIME2:
		return '2';
	case XTYPE_DATETIMEOFFSET:
		return 'o';
	default:
		return '?';	 // a string type (its collation's order), sql_variant
	}
}

// Spec 090 PR 4: a clustered columnstore's rowset `rowset` by its role (spec 088's cs_catalog, as the model holds it):
// its columnstore rowset (a partition's: no pages in row, its segments and dictionaries in its LOB unit), a delta
// store (a rowgroup's ds_hobtid; `delta` set to that rowgroup), or neither -- its delete bitmap (`bitmap` set to the
// partition whose it is), or a rowset of no role its catalog names.
bool IsColumnstoreRowset(const CatalogTable &t, uint64_t rowset, const CatalogRowgroup *&delta,
						 const CatalogPartition *&bitmap) {
	delta = nullptr;
	bitmap = nullptr;
	for (const auto &p : t.partitions) {
		if (p.rowset_id == rowset) {
			return true;
		}
		for (const auto &g : p.rowgroups) {
			delta = g.delta_store == rowset ? &g : delta;
		}
		bitmap = p.delete_bitmap != 0 && p.delete_bitmap == rowset ? &p : bitmap;
	}
	return delta != nullptr;
}

void AddUnits(const CatalogTable &t, RecoveryPlan &plan) {
	std::map<uint64_t, RecoveryUnit> &units = plan.units;
	std::map<uint64_t, std::string> &guarded = plan.guarded;
	const std::string name = t.schema_name + "." + t.name;
	// A CD unit's layout and key elements' layout, by the table's layout they copy (RecoveryUnit::layout).
	std::map<const RowsetLayout *, std::pair<std::shared_ptr<const RowsetLayout>, std::shared_ptr<const RowsetLayout>>>
		cd_layouts;
	for (const auto &u : t.units) {
		if (u.index_id > 1) {
			continue;  // a nonclustered index's: not read, not redone (D2)
		}
		const uint64_t auid = u.unit.auid;
		// Spec 090 PR 4: a clustered columnstore is recovered as its rowsets are stored (spec 088 D6). Its columnstore
		// rowset's units hold no rows but in LOB pages -- the segments and dictionaries, which the tuple mover and a
		// compression write as LOB records or page images (E11) -- and are redone and undone physically; each delta
		// store is a clustered rowstore keyed by its hidden int (rscolid 0), undone by it; its delete bitmap a
		// PAGE-compressed clustered rowstore keyed by (rowgroup, tuple), redone and undone as any PAGE unit (PR 4c).
		// One its catalog does not describe (its rowgroups not read: pass 1 could not recover syscsrowgroups) is
		// guarded whole, read as copied.
		if (t.rows_left_out && !t.decodable) {
			guarded[auid] = name + ": " + t.reason;	 // spec 101 E11: none of its pages here to recover
			continue;
		}
		if (t.shape == TableShape::Columnstore && !t.decodable) {
			guarded[auid] = name + ": a clustered columnstore its catalog does not describe (" + t.reason + ")";
			continue;
		}
		const CatalogRowgroup *delta = nullptr;
		const CatalogPartition *bitmap = nullptr;
		const bool columnstore =
			t.shape == TableShape::Columnstore && IsColumnstoreRowset(t, u.unit.owner_id, delta, bitmap);
		// Its delete bitmap: a clustered rowstore keyed by its own (rowgroup, tuple), PAGE-compressed -- redone and
		// undone as any PAGE unit (PR 4c), by its layout (CatalogPartition::delete_bitmap_layout). One whose layout
		// could not be had is guarded for its records alone, exact as copied where the tail holds none of them.
		if (bitmap && bitmap->delete_bitmap_layout == CatalogRowgroup::NO_LAYOUT) {
			guarded[auid] = name + ": a clustered columnstore's delete bitmap of no layout its catalog describes";
			plan.guarded_by_records.insert(auid);
			continue;
		}
		if (t.shape == TableShape::Columnstore && !columnstore && !bitmap) {
			// A rowset of no role its catalog names -- the mapping index a clustered columnstore keeps beside B-tree
			// indexes (ownertype 5; spec 089 PR 1d, measured on moves.sql's k_add, its tail writing it) -- holds none
			// of the rows the scan reads: not redone, as a nonclustered index's (D2).
			continue;
		}
		if (!columnstore && u.compression >= 3) {
			guarded[auid] = name + ": a clustered columnstore (recovery of its rowgroups is not built)";
			continue;
		}
		RecoveryUnit r;
		// Spec 090 PR 4b: a ROW-compressed rowset's in-row records are CD records, redone in their stored form (E26);
		// its LOB and row-overflow units are not compressed. PR 4c: a PAGE-compressed one's too, held in ROW form and
		// rendered against its pages' CIs.
		r.cd = (u.compression == 1 || u.compression == 2) && u.unit.type == 1;
		r.paged = u.compression == 2 && u.unit.type == 1;
		r.table = name;
		r.object_id = t.object_id;
		r.rowset_id = u.unit.owner_id;
		r.kind = u.unit.type != 1 || (columnstore && !delta)
					 ? RecoveryUnit::Kind::Lob
					 : (t.shape == TableShape::Heap ? RecoveryUnit::Kind::Heap : RecoveryUnit::Kind::Clustered);
		// A TOMBSTONE's delta store has no layout (the scan reads none of its rows): redone with no key, never undone
		// by one (an open transaction cannot hold rows of a delta store the tuple mover compressed). An OPEN / CLOSED
		// one has one, its table decodable.
		if (r.kind == RecoveryUnit::Kind::Clustered && !(delta && delta->layout == CatalogRowgroup::NO_LAYOUT)) {
			const CatalogPartition *partition = nullptr;
			for (const auto &p : t.partitions) {
				partition = p.rowset_id == u.unit.owner_id ? &p : partition;
			}
			try {
				if (!partition && !delta && !bitmap) {
					throw FormatError("no partition of rowset " + std::to_string(u.unit.owner_id));
				}
				const RowsetLayout &layout = delta	  ? t.layouts[delta->layout]
											 : bitmap ? t.layouts[bitmap->delete_bitmap_layout]
													  : t.Layout(*partition);
				if (r.cd != (layout.compression == 1 || layout.compression == 2) ||
					r.paged != (layout.compression == 2)) {
					throw FormatError("its rowset's compression is " + std::to_string(u.compression) +
									  ", its layout's " + std::to_string(layout.compression));
				}
				std::vector<std::pair<int16_t, const PhysicalColumn *>> key;
				for (const auto &c : layout.columns) {
					if (!c.Dropped() && c.ordkey > 0) {
						key.emplace_back(c.ordkey, &c);	 // the uniquifier among them, last (E27)
					}
				}
				std::sort(key.begin(), key.end(),
						  [](const std::pair<int16_t, const PhysicalColumn *> &a,
							 const std::pair<int16_t, const PhysicalColumn *> &b) { return a.first < b.first; });
				bool placed = !key.empty();
				RowsetLayout key_layout;  // a CD unit's key elements: the key's columns in key order (E26)
				key_layout.table = layout.table;
				key_layout.rowset_id = layout.rowset_id;
				key_layout.compression = layout.compression;
				for (const auto &k : key) {
					const PhysicalColumn &c = *k.second;
					RecoveryKeyColumn kc;
					// A CD unit's column has no place in a record: a fixed type or not, as a key's form takes it, found
					// by its index in the layout (spec 090 PR 4b); a char / binary under ANSI_PADDING OFF is stored
					// and read unpadded, a variable one, as in a FixedVar record.
					const bool fixed = r.cd ? !c.Uniquifier() && !c.unpadded && KnownFixedXtype(c.xtype) : c.offset > 0;
					kc.offset = r.cd ? static_cast<int16_t>(fixed ? 1 : -1) : c.offset;
					kc.index = static_cast<uint16_t>(&c - layout.columns.data());
					kc.bit_column = c.xtype == XTYPE_BIT;
					kc.bit_position = c.bit_position;
					kc.length = !fixed ? 0 : kc.bit_column ? 1 : static_cast<uint16_t>(c.FixedLength(layout.table));
					kc.null_bit = (c.status & 0x80) ? 0 : c.null_bit;
					kc.descending = (c.status & 0x08) != 0;	 // sysrscols, measured (E27)
					kc.uniquifier = c.Uniquifier();
					kc.order = KeyOrder(c, fixed);
					// A key column is in every record, at a place of its own: a sparse one (offset 0) never is.
					placed = placed && c.offset != 0 && (kc.offset < 0 || kc.length > 0) && kc.bit_position < 8;
					r.key.push_back(kc);
					if (r.cd) {
						PhysicalColumn e = c;
						e.offset = static_cast<int16_t>(-static_cast<int>(key_layout.columns.size()) - 1);
						e.has_default = false;	// a key element holds every key column: none was added after it
						e.status &= ~0x200u;
						key_layout.columns.push_back(e);
					}
				}
				if (!placed) {
					r.key.clear();
				} else if (r.cd) {
					// One copy of a layout for every unit of the table that reads by it (a partitioned table's).
					auto &copies = cd_layouts[&layout];
					if (!copies.first) {
						copies.first = std::make_shared<RowsetLayout>(layout);
						copies.second = std::make_shared<RowsetLayout>(std::move(key_layout));
					}
					r.layout = copies.first;
					r.key_layout = copies.second;
				}
			} catch (FormatError &e) {
				guarded[auid] = name + ": its layout (" + e.what() + ")";
				continue;
			}
		}
		units[auid] = std::move(r);
	}
}

}  // namespace

RecoveryPlan PlanCatalogRecovery(const CatalogModel &model) {
	RecoveryPlan plan;
	plan.allocation = true;
	for (const auto &t : model.tables) {
		if (t.type == "S") {
			AddUnits(t, plan);
		}
		if (t.type == "S" && t.name == "sysrowsets") {
			// Spec 090 (row counts): where the log sets a rowset's count (RecoveredState::row_count_base).
			for (const auto &u : t.units) {
				if (u.index_id <= 1 && u.unit.type == 1) {
					const RowsetLayout &literal = BootstrapLayout("sysrowsets");
					plan.row_counts_unit = u.unit.auid;
					plan.rowset_id_at = static_cast<uint16_t>(literal.columns[literal.IndexOf("rowsetid")].offset);
					plan.row_count_at = static_cast<uint16_t>(literal.columns[literal.IndexOf("rcrows")].offset);
				}
			}
		}
	}
	// Spec 090 C4 (D12): the boot page's row, of one slot, a heap's: its MODIFY_ROWs redone at their offsets, an open
	// transaction's undone from their before images, so an ALTER DATABASE's rename, level or collation is in the final
	// catalog's boot page (measured: offsets 52 and 308 the name and its length, 314 the level, 392 the collation).
	RecoveryUnit boot;
	boot.kind = RecoveryUnit::Kind::Heap;
	boot.table = "the boot page";
	plan.units.emplace(BOOT_PAGE_UNIT, std::move(boot));
	return plan;
}

RecoveryPlan PlanVersionStore(const CatalogModel &model) {
	RecoveryPlan plan;
	for (const auto &t : model.tables) {
		if (t.type == "IT" && t.name.compare(0, 24, "persistent_version_store") == 0) {
			AddUnits(t, plan);
		}
	}
	return plan;
}

std::map<uint64_t, DefiningUnit> PlanDefining(const CatalogModel &model) {
	std::map<uint64_t, DefiningUnit> defining;
	// The catalog base tables whose rows say how a table is stored, the id each one's key leads with, and the bytes a
	// tail of plain DML still changes: sysallocunits' page counters (pcused, pcdata, pcreserved), sysrowsets' rcrows,
	// sysschobjs' modify date (backup_system_tables' offsets; measured on tail_window, 2025: an ALTER INDEX writes the
	// counters, a TRUNCATE rcrows beside sysallocunits' page pointers).
	struct Defined {
		const char *name;
		DefiningUnit::Id id;
		uint16_t from, to;
	};
	static const Defined DEFINED[] = {{"sysallocunits", DefiningUnit::Id::AllocationUnit, 45, 69},
									  {"sysrowsets", DefiningUnit::Id::Rowset, 31, 39},
									  {"sysrscols", DefiningUnit::Id::Rowset, 0, 0},
									  {"sysschobjs", DefiningUnit::Id::Object, 36, 44},
									  {"syscolpars", DefiningUnit::Id::Object, 0, 0},
									  {"sysidxstats", DefiningUnit::Id::ObjectIndex, 0, 0},
									  {"sysiscols", DefiningUnit::Id::ObjectIndex, 0, 0}};
	for (const auto &t : model.tables) {
		if (t.type != "S") {
			continue;
		}
		for (const auto &d : DEFINED) {
			if (t.name != d.name) {
				continue;
			}
			for (const auto &u : t.units) {
				if (u.index_id <= 1 && u.unit.type == 1) {
					DefiningUnit &out = defining[u.unit.auid];
					out.id = d.id;
					out.table = d.name;
					out.ignored_from = d.from;
					out.ignored_to = d.to;
					// The owner of a row it inserts, at the reader's own literal offsets (BootstrapLayout).
					const std::string column = t.name == "sysrowsets"	   ? "idmajor"
											   : t.name == "sysallocunits" ? "ownerid"
																		   : std::string();
					if (!column.empty()) {
						const RowsetLayout &literal = BootstrapLayout(t.name);
						out.owner_at = static_cast<uint16_t>(literal.columns[literal.IndexOf(column)].offset);
						out.owner = t.name == "sysrowsets" ? DefiningUnit::Id::ObjectIndex : DefiningUnit::Id::Rowset;
					}
				}
			}
		}
	}
	return defining;
}

RecoveryPlan PlanRecovery(const CatalogModel &model) {
	RecoveryPlan plan;
	plan.defining = PlanDefining(model);
	for (const auto &t : model.tables) {
		if (t.type == "U") {
			AddUnits(t, plan);
		}
	}
	for (const auto &t : model.indexed_views) {
		AddUnits(t, plan);
	}
	return plan;
}

uint16_t StoredRecordLength(const uint8_t *page, uint16_t slot_count, uint16_t offset, bool cd) {
	const size_t slot_array = PAGE_SIZE - 2 * static_cast<size_t>(slot_count);
	if (offset < PAGE_HEADER_SIZE || offset >= slot_array) {
		return 0;
	}
	if (cd) {
		// A CD record's end by 086's walk (a forwarding stub, a forwarded record's back pointer and a version tag
		// included); a version ghost is no row (FromCopy's empty slot), as a FixedVar one.
		if (IsVersionGhost(page[offset], true)) {
			return 0;
		}
		try {
			CdRecord record;
			ReadCdRecord(page, PAGE_SIZE, slot_array, offset, "a record under recovery", record);
			size_t end = record.end;
			if (record.header & CD_VERSION_TAG) {
				end += VersionKeptBytes(page + offset + end - VERSION_TAG_SIZE,
										slot_array - offset - end + VERSION_TAG_SIZE);
			}
			return static_cast<uint16_t>(end);
		} catch (FormatError &) {
			return 0;
		}
	}
	const uint8_t type = (page[offset] >> 1) & 7;
	if (type == RECORD_FORWARDING_STUB) {
		return offset + 9u <= slot_array ? 9 : 0;
	}
	const uint8_t page_type = page[1];
	if (type == RECORD_BLOB_FRAGMENT || (type == RECORD_GHOST_DATA && (page_type == 3 || page_type == 4))) {
		if (offset + 4u > slot_array) {
			return 0;
		}
		size_t end = offset + static_cast<size_t>(U16(page + offset + 2));
		if (end < offset + 4u || end > slot_array) {
			return 0;
		}
		if ((page[offset] & 0x40) && end + VERSION_TAG_SIZE <= slot_array) {
			end += VERSION_TAG_SIZE + VersionKeptBytes(page + end, slot_array - end);
		}
		return static_cast<uint16_t>(end - offset);
	}
	try {
		const RecordView v = ReadRecord(page, PAGE_SIZE, slot_array, offset, "a record under recovery");
		size_t end = v.End();
		if (end && (v.status_a & 0x40) && offset + end <= slot_array) {
			end +=
				VersionKeptBytes(page + offset + end - VERSION_TAG_SIZE, slot_array - offset - end + VERSION_TAG_SIZE);
		}
		return end && offset + end <= slot_array ? static_cast<uint16_t>(end) : 0;
	} catch (FormatError &) {
		return 0;
	}
}

std::string RecordWithoutVersion(const std::string &record, bool cd, const char *what) {
	return WithoutVersion(record, cd, what);
}

RecoveredPage RecoveredPage::FromCopy(const Page &copy, bool cd, bool paged) {
	RecoveredPage p;
	p.cd = cd || paged;
	p.paged = paged;
	const uint8_t *bytes = copy.bytes.data();
	std::memcpy(p.header.data(), bytes, RECOVERED_HEADER_BYTES);
	p.id = copy.header.page_id;
	p.lsn = copy.header.lsn;
	p.allocation_unit = copy.header.AllocationUnit();
	const uint16_t count = copy.header.slot_count;
	if (2 * static_cast<size_t>(count) + PAGE_HEADER_SIZE > PAGE_SIZE) {
		// As the scan refuses it: taken as no slot, its rows would go missing (review of #724).
		throw FormatError("page " + p.id.ToString() + " has " + std::to_string(count) + " slots, past a page");
	}
	p.slots.resize(count);
	// Spec 090 PR 4c (D8): a PAGE page with a CI (header flag 0x80) keeps it, and its records in ROW form against it.
	LoneCompressionInfo ci;
	PageCompression page_ci;
	if (paged && (copy.header.type_flags & 0x80)) {
		const size_t slot_array = PAGE_SIZE - 2 * static_cast<size_t>(count);
		ReadPageCompression(bytes, PAGE_SIZE, slot_array, "a page under recovery", page_ci);
		p.ci.assign(reinterpret_cast<const char *>(bytes) + PAGE_HEADER_SIZE, page_ci.end - PAGE_HEADER_SIZE);
	}
	std::vector<uint8_t> row_form;
	std::vector<std::vector<uint8_t>> scratch;
	for (uint16_t i = 0; i < count; i++) {
		const uint16_t offset = U16(bytes + PAGE_SIZE - 2 - 2 * static_cast<size_t>(i));
		const uint16_t length = StoredRecordLength(bytes, count, offset, p.cd);
		if (length && page_ci.present && ((bytes[offset] >> 2) & 7) != CD_TYPE_STUB) {
			CdRecord stored;
			ReadCdRecord(bytes, PAGE_SIZE, PAGE_SIZE - 2 * static_cast<size_t>(count), offset, "a page under recovery",
						 stored);
			row_form.clear();
			CdRecordRowForm(stored, &page_ci, row_form, scratch, "a page under recovery");
			p.slots[i].assign(reinterpret_cast<const char *>(row_form.data()), row_form.size());
			p.slots[i].append(reinterpret_cast<const char *>(bytes) + offset + stored.end, length - stored.end);
		} else if (length) {
			p.slots[i].assign(reinterpret_cast<const char *>(bytes) + offset, length);
		} else if (offset >= PAGE_HEADER_SIZE && offset < PAGE_SIZE - 2 * static_cast<size_t>(count) &&
				   IsVersionGhost(bytes[offset], p.cd)) {
			// A version ghost (a row deleted under row versioning: no fixed part, E20): no row, its first byte and its
			// version tag, by which the row is found again when the delete is undone (accelerated database recovery).
			if (offset + 1 + VERSION_TAG_SIZE <= PAGE_SIZE - 2 * static_cast<size_t>(count)) {
				p.slots[i].assign(reinterpret_cast<const char *>(bytes) + offset, 1 + VERSION_TAG_SIZE);
			}
		} else if (offset != 0) {
			// A slot that points at a record that does not read: taken as empty, a row would go missing (review of
			// #724).
			throw FormatError("page " + p.id.ToString() + "'s record at slot " + std::to_string(i) + " does not read");
		}
	}
	return p;
}

RecoveredPage RecoveredPage::Formatted(const PagePointer &id, uint64_t unit, uint8_t type, const Lsn &lsn) {
	RecoveredPage p;
	p.id = id;
	p.lsn = lsn;
	p.allocation_unit = unit;
	p.formatted = true;
	uint8_t *h = p.header.data();
	h[0] = 1;
	h[1] = type;
	PutU16(h + 6, static_cast<uint16_t>(unit >> 48));
	PutU32(h + 24, static_cast<uint32_t>(unit >> 16));
	PutU16(h + 30, static_cast<uint16_t>(PAGE_HEADER_SIZE));
	PutU32(h + 32, id.page);
	PutU16(h + 36, id.file);
	return p;
}

bool RecoveredPage::Render(std::vector<uint8_t> &out, std::string *why, size_t size) const {
	// A page that does not fit with its ghosts is rendered without them: each a freed slot (offset 0), which every
	// reader passes over. A ghost is no row, and nothing reads a slot number after recovery (a clustered row's
	// _mssql_rid is its key). Undo leaves an undone insert as a ghost (review of #773), so a row an older undo grew
	// back may need the room the server's own ghost cleanup would have given.
	if (!paged || ci.empty()) {
		if (RenderSlots(out, false, slots, size)) {
			return true;
		}
		// The server gives a heap page's last slots back once they are empty, with no record of it (measured on 2022:
		// 59 slots where the records name 82): where the rows need their room, and only there.
		size_t used = slots.size();
		while (used && slots[used - 1].empty()) {
			used--;
		}
		const std::vector<std::string> kept(slots.begin(), slots.begin() + static_cast<std::ptrdiff_t>(used));
		return RenderSlots(out, false, kept, size) || RenderSlots(out, true, kept, size);
	}
	if (!rendered.empty()) {
		out = rendered;
		return true;
	}
	// Spec 090 PR 4c (D8): a page with a CI is rendered in PAGE form against it, as the server's held the same records
	// encoded the same way (E26); a forwarding stub is no record of values and is written whole.
	std::vector<std::string> encoded(slots.size());
	try {
		LoneCompressionInfo lone;
		lone.Read(reinterpret_cast<const uint8_t *>(ci.data()), ci.size(), "a page under recovery's CI");
		PageEncoder encoder(lone.Info());
		std::vector<uint8_t> bytes;
		CdRecord row_form;
		std::string padded;
		for (size_t i = 0; i < slots.size(); i++) {
			const std::string &rec = slots[i];
			const uint8_t type = rec.empty() ? 0 : (static_cast<uint8_t>(rec[0]) >> 2) & 7;
			if (rec.empty() || type == CD_TYPE_STUB || type == CD_TYPE_GHOST_VERSION) {
				encoded[i] = rec;  // no values: written whole
				continue;
			}
			// A logged image shorter than the 9 bytes a row record takes is read as padded to them.
			const std::string *source = &rec;
			if (rec.size() < 9) {
				padded = rec;
				padded.resize(9, '\0');
				source = &padded;
			}
			ReadCdBytes(reinterpret_cast<const uint8_t *>(source->data()), source->size(), "a record under recovery",
						row_form);
			bytes.clear();
			const size_t length = encoder.Encode(row_form, bytes, "a record under recovery");
			encoded[i].assign(reinterpret_cast<const char *>(bytes.data()), length < 9 ? 9 : length);
			if ((row_form.header & CD_VERSION_TAG) && row_form.end < source->size()) {
				encoded[i].append(*source, row_form.end, std::string::npos);  // what its version tag keeps
			}
		}
	} catch (FormatError &e) {
		if (why) {
			*why = e.what();  // a record that does not encode: the page is not rendered, its unit unrecoverable by it
		}
		return false;
	}
	return RenderSlots(out, false, encoded, size) || RenderSlots(out, true, encoded, size);
}

bool RecoveredPage::RenderSlots(std::vector<uint8_t> &out, bool without_ghosts, const std::vector<std::string> &records,
								size_t size) const {
	const size_t n = records.size();
	const bool with_ci = paged && !ci.empty();
	if (PAGE_HEADER_SIZE + (with_ci ? ci.size() : 0) + 2 * n > size) {
		return false;  // more slots than a page's slot array holds, empty ones too (fuzz_backup_recovery)
	}
	out.assign(size, 0);
	std::memcpy(out.data(), header.data(), RECOVERED_HEADER_BYTES);
	size_t at = PAGE_HEADER_SIZE;
	if (with_ci) {
		out[2] |= 0x80;
		std::memcpy(out.data() + at, ci.data(), ci.size());
		at += ci.size();
	} else if (paged) {
		out[2] &= static_cast<uint8_t>(~0x80);	// no CI: none claimed (a FORMAT_PAGE cleared it)
	}
	uint16_t ghosts = 0;
	for (size_t i = 0; i < n; i++) {
		const std::string &rec = records[i];
		uint16_t offset = 0;
		// Under accelerated database recovery a ghost may be a row yet, its delete an undone transaction's.
		const bool gone = without_ghosts && !rec.empty() && IsGhost(rec, cd) &&
						  !(undone && NamesTransaction(rec, cd, header[1] == 3 || header[1] == 4, *undone));
		if (!rec.empty() && !gone) {
			if (at + rec.size() + 2 * n > size) {
				return false;
			}
			std::memcpy(out.data() + at, rec.data(), rec.size());
			offset = static_cast<uint16_t>(at);
			at += rec.size();
			ghosts += IsGhost(rec, cd) ? 1 : 0;
		}
		PutU16(out.data() + size - 2 - 2 * i, offset);
	}
	if (at + 2 * n > size) {
		return false;
	}
	PutU16(out.data() + 22, static_cast<uint16_t>(n));
	PutU16(out.data() + 28, static_cast<uint16_t>(size - at - 2 * n));
	PutU16(out.data() + 30, static_cast<uint16_t>(at));
	PutU32(out.data() + 40, lsn.vlf);
	PutU32(out.data() + 44, lsn.block);
	PutU16(out.data() + 48, lsn.slot);
	PutU16(out.data() + 58, ghosts);
	return true;
}

uint64_t RecoveredPage::MemoryBytes() const {
	uint64_t bytes = sizeof(RecoveredPage) + slots.capacity() * sizeof(std::string) +
					 (ci.capacity() > 15 ? ci.capacity() : 0) + rendered.capacity();
	for (const auto &s : slots) {
		bytes += s.capacity() > 15 ? s.capacity() : 0;
	}
	return bytes;
}

uint64_t RecoveredState::MemoryBytes() const {
	uint64_t bytes = sizeof(*this);
	for (const auto &p : pages) {
		bytes += 32 + p.second.MemoryBytes();
	}
	bytes += allocated.size() * 32 + owner.size() * 40 + laid_out_at.size() * 48 + rowless.size() * 32 +
			 laid_out_iam.size() * 24 + changed_guarded.size() * 24 +
			 (row_count_base.size() + rows_logged.size() + row_delta.size()) * 48;
	for (const auto &f : formatted) {
		bytes += 64 + f.second.capacity() * sizeof(PagePointer);
	}
	for (const auto &u : unrecoverable) {
		bytes += 64 + u.second.capacity();
	}
	return bytes;
}

void RedoRowRecord(RecoveredPage &page, const LogRecord &r, const RecoveryUnit &unit) {
	Recovery::Apply(page, r, unit);
}

void UndoRowRecord(RecoveredPage &page, const LogRecord &r) {
	Recovery::UndoPhysical(page, r, RowLogElements(r, "a row record of the log tail"));
}

RecoveredState RecoverRecords(const LogRecordSource &next, const PageFetch &fetch, const TailBounds &bounds,
							  const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow,
							  const RecoveryContext *context) {
	Recovery recovery(fetch, plan, grow, context ? context->map : nullptr, context ? context->allocated : nullptr,
					  context ? context->spill : nullptr, context ? context->row_count_base : nullptr);
	if (context && context->spill) {
		recovery.ReadAheadBy(context->read_ahead);
	}
	return recovery.Run(next, bounds);
}

struct RecoveryRun::Impl {
	// The caller's fetch and grow kept here: a lambda handed as a std::function reference is a temporary.
	Impl(const PageFetch &page_fetch, const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow_by,
		 const LogMap &map)
		: fetch(page_fetch), grow(grow_by), recovery(fetch, plan, grow, &map, nullptr, nullptr) {}
	const PageFetch fetch;
	const std::function<void(uint64_t)> grow;
	Recovery recovery;
	bool redone = false;
	bool finished = false;
};

RecoveryRun::RecoveryRun(const PageFetch &fetch, const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow,
						 const LogMap &map)
	: impl_(new Impl(fetch, plan, grow, map)) {}

RecoveryRun::~RecoveryRun() = default;

void RecoveryRun::Redo(const LogRecordSource &next, const TailBounds &bounds) {
	if (impl_->finished) {
		throw std::logic_error("backup: a recovery run redone after it finished, or after a stage it did not load");
	}
	impl_->redone = true;
	impl_->recovery.Redo(next, bounds);
}

void RecoveryRun::Save(const StageSink &sink) const {
	if (impl_->finished) {
		throw std::logic_error("backup: a recovery run saved after it finished");
	}
	impl_->recovery.Save(sink);
}

bool RecoveryRun::Load(const StageSource &source, const std::function<bool(uint64_t key)> &carried) {
	if (impl_->redone || impl_->finished) {
		throw std::logic_error("backup: a redo stage loaded into a run that has redone");
	}
	impl_->redone = true;  // loaded or spent: no second stage
	try {
		if (impl_->recovery.Load(source, carried)) {
			return true;
		}
	} catch (...) {
		impl_->finished = true;
		throw;
	}
	impl_->finished = true;
	return false;
}

RecoveredState RecoveryRun::Finish(const TailBounds &bounds) {
	if (impl_->finished) {
		throw std::logic_error("backup: a recovery run finished twice");
	}
	impl_->finished = true;
	return impl_->recovery.Finish(bounds);
}

RecoveredState RecoverTail(const PageStore &store, LogTailCursor &cursor, const TailBounds &bounds,
						   const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow) {
	const LogRecordSource next = [&cursor](LogRecord &r) { return cursor.Next(r); };
	const PageFetch fetch = [&store](uint16_t file, uint32_t page, Page &out, bool whatever_allocated) {
		return whatever_allocated ? store.FetchAsCopied(file, page, out) : store.FetchForRedo(file, page, out);
	};
	return RecoverRecords(next, fetch, bounds, plan, grow);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
