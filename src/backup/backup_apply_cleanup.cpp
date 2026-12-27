//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_cleanup.cpp
//
// Spec 089 PR 3: the backup files mssql_backup_apply is done with. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_cleanup.hpp"

#include "backup/backup_apply_registry.hpp"
#include "backup/backup_opened.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/client_context.hpp"

#include <algorithm>
#include <tuple>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

std::string Text(const Value &value) {
	return value.IsNull() ? std::string() : value.ToString();
}

std::vector<std::string> Texts(const Value &value) {
	std::vector<std::string> texts;
	if (!value.IsNull()) {
		for (const auto &child : ListValue::GetChildren(value)) {
			texts.push_back(Text(child));
		}
	}
	return texts;
}

//! The order of the versions of a history (backup_history.cpp's StateBefore).
bool StateBefore(const ImportedBackup &a, const ImportedBackup &b) {
	return std::tie(a.finish_micros, a.last_lsn) < std::tie(b.finish_micros, b.last_lsn);
}

//! A path's last part, without the options of an object store's (?s3_region=…), in lower case: on Windows and macOS two
//! spellings name one file.
std::string FileName(const std::string &path) {
	const auto end = FileSystem::IsRemoteFile(path) ? path.find('?') : std::string::npos;
	const auto file = path.substr(0, end);
	const auto slash = file.find_last_of("/\\");
	return StringUtil::Lower(slash == std::string::npos ? file : file.substr(slash + 1));
}

}  // namespace

ImportedBackups::ImportedBackups(ApplySession &session, const LakeTarget &lake, const char *function) {
	const auto registry = ReadRegistry(session, lake);
	if (!registry.complete || registry.version != REGISTRY_VERSION) {
		throw InvalidInputException(
			"%s: the registry %s of the lake %s %s: which backup files its import needs is not known, so none is given",
			function, lake.SchemaLabel(REGISTRY_SCHEMA), lake.catalog,
			registry.complete ? "is of another build's layout" : "is not there, or lacks a table");
	}
	family_ = StringUtil::Lower(registry.source_family);
	const auto rows = session.Query(
		"SELECT backup_set_guid::VARCHAR, backup_type, coalesce(is_copy_only, false), epoch_us(backup_finish_date), "
		"lpad(first_lsn::VARCHAR, 25, '0'), lpad(last_lsn::VARCHAR, 25, '0'), full_files, diff_files, log_files, "
		"recovery_fork_id::VARCHAR, "
		"differential_base_guid::VARCHAR, part_files FROM " +
		RegistryTable(lake, "imports"));
	for (const auto &row : rows) {
		ImportedBackup b;
		b.guid = StringUtil::Lower(Text(row[0]));
		b.kind = Text(row[1]);
		b.copy_only = row[2].GetValue<bool>();
		b.finish_micros = row[3].IsNull() ? ImportedBackup::NO_FINISH : row[3].GetValue<int64_t>();
		b.first_lsn = Text(row[4]);
		b.last_lsn = Text(row[5]);
		b.fork = StringUtil::Lower(Text(row[9]));
		b.base = b.kind == "differential" ? StringUtil::Lower(Text(row[10])) : std::string();
		b.parts = Texts(row[11]);
		const auto full = Texts(row[6]), diff = Texts(row[7]), logs = Texts(row[8]);
		b.own = b.kind == "log" ? logs : b.kind == "differential" ? diff : full;
		b.last_log = b.kind == "log" && !logs.empty() ? logs.back() : std::string();
		b.bases = {full, diff};
		for (const auto *files : {&full, &diff, &logs}) {
			b.path.insert(b.path.end(), files->begin(), files->end());
		}
		if (by_guid_.emplace(b.guid, 0).second) {  // a set may be there twice: loading, and applied
			backups_.push_back(std::move(b));
		}
	}
	std::sort(backups_.begin(), backups_.end(), StateBefore);
	std::set<std::string> logs_seen;
	for (size_t i = 0; i < backups_.size(); i++) {
		auto &b = backups_[i];
		by_guid_[b.guid] = i;
		if (b.kind != "log") {
			continue;
		}
		std::vector<std::string> own;
		for (const auto &file : b.own) {
			if (logs_seen.insert(file).second) {
				own.push_back(file);
			}
		}
		// None left: a file of several sets, a version before it in the same one.
		b.own = own.empty() && !b.own.empty() ? std::vector<std::string>{b.own.back()} : own;
	}
	for (const auto &b : backups_) {
		owned_.insert(b.own.begin(), b.own.end());
		named_.insert(b.path.begin(), b.path.end());
		named_.insert(b.parts.begin(), b.parts.end());
	}
	// The versions held: the head's, and those of the tables that lag behind it or were loaded ahead (D8, D11).
	std::set<std::string> held;
	if (registry.head.applied) {
		held.insert(StringUtil::Lower(registry.head.backup_set));
	}
	const auto apart =
		session.Query("SELECT DISTINCT applied_backup_set::VARCHAR FROM " + RegistryTable(lake, "tables") +
					  " WHERE status = 'live' AND applied_backup_set IS NOT NULL");
	for (const auto &row : apart) {
		held.insert(StringUtil::Lower(Text(row[0])));
	}
	needs_all_ = !registry.head.applied;
	for (const auto &guid : held) {
		auto at = by_guid_.find(guid);
		if (at == by_guid_.end()) {
			needs_all_ = true;
			break;
		}
		fulls_.push_back(FullPassed(at->second));
		for (const auto i : NeededFrom(at->second)) {
			needed_.insert(backups_[i].guid);
			for (const auto *files : {&backups_[i].path, &backups_[i].parts}) {
				for (const auto &file : *files) {
					needed_names_.insert(FileName(file));
					if (!owned_.count(file)) {
						needed_unseen_.insert(file);
					}
				}
			}
		}
	}
}

