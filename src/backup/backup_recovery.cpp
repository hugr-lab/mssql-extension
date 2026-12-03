#include "backup/backup_recovery.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_page_index.hpp"
#include "backup/backup_record.hpp"

#include <algorithm>
#include <cstring>
#include <set>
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
constexpr uint8_t CONTEXT_MARK_AS_GHOST = 0x13;

bool IsDataContext(uint8_t c) {
	return c == CONTEXT_HEAP || c == CONTEXT_CLUSTERED || c == CONTEXT_TEXT_MIX || c == CONTEXT_TEXT_TREE ||
		   c == CONTEXT_MARK_AS_GHOST;
}

bool IsRedone(uint8_t op) {
	return op == log_op::FORMAT_PAGE || op == log_op::INSERT_ROWS || op == log_op::DELETE_ROWS ||
		   op == log_op::MODIFY_ROW || op == log_op::MODIFY_COLUMNS || op == log_op::DELETE_SPLIT ||
		   op == log_op::EXPUNGE_ROWS;
}

bool IsUndone(uint8_t op) {
	return op == log_op::INSERT_ROWS || op == log_op::DELETE_ROWS || op == log_op::MODIFY_ROW ||
		   op == log_op::MODIFY_COLUMNS;
}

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

void PutU32(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		p[i] = static_cast<uint8_t>(v >> (8 * i));
	}
}

uint8_t RecordType(const std::string &record) {
	return record.empty() ? 0xff : static_cast<uint8_t>((static_cast<uint8_t>(record[0]) >> 1) & 7);
}

bool IsGhost(const std::string &record) {
	return RecordType(record) == RECORD_GHOST_DATA;
}

std::string Ghosted(const std::string &record) {
	std::string out = record;
	out[0] = static_cast<char>((static_cast<uint8_t>(out[0]) & ~0x0e) | (RECORD_GHOST_DATA << 1));
	return out;
}

// A LOB fragment rewritten in place keeps its own length at +2 (21 LOB values wrong otherwise, E6§5).
void FixBlobLength(uint8_t context, std::string &record) {
	if ((context == CONTEXT_TEXT_MIX || context == CONTEXT_TEXT_TREE) && record.size() >= 4 &&
		RecordType(record) == RECORD_BLOB_FRAGMENT) {
		PutU16(reinterpret_cast<uint8_t *>(&record[2]), static_cast<uint16_t>(record.size()));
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
		return r;
	}
};

class Recovery {
	friend void backup::RedoRowRecord(RecoveredPage &page, const LogRecord &r, const RecoveryUnit &unit);
	friend void backup::UndoRowRecord(RecoveredPage &page, const LogRecord &r);

public:
	Recovery(const PageStore &store, const RecoveryPlan &plan, const UnitPageLister &list_pages,
			 const std::function<void(uint64_t)> &grow)
		: store_(store), units_(plan.units), defining_(plan.defining), list_pages_(list_pages), grow_(grow) {
		for (const auto &u : units_) {
			by_rowset_.emplace(u.second.rowset_id, u.first);
			by_object_.emplace(u.second.object_id, u.first);
		}
	}

