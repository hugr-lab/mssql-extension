//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_versions.cpp
//
// The versions of a row under accelerated database recovery (backup/backup_versions.hpp).
//===----------------------------------------------------------------------===//

#include "backup/backup_versions.hpp"

#include "backup/backup_cd_writer.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_record.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

uint16_t U16(const uint8_t *p) {
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(U16(p)) | (static_cast<uint32_t>(U16(p + 2)) << 16);
}
//! A transaction id: its low six bytes, u32 low then u16 high, as a log record's header has them.
uint64_t TransactionId(const uint8_t *p) {
	return static_cast<uint64_t>(U32(p)) | (static_cast<uint64_t>(U16(p + 4)) << 32);
}

constexpr size_t PAGE_HEADER_BYTES = 96;
//! The version store's row: its fixed columns up to sec_version_rid, and the places of xdes_ts_push, subid_push and
//! that one, the row with the rest of a version too long for one (zero: none).
constexpr size_t STORE_FIXED = 44;
constexpr size_t STORE_TRANSACTION = 4;
constexpr size_t STORE_NESTED = 20;
constexpr size_t STORE_REST = 36;
//! A difference's bytes a part before the old ones: two lengths, two offsets, four not understood.
constexpr size_t PART_BYTES = 16;
//! A row's versions are walked this far: a crafted pointer could name its own row.
constexpr size_t MAX_STEPS = 100000;
constexpr size_t CD_MIN_RECORD = 9;
//! A tag's slot has a bit that is no part of it: set in most tags beside their row, in a few that point to the version
//! store (what it says is not known). A page has fewer slots than the bits below it count.
constexpr uint16_t SLOT_FLAG = 0x2000;
constexpr uint16_t SLOT_BITS = SLOT_FLAG - 1;
//! A forwarding stub, FixedVar or CD: a byte, then the page, file and slot its row is at.
constexpr size_t STUB_BYTES = 9;

bool Missing(ResolvedRecord &out, VersionMissing missing, const std::string &why) {
	out.outcome = ResolvedRecord::Outcome::NotFound;
	out.missing = missing;
	out.why = why;
	return false;
}

//! A FixedVar forwarded record (its version tag not in `r`) as its row's record would be at its first place, into
//! `out`: the back pointer, its last variable column, left out, and the variable columns' section with it when it is
//! the only one.
void WithoutBackPointer(const RecordView &r, std::vector<uint8_t> &out) {
	const size_t kept = r.var_count - 1u;
	const size_t ends = static_cast<size_t>(r.var_ends - r.data);
	const size_t data_end = r.VarStart(kept);
	const size_t shift = kept ? 2 : 4;	// its end offset, and the count when nothing is left to count
	out.assign(r.data, r.data + ends - (kept ? 0 : 2));
	out[0] = static_cast<uint8_t>(out[0] & ~0x0E);	// RECORD_PRIMARY
	if (kept) {
		out[ends - 2] = static_cast<uint8_t>(kept);
		out[ends - 1] = static_cast<uint8_t>(kept >> 8);
	} else {
		out[0] = static_cast<uint8_t>(out[0] & ~STATUS_VARIABLE);
	}
	for (size_t i = 0; i < kept; i++) {
		const uint16_t raw = r.RawVarEnd(i);
		const uint16_t end = static_cast<uint16_t>(((raw & 0x7FFF) - shift) | (raw & 0x8000));
		out.push_back(static_cast<uint8_t>(end));
		out.push_back(static_cast<uint8_t>(end >> 8));
	}
	out.insert(out.end(), r.data + ends + 2u * r.var_count, r.data + data_end);
}