const ImportedBackup *ImportedBackups::Find(const std::string &guid) const {
	auto at = by_guid_.find(guid);
	return at == by_guid_.end() ? nullptr : &backups_[at->second];
}

size_t ImportedBackups::FullPassed(size_t held) const {
	// A copy-only full is no differential's base, so the backups to come may need the one before it. Where none before
	// it is known (an availability group's secondary makes copy-only fulls alone), there is no such base to keep.
	size_t full = NONE, copy_only = NONE;
	bool partial = false;
	for (size_t i = 0; i <= held; i++) {
		const auto &b = backups_[i];
		if (b.kind != "full" || b.finish_micros == ImportedBackup::NO_FINISH) {
			continue;
		}
		if (!b.parts.empty()) {
			// A partial one is no such full: the read-only files it leaves out are in a backup before it, for the
			// partial ones to come too. But it is a base, of the partial differentials to come.
			partial = partial || !b.copy_only;
			continue;
		}
		(b.copy_only ? copy_only : full) = i;
	}
	full = full == NONE && !partial ? copy_only : full;
	// A RESTORE since, of a full not known: the next differential may be based on any before it.
	const bool restored = full != NONE && !backups_[held].fork.empty() && !backups_[full].fork.empty() &&
						  backups_[held].fork != backups_[full].fork;
	if (restored) {
		return NONE;
	}
	return full;
}

bool ImportedBackups::NeededAfter(size_t full, const ImportedBackup &backup) const {
	if (full == NONE || backup.finish_micros == ImportedBackup::NO_FINISH) {
		return true;
	}
	const auto &from = backups_[full];
	if (!StateBefore(backup, from)) {
		return true;
	}
	// Within one recovery fork the LSNs tell too: a log that reaches past the full's beginning, and any backup after it
	// that a clock set back made look earlier. Another fork's LSNs say nothing: a restore starts lower.
	const bool same_fork = backup.fork.empty() || from.fork.empty() || backup.fork == from.fork;
	return same_fork && backup.last_lsn > (backup.kind == "log" ? from.first_lsn : from.last_lsn);
}

bool ImportedBackups::Needs(const ImportedBackup &backup) const {
	if (needs_all_ || needed_.count(backup.guid)) {
		return true;
	}
	return !by_guid_.count(backup.guid) &&
		   std::any_of(fulls_.begin(), fulls_.end(), [&](size_t full) { return NeededAfter(full, backup); });
}

bool ImportedBackups::NeedsUnseen(const std::string &file) const {
	return !owned_.count(file) && (needs_all_ || needed_unseen_.count(file));
}

bool ImportedBackups::NeedsNamesake(const std::string &file) const {
	return !named_.count(file) && needed_names_.count(FileName(file));
}

