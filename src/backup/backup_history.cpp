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
//! stripe not all here.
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
	return std::string();
}

//! One backup per backup set GUID, its families by sequence number, into `history.backups`; what is no
//! state of the history into `history.skipped` -- but one without the primary data file, no state either, into `aside`:
//! it may supply its files to one (spec 101 E12).
static void AddBackups(std::vector<HistoryFamily> &families, BackupHistory &history,
					   std::vector<HistoryBackup> &aside) {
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
		(first.set.NoCatalog().empty() ? history.backups : aside).push_back(std::move(backup));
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
static void KeepOneDatabase(BackupHistory &history, std::vector<HistoryBackup> &aside, const BackupHistory *previous) {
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
	for (auto *backups : {&history.backups, &aside}) {
		std::vector<HistoryBackup> kept;
		for (auto &b : *backups) {
			if (OfDatabase(b.set, history.family_guid, history.database_name)) {
				kept.push_back(std::move(b));
				continue;
			}
			history.skipped.push_back({b.Name(), "a backup of another database (" + b.set.database_name +
													 "): the history is " + history.database_name + "'s"});
		}
		*backups = std::move(kept);
	}
}

static bool SameChain(const BackupSetHeader &a, const BackupSetHeader &b) {
	return a.recovery_fork_id.bytes == b.recovery_fork_id.bytes &&
		   (a.family_guid.IsZero() || b.family_guid.IsZero() || a.family_guid.bytes == b.family_guid.bytes);
}

//! Spec 101 E12: what the backups of a history give each other: by a backup's set GUID, the files it leaves out that
//! others supply, and whether they are all of them.
class PartsFinder {
public:
	//! `backups` and `aside`, those of the history's database.
	PartsFinder(const std::vector<HistoryBackup> &backups, const std::vector<HistoryBackup> &aside) {
		for (const auto *list : {&backups, &aside}) {
			for (const auto &b : *list) {
				if (!b.set.fork_point_lsn.IsZero() && !b.set.parent_fork_id.IsZero()) {
					forks_[b.set.recovery_fork_id.bytes] = Fork{b.set.parent_fork_id.bytes, b.set.fork_point_lsn};
				}
			}
		}
		std::map<SetGuid, std::shared_ptr<const HistoryBackup>> by_set;
		std::vector<std::shared_ptr<const HistoryBackup>> all;
		for (const auto *list : {&backups, &aside}) {
			for (const auto &b : *list) {
				if (b.set.kind != BackupKind::Log) {
					all.push_back(std::make_shared<const HistoryBackup>(b));
					by_set[b.set.backup_set_guid.bytes] = all.back();
				}
			}
		}
		for (const auto &b : all) {
			Supplier s;
			s.full = b;
			if (b->set.kind == BackupKind::Differential) {
				auto base = by_set.find(b->set.differential_base_guid.bytes);
				if (base == by_set.end() || base->second->set.kind != BackupKind::Full) {
					continue;
				}
				s.full = base->second;
				s.diff = b;
			}
			suppliers_.push_back(std::move(s));
		}
		// A full before a differential, whose pages lie in two backups; then the earliest. The pages are equal in all.
		std::stable_sort(suppliers_.begin(), suppliers_.end(), [](const Supplier &a, const Supplier &b) {
			if (!a.diff != !b.diff) {
				return !a.diff;
			}
			return StateBefore(a.Last().set, b.Last().set);
		});
		for (size_t s = 0; s < suppliers_.size(); s++) {
			for (const auto &f : suppliers_[s].Last().set.files) {
				if (f.present && f.type == 'D' && !f.unique_id.IsZero()) {
					of_file_[f.unique_id.bytes].push_back(s);
				}
			}
		}
		// Newest last; of those that end together the first above, last.
		for (auto &f : of_file_) {
			std::stable_sort(f.second.begin(), f.second.end(), [this](size_t a, size_t b) {
				const Lsn &x = suppliers_[a].Last().set.last_lsn, &y = suppliers_[b].Last().set.last_lsn;
				return LsnLess(x, y) || (!LsnLess(y, x) && a > b);
			});
		}
	}

	//! Spec 101 E15: `parts` and, for each file `base` leaves out that none of them gives, the newest backup of it that
	//! ends by `end` -- a record of `log`'s fork -- among them, `brought`. The files left, `base`'s.
	std::vector<const DatabaseFile *> Bring(const BackupSetHeader &base, const BackupSetHeader &log, const Lsn &end,
											std::vector<HistoryPart> &parts) const {
		std::map<size_t, HistoryPart> found;  // by supplier
		std::vector<const DatabaseFile *> left;
		for (const DatabaseFile *file : base.AbsentDataFiles()) {
			if (std::any_of(parts.begin(), parts.end(), [&](const HistoryPart &p) {
					return std::find(p.files.begin(), p.files.end(), file->file_id) != p.files.end();
				})) {
				continue;
			}
			size_t best = suppliers_.size();
			const auto of = of_file_.find(file->unique_id.bytes);
			if (of != of_file_.end()) {
				auto it = std::upper_bound(of->second.begin(), of->second.end(), end, [this](const Lsn &at, size_t s) {
					return LsnLess(at, suppliers_[s].Last().set.last_lsn);
				});
				while (it != of->second.begin() && best == suppliers_.size()) {
					--it;
					if (SameChain(suppliers_[*it].Last().set, log) && suppliers_[*it].Has(*file, false)) {
						best = *it;
					}
				}
			}
			if (best == suppliers_.size()) {
				left.push_back(file);
				continue;
			}
			auto &part = found[best];
			part.full = suppliers_[best].full;
			part.diff = suppliers_[best].diff;
			part.brought = true;
			part.files.push_back(file->file_id);
		}
		for (auto &p : found) {
			std::sort(p.second.files.begin(), p.second.files.end());
			parts.push_back(std::move(p.second));
		}
		return left;
	}

	//! The parts `set` is read with; `whole`: they are every file it leaves out.
	std::vector<HistoryPart> Of(const BackupSetHeader &set, bool &whole) const {
		std::map<size_t, HistoryPart> parts;  // by supplier
		whole = true;
		if (set.kind != BackupKind::Log) {
			for (const DatabaseFile *file : set.AbsentDataFiles()) {
				size_t s = 0;
				while (s < suppliers_.size() && !(suppliers_[s].Has(*file, true) &&
												  SharePast(suppliers_[s].Last().set, set, file->read_only_lsn))) {
					s++;
				}
				if (s == suppliers_.size()) {
					whole = false;
					continue;
				}
				auto &part = parts[s];
				part.full = suppliers_[s].full;
				part.diff = suppliers_[s].diff;
				part.files.push_back(file->file_id);
			}
		}
		std::vector<HistoryPart> out;
		for (auto &p : parts) {
			std::sort(p.second.files.begin(), p.second.files.end());
			out.push_back(std::move(p.second));
		}
		return out;
	}

	//! Whether a file `set` leaves out is in a backup of another recovery fork alone, which does not supply it.
	bool OtherForkHas(const BackupSetHeader &set) const {
		const auto absent = set.AbsentDataFiles();
		return std::any_of(absent.begin(), absent.end(), [&](const DatabaseFile *file) {
			bool other = false;
			for (const auto &s : suppliers_) {
				if (s.Has(*file, true)) {
					if (SharePast(s.Last().set, set, file->read_only_lsn)) {
						return false;
					}
					other = true;
				}
			}
			return other;
		});
	}

private:
	struct Fork {
		SetGuid parent;
		Lsn point;
	};
	//! The recovery forks `set`'s database was on, or came from, at `lsn` and before: a fork's own LSNs begin past its
	//! fork point, before which it has its parent's. What is at the point itself is not measured: taken as the fork's
	//! own, so that a file made read-only there is supplied by no other fork.
	std::set<SetGuid> ForksAt(const BackupSetHeader &set, const Lsn &lsn) const {
		std::set<SetGuid> forks;
		SetGuid at = set.recovery_fork_id.bytes;
		while (forks.insert(at).second) {
			auto fork = forks_.find(at);
			if (fork == forks_.end() || !LsnLess(lsn, fork->second.point)) {
				break;
			}
			at = fork->second.parent;
		}
		return forks;
	}
	//! Whether the two are of one database up to `lsn`. A restore starts a recovery fork that goes on with the LSNs of
	//! the one it left, so what was done on both forks, each its own way, can have the same LSNs (measured on 2017 and
	//! 2022: a script run again after the restore had every one of them).
	bool SharePast(const BackupSetHeader &a, const BackupSetHeader &b, const Lsn &lsn) const {
		const auto of_a = ForksAt(a, lsn), of_b = ForksAt(b, lsn);
		return std::any_of(of_a.begin(), of_a.end(), [&](const SetGuid &fork) { return of_b.count(fork) != 0; });
	}
	std::map<SetGuid, Fork> forks_;	 // those a restore started, as the backups taken on them name them

	struct Supplier {
		std::shared_ptr<const HistoryBackup> full;
		std::shared_ptr<const HistoryBackup> diff;

		const HistoryBackup &Last() const {
			return diff ? *diff : *full;
		}
		//! Whether it carries `file` -- `read_only`: as it is in every backup taken since its filegroup was made so.
		bool Has(const DatabaseFile &file, bool read_only) const {
			if ((read_only && file.read_only_lsn.IsZero()) || file.unique_id.IsZero() ||
				!Carries(Last(), file, read_only)) {
				return false;
			}
			// A differential's file only over the backup its changes are since: a filegroup backup between the two, not
			// copy-only, is that one's base from then on, and the pages it holds are not in the differential. Nor when
			// another of its files has another base: such a set supplies none (spec 101 E13). One with no base was
			// added since and is carried whole, in a filegroup's differential too (measured on 2017 to 2025).
			return !diff || std::all_of(diff->set.files.begin(), diff->set.files.end(), [&](const DatabaseFile &f) {
				return f.type != 'D' || !f.present || f.marked_removed || f.differential_base_guid.IsZero() ||
					   (f.differential_base_guid.bytes == full->set.backup_set_guid.bytes &&
						(f.file_id != file.file_id || Carries(*full, file, false)));
			});
		}
		static bool Carries(const HistoryBackup &b, const DatabaseFile &file, bool read_only) {
			return std::any_of(b.set.files.begin(), b.set.files.end(), [&](const DatabaseFile &f) {
				return f.present && !f.marked_removed && f.type == file.type && f.file_id == file.file_id &&
					   f.unique_id.bytes == file.unique_id.bytes &&
					   (!read_only || KeyOf(f.read_only_lsn) == KeyOf(file.read_only_lsn));
			});
		}
	};
	std::vector<Supplier> suppliers_;
	std::map<SetGuid, std::vector<size_t>> of_file_;  // by a data file's unique id: those that carry it, by LastLSN
};

//! Spec 101 E11: a backup that leaves data files out is a state only before the first full backup of the database: past
//! it the history's states are whole ones. (A partial backup that carries every file is no such full: a filegroup may
//! be made read-only and left out of the next.) By the states' order, so a full that comes later takes no version away.
//! E12: one whose other files `finder` finds is a whole state, wherever it is. The others go to `aside`.
static void LeavePartialsOut(BackupHistory &history, const PartsFinder &finder, std::vector<HistoryBackup> &aside) {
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
		bool supplied = true;
		if (!b.set.NotWholeDatabase().empty() && !StateBefore(b.set, whole)) {
			finder.Of(b.set, supplied);
		}
		(supplied ? kept : aside).push_back(std::move(b));
	}
	history.backups = std::move(kept);
}