//! The record before the difference that follows its tag: `record`'s `body` bytes with each part's old bytes put back.
//! The difference is of `rest` bytes, all of them its own. A difference of no parts changed the tag alone.
bool Undo(const uint8_t *record, size_t body, const uint8_t *diff, size_t rest, ResolvedRecord &out) {
	const uint32_t n = rest >= 4 ? U32(diff) : 0;
	if (rest < 4 || n > (rest - 4) / PART_BYTES) {
		return Missing(out, VersionMissing::Unknown, "a difference that runs past its page");
	}
	const size_t offsets = 4 + 8u * n;
	// The lengths of every part, their offsets, the bytes not understood, then every part's old bytes.
	size_t old_at = 4 + PART_BYTES * n;
	out.bytes.clear();
	size_t from = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (old_at > rest) {
			return Missing(out, VersionMissing::Unknown, "a difference that runs past its page");
		}
		const size_t new_size = U32(diff + 4 + 8u * i);
		const size_t old_size = U32(diff + 8 + 8u * i);
		const size_t new_offset = U16(diff + offsets + 4u * i);
		const size_t old_offset = U16(diff + offsets + 2 + 4u * i);
		if (new_offset < from || new_offset > body || new_size > body - new_offset || old_size > rest - old_at) {
			return Missing(out, VersionMissing::Unknown, "a difference that does not lie in its record");
		}
		out.bytes.insert(out.bytes.end(), record + from, record + new_offset);
		if (out.bytes.size() != old_offset) {
			return Missing(out, VersionMissing::Unknown, "a difference whose old and new offsets disagree");
		}
		out.bytes.insert(out.bytes.end(), diff + old_at, diff + old_at + old_size);
		old_at += old_size;
		from = new_offset + new_size;
	}
	if (old_at != rest) {
		return Missing(out, VersionMissing::Unknown, "a difference of another length than its tag says");
	}
	out.bytes.insert(out.bytes.end(), record + from, record + body);
	return true;
}

//! `bytes` as a row's record: no tag, not deleted.
void MakeRow(std::vector<uint8_t> &bytes, TaggedForm form) {
	if (form == TaggedForm::Compressed) {
		const uint8_t type = (bytes[0] >> 2) & 7;
		const uint8_t kept = type == CD_TYPE_FORWARDED ? static_cast<uint8_t>(CD_TYPE_FORWARDED << 2) : 0;
		bytes[0] = static_cast<uint8_t>((bytes[0] & ~(CD_VERSION_TAG | 0x1C)) | kept);
		if (bytes.size() < CD_MIN_RECORD) {
			bytes.resize(CD_MIN_RECORD, 0);
		}
		return;
	}
	uint8_t type = (bytes[0] >> 1) & 7;
	if (form == TaggedForm::Lob) {
		type = RECORD_BLOB_FRAGMENT;
	} else if (type != RECORD_FORWARDED) {
		type = RECORD_PRIMARY;
	}
	const uint8_t kept = static_cast<uint8_t>(type << 1);
	bytes[0] = static_cast<uint8_t>((bytes[0] & ~(STATUS_VERSION_TAG | 0x0E)) | kept);
}

}  // namespace

VersionTag::Kind VersionTag::Which() const {
	if (address & 0x80000000u) {
		return Kind::Stored;
	}
	if ((slot | SLOT_FLAG) != 0xFFFC) {	 // 0xFFFC and 0xDFFC are met, the same otherwise
		return Kind::Other;				 // another database's row versioning, or a form not met
	}
	switch (form & 0x1F) {	// the bits above are Length()
	case 1:
		return Kind::Same;
	case 2:
		return Kind::Difference;
	case 3:
		return Kind::Inserted;
	default:
		return Kind::Other;
	}
}

VersionTag ReadVersionTag(const uint8_t *tag) {
	VersionTag t;
	t.address = U32(tag);
	t.form = U16(tag + 4);
	t.slot = U16(tag + 6);
	if (t.Which() == VersionTag::Kind::Stored) {
		t.slot &= SLOT_BITS;
	}
	t.transaction = TransactionId(tag + 8);
	return t;
}

//===----------------------------------------------------------------------===//
// Which transactions
//===----------------------------------------------------------------------===//

void UndoneTransactions::Add(uint64_t transaction) {
	whole_.insert(transaction);
}

