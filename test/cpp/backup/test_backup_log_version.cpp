// Spec 090 C2a: a log version recovered (D12). A log backup's data section (BULK_LOGGED: the extents its bulk
// operations changed, as the log backup copied them, and their GAM intervals' allocation pages) is a page layer over
// the version before it, as a differential's pages are over its full's; its passes are mapped by their headers. Over
// test/data/backup/bulk_logged (SQL Server 2022): bl_full, then bl_log_bulk (a SELECT INTO and an INSERT ... WITH
// (TABLOCK) under BULK_LOGGED: 113 data pages of two tables and six allocation pages in its data section, measured
// 2026-12-18), then bl_log (no data section).

#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "backup/backup_boot.hpp"
#include "backup/backup_collation.hpp"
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

bool SameLsn(const Lsn &a, const Lsn &b) {
	return a <= b && b <= a;
}

//! Two finished recoveries the same: verdicts, pages byte for byte, the PFS bits, the pages laid out, the row counts'
//! bases and logged rows, the counts.
std::string Differs(const RecoveredState &a, const RecoveredState &b) {
	if (a.unrecoverable != b.unrecoverable) {
		return "unrecoverable: " + std::to_string(a.unrecoverable.size()) + " vs " +
			   std::to_string(b.unrecoverable.size());
	}
	if (a.pages.size() != b.pages.size()) {
		return "pages: " + std::to_string(a.pages.size()) + " vs " + std::to_string(b.pages.size());
	}
	std::vector<uint8_t> x, y;
	for (const auto &p : a.pages) {
		auto q = b.pages.find(p.first);
		if (q == b.pages.end() || p.second.Render(x) != q->second.Render(y) || x != y) {
			return "page " + p.second.id.ToString();
		}
	}
	if (a.allocated != b.allocated) {
		return "allocated";
	}
	if (a.formatted.size() != b.formatted.size()) {
		return "formatted";
	}
	for (const auto &f : a.formatted) {
		auto g = b.formatted.find(f.first);
		if (g == b.formatted.end() || g->second.size() != f.second.size()) {
			return "formatted of unit " + std::to_string(f.first);
		}
		// The pages themselves, in order (review of #820: a count alone passed a resumed run with other pages).
		for (size_t i = 0; i < f.second.size(); i++) {
			if (!(f.second[i] == g->second[i])) {
				return "formatted of unit " + std::to_string(f.first) + ": page " + f.second[i].ToString() + " vs " +
					   g->second[i].ToString();
			}
		}
	}
	if (a.owner != b.owner || a.rowless != b.rowless || a.laid_out_iam != b.laid_out_iam) {
		return "owner / layouts / IAM pages laid out";
	}
	if (a.laid_out_at.size() != b.laid_out_at.size()) {
		return "laid_out_at: " + std::to_string(a.laid_out_at.size()) + " vs " + std::to_string(b.laid_out_at.size());
	}
	for (const auto &l : a.laid_out_at) {
		auto m = b.laid_out_at.find(l.first);
		if (m == b.laid_out_at.end() || !SameLsn(l.second, m->second)) {
			return "laid_out_at of page key " + std::to_string(l.first);
		}
	}
	if (a.changed_guarded != b.changed_guarded) {
		return "the guarded units changed";
	}
	// Spec 090 (row counts, review of #827): pass 1's bases and logged rows (the rows' pass keeps neither in a stage).
	if (a.row_count_base.size() != b.row_count_base.size()) {
		return "row_count_base: " + std::to_string(a.row_count_base.size()) + " vs " +
			   std::to_string(b.row_count_base.size());
	}
	for (const auto &c : a.row_count_base) {
		auto d = b.row_count_base.find(c.first);
		if (d == b.row_count_base.end() || !SameLsn(c.second, d->second)) {
			return "row_count_base of rowset " + std::to_string(c.first);
		}
	}
	if (a.rows_logged != b.rows_logged) {
		return "rows_logged";
	}
	if (a.redone != b.redone || a.undone != b.undone || a.open_transactions != b.open_transactions) {
		return "counts: redone " + std::to_string(a.redone) + " vs " + std::to_string(b.redone) + ", undone " +
			   std::to_string(a.undone) + " vs " + std::to_string(b.undone) + ", open " +
			   std::to_string(a.open_transactions) + " vs " + std::to_string(b.open_transactions);
	}
	return std::string();
}

