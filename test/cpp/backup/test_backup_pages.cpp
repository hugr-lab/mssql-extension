// Spec 085 PR 2b, task 11b: OpenBackupPages and the PageStore over the committed samples
// (test/data/backup, synthetic, SQL Server 2025).
//
// The five forms of one full backup -- plain, MS_XPRESS, ZSTD, striped in two, ZSTD striped in two,
// taken one after another with no data changed between them (samples.sql) -- must have the same live
// pages, of the same types: each read through the PageStore with its header checked (it names
// itself). Not the same bytes: the plain one is the only non-copy-only full, which rewrites the boot
// page (its differential base) and clears the DCM pages. The allocation pages sit where the format puts them (file
// header 0, PFS 1, GAM 2, the boot page 1:9). A page that is not live is not read; a differential
// and a log backup are refused by name.

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

#include "backup/backup_function_common.hpp"
#include "backup/backup_opened.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "fuzzy_reference.hpp"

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

//! Every live page of every data file, as "file:page type" in page order.
struct LivePages {
	std::vector<std::string> pages;
	std::map<uint8_t, size_t> by_type;

	size_t Count(uint8_t type) const {
		auto it = by_type.find(type);
		return it == by_type.end() ? 0 : it->second;
	}
};

LivePages ReadAllLive(ClientContext &context, const std::vector<std::string> &files) {
	std::vector<std::string> paths;
	for (const auto &f : files) {
		paths.push_back(DIR + f);
	}
	auto headers = OpenBackupHeaders(context, paths);
	auto pages = OpenBackupPages(context, *headers);
	LivePages live;
	Page page;
	for (const auto &file : headers->Set().files) {
		if (file.type != 'D') {
			continue;
		}
		const auto id = static_cast<uint16_t>(file.file_id);
		const uint32_t size = pages->allocation->FileSize(id);
		for (uint32_t p = 0; p < size; p++) {
			if (pages->store->Read(id, p, page)) {
				live.pages.push_back(std::to_string(id) + ":" + std::to_string(p) + " " +
									 std::to_string(page.header.type));
				live.by_type[page.header.type]++;
			}
		}
	}
	return live;
}

std::string ErrorOf(const std::function<void()> &f) {
	try {
		f();
	} catch (std::exception &e) {
		return e.what();
	}
	return std::string();
}

}  // namespace

