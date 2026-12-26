//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_history.hpp
//
// Spec 085 task 24b (PR 4c-2, DQ-48): the history of a database's backups -- every file of a set read
// for its header only, grouped into backups (a media set's families) and ordered into versions: each
// full backup, and each differential over a full among them, a state of the database at its finish.
// Spec 090 D12 (chain mode, C1): each log backup a version too, reached from its base (the nearest full
// or differential at or before its end) through the log backups between them, continuous by LSN.
// DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_bytes.hpp"
#include "backup/backup_set.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! The name a history gives a backup set of a file: its path, and its position past the first (spec 101 D4).
inline std::string BackupSetName(const std::string &path, uint32_t position) {
	return position == 1 ? path : path + " (position " + std::to_string(position) + ")";
}

//! One family file as a history reads it -- one backup set of it (spec 101 D4: a file of several sets is as many) --:
//! its path, the set's position and its header.
struct HistoryFamily {
	std::string path;
	uint32_t position = 1;
	//! The file as the history read it (ByteSource's size and version tag): a version opened later is
	//! checked against it.
	uint64_t size = 0;
	std::string version_tag;
	BackupSetHeader set;
	//! Spec 101: every set of its file was read (a refresh keeps such a file while it is unchanged; one read in part --
	//! a set that did not read, a container whose later sets are not known -- is read again).
	bool whole_file = true;
	//! Spec 090 C6: what the store's listing said of the file just before it was read (ByteSource::ListedFile); while
	//! it says the same, the file is not opened again. Empty: not listed by a store.
	std::string listed;

	std::string Name() const {
		return BackupSetName(path, position);
	}
};

//! One backup of the history: the families of one backup set, by family sequence number, and its position in them
//! (spec 101 D4: the same in every family).
struct HistoryBackup {
	std::vector<std::string> paths;
	uint32_t position = 1;
	std::vector<uint64_t> sizes;			// of `paths`
	std::vector<std::string> version_tags;	// of `paths`
	BackupSetHeader set;					// its first family's

	std::string Name() const {
		return BackupSetName(paths.front(), position);
	}
};

//! Spec 101 E12: data files (and FILESTREAM containers) a version's own backup leaves out, read from another backup of
//! the history that carries them as they are: the same file (its GUID), read-only since the same LSN. A full, a partial
//! or a filegroup backup, or a differential over one. E13: or files a differential carries whose base is this backup,
//! not the version's full (a file or filegroup backup, not copy-only, taken since it).
struct HistoryPart {
	std::shared_ptr<const HistoryBackup> full;
	std::shared_ptr<const HistoryBackup> diff;	// null: `full` alone
	std::vector<uint32_t> files;				// their ids, ascending
	//! Spec 101 E15: the files as at this backup's own time, not the version's base's: a log version's, whose log
	//! backups bring them all to its end.
	bool brought = false;

	const HistoryBackup &Last() const {
		return diff ? *diff : *full;
	}
};

//! A state of the database: a full backup, or a differential over it, or (spec 090 D12) a log backup's end
//! over its base -- a full, or a differential over it -- and the log backups from there to it.
struct HistoryVersion {
	uint64_t number = 0;  // 1..N, in the order of the states
	size_t full = 0;	  // BackupHistory::backups; a log version's base's
	static constexpr size_t NONE = static_cast<size_t>(-1);
	size_t diff = NONE;	 // a log version's base's, when its base is a differential
	//! A log version's path: the log backups from its base on, in LSN order, its own last (BackupHistory::
	//! backups). The first holds the base's LastLSN; each next begins where the previous ends. Empty for a
	//! full or a differential.
	std::vector<size_t> logs;
	//! Spec 101 E12: the files its full (its differential, when it is one) leaves out that other backups supply; a log
	//! version's, its base's, and those its log backups bring to its end (E15).
	std::vector<HistoryPart> parts;
	//! The state's recovery fork, or its database (family GUID: recreated under its name), is not the
	//! previous one's: the database was restored or recreated meanwhile, and the two compare only as a
	//! reload (DQ-48). False for the first.
	bool history_break = false;
	//! Spec 090 C5: a point in time inside the last of `logs`: the record its state stops at, left out (RESTORE ...
	//! WITH STOPAT); zero for a version, the state at its last backup's end. A point is none of
	//! BackupHistory::versions: its `number` is the last version's finished by its time.
	Lsn stop;

	bool IsPoint() const {
		return !stop.IsZero();
	}

	//! A differential's state, or a log version's over a differential base.
	bool IsDifferential() const {
		return diff != NONE;
	}
	bool IsLog() const {
		return !logs.empty();
	}
};

//! A file the history leaves out, and why (a log backup no base reaches, a differential whose full is not
//! among the files, a striped backup missing a family, a backup of another database).
struct HistorySkipped {
	std::string path;
	std::string reason;
	//! Spec 101 E15: not the file itself, but data files it holds, left out of a version its other files are in.
	bool files_of_version;

	HistorySkipped(std::string path_p, std::string reason_p, bool files_of_version_p = false)
		: path(std::move(path_p)), reason(std::move(reason_p)), files_of_version(files_of_version_p) {}
};

