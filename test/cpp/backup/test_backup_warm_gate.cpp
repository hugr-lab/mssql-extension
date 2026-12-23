// Spec 097 task 5, the second review of #725: where the open's warm-ups and side-by-side reads run.
//
// Through a remote file system of the test's own -- s3://fake/<local path> over local files (s3:// makes DuckDB call
// it remote, so its external file cache serves it), its version tag, last-modified time and freshness deadline set by
// each case; s3://fake-untagged/ gives neither validator -- counting its reads and the most in flight at once:
// - ByteSource::KeepsReads answers as DuckDB's CachingFileHandle decides (CanUseCache, private);
// - StatementWarmUpsPay asks every binding in scope, a differential's full (`also`) too;
// - FetchEdges fetches nothing one after another or for a file nothing keeps;
// - a pass mapped by its headers is read one range at a time under max_threads 1 or DuckDB's threads 1, and through
//   DuckDB's cache one request at a time (a range ends at its cache block);
// - the model warms the partitioning tables where sysclsobjs lists a partition scheme, not where it lists none;
// - a sweep (spec 097 task 6) under max_threads 1 fetches one cache block at a time;
// - WarmUnits' second round runs after a sweep (the review of #736); the automatic sweep end to end -- the extension's
//   sweeper at the open and at a later statement, the rows the local file's --, an interrupt it raises ending the open,
//   and no explicit sweep of a remote file whose reads nothing keeps (the second review of #736);
// - WarmSystemTables reads nothing where the gate says no, and none of its errors escapes: the first that is no
//   format error, I/O or interrupt is logged (RunWarmUp -> ReportWarmUpErrors -> LogWarmUpError);
// - a plan's deserialized open reads one range at a time under max_threads := 1;
// - LogWarmUpError logs what is no format error, I/O or interrupt;
// - a file read in order (spec 097 task 5, a log tail) is read ahead in two waves: each piece fetched once, side by
//   side, never more than two waves past the reads, nothing left running when it goes early; not where nothing keeps
//   the reads, under max_threads 1 or DuckDB's threads 1, nor for a local file; a log backup's records and
//   transactions read remotely as the local file's;
// - a remote file is opened once a statement (spec 090 C3's speed-ups, PR 3): every later open takes the kept handle,
//   the next statement opens anew; a failed open is asked once, given to the first open of its path, then asked again;
//   nothing kept of a local file, a pattern, a history's listing or outside a statement.

#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_files.hpp"
#include "backup/backup_iam.hpp"
#include "backup/backup_open_pass.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_pass_search.hpp"
#include "backup/backup_scan_function.hpp"
#include "backup/backup_system_tables.hpp"
#include "duckdb.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "mssql_extension.hpp"

using namespace duckdb;
using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

const std::string DIR = "test/data/backup/";
const std::string TAGGED = "s3://fake/";
const std::string UNTAGGED = "s3://fake-untagged/";

//! What the fake remote file system answers, and what it counts.
struct RemoteState {
	std::atomic<bool> etag{true};
	std::atomic<bool> mtime{false};
	std::atomic<int> delay_ms{0};
	//! 1: a read refused (not I/O); 2: an I/O error; 3: the bytes read corrupted (a format error after them).
	std::atomic<int> fail{0};
	std::atomic<int64_t> reads{0};
	std::atomic<int> in_flight{0};
	std::atomic<int> most{0};
	std::mutex lock;
	optional<timestamp_t> valid_until;
	std::map<std::string, int> opens;	// asked by path, a failed one too
	std::set<std::string> unreachable;	// their opens fail

	int Opens(const std::string &path) {
		std::lock_guard<std::mutex> guard(lock);
		return opens[path];
	}
	void Reach(const std::string &path, bool reachable) {
		std::lock_guard<std::mutex> guard(lock);
		if (reachable) {
			unreachable.erase(path);
		} else {
			unreachable.insert(path);
		}
	}
	void ForgetOpens() {
		std::lock_guard<std::mutex> guard(lock);
		opens.clear();
	}
	void Reset() {
		reads = 0;
		most = 0;
	}
	void SetValidUntil(optional<timestamp_t> until) {
		std::lock_guard<std::mutex> guard(lock);
		valid_until = until;
	}
};

class FakeHandle : public FileHandle {
public:
	FakeHandle(FileSystem &fs, const string &path, FileOpenFlags flags, unique_ptr<FileHandle> local_p)
		: FileHandle(fs, path, flags), local(std::move(local_p)) {}
	void Close() override {
		local->Close();
	}
	unique_ptr<FileHandle> local;
};

class FakeRemoteFS : public FileSystem {
public:
	explicit FakeRemoteFS(RemoteState &state) : state_(state) {}

	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, TAGGED) || StringUtil::StartsWith(path, UNTAGGED);
	}
	std::string GetName() const override {
		return "FakeRemoteFS";
	}
	unique_ptr<FileHandle> OpenFile(const string &path, FileOpenFlags flags,
									optional_ptr<FileOpener> opener = nullptr) override {
		{
			std::lock_guard<std::mutex> guard(state_.lock);
			state_.opens[path]++;
			if (state_.unreachable.count(path)) {
				throw IOException("fake remote: out of reach");
			}
		}
		auto local = local_.OpenFile(Local(path), FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_PARALLEL_ACCESS);
		return make_uniq<FakeHandle>(*this, path, flags, std::move(local));
	}
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		const int now = ++state_.in_flight;
		int most = state_.most.load();
		while (now > most && !state_.most.compare_exchange_weak(most, now)) {
		}
		if (state_.delay_ms > 0) {
			std::this_thread::sleep_for(std::chrono::milliseconds(state_.delay_ms.load()));
		}
		state_.reads++;
		state_.in_flight--;
		if (state_.fail == 1) {
			throw InvalidInputException("fake remote: a refused read");
		}
		if (state_.fail == 2) {
			throw IOException("fake remote: an I/O error");
		}
		handle.Cast<FakeHandle>().local->Read(buffer, static_cast<idx_t>(nr_bytes), location);
		if (state_.fail == 3) {
			std::memset(buffer, 0x5A, static_cast<size_t>(nr_bytes));
		}
	}
	int64_t GetFileSize(FileHandle &handle) override {
		return static_cast<int64_t>(handle.Cast<FakeHandle>().local->GetFileSize());
	}
	timestamp_t GetLastModifiedTime(FileHandle &handle) override {
		return Tagged(handle) && state_.mtime ? Timestamp::FromEpochSeconds(1700000000) : timestamp_t(0);
	}
	string GetVersionTag(FileHandle &handle) override {
		return Tagged(handle) && state_.etag ? "\"v1\"" : "";
	}
	optional<timestamp_t> GetCacheValidUntil(FileHandle &handle) override {
		std::lock_guard<std::mutex> guard(state_.lock);
		return Tagged(handle) ? state_.valid_until : optional<timestamp_t>();
	}
	bool FileExists(const string &filename, optional_ptr<FileOpener> opener = nullptr) override {
		return local_.FileExists(Local(filename));
	}
	bool OnDiskFile(FileHandle &handle) override {
		return false;
	}
	bool CanSeek() override {
		return true;
	}

private:
	static string Local(const string &path) {
		return StringUtil::StartsWith(path, TAGGED) ? path.substr(TAGGED.size()) : path.substr(UNTAGGED.size());
	}
	static bool Tagged(FileHandle &handle) {
		return StringUtil::StartsWith(handle.path, TAGGED);
	}

	RemoteState &state_;
	LocalFileSystem local_;
};

void Run(Connection &con, const std::string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		std::cout << "  query failed: " << sql << ": " << result->GetError() << std::endl;
		failures++;
	}
}

//! DuckDB's external file cache emptied: SetEnabled(false) drops every block.
void ClearCache(Connection &con) {
	Run(con, "SET enable_external_file_cache = false");
	Run(con, "SET enable_external_file_cache = true");
}

bool GateNo() {
	return false;
}
bool ThrowingSink(std::exception_ptr) {
	throw std::runtime_error("the log failed");
}
bool GateYes() {
	return true;
}