int main() {
	std::cout << "OpenBackupPages and the PageStore (spec 085 task 11b)" << std::endl;
	DuckDB db(nullptr);
	RegisterMSSQLSettings(DBConfig::GetConfig(*db.instance));  // the reader reads mssql_backup_strict_layout
	Connection con(db);
	auto &context = *con.context;

	const std::vector<std::pair<std::string, std::vector<std::string>>> forms = {
		{"plain", {"full.bak"}},
		{"MS_XPRESS", {"full_xpress.bak"}},
		{"ZSTD", {"full_zstd.bak"}},
		{"striped", {"stripe_1.bak", "stripe_2.bak"}},
		{"ZSTD striped", {"stripe_zstd_1.bak", "stripe_zstd_2.bak"}},
	};
	std::map<std::string, LivePages> live;
	for (const auto &form : forms) {
		std::string error = ErrorOf([&]() { live[form.first] = ReadAllLive(context, form.second); });
		Check(error.empty(),
			  form.first + ": every live page read, its header checked" + (error.empty() ? "" : " -- " + error));
	}

	const auto &plain = live["plain"];
	Check(plain.pages.size() > 100, "the plain full has live pages (" + std::to_string(plain.pages.size()) + ")");
	for (const auto &form : forms) {
		if (form.first != "plain") {
			Check(live[form.first].pages == plain.pages,
				  form.first + " has the plain full's live pages, page for page, of the same types (" +
					  std::to_string(live[form.first].pages.size()) + ")");
		}
	}

	auto has = [&](const std::string &page_and_type) {
		for (const auto &p : plain.pages) {
			if (p == page_and_type) {
				return true;
			}
		}
		return false;
	};
	Check(has("1:0 15"), "1:0 is the file header page");
	Check(has("1:1 11"), "1:1 is a PFS page");
	Check(has("1:2 8"), "1:2 is a GAM page");
	Check(has("1:9 13"), "1:9 is the boot page");
	Check(plain.Count(1) > 0, "there are data pages (" + std::to_string(plain.Count(1)) + ")");
	Check(plain.Count(10) > 0, "there are IAM pages (" + std::to_string(plain.Count(10)) + ")");

	{
		auto headers = OpenBackupHeaders(context, {DIR + "full.bak"});
		auto pages = OpenBackupPages(context, *headers);
		// The last page of file 1 is past every allocated extent in a database this small.
		const uint32_t last = pages->allocation->FileSize(1) - 1;
		Page page;
		Check(!pages->allocation->IsLive(1, last) && !pages->store->Read(1, last, page),
			  "a page that is not live (1:" + std::to_string(last) + ") is not read");
		std::string error = ErrorOf([&]() { pages->store->ReadLive(1, last, page, "the test"); });
		Check(error.find("not live") != std::string::npos, "ReadLive names a page that is not live: " + error);
	}

	std::string diff = ErrorOf([&]() {
		auto headers = OpenBackupHeaders(context, {DIR + "diff.bak"});
		OpenBackupPages(context, *headers);
	});
	Check(diff.find("differential") != std::string::npos, "a differential alone is refused: " + diff);
	std::string log = ErrorOf([&]() {
		auto headers = OpenBackupHeaders(context, {DIR + "log.trn"});
		OpenBackupPages(context, *headers);
	});
	Check(log.find("log backup") != std::string::npos, "a log backup is refused: " + log);

	{
		// D11's table status kept per unit (FuzzinessMemo, review of #591): the same as FuzzinessOf, asked
		// twice, for the dirty table of open_tail and the consistent ones beside it.
		auto catalog = OpenBackupCatalog(context, {DIR + "open_tail/open_tail_full.bak"});
		BindFiles bound(catalog->Binding());
		const FuzzySummary &tail = StatementTail(context, catalog->opened);
		auto &memo = catalog->opened.backup->Fuzziness();
		bool same = true;
		bool dirty_seen = false;
		for (int pass = 0; pass < 2; pass++) {
			for (const auto &table : catalog->Model().tables) {
				const auto units = BaseUnitsOf(table);
				const UnitRecords records = catalog->opened.backup->UnitRecordsOf(context);
				const TableFuzziness kept = memo.Of(tail, units, *catalog->pages->store, records);
				const TableFuzziness read = FuzzinessOf(tail, units, *catalog->pages->store, records);
				same = same && std::string(kept.Status()) == read.Status() &&
					   kept.open_transactions == read.open_transactions &&
					   kept.stale_transactions == read.stale_transactions;
				dirty_seen = dirty_seen || (table.name == "changed" && kept.dirty && kept.open_transactions == 1);
			}
		}
		Check(same && dirty_seen, "FuzzinessMemo answers as FuzzinessOf, asked twice (dbo.changed dirty, 1 open)");
		Check(memo.MemoryBytes() > 0, "what it keeps is in the entry's estimate");

		// Review of #748: a listing works its chunk's units out ahead (Prefetch), in groups that fit the page budget;
		// the tables' answers are the same, and a read that fails keeps nothing.
		std::vector<uint64_t> all_units;
		for (const auto &table : catalog->Model().tables) {
			const auto units = BaseUnitsOf(table);
			all_units.insert(all_units.end(), units.begin(), units.end());
		}
		const UnitRecords records = catalog->opened.backup->UnitRecordsOf(context);
		const UnitRecords failing = [](const std::vector<uint64_t> &, const std::function<void(const LogRecord &)> &) {
			throw FormatError("backup: the file changed between two reads (test)");
		};
		bool prefetched_same = true;
		bool failure_kept_nothing = true;
		for (uint64_t budget : {uint64_t(0), uint64_t(1)}) {  // one group; a group per unit
			FuzzinessMemo ahead;
			try {
				ahead.Prefetch(tail, all_units, *catalog->pages->store, failing, budget);
				failure_kept_nothing = false;  // it must throw
			} catch (FormatError &) {
			}
			failure_kept_nothing = failure_kept_nothing && ahead.MemoryBytes() == 0;
			ahead.Prefetch(tail, all_units, *catalog->pages->store, records, budget);
			for (const auto &table : catalog->Model().tables) {
				const auto units = BaseUnitsOf(table);
				// Asked with records that fail: only what the prefetch kept can answer.
				const TableFuzziness kept = ahead.Of(tail, units, *catalog->pages->store, failing, budget);
				const TableFuzziness read = FuzzinessOf(tail, units, *catalog->pages->store, records);
				prefetched_same = prefetched_same && std::string(kept.Status()) == read.Status() &&
								  kept.open_transactions == read.open_transactions &&
								  kept.stale_transactions == read.stale_transactions;
			}
		}
		Check(prefetched_same, "Prefetch, in one group or a group per unit, answers every table as FuzzinessOf");
		Check(failure_kept_nothing, "a Prefetch whose read fails throws and keeps nothing");

		// Review of #755: a status read that fails is the tail's failure -- said under 'warn', refused under 'error'
		// -- but a file that changed under the statement is an error whatever the mode, named with the function, as
		// everywhere in the reader.
		std::vector<uint64_t> changed_units;
		for (const auto &table : catalog->Model().tables) {
			if (table.name == "changed") {
				changed_units = BaseUnitsOf(table);
			}
		}
		const UnitRecords changed_file = [](const std::vector<uint64_t> &,
											const std::function<void(const LogRecord &)> &) {
			throw FileChangedError("backup file \"test\": a read returned less: the file changed while it was open");
		};
		const auto outcome = [&](FuzzyMode mode, const UnitRecords &how) -> std::string {
			try {
				CheckFuzzyUnits(context, tail, *catalog->pages->store, changed_units, "dbo.changed", mode, "test_fn",
								how);
				return "returned";
			} catch (FormatError &) {
				return "a format error, unworded";
			} catch (std::exception &e) {
				const std::string message = e.what();
				if (message.find("test_fn: dbo.changed") == std::string::npos) {
					return "refused, unnamed: " + message;
				}
				return message.find("changed while it was open") != std::string::npos ? "refused: file changed"
																					  : "refused: tail not read";
			}
		};
		Check(!changed_units.empty() && outcome(FuzzyMode::Warn, failing) == "returned" &&
				  outcome(FuzzyMode::Error, failing) == "refused: tail not read",
			  "a status read that fails: said under 'warn', refused under 'error' (" +
				  outcome(FuzzyMode::Error, failing) + ")");
		Check(outcome(FuzzyMode::Warn, changed_file) == "refused: file changed" &&
				  outcome(FuzzyMode::Error, changed_file) == "refused: file changed",
			  "a file changed under the statement: an error named with the function, whatever the mode (" +
				  outcome(FuzzyMode::Warn, changed_file) + ")");
	}

	{
		// Spec 090 D11 (2026-12-08): ShowingOf, judging the records, says over every committed sample's tail what the
		// changes made whole say (fuzzy_reference::PairsOf, the summary's form until then): the whole tail at once, in
		// passes (a budget of 7 pages), and each unit alone through the tail's log map.
		auto &fs = FileSystem::GetFileSystem(context);
		std::vector<std::string> files;
		for (const char *pattern : {"*.bak", "*/*.bak"}) {
			for (const auto &f : fs.Glob(DIR + pattern)) {
				files.push_back(f.path);
			}
		}
		// MSSQL_TEST_BACKUP_SHOWING: directories of generated backups (generate.sh) beside the committed ones, ':'
		// between them (the 2019-2025 sets under load, long_tail).
		if (const char *dirs = std::getenv("MSSQL_TEST_BACKUP_SHOWING")) {
			std::string rest(dirs);
			while (!rest.empty()) {
				const size_t colon = rest.find(':');
				const std::string dir = rest.substr(0, colon);
				rest = colon == std::string::npos ? std::string() : rest.substr(colon + 1);
				for (const auto &f : fs.Glob(dir + "/*.bak")) {
					files.push_back(f.path);
				}
			}
		}
		std::sort(files.begin(), files.end());
		size_t compared = 0, units = 0, changes = 0;
		std::string differs;
		for (const auto &file : files) {
			std::unique_ptr<OpenedCatalog> catalog;
			const FuzzySummary *tail = nullptr;
			try {
				catalog = OpenBackupCatalog(context, {file});
				BindFiles bound(catalog->Binding());
				tail = &StatementTail(context, catalog->opened);
			} catch (std::exception &) {
				continue;  // a differential alone, an encrypted one without its key, a tail not read
			}
			BindFiles bound(catalog->Binding());
			std::deque<std::string> bytes;
			std::vector<LogRecord> records;
			catalog->opened.backup->TailRecordsOf(context)([&](const LogRecord &r) {
				bytes.emplace_back(reinterpret_cast<const char *>(r.bytes), r.length);
				LogRecord kept = r;
				kept.bytes = reinterpret_cast<const uint8_t *>(bytes.back().data());
				records.push_back(kept);
			});
			const RecordStream whole = [&records](const std::function<void(const LogRecord &)> &each) {
				for (const auto &r : records) {
					each(r);
				}
			};
			const CopyLookup copies = CopiesOf(*catalog->pages->store);
			const fuzzy_reference::Pairs pairs = fuzzy_reference::PairsOf(records, *tail);
			const auto expected = fuzzy_reference::ShowingOfPairs(pairs, *tail, copies);
			for (const auto &u : pairs.units) {
				changes += u.second.finished.size() + u.second.open.size();
			}
			std::string why =
				fuzzy_reference::ShowingDiffers(ShowingOf(*tail, nullptr, whole, copies, 0, true), expected, true);
			if (why.empty()) {
				why =
					fuzzy_reference::ShowingDiffers(ShowingOf(*tail, nullptr, whole, copies, 7, true), expected, true);
				why = why.empty() ? why : "in passes, " + why;
			}
			const UnitRecords by_map = catalog->opened.backup->UnitRecordsOf(context);
			for (const auto &u : tail->units) {
				if (!why.empty()) {
					break;
				}
				const std::unordered_set<uint64_t> one{u.first};
				const std::vector<uint64_t> unit{u.first};
				auto alone = ShowingOf(
					*tail, &one, [&](const std::function<void(const LogRecord &)> &each) { by_map(unit, each); },
					copies);
				std::unordered_map<uint64_t, UnitShowing> wanted;
				auto e = expected.find(u.first);
				if (e != expected.end()) {
					wanted[u.first] = e->second;
				}
				why = fuzzy_reference::ShowingDiffers(alone, wanted, false);
				why = why.empty() ? why : "through the map, " + why;
				units++;
			}
			if (!why.empty() && differs.empty()) {
				differs = file + ": " + why;
			}
			compared++;
		}
		Check(compared >= 20 && differs.empty(),
			  "ShowingOf as the changes made whole, over " + std::to_string(compared) + " samples' tails (" +
				  std::to_string(units) + " units, " + std::to_string(changes) + " changes)" +
				  (differs.empty() ? std::string() : "; differs: " + differs));
	}

	{
		// D17 for memory the reader allocates itself: held with DuckDB in steps, given back; past the limit,
		// refused naming what it is for.
		auto &buffers = BufferManager::GetBufferManager(context);
		const idx_t before = buffers.GetUsedMemory();
		{
			ReservedBytes held(buffers, "the test's summary");
			held.Hold(1);
			Check(held.Held() == ReservedBytes::STEP && buffers.GetUsedMemory() == before + ReservedBytes::STEP,
				  "one byte holds one step");
			held.Hold(ReservedBytes::STEP + 1);
			Check(held.Held() == 2 * ReservedBytes::STEP, "a step and a byte hold two");
			held.Hold(0);
			Check(held.Held() == 0 && buffers.GetUsedMemory() == before, "Hold(0) gives every step back");
			held.Hold(3 * ReservedBytes::STEP);
		}
		Check(buffers.GetUsedMemory() == before, "the destructor gives back what is held");
		con.Query("SET memory_limit = '64MB'");
		std::string refused = ErrorOf([&]() {
			ReservedBytes held(buffers, "the test's summary");
			held.Hold(1ull << 30);
		});
		Check(refused.find("the test's summary") != std::string::npos &&
				  refused.find("memory_limit") != std::string::npos,
			  "past memory_limit, refused naming what it holds: " + refused);
		// DuckDB may evict the opened-file cache's entries to make room before it refuses: no more than before.
		Check(buffers.GetUsedMemory() <= before, "a refused hold gives back the steps it took (" +
													 std::to_string(buffers.GetUsedMemory()) +
													 " <= " + std::to_string(before) + ")");
		con.Query("RESET memory_limit");
	}

	std::cout << (failures ? "FAILED" : "PASSED") << " (" << failures << " failure(s))" << std::endl;
	return failures ? 1 : 0;
}
