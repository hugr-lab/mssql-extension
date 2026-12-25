// Spec 085 D11, task 27 (PR 5): the fuzzy status from the log tail (backup_fuzzy.hpp).

#include "backup/backup_fuzzy.hpp"

#include "backup/backup_boot.hpp"
#include "backup/backup_bytes.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_page.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

//! A SET_BITS record's fixed part: up to the value it sets (Summarizer::FreesExtents).
constexpr uint16_t SET_BITS_FIXED = 54;

bool Newer(const Lsn &a, const Lsn &b) {
	return !(a <= b);
}

//! A change's place: its allocation unit, its page and its transaction.
struct ChangeKey {
	uint64_t unit;
	uint64_t page;
	uint64_t transaction;
	bool operator==(const ChangeKey &other) const {
		return unit == other.unit && page == other.page && transaction == other.transaction;
	}
};
struct ChangeKeyHash {
	size_t operator()(const ChangeKey &k) const {
		uint64_t h = k.unit * 0x9E3779B97F4A7C15ULL;
		h ^= k.page + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
		h ^= k.transaction + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
		return static_cast<size_t>(h);
	}
};

//! A SET_BITS's fixed part from @48: u16 the first bit (an extent of the IAM page's interval), u16 their count,
//! u16 the value set (measured on 2025: 1 for an extent allocated, 0 for one freed). A shorter fixed part is
//! counted, so no change is missed.
bool FreesExtents(const LogRecord &r) {
	if (!r.bytes || r.fixed_length < SET_BITS_FIXED) {
		return true;
	}
	return r.bytes[SET_BITS_FIXED - 2] == 0 && r.bytes[SET_BITS_FIXED - 1] == 0;
}

//! The system transaction that unlinks an emptied page of an index (2017 to 2025), and frees its extent when it is the
//! extent's last.
const char *const UNLINK_TRANSACTION = "ShrinkD";

//! Extents freed by such a transaction of the index it unlinked a page of: no row went with them. By its name and by
//! the key it deleted, not the name alone, which a user's transaction may have (its TRUNCATE deletes no key).
bool FreesUnlinked(const FuzzySummary &tail, const LogRecord &r) {
	return r.op == log_op::SET_BITS && !tail.unlinked.empty() &&
		   tail.unlinked.count(std::make_pair(r.transaction, r.allocation_unit)) != 0;
}

bool HoldsPageImage(const LogRecord &r) {
	try {
		for (const auto &e : RowLogElements(r, "a FORMAT_PAGE")) {
			if (e.length != 0) {
				return true;
			}
		}
		return false;
	} catch (FormatError &) {
		return true;  // contents that do not parse: counted, so no change is missed
	}
}

uint64_t PageKeyOf(const LogRecord &r) {
	return (static_cast<uint64_t>(r.file) << 32) | r.page;
}

//! The summary's builder: one pass over the records, the transactions' fates known only at its end. It keeps
//! no change per page and transaction (spec 090 D11, 2026-12-08: ShowingOf judges a unit's records when its
//! status is asked): the transactions, the pages laid out, each unit's IAM pages and an estimate of its pages.
class Summarizer {
public:
	Summarizer(const Lsn &first, const Lsn &last, const Lsn &checkpoint) {
		summary_.first = first;
		summary_.last = last;
		summary_.checkpoint = checkpoint;
	}

	void Add(const LogRecord &r) {
		if (!summary_.last.IsZero() && summary_.last <= r.lsn) {
			return;	 // LastLSN is the next record after the backup's (HEADERONLY): not the backup's
		}
		NoteRecord(r);
		NoteVersions(r);
		summary_.aborted.Take(r);
		if (r.transaction == 0) {
			// A record of no transaction (id 0) is the system's own work on the page, which no transaction of
			// the database commits or undoes: not a row change of the flags.
			return;
		}
		auto &t = summary_.transactions[r.transaction];
		t.records++;
		if (r.op == log_op::BEGIN_XACT) {
			if (t.records > 1) {
				// A BEGIN_XACT is its transaction's first record, and SQL Server does not reuse an id within
				// one log: a second life of the id would file the first's changes under the second's fate
				// (review of #591: a committed change read as open, the table as consistent).
				throw FormatError("backup: the log tail begins transaction " + TransactionIdText(r.transaction) +
								  " at " + r.lsn.ToDecimal() + " after " + std::to_string(t.records - 1) +
								  " records of it: an id begun twice, the tail is not one log");
			}
			Begin(t, r);
		} else if (r.op == log_op::COMMIT_XACT || r.op == log_op::ABORT_XACT) {
			t.state = r.op == log_op::COMMIT_XACT ? FuzzySummary::State::Committed : FuzzySummary::State::RolledBack;
			t.end = r.lsn;
		} else if (IsTailRowChange(r)) {
			NoteRowChange(t, r);
			t.compensated = t.compensated || (r.flags & LogRecord::COMPENSATION) != 0;
		} else if (IsTailIamSet(r)) {
			NoteIamSet(t, r);
		} else if (r.op == log_op::DELETE_ROWS && r.context == log_context::INDEX_INTERIOR && r.has_allocation_unit &&
				   !(r.flags & LogRecord::COMPENSATION) && t.state == FuzzySummary::State::Open &&
				   t.name == UNLINK_TRANSACTION) {
			// Not a compensation: a user's transaction of that name undoing its own insert of a key.
			summary_.unlinked.emplace(r.transaction, r.allocation_unit);
		}
	}

	//! The record at CheckpointLSN was read: the tail holds what it claims, at least to there.
	bool SawCheckpoint() const {
		return saw_checkpoint_;
	}

	//! What the summary holds so far, roughly, in bytes: MemoryBytes's measure of what Finish keeps, and the
	//! builder's set beside it. Its units' part kept as it grows (review of #748: walked at every poll, it was
	//! quadratic in a tail that names a new unit in nearly every record).
	uint64_t Bytes() const {
		return FuzzySummary::FixedBytes(summary_) + unit_bytes_ + after_checkpoint_.size() * 48 + held_.size() * 80 +
			   set_after_held_.size() * 48;
	}

	//! The last record read before LastLSN (zero for none), and its block's bytes.
	const Lsn &Reached() const {
		return reached_;
	}
	uint16_t ReachedBlockSize() const {
		return reached_block_size_;
	}