//! Spec 101 E13: the bases of a differential whose files have different ones into `v`: the primary data file's is its
//! full, each other a part of the files it is the base of. "" or why it is not read. A base that is no state of its own
//! (in `aside`) comes into `history.backups` when it is the full.
static std::string TakeFileBases(BackupHistory &history, const std::vector<HistoryBackup> &aside, HistoryVersion &v) {
	std::map<SetGuid, std::vector<const DatabaseFile *>> by_base;
	SetGuid primary{};
	const BackupSetHeader set = history.backups[v.diff].set;
	for (const auto &f : set.files) {
		if (f.type == 'L' || !f.present || f.marked_removed || f.differential_base_guid.IsZero()) {
			continue;  // with no base, a file added since the last of them: the differential carries it whole
		}
		by_base[f.differential_base_guid.bytes].push_back(&f);
		if (f.type == 'D' && f.file_id == 1) {
			primary = f.differential_base_guid.bytes;
		}
	}
	if (!by_base.count(primary)) {
		return "a differential whose files have different bases, and its primary data file none";
	}
	for (const auto &base : by_base) {
		std::shared_ptr<const HistoryBackup> found;
		size_t at = HistoryVersion::NONE;
		for (size_t i = 0; i < history.backups.size(); i++) {
			if (history.backups[i].set.backup_set_guid.bytes == base.first) {
				at = i;
			}
		}
		if (at != HistoryVersion::NONE) {
			found = std::make_shared<const HistoryBackup>(history.backups[at]);
		}
		for (size_t i = 0; i < aside.size() && !found; i++) {
			if (aside[i].set.backup_set_guid.bytes == base.first) {
				found = std::make_shared<const HistoryBackup>(aside[i]);
			}
		}
		if (!found || found->set.kind != BackupKind::Full) {
			return "a differential whose files have different bases: that of data file " +
				   base.second.front()->logical_name + " (backup set " +
				   base.second.front()->differential_base_guid.ToString() + ") is not among the files";
		}
		if (base.first == primary) {
			if (at == HistoryVersion::NONE) {
				at = history.backups.size();
				history.backups.push_back(*found);
			}
			v.full = at;
			continue;
		}
		HistoryPart part;
		part.full = std::move(found);
		for (const auto *f : base.second) {
			part.files.push_back(f->file_id);
		}
		std::sort(part.files.begin(), part.files.end());
		v.parts.push_back(std::move(part));
	}
	std::sort(v.parts.begin(), v.parts.end(),
			  [](const HistoryPart &a, const HistoryPart &b) { return a.files.front() < b.files.front(); });
	return std::string();
}