namespace {

//! The first of the sorted ranges that ends at `nested` or after it.
std::vector<std::pair<uint32_t, uint32_t>>::const_iterator RangeAt(
	const std::vector<std::pair<uint32_t, uint32_t>> &ranges, uint32_t nested) {
	return std::lower_bound(ranges.begin(), ranges.end(), nested,
							[](const std::pair<uint32_t, uint32_t> &r, uint32_t n) { return r.second < n; });
}

}  // namespace

void UndoneTransactions::AddNested(uint64_t transaction, uint32_t first, uint32_t last) {
	// Kept in order and apart: each checkpoint lists them again, and a savepoint's rollback covers the ones inside it.
	auto &ranges = nested_[transaction];
	const auto from = ranges.begin() + (RangeAt(ranges, first) - ranges.cbegin());
	auto to = from;
	for (; to != ranges.end() && to->first <= last; ++to) {
		first = std::min(first, to->first);
		last = std::max(last, to->second);
	}
	if (from == to) {
		ranges.insert(from, std::make_pair(first, last));
		return;
	}
	*from = std::make_pair(first, last);
	ranges.erase(from + 1, to);
}

void UndoneTransactions::Merge(const UndoneTransactions &other) {
	whole_.insert(other.whole_.begin(), other.whole_.end());
	for (const auto &n : other.nested_) {
		for (const auto &range : n.second) {
			AddNested(n.first, range.first, range.second);
		}
	}
}

void UndoneTransactions::Forget(uint64_t transaction) {
	whole_.erase(transaction);
	nested_.erase(transaction);
}

bool UndoneTransactions::Undone(uint64_t transaction, uint32_t nested) const {
	if (whole_.count(transaction)) {
		return true;
	}
	auto n = nested_.find(transaction);
	if (n == nested_.end()) {
		return false;
	}
	const auto range = RangeAt(n->second, nested);
	return range != n->second.end() && range->first <= nested;
}

size_t UndoneTransactions::MemoryBytes() const {
	size_t bytes = whole_.size() * 48;
	for (auto &n : nested_) {
		bytes += 96 + n.second.capacity() * sizeof(n.second[0]);
	}
	return bytes;
}

//===----------------------------------------------------------------------===//
// The record
//===----------------------------------------------------------------------===//

VersionResolver::Parts VersionResolver::Read(const uint8_t *record, size_t limit, TaggedForm form, const char *what) {
	Parts p;
	size_t tag_at = 0;
	if (form == TaggedForm::Compressed) {
		ReadCdBytes(record, limit, what, cd_);
		if (cd_.kind == CdRecord::Kind::Stub) {
			return p;
		}
		const uint8_t type = (cd_.header >> 2) & 7;
		if (type == CD_TYPE_GHOST_FORWARDED) {
			p.ghost_forwarded = true;
			cd_.BackPointer(p.home.page, p.home.file, p.home.slot);
		}
		p.deleted = cd_.kind == CdRecord::Kind::Ghost;
		p.tagged = (cd_.header & CD_VERSION_TAG) != 0;
		p.whole = type != CD_TYPE_GHOST_VERSION && type != CD_TYPE_GHOST_FORWARDED;
		tag_at = type == CD_TYPE_GHOST_VERSION ? 1 : cd_.end - (p.tagged ? VERSION_TAG_BYTES : 0);
	} else if (form == TaggedForm::Lob) {
		const ByteReader b(record, limit, what, 0);
		const uint8_t status = b.U8(0);
		const uint8_t type = (status >> 1) & 7;
		if (type != RECORD_BLOB_FRAGMENT && type != RECORD_GHOST_DATA && type != RECORD_GHOST_VERSION) {
			return p;
		}
		p.deleted = type != RECORD_BLOB_FRAGMENT;
		p.whole = type != RECORD_GHOST_VERSION;
		p.tagged = (status & STATUS_VERSION_TAG) != 0;
		tag_at = p.whole ? b.U16(2) : 1;  // a fragment says its length, the tag left out
		b.Require(0, tag_at < 4 && p.whole ? limit + 1 : tag_at);
	} else {
		const RecordView r = ReadRecordBytes(record, limit, 0, what);
		const uint8_t type = r.Type();
		if (type != RECORD_PRIMARY && type != RECORD_FORWARDED && type != RECORD_GHOST_DATA &&
			type != RECORD_GHOST_VERSION) {
			return p;
		}
		if (r.GhostForwarded()) {
			const ByteReader b = r.var_count ? r.Var(r.var_count - 1, "a back pointer") : ByteReader(record, 0, what);
			p.ghost_forwarded = true;
			p.home.page = b.U32(2);
			p.home.file = b.U16(6);
			p.home.slot = b.U16(8);
		}
		p.deleted = type == RECORD_GHOST_DATA || type == RECORD_GHOST_VERSION;
		p.tagged = r.HasVersionTag();
		p.whole = type != RECORD_GHOST_VERSION && !p.ghost_forwarded;
		tag_at = type != RECORD_GHOST_VERSION ? r.End() - (p.tagged ? VERSION_TAG_BYTES : 0) : 1;
	}
	p.row = true;
	p.body = tag_at;
	if (p.tagged) {
		if (tag_at + VERSION_TAG_BYTES > limit) {
			throw FormatError(std::string("backup: ") + what + "'s version tag runs past its page's records");
		}
		p.tag = ReadVersionTag(record + tag_at);
	}
	return p;
}