	FuzzySummary Finish() {
		CountHeld();
		auto open = [&](uint64_t transaction) {
			auto it = summary_.transactions.find(transaction);
			return it != summary_.transactions.end() && it->second.state == FuzzySummary::State::Open;
		};
		for (const auto &t : summary_.transactions) {
			if (t.second.state == FuzzySummary::State::Open) {
				summary_.open_transactions++;
			}
		}
		auto rolled_back = [&](uint64_t transaction) {
			auto it = summary_.transactions.find(transaction);
			return it != summary_.transactions.end() && it->second.state == FuzzySummary::State::RolledBack;
		};
		for (auto transaction : after_checkpoint_) {
			if (open(transaction)) {
				continue;
			}
			(rolled_back(transaction) ? summary_.rolled_back_after_checkpoint : summary_.committed_after_checkpoint)++;
		}
		return std::move(summary_);
	}

private:
	//! What every record of the backup counts for, whatever it is: the count, the last record read, the
	//! checkpoint's own record, a formatted page.
	void NoteRecord(const LogRecord &r) {
		summary_.records++;
		if (reached_.IsZero() || Newer(r.lsn, reached_)) {
			reached_ = r.lsn;
			reached_block_size_ = r.block_size;
		}
		if (r.lsn <= summary_.checkpoint && summary_.checkpoint <= r.lsn) {
			saw_checkpoint_ = true;
		}
		if (r.op == log_op::FORMAT_PAGE && r.has_page) {
			summary_.formatted.insert(PageKeyOf(r));
		}
	}

	//! What accelerated database recovery writes beside the rows' changes (FuzzySummary::version_units).
	void NoteVersions(const LogRecord &r) {
		if (!r.has_page) {
			return;
		}
		if (r.op == log_op::MODIFY_ROW && r.file == 1 && r.page == 9 && r.fixed_length >= 60) {
			const size_t offset = static_cast<size_t>(r.bytes[56] | (r.bytes[57] << 8));
			try {
				const auto els = RowLogElements(r, "a boot page's change");
				if (els.size() >= 2 && offset <= BOOT_ADR_AT && BOOT_ADR_AT < offset + els[1].length) {
					const uint8_t byte = els[1].data[BOOT_ADR_AT - offset];
					summary_.row_versions = summary_.row_versions || (byte & 3) != 0;
					summary_.versions_on = byte & 1;
				}
			} catch (FormatError &) {
				// Recovery's redo names it.
			}
			return;
		}
		if (!r.has_allocation_unit || !(r.op == log_op::REVERT_ROW || r.op == log_op::STRIP_VERSIONS ||
										(r.context == log_context::VERSION_STORE && IsRowOperation(r.op)))) {
			return;
		}
		auto made = summary_.version_units.emplace(r.allocation_unit, FuzzySummary::VersionChanges());
		auto &unit = made.first->second;
		const size_t sketch = made.second ? 0 : unit.pages.MemoryBytes();
		unit.changes++;
		unit.pages.Add(PageKeyOf(r));
		summary_.version_bytes += (made.second ? FuzzySummary::UNIT_BYTES : 0) + unit.pages.MemoryBytes() - sketch;
	}

	static void Begin(FuzzySummary::Transaction &t, const LogRecord &r) {
		t.state = FuzzySummary::State::Open;
		t.begin = r.lsn;
		// Its name, the first element: UTF-16 (fn_dblog's Transaction Name). A record whose contents do not
		// parse keeps none: the name is for reading, never for a flag.
		try {
			const auto elements = RowLogElements(r, "a BEGIN_XACT");
			if (!elements.empty()) {
				t.name = Utf16LeToUtf8(elements[0].data, elements[0].length);
			}
		} catch (FormatError &) {
		}
	}

	//! Extents set after CheckpointLSN by a transaction that changed rows count as its change after it (review of
	//! #619): a TRUNCATE rolled back sets the bits it cleared again, which is its compensation -- after
	//! CheckpointLSN, as a row operation's would be (mssql_backup_info's counts). Before #748 the summary asked
	//! for a change of the same transaction on the same page, and the pairs that answered it are gone; any row
	//! change of the transaction stands for it now (review of #748). That is wider, so the database level never
	//! says consistent where the old rule said otherwise: such a set whose transaction changed no row after the
	//! checkpoint is an allocation with no rows written into it, which no workload measured makes. ShowingOf
	//! widens the change itself, by the page.
	void NoteIamSet(FuzzySummary::Transaction &t, const LogRecord &r) {
		auto &pages = summary_.set_iam_pages[r.allocation_unit];
		if (pages.empty()) {
			unit_bytes_ += FuzzySummary::UNIT_BYTES;
		}
		if (pages.insert(PageKeyOf(r)).second) {
			unit_bytes_ += FuzzySummary::IAM_PAGE_BYTES;
		}
		if (Newer(r.lsn, summary_.checkpoint)) {
			if (t.row_operations) {
				t.after_checkpoint = true;
				after_checkpoint_.insert(r.transaction);
			} else {
				// After extents freed and not counted yet: with them (CountHeld), if they are. One flag a transaction:
				// extents it frees after this are after the checkpoint themselves.
				auto h = held_.lower_bound(std::make_pair(r.transaction, uint64_t(0)));
				if (h != held_.end() && h->first.first == r.transaction) {
					set_after_held_.insert(r.transaction);
				}
			}
		}
	}

	//! The extents a ShrinkD freed, counted as row changes but those of a unit it unlinked a page of: known once its
	//! records are all read, the key's delete being before the free or after it (oluies's review of #872).
	void CountHeld() {
		for (const auto &h : held_) {
			if (summary_.unlinked.count(h.first)) {
				continue;
			}
			auto &t = summary_.transactions[h.first.first];
			t.row_operations += h.second.frees;
			if (h.second.after_checkpoint || set_after_held_.count(h.first.first)) {
				t.after_checkpoint = true;
				after_checkpoint_.insert(h.first.first);
			}
		}
		held_.clear();
		set_after_held_.clear();
	}

