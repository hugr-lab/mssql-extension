//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_log_truncates.cpp
//
// Spec 089 PR 1c (review of #823): the TRUNCATEs a backup's log holds, and those of the logs between two states.
// DuckDB-free.
//===----------------------------------------------------------------------===//

#include "backup/backup_log_truncates.hpp"

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_fuzzy.hpp"

#include <algorithm>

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

uint16_t U16At(const uint8_t *p) {
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t U32At(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
		   (static_cast<uint32_t>(p[3]) << 24);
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
	size_t bytes = sizeof(*this);
	for (const auto &t : transactions) {
		bytes += 96 + (t.second.rowsets.size() + t.second.units.size() + t.second.undone.size()) * sizeof(uint64_t);
	}
	return bytes;
}

void TruncateScanner::AddId(std::vector<uint64_t> &ids, uint64_t id) {
	if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
		ids.push_back(id);
		bytes_ += sizeof(uint64_t);
	}
}

void TruncateScanner::Add(const LogRecord &r) {
	if (!last_.IsZero() && last_ <= r.lsn) {
		return;	 // not the backup's
	}
	if (r.transaction == 0) {
		return;	 // the system's own work, no transaction's
	}
	if (r.op == log_op::BEGIN_XACT) {
		if (begun_.insert(r.transaction).second) {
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
	// Extents freed of a unit: a SET_BITS in an IAM context clearing bits (IsTailRowChange's rule).
	const bool freed = r.op == log_op::SET_BITS && r.context == log_context::IAM && IsTailRowChange(r);
	// A rowset dropped (a REBUILD, a DROP, a MERGE): its catalog rows deleted.
	const bool drops = r.op == log_op::DELETE_ROWS && r.has_allocation_unit &&
					   (r.allocation_unit == SYSROWSETS_UNIT || r.allocation_unit == SYSALLOCUNITS_UNIT);
	// Extents set again in compensation (a ROLLBACK TO a savepoint after a TRUNCATE): its free undone.
	const bool regained = (r.flags & LogRecord::COMPENSATION) && IsTailIamSet(r);
	if (!altered && !freed && !drops && !regained) {
		return;
	}
	auto made = evidence_.emplace(r.transaction, BackupTruncates::Transaction());
	if (made.second) {
		bytes_ += 96;
	}
	auto &t = made.first->second;
	if (drops) {
		t.drops = true;
	} else if (regained) {
		AddId(t.undone, r.allocation_unit);
	} else if (altered) {
		AddId(t.rowsets, (static_cast<uint64_t>(U16At(r.bytes + 28)) << 48) |
							 (static_cast<uint64_t>(U32At(r.bytes + 24)) << 16) | U16At(r.bytes + 30));
	} else {
		AddId(t.units, r.allocation_unit);
	}
}

void TruncateScanner::End(uint64_t transaction, const LogRecord &r) {
	const bool begun = begun_.erase(transaction) > 0;
	if (begun) {
		bytes_ -= 32;
	}
	BackupTruncates::Transaction t;
	auto it = evidence_.find(transaction);
	if (it != evidence_.end()) {
		t = std::move(it->second);
		evidence_.erase(it);
		bytes_ -= 96 + (t.rowsets.size() + t.units.size() + t.undone.size()) * sizeof(uint64_t);
	}
	t.begun = begun;
	t.committed = r.op == log_op::COMMIT_XACT;
	t.end = r.lsn;
	// Begun here: a truncate only when it committed with both, dropping no rowset. Begun in an earlier log: its fate
	// (and what it holds here) for the evidence that log keeps -- whatever it holds here, as no log knows the other's
	// part.
	if (begun && !(t.committed && !t.drops && !t.rowsets.empty() && !t.units.empty())) {
		return;
	}
	bytes_ += 96 + (t.rowsets.size() + t.units.size() + t.undone.size()) * sizeof(uint64_t);
	out_.transactions[transaction] = std::move(t);
}

BackupTruncates TruncateScanner::Finish() {
	// Still open at LastLSN: kept with their evidence, a later log ends them.
	for (auto &e : evidence_) {
		e.second.begun = begun_.count(e.first) > 0;
		out_.transactions[e.first] = std::move(e.second);
	}
	evidence_.clear();
	begun_.clear();
	bytes_ = out_.MemoryBytes();
	return std::move(out_);
}

LoggedTruncates LoggedTruncates::Merge(const std::vector<const BackupTruncates *> &logs, const Lsn &after,
									   const Lsn &upto) {
	struct Joined {
		std::vector<uint64_t> rowsets, units, undone;
		bool drops = false;
		bool begun = false;
		bool committed = false;
		Lsn end;
	};
	std::unordered_map<uint64_t, Joined> joined;
	for (const auto *log : logs) {
		for (const auto &t : log->transactions) {
			auto &j = joined[t.first];
			Union(j.rowsets, t.second.rowsets);
			Union(j.units, t.second.units);
			Union(j.undone, t.second.undone);
			j.drops = j.drops || t.second.drops;
			j.begun = j.begun || t.second.begun;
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
		auto &units = j.second.units;
		for (auto id : j.second.undone) {
			units.erase(std::remove(units.begin(), units.end(), id), units.end());
		}
		if (!in_step || !j.second.begun || j.second.drops || j.second.rowsets.empty() || units.empty()) {
			continue;
		}
		Truncate t;
		t.rowsets = std::move(j.second.rowsets);
		t.units = std::move(units);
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