const std::vector<uint8_t> *VersionResolver::KeptPage(uint16_t file, uint32_t page, std::string &why) {
	const uint64_t key = (static_cast<uint64_t>(file) << 32) | page;
	for (auto it = kept_.begin(); it != kept_.end(); ++it) {
		if (it->first == key) {
			kept_.splice(kept_.begin(), kept_, it);
			return &kept_.front().second;
		}
	}
	std::vector<uint8_t> bytes;
	if (!pages_.ReadPage(file, page, bytes, why) || bytes.size() != PAGE_SIZE) {
		return nullptr;
	}
	if (kept_.size() >= MAX_PAGES) {
		kept_.pop_back();
	}
	kept_.emplace_front(key, std::move(bytes));
	return &kept_.front().second;
}

const uint8_t *VersionResolver::RecordAt(const RecordPlace &at, bool &read, std::string &why) {
	const std::vector<uint8_t> *page = KeptPage(at.file, at.page, why);
	read = page != nullptr;
	if (!page) {
		return nullptr;
	}
	const size_t slots = ReadPageHeader(page->data()).slot_count;
	const size_t offset = at.slot < slots && PAGE_HEADER_BYTES + 2 * slots <= PAGE_SIZE
							  ? U16(page->data() + PAGE_SIZE - 2 - 2u * at.slot)
							  : 0;
	return offset >= PAGE_HEADER_BYTES && offset + STUB_BYTES <= PAGE_SIZE - 2 * slots ? page->data() + offset
																					   : nullptr;
}

bool VersionResolver::StubAt(const RecordPlace &home, TaggedForm form, RecordPlace &named, std::string &why) {
	bool read = false;
	const uint8_t *stub = RecordAt(home, read, why);
	named = RecordPlace();
	if (stub) {
		const uint8_t type = form == TaggedForm::Compressed ? (*stub >> 2) & 7 : (*stub >> 1) & 7;
		if (type == (form == TaggedForm::Compressed ? CD_TYPE_STUB : RECORD_FORWARDING_STUB)) {
			named.page = U32(stub + 1);
			named.file = U16(stub + 5);
			named.slot = U16(stub + 7);
		}
	}
	return read;
}

bool VersionResolver::IsHere(const RecordPlace &home, const RecordPlace *place, TaggedForm form, ResolvedRecord &out) {
	std::string why = "where the record lies is not said";
	RecordPlace named;
	if (!place || !StubAt(home, form, named, why)) {
		return Missing(out, VersionMissing::Unreadable,
					   "the row's first place " + std::to_string(home.file) + ":" + std::to_string(home.page) + ":" +
						   std::to_string(home.slot) + " is not read: " + why);
	}
	if (named == *place) {
		return true;
	}
	out.outcome = ResolvedRecord::Outcome::NoRow;  // the row moved on, or is gone from the heap
	return false;
}

