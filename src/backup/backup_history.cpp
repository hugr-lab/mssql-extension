//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_history.cpp
//
// Spec 085 task 24b (PR 4c-2, DQ-48): a database's backups ordered into versions. Spec 090 D12 (C1): its log
// backups too, each from its base through the log backups between them.
//===----------------------------------------------------------------------===//

#include "backup/backup_history.hpp"

#include "backup/backup_bytes.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <set>
#include <tuple>

namespace duckdb {
namespace mssql {
namespace backup {

int CompareDates(const MtfDate &a, const MtfDate &b) {
	const auto ta = std::make_tuple(a.year, a.month, a.day, a.hour, a.minute, a.second);
	const auto tb = std::make_tuple(b.year, b.month, b.day, b.hour, b.minute, b.second);
	return ta < tb ? -1 : tb < ta ? 1 : 0;
}

using LsnKey = std::tuple<uint32_t, uint32_t, uint16_t>;

static LsnKey KeyOf(const Lsn &lsn) {
	return std::make_tuple(lsn.vlf, lsn.block, lsn.slot);
}

static bool LsnLess(const Lsn &a, const Lsn &b) {
	return KeyOf(a) < KeyOf(b);
}

//! The order of the states: by finish, then LastLSN -- a log backup's CheckpointLSN can equal its base's (E25
//! §1), and a full and the log backups after it finish within one second (test/data/backup/bulk_logged) --,
//! then checkpoint LSN.
static bool StateBefore(const BackupSetHeader &a, const BackupSetHeader &b) {
	const int by_date = CompareDates(a.backup_finish_date, b.backup_finish_date);
	if (by_date != 0) {
		return by_date < 0;
	}
	if (KeyOf(a.last_lsn) != KeyOf(b.last_lsn)) {
		return LsnLess(a.last_lsn, b.last_lsn);
	}
	return LsnLess(a.checkpoint_lsn, b.checkpoint_lsn);
}

const HistoryVersion *BackupHistory::Version(uint64_t number) const {
	if (number == 0 || number > versions.size()) {
		return nullptr;
	}
	return &versions[number - 1];
}

const HistoryVersion &BackupHistory::Latest() const {
	for (auto v = versions.rbegin(); v != versions.rend(); ++v) {
		if (Readable(*v)) {
			return *v;
		}
	}
	// BuildHistory refuses a history with no full backup, so a readable version is always there.
	return versions.back();
}

const HistoryVersion *BackupHistory::FinishedBy(const MtfDate &when) const {
	const HistoryVersion *found = nullptr;
	for (const auto &v : versions) {
		if (!Readable(v)) {
			continue;
		}
		// A backup whose finish is not recorded is finished by no time (review of #579).
		const auto &finish = Last(v).set.backup_finish_date;
		if (!finish.IsZero() && CompareDates(finish, when) <= 0) {
			found = &v;
		}
	}
	return found;
}

using SetGuid = std::array<uint8_t, 16>;

//! A backup set's families without the copies of a file (an archive keeps both): the same backup set
//! and family, read once; the copies named in `history.skipped`. `all` is sorted by family and path.
static std::vector<HistoryFamily> WithoutCopies(std::vector<HistoryFamily> &all, BackupHistory &history) {
	std::sort(all.begin(), all.end(), [](const HistoryFamily &a, const HistoryFamily &b) {
		return std::make_tuple(a.set.family_sequence_number, a.path, a.position) <
			   std::make_tuple(b.set.family_sequence_number, b.path, b.position);
	});
	std::vector<HistoryFamily> group;
	for (auto &f : all) {
		if (!group.empty() && group.back().set.family_sequence_number == f.set.family_sequence_number) {
			history.skipped.push_back(
				{f.Name(), "a copy of \"" + group.back().Name() + "\" (the same backup set and family)"});
			continue;
		}
		group.push_back(std::move(f));
	}
	return group;
}

//! Why a backup set's families (`group`, by sequence number) are no backup of the history, or "": a
//! stripe not all here, a backup without the primary data file.
static std::string WhyNoState(const std::vector<HistoryFamily> &group) {
	const auto &first = group.front();
	bool whole = first.set.family_count == group.size();
	for (size_t i = 0; whole && i < group.size(); i++) {
		whole = group[i].set.family_sequence_number == i + 1 &&
				group[i].set.media_set_guid.bytes == first.set.media_set_guid.bytes;
	}
	if (!whole) {
		return "a backup striped over " + std::to_string(first.set.family_count) + " files, " +
			   std::to_string(group.size()) + " of them among the files";
	}
	return first.set.NoCatalog();
}

//! One backup per backup set GUID, its families by sequence number, into `history.backups`; what is no
//! state of the history into `history.skipped`.
static void AddBackups(std::vector<HistoryFamily> &families, BackupHistory &history) {
	std::map<SetGuid, std::vector<HistoryFamily>> by_set;
	std::vector<SetGuid> order;	 // the sets in the order their first file came
	for (auto &f : families) {
		auto &group = by_set[f.set.backup_set_guid.bytes];
		if (group.empty()) {
			order.push_back(f.set.backup_set_guid.bytes);
		}
		group.push_back(std::move(f));
	}
	for (const auto &guid : order) {
		const std::vector<HistoryFamily> group = WithoutCopies(by_set[guid], history);
		const auto &first = group.front();
		const std::string why = WhyNoState(group);
		if (!why.empty()) {
			history.skipped.push_back({first.Name(), why});
			continue;
		}
		HistoryBackup backup;
		for (const auto &f : group) {
			backup.paths.push_back(f.path);
			backup.position = f.position;
			backup.sizes.push_back(f.size);
			backup.version_tags.push_back(f.version_tag);
		}
		backup.set = first.set;
		history.backups.push_back(std::move(backup));
	}
}

//! Whether `set` is a backup of the database of `family` and `name`: of its family, or of its name (the
//! database recreated under it: another family GUID, one history broken there). A zero GUID tells nothing.
static bool OfDatabase(const BackupSetHeader &set, const Guid &family, const std::string &name) {
	return family.IsZero() || set.family_guid.IsZero() || set.family_guid.bytes == family.bytes ||
		   set.database_name == name;
}

//! One database: the previous history's on a refresh, whatever the files hold now (an attached history never
//! changes database: with no backup of it left, it has no state, and the refresh is refused); else the newest full
//! backup's. A backup of another is left out, named -- a folder the backups of several databases share is read for
//! one.
static void KeepOneDatabase(BackupHistory &history, const BackupHistory *previous) {
	if (previous) {
		history.family_guid = previous->family_guid;
		history.database_name = previous->database_name;
	} else {
		const HistoryBackup *newest = nullptr;
		for (const auto &b : history.backups) {
			if (b.set.kind == BackupKind::Full && (!newest || StateBefore(newest->set, b.set))) {
				newest = &b;
			}
		}
		if (!newest) {
			return;	 // no full: BuildHistory refuses it
		}
		history.family_guid = newest->set.family_guid;
		history.database_name = newest->set.database_name;
	}
	std::vector<HistoryBackup> kept;
	for (auto &b : history.backups) {
		if (OfDatabase(b.set, history.family_guid, history.database_name)) {
			kept.push_back(std::move(b));
			continue;
		}
		history.skipped.push_back({b.Name(), "a backup of another database (" + b.set.database_name +
												 "): the history is " + history.database_name + "'s"});
	}
	history.backups = std::move(kept);
}

//! Spec 101 E11: a backup that leaves data files out is a state only before the first full backup of the database: past
//! it the history's states are whole ones. (A partial backup that carries every file is no such full: a filegroup may
//! be made read-only and left out of the next.) By the states' order, so a full that comes later takes no version away.
static void LeavePartialsOut(BackupHistory &history) {
	const HistoryBackup *first = nullptr;
	for (const auto &b : history.backups) {
		const bool parts = b.set.type_letter == 'P' || b.set.type_letter == 'F';
		if (b.set.kind == BackupKind::Full && !parts && b.set.NotWholeDatabase().empty() &&
			(!first || StateBefore(b.set, first->set))) {
			first = &b;
		}
	}
	if (!first) {
		return;
	}
	const BackupSetHeader whole = first->set;
	std::vector<HistoryBackup> kept;
	for (auto &b : history.backups) {
		const std::string why = b.set.kind == BackupKind::Log ? "" : b.set.NotWholeDatabase();
		if (why.empty() || StateBefore(b.set, whole)) {
			kept.push_back(std::move(b));
		} else {
			history.skipped.push_back({b.Name(), why});
		}
	}
	history.backups = std::move(kept);
}

//! Each full is a state; a differential is one over its base, when the base is among the files.
static void AddVersions(BackupHistory &history) {
	std::map<SetGuid, size_t> fulls;
	for (size_t i = 0; i < history.backups.size(); i++) {
		if (history.backups[i].set.kind == BackupKind::Full) {
			fulls[history.backups[i].set.backup_set_guid.bytes] = i;
			HistoryVersion v;
			v.full = i;
			history.versions.push_back(v);
		}
	}
	for (size_t i = 0; i < history.backups.size(); i++) {
		const auto &set = history.backups[i].set;
		if (set.kind != BackupKind::Differential) {
			continue;
		}
		auto base = fulls.find(set.differential_base_guid.bytes);
		if (base == fulls.end()) {
			history.skipped.push_back({history.backups[i].Name(), "a differential whose full backup (backup set " +
																	  set.differential_base_guid.ToString() +
																	  ") is not among the files"});
			continue;
		}
		HistoryVersion v;
		v.full = base->second;
		v.diff = i;
		history.versions.push_back(v);
	}
}

//! Spec 090 D12: each log backup a version when a base reaches it. Its base is the full or differential state
//! with the highest LastLSN at or before its own, of its recovery fork and family; its path runs back from it by
//! continuity -- the regular log backup that ends where the step after it begins -- until one begins at or
//! before the base's LastLSN. A nearer base reaches whatever a farther one does, so a hole between the nearest
//! and it leaves it out. A copy-only log backup is a version of its own and on no other's path; one across a
//! recovery fork point (a restore) is left out until a path across a restore is measured (spec 090 C4).
static void AddLogVersions(BackupHistory &history) {
	using ForkLsn = std::pair<SetGuid, LsnKey>;
	// The steps: regular log backups by fork and LastLSN. One that holds no record (FirstLSN not below its
	// LastLSN) is none: a walk through it would not move.
	std::map<ForkLsn, size_t> ending;
	for (size_t i = 0; i < history.backups.size(); i++) {
		const auto &set = history.backups[i].set;
		if (set.kind == BackupKind::Log && !set.is_copy_only && !set.HasForkPoint() &&
			LsnLess(set.first_lsn, set.last_lsn)) {
			ending.emplace(ForkLsn(set.recovery_fork_id.bytes, KeyOf(set.last_lsn)), i);
		}
	}
	const size_t states = history.versions.size();	// the full and differential states
	for (size_t i = 0; i < history.backups.size(); i++) {
		const auto &set = history.backups[i].set;
		const std::string path = history.backups[i].Name();
		if (set.kind != BackupKind::Log) {
			continue;
		}
		if (set.HasForkPoint()) {
			history.skipped.push_back({path, "a log backup across the recovery fork point at LSN " +
												 set.fork_point_lsn.ToDecimal() +
												 " (a restore): a state across a restore is not read yet"});
			continue;
		}
		size_t base = HistoryVersion::NONE;
		for (size_t v = 0; v < states; v++) {
			const auto &b = history.Last(history.versions[v]).set;
			const bool same_family =
				b.family_guid.IsZero() || set.family_guid.IsZero() || b.family_guid.bytes == set.family_guid.bytes;
			if (!same_family || b.recovery_fork_id.bytes != set.recovery_fork_id.bytes ||
				LsnLess(set.last_lsn, b.last_lsn)) {
				continue;
			}
			if (base == HistoryVersion::NONE ||
				LsnLess(history.Last(history.versions[base]).set.last_lsn, b.last_lsn)) {
				base = v;
			}
		}
		if (base == HistoryVersion::NONE) {
			history.skipped.push_back({path,
									   "a log backup no full or differential backup among the files reaches: "
									   "none of its recovery fork ends at or before its LastLSN " +
										   set.last_lsn.ToDecimal()});
			continue;
		}
		const Lsn from = history.Last(history.versions[base]).set.last_lsn;
		std::deque<size_t> steps{i};
		bool hole = false;
		while (LsnLess(from, history.backups[steps.front()].set.first_lsn)) {
			const Lsn &begins = history.backups[steps.front()].set.first_lsn;
			auto previous = ending.find(ForkLsn(set.recovery_fork_id.bytes, KeyOf(begins)));
			if (previous == ending.end()) {
				history.skipped.push_back(
					{path, "a log backup past a hole: no log backup among the files ends at LSN " + begins.ToDecimal() +
							   ", where \"" + history.backups[steps.front()].Name() +
							   "\" begins, and no full or differential backup lies between them"});
				hole = true;
				break;
			}
			steps.push_front(previous->second);
		}
		if (hole) {
			continue;
		}
		HistoryVersion v;
		v.full = history.versions[base].full;
		v.diff = history.versions[base].diff;
		v.logs.assign(steps.begin(), steps.end());
		history.versions.push_back(std::move(v));
	}
}

//! The versions in the order of the states (StateBefore), numbered from 1, each marked where the history
//! breaks before it (another recovery fork or database family). A log version that ends where a full or
//! differential does stays after it (the data states are added first).
static void OrderVersions(BackupHistory &history) {
	std::stable_sort(history.versions.begin(), history.versions.end(),
					 [&](const HistoryVersion &a, const HistoryVersion &b) {
						 return StateBefore(history.Last(a).set, history.Last(b).set);
					 });
	for (size_t i = 0; i < history.versions.size(); i++) {
		auto &v = history.versions[i];
		v.number = i + 1;
		if (i > 0) {
			const auto &previous = history.Last(history.versions[i - 1]).set;
			const auto &now = history.Last(v).set;
			v.history_break = previous.recovery_fork_id.bytes != now.recovery_fork_id.bytes ||
							  previous.family_guid.bytes != now.family_guid.bytes;
		}
	}
}

BackupHistory BuildHistory(std::vector<HistoryFamily> families, const BackupHistory *previous) {
	BackupHistory history;
	history.families = families;
	const std::string first_path = families.empty() ? std::string() : families.front().path;
	AddBackups(families, history);
	KeepOneDatabase(history, previous);
	LeavePartialsOut(history);
	AddVersions(history);
	if (history.versions.empty()) {
		// The database named when the history has one and backups of another were left out (a refresh).
		const bool others = std::any_of(history.skipped.begin(), history.skipped.end(), [](const HistorySkipped &s) {
			return s.reason.find("a backup of another database") == 0;
		});
		throw NoStateError("backup files from \"" + first_path + "\": no full backup" +
						   (others && !history.database_name.empty() ? " of " + history.database_name : "") +
						   " among them, so no state of the database to read");
	}
	AddLogVersions(history);
	OrderVersions(history);
	return history;
}

//! `d` in seconds, days counted from the civil calendar.
static int64_t Seconds(const MtfDate &d) {
	const int64_t y = d.month <= 2 ? d.year - 1 : d.year;
	const int64_t days = y * 365 + y / 4 - y / 100 + y / 400 + (153 * ((d.month + 9) % 12) + 2) / 5 + d.day;
	return ((days * 24 + d.hour) * 60 + d.minute) * 60 + d.second;
}

//! Whether log backup `set` can hold a record of a time of second `when` or later. Its finish is past its records'
//! times, but a clock set back while it was open (the end of daylight saving time) leaves records up to an hour past
//! it.
static bool MayReach(const BackupSetHeader &set, const MtfDate &when) {
	return set.backup_finish_date.IsZero() || Seconds(set.backup_finish_date) + 3600 >= Seconds(when);
}

static bool SameChain(const BackupSetHeader &a, const BackupSetHeader &b) {
	return a.recovery_fork_id.bytes == b.recovery_fork_id.bytes &&
		   (a.family_guid.IsZero() || b.family_guid.IsZero() || a.family_guid.bytes == b.family_guid.bytes);
}

//! The log backup that continues a path of `chain` ending at `from`: the regular one, else the copy-only one that ends
//! last. `first`: the path has no log backup yet, so it need only hold `from`.
static size_t NextLog(const BackupHistory &history, const BackupSetHeader &chain, const Lsn &from, bool first) {
	size_t next = HistoryVersion::NONE;
	for (size_t i = 0; i < history.backups.size(); i++) {
		const auto &set = history.backups[i].set;
		if (set.kind != BackupKind::Log || set.HasForkPoint() || !SameChain(chain, set) ||
			!LsnLess(from, set.last_lsn) || LsnLess(from, set.first_lsn) || (!first && LsnLess(set.first_lsn, from))) {
			continue;
		}
		if (next != HistoryVersion::NONE) {
			const auto &kept = history.backups[next].set;
			if (!kept.is_copy_only || (set.is_copy_only && !LsnLess(kept.last_lsn, set.last_lsn))) {
				continue;
			}
		}
		next = i;
	}
	return next;
}

static const HistoryVersion *VersionOfLog(const BackupHistory &history, size_t log) {
	for (const auto &v : history.versions) {
		if (v.IsLog() && v.logs.back() == log) {
			return &v;
		}
	}
	return nullptr;
}

HistoryPoint PointAt(const BackupHistory &history, const MtfDate &when, const FindStop &find) {
	HistoryPoint point;
	const HistoryVersion &by = *history.FinishedBy(when);
	point.state = by;
	const auto &chain = history.Last(by).set;
	// The bases: the latest finished before the time's second, whose log up to its end is before the time; then, a
	// finish having no fraction, those finished in that second, the earliest first -- a later one may hold what
	// followed the time, and is asked only where no log backup leads to the stop from the ones before it.
	const HistoryVersion *before = nullptr;
	std::vector<const HistoryVersion *> bases;
	auto last = [&](const HistoryVersion *v) { return history.Last(*v).set.last_lsn; };
	for (const auto &v : history.versions) {
		const auto &set = history.Last(v).set;
		if (v.IsLog() || !SameChain(chain, set) || set.backup_finish_date.IsZero()) {
			continue;
		}
		const int order = CompareDates(set.backup_finish_date, when);
		if (order == 0) {
			bases.push_back(&v);
		} else if (order < 0 && (!before || LsnLess(last(before), set.last_lsn))) {
			before = &v;
		}
	}
	std::stable_sort(bases.begin(), bases.end(),
					 [&](const HistoryVersion *a, const HistoryVersion *b) { return LsnLess(last(a), last(b)); });
	if (before) {
		bases.insert(bases.begin(), before);
	}
	// Whether the log backups from `base` on lead to the state, into `point`.
	auto reach = [&](const HistoryVersion &base) {
		HistoryVersion path;
		path.full = base.full;
		path.diff = base.diff;
		path.number = by.number;
		Lsn from = history.Last(base).set.last_lsn;
		const HistoryVersion *reached = &base;
		for (;;) {
			const size_t log = NextLog(history, chain, from, path.logs.empty());
			const HistoryVersion *whole = log == HistoryVersion::NONE ? nullptr : VersionOfLog(history, log);
			if (!whole) {
				return false;
			}
			const auto &backup = history.backups[log];
			Lsn stop;
			// A base finished in the time's second may end past the time: its first log backup is asked from its start
			// on.
			const bool unsure = &base != before && path.logs.empty();
			if (MayReach(backup.set, when) && find(backup, unsure ? Lsn() : from, stop)) {
				if (!LsnLess(from, stop)) {
					point.state = *reached;
					if (LsnLess(stop, from)) {
						point.inexact =
							"that version ends after it, in the same second, and no earlier one leads to it";
					}
					return true;
				}
				if (!LsnLess(stop, backup.set.last_lsn)) {
					point.state = *whole;
					return true;
				}
				if (backup.set.has_bulk_logged_data) {
					throw FormatError("the log backup \"" + backup.Name() +
									  "\" holds bulk-logged changes, so no point in time inside it is read (as RESTORE "
									  "refuses a STOPAT in it): the nearest are version " +
									  std::to_string(reached->number) + " (finished at " +
									  history.Last(*reached).set.backup_finish_date.ToString() + ") and version " +
									  std::to_string(whole->number) + " (finished at " +
									  backup.set.backup_finish_date.ToString() + ")");
				}
				path.logs.push_back(log);
				path.stop = stop;
				point.state = std::move(path);
				return true;
			}
			path.logs.push_back(log);
			reached = whole;
			from = backup.set.last_lsn;
			if (CompareDates(backup.set.backup_finish_date, when) > 0) {
				point.state = *whole;  // nothing it holds is past the time, and it finished after it
				return true;
			}
			if (backup.set.is_copy_only) {
				return false;  // on no other's path
			}
		}
	};
	for (const auto *base : bases) {
		if (reach(*base)) {
			return point;
		}
	}
	const auto &end = history.Last(by).set.backup_finish_date;
	if (history.logs_readable && CompareDates(end, when) < 0) {
		point.inexact = "no log backup among the files holds what followed version " + std::to_string(by.number) +
						" (finished at " + end.ToString() + ") up to it";
	}
	point.open_ended = history.logs_readable && CompareDates(end, when) == 0;
	return point;
}

bool CarryPoint(const BackupHistory &before, const HistoryVersion &point, const BackupHistory &after,
				HistoryVersion &out) {
	auto carried = [&](size_t i, size_t &to) {
		const auto &b = before.backups[i];
		for (size_t k = 0; k < after.backups.size(); k++) {
			if (after.backups[k].set.backup_set_guid.bytes == b.set.backup_set_guid.bytes) {
				to = k;
				return true;
			}
		}
		return false;
	};
	out = HistoryVersion();
	out.stop = point.stop;
	if (!carried(point.full, out.full) || (point.IsDifferential() && !carried(point.diff, out.diff))) {
		return false;
	}
	for (const size_t log : point.logs) {
		size_t to = 0;
		if (!carried(log, to)) {
			return false;
		}
		out.logs.push_back(to);
	}
	// The version it was numbered by, wherever it is now; one gone leaves the point's own log backup's.
	const auto &by = before.Last(before.versions[point.number - 1]).set.backup_set_guid;
	const HistoryVersion *whole = VersionOfLog(after, out.logs.back());
	out.number = whole ? whole->number : after.versions.size();
	for (const auto &v : after.versions) {
		if (after.Last(v).set.backup_set_guid.bytes == by.bytes) {
			out.number = v.number;
		}
	}
	return true;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