	void NoteRowChange(FuzzySummary::Transaction &t, const LogRecord &r) {
		const bool after = Newer(r.lsn, summary_.checkpoint);
		if (r.op == log_op::SET_BITS && t.name == UNLINK_TRANSACTION) {
			auto &held = held_[std::make_pair(r.transaction, r.allocation_unit)];
			held.frees++;
			held.after_checkpoint = held.after_checkpoint || after;
		} else {
			t.row_operations++;
			t.after_checkpoint = t.after_checkpoint || after;
			if (after) {
				after_checkpoint_.insert(r.transaction);
			}
		}
		const uint64_t page = PageKeyOf(r);
		auto made = summary_.units.emplace(r.allocation_unit, FuzzySummary::Unit());
		auto &unit = made.first->second;
		if (made.second) {
			unit_bytes_ += FuzzySummary::UNIT_BYTES;
		}
		unit.row_changes++;
		const size_t sketch = unit.pages.MemoryBytes();
		unit.pages.Add(page);
		unit_bytes_ += unit.pages.MemoryBytes() - sketch;
		if (r.op == log_op::SET_BITS && unit.iam_pages.insert(page).second) {
			unit_bytes_ += FuzzySummary::IAM_PAGE_BYTES;
		}
	}

	FuzzySummary summary_;
	std::unordered_set<uint64_t> after_checkpoint_;
	//! (transaction, unit): extents freed by a transaction named ShrinkD, until its records are all read (CountHeld).
	struct HeldFrees {
		uint32_t frees = 0;
		bool after_checkpoint = false;	// one of them after CheckpointLSN
	};
	std::map<std::pair<uint64_t, uint64_t>, HeldFrees> held_;
	std::unordered_set<uint64_t>
		set_after_held_;  // transactions that set extents after CheckpointLSN and after a held free
	//! MemoryBytes's measure of the summary's units, kept as they grow.
	uint64_t unit_bytes_ = 0;
	bool saw_checkpoint_ = false;
	Lsn reached_;
	uint16_t reached_block_size_ = 0;
};

//! What the backup holds of a page: its copy's state, and its copy read when Present.
PageState CopyOf(const PageStore &pages, uint64_t key, Page &copy) {
	try {
		return pages.Fetch(static_cast<uint16_t>(key >> 32), static_cast<uint32_t>(key), copy);
	} catch (FileChangedError &) {
		// The file changed under the statement: no page of it is an answer (recovery's CopyOf throws it too), and
		// read as Pending its status would be kept for the entry's life by FuzzinessMemo (review of #755's fix).
		throw;
	} catch (FormatError &) {
		return PageState::Pending;	// a live page whose copy the backup lacks or misnames: none of it holds
	}
}

}  // namespace

size_t FuzzySummary::FixedBytes(const FuzzySummary &summary) {
	return sizeof(summary) + summary.aborted.Undone().MemoryBytes() + summary.aborted.Forgotten().size() * 48 +
		   summary.version_bytes + summary.unlinked.size() * 64 +
		   summary.transactions.size() * (sizeof(Transaction) + 48) +
		   summary.formatted.size() * (sizeof(uint64_t) + 2 * sizeof(void *)) +
		   summary.formatted.bucket_count() * sizeof(void *);
}

size_t FuzzySummary::MemoryBytes() const {
	size_t bytes = FixedBytes(*this);
	for (const auto &unit : units) {
		bytes += UNIT_BYTES + unit.second.iam_pages.size() * IAM_PAGE_BYTES + unit.second.pages.MemoryBytes();
	}
	for (const auto &unit : set_iam_pages) {
		bytes += UNIT_BYTES + unit.second.size() * IAM_PAGE_BYTES;
	}
	return bytes;
}

bool FuzzySummary::IsIamPage(uint64_t unit, uint64_t page) const {
	auto freed = units.find(unit);
	if (freed != units.end() && freed->second.iam_pages.count(page)) {
		return true;
	}
	if (set_iam_pages.empty()) {
		return false;  // the common tail: no extents set (ShowingPass asks for every record it reads)
	}
	auto set = set_iam_pages.find(unit);
	return set != set_iam_pages.end() && set->second.count(page);
}

uint64_t FuzzySummary::ChangedPages(uint64_t unit) const {
	auto it = units.find(unit);
	return it == units.end() ? 0 : std::min<uint64_t>(it->second.pages.Estimate(), it->second.row_changes);
}

namespace {
constexpr size_t SKETCH_EXACT = 64;
constexpr unsigned SKETCH_BITS = 10;  // 1,024 registers
constexpr size_t SKETCH_REGISTERS = size_t(1) << SKETCH_BITS;

uint64_t Mix(uint64_t x) {	// splitmix64's finalizer
	x += 0x9E3779B97F4A7C15ULL;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
	return x ^ (x >> 31);
}

void SketchRegister(std::vector<uint8_t> &registers, uint64_t hash) {
	const size_t index = static_cast<size_t>(hash >> (64 - SKETCH_BITS));
	uint64_t rest = hash << SKETCH_BITS;
	uint8_t rank = 1;
	while (rank <= 64 - SKETCH_BITS && !(rest & (uint64_t(1) << 63))) {
		rest <<= 1;
		rank++;
	}
	registers[index] = std::max(registers[index], rank);
}
}  // namespace

void PageSketch::Add(uint64_t page) {
	AddHash(Mix(page));
}

void PageSketch::Merge(const PageSketch &other) {
	if (other.registers_.empty()) {
		for (uint64_t h : other.exact_) {
			AddHash(h);
		}
		return;
	}
	if (registers_.empty()) {
		registers_.assign(SKETCH_REGISTERS, 0);
		for (uint64_t h : exact_) {
			SketchRegister(registers_, h);
		}
		std::vector<uint64_t>().swap(exact_);
	}
	for (size_t i = 0; i < SKETCH_REGISTERS; i++) {
		registers_[i] = std::max(registers_[i], other.registers_[i]);
	}
}

void PageSketch::AddHash(uint64_t hash) {
	if (registers_.empty()) {
		if (std::find(exact_.begin(), exact_.end(), hash) != exact_.end()) {
			return;
		}
		if (exact_.size() < SKETCH_EXACT) {
			exact_.push_back(hash);
			return;
		}
		registers_.assign(SKETCH_REGISTERS, 0);
		for (uint64_t h : exact_) {
			SketchRegister(registers_, h);
		}
		std::vector<uint64_t>().swap(exact_);
	}
	SketchRegister(registers_, hash);
}

