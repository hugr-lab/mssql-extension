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
	//! The row changes of open and rolled-back transactions off the IAM pages, for matching each with its undo.
	struct Row {
		uint64_t unit, page, transaction;
		Lsn lsn, previous;
		bool compensation, image;
	};
	std::vector<Row> rows;
};

//! (transaction, unit): the units a ShrinkD deletes an emptied index page's key of, from the records themselves.
typedef std::set<std::pair<uint64_t, uint64_t>> UnlinkedUnits;

inline UnlinkedUnits UnlinkedOf(const std::vector<LogRecord> &records, const FuzzySummary &summary) {
	UnlinkedUnits out;
	for (const auto &r : records) {
		auto t = summary.transactions.find(r.transaction);
		if (t == summary.transactions.end() || t->second.name != "ShrinkD" || t->second.begin.IsZero() ||
			(!summary.last.IsZero() && summary.last <= r.lsn) || !(t->second.begin <= r.lsn) ||
			(!t->second.end.IsZero() && t->second.end <= r.lsn)) {
			continue;
		}
		if (r.op == log_op::DELETE_ROWS && r.context == log_context::INDEX_INTERIOR && r.has_allocation_unit &&
			!(r.flags & LogRecord::COMPENSATION)) {
			out.insert(std::make_pair(r.transaction, r.allocation_unit));
		}
	}
	return out;
}

//! Extents freed with an emptied index page: no change of rows.
inline bool Unlinked(const UnlinkedUnits &unlinked, const LogRecord &r) {
	return r.op == log_op::SET_BITS && unlinked.count(std::make_pair(r.transaction, r.allocation_unit)) != 0;
}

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
	Pairs out;
	const UnlinkedUnits unlinked = UnlinkedOf(records, summary);
	for (const auto &r : records) {
		if ((!summary.last.IsZero() && summary.last <= r.lsn) || r.transaction == 0) {
			continue;
		}
		const bool row = IsTailRowChange(r);
		if (row && Unlinked(unlinked, r)) {
			continue;
		}
		if (row && !summary.IsIamPage(r.allocation_unit, (static_cast<uint64_t>(r.file) << 32) | r.page)) {
			out.rows.push_back({r.allocation_unit, (static_cast<uint64_t>(r.file) << 32) | r.page, r.transaction, r.lsn,
								r.previous, (r.flags & LogRecord::COMPENSATION) != 0, r.op == log_op::FORMAT_PAGE});
		}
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

//! Whether a transaction's row changes are matched with their undos (backup_fuzzy's PairedInto), not judged by page:
//! an open one's, and a finished rollback's that logged compensations.
inline bool Matched(const FuzzySummary &summary, uint64_t transaction) {
	auto t = summary.transactions.find(transaction);
	return t != summary.transactions.end() && (t->second.state == FuzzySummary::State::Open ||
											   (t->second.state == FuzzySummary::State::RolledBack &&
												t->second.compensated && !summary.aborted.Undone().Names(transaction)));
}

//! The matched ones: every change listed by the record before it, every compensation by its undo-next record, those
//! the copies hold (an open transaction's) or lack (a rollback's); the two lists differ, the transaction shows.
inline void ShowMatched(const Pairs &pairs, const FuzzySummary &summary, const CopyLookup &copies,
						std::unordered_map<uint64_t, UnitShowing> &out) {
	typedef std::multiset<std::tuple<uint32_t, uint32_t, uint32_t>> Records;
	std::map<std::pair<uint64_t, uint64_t>, std::pair<Records, Records>> lists;
	std::set<std::tuple<uint64_t, uint64_t, uint64_t>> images;
	std::map<std::tuple<uint64_t, uint64_t, uint64_t>, int> sides;
	for (const auto &r : pairs.rows) {
		if (!Matched(summary, r.transaction)) {
			continue;
		}
		const bool open = summary.transactions.at(r.transaction).state == FuzzySummary::State::Open;
		Lsn copy;
		const PageState s = copies(r.page, copy);
		const auto place = std::make_tuple(r.unit, r.page, r.transaction);
		if (open && s == PageState::Pending) {
			out[r.unit].dirty.insert(r.transaction);
			continue;
		}
		if (!open && s == PageState::Present) {
			sides[place] |= Newer(r.lsn, copy) ? 2 : 1;
			if (r.image) {
				images.insert(place);
			}
		}
		if (!open && r.image) {
			continue;
		}
		const bool counts = open ? s == PageState::Present && !Newer(r.lsn, copy)
								 : Newer(r.lsn, s == PageState::Present ? copy : summary.checkpoint);
		if (counts) {
			auto &list = lists[std::make_pair(r.unit, r.transaction)];
			(r.compensation ? list.second : list.first)
				.insert(std::make_tuple(r.previous.vlf, r.previous.block, static_cast<uint32_t>(r.previous.slot)));
		}
	}
	for (const auto &l : lists) {
		if (l.second.first != l.second.second) {
			const bool open = summary.transactions.at(l.first.second).state == FuzzySummary::State::Open;
			(open ? out[l.first.first].dirty : out[l.first.first].stale).insert(l.first.second);
		}
	}
	for (const auto &p : images) {
		// The page's own records on both sides, or its extent freed after the copy of an IAM page it is held under.
		bool freed = false;
		if (sides[p] & 1) {
			auto unit = pairs.units.find(std::get<0>(p));
			for (const auto &page : unit->second.finished) {
				for (const auto &c : page.second) {
					Lsn copy;
					freed = freed || (c.iam && c.transaction == std::get<2>(p) &&
									  copies(page.first, copy) == PageState::Present && Newer(c.newest, copy));
				}
			}
		}
		if (sides[p] == 3 || freed) {
			out[std::get<0>(p)].stale.insert(std::get<2>(p));
		}
	}
}

//! ChangeShows over every change but the matched ones' (ShowMatched), its page's copy looked up once: dirty, stale and
//! touched by unit.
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
					if (Matched(summary, c.transaction) && !summary.IsIamPage(unit.first, page.first)) {
						continue;
					}
					if (ChangeShows(open != 0, c, s, lsn, summary.checkpoint)) {
						(open ? shows.dirty : shows.stale).insert(c.transaction);
					}
				}
			}
		}
	}
	ShowMatched(pairs, summary, copies, out);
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
	const UnlinkedUnits unlinked = UnlinkedOf(records, summary);
	for (const auto &r : records) {
		if ((!summary.last.IsZero() && summary.last <= r.lsn) || r.transaction == 0) {
			continue;
		}
		const uint64_t page = (static_cast<uint64_t>(r.file) << 32) | r.page;
		const auto key = std::make_tuple(r.allocation_unit, page, r.transaction);
		if (IsTailRowChange(r) && Unlinked(unlinked, r)) {
			continue;
		}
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
