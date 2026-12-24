// Spec 090 C6: a folder of backups attached once (ATTACH ... (TYPE mssql_backup, history true)) looks for new, changed
// and gone files on its own, at a transaction's first touch once cache_ttl seconds passed since it last did. Which
// files such a check takes, what it warns of, and what a transaction reads across one.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "backup/backup_opened.hpp"
#include "duckdb.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/open_file_info.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "mssql_extension.hpp"

using namespace duckdb;
using namespace duckdb::mssql::backup;

namespace fs = std::filesystem;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

const std::string DIR = "test/data/backup/";
const std::string SHAPES = DIR + "chain_shapes/";

std::string InLiteral(const std::string &text) {
	std::string out;
	for (const char ch : text) {
		out += ch;
		if (ch == '\'') {
			out += ch;
		}
	}
	return out;
}

int64_t ScalarInt(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		std::cout << "  query failed: " << result->GetError() << std::endl;
		return -1;
	}
	auto chunk = result->Fetch();
	return chunk && chunk->size() == 1 ? chunk->GetValue(0, 0).GetValue<int64_t>() : -1;
}

//! Past the TTL of 1 second the catalogs here are attached with.
void PassTtl() {
	std::this_thread::sleep_for(std::chrono::milliseconds(1100));
}

//! `path` last modified `seconds` ago.
void Aged(const fs::path &path, int seconds) {
	fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::seconds(seconds));
}

//! A backup copied in and finished long ago, as a check takes at once.
void CopyOld(const std::string &from, const fs::path &to) {
	fs::copy_file(from, to, fs::copy_options::overwrite_existing);
	Aged(to, 3600);
}

//! The first `length` bytes of `from` written over those of `to`, whose size and time stay.
void WriteOverHead(const std::string &from, const fs::path &to, size_t length) {
	const auto time = fs::last_write_time(to);
	std::vector<char> head(length);
	std::ifstream(from, std::ios::binary).read(head.data(), static_cast<std::streamsize>(length));
	{
		std::fstream out(to, std::ios::binary | std::ios::in | std::ios::out);
		out.write(head.data(), static_cast<std::streamsize>(length));
	}
	fs::last_write_time(to, time);
}

//! The middle half of `path` zeros, as a copy written out of order leaves it: it lists, and does not read.
void Hollow(const fs::path &path) {
	const auto size = fs::file_size(path);
	const std::vector<char> zeros(size / 2, 0);
	{
		std::fstream out(path, std::ios::binary | std::ios::in | std::ios::out);
		out.seekp(static_cast<std::streamoff>(size / 4));
		out.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
	}
	Aged(path, 1800);
}

struct Folder {
	Folder(DuckDB &db, const std::string &name)
		: path(fs::temp_directory_path() /
			   ("mssql_backup_" + name + std::to_string(reinterpret_cast<uintptr_t>(&db)))) {
		fs::remove_all(path);
		fs::create_directories(path);
	}
	~Folder() {
		std::error_code ignored;
		fs::remove_all(path, ignored);
	}
	std::string Glob() const {
		return InLiteral((path / "*.[bt][ar][kn]").string());
	}
	fs::path path;
};

//! DuckDB's external file cache emptied: SetEnabled(false) drops every block.
void ClearFileCache(Connection &con) {
	con.Query("SET enable_external_file_cache = false");
	con.Query("SET enable_external_file_cache = true");
}

const std::string STORE = "s3://discovery-store";

//! An object store over a local folder: STORE + a local path. Its listing gives each object's ETag, size and time, and
//! an open's version tag is another thing than that ETag, as a GCS object's generation is.
struct StoreState {
	std::atomic<int> lists{0};
	std::atomic<int> opens{0};
	std::atomic<int> asked{0};	// FileExists
	std::atomic<bool> etags{true};
};

class StoreHandle : public FileHandle {
public:
	StoreHandle(FileSystem &fs, const string &path, FileOpenFlags flags, unique_ptr<FileHandle> local_p)
		: FileHandle(fs, path, flags), local(std::move(local_p)) {}
	void Close() override {
		local->Close();
	}
	unique_ptr<FileHandle> local;
};

class StoreFS : public FileSystem {
public:
	explicit StoreFS(StoreState &state) : state_(state) {}