	RecoveredState Run(LogTailCursor &cursor, const TailBounds &bounds) {
		LogRecord r;
		uint64_t seen = 0;
		Lsn reached;
		uint16_t reached_block_size = 0;
		bool saw_checkpoint = false;
		while (cursor.Next(r)) {
			if (!Less(r.lsn, bounds.last)) {
				break;	// what RESTORE stops at: the backup's LastLSN
			}
			reached = r.lsn;
			reached_block_size = r.block_size;
			saw_checkpoint = saw_checkpoint || (r.lsn <= bounds.checkpoint && bounds.checkpoint <= r.lsn);
			if (r.op == log_op::FORMAT_PAGE && r.has_page && r.has_allocation_unit) {
				state_.owner[RecoveredState::PageKey(r.file, r.page)] = r.allocation_unit;
			}
			Track(r);
			if (IsUndone(r.op) && (r.context == CONTEXT_CLUSTERED || r.context == CONTEXT_MARK_AS_GHOST) &&
				r.has_allocation_unit) {
				auto d = defining_.find(r.allocation_unit);
				if (d != defining_.end()) {
					NoteDefining(r, d->second);
				}
			}
			if (r.op == log_op::MODIFY_ROW && r.context == CONTEXT_PFS && r.has_page) {
				RedoPfs(r);
			} else if (IsRedone(r.op) && IsDataContext(r.context) && r.has_page && r.has_slot &&
					   r.has_allocation_unit && units_.count(r.allocation_unit)) {
				Redo(r);
			}
			if (++seen % 1024 == 0) {
				Grow();
			}
		}
		// A tail not read whole would recover a state RESTORE never gives (a transaction committed past where it stops
		// undone): refused, as SummarizeLogTail refuses it for D11's status (review of #591).
		if (!bounds.checkpoint.IsZero() && bounds.first <= bounds.checkpoint && !(bounds.last <= bounds.checkpoint) &&
			!saw_checkpoint) {
			throw FormatError("backup: the log tail (" + bounds.first.ToDecimal() + " to " + bounds.last.ToDecimal() +
							  ") holds no record at its CheckpointLSN " + bounds.checkpoint.ToDecimal() +
							  ": it is not read whole, so it is not recovered");
		}
		if (!bounds.last.IsZero() && !(bounds.last <= bounds.first) &&
			(reached.IsZero() || !TailReachesLast(reached, reached_block_size, bounds.last))) {
			throw FormatError("backup: the log tail (" + bounds.first.ToDecimal() + " to " + bounds.last.ToDecimal() +
							  ") ends at " +
							  (reached.IsZero() ? std::string("no record") : "the record " + reached.ToDecimal()) +
							  ", not at the record its LastLSN follows: it is not read whole, so it is not recovered");
		}
		// The transactions open at LastLSN: begun in the tail and not ended (one with no BEGIN here began before the
		// tail, which starts at the oldest open transaction's: it ended before).
		std::vector<const HeldRecord *> undo;
		for (const auto &t : held_) {
			if (begun_.count(t.first)) {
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
			Undo(*h);
		}
		// A page changed with no base it could be redone over, allocated at the end (by the tail's PFS bytes, else
		// its copy's): its rows are not known.
		for (const auto &u : unbased_) {
			auto a = state_.allocated.find(u.first);
			Page copy;
			const bool live = a != state_.allocated.end()
								  ? a->second
								  : CopyOf(static_cast<uint16_t>(u.first >> 32), static_cast<uint32_t>(u.first),
										   copy) != PageState::NotLive;
			if (live && !state_.pages.count(u.first)) {
				Fail(u.second,
					 "page " +
						 PagePointer{static_cast<uint32_t>(u.first), static_cast<uint16_t>(u.first >> 32)}.ToString() +
						 " changed by the tail with no copy to redo it over");
			}
		}
		// The pages a unit could not be recovered on are left as they are: its table is unrecoverable, read as the
		// copy holds it under the scan's policy (D7). Whose each page is stays known to the others' page lists.
		for (const auto &p : state_.pages) {
			if (p.second.allocation_unit) {
				state_.owner[p.first] = p.second.allocation_unit;
			}
		}
		for (auto it = state_.pages.begin(); it != state_.pages.end();) {
			it = state_.unrecoverable.count(it->second.allocation_unit) ? state_.pages.erase(it) : std::next(it);
		}
		std::vector<uint8_t> rendered;
		for (const auto &p : state_.pages) {
			if (!p.second.Render(rendered)) {
				Fail(p.second.allocation_unit,
					 "page " + p.second.id.ToString() + "'s records do not fit it after recovery");
			}
		}
		for (auto it = state_.pages.begin(); it != state_.pages.end();) {
			it = state_.unrecoverable.count(it->second.allocation_unit) ? state_.pages.erase(it) : std::next(it);
		}
		Grow();
		return std::move(state_);
	}

private:
	// ------------------------------------------------------------------ transactions
	void Track(const LogRecord &r) {
		if (r.transaction == 0) {
			return;
		}
		if (r.op == log_op::BEGIN_XACT) {
			begun_.insert(r.transaction);
			if (IsSplit(r)) {
				splits_.insert(r.transaction);
			}
		} else if (r.op == log_op::COMMIT_XACT || r.op == log_op::ABORT_XACT) {
			begun_.erase(r.transaction);
			splits_.erase(r.transaction);
			judged_.erase(r.transaction);
			auto h = held_.find(r.transaction);
			if (h != held_.end()) {
				held_bytes_ -= HeldBytes(h->second);
				held_.erase(h);
			}
		} else if (((IsUndone(r.op) && IsDataContext(r.context) && r.has_slot && r.has_allocation_unit &&
					 units_.count(r.allocation_unit)) ||
					(r.op == log_op::MODIFY_ROW && r.context == CONTEXT_PFS)) &&
				   r.has_page && begun_.count(r.transaction)) {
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
			held_bytes_ += h.bytes.size() + sizeof(HeldRecord);
			held_[r.transaction].push_back(std::move(h));
		}
	}

	// A page split's system transaction (its BEGIN's name, the first element, UTF-16: "SplitPage", measured on 2025):
	// the rows it moves between a catalog table's pages are no DDL.
	static bool IsSplit(const LogRecord &r) {
		static const char SPLIT[] = {'S', 0, 'p', 0, 'l', 0, 'i', 0, 't', 0, 'P', 0, 'a', 0, 'g', 0, 'e', 0};
		try {
			const auto els = RowLogElements(r, "a BEGIN_XACT of the log tail");
			return !els.empty() && els[0].length == sizeof(SPLIT) &&
				   std::memcmp(els[0].data, SPLIT, sizeof(SPLIT)) == 0;
		} catch (FormatError &) {
			return false;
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
			grow_(pages_bytes_ + held_bytes_ + index_bytes_);
		}
	}

	// A row of a catalog base table that says how a table is stored, changed by the tail (spec 090's guard "DDL in the
	// tail"): the tables its key names are unrecoverable. Committed, rolled back or open, whatever the catalog page's
	// copy holds: the reader's model is the copy's catalog, and the pages a DDL takes, frees or lays out are not all
	// redone (D2 redoes no IAM record). Its key: a modify's key element (2: 0x16, then the key columns), else the row
	// (element 0: the key columns at 4). A compensation record may carry neither (measured on tail_window, 2025: a
	// rolled-back TRUNCATE's sysallocunits change undone by a MODIFY_ROW with no before image and no key): it undoes a
	// change of its transaction's, judged when it was made. A page split's moves are no change of a row. Any other
	// record whose key cannot be read names every table.
	void NoteDefining(const LogRecord &r, const DefiningUnit &d) {
		if (splits_.count(r.transaction)) {
			return;
		}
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
		const uint8_t *k = e->data + at;
		uint64_t id = 0;
		std::memcpy(&id, k, d.id == DefiningUnit::Id::Object || d.id == DefiningUnit::Id::ObjectIndex ? 4 : 8);
		auto name = [&](uint64_t unit) { Fail(unit, why); };
		switch (d.id) {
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

	void Fail(uint64_t unit, const std::string &why) {
		if (!state_.unrecoverable.count(unit)) {
			auto u = units_.find(unit);
			state_.unrecoverable[unit] = (u != units_.end() ? u->second.table + ": " : std::string()) + why;
		}
	}

	// A page's copy as the store gives it; Pending for a live page the backup carries no copy of its own of -- a zero
	// or pad copy (a backup of one data pass: a page taken into use in the tail), one that does not decrypt or verify,
	// one the index does not find -- which recovery takes as a page with no base, never as the end of the whole file's
	// recovery (D7; review). A file changed under the read is not that.
	PageState CopyOf(uint16_t file, uint32_t page, Page &out) const {
		try {
			return store_.Fetch(file, page, out);
		} catch (FileChangedError &) {
			throw;
		} catch (FormatError &) {
			return PageState::Pending;
		}
	}

	// The page's state under recovery, made from its copy when the copy is older than `lsn`; null when the copy is as
	// new (nothing to redo) or the backup carries none.
	RecoveredPage *Base(uint16_t file, uint32_t page, bool *carried) {
		const uint64_t key = RecoveredState::PageKey(file, page);
		auto it = state_.pages.find(key);
		if (it != state_.pages.end()) {
			*carried = true;
			return &it->second;
		}
		Page copy;
		if (CopyOf(file, page, copy) != PageState::Present) {
			*carried = false;
			return nullptr;
		}
		*carried = true;
		auto &p = state_.pages[key];
		p = RecoveredPage::FromCopy(copy);
		pages_bytes_ += p.MemoryBytes();
		return &p;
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
	}

	// A PFS record whose contents do not parse: the pages it stands for are not known, so the unit it names is not
	// recovered (a unit recovery does not hold: nothing).
	void FailPfs(const LogRecord &r, const FormatError &e) {
		if (r.has_allocation_unit && units_.count(r.allocation_unit)) {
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
		}
		RecoveredPage *p = nullptr;
		auto it = state_.pages.find(key);
		if (it != state_.pages.end()) {
			p = &it->second;
		} else {
			Page copy;
			const PageState state = CopyOf(r.file, r.page, copy);
			if (state == PageState::Present && !Less(copy.header.lsn, r.lsn)) {
				return;	 // already in the copy
			}
			if (state == PageState::Present && r.op != log_op::FORMAT_PAGE) {
				p = &state_.pages[key];
				*p = RecoveredPage::FromCopy(copy);
			} else if (r.op == log_op::FORMAT_PAGE) {
				p = &state_.pages[key];
				p->id = PagePointer{r.page, r.file};
				p->allocation_unit = unit;	// erased with its unit if the layout fails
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
		try {
			const uint64_t before = p->MemoryBytes();
			Apply(*p, r, units_.at(unit));
			p->lsn = r.lsn;
			pages_bytes_ += p->MemoryBytes() - std::min(before, p->MemoryBytes());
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
		default:
			return "operation " + std::to_string(op);
		}
	}

	static std::string KeyOf(const RecoveryUnit &u, const std::string &record) {
		std::string key;
		for (const auto &k : u.key) {
			if (static_cast<size_t>(k.first) + k.second > record.size()) {
				return std::string();
			}
			key.append(record, k.first, k.second);
		}
		return key;
	}

	// The key element of a MODIFY_ROW / MODIFY_COLUMNS on a clustered index (element 2): 0x16, the key columns, then
	// their count and null bitmap (E6: fixed-length keys).
	static std::string IndexKey(const RecoveryUnit &u, const LogElement &e) {
		size_t n = 0;
		for (const auto &k : u.key) {
			n += k.second;
		}
		if (e.length <= n) {
			return std::string();
		}
		return std::string(reinterpret_cast<const char *>(e.data) + 1, n);
	}

	// Redo of one row record over its page (RedoRowRecord): no state of the recovery read or written.
	static void Apply(RecoveredPage &p, const LogRecord &r, const RecoveryUnit &u) {
		const auto els = RowLogElements(r, "a row record of the log tail");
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
				Page image;
				image.bytes.assign(PAGE_SIZE, 0);
				std::memcpy(image.bytes.data(), els[0].data, els[0].length);
				if (els[0].length < PAGE_SIZE) {
					std::memcpy(image.bytes.data() + PAGE_SIZE - els[1].length, els[1].data, els[1].length);
				}
				image.header = ReadPageHeader(image.bytes.data());
				p = RecoveredPage::FromCopy(image);
				p.id = id;
				p.formatted = true;
			} else {
				const uint8_t type = r.context == CONTEXT_TEXT_MIX ? 3 : r.context == CONTEXT_TEXT_TREE ? 4 : 1;
				p = RecoveredPage::Formatted(id, r.allocation_unit, type, r.lsn);
			}
			break;
		}
		case log_op::INSERT_ROWS: {
			// [row..., '', lock]: a split moves many rows in one record.
			const size_t rows = els.size() >= 3 ? els.size() - 2 : std::min<size_t>(els.size(), 1);
			for (size_t i = 0; i < rows; i++) {
				const size_t k = s + i;
				std::string row = Bytes(els[i]);
				if (r.context == CONTEXT_CLUSTERED) {
					const std::string row_key = u.key.empty() ? std::string() : KeyOf(u, row);
					if (k < p.slots.size() && IsGhost(p.slots[k]) && !row_key.empty() &&
						KeyOf(u, p.slots[k]) == row_key) {
						p.slots[k] = std::move(row);  // re-inserted over its own ghost (a ghosting delete compensated)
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
			if (r.context == CONTEXT_MARK_AS_GHOST) {
				p.slots[s] = Ghosted(p.slots[s]);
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
			need(static_cast<size_t>(offset) + size <= rec.size(), "a modify past the record");
			rec = rec.substr(0, offset) + Bytes(els[1]) + rec.substr(offset + size);
			FixBlobLength(r.context, rec);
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
	void Undo(const HeldRecord &h) {
		if (h.context == CONTEXT_PFS) {
			UndoPfs(h);
			return;
		}
		if (state_.unrecoverable.count(h.unit)) {
			return;
		}
		const RecoveryUnit &u = units_.at(h.unit);
		const LogRecord r = h.View();
		try {
			const auto els = RowLogElements(r, "a row record of the log tail");
			if (h.context == CONTEXT_CLUSTERED || h.context == CONTEXT_MARK_AS_GHOST) {
				UndoClustered(h, u, els);
			} else {
				bool carried = false;
				RecoveredPage *p = Base(h.file, h.page, &carried);
				if (!p) {
					return;	 // a heap / LOB record on a page the backup does not carry: nothing of it to undo
				}
				UndoPhysical(*p, r, els);
			}
			state_.undone++;
		} catch (FormatError &e) {
			Fail(h.unit, "undo of the " + OpName(h.op) + " at " + h.lsn.ToDecimal() + " on page " +
							 PagePointer{h.page, h.file}.ToString() + ": " + e.what());
		}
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
			if (els.empty()) {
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
			rec = rec.substr(0, offset) + Bytes(before) + rec.substr(offset + after.length);
		}
		return rec;
	}

	// The pages holding each key of a unit's rows (its IAM chain's pages, as recovered so far): a row undo looks for
	// may have moved off its logged page with a split (200 rows on E6's F).
	const std::unordered_map<std::string, std::vector<uint64_t>> &Index(uint64_t unit, const RecoveryUnit &u) {
		auto it = index_.find(unit);
		if (it != index_.end()) {
			return it->second;
		}
		auto &ix = index_[unit];
		std::set<uint64_t> pages;
		for (const auto &pp : list_pages_ ? list_pages_(unit) : std::vector<PagePointer>()) {
			pages.insert(RecoveredState::PageKey(pp.file, pp.page));
		}
		for (const auto &p : state_.pages) {
			if (p.second.allocation_unit == unit) {
				pages.insert(p.first);
			}
		}
		for (uint64_t key : pages) {
			const RecoveredPage *p = nullptr;
			RecoveredPage loaded;
			auto s = state_.pages.find(key);
			if (s != state_.pages.end()) {
				p = &s->second;
			} else {
				Page copy;
				if (CopyOf(static_cast<uint16_t>(key >> 32), static_cast<uint32_t>(key), copy) != PageState::Present ||
					copy.header.AllocationUnit() != unit || copy.header.type != 1 || copy.header.level != 0) {
					continue;
				}
				loaded = RecoveredPage::FromCopy(copy);
				p = &loaded;
			}
			for (const auto &rec : p->slots) {
				const std::string k = rec.empty() ? std::string() : KeyOf(u, rec);
				if (k.empty()) {
					continue;  // an empty slot, or a record shorter than the key
				}
				auto &where = ix[k];
				if (where.empty()) {
					// The map's node, the key's string and the vector's first entry.
					index_bytes_ += 96 + (k.size() > 15 ? k.size() : 0);
				}
				if (where.empty() || where.back() != key) {
					where.push_back(key);
					index_bytes_ += sizeof(uint64_t);
				}
			}
		}
		Grow();
		return ix;
	}

	// The page and slot of the row of `key` (a ghost when `ghost`): the logged page first, then -- only when it is not
	// there, a row moved off it by a split (200 rows on E6's F) -- the unit's others through its key index, built then.
	bool Find(uint64_t unit, const RecoveryUnit &u, uint64_t hint, const std::string &key, bool ghost,
			  RecoveredPage *&page, size_t &slot) {
		if (FindOn(u, hint, key, ghost, page, slot)) {
			return true;
		}
		const auto &ix = Index(unit, u);
		auto it = ix.find(key);
		if (it == ix.end()) {
			return false;
		}
		for (uint64_t k : it->second) {
			if (k != hint && FindOn(u, k, key, ghost, page, slot)) {
				return true;
			}
		}
		return false;
	}

	bool FindOn(const RecoveryUnit &u, uint64_t k, const std::string &key, bool ghost, RecoveredPage *&page,
				size_t &slot) {
		bool carried = false;
		RecoveredPage *p = Base(static_cast<uint16_t>(k >> 32), static_cast<uint32_t>(k), &carried);
		if (!p) {
			return false;
		}
		for (size_t i = 0; i < p->slots.size(); i++) {
			const std::string &rec = p->slots[i];
			if (!rec.empty() && IsGhost(rec) == ghost && KeyOf(u, rec) == key) {
				page = p;
				slot = i;
				return true;
			}
		}
		return false;
	}

	// The key of a row undo looks for: refused when the record is shorter than the key (a damaged tail), so no key is
	// compared or matched short (review: CompareKeys read past a short one).
	static std::string FullKey(const RecoveryUnit &u, const std::string &record, const char *what) {
		std::string key = KeyOf(u, record);
		if (key.empty() || key.size() != KeyWidth(u)) {
			throw FormatError(std::string(what) + " is shorter than its key");
		}
		return key;
	}

	static size_t KeyWidth(const RecoveryUnit &u) {
		size_t n = 0;
		for (const auto &k : u.key) {
			n += k.second;
		}
		return n;
	}

	// Key order for a row re-inserted where its ghost is gone (RecoveryUnit::key_order): <0, 0, >0.
	static int CompareKeys(const RecoveryUnit &u, const std::string &a, const std::string &b) {
		size_t at = 0;
		for (size_t c = 0; c < u.key.size(); c++) {
			const size_t n = u.key[c].second;
			const char order = c < u.key_order.size() ? u.key_order[c] : '?';
			const uint8_t *x = reinterpret_cast<const uint8_t *>(a.data()) + at;
			const uint8_t *y = reinterpret_cast<const uint8_t *>(b.data()) + at;
			int cmp = 0;
			if (order == 's' || order == 'u') {
				// Little-endian: from the most significant byte; a signed one's sign bit flips its order.
				for (size_t i = n; i-- > 0 && cmp == 0;) {
					uint8_t xi = x[i], yi = y[i];
					if (order == 's' && i == n - 1) {
						xi ^= 0x80;
						yi ^= 0x80;
					}
					cmp = xi < yi ? -1 : (xi > yi ? 1 : 0);
				}
			} else if (order == 'b') {
				cmp = std::memcmp(x, y, n);
			} else {
				throw FormatError("a row to re-insert by a key of a type undo does not order");
			}
			if (cmp != 0) {
				return cmp;
			}
			at += n;
		}
		return 0;
	}

	void UndoClustered(const HeldRecord &h, const RecoveryUnit &u, const std::vector<LogElement> &els) {
		if (u.key.empty()) {
			throw FormatError("a clustered key undo does not read (a variable-length or uniquifier column)");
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
				p->slots.erase(p->slots.begin() + static_cast<std::ptrdiff_t>(slot));
			}
			break;
		}
		case log_op::DELETE_ROWS: {
			if (els.empty()) {
				throw FormatError("a delete without its before image");
			}
			const std::string before = Bytes(els[0]);
			const std::string key = FullKey(u, before, "the deleted row");
			if (Find(h.unit, u, hint, key, true, p, slot)) {
				p->slots[slot] = before;
				break;
			}
			// The ghost is gone (expunged, or the delete did not ghost): re-inserted on the logged page in key order.
			bool carried = false;
			p = Base(h.file, h.page, &carried);
			if (!p) {
				throw FormatError("the deleted row's page is not in the backup");
			}
			if (p->slots.size() >= RECOVERED_MAX_SLOTS) {
				throw FormatError("the deleted row's page has no slot left");
			}
			size_t at = 0;
			for (const auto &rec : p->slots) {
				const std::string k = rec.empty() ? std::string() : KeyOf(u, rec);
				if (k.size() == key.size() && CompareKeys(u, k, key) < 0) {
					at++;
				}
			}
			p->slots.insert(p->slots.begin() + static_cast<std::ptrdiff_t>(at), before);
			auto &ix = index_[h.unit];
			ix[key].push_back(hint);
			break;
		}
		case log_op::MODIFY_ROW:
		case log_op::MODIFY_COLUMNS: {
			if (els.size() < 3) {
				throw FormatError("a modify without its key element");
			}
			const std::string key = IndexKey(u, els[2]);
			if (key.size() != KeyWidth(u) || !Find(h.unit, u, hint, key, false, p, slot)) {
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
				rec = rec.substr(0, offset) + Bytes(els[0]) + rec.substr(offset + els[1].length);
			} else {
				rec = RevertColumns(rec, els);
			}
			break;
		}
		default:
			break;
		}
	}

	const PageStore &store_;
	const std::map<uint64_t, RecoveryUnit> &units_;
	const std::map<uint64_t, DefiningUnit> &defining_;
	std::unordered_multimap<uint64_t, uint64_t> by_rowset_;
	std::unordered_multimap<int32_t, uint64_t> by_object_;
	//! The transactions whose catalog changes NoteDefining judged (keyed, or counters only), for their compensation
	//! records; the page splits' system transactions.
	std::unordered_set<uint64_t> judged_;
	std::unordered_set<uint64_t> splits_;
	const UnitPageLister &list_pages_;
	const std::function<void(uint64_t)> &grow_;
	RecoveredState state_;
	std::unordered_set<uint64_t> begun_;
	std::unordered_map<uint64_t, uint64_t> unbased_;  // page -> its unit
	std::unordered_map<uint64_t, std::vector<HeldRecord>> held_;
	std::unordered_map<uint64_t, std::unordered_map<std::string, std::vector<uint64_t>>> index_;
	uint64_t pages_bytes_ = 0;
	uint64_t held_bytes_ = 0;
	uint64_t index_bytes_ = 0;
};

}  // namespace

namespace {

void AddUnits(const CatalogTable &t, std::map<uint64_t, RecoveryUnit> &units,
			  std::map<uint64_t, std::string> &guarded) {
	const std::string name = t.schema_name + "." + t.name;
	for (const auto &u : t.units) {
		if (u.index_id > 1) {
			continue;  // a nonclustered index's: not read, not redone (D2)
		}
		const uint64_t auid = u.unit.auid;
		if (t.shape == TableShape::Columnstore || u.compression >= 3) {
			guarded[auid] = name + ": a clustered columnstore (recovery of its rowgroups is not built)";
			continue;
		}
		if (u.compression == 1 || u.compression == 2) {
			guarded[auid] = name + ": " + (u.compression == 1 ? "ROW" : "PAGE") +
							" compression (redo of compressed records is not built)";
			continue;
		}
		RecoveryUnit r;
		r.table = name;
		r.object_id = t.object_id;
		r.rowset_id = u.unit.owner_id;
		r.kind = u.unit.type != 1
					 ? RecoveryUnit::Kind::Lob
					 : (t.shape == TableShape::Heap ? RecoveryUnit::Kind::Heap : RecoveryUnit::Kind::Clustered);
		if (r.kind == RecoveryUnit::Kind::Clustered) {
			const CatalogPartition *partition = nullptr;
			for (const auto &p : t.partitions) {
				partition = p.rowset_id == u.unit.owner_id ? &p : partition;
			}
			try {
				if (!partition) {
					throw FormatError("no partition of rowset " + std::to_string(u.unit.owner_id));
				}
				const RowsetLayout &layout = t.Layout(*partition);
				std::vector<std::pair<int16_t, const PhysicalColumn *>> key;
				bool fixed = true;
				for (const auto &c : layout.columns) {
					if (c.Uniquifier()) {
						fixed = false;	// a variable column of the key (a non-unique clustered index)
					} else if (!c.Dropped() && c.ordkey > 0) {
						key.emplace_back(c.ordkey, &c);
						fixed = fixed && c.offset > 0 && c.xtype != XTYPE_BIT;
					}
				}
				std::sort(key.begin(), key.end(),
						  [](const std::pair<int16_t, const PhysicalColumn *> &a,
							 const std::pair<int16_t, const PhysicalColumn *> &b) { return a.first < b.first; });
				if (fixed && !key.empty()) {
					for (const auto &k : key) {
						const PhysicalColumn &c = *k.second;
						r.key.emplace_back(static_cast<uint16_t>(c.offset), c.FixedLength(layout.table));
						const uint8_t x = c.xtype;
						r.key_order.push_back(x == XTYPE_TINYINT											 ? 'u'
											  : (x == XTYPE_SMALLINT || x == XTYPE_INT || x == XTYPE_BIGINT) ? 's'
											  : x == XTYPE_BINARY											 ? 'b'
																											 : '?');
					}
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

RecoveryPlan PlanRecovery(const CatalogModel &model) {
	RecoveryPlan plan;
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
		if (t.type == "U") {
			AddUnits(t, plan.units, plan.guarded);
			continue;
		}
		if (t.type != "S") {
			continue;
		}
		for (const auto &d : DEFINED) {
			if (t.name != d.name) {
				continue;
			}
			for (const auto &u : t.units) {
				if (u.index_id <= 1 && u.unit.type == 1) {
					DefiningUnit &out = plan.defining[u.unit.auid];
					out.id = d.id;
					out.table = d.name;
					out.ignored_from = d.from;
					out.ignored_to = d.to;
				}
			}
		}
	}
	for (const auto &t : model.indexed_views) {
		AddUnits(t, plan.units, plan.guarded);
	}
	return plan;
}

uint16_t StoredRecordLength(const uint8_t *page, uint16_t slot_count, uint16_t offset) {
	const size_t slot_array = PAGE_SIZE - 2 * static_cast<size_t>(slot_count);
	if (offset < PAGE_HEADER_SIZE || offset >= slot_array) {
		return 0;
	}
	const uint8_t type = (page[offset] >> 1) & 7;
	if (type == RECORD_FORWARDING_STUB) {
		return offset + 9u <= slot_array ? 9 : 0;
	}
	if (type == RECORD_BLOB_FRAGMENT) {
		if (offset + 4u > slot_array) {
			return 0;
		}
		const uint16_t length = U16(page + offset + 2);
		return length >= 4 && offset + static_cast<size_t>(length) <= slot_array ? length : 0;
	}
	try {
		const RecordView v = ReadRecord(page, PAGE_SIZE, slot_array, offset, "a record under recovery");
		const uint16_t end = v.End();
		return end && offset + static_cast<size_t>(end) <= slot_array ? end : 0;
	} catch (FormatError &) {
		return 0;
	}
}

RecoveredPage RecoveredPage::FromCopy(const Page &copy) {
	RecoveredPage p;
	const uint8_t *bytes = copy.bytes.data();
	std::memcpy(p.header.data(), bytes, RECOVERED_HEADER_BYTES);
	p.id = copy.header.page_id;
	p.lsn = copy.header.lsn;
	p.allocation_unit = copy.header.AllocationUnit();
	const uint16_t count = copy.header.slot_count;
	if (2 * static_cast<size_t>(count) + PAGE_HEADER_SIZE > PAGE_SIZE) {
		return p;
	}
	p.slots.resize(count);
	for (uint16_t i = 0; i < count; i++) {
		const uint16_t offset = U16(bytes + PAGE_SIZE - 2 - 2 * static_cast<size_t>(i));
		const uint16_t length = StoredRecordLength(bytes, count, offset);
		if (length) {
			p.slots[i].assign(reinterpret_cast<const char *>(bytes) + offset, length);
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

bool RecoveredPage::Render(std::vector<uint8_t> &out) const {
	const size_t n = slots.size();
	if (PAGE_HEADER_SIZE + 2 * n > PAGE_SIZE) {
		return false;  // more slots than a page's slot array holds, empty ones too (fuzz_backup_recovery)
	}
	out.assign(PAGE_SIZE, 0);
	std::memcpy(out.data(), header.data(), RECOVERED_HEADER_BYTES);
	size_t at = PAGE_HEADER_SIZE;
	uint16_t ghosts = 0;
	for (size_t i = 0; i < n; i++) {
		const std::string &rec = slots[i];
		uint16_t offset = 0;
		if (!rec.empty()) {
			if (at + rec.size() + 2 * n > PAGE_SIZE) {
				return false;
			}
			std::memcpy(out.data() + at, rec.data(), rec.size());
			offset = static_cast<uint16_t>(at);
			at += rec.size();
			ghosts += IsGhost(rec) ? 1 : 0;
		}
		PutU16(out.data() + PAGE_SIZE - 2 - 2 * i, offset);
	}
	if (at + 2 * n > PAGE_SIZE) {
		return false;
	}
	PutU16(out.data() + 22, static_cast<uint16_t>(n));
	PutU16(out.data() + 28, static_cast<uint16_t>(PAGE_SIZE - at - 2 * n));
	PutU16(out.data() + 30, static_cast<uint16_t>(at));
	PutU32(out.data() + 40, lsn.vlf);
	PutU32(out.data() + 44, lsn.block);
	PutU16(out.data() + 48, lsn.slot);
	PutU16(out.data() + 58, ghosts);
	return true;
}

uint64_t RecoveredPage::MemoryBytes() const {
	uint64_t bytes = sizeof(RecoveredPage) + slots.capacity() * sizeof(std::string);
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
	bytes += allocated.size() * 32 + owner.size() * 40;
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

RecoveredState RecoverTail(const PageStore &store, LogTailCursor &cursor, const TailBounds &bounds,
						   const RecoveryPlan &plan, const UnitPageLister &list_pages,
						   const std::function<void(uint64_t)> &grow) {
	Recovery recovery(store, plan, list_pages, grow);
	return recovery.Run(cursor, bounds);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
