//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_log_truncates.cpp
//
// Spec 089 PR 1c (review of #823): the TRUNCATEs a backup's log holds, and those of the logs between two states.
// DuckDB-free.
//===----------------------------------------------------------------------===//

#include "backup/backup_log_truncates.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_fuzzy.hpp"
#include "backup/backup_system_tables.hpp"

#include <algorithm>
#include <unordered_set>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

//! LOP_HOBT_DDL's fixed part (36 bytes) and its action ALTER_HOBT (log_op::HOBT_DDL).
constexpr uint16_t HOBT_DDL_FIXED = 36;
constexpr uint32_t ALTER_HOBT = 2;
//! The allocation units of sys.sysrowsets' and sys.sysallocunits' clustered indexes (object 5 and 7, << 16: fn_dblog's
//! AllocUnitId on 2017 to 2025).
constexpr uint64_t SYSROWSETS_UNIT = 5ull << 16;
constexpr uint64_t SYSALLOCUNITS_UNIT = 7ull << 16;
//! Where a deleted row of each names its rowset -- sysrowsets' rowsetid, sysallocunits' ownerid -- and sysallocunits'
//! auid its unit: the catalog reader's own offsets (BootstrapLayout; measured on the moves fixture's log: a REBUILD's
//! deletions name the rowset it drops and its units).
size_t OffsetOf(const char *table, const char *column) {
	for (const auto &c : BootstrapLayout(table).columns) {
		if (c.name == column) {
			return static_cast<size_t>(c.offset);
		}
	}
	throw FormatError(std::string("backup: the bootstrap table ") + table + " has no column " + column);
}

