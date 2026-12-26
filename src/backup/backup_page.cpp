#include "backup/backup_page.hpp"

#include "backup/backup_versions.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr uint8_t PAGE_HEADER_VERSION = 1;
static constexpr uint8_t PAGE_TYPE_PAD = 101;

std::string PagePointer::ToString() const {
	return std::to_string(file) + ":" + std::to_string(page);
}

PagePointer ReadPagePointer(const ByteReader &reader, size_t offset) {
	PagePointer p;
	p.page = reader.U32(offset);
	p.file = reader.U16(offset + 4);
	return p;
}

PageHeader ReadPageHeader(const uint8_t *page) {
	ByteReader r(page, PAGE_HEADER_SIZE, "a page header", 0);
	PageHeader h;
	h.version = r.U8(0);
	h.type = r.U8(1);
	h.type_flags = r.U8(2);
	h.level = r.U8(3);
	h.flags = r.U16(4);
	h.index_id = r.U16(6);
	h.prev = ReadPagePointer(r, 8);
	h.fixed_length = r.U16(14);
	h.next = ReadPagePointer(r, 16);
	h.slot_count = r.U16(22);
	h.object_id = r.U32(24);
	h.free_count = r.U16(28);
	h.free_data = r.U16(30);
	h.page_id = ReadPagePointer(r, 32);
	h.lsn.vlf = r.U32(40);
	h.lsn.block = r.U32(44);
	h.lsn.slot = r.U16(48);
	h.ghost_count = r.U16(58);
	return h;
}

//! What a copy that is not a page holds, and the backup's data passes, for its refusal: a zero unit beside
//! one pass is not taken as a page that became live while the backup ran (IsPendingCopy), and a version
//! that copies such a page in another form is told apart only by this.
static std::string DescribeCopy(const PageIndex &index, const Page &copy) {
	std::string passes;
	for (size_t i = 0; i < index.PassCount(); i++) {
		passes += (passes.empty() ? "" : ", ") + std::to_string(index.Pass(i).number);
	}
	std::string out = "the backup's data passes: " + (passes.empty() ? std::string("none") : passes) + "; ";
	size_t nonzero = 0, first = copy.bytes.size();
	for (size_t i = 0; i < copy.bytes.size(); i++) {
		if (copy.bytes[i]) {
			nonzero++;
			first = std::min(first, i);
		}
	}
	if (nonzero == 0) {
		return out + "the copy all zeros";
	}
	static const char *HEX = "0123456789abcdef";
	std::string bytes;
	for (size_t i = first; i < copy.bytes.size() && i < first + 32; i++) {
		bytes += HEX[copy.bytes[i] >> 4];
		bytes += HEX[copy.bytes[i] & 0xF];
	}
	return out + std::to_string(nonzero) + " non-zero bytes in the copy, from offset " + std::to_string(first) + ": " +
		   bytes;
}

PageStore::PageStore(const PageIndex &index, const AllocationMap &allocation, const RecoveredPages *recovered)
	: index_(index), allocation_(allocation), recovered_(recovered) {}

void PageStore::UseUndone(const UndoneTransactions *undone) {
	undone_ = undone && !undone->Empty() ? undone : nullptr;
	row_versions_ = row_versions_ || undone;
}

void PageStore::NoteUnresolved(const std::string &why) const {
	std::lock_guard<std::mutex> guard(unresolved_lock_);
	if (unresolved_.empty()) {
		unresolved_ = why;
	}
}

std::string PageStore::Unresolved() const {
	std::lock_guard<std::mutex> guard(unresolved_lock_);
	return unresolved_;
}

bool PageStore::IsLive(uint16_t file, uint32_t page) const {
	if (recovered_) {
		auto a = recovered_->Meta().allocated.find(RecoveredPages::Key(file, page));
		if (a != recovered_->Meta().allocated.end()) {
			return a->second || AllocationMap::IsAllocationPage(file, page);
		}
	}
	return allocation_.IsLive(file, page);
}

bool PageStore::FromRecovered(uint16_t file, uint32_t page, Page &out) const {
	if (!recovered_) {
		return false;
	}
	if (!recovered_->PageBytes(RecoveredPages::Key(file, page), out.bytes)) {
		return false;
	}
	out.header = ReadPageHeader(out.bytes.data());
	return true;
}

