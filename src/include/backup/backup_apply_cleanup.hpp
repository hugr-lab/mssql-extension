//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_cleanup.hpp
//
// Spec 089 PR 3: the backup files mssql_backup_apply is done with. An import needs the last full backup, not copy-only,
// that the version it holds has passed, every backup after it, those backups' bases and the backups that supply the
// files a partial one leaves out (spec 101 E12), the logs that reach past its FirstLSN, and the files the version
// itself is read from. What a file holds is asked of the file: its name may have been written over. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_apply_session.hpp"
#include "backup/backup_apply_target.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
class ClientContext;

namespace mssql {
namespace backup {

//! A row of `imports`: a backup set the import applied, passed over or is loading.
struct ImportedBackup {
	std::string guid;
	std::string kind;  // full / differential / log
	bool copy_only = false;
	//! Its finish, the server's clock; NO_FINISH: not recorded.
	static constexpr int64_t NO_FINISH = -1;
	int64_t finish_micros = NO_FINISH;
	//! 25 digits each, so that they compare as text.
	std::string first_lsn;
	std::string last_lsn;
	//! Its recovery fork, and a differential's base, as GUIDs in lower case.
	std::string fork;
	std::string base;
	//! Every file its version is read from, and those of them that hold this set: a log version lists the logs before
	//! it too, and a file is the first version's that lists it.
	std::vector<std::string> path;
	std::vector<std::string> own;
	//! Of a log version: the last file it lists, which holds its own set.
	std::string last_log;
	//! The full backup's files among `path`, and the differential's.
	std::vector<std::vector<std::string>> bases;
	//! Spec 101 E12: the files its version reads the data files it leaves out from (a partial backup's read-only ones);
	//! empty: it leaves none out, or none supplies them.
	std::vector<std::string> parts;
};

//! What one import of a lake has seen and still needs.
class ImportedBackups {
public:
	//! The import's registry read; refused when it is not whole or of another build's layout.
	ImportedBackups(ApplySession &session, const LakeTarget &lake, const char *function);

	const std::string &Family() const {
		return family_;
	}
	//! The backups, oldest state first.
	const std::vector<ImportedBackup> &Backups() const {
		return backups_;
	}
	//! The backup of set `guid`, or null: the import has not seen it.
	const ImportedBackup *Find(const std::string &guid) const;
	//! Whether the import still needs the backup, for the version of its head or of a table that lags. One it has not
	//! seen is needed unless it ended before every full backup it goes on from: an import begun over later files.
	bool Needs(const ImportedBackup &backup) const;
	//! Whether a backup it needs is read from `file`, which holds no backup it has seen: a base or a log backup that is
	//! no version by itself.
	bool NeedsUnseen(const std::string &file) const;
	//! Whether it does not name `file`, but a backup it needs is read from one of the same name elsewhere: maybe the
	//! same file by another path.
	bool NeedsNamesake(const std::string &file) const;
	//! Whether a backup it has seen is in `file`.
	bool Owns(const std::string &file) const {
		return owned_.count(file) > 0;
	}
	//! Whether `backup`, a set of its database it has not seen, is what a version it has seen was read from `file` for:
	//! its base, or a log backup before its own. Not one written over the file or appended to it since.
	bool ReadFrom(const std::string &file, const ImportedBackup &backup) const;
	//! The oldest file needed to go on from the version `guid`; empty when it is not known: a needed version read from
	//! files that are no backup the import saw too, whose age the registry does not say.
	std::string OldestFileNeeded(const std::string &guid) const;

private:
	static constexpr size_t NONE = static_cast<size_t>(-1);
	//! The last full backup, not copy-only, that the version `held` (an index) has passed; a copy-only one where no
	//! other was; never a partial one that others supply files of, after which alone it is NONE; or NONE, also where
	//! that full is of another recovery fork than `held`: a RESTORE came between.
	size_t FullPassed(size_t held) const;
	//! Whether going on from a version that has passed `full` (or none) needs `backup`, its own path aside.
	bool NeededAfter(size_t full, const ImportedBackup &backup) const;
	//! The backups needed to go on from `held`, with those that supply them files.
	std::vector<size_t> NeededFrom(size_t held) const;

	std::string family_;
	std::vector<ImportedBackup> backups_;
	std::map<std::string, size_t> by_guid_;
	bool needs_all_ = false;
	std::set<std::string> needed_;
	std::set<std::string> owned_;		   // the files of `own`, of every backup
	std::set<std::string> named_;		   // every file the registry names
	std::set<std::string> needed_unseen_;  // the files not in owned_ that the needed ones are read from
	std::set<std::string> needed_names_;   // the names, without their folders, of all the needed ones are read from
	std::vector<size_t> fulls_;			   // FullPassed of each version held
};

//! A file no import of the lake needs, and the finish of the newest backup in it (the server's clock).
struct DoneFile {
	std::string path;
	int64_t finish_micros;
};

//! The files the import `lake` names that no import of the lake needs and that are there, every backup in them finished
//! before `older_than` (null: whatever their age). A backup that is no version by itself goes when no version read
//! from it is needed, if it is alone in its file. A file whose content is not what the registry says of it -- another
//! backup written over it or appended, one that does not read -- is kept and named in a WARNING.
std::vector<DoneFile> FilesDone(ClientContext &context, ApplySession &session, const LakeTarget &lake,
								const int64_t *older_than, const char *function);

//! Deletes `files`; gives those that went. One that cannot be deleted holds back no other and is named in a WARNING;
//! an error when none could be.
std::vector<DoneFile> RemoveDone(ClientContext &context, ApplySession &session, const std::vector<DoneFile> &files,
								 const char *function);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