	bool CanHandleFile(const string &path) override {
		return path.compare(0, STORE.size(), STORE) == 0;
	}
	std::string GetName() const override {
		return "StoreFS";
	}
	unique_ptr<FileHandle> OpenFile(const string &path, FileOpenFlags flags,
									optional_ptr<FileOpener> opener = nullptr) override {
		state_.opens++;
		auto local = local_.OpenFile(Local(path), FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS);
		return make_uniq<StoreHandle>(*this, path, flags, std::move(local));
	}
	vector<OpenFileInfo> Glob(const string &path, FileOpener *opener = nullptr) override {
		state_.lists++;
		vector<OpenFileInfo> found;
		for (const auto &file : local_.Glob(Local(path))) {
			OpenFileInfo object(STORE + file.path);
			auto info = make_shared_ptr<ExtendedOpenFileInfo>();
			auto handle = local_.OpenFile(file.path, FileFlags::FILE_FLAGS_READ);
			const auto time = local_.GetLastModifiedTime(*handle);
			if (state_.etags) {
				info->options["etag"] = Value("\"" + std::to_string(time.value) + "\"");
			}
			info->options["file_size"] = Value::UBIGINT(static_cast<uint64_t>(local_.GetFileSize(*handle)));
			info->options["last_modified"] = Value::TIMESTAMP(time);
			object.extended_info = std::move(info);
			found.push_back(std::move(object));
		}
		return found;
	}
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		handle.Cast<StoreHandle>().local->Read(buffer, static_cast<idx_t>(nr_bytes), location);
	}
	int64_t GetFileSize(FileHandle &handle) override {
		return static_cast<int64_t>(handle.Cast<StoreHandle>().local->GetFileSize());
	}
	timestamp_t GetLastModifiedTime(FileHandle &handle) override {
		return local_.GetLastModifiedTime(*handle.Cast<StoreHandle>().local);
	}
	string GetVersionTag(FileHandle &handle) override {
		return "generation:" + std::to_string(GetLastModifiedTime(handle).value);
	}
	bool FileExists(const string &path, optional_ptr<FileOpener> opener = nullptr) override {
		state_.asked++;
		return local_.FileExists(Local(path));
	}
	bool OnDiskFile(FileHandle &handle) override {
		return false;
	}
	bool CanSeek() override {
		return true;
	}

private:
	static string Local(const string &path) {
		return path.substr(STORE.size());
	}

	StoreState &state_;
	LocalFileSystem local_;
};

}  // namespace