// Sweepers for WarmUnits' second round (the review of #736), each counting the reads from where it is asked: what
// the second round reads.
ClientContext *sweep_context = nullptr;
RemoteState *sweep_state = nullptr;
int64_t reads_at_sweep = -1;
bool DeclineSweep(const PageIndex &, const std::vector<ExtentId> &) {
	reads_at_sweep = sweep_state->reads.load();
	return false;
}
//! A sweep said to have taken place, none of the index's passes swept: as where only another's was (a stripe's other
//! family under the half, a differential's own pass over its full).
bool SweepElsewhere(const PageIndex &, const std::vector<ExtentId> &) {
	reads_at_sweep = sweep_state->reads.load();
	return true;
}
//! Every searched pass swept.
bool SweepAll(const PageIndex &index, const std::vector<ExtentId> &) {
	const bool swept = SweepSearchedPasses(*sweep_context, index);
	reads_at_sweep = sweep_state->reads.load();
	return swept;
}

//! The extension's sweeper, noting an interrupt raised inside it (the second review of #736).
bool interrupt_in_sweeper = false;
bool WatchedWherePays(const PageIndex &index, const std::vector<ExtentId> &wanted) {
	try {
		return SweepWherePays(index, wanted);
	} catch (InterruptException &) {
		interrupt_in_sweeper = true;
		throw;
	}
}

//! Spec 097 task 10 (5): a sweeper that declines, counting the asks that name extents and the last one's size.
std::atomic<int> asks_with_extents{0};
size_t last_wanted = 0;
bool DecliningSweeper(const PageIndex &, const std::vector<ExtentId> &wanted) {
	if (!wanted.empty()) {
		asks_with_extents++;
		last_wanted = wanted.size();
	}
	return false;
}

//! Spec 097 task 10 (5): the extension's sweeper for asks that name extents (a scan's), declining a statement's open
//! (what was read: none named), counting those it swept.
std::atomic<int> scan_sweeps{0};
bool ScanOnlySweeper(const PageIndex &index, const std::vector<ExtentId> &wanted) {
	if (wanted.empty()) {
		return false;
	}
	const bool swept = SweepWherePays(index, wanted);
	scan_sweeps += swept ? 1 : 0;
	return swept;
}

// A pass of 64 KB groups of 8 KB units after a prefix, as test_backup_open_pass builds them.
constexpr size_t PREFIX = 1000;

std::vector<uint8_t> PassFile(size_t groups) {
	std::vector<uint8_t> file(PREFIX, 0xEE);
	file.push_back(0);
	file.push_back(0);
	for (size_t g = 0; g < groups; g++) {
		for (uint32_t k = 0; k < 8; k++) {
			std::vector<uint8_t> unit(8192, 0);
			unit[0] = 1;
			unit[1] = 1;
			const uint32_t page = static_cast<uint32_t>(g) * 8 + k;
			for (int i = 0; i < 4; i++) {
				unit[32 + i] = (page >> (8 * i)) & 0xFF;
			}
			unit[36] = 1;
			file.insert(file.end(), unit.begin(), unit.end());
		}
	}
	file.insert(file.end(), 300, 0xEE);
	return file;
}

BootstrapTables Bootstrap(const OpenedPages &pages) {
	Page boot;
	pages.store->ReadLive(1, 9, boot, "the test");
	return ReadBootstrapTables(*pages.store, ReadBootPage(boot));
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

//! What `in_statement()`'s bind runs: C++ inside a statement, where the opened files are kept.
std::function<void(ClientContext &)> in_statement;

unique_ptr<FunctionData> InStatementBind(ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &types,
										 vector<Identifier> &names) {
	types.push_back(LogicalType::BIGINT);
	names.emplace_back("n");
	in_statement(context);
	return nullptr;
}

void InStatementExecute(ClientContext &, TableFunctionInput &, DataChunk &) {}

}  // namespace