void PageStore::ThrowPending(const PagePointer &p) const {
	if (LogVersionCopy()) {
		throw PendingPageError("backup: page " + p.ToString() +
								   " was laid out by a log backup of the log version's path, after its copy: its "
								   "content is recovery's",
							   this);
	}
	throw PendingPageError("backup: page " + p.ToString() +
							   " became live while the backup ran: its content is in the backup's log tail only (a "
							   "fuzzy backup), replayed only under recovery := true",
						   this);
}

bool PageStore::Read(uint16_t file, uint32_t page, Page &out) const {
	const PageState state = Fetch(file, page, out);
	if (state == PageState::Pending) {
		PagePointer p;
		p.file = file;
		p.page = page;
		ThrowPending(p);
	}
	return state == PageState::Present;
}

//! A copy that is all zeros, or one that names the page wanted: what a version-0 copy must be to be the
//! page's own (IsPendingCopy and Fetch draw the line here, both by this; review of #591).
static bool ZeroOrNamesItself(const PagePointer &want, const Page &copy) {
	const bool zero = std::all_of(copy.bytes.begin(), copy.bytes.end(), [](uint8_t b) { return b == 0; });
	return zero || copy.header.page_id == want;
}

bool PageStore::HasLaterPass() const {
	for (size_t i = 0; i < index_.PassCount(); i++) {
		if (index_.Pass(i).number > 0) {
			return true;
		}
	}
	return false;
}

bool PageStore::IsPendingCopy(const PagePointer &want, const Page &copy) const {
	// Only a backup that ran under changes: a second pass is the server copying what changed during the
	// first (load fixture, 2022). In a quiet backup -- one pass -- a live page whose copy is a zero
	// unit is a locator's or a short backup's fault, refused below as not a page.
	if (!HasLaterPass()) {
		return false;
	}
	// A unit with bytes in it that names another page (E6's F2 units carry a page id) is a misplaced
	// copy, not a pending one: the id check below refuses it.
	return ZeroOrNamesItself(want, copy);
}

void PageStore::ThrowUncopied(const PagePointer &want, const std::string &message) const {
	if (!HasLaterPass()) {
		throw ZeroCopyError(message, want, this);
	}
	throw FormatError(message);
}

void PageStore::CheckLeftOut(uint16_t file, uint32_t page) const {
	if (const auto *left_out = allocation_.LeftOut(file)) {
		throw LeftOutPageError("backup: page " + std::to_string(file) + ":" + std::to_string(page) + " is of " +
								   left_out->name + ", which the backup leaves out",
							   this);
	}
}

PageState PageStore::Fetch(uint16_t file, uint32_t page, Page &out) const {
	if (!IsLive(file, page)) {
		CheckLeftOut(file, page);
		return PageState::NotLive;
	}
	return FetchAsCopied(file, page, out);
}

PageState PageStore::FetchForRedo(uint16_t file, uint32_t page, Page &out) const {
	if (LogVersionCopy() && !IsLive(file, page)) {
		if (index_.InLogExtents(file, page)) {
			return FetchAsCopied(file, page, out);
		}
		if (!allocation_.HoldsPfsOf(file, page) && !allocation_.LeftOut(file)) {
			return PageState::Pending;
		}
	}
	return Fetch(file, page, out);
}

PageState PageStore::FetchAsCopied(uint16_t file, uint32_t page, Page &out) const {
	out.versions = undone_ ? this : nullptr;
	if (FromRecovered(file, page, out)) {
		return PageState::Present;
	}
	if (recovered_ && recovered_->Meta().laid_out.count(RecoveredPages::Key(file, page))) {
		return PageState::Pending;	// an IAM page the tail laid out after its copy, which is another page's
	}
	PagePointer want;
	want.file = file;
	want.page = page;
	// A live page is in a full backup's first pass (E12), unless it was taken into use while a backup of one
	// data pass ran, past the data the pass copies (see the pad below): a ZeroCopyError, Pending when the
	// backup's log tail formats the page. Otherwise -- and always beside a later pass, which copies such a
	// page -- an index that does not find it searched wrongly or the backup is short, refused.
	bool copied = false;
	try {
		copied = allocation_.MayHoldCopy(file, page) && index_.ReadPage(file, page, out.bytes, true);
	} catch (PageVerifyError &e) {
		throw UnreadablePageError(e.what(), this);
	}
	return CheckCopy(want, copied, out);
}