bool ImportedBackups::ReadFrom(const std::string &file, const ImportedBackup &backup) const {
	if (by_guid_.count(backup.guid) || backup.finish_micros == ImportedBackup::NO_FINISH) {
		return false;
	}
	const bool owned = owned_.count(file) > 0, is_log = backup.kind == "log";
	if (owned != is_log) {
		return false;  // a base no version is of is in a file of its own; a log's is of the first version read from it
	}
	// The first version that lists it: what was written over the file since is no older than that one.
	const auto b = std::find_if(backups_.begin(), backups_.end(), [&](const ImportedBackup &version) {
		const auto &files = is_log ? version.own : version.path;
		return std::find(files.begin(), files.end(), file) != files.end();
	});
	if (b == backups_.end() || (is_log && (b->kind != "log" || b->last_log == file)) ||
		backup.finish_micros > b->finish_micros) {
		return false;
	}
	// Another fork's LSNs say nothing, and its clock may be another server's.
	return backup.fork == b->fork && backup.last_lsn <= (is_log ? b->first_lsn : b->last_lsn);
}

std::vector<size_t> ImportedBackups::NeededFrom(size_t held) const {
	const size_t full = FullPassed(held);
	const auto &version = backups_[held];
	auto holds_one_of = [](const ImportedBackup &backup, const std::set<std::string> &files) {
		return std::any_of(backup.own.begin(), backup.own.end(),
						   [&](const std::string &file) { return files.count(file) > 0; });
	};
	const std::set<std::string> path(version.path.begin(), version.path.end());
	std::vector<size_t> needed;
	std::set<std::string> parts(version.parts.begin(), version.parts.end());
	for (size_t i = 0; i < backups_.size(); i++) {
		if (NeededAfter(full, backups_[i]) || holds_one_of(backups_[i], path)) {
			needed.push_back(i);
			parts.insert(backups_[i].parts.begin(), backups_[i].parts.end());
		}
	}
	for (size_t i = 0; i < backups_.size() && !parts.empty(); i++) {
		if (holds_one_of(backups_[i], parts)) {
			needed.push_back(i);
		}
	}
	// A differential's base, whatever full came between: a RESTORE of an older full makes it the base again.
	for (size_t n = 0, count = needed.size(); n < count; n++) {
		auto base = by_guid_.find(backups_[needed[n]].base);
		if (base != by_guid_.end()) {
			needed.push_back(base->second);
		}
	}
	std::sort(needed.begin(), needed.end());
	needed.erase(std::unique(needed.begin(), needed.end()), needed.end());
	return needed;
}

std::string ImportedBackups::OldestFileNeeded(const std::string &guid) const {
	auto at = by_guid_.find(StringUtil::Lower(guid));
	if (at != by_guid_.end()) {
		const auto needed = NeededFrom(at->second);
		// A file a needed version reads that is no backup seen (a filegroup's, or its logs before the version's full:
		// spec 101 E12, E15) may be older than them all, and nothing says when it was written: not known, then.
		// (A log version's second file may be a stripe's as well as an earlier log backup: not told apart.)
		std::set<std::string> seen;
		for (const auto &b : backups_) {
			seen.insert(b.own.begin(), b.own.end());
		}
		for (const auto i : needed) {
			const auto &b = backups_[i];
			if (!b.parts.empty() && ((b.kind == "log" && b.own.size() > 1) ||
									 std::any_of(b.parts.begin(), b.parts.end(),
												 [&](const std::string &file) { return !seen.count(file); }))) {
				return std::string();
			}
		}
		for (const auto i : needed) {
			if (!backups_[i].own.empty()) {
				return backups_[i].own.front();
			}
		}
	}
	return std::string();
}