int main() {
	std::cout << "Where the open's warm-ups pay (spec 097 task 5, the second review of #725)" << std::endl;
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	RemoteState state;
	FileSystem::GetFileSystem(*db.instance).RegisterSubSystem(make_uniq<FakeRemoteFS>(state));
	Connection con(db);
	auto &context = *con.context;
	Run(con, "SET threads = 4");
	const std::string local = DIR + "full.bak";
	const std::string remote = TAGGED + local;

	// ByteSource::KeepsReads, as CachingFileHandle::CanUseCache decides.
	{
		auto keeps = [&](const std::string &path) {
			auto source = ByteSource::Open(context, {path});
			return source->KeepsReads(context, 0);
		};
		Check(keeps(local), "a local file's reads are kept (the OS's page cache)");
		Check(keeps(remote), "a remote file with an ETag: kept by the external file cache");
		Check(!keeps(UNTAGGED + local), "a remote file with neither an ETag nor a last-modified time: not kept");
		state.etag = false;
		state.mtime = true;
		Check(keeps(remote), "a last-modified time validates it as an ETag does");
		state.mtime = false;
		state.SetValidUntil(Timestamp::FromEpochMicroSeconds(
			Timestamp::GetEpochMicroSeconds(Timestamp::GetCurrentTimestamp()) + Interval::MICROS_PER_HOUR));
		Check(keeps(remote), "a freshness deadline ahead keeps a file with no validator");
		state.etag = true;
		state.SetValidUntil(Timestamp::FromEpochMicroSeconds(
			Timestamp::GetEpochMicroSeconds(Timestamp::GetCurrentTimestamp()) - Interval::MICROS_PER_SEC));
		Check(!keeps(remote), "a freshness deadline passed: not kept, its ETag or not (max-age, Expires)");
		state.SetValidUntil(timestamp_t::ninfinity());
		Check(!keeps(remote), "reuse prohibited (no-store, private, Vary): not kept");
		state.SetValidUntil(optional<timestamp_t>());
		Run(con, "SET enable_external_file_cache = false");
		Check(!keeps(remote), "the external file cache off: a remote file's reads are not kept");
		Check(keeps(local), "the external file cache off: a local file's still are");
		Run(con, "SET enable_external_file_cache = true");
		Run(con, "SET validate_external_file_cache = 'NO_VALIDATION'");
		Check(keeps(UNTAGGED + local), "NO_VALIDATION: a file with no validator is served from the cache");
		Run(con, "SET validate_external_file_cache = 'VALIDATE_ALL'");
	}

	// StatementWarmUpsPay asks every binding in scope, a differential's full (`also`) included.
	{
		StatementFiles kept(context, ByteSource::Open(context, {DIR + "full.bak"}));
		StatementFiles unkept(context, ByteSource::Open(context, {UNTAGGED + DIR + "diff.bak"}));
		FileBinding full;
		full.backup = 1;
		full.files = &kept;
		full.file_of = {0};
		FileBinding diff;
		diff.backup = 2;
		diff.files = &unkept;
		diff.file_of = {0};
		diff.also = &full;
		{
			BindFiles bind(full);
			Check(StatementWarmUpsPay() && WarmUpsPay(), "a backup whose reads are kept: warm-ups pay");
			SerialSideBySide serial(true);
			Check(!WarmUpsPay(), "under max_threads 1 (SerialSideBySide): they do not");
		}
		{
			BindFiles bind(diff);
			Check(!StatementWarmUpsPay(), "a differential whose file nothing keeps: they do not");
		}
		FileBinding kept_diff;
		kept_diff.backup = 3;
		kept_diff.files = &kept;
		kept_diff.file_of = {0};
		FileBinding unkept_full;
		unkept_full.backup = 4;
		unkept_full.files = &unkept;
		unkept_full.file_of = {0};
		kept_diff.also = &unkept_full;
		{
			BindFiles bind(kept_diff);
			Check(!StatementWarmUpsPay(), "a differential kept over a full nothing keeps (also): they do not");
		}
		{
			BindFiles outer(unkept_full);
			BindFiles inner(full);
			Check(!StatementWarmUpsPay(), "an outer binding nothing keeps (a change listing's two backups): no");
		}
		Run(con, "SET threads = 1");
		{
			BindFiles bind(full);
			Check(!StatementWarmUpsPay(), "DuckDB's threads 1: they do not");
		}
		Run(con, "SET threads = 4");
		Check(!StatementWarmUpsPay(), "no files bound: they do not");
	}

	// FetchEdges: nothing one after another, nothing for a file nothing keeps.
	{
		ClearCache(con);
		StatementFiles files(context, ByteSource::Open(context, {remote}));
		state.Reset();
		files.FetchEdges({0});
		Check(state.reads > 0, "a kept remote file's head and tail fetched side by side (" +
								   std::to_string(state.reads.load()) + " reads)");
		ClearCache(con);
		StatementFiles serial_files(context, ByteSource::Open(context, {remote}));
		state.Reset();
		{
			SerialSideBySide serial(true);
			serial_files.FetchEdges({0});
		}
		Check(state.reads == 0, "under max_threads 1: nothing fetched ahead (the header reads fetch them in turn)");
		Run(con, "SET threads = 1");
		ClearCache(con);
		StatementFiles one_thread(context, ByteSource::Open(context, {remote}));
		state.Reset();
		one_thread.FetchEdges({0});
		Check(state.reads == 0, "DuckDB's threads 1: nothing fetched ahead");
		Run(con, "SET threads = 4");
		ClearCache(con);
		StatementFiles unkept(context, ByteSource::Open(context, {UNTAGGED + local}));
		state.Reset();
		unkept.FetchEdges({0});
		Check(state.reads == 0, "a remote file nothing keeps: nothing fetched ahead (it would be fetched twice)");
	}

	// A pass mapped by its headers: one range at a time under max_threads 1 or DuckDB's threads 1.
	{
		const char *tmp = std::getenv("TMPDIR");
		std::string dir = tmp ? tmp : "/tmp";
		while (dir.size() > 1 && dir.back() == '/') {
			dir.pop_back();
		}
		const std::string path = dir + "/mssql_backup_warm_gate_pass_" + std::to_string(getpid()) + ".bak";
		const size_t groups = 12;
		const auto bytes = PassFile(groups);
		{
			std::ofstream out(path, std::ios::binary);
			out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		}
		const uint64_t length = 2 + groups * 65536;
		Run(con, "SET enable_external_file_cache = false");	 // each range read through, none served from a block
		auto source = ByteSource::Open(context, {TAGGED + path});
		PassScanOptions one_group;
		one_group.range_bytes = 65536;
		state.delay_ms = 30;
		state.Reset();
		const auto side_by_side = BuildPassMapInRanges(context, *source, 0, PREFIX, length, 1, one_group);
		Check(state.most > 1,
			  "by default (threads 4) its ranges read side by side: " + std::to_string(state.most.load()) + " at once");
		state.Reset();
		PassMap serial;
		{
			SerialSideBySide scope(true);
			serial = BuildPassMapInRanges(context, *source, 0, PREFIX, length, 1, one_group);
		}
		Check(state.most == 1 && state.reads >= static_cast<int64_t>(groups),
			  "under max_threads 1 one range at a time: " + std::to_string(state.most.load()) + " at once, " +
				  std::to_string(state.reads.load()) + " reads");
		Check(serial.GroupCount() == side_by_side.GroupCount() && serial.ExtentCount() == side_by_side.ExtentCount(),
			  "the same map either way");
		Run(con, "SET threads = 1");
		state.Reset();
		BuildPassMapInRanges(context, *source, 0, PREFIX, length, 1, one_group);
		Check(state.most == 1, "under DuckDB's threads 1 one range at a time: " + std::to_string(state.most.load()));
		Run(con, "SET threads = 4");
		state.delay_ms = 0;
		Run(con, "SET enable_external_file_cache = true");

		// Through DuckDB's cache, with its default range (8 MiB): the cache fetches a range's blocks side by side, so
		// under max_threads 1 a range ends at the end of the cache block it starts in -- one request at a time (the
		// review of #733). A pass of 40 groups, 2.6 MB: two cache blocks.
		const size_t many = 40;
		const auto larger = PassFile(many);
		const std::string larger_path = dir + "/mssql_backup_warm_gate_blocks_" + std::to_string(getpid()) + ".bak";
		{
			std::ofstream out(larger_path, std::ios::binary);
			out.write(reinterpret_cast<const char *>(larger.data()), static_cast<std::streamsize>(larger.size()));
		}
		const uint64_t larger_length = 2 + many * 65536;
		auto cached = ByteSource::Open(context, {TAGGED + larger_path});
		state.delay_ms = 30;
		ClearCache(con);
		state.Reset();
		const auto by_blocks = BuildPassMapInRanges(context, *cached, 0, PREFIX, larger_length, 1);
		Check(state.most > 1, "through the cache by default its blocks are read side by side: " +
								  std::to_string(state.most.load()) + " at once");
		ClearCache(con);
		state.Reset();
		PassMap one_block;
		{
			SerialSideBySide scope(true);
			one_block = BuildPassMapInRanges(context, *cached, 0, PREFIX, larger_length, 1);
		}
		Check(state.most == 1 && state.reads >= 2,
			  "under max_threads 1 a range ends at its cache block: " + std::to_string(state.most.load()) +
				  " at once, " + std::to_string(state.reads.load()) + " reads");
		Check(one_block.GroupCount() == by_blocks.GroupCount() && one_block.ExtentCount() == by_blocks.ExtentCount(),
			  "the same map either way");
		// DuckDB's threads 1 does not shrink the ASYNC pool the cache fetches its blocks on.
		Run(con, "SET threads = 1");
		ClearCache(con);
		state.Reset();
		BuildPassMapInRanges(context, *cached, 0, PREFIX, larger_length, 1);
		Check(state.most == 1, "under DuckDB's threads 1 too: " + std::to_string(state.most.load()) + " at once");
		Run(con, "SET threads = 4");
		// The cache off: a read past a block is split alike, so a range is a block's bytes at most.
		Run(con, "SET enable_external_file_cache = false");
		auto uncached = ByteSource::Open(context, {TAGGED + larger_path});
		state.Reset();
		{
			SerialSideBySide scope(true);
			BuildPassMapInRanges(context, *uncached, 0, PREFIX, larger_length, 1);
		}
		Check(state.most == 1 && state.reads == 2, "the cache off, under max_threads 1: a block's bytes a range, " +
													   std::to_string(state.reads.load()) + " reads, " +
													   std::to_string(state.most.load()) + " at once");
		Run(con, "SET enable_external_file_cache = true");
		state.delay_ms = 0;
		std::remove(path.c_str());
		std::remove(larger_path.c_str());
	}

	// Spec 097 task 6: a sweep under max_threads 1 fetches its wave's cache blocks one after another (the review of
	// #733). A compressed sample in cache blocks of 256 KiB, so its pass takes a dozen: opened first and kept, the
	// file's cache then cleared, opened again under the setting -- the reads are the sweep's own. It sweeps all the
	// same.
	{
		Run(con, "SET external_file_cache_remote_max_block_size = 262144");
		ClearCache(con);
		const std::string json = TAGGED + DIR + "json/json_full.bak";
		{
			SerialSideBySide scope(true);  // no warm-up, no automatic sweep: the pass left unswept
			OpenBackupCatalog(context, {json});
		}
		ClearCache(con);
		Run(con, "SET mssql_backup_sweep = true");
		auto sweep_reads = [&](bool serial) {
			std::unique_ptr<OpenedCatalog> opened;
			state.delay_ms = 30;
			state.Reset();
			{
				SerialSideBySide scope(serial);
				opened = OpenBackupCatalog(context, {json});
			}
			state.delay_ms = 0;
			bool any = false;
			bool all = true;
			const PageIndex &index = opened->pages->index;
			for (size_t i = 0; i < index.PassCount(); i++) {
				if (index.Pass(i).Searched() && index.Pass(i).by_block) {
					any = true;
					all = all && index.Pass(i).search->Swept();
				}
			}
			return any && all;
		};
		const bool swept = sweep_reads(true);
		Check(swept && state.most == 1 && state.reads > 2, "a sweep under max_threads 1: its passes swept, " +
															   std::to_string(state.most.load()) + " read at once (" +
															   std::to_string(state.reads.load()) + " reads)");
		// The control: the same file under another key (the fake file system strips the "./"), kept unswept, then swept
		// by threads 4 -- its pieces side by side.
		const std::string control = TAGGED + "./" + DIR + "json/json_full.bak";
		Run(con, "SET mssql_backup_sweep = false");
		{
			SerialSideBySide scope(true);
			OpenBackupCatalog(context, {control});
		}
		ClearCache(con);
		Run(con, "SET mssql_backup_sweep = true");
		state.delay_ms = 30;
		state.Reset();
		OpenBackupCatalog(context, {control});
		state.delay_ms = 0;
		Check(state.most > 1, "the control, by threads 4: " + std::to_string(state.most.load()) + " at once (" +
								  std::to_string(state.reads.load()) + " reads)");
		Run(con, "SET mssql_backup_sweep = false");
		Run(con, "RESET external_file_cache_remote_max_block_size");
		ClearCache(con);
	}
	// Spec 097 task 10 (1): a large value's leaves read ahead of its walk, a page's values off row together, a
	// columnstore's off-row entries -- over cache blocks of 16 KiB, so the samples' values of 70-80 KB pass
	// the threshold (three blocks) -- give the rows the local file gives: heaps beside clustered columnstores of
	// incompressible varbinary(max) values, MS_XPRESS.
	{
		Run(con, "SET external_file_cache_remote_max_block_size = 16384");
		ClearCache(con);
		const std::string more = DIR + "columnstore/columnstore_more_full.bak";
		auto rows_of = [&](const std::string &path, const std::string &table) {
			auto result = con.Query("SELECT * FROM mssql_backup_scan('" + path + "', 'dbo', '" + table + "')");
			if (result->HasError()) {
				return std::string("error ") + result->GetError();
			}
			uint64_t rows = 0;
			uint64_t sum = 0;
			while (auto chunk = result->Fetch()) {
				for (idx_t r = 0; r < chunk->size(); r++) {
					rows++;
					std::string row;
					for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
						row += chunk->GetValue(c, r).ToString() + '\x1f';
					}
					sum += std::hash<std::string>()(row);
				}
			}
			return std::to_string(rows) + "/" + std::to_string(sum);
		};
		bool same = true;
		std::string said;
		for (const char *table : {"cs_rand_each_rows", "cs_rand_few_rows", "cs_rand_each", "cs_rand_few"}) {
			const std::string local = rows_of(more, table);
			const std::string remote = rows_of(TAGGED + more, table);
			same = same && local == remote && local.find("error") == std::string::npos;
			said += std::string(table) + "=" + remote + " ";
		}
		Check(same, "values past the threshold read ahead remotely, every row the local file's (" + said + ")");
		Run(con, "RESET external_file_cache_remote_max_block_size");
		ClearCache(con);
	}
	// Spec 097 task 10 (6): under max_threads 1 or DuckDB's threads 1 a read across several of DuckDB's cache blocks is
	// fetched a block at a time -- DuckDB fetches the blocks a read misses side by side, and with its cache off splits
	// a read longer than a block alike. The open's 2 MiB head of a compressed sample over cache blocks of 256 KiB, the
	// cache cleared, opened anew each time: one read at once under max_threads 1 with the cache and with it off, and
	// under threads 1; the control, by threads 4, more.
	{
		Run(con, "SET mssql_backup_cache = false");
		Run(con, "SET external_file_cache_remote_max_block_size = 262144");
		const std::string json = TAGGED + DIR + "json/json_full.bak";
		auto most_at_open = [&](bool serial, bool cache_on) {
			ClearCache(con);
			if (!cache_on) {
				Run(con, "SET enable_external_file_cache = false");
			}
			state.delay_ms = 30;
			state.Reset();
			{
				SerialSideBySide scope(serial);
				OpenBackupCatalog(context, {json});
			}
			state.delay_ms = 0;
			Run(con, "SET enable_external_file_cache = true");
			return state.most.load();
		};
		const int cached = most_at_open(true, true);
		const int uncached = most_at_open(true, false);
		const int control = most_at_open(false, true);
		const int control_uncached = most_at_open(false, false);
		Run(con, "SET threads = 1");
		const int one_thread = most_at_open(false, true);
		Run(con, "SET threads = 4");
		Check(cached == 1 && uncached == 1 && one_thread == 1 && control > 1 && control_uncached > 1,
			  "an open under max_threads 1 reads one request at a time over 256 KiB cache blocks (" +
				  std::to_string(cached) + " at once cached, " + std::to_string(uncached) + " with the cache off, " +
				  std::to_string(one_thread) + " under threads 1), the control by threads 4 " +
				  std::to_string(control) + " cached, " + std::to_string(control_uncached) + " with the cache off");
		Run(con, "RESET external_file_cache_remote_max_block_size");
		Run(con, "SET mssql_backup_cache = true");
		ClearCache(con);
	}

	// The model warms the partitioning tables where sysclsobjs lists a partition scheme (the second review of #725),
	// not where it lists none (the review of #733): the committed columnstore sample has one, full.bak none.
	{
		auto warm_list = [&](const std::string &file, bool texts, bool columnstore) {
			auto headers = OpenBackupHeaders(context, {file});
			auto pages = OpenBackupPages(context, *headers);
			const BootstrapTables tables = Bootstrap(*pages);
			return ModelWarmTables(ReadSystemTable(*pages->store, tables, "sysclsobjs"), texts, columnstore);
		};
		const auto scheme = warm_list(DIR + "columnstore/columnstore_full.bak", false, false);
		const auto none = warm_list(local, false, false);
		const auto all = warm_list(DIR + "columnstore/columnstore_full.bak", true, true);
		auto has = [](const std::vector<std::string> &list, const char *name) {
			return std::find(list.begin(), list.end(), name) != list.end();
		};
		Check(scheme.size() == 4 && has(scheme, "sysobjvalues") && has(scheme, "systypedsubobjs") &&
				  has(scheme, "syssingleobjrefs") && has(scheme, "sysiscols") && none.empty(),
			  "a partition scheme: its four tables warmed with the model's (" + std::to_string(scheme.size()) +
				  "); none: nothing more (" + std::to_string(none.size()) + ")");
		const std::vector<std::string> expected = {"sysobjvalues", "syscsrowgroups", "systypedsubobjs",
												   "syssingleobjrefs", "sysiscols"};
		Check(all == expected, "with the texts and a columnstore too: sysobjvalues once, then the rest");
	}

	// WarmSystemTables reads nothing where the gate says no.
	{
		ClearCache(con);
		auto headers = OpenBackupHeaders(context, {remote});
		auto pages = OpenBackupPages(context, *headers);
		const BootstrapTables tables = Bootstrap(*pages);
		const std::vector<std::string> names = {"sysobjvalues", "sysiscols", "syssingleobjrefs", "systypedsubobjs"};
		SetWarmUpGate(&GateNo);
		ClearCache(con);
		state.Reset();
		WarmSystemTables(*pages->store, tables, names);
		Check(state.reads == 0, "the gate says no: a warm-up reads nothing");
		SetWarmUpGate(&GateYes);
		ClearCache(con);
		state.Reset();
		WarmSystemTables(*pages->store, tables, names);
		Check(state.reads > 0,
			  "the gate says yes: the tables' units are read (" + std::to_string(state.reads.load()) + " reads)");

		// Its errors: none escapes; the first that is neither a format error nor I/O nor an interrupt is logged,
		// through the bound files' context (a binding of another backup: the store reads through its own files).
		Run(con, "SET enable_logging = true");
		Run(con, "SET logging_level = 'WARNING'");
		StatementFiles bound_files(context, ByteSource::Open(context, {local}));
		FileBinding other;
		other.backup = 99;
		other.files = &bound_files;
		other.file_of = {0};
		auto warm_failing = [&](int mode) {
			ClearCache(con);
			state.fail = mode;
			bool escaped = false;
			try {
				BindFiles bind(other);
				WarmSystemTables(*pages->store, tables, names);
			} catch (...) {
				escaped = true;
			}
			state.fail = 0;
			return !escaped;
		};
		auto logged = [&](const std::string &like) {
			return ScalarInt(con,
							 "SELECT count(*) FROM duckdb_logs WHERE log_level = 'WARNING' AND message LIKE '%a "
							 "warm-up gave up%" +
								 like + "%'");
		};
		Check(warm_failing(1) && logged("a refused read") == 1,
			  "a read refused under the warm-up: nothing escapes, logged once (" +
				  std::to_string(logged("a refused read")) + ")");
		Check(warm_failing(2) && logged("an I/O error") == 0,
			  "an I/O error under the warm-up: nothing escapes, not logged");
		const int64_t before = logged("");
		Check(warm_failing(3) && logged("") == before,
			  "a format error under the warm-up (its bytes corrupted): nothing escapes, not logged");
		ClearCache(con);
		Run(con, "SET enable_logging = false");
		SetWarmUpGate(&StatementWarmUpsPay);
	}

	// WarmUnits' second round once a sweep took place (the review of #736): the extents in a pass no sweep read are
	// warmed as with none; a swept pass's come from DuckDB's file cache, nothing fetched. A compressed sample under the
	// default layout (its pass searched by the container's blocks), opened anew each time.
	{
		sweep_context = &context;
		sweep_state = &state;
		const std::string sample = TAGGED + DIR + "json/json_full.bak";
		const std::vector<std::string> names = {"sysschobjs",	"syscolpars",	 "sysidxstats",		 "sysiscols",
												"sysobjvalues", "sysrowsets",	 "syssingleobjrefs", "systypedsubobjs",
												"sysclsobjs",	"sysscalartypes"};
		// The reads after the sweep was asked (the second round's), and whether every searched pass was swept.
		auto second_round = [&](PassSweeper sweeper, bool &all_swept) {
			auto headers = OpenBackupHeaders(context, {sample});
			OpenPagesOptions options;
			options.trust_layout = true;  // the default layout's search, by the container's blocks
			auto pages = OpenBackupPages(context, *headers, options);
			const BootstrapTables tables = Bootstrap(*pages);
			SetWarmUpGate(&GateYes);
			SetPassSweeper(sweeper);
			reads_at_sweep = -1;
			state.Reset();
			WarmSystemTables(*pages->store, tables, names);
			const int64_t reads = reads_at_sweep < 0 ? -1 : state.reads.load() - reads_at_sweep;
			SetPassSweeper(&SweepWherePays);
			SetWarmUpGate(&StatementWarmUpsPay);
			all_swept = true;
			bool any = false;
			const PageIndex &index = pages->index;
			for (size_t i = 0; i < index.PassCount(); i++) {
				if (index.Pass(i).Searched() && index.Pass(i).by_block) {
					any = true;
					all_swept = all_swept && index.Pass(i).search->Swept();
				}
			}
			all_swept = all_swept && any;
			return reads;
		};
		// The file's cache off: every read the second round makes reaches the file system.
		Run(con, "SET enable_external_file_cache = false");
		bool swept = false;
		const int64_t none = second_round(&DeclineSweep, swept);
		const int64_t elsewhere = second_round(&SweepElsewhere, swept);
		Check(none > 0 && elsewhere > 0, "a sweep elsewhere: the second round still warms this pass's extents (" +
											 std::to_string(elsewhere) + " reads; " + std::to_string(none) +
											 " with no sweep)");
		Run(con, "SET enable_external_file_cache = true");
		ClearCache(con);
		const int64_t all = second_round(&SweepAll, swept);
		Check(swept && all == 0, "every pass swept: the second round fetches nothing, its extents in the cache (" +
									 std::to_string(all) + " reads)");
		ClearCache(con);
	}

	// Spec 097 task 6's automatic sweep end to end (the second review of #736): the extension's own sweeper and gate
	// (SweepWherePays, StatementWarmUpsPay) asked by WarmUnits at a remote open of a compressed sample, and by a later
	// statement (SweepBuilt), the rows compared with the local file's; an interrupt it raises; an explicit sweep of a
	// remote file nothing keeps. The committed samples' catalogs fill most of their passes: the half is met at every
	// open (its gate is test_backup_sweep's).
	{
		const std::string json = DIR + "json/json_full.bak";
		// The searched passes of `index` swept, and how many there are.
		auto swept_of = [](const PageIndex &index, size_t &searched) {
			size_t swept = 0;
			searched = 0;
			for (size_t i = 0; i < index.PassCount(); i++) {
				if (index.Pass(i).Searched() && index.Pass(i).by_block) {
					searched++;
					swept += index.Pass(i).search->Swept() ? 1 : 0;
				}
			}
			return swept;
		};
		// Every user table's rows through mssql_backup_scan: its count and the sum of its rows' hashes.
		auto digest = [&](const std::string &path) {
			std::string out;
			for (const char *table : {"j_added", "j_corpus", "j_mod", "j_page", "j_row", "j_rows"}) {
				auto result = con.Query("SELECT * FROM mssql_backup_scan('" + path + "', 'dbo', '" + table + "')");
				if (result->HasError()) {
					out += std::string(table) + "=error " + result->GetError() + ";";
					continue;
				}
				uint64_t rows = 0;
				uint64_t sum = 0;
				while (auto chunk = result->Fetch()) {
					for (idx_t r = 0; r < chunk->size(); r++) {
						rows++;
						std::string row;
						for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
							row += chunk->GetValue(c, r).ToString() + '\x1f';
						}
						sum += std::hash<std::string>()(row);
					}
				}
				out += std::string(table) + "=" + std::to_string(rows) + "/" + std::to_string(sum) + ";";
			}
			return out;
		};
		const std::string expected = digest(json);
		size_t searched = 0;

		// The open sweeps by itself: the catalog's extents over half the pass's cache blocks (2 MiB, the default).
		Run(con, "SET mssql_backup_cache = false");	 // each open anew, so each sweeps
		ClearCache(con);
		auto opened = OpenBackupCatalog(context, {TAGGED + json});
		const size_t at_open = swept_of(opened->pages->index, searched);
		Check(searched > 0 && at_open == searched, "a remote open sweeps a compressed pass by itself (" +
													   std::to_string(at_open) + " of " + std::to_string(searched) +
													   " searched passes)");
		const std::string remote_rows = digest(TAGGED + json);
		Check(remote_rows == expected && expected.find("error") == std::string::npos,
			  "and every table's rows after it are the local file's (" + remote_rows + ")");

		// Spec 097 task 10 (5, A): a scan asks the automatic sweep with its own table's extents -- at a task's first
		// unit here (SetScanSweepAtFirstUnit: the sample's table is a unit or two), declined, so the pass stays unswept
		// and every scan asks --, the LOB units' only where it reads a large value (count(*) reads none; j_corpus's
		// json lies off row), and not under max_threads := 1. The share's threshold is test_backup_sweep's.
		SetScanSweepAtFirstUnit(true);
		Run(con, "SET mssql_backup_cache = true");
		ClearCache(con);
		SetPassSweeper(&DecliningSweeper);
		const std::string scanned = TAGGED + "./././././" + json;  // a key of its own in the opened-file cache
		Run(con, "SELECT count(*) FROM mssql_backup_tables('" + scanned + "')");
		const int before_scan = asks_with_extents.load();
		last_wanted = 0;
		Run(con, "SELECT count(*) FROM mssql_backup_scan('" + scanned + "', 'dbo', 'j_corpus')");
		const int by_count = asks_with_extents.load() - before_scan;
		const size_t in_row = last_wanted;
		last_wanted = 0;
		Run(con, "SELECT * FROM mssql_backup_scan('" + scanned + "', 'dbo', 'j_corpus')");
		const int by_all = asks_with_extents.load() - before_scan - by_count;
		const size_t with_off_row = last_wanted;
		Run(con, "SELECT count(*) FROM mssql_backup_scan('" + scanned + "', 'dbo', 'j_corpus', max_threads := 1)");
		const int serial = asks_with_extents.load() - before_scan - by_count - by_all;
		SetPassSweeper(&SweepWherePays);
		SetScanSweepAtFirstUnit(false);
		Check(by_count == 1 && by_all == 1 && in_row > 0 && with_off_row > in_row && serial == 0,
			  "a remote scan asks the automatic sweep with its table's extents (" + std::to_string(in_row) +
				  " in row for count(*), " + std::to_string(with_off_row) +
				  " with the values off row it reads), not under max_threads := 1 (" + std::to_string(serial) + "x)");

		// And the extension's own sweeper: the pass, left unswept by an open under max_threads 1 and kept, swept by the
		// scan's ask in the background while it reads, the rows the local file's.
		auto digest_of = [&](const std::string &path, const std::string &table) {
			auto result = con.Query("SELECT * FROM mssql_backup_scan('" + path + "', 'dbo', '" + table + "')");
			if (result->HasError()) {
				return std::string("error ") + result->GetError();
			}
			uint64_t rows = 0;
			uint64_t sum = 0;
			while (auto chunk = result->Fetch()) {
				for (idx_t r = 0; r < chunk->size(); r++) {
					rows++;
					std::string row;
					for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
						row += chunk->GetValue(c, r).ToString() + '\x1f';
					}
					sum += std::hash<std::string>()(row);
				}
			}
			return std::to_string(rows) + "/" + std::to_string(sum);
		};
		SetScanSweepAtFirstUnit(true);
		SetPassSweeper(&ScanOnlySweeper);
		Run(con, "SET mssql_backup_cache = true");
		ClearCache(con);
		const std::string swept_path = TAGGED + "./././././././" + json;  // a key of its own
		std::unique_ptr<OpenedCatalog> unswept;
		{
			SerialSideBySide scope(true);  // no warm-up, no automatic sweep
			unswept = OpenBackupCatalog(context, {swept_path});
		}
		size_t searched_before = 0;
		const size_t swept_before = swept_of(unswept->pages->index, searched_before);
		scan_sweeps = 0;
		const std::string remote_corpus = digest_of(swept_path, "j_corpus");
		size_t searched_after = 0;
		const size_t swept_after = swept_of(unswept->pages->index, searched_after);
		SetPassSweeper(&SweepWherePays);
		SetScanSweepAtFirstUnit(false);
		Check(searched_before > 0 && swept_before == 0 && scan_sweeps.load() == 1 && swept_after == searched_after &&
				  remote_corpus == digest_of(json, "j_corpus"),
			  "the scan's ask sweeps the kept pass in the background (" + std::to_string(swept_after) + " of " +
				  std::to_string(searched_after) + " swept), the rows the local file's");

		// A later statement sweeps by what the statements before read (SweepBuilt): the open left unswept under
		// max_threads 1 (no warm-up, no automatic sweep), kept by the opened-file cache; the later one builds no model,
		// whose warm-ups could ask too. The pass lies in two cache blocks, so the head's read covers half: this is the
		// wiring, the share's threshold test_backup_sweep's.
		Run(con, "SET mssql_backup_cache = true");
		ClearCache(con);
		const std::string kept = TAGGED + "././" + json;  // a key of its own in the opened-file cache
		std::unique_ptr<OpenedCatalog> first;
		{
			SerialSideBySide scope(true);
			first = OpenBackupCatalog(context, {kept});
		}
		const size_t first_swept = swept_of(first->pages->index, searched);
		auto later = OpenBackupCatalog(context, {kept}, false);
		const size_t later_swept = swept_of(later->pages->index, searched);
		Check(searched > 0 && first_swept == 0 && later_swept == searched,
			  "an open under max_threads 1 sweeps nothing (" + std::to_string(first_swept) +
				  "), the next statement's open sweeps it by what was read (" + std::to_string(later_swept) + " of " +
				  std::to_string(searched) + ")");
		Check(digest(kept) == expected, "and the rows after that sweep are the local file's");

		// An interrupt the automatic sweep raises ends the open: caught, the open went on reading as with no sweep.
		Run(con, "SET mssql_backup_cache = false");
		ClearCache(con);
		std::string other;
		bool interrupted = false;
		SetPassSweeper(&WatchedWherePays);
		interrupt_in_sweeper = false;
		context.Interrupt();
		try {
			OpenBackupCatalog(context, {TAGGED + json});
		} catch (InterruptException &) {
			interrupted = true;
		} catch (std::exception &e) {
			other = e.what();
		}
		context.ClearInterrupt();
		SetPassSweeper(&SweepWherePays);
		Check(interrupted && interrupt_in_sweeper, "an interrupt raised by the automatic sweep ends the open" +
													   (other.empty() ? std::string() : ": " + other));

		// An explicit sweep of a remote file whose reads nothing keeps is not run (it would read the pass whole, the
		// bytes kept by nothing), said once as a WARNING where the log takes it -- with logging off at the first open,
		// by the next statement once it is on --, not again after; a local file's still is.
		Run(con, "SET mssql_backup_cache = true");
		Run(con, "SET enable_external_file_cache = false");
		Run(con, "SET mssql_backup_sweep = true");
		const std::string uncached_path = TAGGED + "./././" + json;
		auto uncached = OpenBackupCatalog(context, {uncached_path});
		const size_t uncached_swept = swept_of(uncached->pages->index, searched);
		Check(searched > 0 && uncached_swept == 0,
			  "the setting, a remote file DuckDB's file cache does not keep: not swept (" +
				  std::to_string(uncached_swept) + " of " + std::to_string(searched) + ")");
		Run(con, "SET enable_logging = true");
		Run(con, "SET logging_level = 'WARNING'");
		auto again = OpenBackupCatalog(context, {uncached_path});
		auto third = OpenBackupCatalog(context, {uncached_path});
		const int64_t skip_logged = ScalarInt(con,
											  "SELECT count(*) FROM duckdb_logs WHERE log_level = 'WARNING' AND "
											  "message LIKE '%not swept: DuckDB''s external file cache%'");
		Check(skip_logged == 1 && again->opened.backup.get() == uncached->opened.backup.get() &&
				  third->opened.backup.get() == uncached->opened.backup.get(),
			  "said once as a WARNING, by the first statement with logging on, not by the next (" +
				  std::to_string(skip_logged) + ")");
		Run(con, "SET enable_logging = false");
		auto local_open = OpenBackupCatalog(context, {json});
		const size_t local_swept = swept_of(local_open->pages->index, searched);
		Check(searched > 0 && local_swept == searched, "the setting, a local file: swept all the same");
		Run(con, "SET mssql_backup_sweep = false");
		Run(con, "SET enable_external_file_cache = true");

		ClearCache(con);
	}

	// A plan's deserialized open (debug_verify_serializer reopens it; mssql_backup_cache off, so it reads) is one
	// read at a time under max_threads := 1, as the bind's is (the review of #725).
	{
		Run(con, "SET enable_external_file_cache = false");
		Run(con, "SET mssql_backup_cache = false");
		Run(con, "SET debug_verify_serializer = true");
		state.delay_ms = 20;
		auto scan = [&](int threads) {
			state.Reset();
			return ScalarInt(con, "SELECT count(*) FROM mssql_backup_scan('" + remote +
									  "', 'dbo', 'items', max_threads := " + std::to_string(threads) + ")");
		};
		const int64_t parallel_rows = scan(4);
		const int parallel_most = state.most;
		const int64_t serial_rows = scan(1);
		Check(parallel_most > 1, "max_threads := 4: the call reads side by side (" + std::to_string(parallel_most) +
									 " at once): the measure sees it");
		Check(state.most == 1 && serial_rows == parallel_rows && serial_rows > 0,
			  "max_threads := 1, the plan serialized and deserialized: one read at a time (" +
				  std::to_string(state.most.load()) + " at once, " + std::to_string(serial_rows) + " rows)");
		state.delay_ms = 0;
		Run(con, "SET debug_verify_serializer = false");
		Run(con, "SET mssql_backup_cache = true");
		Run(con, "SET enable_external_file_cache = true");
	}

	// LogWarmUpError: what is no format error, I/O or interrupt is logged, through the bound files' context.
	{
		Run(con, "SET enable_logging = true");
		Run(con, "SET logging_level = 'WARNING'");
		StatementFiles files(context, ByteSource::Open(context, {local}));
		FileBinding binding;
		binding.backup = 9;
		binding.files = &files;
		binding.file_of = {0};
		{
			BindFiles bind(binding);
			Check(LogWarmUpError(std::make_exception_ptr(InternalException("warm-up test: an internal error"))) &&
					  !LogWarmUpError(std::make_exception_ptr(IOException("warm-up test: an I/O error"))) &&
					  !LogWarmUpError(std::make_exception_ptr(InterruptException())) &&
					  !LogWarmUpError(std::make_exception_ptr(FormatError("warm-up test: damage"))) &&
					  LogWarmUpError(
						  std::make_exception_ptr(OutOfMemoryException("warm-up test: a refused reservation"))),
				  "LogWarmUpError says which it logged");
			// An I/O error first does not hide the error after it; a sink that throws fails nothing.
			ReportWarmUpErrors({std::make_exception_ptr(IOException("warm-up test: an I/O error first")),
								std::make_exception_ptr(InvalidInputException("warm-up test: after an I/O error")),
								std::make_exception_ptr(InvalidInputException("warm-up test: a third"))});
			// Windows that share a latch: an error that is not logged leaves it, the first logged sets it, and no
			// later window's is.
			std::atomic<bool> said{false};
			ReportWarmUpErrors({std::make_exception_ptr(IOException("warm-up test: an I/O error"))}, &said);
			Check(!said, "an error that is not logged leaves the latch");
			for (int window = 0; window < 3; window++) {
				ReportWarmUpErrors({std::make_exception_ptr(OutOfMemoryException("latched, a window's"))}, &said);
			}
			Check(said, "a logged error sets the latch");
			SetWarmUpErrorSink(&ThrowingSink);
			bool escaped = false;
			try {
				ReportWarmUpErrors({std::make_exception_ptr(InvalidInputException("warm-up test: unlogged"))});
			} catch (...) {
				escaped = true;
			}
			SetWarmUpErrorSink(&LogWarmUpError);
			Check(!escaped, "a sink that throws: nothing escapes ReportWarmUpErrors");
		}
		Check(!LogWarmUpError(std::make_exception_ptr(InternalException("warm-up test: no files bound"))),
			  "no files bound: nothing logged");
		const int64_t logged = ScalarInt(con,
										 "SELECT count(*) FROM duckdb_logs WHERE log_level = 'WARNING' AND message "
										 "LIKE '%a warm-up gave up%warm-up test%'");
		const int64_t internal = ScalarInt(con,
										   "SELECT count(*) FROM duckdb_logs WHERE message LIKE '%a warm-up gave "
										   "up%an internal error%'");
		const int64_t memory = ScalarInt(con,
										 "SELECT count(*) FROM duckdb_logs WHERE message LIKE '%a warm-up gave "
										 "up%a refused reservation%'");
		Check(ScalarInt(con,
						"SELECT count(*) FROM duckdb_logs WHERE message LIKE '%a warm-up gave up%latched, a "
						"window%'") == 1,
			  "an error of every window is logged once");
		const int64_t after_io = ScalarInt(con,
										   "SELECT count(*) FROM duckdb_logs WHERE message LIKE '%a warm-up gave "
										   "up%after an I/O error%'");
		const int64_t third = ScalarInt(con,
										"SELECT count(*) FROM duckdb_logs WHERE message LIKE '%a warm-up gave "
										"up%a third%'");
		Check(logged == 3 && internal == 1 && memory == 1,
			  "an internal error and a refused reservation logged, I/O and an interrupt not (" +
				  std::to_string(logged) + " logged)");
		Check(after_io == 1 && third == 0, "a warm-up's errors: the first that is not I/O logged, and only it");
		Run(con, "SET enable_logging = false");
	}

	// Spec 097 task 5: a file read in order (a log tail) read ahead in two waves, held in DuckDB's external file cache.
	{
		const std::string name = "bulk_logged/bl_log_bulk.trn";	 // 1.29 MB: 20 pieces of 64 KiB
		const std::string trn = TAGGED + DIR + name;
		const uint64_t piece = 64 << 10;
		const uint64_t wave = (8ull << 20) / 16;  // memory_limit's sixteenth: 8 pieces, three waves over the file
		Run(con, "SET external_file_cache_remote_max_block_size = 65536");
		Run(con, "SET memory_limit = '8MiB'");
		std::ifstream in(DIR + name, std::ios::binary);
		const std::vector<char> local((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		// A file of the statement's, bound to this thread as an opened backup's are.
		struct Bound {
			StatementFiles files;
			FileBinding binding;
			std::unique_ptr<BoundFile> file;
			std::unique_ptr<BindFiles> bind;
			Bound(ClientContext &context, const std::string &path) : files(context, ByteSource::Open(context, {path})) {
				binding.backup = 97;
				binding.files = &files;
				binding.file_of = {0};
				file.reset(new BoundFile(97, 0, path, files.Source().FileSize(0), nullptr));
				bind.reset(new BindFiles(binding));
			}
		};
		{
			Bound bound(context, trn);
			const uint64_t size = bound.files.Source().FileSize(0);
			state.Reset();
			state.delay_ms = 5;
			auto ahead = bound.file->ReadInOrder(0, size);
			bool same = local.size() == size, bounded = true;
			std::vector<char> buffer(piece);
			for (uint64_t at = 0; ahead && at < size; at += piece) {
				const size_t n = static_cast<size_t>(std::min<uint64_t>(piece, size - at));
				ahead->Before(at, n);
				bounded = bounded && static_cast<uint64_t>(state.reads.load()) * piece <= at + n + 2 * wave + piece;
				bound.file->ReadAt(at, reinterpret_cast<uint8_t *>(buffer.data()), n);
				same = same && std::memcmp(buffer.data(), local.data() + at, n) == 0;
			}
			ahead.reset();
			const int64_t pieces = static_cast<int64_t>((size + piece - 1) / piece);
			Check(same && state.reads == pieces,
				  "read in order: each piece fetched once, the reads served from the cache (" +
					  std::to_string(state.reads.load()) + " fetches, " + std::to_string(pieces) + " pieces)");
			Check(bounded, "never more than two waves fetched past the reads");
			Check(state.most > 1, "a wave's pieces fetched side by side (" + std::to_string(state.most.load()) + ")");
		}
		{
			// Gone before the reads end: the fetches not started are cancelled, the others waited for.
			Bound bound(context, TAGGED + "./" + DIR + name);
			state.Reset();
			state.delay_ms = 30;
			auto ahead = bound.file->ReadInOrder(0, bound.files.Source().FileSize(0));
			ahead->Before(0, piece);
			ahead.reset();
			const int64_t after = state.reads;
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			Check(state.in_flight == 0 && state.reads == after,
				  "gone early: nothing left running, nothing fetched after (" + std::to_string(after) +
					  " of 20 fetched)");
			state.delay_ms = 0;
		}
		auto ahead_of = [&](const std::string &path) {
			Bound bound(context, path);
			return bound.file->ReadInOrder(0, bound.files.Source().FileSize(0)) != nullptr;
		};
		Check(ahead_of(trn), "a remote file whose reads the cache keeps: read ahead");
		Check(!ahead_of(UNTAGGED + DIR + name),
			  "a remote file nothing keeps: not read ahead (each range fetched twice)");
		if (!ReadsAheadLocally()) {
			Check(!ahead_of(DIR + name), "a local file: not read ahead");
		}
		{
			SerialSideBySide serial(true);
			Check(!ahead_of(trn), "under max_threads 1 (SerialSideBySide): not read ahead");
		}
		Run(con, "SET threads = 1");
		Check(!ahead_of(trn), "DuckDB's threads 1: not read ahead");
		Run(con, "SET threads = 4");
		Run(con, "SET enable_external_file_cache = false");
		Check(!ahead_of(trn), "the external file cache off: not read ahead");
		Run(con, "SET enable_external_file_cache = true");
		Run(con, "RESET memory_limit");
		Run(con, "RESET external_file_cache_remote_max_block_size");
		// End to end: the log's records and transactions through the fake remote file system, as the local file's
		// (hashed here: the test's DuckDB has no core functions).
		auto rows_of = [&](const std::string &sql) {
			auto result = con.Query(sql);
			if (result->HasError()) {
				return "error " + result->GetError();
			}
			uint64_t rows = 0;
			uint64_t sum = 0;
			while (auto chunk = result->Fetch()) {
				for (idx_t r = 0; r < chunk->size(); r++) {
					rows++;
					std::string row;
					for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
						row += chunk->GetValue(c, r).ToString() + '\x1f';
					}
					sum += std::hash<std::string>()(row);
				}
			}
			return std::to_string(rows) + "/" + std::to_string(sum);
		};
		bool equal = true;
		for (const std::string &n : {std::string("log.trn"), name}) {
			for (const std::string &f :
				 {std::string("SELECT lsn, operation, context FROM mssql_backup_transaction_records"),
				  std::string("SELECT transaction_id, status, begin_lsn FROM mssql_backup_transactions")}) {
				const std::string remote_rows = rows_of(f + "('" + TAGGED + "././" + DIR + n + "')");
				equal = equal && remote_rows.find('/') != std::string::npos && remote_rows.rfind("0/", 0) != 0 &&
						remote_rows == rows_of(f + "('" + DIR + n + "')");
			}
		}
		Check(equal, "a log backup's records and transactions read remotely, ahead, as the local file's");
	}

	// Spec 097 task 10 (1): LeavesAheadFor's read -- the extents a window of a value's leaves lie in, each read once,
	// side by side, kept by DuckDB's cache for the walk that follows. Pages of the sample's system tables stand for the
	// leaves (their mixed extents: live pages in extents of their own), 64 KiB cache blocks (a block an extent).
	{
		Run(con, "SET external_file_cache_remote_max_block_size = 65536");
		ClearCache(con);
		auto headers = OpenBackupHeaders(context, {remote});
		auto pages = OpenBackupPages(context, *headers);
		const BootstrapTables tables = Bootstrap(*pages);
		std::vector<PagePointer> leaves;
		std::set<uint64_t> extents;
		for (const std::string &name : {"sysschobjs", "syscolpars", "sysrscols", "sysrowsets", "sysallocunits",
										"sysiscols", "sysobjvalues", "sysidxstats"}) {
			const SysObject *object = tables.SystemObject(name);
			const SysAllocUnit *unit = object ? tables.FindInRowUnit(tables.BaseLayout(object->id).rowset_id) : nullptr;
			if (!unit) {
				continue;
			}
			const AuPages chain = ReadIamChain(*pages->store, unit->first_iam, unit->auid);
			for (const auto &page : chain.single_pages) {
				leaves.push_back(page);
				extents.insert((static_cast<uint64_t>(page.file) << 32) | (page.page - page.page % PAGES_PER_EXTENT));
			}
		}
		const LobLeavesAhead ahead = LeavesAheadFor(context, *pages->store);
		Check(ahead.read && ahead.min_bytes == 3 * 65536 && ahead.window_pages >= 2,
			  "a value of three cache blocks or more is read ahead, a window at a time (" +
				  std::to_string(ahead.window_pages) + " pages)");
		StatementFiles bound_files(context, ByteSource::Open(context, {local}));
		FileBinding other;	// files bound on the thread, as a scan's are: RunSideBySide reads side by side
		other.backup = 99;
		other.files = &bound_files;
		other.file_of = {0};
		ClearCache(con);
		state.Reset();
		state.delay_ms = 20;
		{
			BindFiles bind(other);
			ahead.read(leaves);
		}
		state.delay_ms = 0;
		const int64_t read_ahead = state.reads;
		Check(extents.size() > 2 && read_ahead > 0 && state.most > 1,
			  "the leaves' extents read side by side (" + std::to_string(extents.size()) + " extents, " +
				  std::to_string(read_ahead) + " reads, " + std::to_string(state.most.load()) + " at once)");
		// As the scan's walk reads a value's pages (ReadThroughExtents): each one's extent loaded, the page read in it.
		auto walk = [&]() {
			bool same = true;
			for (const auto &page : leaves) {
				ExtentCopy extent;
				Page out;
				same = same && pages->store->LoadExtent(page.file, page.page, extent) &&
					   pages->store->ReadIn(extent, page.page, out) && out.header.page_id.page == page.page;
			}
			return same;
		};
		const bool same = walk();
		const int64_t after = state.reads - read_ahead;
		ClearCache(con);
		state.Reset();
		walk();
		const int64_t alone = state.reads;
		// An extent PrefetchExtent does not find (its contract: never `expected`) is the walk's own read.
		Check(same && after * 4 < alone, "the walk then reads them from DuckDB's cache: " + std::to_string(after) +
											 " reads, " + std::to_string(alone) + " with nothing read ahead");
		Run(con, "RESET external_file_cache_remote_max_block_size");
	}

	// Spec 090 C3's speed-ups, PR 3 (review of #858): the files opened once a statement.
	{
		TableFunction function("in_statement", {}, InStatementExecute, InStatementBind);
		CreateTableFunctionInfo info(function);
		context.RegisterFunction(info);
		auto statement = [&](std::function<void(ClientContext &)> body) {
			in_statement = std::move(body);
			Run(con, "SELECT * FROM in_statement()");
		};
		auto fails = [](ClientContext &c, const std::string &path) {
			try {
				ByteSource::Open(c, {path});
				return false;
			} catch (IOException &) {
				return true;
			}
		};
		const std::string other = TAGGED + DIR + "diff.bak";
		state.ForgetOpens();
		statement([&](ClientContext &c) {
			ByteSource::OpenSideBySide(c, {remote, other, remote});
			ByteSource::OpenSideBySide(c, {remote});
			auto one = ByteSource::Open(c, {remote, other});
			auto two = ByteSource::Open(c, {remote});
			Check(one->FileSize(0) == two->FileSize(0) && one->FileSize(0) > 0, "two sources of one kept handle");
		});
		Check(state.Opens(remote) == 1 && state.Opens(other) == 1, "a remote file is opened once a statement");
		statement([&](ClientContext &c) { ByteSource::Open(c, {remote}); });
		Check(state.Opens(remote) == 2, "the next statement opens it again");

		state.ForgetOpens();
		state.Reach(remote, false);
		statement([&](ClientContext &c) {
			ByteSource::OpenSideBySide(c, {remote, other});
			ByteSource::OpenSideBySide(c, {remote, other});
			Check(state.Opens(remote) == 1, "a file out of reach is asked once, however often it is opened ahead");
			Check(fails(c, remote) && state.Opens(remote) == 1, "the first open of it fails with that failure");
			Check(!fails(c, other), "the file beside it opens");
			state.Reach(remote, true);
			Check(!fails(c, remote) && state.Opens(remote) == 2, "the failure given once, the file is asked again");
		});

		// StepWritten's fallback: two files out of reach, the first's failure met, the statement goes on without them.
		state.ForgetOpens();
		state.Reach(remote, false);
		state.Reach(other, false);
		statement([&](ClientContext &c) {
			ByteSource::OpenSideBySide(c, {remote, other});
			Check(fails(c, remote), "the first file's failure met");
			ByteSource::ForgetFailures(c, {remote, other});
			state.Reach(remote, true);
			state.Reach(other, true);
			ByteSource::OpenSideBySide(c, {remote, other});
			Check(!fails(c, remote) && !fails(c, other) && state.Opens(other) == 2,
				  "the failures forgotten, both files are asked again and open");
		});

		state.ForgetOpens();
		statement([&](ClientContext &c) {
			ByteSource::OpenSideBySide(c, {TAGGED + DIR + "*.bak", local});
			Check(state.Opens(TAGGED + DIR + "*.bak") == 0, "a pattern is not opened as a name");
			vector<std::string> gone;
			const std::function<bool(const std::string &)> removed = [](const std::string &) { return false; };
			ByteSource::Open(c, {remote}, removed, gone);
			ByteSource::Open(c, {remote}, removed, gone);
			Check(state.Opens(remote) == 2, "a history's listing keeps nothing");
		});
		state.ForgetOpens();
		ByteSource::OpenSideBySide(context, {remote});
		Check(state.Opens(remote) == 0, "outside a statement nothing is opened ahead");
		ByteSource::Open(context, {remote});
		ByteSource::Open(context, {remote});
		Check(state.Opens(remote) == 2, "outside a statement each open opens its file");

		// The change functions' own path: the full is both states', opened once.
		state.ForgetOpens();
		const std::string changes = "SELECT count(*) FROM mssql_backup_table_changes('" + remote +
									"', 'dbo', 'items', diff := '" + other + "')";
		Check(ScalarInt(con, changes) > 0 && state.Opens(remote) == 1 && state.Opens(other) == 1,
			  "table_changes opens its full and its differential once each (" + std::to_string(state.Opens(remote)) +
				  ", " + std::to_string(state.Opens(other)) + ")");
	}

	if (failures) {
		std::cout << failures << " FAILED" << std::endl;
		return 1;
	}
	std::cout << "all passed" << std::endl;
	return 0;
}