//! Each full is a state; a differential is one over its base, when the base is among the files.
static void AddVersions(BackupHistory &history, const PartsFinder &finder, const std::vector<HistoryBackup> &aside) {
	bool whole = false;
	std::map<SetGuid, size_t> fulls;
	for (size_t i = 0; i < history.backups.size(); i++) {
		if (history.backups[i].set.kind == BackupKind::Full) {
			fulls[history.backups[i].set.backup_set_guid.bytes] = i;
			HistoryVersion v;
			v.full = i;
			v.parts = finder.Of(history.backups[i].set, whole);
			history.versions.push_back(v);
		}
	}
	const size_t states = history.backups.size();  // TakeFileBases adds bases, no states of their own
	for (size_t i = 0; i < states; i++) {
		const BackupSetHeader set = history.backups[i].set;
		if (set.kind != BackupKind::Differential) {
			continue;
		}
		if (set.differential_base_guid.IsZero()) {
			HistoryVersion v;
			v.diff = i;
			v.parts = finder.Of(set, whole);
			const std::string why = TakeFileBases(history, aside, v);
			if (why.empty()) {
				history.versions.push_back(std::move(v));
			} else {
				history.skipped.push_back({history.backups[i].Name(), why});
			}
			continue;
		}
		auto base = fulls.find(set.differential_base_guid.bytes);
		if (base == fulls.end()) {
			const bool there = std::any_of(aside.begin(), aside.end(), [&](const HistoryBackup &b) {
				return b.set.backup_set_guid.bytes == set.differential_base_guid.bytes;
			});
			history.skipped.push_back(
				{history.backups[i].Name(), "a differential whose full backup (backup set " +
												set.differential_base_guid.ToString() + ") is " +
												(there ? "itself left out" : "not among the files")});
			continue;
		}
		HistoryVersion v;
		v.full = base->second;
		v.diff = i;
		v.parts = finder.Of(set, whole);
		history.versions.push_back(v);
	}
}