bool PageStore::AllRecovered(uint16_t file, uint32_t first) const {
	for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
		if (!recovered_->Holds(RecoveredPages::Key(file, first + k)) && IsLive(file, first + k)) {
			return false;
		}
	}
	return true;
}

bool PageStore::LoadExtent(uint16_t file, uint32_t page, ExtentCopy &out) const {
	if (!IsLive(file, page)) {
		// Read only for a live page, as Fetch reads a page: another object's live pages in the extent (a mixed
		// extent) never make a reader of this one read it, nor search for it.
		CheckLeftOut(file, page);
		return false;
	}
	if (!allocation_.MayHoldCopy(file, page) || (recovered_ && AllRecovered(file, page - page % PAGES_PER_EXTENT))) {
		// Spec 090 C3: every page a reader can ask of it is recovery's (FetchIn asks it first): its copy, which
		// recovery read, is not read again. An added file's page may have none (AllocationMap::AddedFiles). What `out`
		// knows of the chain's next block stays as it was: checked against the extent asked for before it is used, as
		// ever.
		out.file = file;
		out.first = page - page % PAGES_PER_EXTENT;
		out.copied = false;
		out.by_next_block = false;
		return true;
	}
	// `out` still names the extent it held: ReadExtent tries the chain's next block after it first (spec 097 D8).
	index_.ReadExtent(file, page, out, true);
	return true;
}

bool PageStore::PrefetchExtent(uint16_t file, uint32_t page, PrefetchCursor &cursor) const {
	DirectReads direct;	 // for the file layer's cache, not for a window of this thread's
	if (!IsLive(file, page)) {
		return false;  // as LoadExtent: never read for a page that is not live
	}
	if (!allocation_.MayHoldCopy(file, page) || (recovered_ && AllRecovered(file, page - page % PAGES_PER_EXTENT))) {
		return true;  // as LoadExtent: its copy is read by nobody
	}
	index_.PrefetchExtent(file, page, cursor);
	return true;
}

PageState PageStore::FetchIn(const ExtentCopy &extent, uint32_t page, Page &out) const {
	out.versions = undone_ ? this : nullptr;
	if (page - page % PAGES_PER_EXTENT != extent.first) {
		throw FormatError("backup: page " + std::to_string(extent.file) + ":" + std::to_string(page) +
						  " is not of the extent read (" + std::to_string(extent.file) + ":" +
						  std::to_string(extent.first) + ")");
	}
	if (!IsLive(extent.file, page)) {
		return PageState::NotLive;
	}
	if (FromRecovered(extent.file, page, out)) {
		return PageState::Present;
	}
	PagePointer want;
	want.file = extent.file;
	want.page = page;
	const uint32_t k = page - extent.first;
	if (extent.copied) {
		if (!extent.failed[k].empty()) {
			if (extent.unreadable[k]) {
				throw UnreadablePageError(extent.failed[k], this);
			}
			throw FormatError(extent.failed[k]);
		}
		const auto *unit = extent.units.data() + static_cast<size_t>(k) * PAGE_SIZE;
		out.bytes.assign(unit, unit + PAGE_SIZE);
	}
	return CheckCopy(want, extent.copied, out);
}

bool PageStore::ReadIn(const ExtentCopy &extent, uint32_t page, Page &out) const {
	const PageState state = FetchIn(extent, page, out);
	if (state == PageState::Pending) {
		PagePointer p;
		p.file = extent.file;
		p.page = page;
		ThrowPending(p);
	}
	return state == PageState::Present;
}