namespace {

//! An object store's path, of which httpfs deletes many in one request.
bool IsObjectStorePath(const std::string &path) {
	for (const char *prefix : {"s3://", "s3a://", "s3n://", "gcs://", "gs://", "r2://"}) {
		if (StringUtil::StartsWith(path, prefix)) {
			return true;
		}
	}
	return false;
}

//! Which of `paths` are there. A remote file is looked for in its folder's listing, so that the files deleted by the
//! calls before, which the registry names for good, cost no request each.
std::vector<std::string> FilesThere(ClientContext &context, const std::vector<std::string> &paths) {
	auto &fs = FileSystem::GetFileSystem(context);
	std::map<std::string, std::set<std::string>> listed;
	std::set<std::string> not_listed;
	std::vector<std::string> there;
	for (const auto &path : paths) {
		if (!FileSystem::IsRemoteFile(path)) {
			if (fs.FileExists(path)) {
				there.push_back(path);
			}
			continue;
		}
		if (path.find('?') != std::string::npos) {
			there.push_back(path);	// a listing gives no path with its options (s3://…?s3_region=…)
			continue;
		}
		const auto slash = path.rfind('/');
		const auto folder = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
		if (!listed.count(folder) && !not_listed.count(folder)) {
			if (FileSystem::HasGlob(folder)) {
				not_listed.insert(folder);	// a listing would take its name for a pattern
			} else {
				try {
					auto &names = listed[folder];
					for (const auto &file : fs.GlobFiles(folder + "*", FileGlobOptions::ALLOW_EMPTY)) {
						names.insert(file.path);
					}
				} catch (InterruptException &) {
					throw;
				} catch (std::exception &) {
					listed.erase(folder);
					not_listed.insert(folder);	// a server that lists nothing (https): the file's open tells
				}
			}
		}
		if (not_listed.count(folder) || listed[folder].count(path)) {
			there.push_back(path);
		}
	}
	return there;
}

//! A backup set as its file has it.
ImportedBackup Described(const BackupSetHeader &set) {
	ImportedBackup b;
	b.guid = StringUtil::Lower(set.backup_set_guid.ToString());
	b.kind = BackupKindName(set.kind);
	b.copy_only = set.is_copy_only;
	b.fork = StringUtil::Lower(set.recovery_fork_id.ToString());
	const auto &f = set.backup_finish_date;
	if (Date::IsValid(f.year, f.month, f.day) && Time::IsValidTime(f.hour, f.minute, f.second, 0)) {
		b.finish_micros = Timestamp::GetEpochMicroSeconds(Timestamp::FromDatetime(
			Date::FromDate(f.year, f.month, f.day), Time::FromTime(f.hour, f.minute, f.second, 0)));
	}
	auto digits = [](const std::string &lsn) {
		return lsn.size() < 25 ? std::string(25 - lsn.size(), '0') + lsn : lsn;
	};
	b.first_lsn = digits(set.first_lsn.ToDecimal());
	b.last_lsn = digits(set.last_lsn.ToDecimal());
	return b;
}

//! The files kept for one reason, named in one WARNING.
void WarnKept(ApplySession &session, const char *function, const std::vector<std::string> &files, const char *why) {
	if (files.empty()) {
		return;
	}
	constexpr size_t NAMED = 5;
	std::string names;
	for (size_t i = 0; i < files.size() && i < NAMED; i++) {
		names += (i ? ", " : "") + files[i];
	}
	if (files.size() > NAMED) {
		names += " and " + std::to_string(files.size() - NAMED) + " more";
	}
	session.Warn(StringUtil::Format("%s: kept: %s: %s", function, names, why));
}

}  // namespace