//! Spec 101 E12: the backups that are no version: named, unless a version reads files from them.
static void SkipUnused(BackupHistory &history, const PartsFinder &finder) {
	std::set<SetGuid> used;
	for (const auto &v : history.versions) {
		used.insert(history.backups[v.full].set.backup_set_guid.bytes);
		if (v.IsDifferential()) {
			used.insert(history.backups[v.diff].set.backup_set_guid.bytes);
		}
		for (const auto &p : v.parts) {
			used.insert(p.full->set.backup_set_guid.bytes);
			if (p.diff) {
				used.insert(p.diff->set.backup_set_guid.bytes);
			}
		}
	}
	for (const auto &b : history.aside) {
		const std::string name = b.Name();
		const bool named = std::any_of(history.skipped.begin(), history.skipped.end(),
									   [&](const HistorySkipped &s) { return s.files_of_version && s.path == name; });
		if (!used.count(b.set.backup_set_guid.bytes) && !named) {
			std::string why = b.set.NoCatalog();
			if (why.empty()) {
				why = b.set.NotWholeDatabase();
				if (b.set.kind != BackupKind::Log && finder.OtherForkHas(b.set)) {
					why +=
						"; the backup among the files that has one of them is of another recovery fork (the database "
						"was restored in between), whose file may differ";
				}
			}
			history.skipped.push_back({b.Name(), why});
		}
	}
}