//! Spec 090 C2b: a path's recovery split at every log backup -- the earlier version's run saved (its redo stage),
//! loaded into a run of the later version, the rest redone, finished -- gives what the run over the whole path gives:
//! pass 1 (the catalog, the allocation) and the rows' pass, both through the files' maps. `stores`: each version's
//! pages (its path's data sections up to it over its base's), the earlier version's run reading its own, as the
//! reader's does; `carried`, per file, the pages its data section carries.
void SplitChecks(const std::string &name, const std::vector<const LoggedFile *> &path,
				 const std::vector<const PageStore *> &stores, const CatalogModel &model,
				 const std::vector<std::set<uint64_t>> &carried) {
	std::vector<ChainFile> files;
	for (size_t i = 0; i < path.size(); i++) {
		ChainFile c;
		c.stream = &path[i]->Stream();
		c.map = &path[i]->map;
		c.header_bytes = path[i]->header_bytes;
		c.from = i == 0 ? Lsn() : path[i - 1]->last;
		c.until = path[i]->last;
		files.push_back(c);
	}
	auto merged = [&](size_t upto) {
		std::vector<const LogMap *> maps;
		std::vector<Lsn> from;
		for (size_t i = 0; i <= upto; i++) {
			maps.push_back(&path[i]->map);
			from.push_back(i == 0 ? Lsn() : path[i - 1]->last);
		}
		return MergeChainMaps(maps, from);
	};
	auto bounds_of = [&](size_t upto) {
		TailBounds b;
		b.first = path[0]->first;
		b.checkpoint = path[0]->headers->Set().checkpoint_lsn;
		b.last = path[upto]->last;
		return b;
	};
	auto fetch_of = [&stores](size_t upto) {
		const PageStore *store = stores[upto];
		return PageFetch([store](uint16_t file, uint32_t page, Page &out, bool whatever_allocated) {
			return whatever_allocated ? store->FetchAsCopied(file, page, out) : store->FetchForRedo(file, page, out);
		});
	};
	const std::function<void(uint64_t)> grow;
	const size_t last = path.size() - 1;
	const LogMap whole_map = merged(last);
	const TailBounds whole_bounds = bounds_of(last);
	const RecoveryPlan plans[] = {PlanCatalogRecovery(model), PlanRecovery(model)};
	const char *names[] = {"pass 1", "the rows' pass"};
	for (int k = 0; k < 2; k++) {
		const RecoveryPlan &plan = plans[k];
		std::vector<uint64_t> units;
		for (const auto &u : plan.units) {
			units.push_back(u.first);
		}
		for (const auto &d : plan.defining) {
			units.push_back(d.first);
		}
		for (const auto &g : plan.guarded) {
			units.push_back(g.first);
		}
		auto redo = [&](RecoveryRun &run, size_t from_file, size_t upto, const TailBounds &bounds) {
			std::vector<ChainFile> part(files.begin() + static_cast<std::ptrdiff_t>(from_file),
										files.begin() + static_cast<std::ptrdiff_t>(upto + 1));
			ChainRecordCursor cursor(part, units, true);
			run.Redo([&cursor](LogRecord &r) { return cursor.Next(r); }, bounds);
		};
		const PageFetch fetch = fetch_of(last);
		RecoveryRun whole(fetch, plan, grow, whole_map);
		redo(whole, 0, last, whole_bounds);
		const RecoveredState expected = whole.Finish(whole_bounds);
		for (size_t split = 0; split < last; split++) {
			// The earlier version (the path's files up to `split`; 0, its base alone, which keeps no stage in the
			// reader but resumes the same), its stage saved before its own undo.
			const LogMap early_map = merged(split);
			const PageFetch early_fetch = fetch_of(split);
			RecoveryRun early(early_fetch, plan, grow, early_map);
			redo(early, 0, split, bounds_of(split));
			std::vector<uint8_t> stage;
			early.Save([&stage](const uint8_t *b, size_t n) { stage.insert(stage.end(), b, b + n); });
			(void)early.Finish(bounds_of(split));  // its own version finished after: the stage is before it
			RecoveryRun later(fetch, plan, grow, whole_map);
			size_t at = 0;
			const bool loaded = later.Load(
				[&stage, &at](uint8_t *out, size_t n) {
					if (at + n > stage.size()) {
						throw FormatError("the stage read past its end");
					}
					std::memcpy(out, stage.data() + at, n);
					at += n;
				},
				[&](uint64_t key) {
					for (size_t i = split + 1; i <= last; i++) {
						if (carried[i].count(key)) {
							return true;
						}
					}
					return false;
				});
			if (!loaded) {
				// A page a later log backup carries holds state in it: not resumed from (the reader reads further
				// down, or the whole path). Not the stage of a pass whose pages no data section carries.
				Check(false, name + ", " + names[k] + ": the stage after file " + std::to_string(split) +
								 " is resumed from (no page of it carried later)");
				continue;
			}
			redo(later, split + 1, last, whole_bounds);
			const RecoveredState got = later.Finish(whole_bounds);
			const std::string differs = Differs(expected, got);
			Check(differs.empty() && at == stage.size(),
				  name + ", " + names[k] + ": resumed from the stage after file " + std::to_string(split) + " of " +
					  std::to_string(last) + " as over the whole path (" + std::to_string(expected.pages.size()) +
					  " pages, " + std::to_string(expected.undone) + " undone, " +
					  std::to_string(expected.unrecoverable.size()) + " unrecoverable, the stage " +
					  std::to_string(stage.size()) + " bytes" + (differs.empty() ? "" : "; differs: " + differs) + ")");
		}
	}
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

		// A transaction the logs hold nothing but a FORGET_XACT of ended before them; one with another record is open.
		LogMapBuilder builder(Lsn{9, 1, 1});
		auto add = [&](uint8_t op, uint64_t transaction, uint32_t block, uint8_t context) {
			LogRecord r;
			const uint8_t bytes[64] = {0};
			r.lsn = Lsn{3, block, 1};
			r.op = op;
			r.context = context;
			r.transaction = transaction;
			r.bytes = bytes;
			r.length = sizeof(bytes);
			r.fixed_length = 24;
			builder.Add(r);
		};
		add(log_op::FORGET_XACT, 20, 1, log_context::ABORTED_CLEANED);
		add(log_op::MODIFY_ROW, 21, 2, 0);
		add(log_op::FORGET_XACT, 21, 3, log_context::ABORTED_CLEANED);
		add(log_op::FORGET_XACT, 22, 4, 0x25);	// LCX_TRY_TRANSITION_TO_NON_CTR: about to be undone, not ended
		const LogMap forgets = builder.Finish(LogRuns());
		const LogMap twice = MergeChainMaps({&forgets, &forgets});
		Check(!forgets.transactions.at(20).Open() && forgets.transactions.at(21).Open() &&
				  !twice.transactions.at(20).Open() && twice.transactions.at(21).Open() &&
				  forgets.transactions.at(22).Open() && twice.transactions.at(22).Open(),
			  "a transaction only forgotten by the version cleaner is not open");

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

	{
		std::cout << "A redo stage: a version resumed from the one before it on its path (spec 090 C2b)" << std::endl;
		// The chain fixture's versions 2-4 (089's): chain_c00_full, then chain_c00-c02_log. T0 open across the full,
		// committed at c01; T1 begun after c01, open at c02's end (version 4 undoes it).
		const std::string chain = "test/data/backup/chain/";
		LoggedFile c0(context, chain + "chain_c00_full.bak");
		LoggedFile c1(context, chain + "chain_c00_log.trn");
		LoggedFile c2(context, chain + "chain_c01_log.trn");
		LoggedFile c3(context, chain + "chain_c02_log.trn");
		auto chain_pages = OpenBackupPages(context, *c0.headers);
		Page boot;
		chain_pages->store->ReadLive(1, 9, boot, "the test");
		const BootstrapTables chain_tables = ReadBootstrapTables(*chain_pages->store, ReadBootPage(boot));
		const CatalogModel chain_model = BuildCatalogModel(*chain_pages->store, chain_tables);
		const PageStore *chain_store = chain_pages->store.get();
		SplitChecks("chain c00-c02", {&c0, &c1, &c2, &c3}, {chain_store, chain_store, chain_store, chain_store},
					chain_model, std::vector<std::set<uint64_t>>(4));
		// On to c04's log backup (the full's path, read on past c03's differential): T1, open at c02's and c03's ends,
		// commits in c04's -- a stage before it holds T1's records, which the later end drops, and with them what was
		// noted for T1's units alone (the moves, the kept CIs).
		LoggedFile c4(context, chain + "chain_c03_log.trn");
		LoggedFile c5(context, chain + "chain_c04_log.trn");
		SplitChecks("chain c00-c04", {&c0, &c1, &c2, &c3, &c4, &c5}, std::vector<const PageStore *>(6, chain_store),
					chain_model, std::vector<std::set<uint64_t>>(6));
		{
			// A stage not this run's to resume from: one holding state of a page a later log backup carries (all,
			// here), and one of another plan -- refused, the run spent; the reader then resumes from further down or
			// reads the whole path.
			const RecoveryPlan pass1 = PlanCatalogRecovery(chain_model), rows = PlanRecovery(chain_model);
			const PageFetch fetch = [chain_store](uint16_t file, uint32_t page, Page &out, bool whatever_allocated) {
				return whatever_allocated ? chain_store->FetchAsCopied(file, page, out)
										  : chain_store->FetchForRedo(file, page, out);
			};
			const LogMap early_map = MergeChainMaps({&c0.map, &c1.map}, {Lsn(), c0.last});
			const LogMap later_map = MergeChainMaps({&c0.map, &c1.map, &c2.map}, {Lsn(), c0.last, c1.last});
			std::vector<ChainFile> files;
			for (const LoggedFile *f : {&c0, &c1}) {
				ChainFile c;
				c.stream = &f->Stream();
				c.map = &f->map;
				c.header_bytes = f->header_bytes;
				c.from = f == &c0 ? Lsn() : c0.last;
				c.until = f->last;
				files.push_back(c);
			}
			std::vector<uint64_t> units;
			for (const auto &u : pass1.units) {
				units.push_back(u.first);
			}
			TailBounds bounds;
			bounds.first = c0.first;
			bounds.checkpoint = c0.headers->Set().checkpoint_lsn;
			bounds.last = c1.last;
			RecoveryRun early(fetch, pass1, nullptr, early_map);
			ChainRecordCursor cursor(files, units, true);
			early.Redo([&cursor](LogRecord &r) { return cursor.Next(r); }, bounds);
			std::vector<uint8_t> stage;
			early.Save([&stage](const uint8_t *b, size_t n) { stage.insert(stage.end(), b, b + n); });
			auto source = [&stage](size_t &at) {
				return StageSource([&stage, &at](uint8_t *out, size_t n) {
					if (at + n > stage.size()) {
						throw FormatError("the stage read past its end");
					}
					std::memcpy(out, stage.data() + at, n);
					at += n;
				});
			};
			size_t at = 0;
			RecoveryRun all_carried(fetch, pass1, nullptr, later_map);
			const bool loaded = all_carried.Load(source(at), [](uint64_t) { return true; });
			const std::string spent = ErrorOf([&]() { all_carried.Redo([](LogRecord &) { return false; }, bounds); });
			Check(!loaded && !spent.empty(),
				  "a stage holding state of a page a later log backup carries is not resumed from, the run spent: " +
					  spent);
			at = 0;
			RecoveryRun other_plan(fetch, rows, nullptr, later_map);
			Check(!other_plan.Load(source(at), [](uint64_t) { return false; }),
				  "nor is a stage of another plan (pass 1's into the rows' pass)");
			at = 0;
			RecoveryRun same(fetch, pass1, nullptr, later_map);
			Check(same.Load(source(at), [](uint64_t) { return false; }) && at == stage.size(),
				  "the same stage, its plan's, nothing carried: resumed, read whole");
		}

		// bulk_logged: bl_full, bl_log_bulk (its data section a layer of 119 pages), bl_log; the store is the version's
		// layers. Resumed after bl_full, a page of the stage bl_log_bulk carries is dropped (D1: its copy is where redo
		// goes on from).
		LoggedFile b0(context, DIR + "bl_full.bak");
		LoggedFile b1(context, DIR + "bl_log_bulk.trn");
		LoggedFile b2(context, DIR + "bl_log.trn");
		auto base = OpenBackupPages(context, *b0.headers);
		OpenPagesOptions over;
		over.base = &base->index;
		over.log_extents = true;
		auto layer = OpenBackupPages(context, *b1.headers, over);
		OpenPagesOptions over_layer = over;
		over_layer.base = &layer->index;
		auto top = OpenBackupPages(context, *b2.headers, over_layer);
		std::vector<std::set<uint64_t>> carried(3);
		size_t noted = 0;
		for (size_t p = 0; p < layer->index.PassCount(); p++) {
			noted += layer->index.Pass(p).map.pages.size();
		}
		// As the reader builds it (review of #820): every page of every extent the data section maps, a zero unit's
		// too.
		ForEachMappedPage(layer->index, [&carried](uint16_t file, uint32_t page) {
			carried[1].insert(RecoveredState::PageKey(file, page));
		});
		// Every slot of every mapped extent (review of #820): the 119 pages with headers among them, and the zero units
		// and pads beside them -- eight a mapped extent.
		uint64_t extents = 0;
		bool headed = true;
		for (size_t p = 0; p < layer->index.PassCount(); p++) {
			extents += layer->index.Pass(p).map.ExtentCount();
			for (const CarriedPage &c : layer->index.Pass(p).map.pages) {
				headed = headed && carried[1].count(RecoveredState::PageKey(c.file, c.page));
			}
		}
		Check(headed && carried[1].size() == 8 * extents && carried[1].size() > noted,
			  "the carried set holds every page of every extent the data section maps: " +
				  std::to_string(carried[1].size()) + " pages of " + std::to_string(extents) + " extents, " +
				  std::to_string(noted) + " with headers");
		Check(noted == 119, "the data section's pages keep their headers from its mapping (review of #814): " +
								std::to_string(noted) + " of 119");
		top->store->ReadLive(1, 9, boot, "the test");
		const BootstrapTables bl_tables = ReadBootstrapTables(*top->store, ReadBootPage(boot));
		const CatalogModel bl_model = BuildCatalogModel(*top->store, bl_tables);
		SplitChecks("bulk_logged", {&b0, &b1, &b2}, {base->store.get(), layer->store.get(), top->store.get()}, bl_model,
					carried);
	}

	{
		// Spec 090 C2b (review of #814): a cached log entry built over another entry of the same files below -- its
		// base evicted from the opened-file cache and opened again -- is taken over with its chain, not built again
		// (which read its log again and kept a second chain). A DuckDB of its own: its cache holds this chain alone.
		DuckDB own(nullptr);
		RegisterMSSQLSettings(DBConfig::GetConfig(*own.instance));
		Connection own_con(own);
		auto &own_context = *own_con.context;
		auto history = ReadBackupHistory(own_context, {DIR + "*.[bt][ar][kn]"});
		history.logs_readable = true;
		const auto &v = history.versions.back();
		LogSteps logs;
		for (size_t step : v.logs) {
			logs.push_back({history.backups[step].paths, history.backups[step].position});
		}
		auto open = [&]() {
			return OpenAttachedBackup(own_context, "bl", history.backups[v.full].paths, nullptr, nullptr, {}, false,
									  false, true, false, history.backups[v.full].position, 1, logs);
		};
		auto first = open();
		const OpenedBackup *top = first->backup.get();
		const OpenedBackup *full_entry = top->Base()->Base().get();
		const auto stage = top->RedoStage();
		// The full's entry let go from the cache (its key: the full opened as a statement opens it), the log entries
		// kept.
		const std::string full_key = OpenBackup(own_context, history.backups[v.full].paths).cache_key;
		auto &cache = ObjectCache::GetObjectCache(own_context);
		Check(!full_key.empty() && cache.Get<OpenedBackup>(full_key).get() == full_entry,
			  "the full's entry is cached under the key a statement opens it by");
		cache.Delete(full_key);
		auto second = open();
		Check(
			second->backup.get() == top && second->backup->Base()->Base().get() == full_entry &&
				second->backup->RedoStage() == stage && stage,
			"a log entry over a base opened again takes its cached chain over: the same entries, its redo stage kept");
		Check(cache.Get<OpenedBackup>(full_key).get() == full_entry, "and the base taken over is the cache's again");
	}
	{
		// The same over a differential (chain's version 8: c03's differential over c00's full, then c04's and c05's log
		// backups): the overlay's entry let go, the log entries taken over with it, the full shared below.
		DuckDB own(nullptr);
		RegisterMSSQLSettings(DBConfig::GetConfig(*own.instance));
		Connection own_con(own);
		auto &own_context = *own_con.context;
		auto history = ReadBackupHistory(own_context, {"test/data/backup/chain/chain_c*.[bt][ar][kn]"});
		history.logs_readable = true;
		const auto &v = history.versions[7];
		LogSteps logs;
		for (size_t step : v.logs) {
			logs.push_back({history.backups[step].paths, history.backups[step].position});
		}
		const auto &full_paths = history.backups[v.full].paths;
		const auto &diff_paths = history.backups[v.diff].paths;
		auto open = [&]() {
			return OpenAttachedBackup(own_context, "ch", full_paths, nullptr, nullptr, diff_paths, false, false, true,
									  false, history.backups[v.full].position, history.backups[v.diff].position, logs);
		};
		auto first = open();
		const OpenedBackup *top = first->backup.get();
		const OpenedBackup *bottom = top;
		while (bottom->IsLogVersion()) {
			bottom = bottom->Base().get();
		}
		const OpenedBackup *full_entry = bottom->Base().get();
		const std::string overlay_key = OpenBackup(own_context, full_paths, diff_paths).cache_key;
		auto &cache = ObjectCache::GetObjectCache(own_context);
		Check(v.IsLog() && v.IsDifferential() && logs.size() == 2 && !overlay_key.empty() &&
				  cache.Get<OpenedBackup>(overlay_key).get() == bottom,
			  "a log version over a differential: its overlay's entry cached under the key a statement opens it by");
		cache.Delete(overlay_key);
		auto second = open();
		const OpenedBackup *bottom2 = second->backup.get();
		while (bottom2->IsLogVersion()) {
			bottom2 = bottom2->Base().get();
		}
		Check(second->backup.get() == top && bottom2 == bottom && bottom2->Base().get() == full_entry &&
				  cache.Get<OpenedBackup>(overlay_key).get() == bottom,
			  "its overlay opened again: the cached chain taken over, the overlay the cache's again, the full shared");
	}

	{
		std::cout << "The boot page's row redone (spec 090 C4, review of #824)" << std::endl;
		// boot_change (SQL Server 2025): each version's recovered boot page holds what its trailer records -- the level
		// 130 from version 2, the rename at 3 and its return at 5, the Cyrillic collation from 4 --, as the reader's
		// check after recovery takes it (CheckBootAgainstSet).
		auto history = ReadBackupHistory(context, {"test/data/backup/boot_change/*.[bt][ar][kn]"});
		history.logs_readable = true;
		Check(history.versions.size() == 5, "boot_change: five versions");
		for (size_t i = 0; i < history.versions.size(); i++) {
			const auto &v = history.versions[i];
			LogSteps logs;
			for (size_t step : v.logs) {
				logs.push_back({history.backups[step].paths, history.backups[step].position});
			}
			std::shared_ptr<const RecoveredBackup> stage;
			// A version refused is a failure named here, the later ones still checked.
			std::string checked = ErrorOf([&]() {
				auto attached =
					OpenAttachedBackup(context, "bc", history.backups[v.full].paths, nullptr, nullptr, {}, false, false,
									   true, false, history.backups[v.full].position, 1, logs);
				stage = attached->backup->RecoveredIfBuilt();
			});
			Page page;
			BootPage boot;
			if (stage && checked.empty()) {
				stage->store->ReadLive(1, 9, page, "the test");
				boot = ReadBootPage(page);
				checked = ErrorOf([&]() { CheckBootAgainstSet(boot, history.Last(v).set); });
			}
			const CollationRow *collation = CollationById(boot.collation_id);
			const std::string level = std::to_string(boot.compatibility_level);
			const std::string expected_name = i == 2 || i == 3 ? "bak_boot_renamed" : "bak_boot_change";
			const bool level_ok =
				i == 1 || i == 2 || i == 3 ? boot.compatibility_level == 130 : boot.compatibility_level != 130;
			const bool collation_ok =
				collation && std::string(collation->name) ==
								 (i >= 3 ? "Cyrillic_General_100_CI_AS" : "SQL_Latin1_General_CP1_CI_AS");
			Check(stage && checked.empty() && boot.database_name == expected_name && level_ok && collation_ok,
				  "version " + std::to_string(i + 1) + ": its recovered boot page " + boot.database_name + ", level " +
					  level + ", " + (collation ? collation->name : "?") +
					  (checked.empty() ? std::string() : " -- " + checked));
		}
	}

	if (failures) {
		std::cout << failures << " FAILED" << std::endl;
		return 1;
	}
	std::cout << "all passed" << std::endl;
	return 0;
}