uint64_t PageSketch::Estimate() const {
	if (registers_.empty()) {
		return exact_.size();
	}
	const double m = static_cast<double>(SKETCH_REGISTERS);
	double sum = 0;
	size_t zeros = 0;
	for (uint8_t r : registers_) {
		sum += std::ldexp(1.0, -static_cast<int>(r));
		zeros += r == 0;
	}
	double estimate = (0.7213 / (1 + 1.079 / m)) * m * m / sum;
	if (estimate <= 2.5 * m && zeros) {
		estimate = m * std::log(m / static_cast<double>(zeros));  // linear counting, the small range
	}
	return static_cast<uint64_t>(estimate + 0.5);
}

//! A change of the rows a reader sees on the record's page, of the record's unit (fixture tail_window, each
//! against a RESTORE, review of #591):
//! - a row operation in a row context;
//! - a FORMAT_PAGE in a row context that carries the page's image: an INSERT ... WITH (TABLOCK) into a heap logs
//!   its pages so, with no INSERT_ROWS (one left open read consistent, its rows in the copy). One that lays out
//!   an empty page has no element;
//! - extents freed from the unit (a SET_BITS clearing bits of its IAM page): a small table's TRUNCATE logs only
//!   its extents freed (PFS, GAM, its IAM), and read consistent with the copy's rows gone. An index rebuild frees
//!   the old unit's extents the same way, and reads stale with its rows as the RESTORE's: the price of not missing
//!   a TRUNCATE. The extents of index pages the server unlinks once emptied are not one (FreesUnlinked, the caller's:
//!   it asks the summary's set of transactions and units). Extents allocated (bits set) are not counted: an allocation
//!   may commit on its own (AllocFirstPage, a transaction of the system's) while the rows put there stay open, which a
//!   RESTORE undoes -- the table equal, read stale. Extents set where the same transaction freed some widen that change
//!   instead (IsTailIamSet: a rolled-back TRUNCATE's compensation, review of #619).
//! Still not counted, the table read consistent where a RESTORE differs: a large table's TRUNCATE (a deferred
//! drop: the rowset replaced, its extents freed later, maybe past LastLSN), a partition switched in the tail, pages
//! freed from a mixed extent (the IAM's single-page slots); a schema change shows on the system tables' rows only
//! (sysrowsets, sysallocunits, syscolpars ...), not on the table's.
bool IsTailRowChange(const LogRecord &r) {
	if (!r.has_allocation_unit || !r.has_page) {
		return false;
	}
	if (IsRowOperation(r.op)) {
		return IsRowContext(r.context);
	}
	if (r.op == log_op::FORMAT_PAGE) {
		return IsRowContext(r.context) && HoldsPageImage(r);
	}
	return r.op == log_op::SET_BITS && r.context == log_context::IAM && FreesExtents(r);
}

//! Extents allocated to a unit (a SET_BITS setting bits of its IAM page), not counted on their own (an allocation
//! may commit apart from the rows put there: IsTailRowChange).
bool IsTailIamSet(const LogRecord &r) {
	return r.op == log_op::SET_BITS && r.context == log_context::IAM && r.has_allocation_unit && r.has_page &&
		   !FreesExtents(r);
}

bool FormattedInTail(const FuzzySummary &tail, uint16_t file, uint32_t page) {
	return tail.formatted.count(static_cast<uint64_t>(file) << 32 | page) != 0;
}

FuzzySummary SummarizeLogTail(const LogTailReader &tail, const Lsn &first, const Lsn &last, const Lsn &checkpoint,
							  const std::function<void(uint64_t bytes)> &poll, LogMap *map) {
	Summarizer summarizer(first, last, checkpoint);
	LogMapBuilder builder(last);  // bounded as the summary is
	uint64_t read = 0;
	LogTailCursor cursor(tail);
	LogRecord r;
	while (cursor.Next(r)) {
		if (poll && read++ % SUMMARY_POLL_RECORDS == 0) {
			poll(summarizer.Bytes() + (map ? builder.MemoryBytes() : 0));
		}
		summarizer.Add(r);
		if (map) {
			builder.Add(r);
		}
	}
	// A data backup's tail runs from FirstLSN (at or before the checkpoint) to LastLSN: one that does not
	// hold the checkpoint's own record was not read whole, and a summary of what it holds would read as
	// consistent (review of #591: an empty one did).
	if (!checkpoint.IsZero() && first <= checkpoint && !(last <= checkpoint) && !summarizer.SawCheckpoint()) {
		throw FormatError("backup: the log tail (" + first.ToDecimal() + " to " + last.ToDecimal() +
						  ") holds no record at its CheckpointLSN " + checkpoint.ToDecimal() +
						  ": it is not read whole");
	}
	// Nor one that stops before its end: a change committed past where it stops would read as consistent
	// (review of #591). LastLSN is the record after the backup's, so the check is the record it follows.
	if (!last.IsZero() && !(last <= first) &&
		(summarizer.Reached().IsZero() ||
		 !TailReachesLast(summarizer.Reached(), summarizer.ReachedBlockSize(), last))) {
		throw FormatError("backup: the log tail (" + first.ToDecimal() + " to " + last.ToDecimal() + ") ends at " +
						  (summarizer.Reached().IsZero() ? std::string("no record")
														 : "the record " + summarizer.Reached().ToDecimal()) +
						  ", not at the record its LastLSN follows: it is not read whole");
	}
	if (map) {
		*map = builder.Finish(cursor.Runs());
	}
	return summarizer.Finish();
}

FuzzySummary SummarizeLogRecords(const std::vector<LogRecord> &records, const Lsn &first, const Lsn &last,
								 const Lsn &checkpoint) {
	Summarizer summarizer(first, last, checkpoint);
	for (const auto &r : records) {
		summarizer.Add(r);
	}
	return summarizer.Finish();
}

const char *TransactionStateName(FuzzySummary::State state) {
	switch (state) {
	case FuzzySummary::State::Open:
		return "open";
	case FuzzySummary::State::Committed:
		return "committed";
	case FuzzySummary::State::RolledBack:
		return "rolled back";
	default:
		return "no begin";
	}
}

std::string TransactionIdText(uint64_t transaction) {
	char buf[24];
	snprintf(buf, sizeof(buf), "%04x:%08x", static_cast<unsigned>(transaction >> 32),
			 static_cast<unsigned>(transaction & 0xffffffffu));
	return buf;
}

const char *TableFuzziness::Status() const {
	if (stale && dirty) {
		return "stale+dirty";
	}
	if (stale) {
		return "stale";
	}
	return dirty ? "dirty" : "consistent";
}