//! The regular log backups by recovery fork and LastLSN, those a path may go through. One that holds no record
//! (FirstLSN not below its LastLSN) is none: a walk through it would not move.
class LogPaths {
public:
	explicit LogPaths(const BackupHistory &history) : history_(history) {
		for (size_t i = 0; i < history.backups.size(); i++) {
			const auto &set = history.backups[i].set;
			if (set.kind == BackupKind::Log && !set.is_copy_only && !set.HasForkPoint() &&
				LsnLess(set.first_lsn, set.last_lsn)) {
				ending_.emplace(ForkLsn(set.recovery_fork_id.bytes, KeyOf(set.last_lsn)), i);
			}
		}
	}
	//! The path to log backup `last` from its first log backup that begins at or before `from`, by continuity: each the
	//! one that ends where the next begins. False at a hole, `path` then from the log backup before which it is.
	bool To(size_t last, const Lsn &from, std::vector<size_t> &path) const {
		const auto &fork = history_.backups[last].set.recovery_fork_id.bytes;
		std::deque<size_t> steps{last};
		bool whole = true;
		while (LsnLess(from, history_.backups[steps.front()].set.first_lsn)) {
			auto previous = ending_.find(ForkLsn(fork, KeyOf(history_.backups[steps.front()].set.first_lsn)));
			if (previous == ending_.end()) {
				whole = false;
				break;
			}
			steps.push_front(previous->second);
		}
		path.assign(steps.begin(), steps.end());
		return whole;
	}

private:
	using ForkLsn = std::pair<SetGuid, LsnKey>;
	const BackupHistory &history_;
	std::map<ForkLsn, size_t> ending_;
};

//! Spec 101 E15: the files the base of `v` -- a log version, or a point in one, its state at `end` -- leaves out, from
//! the newest backups of them its log backups can bring to `end`; its path from the one of all these that ends first.
//! RESTORE's rule: the log backups from the one that holds a file's backup's LastLSN on, though a later backup's tail
//! hold the same records: a bulk-logged one's extents are in it alone. The records before are read from one tail, the
//! one that starts first (OpenedBackup::TailSource). True when every file is there: one no backup has is when the
//! path's first log backup does not list it, for the path then holds all that was ever written to it (E16). Not one of
//! PRIMARY: the catalog is read from the copies first, and the primary file's point into it. `lost`: the parts no path
//! leads from, each with its path's first log backup, the one after the hole.
static bool BringParts(const BackupHistory &history, const PartsFinder &finder, const LogPaths &paths,
					   HistoryVersion &v, const Lsn &end, std::vector<std::pair<HistoryPart, size_t>> *lost = nullptr) {
	const BackupSetHeader &base = history.backups[v.IsDifferential() ? v.diff : v.full].set;
	if (base.AbsentDataFiles().empty()) {
		return true;
	}
	const auto left = finder.Bring(base, history.backups[v.logs.back()].set, end, v.parts);
	bool whole = true;
	const auto all_there = [&]() {
		const auto &listed = history.backups[v.logs.front()].set.files;
		return whole && std::all_of(left.begin(), left.end(), [&](const DatabaseFile *file) {
				   return file->filegroup_id != 1 && !file->unique_id.IsZero() &&
						  std::none_of(listed.begin(), listed.end(), [&](const DatabaseFile &f) {
							  return f.unique_id.bytes == file->unique_id.bytes;
						  });
			   });
	};
	for (;;) {
		const HistoryPart *first = nullptr;
		for (const auto &p : v.parts) {
			if (p.brought && LsnLess(p.Last().set.last_lsn, (first ? first->Last().set : base).last_lsn)) {
				first = &p;
			}
		}
		if (!first) {
			return all_there();	 // the base ends first: its path
		}
		std::vector<size_t> path;
		if (paths.To(v.logs.back(), first->Last().set.last_lsn, path)) {
			v.logs = std::move(path);
			return all_there();
		}
		// Its files stay left out: the others are read all the same. An older backup of them has the same hole.
		if (lost) {
			lost->emplace_back(*first, path.front());
		}
		v.parts.erase(v.parts.begin() + (first - v.parts.data()));
		whole = false;
	}
}

//! Why the data files of `part` are left out of the version at the end of log backup `path`: `after`, the log backup
//! after the hole.
static std::string LostFiles(const BackupHistory &history, const HistoryPart &part, size_t after,
							 const std::string &path) {
	std::string names;
	for (const auto &f : part.Last().set.files) {
		if (f.type == 'D' && std::find(part.files.begin(), part.files.end(), f.file_id) != part.files.end()) {
			names += (names.empty() ? "" : ", ") + f.logical_name;
		}
	}
	const auto &next = history.backups[after];
	return "data files " + names + " are left out of the version at the end of \"" + path +
		   "\" and of any after it over the same log backups: no log backup among the files ends at LSN " +
		   next.set.first_lsn.ToDecimal() + ", where \"" + next.Name() + "\" begins";
}