bool VersionResolver::Left(const RecordPlace &home, const RecordPlace &place, TaggedForm form) {
	std::string why;
	RecordPlace named;
	if (!StubAt(home, form, named, why) || named == place) {
		return false;
	}
	if (named == RecordPlace()) {
		return true;  // the row is back at its first place, or gone
	}
	bool read = false;
	const uint8_t *record = RecordAt(named, read, why);
	if (!record) {
		return false;
	}
	RecordPlace back;
	try {
		const uint8_t *page = kept_.front().second.data();	// RecordAt's: the record ends before its slot array
		const size_t limit = static_cast<size_t>(page + PAGE_SIZE - 2 * ReadPageHeader(page).slot_count - record);
		if (form == TaggedForm::Compressed) {
			ReadCdBytes(record, limit, "a moved row's record", cd_);
			if (cd_.kind != CdRecord::Kind::Forwarded && ((cd_.header >> 2) & 7) != CD_TYPE_GHOST_FORWARDED) {
				return false;
			}
			cd_.BackPointer(back.page, back.file, back.slot);
		} else {
			const RecordView r = ReadRecordBytes(record, limit, 0, "a moved row's record");
			if ((r.Type() != RECORD_FORWARDED && !r.GhostForwarded()) || !r.var_count) {
				return false;
			}
			const ByteReader b = r.Var(r.var_count - 1, "a back pointer");
			back.page = b.U32(2);
			back.file = b.U16(6);
			back.slot = b.U16(8);
		}
	} catch (const FormatError &) {
		return false;  // no record of a row: whoever reads that page says so
	}
	return back == home;
}

bool VersionResolver::StoreRow(uint16_t file, uint32_t page_id, uint16_t slot, uint64_t transaction, const char *what,
							   RecordView &row, ResolvedRecord &out) {
	std::string why;
	const std::vector<uint8_t> *page = KeptPage(file, page_id, why);
	if (!page) {
		return Missing(out, VersionMissing::Unreadable,
					   "the version store's page " + std::to_string(file) + ":" + std::to_string(page_id) +
						   " is not read: " + why);
	}
	const std::string at =
		"the version store's row " + std::to_string(file) + ":" + std::to_string(page_id) + ":" + std::to_string(slot);
	const PageHeader header = ReadPageHeader(page->data());
	const size_t slots = header.slot_count;
	if (header.type != 1 || slot >= slots || PAGE_HEADER_BYTES + 2 * slots > PAGE_SIZE ||
		U16(page->data() + PAGE_SIZE - 2 - 2u * slot) < PAGE_HEADER_BYTES) {
		return Missing(out, VersionMissing::Cleaned, at + " is not there");
	}
	try {
		row = ReadSlot(page->data(), PAGE_SIZE, static_cast<uint16_t>(slots), slot, what);
	} catch (const FormatError &e) {
		// The page went to a table of another form once the server's cleaner had freed it.
		return Missing(out, VersionMissing::Cleaned, at + " is no record of it: " + e.what());
	}
	if (row.Type() != RECORD_PRIMARY || row.fixed_end < STORE_FIXED || row.var_count == 0 ||
		TransactionId(row.data + STORE_TRANSACTION) != transaction) {
		return Missing(out, VersionMissing::Cleaned, at + " is not the version of its transaction");
	}
	if (row.VarComplex(row.var_count - 1)) {
		return Missing(out, VersionMissing::OffRow, at + " keeps the version off row");
	}
	return true;
}

bool VersionResolver::Follow(const VersionTag &tag, const char *what, uint32_t &nested, ResolvedRecord &out) {
	RecordView r;
	if (!StoreRow(tag.File(), tag.Page(), tag.slot, tag.transaction, what, r, out)) {
		return false;
	}
	nested = U32(r.data + STORE_NESTED);
	const uint8_t *rest = r.data + STORE_REST;
	const uint32_t rest_page = U32(rest);
	const uint16_t rest_file = U16(rest + 4), rest_slot = U16(rest + 6);
	step_.assign(r.data + r.VarStart(r.var_count - 1), r.data + r.VarEnd(r.var_count - 1));
	if (rest_page || rest_file || rest_slot) {
		if (!StoreRow(rest_file, rest_page, rest_slot, tag.transaction, what, r, out)) {
			return false;
		}
		step_.insert(step_.end(), r.data + r.VarStart(r.var_count - 1), r.data + r.VarEnd(r.var_count - 1));
	}
	return true;
}