bool ChangeShows(bool open, const FuzzySummary::Change &c, PageState state, const Lsn &copy_lsn,
				 const Lsn &checkpoint) {
	// Off the IAM pages ShowingOf asks neither an open transaction's rows nor those of a rollback with compensations
	// here: it matches each change with its undo (ShowingPass::Pair).
	if (open) {
		// (iii): its oldest row operation on the page no newer than the copy: the copy holds what a RESTORE
		// undoes. One made after the copy (or on a page the image does not have) is not in it; a Pending or
		// unreadable page may hold it. Extents freed on an IAM page the backup holds as not live, one holding
		// rows the change's transaction did not put there (`foreign_page`), were freed by the open change with
		// the page itself: a TRUNCATE still open, whose rows the image lacks and a RESTORE gives back (fixture
		// tail_window, open_truncated; review of #619). One the tail formatted with only that transaction's rows
		// on its unit was taken into use by it, and a RESTORE undoes both. Its own rows on a page the database had
		// read dirty though a RESTORE is as empty: the price.
		return state == PageState::Present	 ? !Newer(c.oldest, copy_lsn)
			   : state == PageState::NotLive ? c.iam && c.foreign_page
											 : true;
	}
	if (c.rolled_back) {
		// Its changes undone in the tail: the copy differs only when it holds a change and lacks the
		// compensation, between the two. An IAM page the backup holds as not live whose extents the change
		// freed and the compensation set again, one holding rows the change's transaction did not put there
		// (`regained`), was freed by the change and given back (a TRUNCATE frees its IAM page: fixture tail_window,
		// rollback_truncated, review of #619): the image lacks it when that came after CheckpointLSN, as (iv) says of a
		// committed one. Any other change on a page not live -- one taken into use after the image by rows the rollback
		// removed, its IAM page formatted in the tail (rollback_grown) -- holds nothing a RESTORE keeps, nor does a
		// Pending or unreadable page.
		return state == PageState::Present	 ? !Newer(c.oldest, copy_lsn) && Newer(c.newest, copy_lsn)
			   : state == PageState::NotLive ? c.regained && Newer(c.newest, checkpoint)
											 : false;
	}
	// (iv): a committed change the copy does not hold. A page the backup holds as not live was freed before
	// the image (its rows gone with it: a delete, a split), unless the change came after CheckpointLSN, on a
	// page taken into use after the image; a Pending or unreadable one holds none. Extents freed on an IAM page
	// not live in the image are not rows the image or a RESTORE holds (fixture tail_window, rollback_grown: a
	// system transaction, DeallocateBulkTempPages, freeing a rolled-back insert's extents; review of #619).
	return state == PageState::Present	 ? Newer(c.newest, copy_lsn)
		   : state == PageState::NotLive ? !c.iam && Newer(c.newest, checkpoint)
										 : true;
}

namespace {

//! One pass of ShowingOf: its share of the pages (by hash; an IAM page's changes in the first pass alone).
class ShowingPass {
public:
	ShowingPass(const FuzzySummary &summary, const std::unordered_set<uint64_t> *units, uint64_t passes, uint64_t pass,
				const CopyLookup &copies, bool touched, std::unordered_map<uint64_t, UnitShowing> &out,
				const std::function<void()> &poll)
		: summary_(summary),
		  units_(units),
		  passes_(passes),
		  pass_(pass),
		  copies_(copies),
		  touched_(touched),
		  out_(out),
		  poll_(poll) {}

	//! What it holds, roughly, in bytes (its pages' copy states, its pairs, its committed rows).
	uint64_t Bytes() const {
		return (copies_seen_.size() + rolled_.size() + unpaired_.size() + images_.size() + committed_rows_.size()) *
				   64 +
			   iam_changes_.size() * 112;
	}

	//! Its page states let go once its pass is done: only the IAM pages' changes wait for FinishIam (their copies
	//! looked up again then).
	void LetPagesGo() {
		std::unordered_map<uint64_t, std::pair<PageState, Lsn>>().swap(copies_seen_);
		std::unordered_map<ChangeKey, uint8_t, ChangeKeyHash>().swap(rolled_);
		std::unordered_map<uint64_t, std::vector<uint64_t>>().swap(committed_rows_);
	}

	void Add(const LogRecord &r) {
		if (poll_ && ++seen_ % SHOWING_POLL_RECORDS == 0) {
			poll_();
		}
		if ((!summary_.last.IsZero() && summary_.last <= r.lsn) || r.transaction == 0) {
			return;	 // not the backup's, or the system's own work (the summary's rules)
		}
		const bool row = IsTailRowChange(r);
		if (!row && !IsTailIamSet(r)) {
			return;
		}
		if (units_ && !units_->count(r.allocation_unit)) {
			return;
		}
		auto t = summary_.transactions.find(r.transaction);
		if (t == summary_.transactions.end()) {
			return;	 // every transaction with a record before LastLSN is the summary's: a record past it
		}
		const uint64_t page = PageKeyOf(r);
		const bool iam_page = summary_.IsIamPage(r.allocation_unit, page);
		if (iam_page ? pass_ != 0 : (passes_ > 1 && Mix(page) % passes_ != pass_)) {
			return;
		}
		if (row && FreesUnlinked(summary_, r)) {
			return;
		}
		UnitShowing &shows = out_[r.allocation_unit];
		if (touched_ && row) {
			shows.touched.insert(r.transaction);
		}
		const FuzzySummary::State state = t->second.state;
		if (iam_page) {
			// Made whole, as the summary once kept it: created by a row change (an IAM change when it is extents
			// freed), widened by its later ones and by extents set again (`regained`).
			const ChangeKey key{r.allocation_unit, page, r.transaction};
			auto pair = iam_changes_.find(key);
			if (pair == iam_changes_.end()) {
				if (!row) {
					return;	 // extents set with no change of the same transaction there before: widens nothing
				}
				FuzzySummary::Change c;
				c.transaction = r.transaction;
				c.oldest = c.newest = r.lsn;
				c.iam = r.op == log_op::SET_BITS;
				iam_changes_.emplace(key, c);
				return;
			}
			Widen(pair->second, r.lsn);
			pair->second.regained = pair->second.regained || !row;
			return;
		}
		const bool open = state == FuzzySummary::State::Open;
		const bool rolled_back = state == FuzzySummary::State::RolledBack;
		if (!open && !rolled_back) {
			NoteCommittedRows(r.allocation_unit, r.transaction);
		}
		Lsn copy_lsn;
		const PageState copy = Copy(page, copy_lsn);
		if (open) {
			// (iii): a record no newer than the copy is in it -- and so may be its compensation (PairedInto).
			if (copy == PageState::Present && !Newer(r.lsn, copy_lsn)) {
				Pair(r);
			} else if (copy == PageState::Pending) {
				shows.dirty.insert(r.transaction);
			}
			return;
		}
		if (rolled_back && r.op == log_op::FORMAT_PAGE && copy == PageState::Present && !Newer(r.lsn, copy_lsn)) {
			images_.insert(ChangeKey{r.allocation_unit, 0, r.transaction});
		}
		if (rolled_back && t->second.compensated && !summary_.aborted.Undone().Names(r.transaction)) {
			// What the copies lack: a rollback that began before the log read has changes there is no record of, all of
			// them in the copies (they are from before CheckpointLSN).
			const bool lacks = Newer(r.lsn, copy == PageState::Present ? copy_lsn : summary_.checkpoint);
			if (r.op == log_op::FORMAT_PAGE) {
				// A page's image has no compensation of its own: its extent is freed (FinishIam, by images_).
				Side(r, page, copy, lacks, 4);
			} else {
				if (lacks) {
					Pair(r);
				}
				Side(r, page, copy, lacks, 0);
			}
		} else if (rolled_back) {
			// Stale when the copy is between its oldest record on the page and its newest.
			Side(r, page, copy, copy == PageState::Present && Newer(r.lsn, copy_lsn), 4);
		} else if (copy == PageState::Present	? Newer(r.lsn, copy_lsn)
				   : copy == PageState::NotLive ? Newer(r.lsn, summary_.checkpoint)
												: true) {
			shows.stale.insert(r.transaction);	// (iv): a record newer than the copy is not in it
		}
	}