//! Spec 101 E15: a version at the end of log backup `log` over backups of files alone, for one no state reaches: the
//! newest of the primary data file among `history.aside`, the other files from theirs. That base comes into
//! `history.backups`, no state of its own.
static bool AddFromFiles(BackupHistory &history, const PartsFinder &finder, const LogPaths &paths,
						 const std::map<SetGuid, std::shared_ptr<const HistoryBackup>> &fulls, size_t log) {
	const BackupSetHeader set = history.backups[log].set;
	const HistoryBackup *newest = nullptr, *newest_full = nullptr;
	for (const auto &b : history.aside) {
		if (!b.set.NoCatalog().empty() || !SameChain(b.set, set) || LsnLess(set.last_lsn, b.set.last_lsn) ||
			(newest && !LsnLess(newest->set.last_lsn, b.set.last_lsn))) {
			continue;
		}
		const HistoryBackup *full = &b;
		if (b.set.kind == BackupKind::Differential) {
			const auto base = fulls.find(b.set.differential_base_guid.bytes);
			if (base == fulls.end()) {
				continue;
			}
			full = base->second.get();
		}
		newest = &b;
		newest_full = full;
	}
	if (!newest) {
		return false;
	}
	auto place = [&](const HistoryBackup &b) {
		for (size_t i = 0; i < history.backups.size(); i++) {
			if (history.backups[i].set.backup_set_guid.bytes == b.set.backup_set_guid.bytes) {
				return i;
			}
		}
		const HistoryBackup copy = b;
		history.backups.push_back(copy);
		return history.backups.size() - 1;
	};
	const size_t known = history.backups.size();
	HistoryVersion v;
	const bool differential = newest->set.kind == BackupKind::Differential;
	const HistoryBackup last = *newest;
	v.full = place(*newest_full);
	if (differential) {
		v.diff = place(last);
	}
	bool whole = false;
	v.parts = finder.Of(last.set, whole);
	if (!paths.To(log, last.set.last_lsn, v.logs) || !BringParts(history, finder, paths, v, set.last_lsn)) {
		history.backups.resize(known);
		return false;
	}
	history.versions.push_back(std::move(v));
	return true;
}