void VersionResolver::Resolve(const uint8_t *record, size_t limit, TaggedForm form, const char *what,
							  ResolvedRecord &out, const RecordPlace *place, const PageCompression *ci) {
	out.outcome = ResolvedRecord::Outcome::AsStored;
	out.missing = VersionMissing::None;
	out.row_form = false;
	out.moved = false;
	const uint8_t *at = record;
	bool followed = false;
	VersionTag kept;
	size_t stored = 0;	// the steps into the version store: a loop has one of them at least
	for (size_t step = 0; step < MAX_STEPS; step++) {
		Parts p;
		try {
			p = Read(at, limit, form, what);
		} catch (const FormatError &e) {
			if (!followed) {
				throw;	// the page's own record
			}
			Missing(out, VersionMissing::Unknown, std::string("a version that is no record: ") + e.what());
			return;
		}
		if (!p.row) {
			if (followed) {
				Missing(out, VersionMissing::Unknown, "a version that is no row's record");
			}
			return;
		}
		if (p.ghost_forwarded && !followed) {
			out.moved = true;
			out.home = p.home;
		}
		uint32_t nested = p.tag.Nested();
		const VersionTag::Kind kind = p.tag.Which();
		bool undone = p.tagged && undone_.Names(p.tag.transaction);
		if (undone && p.ghost_forwarded && !IsHere(p.home, place, form, out)) {
			return;
		}
		if (undone && kind == VersionTag::Kind::Other) {
			Missing(out, VersionMissing::Unknown, "a version tag of a form not met");
			return;
		}
		if (undone && kind == VersionTag::Kind::Stored && !Follow(p.tag, what, nested, out)) {
			return;
		}
		undone = undone && undone_.Undone(p.tag.transaction, nested);
		if (!undone) {
			if (p.deleted) {
				out.outcome = ResolvedRecord::Outcome::NoRow;
			} else if (followed) {
				out.bytes.resize(p.body);  // `at` is out.bytes
				MakeRow(out.bytes, form);
				out.outcome = ResolvedRecord::Outcome::Rebuilt;
			}
			return;
		}
		if (kind == VersionTag::Kind::Inserted) {
			out.outcome = ResolvedRecord::Outcome::NoRow;
			return;
		}
		if (kind == VersionTag::Kind::Stored) {
			// A crafted version may name itself, or one before it: compared with one kept at every power of two.
			if (stored && p.tag.address == kept.address && p.tag.form == kept.form && p.tag.slot == kept.slot) {
				Missing(out, VersionMissing::Unknown, "versions that name one another");
				return;
			}
			if ((stored & (stored - 1)) == 0) {
				kept = p.tag;
			}
			stored++;
			out.bytes.swap(step_);
			at = out.bytes.data();
			limit = out.bytes.size();
			followed = true;
			out.row_form = form == TaggedForm::Compressed;
			continue;
		}
		const size_t after = p.body + VERSION_TAG_BYTES;
		const size_t length = p.tag.Length();
		if (length > limit - after) {
			Missing(out, VersionMissing::Unknown, "a version beside its row that runs past its page");
			return;
		}
		if (kind == VersionTag::Kind::Same && length) {
			// The whole record before, where a difference would be no shorter: a short row's.
			step_.assign(at + after, at + after + length);
			out.bytes.swap(step_);
			at = out.bytes.data();
			limit = length;
			followed = true;
			out.row_form = form == TaggedForm::Compressed;
			continue;
		}
		if (!p.whole) {
			Missing(out, VersionMissing::Unknown, "a deleted row's record without its values");
			return;
		}
		if (followed) {
			step_.swap(out.bytes);	// `at` stays: a swap moves no element
		}
		if (kind == VersionTag::Kind::Same) {
			out.bytes.assign(at, at + p.body);
		} else {
			const uint8_t *now = at;
			size_t body = p.body;
			if (form == TaggedForm::Compressed && ci && ci->present && !out.row_form) {
				row_form_.clear();
				body = CdRecordRowForm(cd_, ci, row_form_, values_, what) - VERSION_TAG_BYTES;	// cd_ is `at`, tagged
				now = row_form_.data();
				out.row_form = true;
			}
			if (form == TaggedForm::FixedVar) {
				// The difference is of the row's record, which a forwarded one's back pointer is no part of.
				const RecordView r = ReadRecordBytes(at, p.body, 0, what);
				if (r.Type() == RECORD_FORWARDED && r.var_count) {
					WithoutBackPointer(r, row_form_);
					now = row_form_.data();
					body = row_form_.size();
				}
			}
			// A CD record is padded to its least length, and the difference is of the padded one.
			uint8_t padded[CD_MIN_RECORD] = {};
			if (form == TaggedForm::Compressed && body < CD_MIN_RECORD) {
				std::copy(now, now + body, padded);
				now = padded;
				body = CD_MIN_RECORD;
			}
			if (!Undo(now, body, at + after, length, out)) {
				return;
			}
		}
		if (out.bytes.empty()) {
			Missing(out, VersionMissing::Unknown, "a version of no bytes");
			return;
		}
		MakeRow(out.bytes, form);
		out.outcome = ResolvedRecord::Outcome::Rebuilt;
		return;
	}
	Missing(out, VersionMissing::Unknown, "a row with more versions than are followed");
}

