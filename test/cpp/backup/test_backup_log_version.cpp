// Spec 090 C2a: a log version recovered (D12). A log backup's data section (BULK_LOGGED: the extents its bulk
// operations changed, as the log backup copied them, and their GAM intervals' allocation pages) is a page layer over
// the version before it, as a differential's pages are over its full's; its passes are mapped by their headers. Over
// test/data/backup/bulk_logged (SQL Server 2022): bl_full, then bl_log_bulk (a SELECT INTO and an INSERT ... WITH
// (TABLOCK) under BULK_LOGGED: 113 data pages of two tables and six allocation pages in its data section, measured
// 2026-12-18), then bl_log (no data section).

#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "backup/backup_fuzzy.hpp"
#include "backup/backup_log_map.hpp"
#include "backup/backup_log_tail.hpp"
#include "backup/backup_opened.hpp"
#include "catalog/backup/mssql_backup_catalog.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb.hpp"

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

const std::string DIR = "test/data/backup/bulk_logged/";

std::string ErrorOf(const std::function<void()> &f) {
	try {
		f();
	} catch (std::exception &e) {
		return e.what();
	}
	return std::string();
}

bool Owns(const OpenedPages &pages, uint16_t file, uint32_t page) {
	PageLocation at;
	return pages.index.LocateOwn(file, page, at);
}

//! A backup file's log map (a data backup's tail, a log backup's whole log), built from its headers' stream as
//! OpenedBackup::Fuzzy builds it, and its records before its LastLSN (their bytes not kept).
struct LoggedFile {
	std::unique_ptr<OpenedHeaders> headers;
	LogMap map;
	std::vector<LogRecord> records;
	Lsn first, last;
	size_t header_bytes = 0;

	LoggedFile(ClientContext &context, const std::string &path) {
		headers = OpenBackupHeaders(context, {path});
		const auto &set = headers->Set();
		first = set.first_lsn;
		last = set.last_lsn;
		header_bytes = LogBlockHeaderBytes(set.software_major);
		const auto &family = *headers->families.front();
		LogTailReader tail(family.Stream(), family.layout, header_bytes);
		LogTailCursor cursor(tail);
		LogMapBuilder builder(last);
		LogRecord r;
		while (cursor.Next(r)) {
			builder.Add(r);
			if (!(last <= r.lsn)) {
				LogRecord kept = r;
				kept.bytes = nullptr;
				records.push_back(kept);
			}
		}
		map = builder.Finish(cursor.Runs());
	}
	const RandomAccess &Stream() const {
		return headers->families.front()->Stream();
	}
};

bool Before(const Lsn &a, const Lsn &b) {
	return !(b <= a);
}

}  // namespace