	//! The pass's rolled-back pairs judged. The IAM pages' changes wait for every pass (FinishIam): whether a page
	//! holds rows another committed transaction put on the unit is every page's to say.
	void Finish() {
		for (const auto &r : rolled_) {
			if (r.second == 7) {
				out_[r.first.unit].stale.insert(r.first.transaction);
			}
		}
	}

	void FinishIam(const std::unordered_map<uint64_t, std::vector<uint64_t>> &committed_rows,
				   const std::unordered_set<ChangeKey, ChangeKeyHash> &images) {
		const auto others = [&](uint64_t unit, uint64_t transaction) {
			auto it = committed_rows.find(unit);
			if (it == committed_rows.end()) {
				return false;
			}
			for (uint64_t t : it->second) {
				if (t != transaction) {
					return true;
				}
			}
			return false;
		};
		for (auto &p : iam_changes_) {
			FuzzySummary::Change c = p.second;
			auto t = summary_.transactions.find(c.transaction);
			const bool open = t->second.state == FuzzySummary::State::Open;
			c.rolled_back = t->second.state == FuzzySummary::State::RolledBack;
			// A page formatted in the tail is one taken into use while the backup ran: extents it freed and set
			// again were the transaction's own -- unless another transaction committed rows on the unit.
			c.foreign_page = !summary_.formatted.count(p.first.page) || others(p.first.unit, c.transaction);
			c.regained = c.regained && c.foreign_page;
			Lsn copy_lsn;
			const PageState copy = Copy(p.first.page, copy_lsn);
			// Page images a rolled-back load left in the copies, their extents freed after the IAM page's: the copy
			// reads their rows (ChangeShows sees the free alone, a change the copy lacks with its undo).
			const bool loaded = c.rolled_back && copy == PageState::Present && Newer(c.newest, copy_lsn) &&
								images.count(ChangeKey{p.first.unit, 0, c.transaction});
			if (loaded || ChangeShows(open, c, copy, copy_lsn, summary_.checkpoint)) {
				UnitShowing &shows = out_[p.first.unit];
				(open ? shows.dirty : shows.stale).insert(c.transaction);
			}
		}
	}

	//! What the pass's copies hold of an open transaction's changes, or lack of a rolled-back one's, less their
	//! compensations, by unit and transaction, added into `into`: a sum of 0 (of 64-bit hashes) is every change with
	//! its undo, on whatever pages the two are (a split moves a row between them).
	void PairedInto(std::unordered_map<ChangeKey, uint64_t, ChangeKeyHash> &into) {
		for (const auto &u : unpaired_) {
			into[u.first] += u.second;
		}
		std::unordered_map<ChangeKey, uint64_t, ChangeKeyHash>().swap(unpaired_);
	}

	//! The rolled-back transactions with a page's image in a copy, by unit (the key's page 0): what FinishIam asks.
	void ImagesInto(std::unordered_set<ChangeKey, ChangeKeyHash> &into) const {
		into.insert(images_.begin(), images_.end());
	}

	//! The committed transactions with rows on each unit, two at most: what FinishIam asks.
	void CommittedRowsInto(std::unordered_map<uint64_t, std::vector<uint64_t>> &into) const {
		for (const auto &u : committed_rows_) {
			for (uint64_t t : u.second) {
				auto &list = into[u.first];
				if (list.size() < 2 && std::find(list.begin(), list.end(), t) == list.end()) {
					list.push_back(t);
				}
			}
		}
		for (const auto &p : iam_changes_) {
			auto t = summary_.transactions.find(p.second.transaction);
			if (!p.second.iam && t->second.state != FuzzySummary::State::Open &&
				t->second.state != FuzzySummary::State::RolledBack) {
				auto &list = into[p.first.unit];
				if (list.size() < 2 && std::find(list.begin(), list.end(), p.second.transaction) == list.end()) {
					list.push_back(p.second.transaction);
				}
			}
		}
	}

private:
	//! A change by its previous record's LSN, a compensation, which undoes the record after its undo-next LSN, by that.
	void Pair(const LogRecord &r) {
		const uint64_t undone = Mix(((static_cast<uint64_t>(r.previous.vlf) << 32) | r.previous.block) +
									Mix(static_cast<uint64_t>(r.previous.slot) + 1));
		unpaired_[ChangeKey{r.allocation_unit, 0, r.transaction}] +=
			(r.flags & LogRecord::COMPENSATION) ? 0 - undone : undone;
	}

