// The fuzzy summary's change per page and transaction, as backup_fuzzy kept it until 2026-12-08 (spec 090 D11):
// the reference ShowingOf is held to -- the same rules, judged over each change made whole, page by page. Test and
// fuzz code only: it holds every (unit, page, transaction) of a tail.

#pragma once

#include "backup/backup_fuzzy.hpp"

#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace fuzzy_reference {

//! By unit, by page: the finished transactions' changes and the open ones'.
struct Pairs {
	struct Unit {
		std::map<uint64_t, std::vector<FuzzySummary::Change>> finished;
		std::map<uint64_t, std::vector<FuzzySummary::Change>> open;
	};
	std::map<uint64_t, Unit> units;
};

inline bool Newer(const Lsn &a, const Lsn &b) {
	return !(a <= b);
}

inline void Widen(FuzzySummary::Change &c, const Lsn &lsn) {
	if (Newer(lsn, c.newest)) {
		c.newest = lsn;
	}
	if (Newer(c.oldest, lsn)) {
		c.oldest = lsn;
	}
}

//! The records' changes, in log order, as the summary made them: created by a row change (an IAM change when it
//! is extents freed), widened by its transaction's later ones on the page and by extents set again there; then
//! each one's fate and its page's (foreign, regained) from `summary`.
inline Pairs PairsOf(const std::vector<LogRecord> &records, const FuzzySummary &summary) {
	typedef std::tuple<uint64_t, uint64_t, uint64_t> Key;  // unit, page, transaction
	std::map<uint64_t, std::map<uint64_t, std::vector<FuzzySummary::Change>>> changes;
	std::map<Key, size_t> index;
	for (const auto &r : records) {
		if ((!summary.last.IsZero() && summary.last <= r.lsn) || r.transaction == 0) {
			continue;
		}
		const bool row = IsTailRowChange(r);
		if (!row && !IsTailIamSet(r)) {
			continue;
		}
		const uint64_t page = (static_cast<uint64_t>(r.file) << 32) | r.page;
		const Key key(r.allocation_unit, page, r.transaction);
		auto at = index.find(key);
		if (row) {
			auto &list = changes[r.allocation_unit][page];
			if (at != index.end()) {
				Widen(list[at->second], r.lsn);
			} else {
				FuzzySummary::Change c;
				c.transaction = r.transaction;
				c.oldest = c.newest = r.lsn;
				c.iam = r.op == log_op::SET_BITS;
				index.emplace(key, list.size());
				list.push_back(c);
			}
		} else if (at != index.end()) {
			auto &c = changes[r.allocation_unit][page][at->second];
			Widen(c, r.lsn);
			c.regained = true;
		}
	}
	const auto state = [&](uint64_t transaction) {
		auto it = summary.transactions.find(transaction);
		return it == summary.transactions.end() ? FuzzySummary::State::NoBegin : it->second.state;
	};
	Pairs out;
	for (auto &unit : changes) {
		std::set<uint64_t> committed_rows;
		for (const auto &page : unit.second) {
			for (const auto &c : page.second) {
				const auto s = state(c.transaction);
				if (!c.iam && s != FuzzySummary::State::Open && s != FuzzySummary::State::RolledBack) {
					committed_rows.insert(c.transaction);
				}
			}
		}
		auto &into = out.units[unit.first];
		for (auto &page : unit.second) {
			const bool formatted = summary.formatted.count(page.first) != 0;
			for (auto c : page.second) {
				const bool others = committed_rows.size() > (committed_rows.count(c.transaction) ? 1u : 0u);
				c.foreign_page = !formatted || others;
				c.regained = c.regained && c.foreign_page;
				const auto s = state(c.transaction);
				if (s == FuzzySummary::State::Open) {
					into.open[page.first].push_back(c);
				} else {
					c.rolled_back = s == FuzzySummary::State::RolledBack;
					into.finished[page.first].push_back(c);
				}
			}
		}
	}
	return out;
}