int main() {
	std::cout << "test_backup_discovery (spec 090 C6)" << std::endl;
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	Connection con(db);
	Connection other(db);
	con.Query("SET logging_storage = 'memory'");
	con.Query("SET logging_level = 'info'");
	con.Query("SET enable_logging = true");
	auto logged = [&](const std::string &level, const std::string &like) {
		return ScalarInt(con, "SELECT count(*) FROM duckdb_logs WHERE type <> 'QueryLog' AND log_level = '" + level +
								  "' AND message LIKE '" + like + "'");
	};
	auto attach = [&](const Folder &folder, const std::string &name, const std::string &options) {
		auto result = con.Query("ATTACH '" + folder.Glob() + "' AS " + name + " (TYPE mssql_backup, history true" +
								options + ")");
		Check(!result->HasError(), name + " attached" + (result->HasError() ? ": " + result->GetError() : ""));
	};
	auto versions = [&](Connection &c, const std::string &name) {
		return ScalarInt(c, "SELECT count(*) FROM " + name + ".snapshots()");
	};

	std::cout << "new files" << std::endl;
	{
		Folder folder(db, "new_");
		CopyOld(DIR + "full.bak", folder.path / "a_full.bak");
		attach(folder, "b", ", cache_ttl 1");
		attach(folder, "never", ", cache_ttl 0");
		attach(folder, "later", "");
		con.Query("PREPARE head AS SELECT count(*) FROM b.items");
		Check(ScalarInt(con, "EXECUTE head") == 2000, "the full's rows");
		CopyOld(DIR + "diff.bak", folder.path / "b_diff.bak");
		PassTtl();
		Check(ScalarInt(con, "SELECT count(*) FROM b.items") == 2500,
			  "past the TTL the next statement reads the differential put in, with no refresh");
		Check(ScalarInt(con, "EXECUTE head") == 2500, "and so does a statement prepared before it");
		Check(versions(con, "b") == 2 && versions(con, "never") == 1 && versions(con, "later") == 1,
			  "cache_ttl 0 looks for nothing, and the setting's 300 seconds have not passed");
		con.Query("SET GLOBAL mssql_backup_cache_ttl = 1");
		Check(versions(con, "later") == 2 && versions(con, "never") == 1,
			  "the setting is read at every check, cache_ttl over it");
		con.Query("RESET GLOBAL mssql_backup_cache_ttl");

		// Modified a moment ago: taken once that is a minute ago.
		fs::copy_file(DIR + "log.trn", folder.path / "c_log.trn");
		Aged(folder.path / "c_log.trn", 5);
		PassTtl();
		Check(versions(con, "b") == 2 && logged("INFO", "%c_log.trn%modified a moment ago%") == 1,
			  "a file modified seconds ago waits, with an INFO");
		PassTtl();
		Check(versions(con, "b") == 2,
			  "at a second check seconds later too, a backup's file standing still for longer");
		Aged(folder.path / "c_log.trn", 61);
		PassTtl();
		Check(versions(con, "b") == 3, "and is taken once nothing modified it for a minute");
		fs::copy_file(DIR + "full_xpress.bak", folder.path / "d_copy.bak");
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('b')") == 4, "a refresh takes one at once");
		Check(logged("WARNING", "%") == 0, "nothing of all this is a WARNING");

		fs::remove(folder.path / "d_copy.bak");
		fs::remove(folder.path / "c_log.trn");
		PassTtl();
		Check(versions(con, "b") == 2, "files removed: their versions go");
		for (const char *name : {"b", "never", "later"}) {
			con.Query(std::string("DETACH ") + name);
		}
	}

	std::cout << "files a check leaves out" << std::endl;
	{
		con.Query("CALL truncate_duckdb_logs()");
		Folder folder(db, "left_");
		CopyOld(DIR + "full.bak", folder.path / "a_full.bak");
		CopyOld(DIR + "diff.bak", folder.path / "b_diff.bak");
		attach(folder, "b", ", cache_ttl 1");
		Check(ScalarInt(con, "SELECT count(*) FROM b.items") == 2500, "the differential's rows");
		CopyOld(DIR + "log.trn", folder.path / "c_log.trn");
		fs::resize_file(folder.path / "c_log.trn", fs::file_size(folder.path / "c_log.trn") / 2);
		Aged(folder.path / "c_log.trn", 3600);
		PassTtl();
		Check(versions(con, "b") == 2, "a file cut short is no version");
		PassTtl();
		Check(versions(con, "b") == 2 && logged("WARNING", "%c_log.trn%not read as a backup%") == 1,
			  "and is warned of once, not at every check");
		fs::remove(folder.path / "c_log.trn");

		// BACKUP ... WITH INIT over a file: another backup's start, its own old end, its size and (here) time as they
		// were.
		WriteOverHead(DIR + "full_xpress.bak", folder.path / "b_diff.bak", 64 * 1024);
		PassTtl();
		Check(versions(con, "b") == 1 && ScalarInt(con, "SELECT count(*) FROM b.items") == 2000 &&
				  logged("WARNING", "%b_diff.bak%") >= 1,
			  "a file written over in place, its size and time unchanged: its version goes, named");
		CopyOld(DIR + "diff.bak", folder.path / "b_diff.bak");
		PassTtl();
		Check(ScalarInt(con, "SELECT count(*) FROM b.items") == 2500, "and comes back with a whole file");

		// Replaced by another backup a moment ago.
		fs::copy_file(DIR + "full_xpress.bak", folder.path / "b_diff.bak", fs::copy_options::overwrite_existing);
		Aged(folder.path / "b_diff.bak", 5);
		PassTtl();
		Check(versions(con, "b") == 1 && logged("WARNING", "%b_diff.bak%written over a moment ago%") == 1,
			  "a file replaced seconds ago: its old version goes, the new backup waits");
		Aged(folder.path / "b_diff.bak", 61);
		PassTtl();
		Check(versions(con, "b") == 2, "and is a version once it has settled");
		con.Query("DETACH b");
	}

	std::cout << "a file whose time tells nothing" << std::endl;
	{
		// Its time ahead of the clock: taken once the checks have found it the same for a minute.
		Folder folder(db, "ahead_");
		CopyOld(DIR + "full.bak", folder.path / "a_full.bak");
		const std::vector<std::string> paths = {(folder.path / "*.bak").string()};
		con.BeginTransaction();
		auto &context = *con.context;
		const auto attached = ReadBackupHistory(context, paths, nullptr, false);
		fs::copy_file(DIR + "diff.bak", folder.path / "b_diff.bak");
		Aged(folder.path / "b_diff.bak", -7200);
		auto check = ReadBackupHistory(context, paths, &attached, true);
		Check(check.versions.size() == 1 && check.sighted.size() == 1, "new: waits");
		check.sighted[0].since -= 30 * Interval::MICROS_PER_SEC;
		auto next = ReadBackupHistory(context, paths, &check, true);
		Check(next.versions.size() == 1 && next.sighted.size() == 1 && next.sighted[0].since == check.sighted[0].since,
			  "the same for 30 seconds: waits, since the first sight of it");
		next.sighted[0].since -= 31 * Interval::MICROS_PER_SEC;
		Check(ReadBackupHistory(context, paths, &next, true).versions.size() == 2, "for a minute: taken");
		next.sighted[0].size--;
		Check(ReadBackupHistory(context, paths, &next, true).versions.size() == 1, "grown since: waits anew");
		con.Commit();
	}

	std::cout << "a set being appended" << std::endl;
	{
		con.Query("CALL truncate_duckdb_logs()");
		Folder folder(db, "append_");
		const auto file = folder.path / "sets.bak";
		CopyOld(DIR + "sets/sets_comp.bak", file);
		attach(folder, "b", ", recovery true, cache_ttl 1");
		const auto all = versions(con, "b");
		Check(all > 1, "a compressed file of several sets");
		fs::resize_file(file, fs::file_size(file) + 4 * 1024 * 1024);
		PassTtl();
		Check(versions(con, "b") == all && logged("WARNING", "%") == 0,
			  "a set being appended to it: the sets it held stay versions, with no WARNING");
		Check(ScalarInt(con, "SELECT snapshot_id FROM b.snapshots() WHERE is_default") == all &&
				  con.Query("SELECT count(*) FROM b.sys.sysschobjs")->HasError(),
			  "the default too, refused until the file is whole: no older state read in its place");
		CopyOld(DIR + "sets/sets_comp.bak", file);
		PassTtl();
		Check(versions(con, "b") == all, "and are read once it is whole");
		con.Query("DETACH b");
	}

	std::cout << "a backup that lists and does not read" << std::endl;
	{
		con.Query("CALL truncate_duckdb_logs()");
		const std::string fulls = DIR + "chain_fulls/";
		Folder bad(db, "bad_");
		auto folder_file = [&](const std::string &name) { return bad.path / name; };
		// Its middle zeros, as a copy written out of order leaves it.
		auto damaged = [&](const std::string &name) {
			const auto to = folder_file(name);
			CopyOld(fulls + name, to);
			const auto size = fs::file_size(to);
			const std::vector<char> zeros(size / 2, 0);
			{
				std::fstream out(to, std::ios::binary | std::ios::in | std::ios::out);
				out.seekp(static_cast<std::streamoff>(size / 4));
				out.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
			}
			Aged(to, 3600);
		};
		CopyOld(fulls + "cf_full1.bak", folder_file("cf_full1.bak"));
		CopyOld(fulls + "cf_log1.trn", folder_file("cf_log1.trn"));
		attach(bad, "b", ", recovery true, cache_ttl 1");
		auto rows = [&]() { return ScalarInt(con, "SELECT count(*) FROM b.dbo.h"); };
		const auto at_log1 = rows();
		Check(at_log1 != ScalarInt(con, "SELECT count(*) FROM b.dbo.h AT (VERSION => 1)"),
			  "the log backup's state is not the full's");
		attach(bad, "future", ", recovery true, cache_ttl 1, snapshot_time TIMESTAMP '2100-01-01'");
		damaged("cf_log2.trn");
		PassTtl();
		Check(
			rows() == at_log1 && versions(con, "b") == 3 && logged("WARNING", "%latest version, 3, is not read%") == 1,
			"a damaged log backup: the state before it stays the default, not the full's");
		CopyOld(fulls + "cf_log2.trn", folder_file("cf_log2.trn"));
		PassTtl();
		const auto at_log2 = rows();
		Check(at_log2 == ScalarInt(con, "SELECT count(*) FROM b.dbo.h AT (VERSION => 3)"), "whole: the default");
		damaged("cf_full2.bak");
		CopyOld(DIR + "chain_shapes/csh_log1.trn", folder_file("stray.trn"));
		PassTtl();
		Check(rows() == at_log2 && versions(con, "b") == 4 && logged("WARNING", "%stray.trn%left out%") == 1,
			  "a damaged full: the others are taken, the newest that reads the default");
		Check(versions(con, "future") == 4 && ScalarInt(con, "SELECT count(*) FROM future.dbo.h") == at_log2,
			  "under a snapshot_time the files do not reach yet too");
		con.Query("DETACH future");
		attach(bad, "again", ", recovery true");
		Check(ScalarInt(con, "SELECT count(*) FROM again.dbo.h") == at_log2, "and an ATTACH of them chooses alike");
		con.Query("DETACH again");
		con.Query("CALL truncate_duckdb_logs()");
		PassTtl();
		Check(rows() == at_log2 && logged("WARNING", "%") == 0, "each said once");
		con.Query("DETACH b");
	}

	std::cout << "a latest version that reads later, no file changed" << std::endl;
	{
		con.Query("CALL truncate_duckdb_logs()");
		Folder folder(db, "later_");
		CopyOld(DIR + "tde_tail/tde_tail_full.bak", folder.path / "tde_tail_full.bak");
		// The committed test-only certificate; the folder is a temporary one, so no SCOPE.
		const std::string secret =
			"CREATE SECRET discovery_cert (TYPE mssql_backup_key, CERTIFICATE 'test/data/backup/tde_tail/"
			"sample_tde_cert.cer', PRIVATE_KEY 'test/data/backup/tde_tail/sample_tde_cert.pvk', PASSWORD 'test-only "
			"sample key 087!')";
		Check(!con.Query(secret)->HasError(), "the certificate's secret");
		attach(folder, "b", ", recovery true, cache_ttl 1");
		auto latest = [&]() { return ScalarInt(con, "SELECT snapshot_id FROM b.snapshots() WHERE is_default"); };
		con.Query("DROP SECRET discovery_cert");
		CopyOld(DIR + "tde_tail/tde_tail_log.trn", folder.path / "tde_tail_log.trn");
		PassTtl();
		Check(versions(con, "b") == 2 && latest() == 1 && logged("WARNING", "%latest version, 2, is not read%") == 1,
			  "a log backup whose key no secret holds: the version before it");
		PassTtl();
		Check(latest() == 1 && logged("WARNING", "%latest version, 2, is not read%") == 1, "tried again, said once");
		con.Query(secret);
		PassTtl();
		Check(latest() == 2, "its secret back: the default at the next check");
		con.Query("DETACH b");
	}

	std::cout << "a hole in the chain" << std::endl;
	{
		con.Query("CALL truncate_duckdb_logs()");
		Folder folder(db, "hole_");
		for (const char *f : {"csh_full1.bak", "csh_log1.trn", "csh_log2.trn", "csh_log3.trn"}) {
			CopyOld(SHAPES + f, folder.path / f);
		}
		attach(folder, "b", ", recovery true, cache_ttl 1");
		const auto rows = ScalarInt(con, "SELECT count(*) FROM b.dbo.made");
		Check(versions(con, "b") == 4 && rows > 0, "a full and three log backups");
		fs::rename(folder.path / "csh_log2.trn", folder.path / "away");
		PassTtl();
		Check(versions(con, "b") == 2 && logged("WARNING", "%csh_log3.trn%left out%") == 1,
			  "a log backup away: the versions from it on go, the later one named");
		PassTtl();
		Check(versions(con, "b") == 2 && logged("WARNING", "%csh_log3.trn%left out%") == 1, "said once");
		fs::rename(folder.path / "away", folder.path / "csh_log2.trn");
		PassTtl();
		Check(versions(con, "b") == 4 && ScalarInt(con, "SELECT count(*) FROM b.dbo.made") == rows,
			  "the file back: all of them again");
		con.Query("DETACH b");
	}

	std::cout << "a snapshot_time in the last backup's own second" << std::endl;
	{
		// The full finished at 22:54:28, a finish having no fraction: whether it holds 28.9 is known once a log backup
		// after it is there (review of #901).
		Folder folder(db, "second_");
		CopyOld(SHAPES + "csh_full1.bak", folder.path / "csh_full1.bak");
		attach(folder, "b", ", recovery true, cache_ttl 1, snapshot_time TIMESTAMP '2026-12-20 22:54:28.9'");
		Check(ScalarInt(con, "SELECT count(*) FROM b.dbo.h") == 2000, "the full's rows");
		CopyOld(SHAPES + "csh_log1.trn", folder.path / "csh_log1.trn");
		PassTtl();
		Check(ScalarInt(con, "SELECT count(*) FROM b.dbo.h") == 1979,
			  "the state at the time, once its log backup is there");
		con.Query("CALL truncate_duckdb_logs()");
		fs::remove(folder.path / "csh_log1.trn");
		PassTtl();
		Check(ScalarInt(con, "SELECT count(*) FROM b.dbo.h") == 2000 &&
				  logged("WARNING", "%no longer among its files%") == 1,
			  "and that log backup gone: the latest, with a WARNING");
		con.Query("DETACH b");
	}

	std::cout << "a transaction's view" << std::endl;
	{
		Folder folder(db, "view_");
		CopyOld(DIR + "full.bak", folder.path / "a_full.bak");
		attach(folder, "b", ", cache_ttl 1");
		con.Query("BEGIN");
		Check(ScalarInt(con, "SELECT count(*) FROM b.items") == 2000, "a transaction reads the full");
		CopyOld(DIR + "diff.bak", folder.path / "b_diff.bak");
		PassTtl();
		Check(ScalarInt(other, "SELECT count(*) FROM b.items") == 2500, "another reads the differential put in");
		Check(ScalarInt(con, "SELECT count(*) FROM b.items") == 2000 && versions(con, "b") == 1 &&
				  ScalarInt(con, "SELECT count(*) FROM mssql_backup_scan('b', 'dbo', 'items')") == 2000,
			  "the first keeps its versions, past the TTL and another's check");
		// Its version leaves the folder and the catalog: what it read stays its own.
		fs::copy_file(DIR + "full_xpress.bak", folder.path / "a_xpress.bak");
		fs::remove(folder.path / "b_diff.bak");
		Aged(folder.path / "a_full.bak", 100);
		Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('b')") == 2, "another refreshes");
		Check(versions(con, "b") == 1, "and after another's refresh");
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('b')") == 2 && versions(con, "b") == 2,
			  "its own refresh is seen by its next statement");
		con.Query("COMMIT");
		// What it read stays its own, no longer among the catalog's versions: here two fulls of the same names.
		con.Query("BEGIN");
		Check(ScalarInt(con, "SELECT count(*) FROM b.items AT (VERSION => 1)") == 2000,
			  "a transaction reads version 1");
		fs::rename(folder.path / "a_full.bak", folder.path / "renamed.bak");
		fs::create_hard_link(folder.path / "renamed.bak", folder.path / "a_full.old");
		Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('b')") == 2, "its file renamed, a refresh");
		fs::rename(folder.path / "a_full.old", folder.path / "a_full.bak");
		Check(ScalarInt(con, "SELECT count(*) FROM b.items AT (VERSION => 1)") == 2000,
			  "it still reads it under its old name");
		con.Query("COMMIT");
		con.Query("DETACH b");

		// Several connections past the TTL at once.
		attach(folder, "p", ", cache_ttl 3");
		CopyOld(DIR + "diff.bak", folder.path / "b_diff.bak");
		con.Query("CALL truncate_duckdb_logs()");
		std::this_thread::sleep_for(std::chrono::milliseconds(3100));
		std::vector<std::thread> threads;
		std::vector<int64_t> read(8, -1);
		for (size_t i = 0; i < read.size(); i++) {
			threads.emplace_back([&, i]() {
				Connection mine(db);
				read[i] = ScalarInt(mine, "SELECT count(*) FROM p.items");
			});
		}
		for (auto &t : threads) {
			t.join();
		}
		bool either = true;
		for (const auto n : read) {
			either = either && (n == 2000 || n == 2500);
		}
		Check(either, "eight connections at a check: each reads the versions before it or after");
		Check(logged("INFO", "the check for new backups: p%") == 1, "one of them made the check");
		con.Query("DETACH p");

		// A check under way in some connections while another detaches the catalog.
		bool sound = true;
		std::atomic<int> answered{0};
		for (int round = 0; round < 3; round++) {
			fs::remove(folder.path / "b_diff.bak");
			attach(folder, "d", ", cache_ttl 1");
			CopyOld(DIR + "diff.bak", folder.path / "b_diff.bak");
			PassTtl();
			std::vector<std::thread> readers;
			std::vector<std::string> wrong(4);
			std::atomic<int> started{0};
			std::atomic<int> done{0};
			for (size_t i = 0; i < wrong.size(); i++) {
				readers.emplace_back([&, i]() {
					Connection mine(db);
					started++;
					for (int n = 0; n < 20; n++) {
						auto result = mine.Query("SELECT count(*) FROM d.items");
						if (result->HasError()) {
							// Detached: the name is unknown from here on.
							if (result->GetError().find("does not exist") == std::string::npos) {
								wrong[i] = result->GetError();
							}
							break;
						}
						const auto count = result->Fetch()->GetValue(0, 0).GetValue<int64_t>();
						if (count != 2000 && count != 2500) {
							wrong[i] = std::to_string(count) + " rows";
						}
						answered++;
					}
					done++;
				});
			}
			// As the check begins, and in the last round once one of them has read.
			const int before = answered;
			while (started < static_cast<int>(wrong.size()) || (round == 2 && answered == before)) {
				if (done == static_cast<int>(wrong.size())) {
					break;	// each failed: told below
				}
				std::this_thread::yield();
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(round * 3));
			sound = !other.Query("DETACH d")->HasError() && sound;
			for (auto &t : readers) {
				t.join();
			}
			for (const auto &w : wrong) {
				if (!w.empty()) {
					std::cout << "  " << w << std::endl;
					sound = false;
				}
			}
		}
		Check(sound && answered > 0, "a DETACH beside a check: whole answers, then an unknown name");
	}

	std::cout << "numbers that move" << std::endl;
	{
		const std::string fulls = DIR + "chain_fulls/";
		Folder folder(db, "moved_");
		for (const char *f : {"cf_full2.bak", "cf_log3.trn", "cf_diff2.bak"}) {
			CopyOld(fulls + f, folder.path / f);
		}
		attach(folder, "b", ", recovery true, cache_ttl 1");
		Check(versions(con, "b") == 3, "a full, a log backup and a differential");
		con.Query("CALL truncate_duckdb_logs()");
		CopyOld(fulls + "cf_log4.trn", folder.path / "cf_log4.trn");
		PassTtl();
		Check(versions(con, "b") == 4 && logged("WARNING", "%other numbers%") == 0, "a newer one moves no number");
		CopyOld(fulls + "cf_full1.bak", folder.path / "cf_full1.bak");
		PassTtl();
		Check(versions(con, "b") == 5 && logged("WARNING", "%other numbers: 1-4 are now 2-5.%") == 1,
			  "an older full arrives: a WARNING says how the numbers moved");
		PassTtl();
		Check(versions(con, "b") == 5 && logged("WARNING", "%other numbers%") == 1, "said once");
		fs::remove(folder.path / "cf_full1.bak");
		PassTtl();
		Check(versions(con, "b") == 4 && logged("WARNING", "%other numbers: 2-5 are now 1-4.%") == 1,
			  "the oldest full deleted: and back");
		con.Query("DETACH b");
	}

	std::cout << "none of the new files' versions read" << std::endl;
	{
		// Its only full written over by a damaged one: header and trailer whole, the pages between zeros.
		Folder folder(db, "none_");
		CopyOld(DIR + "full.bak", folder.path / "a_full.bak");
		attach(folder, "b", ", cache_ttl 1");
		const auto rows = ScalarInt(con, "SELECT count(*) FROM b.items");
		con.Query("CALL truncate_duckdb_logs()");
		Hollow(folder.path / "a_full.bak");
		int failed = 0;
		// Tried at checks 1, 2 and 4; between them its files are not opened again.
		for (int check = 1; check <= 4; check++) {
			PassTtl();
			versions(con, "b");
			failed = static_cast<int>(logged("INFO", "%none of its versions is read%"));
			const int tries[] = {1, 2, 2, 3};
			Check(failed == tries[check - 1],
				  "check " + std::to_string(check) + ": tried " + std::to_string(failed) + " times");
		}
		Check(logged("WARNING", "%could not be checked for new backups%") == 1, "one WARNING over them");
		CopyOld(DIR + "full.bak", folder.path / "a_full.bak");
		Aged(folder.path / "a_full.bak", 7200);
		PassTtl();
		Check(ScalarInt(con, "SELECT count(*) FROM b.items") == rows, "written anew: read at the next check");
		con.Query("DETACH b");
	}

	std::cout << "a folder that is not there" << std::endl;
	{
		con.Query("CALL truncate_duckdb_logs()");
		Folder folder(db, "gone_");
		CopyOld(DIR + "full.bak", folder.path / "a_full.bak");
		attach(folder, "b", ", cache_ttl 1");
		attach(folder, "huge", ", cache_ttl 9223372036854775807");
		const auto away = folder.path.string() + "_away";
		fs::rename(folder.path, away);
		PassTtl();
		Check(versions(con, "b") == 1, "its versions stay listed");
		PassTtl();
		Check(versions(con, "b") == 1 && logged("WARNING", "%could not be checked for new backups%") == 1,
			  "with one WARNING over two checks");
		Check(con.Query("CALL mssql_backup_refresh('b')")->HasError(), "a refresh fails");
		fs::rename(away, folder.path);
		CopyOld(DIR + "diff.bak", folder.path / "b_diff.bak");
		PassTtl();
		Check(versions(con, "b") == 2, "the folder back: checked again");
		Check(versions(con, "huge") == 1, "a cache_ttl of any size is no check before it");
		fs::rename(folder.path, away);
		PassTtl();
		versions(con, "b");
		fs::rename(away, folder.path);
		Check(!con.Query("CALL mssql_backup_refresh('b')")->HasError(), "a refresh once it is back again");
		fs::rename(folder.path, away);
		PassTtl();
		versions(con, "b");
		Check(logged("WARNING", "%could not be checked for new backups%") == 3, "away anew: warned of anew");
		fs::rename(away, folder.path);
		con.Query("DETACH huge");
		con.Query("DETACH b");
	}

	std::cout << "an object store" << std::endl;
	{
		StoreState store;
		FileSystem::GetFileSystem(*db.instance).RegisterSubSystem(make_uniq<StoreFS>(store));
		Folder folder(db, "store_");
		const std::string fulls = DIR + "chain_fulls/";
		for (const char *f : {"cf_full1.bak", "cf_log1.trn", "cf_log2.trn"}) {
			CopyOld(fulls + f, folder.path / f);
		}
		auto attached = con.Query("ATTACH '" + STORE + folder.Glob() +
								  "' AS s (TYPE mssql_backup, history true, recovery true, cache_ttl 1)");
		Check(!attached->HasError(), "attached" + (attached->HasError() ? ": " + attached->GetError() : ""));
		// What one check asks the store: a query of the versions alone, which opens nothing of its own.
		auto check = [&](int count, int opens, const std::string &what) {
			store.lists = store.opens = store.asked = 0;
			PassTtl();
			const auto now = versions(con, "s");
			Check(now == count && store.lists == 1 && store.opens == opens && store.asked == 0,
				  what + ": " + std::to_string(now) + " versions, " + std::to_string(store.lists) + " listings, " +
					  std::to_string(store.opens) + " opens, " + std::to_string(store.asked) + " files asked for");
		};
		check(3, 0, "nothing changed: one listing");
		check(3, 0, "and again");
		const auto rows = ScalarInt(con, "SELECT count(*) FROM s.dbo.h");
		Check(rows > 0, "read, its objects' version tags not the listing's ETags");
		// A log backup of another chain, listed after the others: opened alone, left out by the history.
		CopyOld(SHAPES + "csh_log1.trn", folder.path / "stray.trn");
		store.lists = store.opens = 0;
		PassTtl();
		Check(versions(con, "s") == 3 && store.opens == 1, "a new object: opened alone");
		fs::remove(folder.path / "stray.trn");
		check(3, 0, "gone: nothing opened");
		// The same bytes put again: another time and ETag, so read again, and the others not.
		Aged(folder.path / "cf_log2.trn", 1800);
		store.opens = 0;
		PassTtl();
		Check(versions(con, "s") == 3 && store.opens > 0 && store.opens <= 4,
			  "an object put again: opened, and the state over it");
		Check(ScalarInt(con, "SELECT count(*) FROM s.dbo.h") == rows, "the same rows");
		check(3, 0, "then nothing again");
		store.opens = 0;
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('s')") == 3 && store.asked == 1,
			  "a refresh asks whether the pattern is a file's name");
		// With the cache not validated an open may answer for an object replaced since: the listing is not trusted
		// then.
		con.Query(
			"ATTACH '" + STORE + folder.Glob() +
			"' AS u (TYPE mssql_backup, history true, recovery true, cache_ttl 1, validate_external_file_cache false)");
		store.opens = 0;
		PassTtl();
		Check(versions(con, "u") == 3 && store.opens == 0, "not validated: its files are the cache's");
		ClearFileCache(con);
		PassTtl();
		Check(versions(con, "u") == 3 && store.opens == 3, "and asked again once the cache is empty");
		con.Query("DETACH u");
		// A listing with no ETag tells nothing: every object is opened, as before.
		store.etags = false;
		check(3, 3, "no ETag listed: each opened");
		check(3, 3, "at every check");
		con.Query("DETACH s");
	}

	std::cout << "versions not read for a while" << std::endl;
	{
		Folder folder(db, "idle_");
		CopyOld(DIR + "full.bak", folder.path / "a_full.bak");
		CopyOld(DIR + "diff.bak", folder.path / "b_diff.bak");
		attach(folder, "b", ", cache_ttl 1");
		auto first = [&](Connection &c) { return ScalarInt(c, "SELECT count(*) FROM b.items AT (VERSION => 1)"); };
		auto last = [&](Connection &c) { return ScalarInt(c, "SELECT count(*) FROM b.items"); };
		auto let_go = [&](int n) {
			return logged("INFO", "b: the catalogs of " + std::to_string(n) + " versions%let go");
		};
		// Each count from an emptied log: a slow machine may make a check between two reads.
		auto pass = [&]() {
			con.Query("CALL truncate_duckdb_logs()");
			PassTtl();
			return versions(con, "b");
		};
		Check(first(con) == 2000 && last(con) == 2500, "both versions read");
		con.Query("PREPARE p AS SELECT count(*) FROM b.items AT (VERSION => 1)");
		Check(pass() == 2 && let_go(1) == 1, "past the TTL the first's catalog goes, the default's stays");
		Check(first(con) == 2000 && last(con) == 2500 && ScalarInt(con, "EXECUTE p") == 2000,
			  "built again when read, by a prepared statement too");
		// One a transaction holds stays while it is open.
		other.Query("BEGIN");
		Check(first(other) == 2000, "a transaction reads the first");
		Check(pass() == 2 && logged("INFO", "%let go") == 0, "it stays, past the TTL");
		Check(first(other) == 2000, "the transaction reads on");
		other.Query("COMMIT");
		// Not while the folder is away: nothing could be built again.
		const auto away = folder.path.string() + "_away";
		fs::rename(folder.path, away);
		Check(pass() == 2 && logged("INFO", "%let go") == 0, "none while the folder is away");
		fs::rename(away, folder.path);
		Check(pass() == 2 && let_go(1) == 1, "it goes once the transaction has ended");
		con.Query("DEALLOCATE p");
		con.Query("DETACH b");
		attach(folder, "b", ", cache_ttl 0");
		con.Query("CALL truncate_duckdb_logs()");
		Check(first(con) == 2000, "cache_ttl 0");
		PassTtl();
		Check(last(con) == 2500 && logged("INFO", "%let go") == 0, "nothing goes");
		con.Query("DETACH b");
	}

	std::cout << "the option" << std::endl;
	{
		auto refused = [&](const std::string &options, const std::string &why) {
			auto result = con.Query("ATTACH '" + DIR + "full.bak' AS x (TYPE mssql_backup, " + options + ")");
			const bool said = result->HasError() && result->GetError().find(why) != std::string::npos;
			Check(said, options + " refused: " + why);
			con.Query("DETACH DATABASE IF EXISTS x");
		};
		refused("cache_ttl 5", "goes with history");
		refused("history true, cache_ttl -1", "0 or more");
		refused("history true, cache_ttl 'soon'", "0 or more");
		Check(con.Query("SET GLOBAL mssql_backup_cache_ttl = -1")->HasError(), "a negative setting refused");
		auto text = con.Query("ATTACH '" + DIR + "full.bak' AS x (TYPE mssql_backup, history true, cache_ttl '5')");
		Check(!text->HasError(), "a string that is a number taken");
	}

	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