std::vector<DoneFile> FilesDone(ClientContext &context, ApplySession &session, const LakeTarget &lake,
								const int64_t *older_than, const char *function) {
	const ImportedBackups own(session, lake, function);
	std::vector<ImportedBackups> imports;  // every import of the lake: a file may be another's too
	for (const auto &parent : session.ImportParents(lake.catalog, REGISTRY_SCHEMA)) {
		imports.emplace_back(session, LakeTarget(lake.catalog, parent), function);
	}
	auto young = [&](const ImportedBackup &b) {
		return older_than && (b.finish_micros == ImportedBackup::NO_FINISH || b.finish_micros >= *older_than);
	};
	// From the registries alone: the files that may go.
	std::map<std::string, bool> done;
	for (const auto &b : own.Backups()) {
		for (const auto &file : b.path) {
			done.emplace(file, true);
		}
	}
	for (const auto &import : imports) {
		for (const auto &b : import.Backups()) {
			if (!import.Needs(b) && !young(b)) {
				continue;
			}
			for (const auto &file : b.own) {
				auto at = done.find(file);
				if (at != done.end()) {
					at->second = false;
				}
			}
		}
	}
	for (auto &file : done) {
		file.second = file.second && std::none_of(imports.begin(), imports.end(), [&](const ImportedBackups &import) {
						  return import.NeedsUnseen(file.first);
					  });
	}
	std::vector<std::string> candidates;
	for (const auto &file : done) {
		if (file.second) {
			candidates.push_back(file.first);
		}
	}
	// What they hold now: every backup set in them is one an import of its database has seen, or read a version from,
	// and none needs.
	std::map<std::string, int64_t> files;
	std::map<std::string, std::set<std::string>> files_of;	// a set's, in more than one when striped or copied
	std::set<std::string> kept_sets, read;
	std::vector<std::string> unread, unseen;
	const auto there = FilesThere(context, candidates);
	for (const auto &file : ReadFileSets(context, there)) {
		read.insert(file.path);
		bool goes = file.unread.empty();
		if (!goes) {
			unread.push_back("\"" + file.path + "\" (" + file.unread + ")");
		}
		int64_t finish = ImportedBackup::NO_FINISH;
		bool seen_all = true;
		for (const auto &header : file.sets) {
			auto set = Described(header);
			files_of[set.guid].insert(file.path);
			const auto family = StringUtil::Lower(header.family_guid.ToString());
			bool seen = false;
			for (const auto &import : imports) {
				const auto *b = import.Find(set.guid);
				if (b || import.Family() == family) {
					goes = goes && !import.Needs(b ? *b : set) && (b || !import.NeedsNamesake(file.path));
				}
				// Beside others in the file, which of them a version was read from is not recorded.
				seen = seen || b ||
					   (import.Family() == family && file.sets.size() == 1 && import.ReadFrom(file.path, set));
			}
			goes = goes && !young(set);
			finish = std::max(finish, set.finish_micros);
			seen_all = seen_all && seen;
		}
		if (!seen_all && file.unread.empty()) {
			unseen.push_back("\"" + file.path + "\"");
			goes = false;
		}
		if (goes) {
			files[file.path] = finish;
		} else {
			for (const auto &set : file.sets) {
				kept_sets.insert(StringUtil::Lower(set.backup_set_guid.ToString()));
			}
		}
	}
	// ReadFileSets leaves out a file that is gone, and httpfs says so of one it could not reach too.
	for (const auto &path : there) {
		if (IsObjectStorePath(path) && path.find('?') == std::string::npos && read.insert(path).second) {
			unread.push_back("\"" + path + "\" (it could not be opened)");
		}
	}
	// A file that says no more what it held: by the registry, a file kept or there. One deleted before holds back none.
	for (const auto &b : own.Backups()) {
		for (const auto &file : b.own) {
			if (!done[file] || read.count(file)) {
				files_of[b.guid].insert(file);
			}
		}
		// The stripes of a base that is no version by itself.
		for (size_t base = 0; base < b.bases.size(); base++) {
			for (const auto &file : b.bases[base]) {
				if (!own.Owns(file) && (!done[file] || read.count(file))) {
					files_of["base " + std::to_string(base) + " of " + b.guid].insert(file);
				}
			}
		}
	}
	// A striped backup's files go together, a file of several sets with all of theirs.
	for (bool changed = true; changed;) {
		changed = false;
		for (const auto &set : files_of) {
			const bool kept = kept_sets.count(set.first) > 0 ||
							  std::any_of(set.second.begin(), set.second.end(),
										  [&](const std::string &file) { return !files.count(file); });
			for (const auto &file : set.second) {
				changed = (kept && files.erase(file) > 0) || changed;
			}
		}
	}
	WarnKept(session, function, unread, "not read, so what it holds is not known");
	WarnKept(
		session, function, unseen,
		"it holds a backup that is no version of an import in this lake (written over the one it held, appended to "
		"it, or one of several in the file)");
	std::vector<DoneFile> result;
	for (const auto &file : files) {
		result.push_back({file.first, file.second});
	}
	std::sort(result.begin(), result.end(), [](const DoneFile &a, const DoneFile &b) {
		return std::tie(a.finish_micros, a.path) < std::tie(b.finish_micros, b.path);
	});
	return result;
}

std::vector<DoneFile> RemoveDone(ClientContext &context, ApplySession &session, const std::vector<DoneFile> &files,
								 const char *function) {
	auto &fs = FileSystem::GetFileSystem(context);
	vector<string> batch;
	for (const auto &file : files) {
		if (IsObjectStorePath(file.path)) {
			batch.push_back(file.path);
		}
	}
	bool batch_gone = false;
	try {
		if (!batch.empty()) {
			fs.RemoveFiles(batch);
			batch_gone = true;
		}
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &) {
		// It says so of the request, not of each file: one by one below. Deleting an object again is no error.
	}
	std::vector<DoneFile> gone;
	std::string error;
	std::vector<std::string> left;
	for (const auto &file : files) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		try {
			if (batch_gone && IsObjectStorePath(file.path)) {
				// done
			} else if (FileSystem::IsRemoteFile(file.path)) {
				// Not TryRemoveFile: over a network its FileExists takes any failure for "not there".
				fs.RemoveFile(file.path);
			} else {
				fs.TryRemoveFile(file.path);  // one recorded under two paths is gone by the second
			}
			gone.push_back(file);
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			left.push_back("\"" + file.path + "\"");
			error = error.empty() ? ErrorData(ex).RawMessage() : error;
		}
	}
	if (gone.empty() && !left.empty()) {
		throw IOException("%s: no file could be deleted: %s", function, error);
	}
	const auto why = "could not be deleted (" + error + ")";
	WarnKept(session, function, left, why.c_str());
	return gone;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