//! ChangeShows over every change, its page's copy looked up once: dirty, stale and touched by unit.
inline std::unordered_map<uint64_t, UnitShowing> ShowingOfPairs(const Pairs &pairs, const FuzzySummary &summary,
																const CopyLookup &copies) {
	std::unordered_map<uint64_t, UnitShowing> out;
	for (const auto &unit : pairs.units) {
		auto &shows = out[unit.first];
		for (int open = 0; open < 2; open++) {
			for (const auto &page : open ? unit.second.open : unit.second.finished) {
				Lsn lsn;
				const PageState s = copies(page.first, lsn);
				for (const auto &c : page.second) {
					shows.touched.insert(c.transaction);
					if (ChangeShows(open != 0, c, s, lsn, summary.checkpoint)) {
						(open ? shows.dirty : shows.stale).insert(c.transaction);
					}
				}
			}
		}
	}
	return out;
}

//! Where two answers differ (empty when they do not): a unit's dirty, stale or (when `touched`) touched sets.
inline std::string ShowingDiffers(const std::unordered_map<uint64_t, UnitShowing> &a,
								  const std::unordered_map<uint64_t, UnitShowing> &b, bool touched) {
	std::set<uint64_t> units;
	for (const auto &u : a) {
		units.insert(u.first);
	}
	for (const auto &u : b) {
		units.insert(u.first);
	}
	const UnitShowing none;
	for (uint64_t u : units) {
		auto x = a.find(u), y = b.find(u);
		const UnitShowing &p = x == a.end() ? none : x->second;
		const UnitShowing &q = y == b.end() ? none : y->second;
		if (p.dirty != q.dirty) {
			return "unit " + std::to_string(u) + ": dirty " + std::to_string(p.dirty.size()) + " vs " +
				   std::to_string(q.dirty.size());
		}
		if (p.stale != q.stale) {
			return "unit " + std::to_string(u) + ": stale " + std::to_string(p.stale.size()) + " vs " +
				   std::to_string(q.stale.size());
		}
		if (touched && p.touched != q.touched) {
			return "unit " + std::to_string(u) + ": touched " + std::to_string(p.touched.size()) + " vs " +
				   std::to_string(q.touched.size());
		}
	}
	return std::string();
}

//! A transaction's row operations and whether it changed a page after CheckpointLSN, as the summary said until the
//! review of #748: a row change after it, or extents set after it on a page where the same transaction changed rows
//! before. The summary counts the same row operations and says after_checkpoint wherever this does: its rule (any
//! row change of the transaction before such a set) is wider, never narrower.
struct TransactionFacts {
	uint32_t row_operations = 0;
	bool after_checkpoint = false;
};

inline std::map<uint64_t, TransactionFacts> TransactionsOf(const std::vector<LogRecord> &records,
														   const FuzzySummary &summary) {
	std::map<uint64_t, TransactionFacts> out;
	std::set<std::tuple<uint64_t, uint64_t, uint64_t>> changed;	 // unit, page, transaction
	for (const auto &r : records) {
		if ((!summary.last.IsZero() && summary.last <= r.lsn) || r.transaction == 0) {
			continue;
		}
		const uint64_t page = (static_cast<uint64_t>(r.file) << 32) | r.page;
		const auto key = std::make_tuple(r.allocation_unit, page, r.transaction);
		if (IsTailRowChange(r)) {
			auto &t = out[r.transaction];
			t.row_operations++;
			t.after_checkpoint = t.after_checkpoint || Newer(r.lsn, summary.checkpoint);
			changed.insert(key);
		} else if (IsTailIamSet(r) && changed.count(key)) {
			auto &t = out[r.transaction];
			t.after_checkpoint = t.after_checkpoint || Newer(r.lsn, summary.checkpoint);
		}
	}
	return out;
}

}  // namespace fuzzy_reference
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