//! Spec 090 D12: each log backup a version when a base reaches it. Its base is the full or differential state
//! with the highest LastLSN at or before its own, of its recovery fork and family; its path runs back from it by
//! continuity (LogPaths) until one begins at or before the base's LastLSN. A nearer base reaches whatever a farther one
//! does, so a hole between the nearest and it leaves it out -- unless backups of files alone reach it (AddFromFiles). A
//! copy-only log backup is a version of its own and on no other's path; one across a recovery fork point (a restore) is
//! left out until a path across a restore is measured (spec 090 C4).
static void AddLogVersions(BackupHistory &history, const PartsFinder &finder) {
	const LogPaths paths(history);
	const size_t states = history.versions.size();					// the full and differential states
	const size_t backups = history.backups.size();					// AddFromFiles adds bases
	std::map<SetGuid, std::shared_ptr<const HistoryBackup>> fulls;	// the bases of `aside`'s differentials, by their id
	for (const auto &b : history.aside) {
		if (b.set.kind == BackupKind::Differential) {
			fulls[b.set.differential_base_guid.bytes];
		}
	}
	for (const auto *list : {&history.backups, &history.aside}) {
		for (const auto &b : *list) {
			const auto wanted = fulls.find(b.set.backup_set_guid.bytes);
			if (b.set.kind == BackupKind::Full && wanted != fulls.end()) {
				wanted->second = std::make_shared<const HistoryBackup>(b);
			}
		}
	}
	for (auto it = fulls.begin(); it != fulls.end();) {
		it = it->second ? std::next(it) : fulls.erase(it);
	}
	// Those that are no version, each named unless a version's path goes through it.
	std::vector<std::pair<size_t, HistorySkipped>> left;
	std::vector<HistorySkipped> gaps;
	std::set<std::pair<SetGuid, size_t>> told;	// `gaps`': the backup, the log backup after the hole
	for (size_t i = 0; i < backups; i++) {
		const BackupSetHeader set = history.backups[i].set;
		const std::string path = history.backups[i].Name();
		if (set.kind != BackupKind::Log) {
			continue;
		}
		if (set.HasForkPoint()) {
			left.emplace_back(i, HistorySkipped{path, "a log backup across the recovery fork point at LSN " +
														  set.fork_point_lsn.ToDecimal() +
														  " (a restore): a state across a restore is not read yet"});
			continue;
		}
		size_t base = HistoryVersion::NONE;
		for (size_t v = 0; v < states; v++) {
			const auto &b = history.Last(history.versions[v]).set;
			if (!SameChain(b, set) || LsnLess(set.last_lsn, b.last_lsn)) {
				continue;
			}
			if (base == HistoryVersion::NONE ||
				LsnLess(history.Last(history.versions[base]).set.last_lsn, b.last_lsn)) {
				base = v;
			}
		}
		if (base == HistoryVersion::NONE) {
			if (!AddFromFiles(history, finder, paths, fulls, i)) {
				left.emplace_back(i,
								  HistorySkipped{path,
												 "a log backup no full or differential backup among the files reaches: "
												 "none of its recovery fork ends at or before its LastLSN " +
													 set.last_lsn.ToDecimal()});
			}
			continue;
		}
		HistoryVersion v;
		v.full = history.versions[base].full;
		v.diff = history.versions[base].diff;
		v.parts = history.versions[base].parts;
		if (!paths.To(i, history.Last(history.versions[base]).set.last_lsn, v.logs)) {
			if (!AddFromFiles(history, finder, paths, fulls, i)) {
				const auto &after = history.backups[v.logs.front()];
				left.emplace_back(
					i, HistorySkipped{path, "a log backup past a hole: no log backup among the files ends at LSN " +
												after.set.first_lsn.ToDecimal() + ", where \"" + after.Name() +
												"\" begins, and no full or differential backup lies between them"});
			}
			continue;
		}
		std::vector<std::pair<HistoryPart, size_t>> lost;
		BringParts(history, finder, paths, v, set.last_lsn, &lost);
		for (const auto &l : lost) {
			// Once a backup and hole, at the first version.
			if (told.emplace(l.first.Last().set.backup_set_guid.bytes, l.second).second) {
				gaps.push_back({l.first.Last().Name(), LostFiles(history, l.first, l.second, path), true});
			}
		}
		history.versions.push_back(std::move(v));
	}
	history.skipped.insert(history.skipped.end(), gaps.begin(), gaps.end());
	std::set<size_t> used;
	for (const auto &v : history.versions) {
		used.insert(v.logs.begin(), v.logs.end());
	}
	for (auto &skipped : left) {
		if (!used.count(skipped.first)) {
			history.skipped.push_back(std::move(skipped.second));
		}
	}
	if (history.backups.size() > backups) {
		// Every other backup of the primary data file too: a point in time may lie between two of them (PointAt).
		std::set<SetGuid> known;
		for (const auto &b : history.backups) {
			known.insert(b.set.backup_set_guid.bytes);
		}
		for (const auto &b : history.aside) {
			if (b.set.kind == BackupKind::Full && b.set.NoCatalog().empty() &&
				known.insert(b.set.backup_set_guid.bytes).second) {
				history.backups.push_back(b);
			}
		}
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
	auto &aside = history.aside;
	AddBackups(families, history, aside);
	KeepOneDatabase(history, aside, previous);
	const PartsFinder finder(history.backups, aside);
	LeavePartialsOut(history, finder, aside);
	AddVersions(history, finder, aside);
	if (history.versions.empty()) {
		// The database named when the history has one and backups of another were left out (a refresh).
		const bool others = std::any_of(history.skipped.begin(), history.skipped.end(), [](const HistorySkipped &s) {
			return s.reason.find("a backup of another database") == 0;
		});
		throw NoStateError("backup files from \"" + first_path + "\": no full backup" +
						   (others && !history.database_name.empty() ? " of " + history.database_name : "") +
						   " among them, so no state of the database to read");
	}
	AddLogVersions(history, finder);
	SkipUnused(history, finder);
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
	// Spec 101 E15: past a hole, the backups of the primary data file that are no states themselves (AddLogVersions):
	// asked last, the newest first.
	std::vector<HistoryVersion> of_files;
	if (!history.aside.empty()) {
		std::set<SetGuid> states;
		for (const auto &v : history.versions) {
			if (!v.IsLog()) {
				states.insert(history.Last(v).set.backup_set_guid.bytes);
			}
		}
		const PartsFinder finder(history.backups, history.aside);
		for (size_t i = 0; i < history.backups.size(); i++) {
			const auto &set = history.backups[i].set;
			if (set.kind == BackupKind::Log || states.count(set.backup_set_guid.bytes) || !SameChain(chain, set) ||
				set.backup_finish_date.IsZero() || CompareDates(set.backup_finish_date, when) > 0) {
				continue;
			}
			HistoryVersion base;
			base.full = i;
			if (set.kind == BackupKind::Differential) {
				base.diff = i;
				base.full = HistoryVersion::NONE;
				for (size_t f = 0; f < history.backups.size(); f++) {
					if (history.backups[f].set.kind == BackupKind::Full &&
						history.backups[f].set.backup_set_guid.bytes == set.differential_base_guid.bytes) {
						base.full = f;
					}
				}
				if (base.full == HistoryVersion::NONE) {
					continue;
				}
			}
			bool whole = false;
			base.parts = finder.Of(set, whole);
			of_files.push_back(std::move(base));
		}
	}
	std::stable_sort(of_files.begin(), of_files.end(),
					 [&](const HistoryVersion &a, const HistoryVersion &b) { return LsnLess(last(&b), last(&a)); });
	std::unique_ptr<const PartsFinder> finder;	// made once, where a base leaves files out
	std::unique_ptr<const LogPaths> paths;
	// Whether the log backups from `base` on lead to the state, into `point`. `state`: it is one itself.
	auto reach = [&](const HistoryVersion &base, bool state) {
		HistoryVersion path;
		path.full = base.full;
		path.diff = base.diff;
		path.parts = base.parts;
		path.number = by.number;
		Lsn from = history.Last(base).set.last_lsn;
		const HistoryVersion *reached = state ? &base : nullptr;
		for (;;) {
			const size_t log = NextLog(history, chain, from, path.logs.empty());
			const HistoryVersion *whole = log == HistoryVersion::NONE ? nullptr : VersionOfLog(history, log);
			if (log == HistoryVersion::NONE || (state && !whole)) {
				return false;
			}
			const auto &backup = history.backups[log];
			Lsn stop;
			// A base finished in the time's second may end past the time: its first log backup is asked from its start
			// on.
			const bool unsure = &base != before && path.logs.empty();
			if (MayReach(backup.set, when) && find(backup, unsure ? Lsn() : from, stop)) {
				if (!LsnLess(from, stop)) {
					if (!reached) {
						return false;
					}
					point.state = *reached;
					if (LsnLess(stop, from)) {
						point.inexact =
							"that version ends after it, in the same second, and no earlier one leads to it";
					}
					return true;
				}
				if (!LsnLess(stop, backup.set.last_lsn)) {
					if (!whole) {
						return false;
					}
					point.state = *whole;
					return true;
				}
				if (backup.set.has_bulk_logged_data) {
					if (!reached || !whole) {
						return false;
					}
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
				if (!history.Last(base).set.AbsentDataFiles().empty()) {
					if (!paths) {
						finder.reset(new PartsFinder(history.backups, history.aside));
						paths.reset(new LogPaths(history));
					}
					if (!BringParts(history, *finder, *paths, path, stop) && !state) {
						return false;
					}
				}
				point.state = std::move(path);
				return true;
			}
			path.logs.push_back(log);
			reached = whole;
			from = backup.set.last_lsn;
			if (CompareDates(backup.set.backup_finish_date, when) > 0) {
				if (!whole) {
					return false;
				}
				point.state = *whole;  // nothing it holds is past the time, and it finished after it
				return true;
			}
			if (backup.set.is_copy_only) {
				return false;  // on no other's path
			}
		}
	};
	for (const auto *base : bases) {
		if (reach(*base, true)) {
			return point;
		}
	}
	for (const auto &base : of_files) {
		if (reach(base, false)) {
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
	// Its files from other backups: as the base it starts from has them in `after`.
	bool based = false;
	for (const auto &v : after.versions) {
		if (!v.IsLog() && v.full == out.full && v.diff == out.diff) {
			out.parts = v.parts;
			based = true;
		}
	}
	const auto brought = [](const HistoryPart &p) { return p.brought; };
	if (!based && std::none_of(point.parts.begin(), point.parts.end(), brought)) {
		return false;  // a base of one of its files is gone (E13)
	}
	const auto &base = after.backups[out.IsDifferential() ? out.diff : out.full].set;
	if (!base.AbsentDataFiles().empty()) {
		// Spec 101 E15: over the files' backups there are now, the path from the oldest of them; none of its files
		// gone.
		const PartsFinder finder(after.backups, after.aside);
		const LogPaths paths(after);
		bool whole = false;
		if (!based) {
			out.parts = finder.Of(base, whole);
		}
		if (!paths.To(out.logs.back(), base.last_lsn, out.logs)) {
			return false;
		}
		BringParts(after, finder, paths, out, out.stop);
		const auto files = [](const HistoryVersion &v) {
			std::set<uint32_t> ids;
			for (const auto &p : v.parts) {
				ids.insert(p.files.begin(), p.files.end());
			}
			return ids;
		};
		const std::set<uint32_t> now = files(out), had = files(point);
		if (!std::includes(now.begin(), now.end(), had.begin(), had.end())) {
			return false;
		}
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