PageState PageStore::CheckCopy(const PagePointer &want, bool copied, Page &out) const {
	// Spec 090: over recovered pages, a page the tail laid out that recovery holds no state of -- an index's page, no
	// row of a recovered unit -- has no copy to find (its extent taken after the copy, now on its unit's IAM chain):
	// Pending, as a page taken into use while the backup ran is (lane 2022, load_full: 1:49196).
	// Spec 090 C2a: a log version's copies under allocation pages a log backup of its path carried, newer than them
	// (LogVersionCopy): a live page with no copy of its time is one the path laid out -- Pending, recovery's.
	const bool recovered_owner =
		recovered_ && recovered_->Meta().owner.count(RecoveredPages::Key(want.file, want.page));
	const bool laid_out = LogVersionCopy() || recovered_owner;
	if (!copied) {
		if (AllocationMap::IsAllocationPage(want.file, want.page) && !allocation_.MayHoldCopy(want.file, want.page)) {
			// A PFS or GAM page the log laid out, in a part it grew its file by or in an added file: no backup holds
			// it, and a reader that comes to it does so by the extent it lies in, an object's whose rows are not on it.
			return PageState::NotLive;
		}
		if (laid_out) {
			return PageState::Pending;
		}
		ThrowUncopied(want, "backup: page " + want.ToString() + " is live, and the backup carries no copy of it");
	}
	if (out.bytes.size() != PAGE_SIZE) {
		throw FormatError("backup: page " + want.ToString() + " read as " + std::to_string(out.bytes.size()) +
						  " bytes");
	}
	out.header = ReadPageHeader(out.bytes.data());
	if (out.header.version == 0 && IsPendingCopy(want, out)) {
		// A zero unit where a live page is: it became live while the backup ran (PageState::Pending).
		return PageState::Pending;
	}
	if (out.header.version != PAGE_HEADER_VERSION) {
		const std::string message = "backup: page " + want.ToString() +
									" is live, and its copy is not a page (header version " +
									std::to_string(out.header.version) + "; " + DescribeCopy(index_, out) + ")";
		// All zeros, or a page caught being formatted that names itself (2017's 1:44592: version 0, its own
		// id, an LSN and a flag set). A unit with bytes in it that names another page is a misplaced copy, a
		// locator's fault: refused, never taken for Pending (as IsPendingCopy draws it; review of #591).
		if (out.header.version == 0 && ZeroOrNamesItself(want, out)) {
			if (LogVersionCopy()) {
				return PageState::Pending;
			}
			throw ZeroCopyError(message, want, this);
		}
		throw FormatError(message);
	}
	if (out.header.type == PAGE_TYPE_PAD) {
		// A pad is never read further (spec 085 § Rules, page index), whatever page it names. Where a live page
		// is: SQL Server 2017 sizes its one data pass when it starts (FILELISTONLY's BackupSizeInBytes), ends it
		// with pad groups, and the GAM it copies a little later marks extents taken into use meanwhile, which
		// the ranked pass map lays onto those pads (the oracle lane's load_full: extents 5457-5461 past 43,656
		// pages copied, their pages formatted in the tail). A ZeroCopyError, Pending when the tail formats it;
		// beside a later pass, which copies such a page, a locator's fault, refused.
		if (laid_out) {
			return PageState::Pending;
		}
		ThrowUncopied(want, "backup: the copy of page " + want.ToString() + " is a pad unit");
	}
	if (!(out.header.page_id == want)) {
		throw FormatError("backup: the copy of page " + want.ToString() + " says it is page " +
						  out.header.page_id.ToString());
	}
	if (recovered_owner) {
		// Laid out by the tail after this copy was taken, with no state recovered: the copy is an earlier use's -- an
		// extent freed and taken again, the copy a full's under a differential that does not carry it -- and holds
		// none of what the page holds now (review of spec 090 PR 3: a stale leaf read where an interior page is).
		auto at = recovered_->Meta().laid_out_at.find(RecoveredPages::Key(want.file, want.page));
		if (at != recovered_->Meta().laid_out_at.end() && !(at->second <= out.header.lsn)) {
			return PageState::Pending;
		}
	}
	return PageState::Present;
}

void PageStore::ReadLive(uint16_t file, uint32_t page, Page &out, const char *what) const {
	if (!Read(file, page, out)) {
		PagePointer p;
		p.file = file;
		p.page = page;
		throw FormatError(std::string("backup: ") + what + " points to page " + p.ToString() +
						  ", which the database does not use (not live)");
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