	//! A rolled-back transaction's record on a page, older or newer than its copy; `judged` 4: the page is judged by
	//! which sides its records are on.
	void Side(const LogRecord &r, uint64_t page, PageState copy, bool newer, uint8_t judged) {
		if (copy == PageState::Present) {
			rolled_[ChangeKey{r.allocation_unit, page, r.transaction}] |= (newer ? 2 : 1) | judged;
		}
	}

	static void Widen(FuzzySummary::Change &c, const Lsn &lsn) {
		if (Newer(lsn, c.newest)) {
			c.newest = lsn;
		}
		if (Newer(c.oldest, lsn)) {
			c.oldest = lsn;
		}
	}

	void NoteCommittedRows(uint64_t unit, uint64_t transaction) {
		auto &list = committed_rows_[unit];
		if (list.size() < 2 && std::find(list.begin(), list.end(), transaction) == list.end()) {
			list.push_back(transaction);
		}
	}

	PageState Copy(uint64_t page, Lsn &lsn) {
		auto it = copies_seen_.find(page);
		if (it == copies_seen_.end()) {
			Lsn read;
			const PageState state = copies_(page, read);
			it = copies_seen_.emplace(page, std::make_pair(state, read)).first;
		}
		lsn = it->second.second;
		return it->second.first;
	}

	const FuzzySummary &summary_;
	const std::unordered_set<uint64_t> *units_;
	const uint64_t passes_;
	const uint64_t pass_;
	const CopyLookup &copies_;
	const bool touched_;
	std::unordered_map<uint64_t, UnitShowing> &out_;
	const std::function<void()> &poll_;
	uint64_t seen_ = 0;
	std::unordered_map<uint64_t, std::pair<PageState, Lsn>> copies_seen_;
	//! 1: a record no newer than the copy, 2: a newer one, 4: judged so (Side).
	std::unordered_map<ChangeKey, uint8_t, ChangeKeyHash> rolled_;
	std::unordered_map<ChangeKey, uint64_t, ChangeKeyHash> unpaired_;  // PairedInto's, its page 0
	std::unordered_set<ChangeKey, ChangeKeyHash> images_;			   // ImagesInto's, its page 0
	std::unordered_map<ChangeKey, FuzzySummary::Change, ChangeKeyHash> iam_changes_;
	std::unordered_map<uint64_t, std::vector<uint64_t>> committed_rows_;
};

TableFuzziness FuzzinessFrom(const std::unordered_set<uint64_t> &dirty, const std::unordered_set<uint64_t> &stale) {
	TableFuzziness result;
	result.dirty = !dirty.empty();
	result.stale = !stale.empty();
	result.open_transactions = static_cast<uint32_t>(dirty.size());
	result.stale_transactions = static_cast<uint32_t>(stale.size());
	return result;
}

}  // namespace

CopyLookup CopiesOf(const PageStore &pages) {
	return [&pages](uint64_t page, Lsn &lsn) {
		Page copy;
		const PageState state = CopyOf(pages, page, copy);
		lsn = copy.header.lsn;
		return state;
	};
}

std::unordered_map<uint64_t, UnitShowing> ShowingOf(const FuzzySummary &summary,
													const std::unordered_set<uint64_t> *units,
													const RecordStream &records, const CopyLookup &copies,
													uint64_t page_budget, bool touched,
													const std::function<void(uint64_t bytes)> &hold) {
	uint64_t pages = 0;
	if (units) {
		for (uint64_t u : *units) {
			pages += summary.ChangedPages(u);
		}
	} else {
		for (const auto &u : summary.units) {
			pages += summary.ChangedPages(u.first);
		}
	}
	const uint64_t passes = page_budget && pages > page_budget ? (pages + page_budget - 1) / page_budget : 1;
	std::unordered_map<uint64_t, UnitShowing> out;
	std::unique_ptr<ShowingPass> first;
	ShowingPass *current = nullptr;
	std::unordered_map<uint64_t, std::vector<uint64_t>> committed_rows;
	std::unordered_map<ChangeKey, uint64_t, ChangeKeyHash> unpaired;
	std::unordered_set<ChangeKey, ChangeKeyHash> images;
	// What the judgement holds: the pass under way, the first one's IAM changes kept, the answers so far.
	const std::function<void()> poll = [&]() {
		if (!hold) {
			return;
		}
		uint64_t bytes = (current ? current->Bytes() : 0) + (first ? first->Bytes() : 0) +
						 (committed_rows.size() + unpaired.size() + images.size()) * 64;
		for (const auto &u : out) {
			bytes += 96 + (u.second.dirty.size() + u.second.stale.size() + u.second.touched.size()) * 32;
		}
		hold(bytes);
	};
	for (uint64_t pass = 0; pass < passes; pass++) {
		std::unique_ptr<ShowingPass> p(new ShowingPass(summary, units, passes, pass, copies, touched, out, poll));
		current = p.get();
		records([&p](const LogRecord &r) { p->Add(r); });
		p->Finish();
		p->PairedInto(unpaired);
		p->ImagesInto(images);
		p->CommittedRowsInto(committed_rows);
		p->LetPagesGo();  // a pass's page states gone before the next (review: pass 0's were kept to the end)
		current = nullptr;
		if (pass == 0) {
			first = std::move(p);  // its IAM pages' changes, judged once every pass has said its rows
		}
		poll();
	}
	first->FinishIam(committed_rows, images);
	for (const auto &u : unpaired) {
		if (u.second) {
			auto t = summary.transactions.find(u.first.transaction);
			UnitShowing &shows = out[u.first.unit];
			(t->second.state == FuzzySummary::State::Open ? shows.dirty : shows.stale).insert(u.first.transaction);
		}
	}
	return out;
}

TableFuzziness FuzzinessOf(const FuzzySummary &summary, const std::vector<uint64_t> &units, const PageStore &pages,
						   const UnitRecords &records, uint64_t page_budget,
						   const std::function<void(uint64_t bytes)> &hold) {
	const std::unordered_set<uint64_t> wanted(units.begin(), units.end());
	const auto shows = ShowingOf(
		summary, &wanted, [&](const std::function<void(const LogRecord &)> &each) { records(units, each); },
		CopiesOf(pages), page_budget, false, hold);
	std::unordered_set<uint64_t> dirty;
	std::unordered_set<uint64_t> stale;
	for (const auto &u : shows) {
		dirty.insert(u.second.dirty.begin(), u.second.dirty.end());
		stale.insert(u.second.stale.begin(), u.second.stale.end());
	}
	return FuzzinessFrom(dirty, stale);
}