bool VersionResolver::PageHolds(const uint8_t *page, TaggedForm form, const char *what) {
	const size_t slots = ReadPageHeader(page).slot_count;
	if (PAGE_HEADER_BYTES + 2 * slots > PAGE_SIZE) {
		throw FormatError(std::string("backup: ") + what + ": a page of " + std::to_string(slots) + " slots");
	}
	const size_t slot_array = PAGE_SIZE - 2 * slots;
	const uint8_t tagged = form == TaggedForm::Compressed ? CD_VERSION_TAG : STATUS_VERSION_TAG;
	for (size_t slot = 0; slot < slots; slot++) {
		const size_t offset = U16(page + PAGE_SIZE - 2 - 2 * slot);
		if (offset < PAGE_HEADER_BYTES || offset >= slot_array || !(page[offset] & tagged)) {
			continue;  // freed, or no tag: its reader names a crafted one
		}
		const Parts p = Read(page + offset, slot_array - offset, form, what);
		if (p.row && p.tagged && undone_.Names(p.tag.transaction)) {
			return true;
		}
	}
	return false;
}

namespace {

//! The version store's pages through the page store of the state the record is of.
class StorePages : public VersionPages {
public:
	explicit StorePages(const PageStore &store) : store_(store) {}
	bool ReadPage(uint16_t file, uint32_t page, std::vector<uint8_t> &out, std::string &why) override {
		try {
			if (store_.Fetch(file, page, page_) != PageState::Present) {
				why = "it is not in use, or was taken into use while the backup ran";
				return false;
			}
		} catch (FileChangedError &) {
			throw;	// the file changed under the statement: no page's answer
		} catch (FormatError &e) {
			why = e.what();
			return false;
		}
		out = page_.bytes;
		return true;
	}

private:
	const PageStore &store_;
	Page page_;
};

}  // namespace

VersionResolver *PageVersions::Of(const Page &page) {
	if (!page.versions) {
		return nullptr;
	}
	return &ResolverOf(*page.versions);
}

VersionResolver &PageVersions::ResolverOf(const PageStore &store) {
	if (store_ != &store) {
		static const UndoneTransactions NONE;
		store_ = &store;
		resolver_.reset();
		pages_.reset(new StorePages(store));
		resolver_.reset(new VersionResolver(store.Undone() ? *store.Undone() : NONE, *pages_));
	}
	return *resolver_;
}

bool PageVersions::Left(const PageStore &store, const RecordPlace &home, const RecordPlace &place, TaggedForm form) {
	return store.RowVersions() && ResolverOf(store).Left(home, place, form);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