//! Spec 090 C6: a local file an automatic check found modified a moment ago, as it was then: the next check takes it
//! when it is still so.
struct HistorySighting {
	std::string path;
	uint64_t size = 0;
	std::string version_tag;
	int64_t since = 0;	// when a check first found it so (microseconds since 1970)
};

struct BackupHistory {
	//! Every file read, as it was read (a refresh reads again only the files that are new or changed).
	std::vector<HistoryFamily> families;
	//! The history's database: its newest full backup's when first read, kept by a refresh while any backup of
	//! it is among the files (a file of another put beside them later does not take the history over).
	Guid family_guid;
	std::string database_name;
	std::vector<HistoryBackup> backups;
	//! Spec 101 E12, E15: backups of its database that are no states of their own, whose files a version may read.
	std::vector<HistoryBackup> aside;
	std::vector<HistoryVersion> versions;
	std::vector<HistorySkipped> skipped;
	std::vector<HistorySighting> sighted;
	//! The paths read that are patterns: an automatic check does not ask whether one is a file.
	std::set<std::string> globs;
	//! Spec 090 C2a (owner, 2026-12-18): log versions are read under recovery only -- their state is their path's
	//! recovered -- so a history read for a reader under recovery (an ATTACH's recovery, a call's recovery := true)
	//! reads them, and one read without lists them and refuses them by name, the default and AT (TIMESTAMP) choosing
	//! among the full and differential versions (C1's).
	bool logs_readable = false;

	//! The backup a version's state ends with: its log backup, else its differential, else its full.
	const HistoryBackup &Last(const HistoryVersion &version) const {
		if (version.IsLog()) {
			return backups[version.logs.back()];
		}
		return backups[version.IsDifferential() ? version.diff : version.full];
	}
	//! The version numbered `number`, or none.
	const HistoryVersion *Version(uint64_t number) const;
	//! Whether a version's state can be read: a log version's under recovery only (logs_readable).
	bool Readable(const HistoryVersion &version) const {
		return !version.IsLog() || logs_readable;
	}
	//! The version read when none is named: the last readable one.
	const HistoryVersion &Latest() const;
	//! The last readable version finished at or before `when`, or none.
	const HistoryVersion *FinishedBy(const MtfDate &when) const;
};

//! The FormatError of a history that holds no full backup (BuildHistory): ReadBackupHistory tells it from
//! its other refusals, so that files left out for want of a key are named as the cause (review of #670).
class NoStateError : public FormatError {
public:
	explicit NoStateError(const std::string &message) : FormatError(message) {}
};

//! `families` (each file's header, any order) as a history: grouped by backup set, ordered by finish
//! (then LastLSN, then checkpoint LSN), numbered. A second file of one backup set and family (a copy) is
//! left out. The history is one database's (`database_name`): a backup of another (another name and family
//! GUID; one name with another family GUID is the database recreated, a break) is left out, named.
//! A log backup is a version when a base reaches it (spec 090 D12): the full or differential with the
//! highest LastLSN at or before its own, of its recovery fork and family, from which the log backups run
//! without a hole -- a copy-only one is on no other's path. A NoStateError when they hold no full backup.
//! `previous`: the history a refresh reads again, whose database it keeps.
BackupHistory BuildHistory(std::vector<HistoryFamily> families, const BackupHistory *previous = nullptr);

//! Spec 090 C5 (D12, *A point in time*): finds the first record a STOPAT leaves out of log backup `log`, looked for
//! from `from` on, into `stop` (the log's LastLSN when it stops having kept all of it); false when it does not stop
//! there.
using FindStop = std::function<bool(const HistoryBackup &log, const Lsn &from, Lsn &stop)>;

struct HistoryPoint {
	HistoryVersion state;  // a point (IsPoint), or a version of the history whose state it is
	//! Why the state is not the time's own, as far as the files tell; empty when it is.
	std::string inexact;
	//! The files end in the time's own second, their last finish having no fraction: a later log backup may still hold
	//! what came before the time (review of #901).
	bool open_ended = false;
};

//! The state `RESTORE ... WITH STOPAT` gives at a time of second `when` (its fraction is `find`'s), over the files of
//! `history` : from the full or differential with the highest LastLSN finished before it, on the recovery fork of the
//! last version finished by it, the log backups run on without a hole to the first that holds the stop. Without one,
//! the last version finished by it. A FormatError where RESTORE refuses it: a stop inside a log backup with bulk-logged
//! changes (4341). `history` has a version finished by `when`.
HistoryPoint PointAt(const BackupHistory &history, const MtfDate &when, const FindStop &find);

//! `point` of `before` in `after`, a later reading of its files: the same backups (by their set GUIDs, wherever their
//! files are) and stop. False when one of them is not there.
bool CarryPoint(const BackupHistory &before, const HistoryVersion &point, const BackupHistory &after,
				HistoryVersion &out);

//! The order of two dates, year to second: negative, 0, positive.
int CompareDates(const MtfDate &a, const MtfDate &b);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