TableFuzziness FuzzinessMemo::Of(const FuzzySummary &summary, const std::vector<uint64_t> &units,
								 const PageStore &pages, const UnitRecords &records, uint64_t page_budget,
								 const std::function<void(uint64_t bytes)> &hold) {
	// A table's transactions are counted once over its units: each unit's kept as its own set, joined here.
	std::vector<std::shared_ptr<const UnitShows>> shows;
	Compute(summary, units, pages, records, page_budget, hold, &shows);
	std::unordered_set<uint64_t> dirty;
	std::unordered_set<uint64_t> stale;
	for (const auto &unit : shows) {
		dirty.insert(unit->dirty.begin(), unit->dirty.end());
		stale.insert(unit->stale.begin(), unit->stale.end());
	}
	return FuzzinessFrom(dirty, stale);
}

void FuzzinessMemo::Prefetch(const FuzzySummary &summary, const std::vector<uint64_t> &units, const PageStore &pages,
							 const UnitRecords &records, uint64_t page_budget,
							 const std::function<void(uint64_t bytes)> &hold) {
	// In groups whose changed pages fit the budget: ShowingOf's passes come from all its units' pages, each pass
	// reading every unit's records, so one group past the budget would read tables that fit alone in one pass as
	// many times as it has passes (review: ten tables of 1.5 M pages under a 2 M budget, 8 passes over all ten
	// where each was one). A unit past the budget alone is a group of its own, its passes its own.
	if (!page_budget) {
		Compute(summary, units, pages, records, page_budget, hold, nullptr);
		return;
	}
	std::vector<uint64_t> group;
	uint64_t group_pages = 0;
	for (uint64_t au : units) {
		const uint64_t changed = summary.ChangedPages(au);
		if (!group.empty() && group_pages + changed > page_budget) {
			Compute(summary, group, pages, records, page_budget, hold, nullptr);
			group.clear();
			group_pages = 0;
		}
		group.push_back(au);
		group_pages += changed;
	}
	if (!group.empty()) {
		Compute(summary, group, pages, records, page_budget, hold, nullptr);
	}
}

void FuzzinessMemo::Compute(const FuzzySummary &summary, const std::vector<uint64_t> &units, const PageStore &pages,
							const UnitRecords &records, uint64_t page_budget,
							const std::function<void(uint64_t bytes)> &hold,
							std::vector<std::shared_ptr<const UnitShows>> *kept) {
	std::vector<uint64_t> missing;
	{
		std::lock_guard<std::mutex> guard(lock_);
		std::unordered_set<uint64_t> asked;	 // a prefetch's tables may share a unit: asked of the tail once
		for (auto au : units) {
			if (!summary.units.count(au) || !asked.insert(au).second) {
				continue;
			}
			auto found = units_.find(au);
			if (found != units_.end()) {
				if (kept) {
					kept->push_back(found->second);
				}
			} else {
				missing.push_back(au);
			}
		}
	}
	if (missing.empty()) {
		return;
	}
	// Worked out outside the lock, together: the units' records read once (a block they share read once), their
	// copies fetched, which may wait on I/O (review: a partitioned table's units were read one by one).
	const std::unordered_set<uint64_t> wanted(missing.begin(), missing.end());
	const auto shown = ShowingOf(
		summary, &wanted, [&](const std::function<void(const LogRecord &)> &each) { records(missing, each); },
		CopiesOf(pages), page_budget, false, hold);
	std::lock_guard<std::mutex> guard(lock_);
	for (auto au : missing) {
		auto made = std::make_shared<UnitShows>();
		auto it = shown.find(au);
		if (it != shown.end()) {
			made->dirty.assign(it->second.dirty.begin(), it->second.dirty.end());
			made->stale.assign(it->second.stale.begin(), it->second.stale.end());
		}
		auto put = units_.emplace(au, made);
		if (put.second) {
			transactions_ += made->dirty.size() + made->stale.size();
		}
		if (kept) {
			kept->push_back(put.first->second);
		}
	}
}

size_t FuzzinessMemo::MemoryBytes() const {
	std::lock_guard<std::mutex> guard(lock_);
	return units_.size() * (sizeof(UnitShows) + 64) + transactions_ * sizeof(uint64_t);
}

std::vector<uint64_t> BaseUnitsOf(const CatalogTable &table, bool with_left_out) {
	// A clustered columnstore's rowsets the scan reads (spec 089 PR 1d): its columnstore rowsets, delta stores and
	// delete bitmaps -- not the mapping index it keeps beside B-tree indexes (ownertype 5), which holds none of its
	// rows. One its catalog does not describe (no rowgroups read) has every unit counted, as restore mode guards each.
	const bool by_role = table.shape == TableShape::Columnstore && table.decodable;
	std::set<uint64_t> read;
	if (by_role) {
		for (const auto &p : table.partitions) {
			read.insert(p.rowset_id);
			if (p.delete_bitmap != 0) {
				read.insert(p.delete_bitmap);
			}
			for (const auto &g : p.rowgroups) {
				if (g.delta_store != 0) {
					read.insert(g.delta_store);
				}
			}
		}
	}
	std::set<int32_t> left_out;
	for (const auto &p : table.partitions) {
		if (!p.left_out.empty() && table.decodable && !with_left_out) {
			left_out.insert(p.partition_number);
		}
	}
	std::vector<uint64_t> units;
	for (const auto &u : table.units) {
		if (left_out.count(u.partition_number)) {
			continue;
		}
		if (u.index_id <= 1 && (!by_role || read.count(u.unit.owner_id))) {
			units.push_back(u.unit.auid);
		}
	}
	return units;
}

TableFuzziness FuzzinessOf(const FuzzySummary &summary, const CatalogTable &table, const PageStore &pages,
						   const UnitRecords &records, uint64_t page_budget,
						   const std::function<void(uint64_t bytes)> &hold) {
	return FuzzinessOf(summary, BaseUnitsOf(table), pages, records, page_budget, hold);
}

bool ParseFuzzyMode(const std::string &text, FuzzyMode &mode) {
	std::string lower(text);
	std::transform(lower.begin(), lower.end(), lower.begin(),
				   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (lower == "warn") {
		mode = FuzzyMode::Warn;
	} else if (lower == "error") {
		mode = FuzzyMode::Error;
	} else if (lower == "ignore") {
		mode = FuzzyMode::Ignore;
	} else {
		return false;
	}
	return true;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