uint16_t U16At(const uint8_t *p) {
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t U32At(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
		   (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t U64At(const uint8_t *p) {
	return static_cast<uint64_t>(U32At(p)) | (static_cast<uint64_t>(U32At(p + 4)) << 32);
}

//! The rowset a DELETE_ROWS of sys.sysrowsets or sys.sysallocunits drops, and of sys.sysallocunits the unit (else
//! zero): its row image (element 0, a primary record), the ids at their columns' places; false when the record holds
//! no such row.
bool DroppedRow(const LogRecord &r, uint64_t &rowset, uint64_t &unit) {
	std::vector<LogElement> elements;
	try {
		elements = RowLogElements(r, "a deletion of the catalog's rowsets");
	} catch (FormatError &) {
		return false;
	}
	static const size_t ROWSET_AT = OffsetOf("sysrowsets", "rowsetid");
	static const size_t OWNER_AT = OffsetOf("sysallocunits", "ownerid");
	static const size_t AUID_AT = OffsetOf("sysallocunits", "auid");
	const size_t at = r.allocation_unit == SYSROWSETS_UNIT ? ROWSET_AT : OWNER_AT;
	if (elements.empty() || elements[0].length < at + 8 || (elements[0].data[0] & 0x0E) != 0) {
		return false;
	}
	rowset = U64At(elements[0].data + at);
	if (r.allocation_unit == SYSALLOCUNITS_UNIT && elements[0].length < AUID_AT + 8) {
		return false;
	}
	unit = r.allocation_unit == SYSALLOCUNITS_UNIT ? U64At(elements[0].data + AUID_AT) : 0;
	return true;
}

bool Before(const Lsn &a, const Lsn &b) {
	return a <= b && !(b <= a);
}

void Union(std::vector<uint64_t> &into, const std::vector<uint64_t> &from) {
	for (auto id : from) {
		if (std::find(into.begin(), into.end(), id) == into.end()) {
			into.push_back(id);
		}
	}
}

}  // namespace

size_t BackupTruncates::MemoryBytes() const {
	size_t bytes = sizeof(*this) + refused.size() * sizeof(uint64_t);
	for (const auto &t : transactions) {
		bytes += 96 + (t.second.rowsets.size() + t.second.units.size() + t.second.undone.size() +
					   t.second.dropped.size() + t.second.dropped_units.size() + t.second.allocated.size()) *
						  sizeof(uint64_t);
	}
	return bytes;
}

void TruncateScanner::AddId(std::vector<uint64_t> &ids, uint64_t id) {
	if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
		ids.push_back(id);
		bytes_ += sizeof(uint64_t);
	}
}

void TruncateScanner::RemoveId(std::vector<uint64_t> &ids, uint64_t id) {
	auto it = std::find(ids.begin(), ids.end(), id);
	if (it != ids.end()) {
		ids.erase(it);
		bytes_ -= sizeof(uint64_t);
	}
}

void TruncateScanner::Add(const LogRecord &r) {
	if (!read_) {
		read_ = true;
		first_read_ = r.lsn;  // in log order: the lowest
	}
	if (!last_.IsZero() && last_ <= r.lsn) {
		return;	 // not the backup's
	}
	if (r.transaction == 0) {
		return;	 // the system's own work, no transaction's
	}
	if (r.op == log_op::BEGIN_XACT) {
		if (begun_.emplace(r.transaction, r.lsn).second) {
			bytes_ += 32;
		}
		return;
	}
	if (r.op == log_op::COMMIT_XACT || r.op == log_op::ABORT_XACT) {
		End(r.transaction, r);
		return;
	}
	const bool altered = r.op == log_op::HOBT_DDL && r.bytes && r.fixed_length >= HOBT_DDL_FIXED &&
						 r.length >= HOBT_DDL_FIXED && U32At(r.bytes + 32) == ALTER_HOBT;
	// Extents freed of a unit: a SET_BITS in an IAM context clearing bits (IsTailRowChange's rule), not a rollback's
	// (an allocation undone).
	const bool compensation = (r.flags & LogRecord::COMPENSATION) != 0;
	const bool freed = !compensation && r.op == log_op::SET_BITS && r.context == log_context::IAM && IsTailRowChange(r);
	// A rowset dropped (a REBUILD, a DROP, a MERGE): its catalog rows deleted.
	const bool drops = r.op == log_op::DELETE_ROWS && r.has_allocation_unit &&
					   (r.allocation_unit == SYSROWSETS_UNIT || r.allocation_unit == SYSALLOCUNITS_UNIT);
	// Extents set again in compensation (a ROLLBACK TO a savepoint after a TRUNCATE): its free undone.
	const bool regained = compensation && IsTailIamSet(r);
	// Extents allocated (spec 089 PR 1d): a unit allocated to before it frees anything is no TRUNCATE's.
	const bool allocates = !compensation && IsTailIamSet(r);
	if (!altered && !freed && !drops && !regained && !allocates) {
		return;
	}
	auto made = evidence_.emplace(r.transaction, Open());
	if (made.second) {
		bytes_ += 96;
	}
	auto &t = made.first->second.evidence;
	auto &words = made.first->second.words;
	// A unit's state here, its first word kept (spec 089 PR 1d; one lookup a record: a bulk load allocates by the
	// million).
	auto word = [&](uint64_t u, uint8_t first) -> uint8_t & {
		auto w = words.emplace(u, first);
		if (w.second) {
			bytes_ += WORD_BYTES;
		}
		return w.first->second;
	};
	uint64_t rowset = 0;
	uint64_t unit = 0;
	if (drops) {
		out_.catalog_deletions++;
		if (DroppedRow(r, rowset, unit)) {
			AddId(t.dropped, rowset);
			if (unit) {
				AddId(t.dropped_units, unit);
			}
		} else {
			out_.catalog_deletions_unread++;
			t.drops = true;
		}
	} else if (regained) {
		uint8_t &w = word(r.allocation_unit, 0);
		if (w & IN_UNITS) {
			RemoveId(t.units, r.allocation_unit);
		}
		if (!(w & IN_UNDONE)) {
			t.undone.push_back(r.allocation_unit);
			bytes_ += sizeof(uint64_t);
		}
		w = static_cast<uint8_t>((w & ~IN_UNITS) | IN_UNDONE);
	} else if (allocates) {
		auto w = words.emplace(r.allocation_unit, FIRST_ALLOCATED);
		if (w.second) {
			bytes_ += WORD_BYTES + sizeof(uint64_t);
			t.allocated.push_back(r.allocation_unit);  // its first word here an allocation
		}
	} else if (altered) {
		AddId(t.rowsets, (static_cast<uint64_t>(U16At(r.bytes + 28)) << 48) |
							 (static_cast<uint64_t>(U32At(r.bytes + 24)) << 16) | U16At(r.bytes + 30));
	} else {
		// Every free kept, an allocated-first unit's too: a part of the transaction an earlier log holds may have
		// spoken of the unit first (Merge decides by the first word over every part).
		uint8_t &w = word(r.allocation_unit, 0);
		if (w & IN_UNDONE) {
			RemoveId(t.undone, r.allocation_unit);
		}
		if (!(w & IN_UNITS)) {
			t.units.push_back(r.allocation_unit);
			bytes_ += sizeof(uint64_t);
		}
		w = static_cast<uint8_t>((w & ~IN_UNDONE) | IN_UNITS);
	}
}

void TruncateScanner::End(uint64_t transaction, const LogRecord &r) {
	auto began = begun_.find(transaction);
	const bool begun = began != begun_.end();
	Lsn begin;
	if (begun) {
		begin = began->second;
		begun_.erase(began);
		bytes_ -= 32;
	}
	BackupTruncates::Transaction t;
	// The units it freed whose first word here is no allocation (spec 089 PR 1d).
	std::vector<uint64_t> freed_first;
	auto it = evidence_.find(transaction);
	if (it != evidence_.end()) {
		t = std::move(it->second.evidence);
		for (auto u : t.units) {
			if (!(it->second.words[u] & FIRST_ALLOCATED)) {
				freed_first.push_back(u);
			}
		}
		bytes_ -= 96 + it->second.words.size() * WORD_BYTES +
				  (t.rowsets.size() + t.units.size() + t.undone.size() + t.dropped.size() + t.dropped_units.size() +
				   t.allocated.size()) *
					  sizeof(uint64_t);
		evidence_.erase(it);
	}
	t.begun = begun;
	t.begin = begin;
	t.committed = r.op == log_op::COMMIT_XACT;
	t.end = r.lsn;
	// Begun here: a truncate only when it committed with both for a rowset it did not drop. Begun in an earlier log:
	// its fate (and what it holds here) for the evidence that log keeps -- whatever it holds here, as no log knows the
	// other's part.
	auto outside = [](const std::vector<uint64_t> &ids, const std::vector<uint64_t> &dropped) {
		return std::any_of(ids.begin(), ids.end(), [&dropped](uint64_t id) {
			return std::find(dropped.begin(), dropped.end(), id) == dropped.end();
		});
	};
	if (begun && !(t.committed && !t.drops && outside(t.rowsets, t.dropped) && outside(freed_first, t.dropped_units))) {
		// Held whole and no TRUNCATE: with evidence, its verdict kept, so another log's part of it (a data backup's
		// tail over this log) cannot make it one (second review of #823).
		if (t.drops || !t.rowsets.empty() || !t.units.empty() || !t.undone.empty() || !t.dropped.empty() ||
			!t.dropped_units.empty()) {
			out_.refused.push_back(transaction);
			bytes_ += sizeof(uint64_t);
		}
		return;
	}
	bytes_ += 96 + (t.rowsets.size() + t.units.size() + t.undone.size() + t.dropped.size() + t.dropped_units.size() +
					t.allocated.size()) *
					   sizeof(uint64_t);
	out_.transactions[transaction] = std::move(t);
}

BackupTruncates TruncateScanner::Finish() {
	// Still open at LastLSN: kept with their evidence, a later log ends them -- and with none, those this log began
	// (second review of #823: a TRUNCATE in a transaction begun before a backup's end, committed in a later log, was
	// refused for want of its BEGIN). Bounded by the transactions open at LastLSN.
	for (auto &e : evidence_) {
		auto &t = e.second.evidence;
		auto began = begun_.find(e.first);
		t.begun = began != begun_.end();
		if (t.begun) {
			t.begin = began->second;
		}
		out_.transactions[e.first] = std::move(t);
	}
	for (const auto &b : begun_) {
		if (!out_.transactions.count(b.first)) {
			auto &t = out_.transactions[b.first];
			t.begun = true;
			t.begin = b.second;
		}
	}
	evidence_.clear();
	begun_.clear();
	// The records read: from FirstLSN, or the first record read when that is lower or FirstLSN is not known (zero:
	// no gap is assumed before a record not read; review of #823); to LastLSN.
	out_.first = first_;
	if (read_ && (first_.IsZero() || Before(first_read_, first_))) {
		out_.first = first_read_;
	}
	out_.last = last_;
	bytes_ = out_.MemoryBytes();
	return std::move(out_);
}

LoggedTruncates LoggedTruncates::Merge(const std::vector<const BackupTruncates *> &logs, const Lsn &after,
									   const Lsn &upto) {
	struct Joined {
		std::vector<uint64_t> rowsets, units, dropped, dropped_units;
		std::unordered_map<uint64_t, bool> allocated_first;	 // a unit's first word over the parts: an allocation
		bool drops = false;
		bool begun = false;
		bool committed = false;
		Lsn begin;
		Lsn end;
	};
	// The ranges the logs' records cover, put together where they meet or overlap (zero: no bound).
	struct Range {
		Lsn first, last;
	};
	std::vector<Range> ranges;
	std::unordered_set<uint64_t> refused;
	for (const auto *log : logs) {
		Range r;
		r.first = log->first;
		r.last = log->last;
		ranges.push_back(r);
		refused.insert(log->refused.begin(), log->refused.end());
	}
	std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) {
		if (a.first.IsZero() || b.first.IsZero()) {
			return a.first.IsZero() && !b.first.IsZero();
		}
		return Before(a.first, b.first);
	});
	std::vector<Range> covered;
	for (const auto &r : ranges) {
		if (!covered.empty() && (covered.back().last.IsZero() || r.first.IsZero() || r.first <= covered.back().last)) {
			if (!covered.back().last.IsZero() && (r.last.IsZero() || Before(covered.back().last, r.last))) {
				covered.back().last = r.last;
			}
			continue;
		}
		covered.push_back(r);
	}
	// Whether the records from `begin` to `end` were all read.
	auto whole = [&covered](const Lsn &begin, const Lsn &end) {
		for (const auto &r : covered) {
			if ((r.first.IsZero() || r.first <= begin) && (r.last.IsZero() || Before(end, r.last))) {
				return true;
			}
		}
		return false;
	};
	std::unordered_map<uint64_t, Joined> joined;
	auto remove = [](std::vector<uint64_t> &ids, uint64_t id) {
		ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
	};
	for (const auto *log : logs) {
		for (const auto &t : log->transactions) {
			auto &j = joined[t.first];
			Union(j.rowsets, t.second.rowsets);
			Union(j.dropped, t.second.dropped);
			Union(j.dropped_units, t.second.dropped_units);
			// A unit's first word over every part, the earliest part's that speaks of it (spec 089 PR 1d): an
			// allocation there makes its frees none, in that part and the later ones.
			for (auto id : t.second.allocated) {
				j.allocated_first.emplace(id, true);
			}
			// A unit's last word: this log's, a later one than those before it.
			for (auto id : t.second.undone) {
				j.allocated_first.emplace(id, false);
				remove(j.units, id);
			}
			for (auto id : t.second.units) {
				if (!j.allocated_first.emplace(id, false).first->second &&
					std::find(j.units.begin(), j.units.end(), id) == j.units.end()) {
					j.units.push_back(id);
				}
			}
			j.drops = j.drops || t.second.drops;
			if (t.second.begun) {
				j.begun = true;
				j.begin = t.second.begin;
			}
			if (t.second.committed) {
				j.committed = true;
				j.end = t.second.end;
			}
		}
	}
	LoggedTruncates out;
	for (auto &j : joined) {
		const bool in_step = j.second.committed && (after.IsZero() || after <= j.second.end) &&
							 (upto.IsZero() || !(upto <= j.second.end));
		auto &rowsets = j.second.rowsets;
		for (auto id : j.second.dropped) {
			remove(rowsets, id);
		}
		for (auto id : j.second.dropped_units) {
			remove(j.second.units, id);
		}
		if (!in_step || !j.second.begun || j.second.drops || rowsets.empty() || j.second.units.empty() ||
			refused.count(j.first) || !whole(j.second.begin, j.second.end)) {
			continue;
		}
		Truncate t;
		t.rowsets = std::move(rowsets);
		t.units = std::move(j.second.units);
		out.truncates.push_back(std::move(t));
	}
	return out;
}

bool LoggedTruncates::Emptied(uint64_t rowset, const CatalogTable &table) const {
	for (const auto &t : truncates) {
		if (std::find(t.rowsets.begin(), t.rowsets.end(), rowset) == t.rowsets.end()) {
			continue;
		}
		for (const auto &u : table.units) {
			if (u.unit.owner_id == rowset && std::find(t.units.begin(), t.units.end(), u.unit.auid) != t.units.end()) {
				return true;
			}
		}
	}
	return false;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