int main() {
	DuckDB db(nullptr);
	RegisterMSSQLSettings(DBConfig::GetConfig(*db.instance));  // the reader reads mssql_backup_strict_layout
	Connection con(db);
	auto &context = *con.context;

	std::cout << "A log backup's data section as a page layer (spec 090 C2a)" << std::endl;
	auto full_headers = OpenBackupHeaders(context, {DIR + "bl_full.bak"});
	auto full = OpenBackupPages(context, *full_headers);

	{
		auto headers = OpenBackupHeaders(context, {DIR + "bl_log_bulk.trn"});
		const std::string alone = ErrorOf([&]() { OpenBackupPages(context, *headers); });
		Check(alone.find("log backup") != std::string::npos, "a log backup alone is still refused: " + alone);
		OpenPagesOptions no_base;
		no_base.log_extents = true;
		const std::string baseless = ErrorOf([&]() { OpenBackupPages(context, *headers, no_base); });
		Check(baseless.find("log backup") != std::string::npos, "and with log_extents but no base: " + baseless);

		OpenPagesOptions over;
		over.base = &full->index;
		over.log_extents = true;
		auto layer = OpenBackupPages(context, *headers, over);
		size_t own_data = 0;
		bool lsn_in_range = true;
		Page page;
		for (uint32_t p = 488; p < 608; p++) {
			if (!Owns(*layer, 1, p)) {
				continue;
			}
			if (layer->store->Read(1, p, page) && page.header.type == 1) {
				own_data++;
				// Its m_lsn within the log backup (D12: a copy at or below its LastLSN).
				lsn_in_range = lsn_in_range && page.header.lsn <= headers->Set().last_lsn &&
							   headers->Set().first_lsn <= page.header.lsn;
			}
		}
		Check(own_data == 113, "its 113 bulk-loaded data pages are its own: " + std::to_string(own_data));
		Check(lsn_in_range, "each copy's m_lsn lies within the log backup's FirstLSN to LastLSN");
		Check(Owns(*layer, 1, 1) && Owns(*layer, 1, 2) && Owns(*layer, 1, 3) && Owns(*layer, 1, 7),
			  "its GAM interval's allocation pages (PFS, GAM, SGAM, ML_MAP) are its own");
		Check(!Owns(*layer, 1, 9), "the boot page is not in it: the base's copy answers");
		Page boot;
		layer->store->ReadLive(1, 9, boot, "the test");
		const BootstrapTables tables = ReadBootstrapTables(*layer->store, ReadBootPage(boot));
		Check(!tables.objects.empty(), "the copy's catalog reads through the layer (its base's pages)");

		// bl_log, the log backup after the window: no data section, so no page of its own, every read the base's.
		auto log_headers = OpenBackupHeaders(context, {DIR + "bl_log.trn"});
		OpenPagesOptions over_layer = over;
		over_layer.base = &layer->index;
		auto empty = OpenBackupPages(context, *log_headers, over_layer);
		Check(empty->index.PassCount() == 0, "a log backup with no data section has no pass of its own");
		Page via_both;
		Check(empty->store->Read(1, 500, via_both) && via_both.header.lsn <= headers->Set().last_lsn &&
				  via_both.header.page_id.page == 500,
			  "a page reads through two layers: bl_log over bl_log_bulk over bl_full gives bl_log_bulk's 1:500");
	}

	{
		// bl_log_bulk_copy: the copy-only log backup of the same window, compressed: its data section read through its
		// container's stream, mapped by its headers as the plain one's.
		auto headers = OpenBackupHeaders(context, {DIR + "bl_log_bulk_copy.trn"});
		OpenPagesOptions over;
		over.base = &full->index;
		over.log_extents = true;
		auto layer = OpenBackupPages(context, *headers, over);
		size_t own_data = 0;
		bool lsn_in_range = true;
		Page page;
		for (uint32_t p = 0; p < full->allocation->FileSize(1) + 256; p++) {
			if (Owns(*layer, 1, p) && layer->store->Read(1, p, page) && page.header.type == 1) {
				own_data++;
				lsn_in_range = lsn_in_range && page.header.lsn <= headers->Set().last_lsn;
			}
		}
		Check(own_data > 0, "the compressed copy-only one carries data pages too: " + std::to_string(own_data));
		Check(lsn_in_range, "each at or below its LastLSN");
	}

	{
		std::cout << "A log version's records, one stream across its files (ChainRecordCursor)" << std::endl;
		LoggedFile f0(context, DIR + "bl_full.bak");
		LoggedFile f1(context, DIR + "bl_log_bulk.trn");
		LoggedFile f2(context, DIR + "bl_log.trn");
		Check(f1.first <= f0.last,
			  "the first log backup begins at or before its base's LastLSN (it overlaps the tail)");
		std::vector<ChainFile> files;
		const LoggedFile *path[] = {&f0, &f1, &f2};
		for (size_t i = 0; i < 3; i++) {
			ChainFile c;
			c.stream = &path[i]->Stream();
			c.map = &path[i]->map;
			c.header_bytes = path[i]->header_bytes;
			c.from = i == 0 ? Lsn() : path[i - 1]->last;
			c.until = path[i]->last;
			files.push_back(c);
		}
		std::set<uint64_t> unit_set;
		for (const auto *f : path) {
			for (const auto &u : f->map.units) {
				unit_set.insert(u.first);
			}
		}
		std::vector<uint64_t> units(unit_set.begin(), unit_set.end());
		// What the stream must give: each file's records of those units from where the file before it ended.
		std::vector<Lsn> expected;
		for (size_t i = 0; i < 3; i++) {
			for (const auto &r : path[i]->records) {
				if (r.has_allocation_unit && r.has_page && unit_set.count(r.allocation_unit) &&
					(i == 0 || !Before(r.lsn, path[i - 1]->last))) {
					expected.push_back(r.lsn);
				}
			}
		}
		ChainRecordCursor cursor(files, units, false);
		std::vector<Lsn> got;
		LogRecord r;
		bool ascending = true;
		while (cursor.Next(r)) {
			ascending = ascending && (got.empty() || Before(got.back(), r.lsn));
			got.push_back(r.lsn);
		}
		bool same = got.size() == expected.size();
		for (size_t i = 0; same && i < got.size(); i++) {
			same =
				got[i].vlf == expected[i].vlf && got[i].block == expected[i].block && got[i].slot == expected[i].slot;
		}
		Check(ascending, "in ascending LSN order, each record once across the overlap with the base's tail");
		Check(same, "every record of the units from the base's tail to the last log backup's LastLSN: " +
						std::to_string(got.size()) + " of " + std::to_string(expected.size()));
		Check(!got.empty() && Before(got.back(), f2.last), "none at or past the version's LastLSN");

		// The merged map: a transaction's BEGIN from the file that holds it, its end from a later one.
		const LogMap merged = MergeChainMaps({&f0.map, &f1.map, &f2.map});
		size_t across = 0, wrong = 0;
		for (const auto &t : merged.transactions) {
			auto b0 = f0.map.transactions.find(t.first);
			auto e2 = f2.map.transactions.find(t.first);
			if (b0 != f0.map.transactions.end() && !b0->second.begin.IsZero() && b0->second.Open() &&
				!t.second.Open()) {
				across++;  // open at the base's end, ended in a log backup
			}
			if (e2 != f2.map.transactions.end() && !e2->second.end.IsZero() &&
				!(e2->second.end.vlf == t.second.end.vlf && e2->second.end.block == t.second.end.block &&
				  e2->second.end.slot == t.second.end.slot)) {
				wrong++;
			}
		}
		Check(wrong == 0, "a transaction's end is the last file's that holds one");
		std::cout << "  (transactions open at the base's end and ended after it: " << across << ")" << std::endl;
		size_t formats = f0.map.formats.size() + f1.map.formats.size() + f2.map.formats.size();
		Check(merged.formats.size() <= formats && !merged.formats.empty(), "each page's last layout, once");
	}
	{
		// MergeChainMaps on built maps: begun in the first, committed in the second; begun and left open; a layout
		// taken by the later file's FORMAT_PAGE.
		LogMap a, b;
		a.transactions[7].begin = Lsn{1, 10, 1};
		a.transactions[7].last = Lsn{1, 10, 2};
		a.transactions[8].begin = Lsn{1, 11, 1};
		b.transactions[7].end = Lsn{2, 5, 1};
		b.transactions[7].committed = true;
		b.transactions[7].last = Lsn{2, 5, 1};
		a.formats[42].unit = 100;
		a.formats[42].lsn = Lsn{1, 12, 1};
		b.formats[42].unit = 200;
		b.formats[42].lsn = Lsn{2, 1, 1};
		const LogMap m = MergeChainMaps({&a, &b});
		const LogTransaction &t7 = m.transactions.at(7);
		Check(t7.begin.block == 10 && t7.end.vlf == 2 && t7.committed && !t7.Open() && t7.last.vlf == 2,
			  "a transaction begun in one file and committed in the next");
		Check(m.transactions.at(8).Open() && m.transactions.at(8).begin.block == 11, "one left open stays open");
		Check(m.formats.at(42).unit == 200, "a page's layout is the later file's");

		// PageSketch::Merge: a union (review of #814: a page changed in several files counted once) -- exact while few,
		// the sketch's estimate past them.
		PageSketch small_a, small_b, large_a, large_b;
		for (uint64_t p = 1; p <= 40; p++) {
			small_a.Add(p);
		}
		for (uint64_t p = 20; p <= 60; p++) {
			small_b.Add(p);
		}
		small_a.Merge(small_b);
		Check(small_a.Estimate() == 60, "a union of few pages, exact: " + std::to_string(small_a.Estimate()));
		for (uint64_t p = 1; p <= 5000; p++) {
			large_a.Add(p);
		}
		for (uint64_t p = 2501; p <= 7500; p++) {
			large_b.Add(p);
		}
		large_a.Merge(large_b);
		const uint64_t union_estimate = large_a.Estimate();
		Check(union_estimate > 6750 && union_estimate < 8250,
			  "a union of many pages within 10% of 7,500, not their sum: " + std::to_string(union_estimate));

		// Rolled back in the later file; an allocation for a unit in each; a layout before a file's start not taken
		// from it (a log backup's start before its base's FirstLSN, review of C2a).
		LogMap c, d;
		c.transactions[9].begin = Lsn{1, 20, 1};
		c.allocating[9] = {300};
		d.transactions[9].end = Lsn{2, 7, 1};
		d.transactions[9].committed = false;
		d.allocating[9] = {300, 301};
		d.formats[43].unit = 500;
		d.formats[43].lsn = Lsn{1, 5, 1};
		c.formats[43].unit = 400;
		c.formats[43].lsn = Lsn{1, 30, 1};
		const LogMap n = MergeChainMaps({&c, &d}, {Lsn(), Lsn{1, 40, 1}});
		const LogTransaction &t9 = n.transactions.at(9);
		Check(!t9.Open() && !t9.committed && t9.begin.block == 20, "a transaction rolled back in the later file");
		Check(n.allocating.at(9).size() == 2, "its allocations for both units, each once");
		Check(n.formats.at(43).unit == 400, "a layout before the later file's start is not taken from it");
	}
	{
		// The catalog's key of a log version's state is the history's (a plan deserialized finds it again by that key;
		// review of C2a): bl_log over bl_log_bulk over bl_full, version 4.
		auto history = ReadBackupHistory(context, {DIR + "*.[bt][ar][kn]"});
		history.logs_readable = true;
		const auto &v = history.versions.back();
		LogSteps logs;
		for (size_t step : v.logs) {
			logs.push_back({history.backups[step].paths, history.backups[step].position});
		}
		auto attached = OpenAttachedBackup(context, "bl", history.backups[v.full].paths, nullptr, nullptr, {}, false,
										   false, true, false, history.backups[v.full].position, 1, logs);
		Check(v.IsLog() && attached->backup->IsLogVersion() &&
				  MSSQLBackupCatalog::StateKey(*attached) == MSSQLBackupCatalog::StateKey(history, v),
			  "a log version's state key, from its opened chain, is the history's");
		Check(attached->model && attached->model->FindTable("dbo", "loaded") != nullptr,
			  "its catalog is the recovered one: the table made in the window is there");
		// W (spec 089 D2) over the path: no transaction open at bl_log's end, so its LastLSN.
		const auto stage = attached->backup->RecoveredIfBuilt();
		const Lsn last = history.Last(v).set.last_lsn;
		Check(stage && stage->watermark <= last && last <= stage->watermark,
			  "its watermark is its own LastLSN (no transaction open at its end)");
	}
	{
		// The chain fixture's version 2, chain_c00_log over chain_c00_full: T0 (089's) is open across both, committed
		// at c01, so W is its BEGIN -- below the version's LastLSN, at or past the base's FirstLSN (its tail holds it).
		auto history = ReadBackupHistory(context, {"test/data/backup/chain/chain_c*.[bt][ar][kn]"});
		history.logs_readable = true;
		const auto &v = history.versions[1];
		LogSteps logs;
		for (size_t step : v.logs) {
			logs.push_back({history.backups[step].paths, history.backups[step].position});
		}
		auto attached = OpenAttachedBackup(context, "ch", history.backups[v.full].paths, nullptr, nullptr, {}, false,
										   false, true, false, history.backups[v.full].position, 1, logs);
		const auto stage = attached->backup->RecoveredIfBuilt();
		const Lsn last = history.Last(v).set.last_lsn;
		const Lsn base_first = history.backups[v.full].set.first_lsn;
		Check(
			v.IsLog() && stage && !(last <= stage->watermark) && base_first <= stage->watermark,
			"a transaction open at the version's end lowers its watermark to its BEGIN, over the path's merged map: " +
				(stage ? stage->watermark.ToDecimal() : std::string("none")) + " < " + last.ToDecimal());
	}

	if (failures) {
		std::cout << failures << " FAILED" << std::endl;
		return 1;
	}
	std::cout << "all passed" << std::endl;
	return 0;
}
