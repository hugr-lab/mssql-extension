// Spec 085 D9, task 22: the opened-file cache over the committed samples (test/data/backup).
//
// A second call on the same files takes the first's OpenedBackup from the DuckDB instance's
// ObjectCache and reads none of what it holds again; a striped set named in another order is the
// same key; a file whose version tag changed is a new key; mssql_backup_cache off opens anew; another
// DuckDB instance has its own cache. The shared state is read only through a statement's files bound
// to the thread: outside them a read is an internal error, never a read through a dead context. And
// statements on several connections read one cached backup at once.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "backup/backup_opened.hpp"
#include "backup/backup_scan_function.hpp"
#include "catalog/backup/mssql_backup_catalog.hpp"
#include "duckdb.hpp"
#include "duckdb/transaction/transaction.hpp"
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

//! The fetches a statement's files made.
uint64_t Fetches(const OpenedCatalog &catalog) {
	uint64_t n = 0;
	const auto &files = *catalog.opened.files;
	for (size_t i = 0; i < files.Source().FileCount(); i++) {
		n += files.Access(i).Fetches();
	}
	return n;
}

//! `text` inside a SQL string literal: every apostrophe doubled.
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

}  // namespace

int main() {
	std::cout << "test_backup_cache (spec 085 D9, task 22)" << std::endl;
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	Connection con(db);
	auto &context = *con.context;

	{
		auto first = OpenBackupCatalog(context, {DIR + "full.bak"});
		auto second = OpenBackupCatalog(context, {DIR + "full.bak"});
		Check(first->opened.backup.get() == second->opened.backup.get(),
			  "a second open of the same file takes the first's OpenedBackup");
		Check(!first->opened.cache_key.empty() && first->opened.cache_key == second->opened.cache_key,
			  "the two opens have one cache key");
		Check(first->pages == second->pages && first->tables == second->tables,
			  "and its pages and base tables: built once, not again");
		Check(Fetches(*second) < Fetches(*first),
			  "the second open reads less: the headers, pages and base tables are not read again (" +
				  std::to_string(Fetches(*first)) + " fetches, then " + std::to_string(Fetches(*second)) + ")");
		Check(first->Model().tables.size() == second->Model().tables.size() && !second->Model().tables.empty(),
			  "the second open's model lists the same tables");
		Check(first->opened.files.get() != second->opened.files.get(), "each open has its own files");
	}

	{
		auto a = OpenBackupCatalog(context, {DIR + "stripe_1.bak", DIR + "stripe_2.bak"});
		auto b = OpenBackupCatalog(context, {DIR + "stripe_2.bak", DIR + "stripe_1.bak"});
		Check(a->opened.backup.get() == b->opened.backup.get(),
			  "a striped set named in another order is the same backup");
		BindFiles bound(b->Binding());
		bool read = false;
		try {
			Page boot;
			b->pages->store->ReadLive(1, 9, boot, "the boot page");
			read = true;
		} catch (std::exception &e) {
			std::cout << "  " << e.what() << std::endl;
		}
		Check(read, "and reads through the second statement's files, mapped by path");
	}

	{
		auto cached = OpenBackupCatalog(context, {DIR + "full.bak"});
		bool refused = false;
		try {
			Page boot;
			cached->pages->store->ReadLive(1, 9, boot, "the boot page");
		} catch (InternalException &e) {
			refused = std::string(e.what()).find("outside the statement") != std::string::npos;
		}
		Check(refused, "a read of a cached backup with no statement files bound is an internal error");
	}

	{
		con.Query("SET mssql_backup_cache = false");
		auto a = OpenBackupCatalog(context, {DIR + "full.bak"});
		auto b = OpenBackupCatalog(context, {DIR + "full.bak"});
		Check(a->opened.cache_key.empty() && a->opened.backup.get() != b->opened.backup.get(),
			  "mssql_backup_cache off: every open is its own");
		con.Query("RESET mssql_backup_cache");
	}

	{
		// A copy whose modification time moves: the same bytes, another version tag, another key.
		const auto dir = std::filesystem::temp_directory_path() /
						 ("mssql_backup_cache_" + std::to_string(reinterpret_cast<uintptr_t>(&context)));
		std::filesystem::create_directories(dir);
		const auto copy = dir / "full.bak";
		std::filesystem::copy_file(DIR + "full.bak", copy, std::filesystem::copy_options::overwrite_existing);
		auto before = OpenBackupCatalog(context, {copy.string()});
		std::filesystem::last_write_time(copy, std::filesystem::last_write_time(copy) + std::chrono::seconds(10));
		auto after = OpenBackupCatalog(context, {copy.string()});
		Check(before->opened.backup.get() != after->opened.backup.get() &&
				  before->opened.cache_key != after->opened.cache_key,
			  "a file whose version tag changed is opened anew, never trusted");
		Check(after->Model().tables.size() == before->Model().tables.size(), "and reads as before");
		std::filesystem::remove_all(dir);
	}

	{
		DuckDB other_db(nullptr);
		other_db.LoadStaticExtension<MssqlExtension>();
		Connection other(other_db);
		auto here = OpenBackupCatalog(context, {DIR + "full.bak"});
		auto there = OpenBackupCatalog(*other.context, {DIR + "full.bak"});
		Check(here->opened.backup.get() != there->opened.backup.get(),
			  "another DuckDB instance in the process has its own cache");
	}

	{
		const std::string count = "SELECT count(*) FROM mssql_backup_scan('" + DIR + "full_zstd.bak', 'dbo', 'items')";
		const int64_t expected = ScalarInt(con, count);
		Check(expected > 0, "the scan reads the sample's rows (" + std::to_string(expected) + ")");
		std::atomic<int> wrong{0};
		std::vector<std::thread> threads;
		for (int t = 0; t < 4; t++) {
			threads.emplace_back([&]() {
				Connection mine(db);
				for (int i = 0; i < 10; i++) {
					if (ScalarInt(mine, count) != expected) {
						wrong++;
					}
				}
			});
		}
		for (auto &t : threads) {
			t.join();
		}
		Check(wrong.load() == 0, "four connections scanning one cached compressed backup at once read every row");
	}

	{
		// A cold cache raced: four connections of a new instance open and scan one backup at once; one
		// builds its stages, the others wait for it or build their own entry, and every count is whole.
		DuckDB cold_db(nullptr);
		cold_db.LoadStaticExtension<MssqlExtension>();
		std::atomic<int> ready{0};
		std::vector<int64_t> counts(4, 0);
		std::vector<std::thread> threads;
		for (int t = 0; t < 4; t++) {
			threads.emplace_back([&, t]() {
				Connection mine(cold_db);
				ready++;
				while (ready.load() < 4) {
				}
				counts[t] = ScalarInt(
					mine, "SELECT count(*) FROM mssql_backup_scan('" + DIR + "stripe_zstd_*.bak', 'dbo', 'items')");
			});
		}
		for (auto &t : threads) {
			t.join();
		}
		bool same = counts[0] > 0;
		for (auto c : counts) {
			same = same && c == counts[0];
		}
		Check(same, "four connections of a cold instance open one striped compressed backup at once and agree (" +
						std::to_string(counts[0]) + " rows each)");
	}

	{
		// The info function's headers and a catalog call share the entry.
		auto info = OpenBackup(context, {DIR + "full_xpress.bak"});
		auto catalog = OpenBackupCatalog(context, {DIR + "full_xpress.bak"});
		Check(info.backup.get() == catalog->opened.backup.get(),
			  "mssql_backup_info's open and a catalog's share one entry");
	}

	{
		// Task 23: an attached backup's name is the backup; every statement takes the model its ATTACH
		// built and the page lists its scans walked, and opens its own files.
		con.Query("ATTACH '" + DIR + "full.bak' AS bk (TYPE mssql_backup)");
		auto a = OpenBackupCatalog(context, {"bk"});
		auto b = OpenBackupCatalog(context, {"bk"});
		Check(a->opened.backup.get() == b->opened.backup.get() && a->model.get() == b->model.get() && a->unit_pages &&
				  a->unit_pages == b->unit_pages,
			  "two statements on an attached backup share its opened backup, model and page lists");
		Check(a->opened.files.get() != b->opened.files.get(), "and open their own files");
		const CatalogTable *items = a->Model().FindTable("dbo", "items");
		uint64_t in_row = 0;
		if (items) {
			for (const auto &u : items->units) {
				if (u.unit.type == 1) {
					in_row = u.unit.auid;
				}
			}
		}
		Check(ScalarInt(con, "SELECT count(*) FROM bk.dbo.items") == 2000, "a scan of the attached table");
		bool walked = false;
		auto pages = a->unit_pages->Get(in_row, [&walked]() {
			walked = true;
			return std::vector<PagePointer>();
		});
		Check(in_row != 0 && !walked && pages && !pages->empty(),
			  "its in-row unit's pages are kept: a later scan walks no IAM chain");
		// Pinned by the catalog, whatever the cache setting: an ATTACH made with it off is opened once.
		con.Query("SET mssql_backup_cache = false");
		con.Query("ATTACH '" + DIR + "full_xpress.bak' AS bx (TYPE mssql_backup)");
		auto c = OpenBackupCatalog(context, {"bx"});
		auto d = OpenBackupCatalog(context, {"bx"});
		Check(c->opened.backup.get() == d->opened.backup.get(), "with mssql_backup_cache off, the ATTACH's backup");
		con.Query("SET mssql_backup_cache = true");
		con.Query("DETACH bk");
		con.Query("DETACH bx");
	}

	{
		// A case-sensitive database's columns that differ only in case are read under a suffix no column of
		// the table has, never refused; spaces and quotes stay as they are.
		CatalogTable t;
		t.schema_name = "dbo";
		t.name = "cs";
		const char *names[] = {"Id", "ID", "id", "my col", "Other \"Col\"", "ID_1"};
		int32_t id = 1;
		for (const char *n : names) {
			CatalogColumn c;
			c.column_id = id++;
			c.name = n;
			c.system_type_id = 56;	// int
			c.type_name = c.system_type_name = "int";
			c.max_length = 4;
			t.columns.push_back(c);
		}
		AssignDuckDBNames(t.columns);
		const auto columns = ScanColumnsOf(t, TypeForms());
		const std::vector<std::string> want = {"Id", "ID_2", "id_3", "my col", "Other \"Col\"", "ID_1"};
		Check(std::vector<std::string>(columns.names.begin(), columns.names.end()) == want,
			  "columns that differ only in case read as Id, ID_2, id_3: a real column ID_1 keeps its name");
	}

	{
		// Task 24: a differential over its full is its own entry, keyed by both backups' files, whose
		// base is the full's entry; a second statement takes it and reads nothing it holds again.
		auto full = OpenBackupCatalog(context, {DIR + "full.bak"});
		auto a = OpenBackupCatalog(context, {DIR + "full.bak"}, true, CatalogScope(), {DIR + "diff.bak"});
		auto b = OpenBackupCatalog(context, {DIR + "full.bak"}, true, CatalogScope(), {DIR + "diff.bak"});
		Check(a->opened.backup.get() == b->opened.backup.get() && !a->opened.cache_key.empty(),
			  "a differential over its full is cached, keyed by both backups' files");
		Check(a->opened.backup->Base().get() == full->opened.backup.get(),
			  "and its base is the full's entry, not a second open of the full");
		Check(a->opened.backup.get() != full->opened.backup.get() && a->pages != full->pages,
			  "the overlay's pages are its own: the differential's index over the full's");
		const CatalogTable *items = a->Model().FindTable("dbo", "items");
		Check(items && items->row_count == 2500, "the overlay's catalog counts the differential's rows (2500 items)");
		Check(Fetches(*b) < Fetches(*a) || Fetches(*b) == 0, "a second open of the overlay reads less");
		// The full's entry evicted (each entry goes on its own) and opened anew while the overlay's stays:
		// the overlay still reads through its own base, bound to the statement's files of the full.
		ObjectCache::GetObjectCache(context).Delete(full->opened.cache_key);
		auto again = OpenBackupCatalog(context, {DIR + "full.bak"});
		Check(again->opened.backup.get() != full->opened.backup.get(), "the full opened anew after its eviction");
		const int64_t rows = ScalarInt(con, "SELECT count(*) FROM mssql_backup_scan('" + DIR +
												"full.bak', 'dbo', 'events', diff := '" + DIR + "diff.bak')");
		Check(rows == 2572, "and the cached overlay over its old base still reads (" + std::to_string(rows) + " rows)");
		auto entry = ObjectCache::GetObjectCache(context).Get<OpenedBackup>(full->opened.cache_key);
		Check(entry.get() == a->opened.backup->Base().get(),
			  "and its base is the full's entry again: one copy of the full, counted (review of #575)");
	}

	{
		// Task 24b: a history's folder grows; mssql_backup_refresh takes the new backups in and keeps a
		// version read before by its backups and files, not by its number.
		const auto dir = std::filesystem::temp_directory_path() /
						 ("mssql_backup_history_" + std::to_string(reinterpret_cast<uintptr_t>(&db)));
		std::filesystem::remove_all(dir);
		std::filesystem::create_directories(dir);
		std::filesystem::copy_file(DIR + "full.bak", dir / "a_full.bak");
		std::filesystem::copy_file(DIR + "diff.bak", dir / "b_diff.bak");
		const std::string glob = InLiteral((dir / "*.bak").string());
		auto attach = con.Query("ATTACH '" + glob + "' AS hr (TYPE mssql_backup, history true)");
		Check(!attach->HasError(),
			  "a history of a full and its differential attached " + (attach->HasError() ? attach->GetError() : ""));
		auto pinned = con.Query("ATTACH '" + glob + "' AS hp (TYPE mssql_backup, history true, snapshot_version 1)");
		Check(!pinned->HasError(), "the same, snapshot_version 1");
		Check(ScalarInt(con, "SELECT count(*) FROM hr.items") == 2500, "the differential's rows");
		auto diff_before = OpenBackupCatalog(context, {"hr"});
		Check(ScalarInt(con, "SELECT versions_before * 10 + versions FROM mssql_backup_refresh('hr')") == 22,
			  "a refresh with nothing new: 2 versions before and after");
		// A copy-only full that finished between the full and the differential: the differential moves from
		// version 2 to 3 and keeps its state.
		std::filesystem::copy_file(DIR + "full_xpress.bak", dir / "a_copy_only.bak");
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hr')") == 3,
			  "a refresh takes a copy-only full in: 3 versions");
		Check(ScalarInt(con, "SELECT snapshot_id FROM hr.snapshots() WHERE backup_type = 'differential'") == 3,
			  "the differential, finished last, is version 3 now");
		auto diff_after = OpenBackupCatalog(context, {"hr"});
		Check(diff_after->opened.backup.get() == diff_before->opened.backup.get(),
			  "and keeps the state read as version 2 (the same opened backup)");
		Check(ScalarInt(con, "SELECT count(*) FROM hr.items AT (VERSION => 1)") == 2000,
			  "version 1, the full, still reads");
		// snapshot_version 1 pins the full by its backup, wherever it lands.
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hp')") == 3, "the pinned history refreshed");
		Check(ScalarInt(con, "SELECT snapshot_id FROM hp.snapshots() WHERE is_default") == 1 &&
				  ScalarInt(con, "SELECT count(*) FROM hp.items") == 2000,
			  "snapshot_version 1 still the full (2000 items)");
		// Spec 090 C5: a point in time chosen by snapshot_time is the default over every refresh -- a file touched or
		// away for a while and back --, never its log backup's end.
		{
			const auto points = dir / "points";
			std::filesystem::create_directories(points);
			const std::string from = "test/data/backup/chain_shapes/";
			for (const char *f : {"csh_full1.bak", "csh_log1.trn", "csh_log2.trn"}) {
				std::filesystem::copy_file(from + f, points / f);
			}
			auto at = con.Query("ATTACH '" + InLiteral((points / "csh_*").string()) +
								"' AS pt (TYPE mssql_backup, history true, recovery true, "
								"snapshot_time TIMESTAMP '2026-12-20 22:54:30.203')");
			Check(!at->HasError(), "a history at a point in time " + (at->HasError() ? at->GetError() : ""));
			const std::string made = "SELECT count(*) FROM pt.dbo.made";
			const auto rows = ScalarInt(con, made);
			Check(rows != ScalarInt(con, "SELECT count(*) FROM pt.dbo.made AT (VERSION => 3)"),
				  "whose rows are not the log backup's end's");
			std::filesystem::last_write_time(
				points / "csh_log1.trn",
				std::filesystem::last_write_time(points / "csh_log1.trn") + std::chrono::seconds(10));
			Check(!con.Query("SELECT * FROM mssql_backup_refresh('pt')")->HasError() && ScalarInt(con, made) == rows,
				  "the same point after a file was touched");
			std::filesystem::copy_file(from + "csh_full2.bak", points / "csh_full2.bak");
			std::filesystem::rename(points / "csh_log2.trn", dir / "away");
			Check(!con.Query("SELECT * FROM mssql_backup_refresh('pt')")->HasError(), "its log backup away");
			std::filesystem::rename(dir / "away", points / "csh_log2.trn");
			Check(!con.Query("SELECT * FROM mssql_backup_refresh('pt')")->HasError() && ScalarInt(con, made) == rows,
				  "the same point once it is back");
			con.Query("DETACH pt");
			// One the files do not reach yet: asked again at a refresh that brings the log backup holding it.
			std::filesystem::rename(points / "csh_log2.trn", dir / "away");
			std::filesystem::remove(points / "csh_full2.bak");
			at = con.Query("ATTACH '" + InLiteral((points / "csh_*").string()) +
						   "' AS pt (TYPE mssql_backup, history true, recovery true, "
						   "snapshot_time TIMESTAMP '2026-12-20 22:54:30.203')");
			Check(!at->HasError() && con.Query(made)->HasError(), "a time past the files' end: the version before it");
			std::filesystem::rename(dir / "away", points / "csh_log2.trn");
			Check(!con.Query("SELECT * FROM mssql_backup_refresh('pt')")->HasError() && ScalarInt(con, made) == rows,
				  "the point, once its log backup is there");
			con.Query("DETACH pt");
		}
		// A file read before, touched: its version is a new state, opened and checked against the refresh.
		std::filesystem::last_write_time(
			dir / "a_full.bak", std::filesystem::last_write_time(dir / "a_full.bak") + std::chrono::seconds(10));
		auto stale = con.Query("SELECT count(*) FROM hr.items AT (VERSION => 1)");
		Check(stale->HasError() && stale->GetError().find("changed since it was attached") != std::string::npos,
			  "a file touched since the refresh refused by name");
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hr')") == 3, "refreshed again");
		Check(ScalarInt(con, "SELECT count(*) FROM hr.items AT (VERSION => 1)") == 2000 &&
				  ScalarInt(con, "SELECT count(*) FROM hr.items") == 2500,
			  "and the touched full reads again, alone and under the differential");
		// A file renamed: the refresh follows it.
		std::filesystem::rename(dir / "b_diff.bak", dir / "c_diff.bak");
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hr')") == 3 &&
				  ScalarInt(con, "SELECT count(*) FROM hr.items") == 2500,
			  "a renamed differential read at its new path after a refresh");
		// A version is resolved when a query is bound, to its backups and files, and the query keeps them to its
		// end; a transaction keeps the versions its first touch saw (spec 090 C6), so a refresh made meanwhile
		// reaches the next one.
		{
			Connection other(db);
			// Submitted, so bound and streaming, before the refresh; read after it.
			auto streaming = con.Submit("SELECT id FROM hr.items AT (VERSION => 3)");
			Check(!streaming->HasError(), "a query of version 3, the differential, bound");
			std::filesystem::copy_file(DIR + "full_zstd.bak", dir / "a_copy_only_2.bak");
			Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('hr')") == 4,
				  "another connection refreshes: 4 versions, the differential now version 4");
			int64_t streamed = 0;
			while (!streaming->HasError()) {
				auto chunk = streaming->Fetch();
				if (!chunk || chunk->size() == 0) {
					break;
				}
				streamed += static_cast<int64_t>(chunk->size());
			}
			Check(!streaming->HasError() && streamed == 2500,
				  "the query bound before the refresh reads the version its bind named (" + std::to_string(streamed) +
					  " items)");
			streaming.reset();
			Check(ScalarInt(con, "SELECT count(*) FROM hr.items AT (VERSION => 3)") == 2000 &&
					  ScalarInt(con, "SELECT count(*) FROM mssql_backup_scan('hr', 'dbo', 'items', version := 3)") ==
						  2000,
				  "the next query's version 3 is the new copy-only full, through the catalog and the file functions");
			con.Query("BEGIN");
			Check(ScalarInt(con, "SELECT count(*) FROM hr.snapshots()") == 4, "a transaction reads 4 versions");
			std::filesystem::copy_file(DIR + "stripe_1.bak", dir / "a_stripe_1.bak");
			std::filesystem::copy_file(DIR + "stripe_2.bak", dir / "a_stripe_2.bak");
			Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('hr')") == 5,
				  "another connection refreshes: 5 versions (a striped full)");
			Check(ScalarInt(con, "SELECT count(*) FROM hr.snapshots()") == 4 &&
					  ScalarInt(con, "SELECT count(*) FROM mssql_backup_snapshots('hr')") == 4,
				  "the transaction's next statement still reads 4 (spec 090 C6)");
			con.Query("COMMIT");
			Check(ScalarInt(con, "SELECT count(*) FROM hr.snapshots()") == 5, "the next transaction reads 5");
			// A file read before, touched and refreshed: the next query opens its version anew.
			Check(ScalarInt(con, "SELECT count(*) FROM hr.items AT (VERSION => 1)") == 2000, "version 1, the full");
			std::filesystem::last_write_time(
				dir / "a_full.bak", std::filesystem::last_write_time(dir / "a_full.bak") + std::chrono::seconds(20));
			Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('hr')") == 5,
				  "another connection refreshes past the touched full");
			Check(ScalarInt(con, "SELECT count(*) FROM hr.items AT (VERSION => 1)") == 2000,
				  "the next query reads the touched full as refreshed");
			// A query bound on a version that a refresh then drops (its full touched: a new key) reads it to its
			// end, its state held by the query.
			auto held = con.Submit("SELECT id FROM hr.items AT (VERSION => 1)");
			Check(!held->HasError(), "a query of version 1 bound");
			std::filesystem::last_write_time(
				dir / "a_full.bak", std::filesystem::last_write_time(dir / "a_full.bak") + std::chrono::seconds(20));
			Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('hr')") == 5,
				  "another connection refreshes: version 1's key dropped");
			int64_t held_rows = 0;
			while (!held->HasError()) {
				auto chunk = held->Fetch();
				if (!chunk || chunk->size() == 0) {
					break;
				}
				held_rows += static_cast<int64_t>(chunk->size());
			}
			Check(!held->HasError() && held_rows == 2000, "the dropped version read to the query's end (" +
															  std::to_string(held_rows) + " items)" +
															  (held->HasError() ? held->GetError() : ""));
			held.reset();
			// A prepared listing pins its version again at every EXECUTE: the default's key dropped by a refresh
			// (its full touched) is not the version an EXECUTE after it looks for (review of #581: the bind data
			// kept the statement cache, so every EXECUTE asked for the PREPARE's key and failed for good).
			auto prepared = con.Query("PREPARE listed AS SELECT count(*) FROM mssql_backup_tables('hr')");
			Check(!prepared->HasError(),
				  "a listing of the attached name prepared " + (prepared->HasError() ? prepared->GetError() : ""));
			const int64_t listed = ScalarInt(con, "EXECUTE listed");
			std::filesystem::last_write_time(
				dir / "a_full.bak", std::filesystem::last_write_time(dir / "a_full.bak") + std::chrono::seconds(20));
			Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('hr')") == 5,
				  "another connection refreshes: the default's key dropped");
			Check(listed > 0 && ScalarInt(con, "EXECUTE listed") == listed,
				  "the prepared listing executed after the refresh lists the default again");
			con.Query("DEALLOCATE listed");
			// A file function on the name pins its version at bind, by its key (PinAttachedVersion): what its init
			// and a deserialized plan find the version by. The differential's number pinned, an earlier backup
			// then gone (the numbers move down), the key still finds the differential.
			const int64_t diff_number =
				ScalarInt(con, "SELECT snapshot_id FROM hr.snapshots() WHERE backup_type = 'differential'");
			BackupAt pinned;
			pinned.unit = "version";
			pinned.value = Value::BIGINT(diff_number);
			PinAttachedVersion(context, "hr", pinned);
			const auto diff_backup = FindAttachedBackup(context, "hr", pinned);
			Check(!pinned.key.empty() && diff_backup && diff_backup->backup->Base(),
				  "the differential's number pinned to its key");
			std::filesystem::rename(dir / "a_copy_only.bak", dir / "a_copy_only.bak.away");
			Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('hr')") == 4,
				  "another connection refreshes without a copy-only full: 4 versions");
			Check(ScalarInt(con, "SELECT snapshot_id FROM hr.snapshots() WHERE backup_type = 'differential'") ==
					  diff_number - 1,
				  "the differential is one lower now");
			const auto again = FindAttachedBackup(context, "hr", pinned);
			Check(again && again.get() == diff_backup.get(), "the pinned key finds the differential at its new number");
			// A key no version has and no one holds: refused by name.
			BackupAt gone = pinned;
			gone.key += "/gone";
			bool refused_gone = false;
			try {
				FindAttachedBackup(context, "hr", gone);
			} catch (std::exception &e) {
				refused_gone = std::string(e.what()).find("run the query again") != std::string::npos;
			}
			Check(refused_gone, "a pinned version no longer among the files refused by name");
			// Two versions of one table in one query are two scans (their keys differ), not one merged.
			Check(ScalarInt(con,
							"SELECT count(*) FROM (SELECT id FROM hr.items AT (VERSION => 1) UNION ALL "
							"SELECT id FROM hr.items AT (VERSION => " +
								std::to_string(diff_number - 1) + "))") == 4500,
				  "a UNION ALL of the full and the differential: 2000 + 2500");
			std::filesystem::rename(dir / "a_copy_only.bak.away", dir / "a_copy_only.bak");
			Check(ScalarInt(other, "SELECT versions FROM mssql_backup_refresh('hr')") == 5,
				  "the full back: 5 versions");
			// The default version read, dropped from the catalog by another connection's refresh (its files gone)
			// and back since, is the default again after a refresh: the catalog holds its state (re-review of
			// #579: the refresh found it among the refreshing side's own states and left the catalog's without it,
			// so a lookup with no AT -- the database size, the default schema -- threw).
			con.Query("BEGIN");
			const int64_t default_rows = ScalarInt(con, "SELECT count(*) FROM hr.items");
			auto files = con.Query(
				"SELECT unnest(CASE WHEN len(diff_files) > 0 THEN diff_files ELSE full_files END) "
				"FROM hr.snapshots() WHERE is_default");
			std::vector<std::string> moved;
			while (!files->HasError()) {
				auto chunk = files->Fetch();
				if (!chunk || chunk->size() == 0) {
					break;
				}
				for (idx_t r = 0; r < chunk->size(); r++) {
					moved.push_back(chunk->GetValue(0, r).ToString());
				}
			}
			Check(!moved.empty(), "the default version's files");
			for (const auto &f : moved) {
				std::filesystem::rename(f, f + ".away");
			}
			auto fewer = other.Query("SELECT versions FROM mssql_backup_refresh('hr')");
			Check(!fewer->HasError(), "another connection refreshes without the default's files");
			for (const auto &f : moved) {
				std::filesystem::rename(f + ".away", f);
			}
			Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hr')") == 5,
				  "the transaction refreshes with them back: 5 versions");
			auto size = other.Query("SELECT count(*) FROM pragma_database_size() WHERE database_name = 'hr'");
			Check(!size->HasError() && ScalarInt(other, "SELECT count(*) FROM hr.items") == default_rows,
				  "the default version read with no AT, its size too " + (size->HasError() ? size->GetError() : ""));
			con.Query("COMMIT");
		}
		// A version of several files -- a striped full whose files sort by name against their family order, a
		// full and its differential -- is pinned by all of them: the key the history gives (by family) is the
		// one its opened backup gives, and a file of it touched makes the version a new one.
		{
			const auto many = std::filesystem::temp_directory_path() /
							  ("mssql_backup_many_" + std::to_string(reinterpret_cast<uintptr_t>(&db)));
			std::filesystem::remove_all(many);
			std::filesystem::create_directories(many);
			std::filesystem::copy_file(DIR + "full.bak", many / "a_full.bak");
			std::filesystem::copy_file(DIR + "diff.bak", many / "b_diff.bak");
			std::filesystem::copy_file(DIR + "stripe_2.bak", many / "c_s2.bak");  // family 2 first by name
			std::filesystem::copy_file(DIR + "stripe_1.bak", many / "d_s1.bak");
			auto attached_many = con.Query("ATTACH '" + InLiteral((many / "*.bak").string()) +
										   "' AS hm (TYPE mssql_backup, history true)");
			Check(!attached_many->HasError(), "a history with a striped full attached " +
												  (attached_many->HasError() ? attached_many->GetError() : ""));
			const int64_t striped = ScalarInt(
				con, "SELECT snapshot_id FROM hm.snapshots() WHERE len(full_files) = 2 AND backup_type = 'full'");
			const int64_t with_diff =
				ScalarInt(con, "SELECT snapshot_id FROM hm.snapshots() WHERE backup_type = 'differential'");
			auto pin = [&](int64_t number) {
				BackupAt at;
				at.unit = "version";
				at.value = Value::BIGINT(number);
				PinAttachedVersion(context, "hm", at);
				return at;
			};
			const BackupAt striped_at = pin(striped);
			const BackupAt diff_at = pin(with_diff);
			const auto striped_backup = FindAttachedBackup(context, "hm", striped_at);
			const auto diff_backup = FindAttachedBackup(context, "hm", diff_at);
			Check(striped_backup && striped_backup->backup->Headers().families.size() == 2 &&
					  MSSQLBackupCatalog::StateKey(*striped_backup) == striped_at.key,
				  "the striped full's key from the history is its opened backup's (both files, by family)");
			Check(
				diff_backup && diff_backup->backup->Base() && MSSQLBackupCatalog::StateKey(*diff_backup) == diff_at.key,
				"and the full + differential's (the full's file and the differential's)");
			Check(
				ScalarInt(con, "SELECT count(*) FROM hm.items AT (VERSION => " + std::to_string(striped) + ")") == 2000,
				"the striped full read");
			// One stripe touched: the striped version is a new one; the old key, held by no query, is refused.
			std::filesystem::last_write_time(
				many / "d_s1.bak", std::filesystem::last_write_time(many / "d_s1.bak") + std::chrono::seconds(10));
			Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hm')") == 3, "refreshed: 3 versions");
			bool striped_refused = false;
			try {
				FindAttachedBackup(context, "hm", striped_at);
			} catch (std::exception &e) {
				striped_refused = std::string(e.what()).find("run the query again") != std::string::npos;
			}
			Check(striped_refused, "a stripe touched: the striped version's old key refused by name");
			Check(FindAttachedBackup(context, "hm", diff_at).get() == diff_backup.get(),
				  "the full + differential, none of its files touched, still found by its key");
			Check(
				ScalarInt(con, "SELECT count(*) FROM hm.items AT (VERSION => " + std::to_string(striped) + ")") == 2000,
				"the next query reads the striped full anew");
			// The full touched: the differential's version (the full's file in its key) is a new one too.
			std::filesystem::last_write_time(
				many / "a_full.bak", std::filesystem::last_write_time(many / "a_full.bak") + std::chrono::seconds(10));
			Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hm')") == 3, "refreshed again");
			bool diff_refused = false;
			try {
				FindAttachedBackup(context, "hm", diff_at);
			} catch (std::exception &e) {
				diff_refused = std::string(e.what()).find("run the query again") != std::string::npos;
			}
			Check(diff_refused, "its full touched: the differential's old key refused by name");
			Check(ScalarInt(con, "SELECT count(*) FROM hm.items AT (VERSION => " + std::to_string(with_diff) + ")") ==
					  2500,
				  "the next query reads the full + differential anew");
			con.Query("DETACH hm");
			std::filesystem::remove_all(many);
		}
		auto refused = con.Query("SELECT * FROM mssql_backup_refresh('nope')");
		Check(refused->HasError() && refused->GetError().find("is not a backup attached") != std::string::npos,
			  "a refresh of no attached backup refused");
		// A file whose name has glob characters, found by a glob, is opened again as itself (review of #579:
		// `s[1].bak` was taken for a glob that matches `s1.bak`).
		{
			const auto odd = std::filesystem::temp_directory_path() /
							 ("mssql_backup_glob_" + std::to_string(reinterpret_cast<uintptr_t>(&db)));
			std::filesystem::remove_all(odd);
			std::filesystem::create_directories(odd);
			std::filesystem::copy_file(DIR + "full.bak", odd / "s[1].bak");
			const std::string pattern = InLiteral((odd / "*.bak").string());
			Check(ScalarInt(con, "SELECT count(*) FROM mssql_backup_scan('" + pattern +
									 "', 'dbo', 'items', version := 1)") == 2000,
				  "a history's file named s[1].bak read as itself");
			std::filesystem::remove_all(odd);
		}
		con.Query("DETACH hp");
		con.Query("DETACH hr");
		std::filesystem::remove_all(dir);
	}

	{
		// One registration of the query states a connection, whatever aliases it reads (review of #580's
		// merge: one an alias name, never unregistered, each paid for on every later query).
		Connection cycling(db);
		auto query_states = [&]() {
			size_t n = 0;
			for (const auto &state : cycling.context->registered_state->States()) {
				n += dynamic_cast<MSSQLBackupQueryStates *>(state.get()) != nullptr;
			}
			return n;
		};
		bool read = true;
		for (int i = 0; i < 4; i++) {
			const std::string alias = "cycle_" + std::to_string(i);
			read =
				read && !cycling.Query("ATTACH '" + DIR + "full.bak' AS " + alias + " (TYPE mssql_backup)")->HasError();
			read = read && ScalarInt(cycling, "SELECT count(*) FROM mssql_backup_tables('" + alias + "')") > 0;
			read = read && !cycling.Query("DETACH " + alias)->HasError();
		}
		Check(read && query_states() == 1,
			  "four aliases attached, read and detached in turn: one query-state "
			  "registration (" +
				  std::to_string(query_states()) + ")");
		// Two aliases of one backup, another filter each, read in ONE query: their states share a StateKey
		// (the files), never their entries (each its catalog's, its filter's).
		bool attached =
			!cycling.Query("ATTACH '" + DIR + "full.bak' AS only_items (TYPE mssql_backup, table_filter '^items$')")
				 ->HasError() &&
			!cycling.Query("ATTACH '" + DIR + "full.bak' AS only_events (TYPE mssql_backup, table_filter '^events$')")
				 ->HasError();
		// One query, a digit each: only_items' items, only_events' events (1 each), anything else (0).
		const int64_t listed =
			ScalarInt(cycling,
					  "SELECT count(*) FILTER (WHERE database_name = 'only_items' AND table_name = 'items') + "
					  "10 * count(*) FILTER (WHERE database_name = 'only_events' AND table_name = 'events') + "
					  "100 * count(*) FILTER (WHERE NOT ((database_name = 'only_items' AND table_name = 'items') OR "
					  "(database_name = 'only_events' AND table_name = 'events'))) "
					  "FROM duckdb_tables() WHERE database_name IN ('only_items', 'only_events')");
		Check(attached && listed == 11, "two filtered aliases of one backup in one query keep their own tables (" +
											std::to_string(listed) + ", 11 expected)");
		cycling.Query("DETACH only_items");
		cycling.Query("DETACH only_events");
	}

	{
		// Spec 090 C1: a folder backups come into and leave. A log backup still being copied in, a file that is
		// no backup and another database's newer full are left out, not the history; the log backup once whole is
		// a version over the differential it ends with; one removed leaves the history.
		const auto dir = std::filesystem::temp_directory_path() /
						 ("mssql_backup_folder_" + std::to_string(reinterpret_cast<uintptr_t>(&db)));
		std::filesystem::remove_all(dir);
		std::filesystem::create_directories(dir);
		std::filesystem::copy_file(DIR + "full.bak", dir / "a_full.bak");
		std::filesystem::copy_file(DIR + "diff.bak", dir / "b_diff.bak");
		{
			std::ifstream whole(DIR + "log.trn", std::ios::binary);
			std::vector<char> head(64 * 1024);
			whole.read(head.data(), static_cast<std::streamsize>(head.size()));
			std::ofstream partial(dir / "c_log.trn", std::ios::binary);
			partial.write(head.data(), whole.gcount());
		}
		std::filesystem::copy_file("test/data/backup/README.md", dir / "d_notes.bak");
		const std::string glob = InLiteral((dir / "*.[bt][ar][kn]").string());
		auto attach = con.Query("ATTACH '" + glob + "' AS hf (TYPE mssql_backup, history true)");
		Check(!attach->HasError(), "a folder with a log backup half copied and a file that is no backup attached " +
									   (attach->HasError() ? attach->GetError() : ""));
		Check(ScalarInt(con, "SELECT count(*) FROM hf.snapshots()") == 2, "the full and the differential");
		std::filesystem::copy_file(DIR + "log.trn", dir / "c_log.trn",
								   std::filesystem::copy_options::overwrite_existing);
		std::filesystem::last_write_time(
			dir / "c_log.trn", std::filesystem::last_write_time(dir / "c_log.trn") + std::chrono::seconds(20));
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hf')") == 3,
			  "the log backup once whole: a version");
		Check(ScalarInt(con,
						"SELECT count(*) FROM hf.snapshots() WHERE backup_type = 'log' AND NOT is_default AND "
						"diff_files IS NOT NULL") == 1,
			  "over the differential it ends with, not the default");
		std::filesystem::copy_file(DIR + "bulk_logged/bl_full.bak", dir / "e_other.bak");
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hf')") == 3 &&
				  ScalarInt(con, "SELECT count(*) FROM hf.items") == 2500,
			  "another database's newer full left out: the history keeps its database");
		std::filesystem::remove(dir / "c_log.trn");
		Check(ScalarInt(con, "SELECT versions FROM mssql_backup_refresh('hf')") == 2, "the log backup removed: gone");
		con.Query("DETACH hf");
		// A file removed between a listing and its open is not among the files -- when the caller says it is gone
		// (ReadBackupHistory: a glob's file a listing made now no longer names); else its failure stands.
		vector<std::string> gone;
		auto source = ByteSource::Open(
			context, {DIR + "full.bak", (dir / "removed.bak").string()}, [](const std::string &) { return true; },
			gone);
		Check(source->FileCount() == 1 && gone.size() == 1, "a file removed left out of the open, named");
		gone.clear();
		bool refused = false;
		try {
			ByteSource::Open(
				context, {DIR + "full.bak", (dir / "removed.bak").string()}, [](const std::string &) { return false; },
				gone);
		} catch (std::exception &) {
			refused = true;
		}
		Check(refused && gone.empty(), "a file that fails to open and is not gone fails the open");
		std::string named_error;
		try {
			ReadBackupHistory(context, {DIR + "full.bak", (dir / "removed.bak").string()});
		} catch (std::exception &e) {
			named_error = e.what();
		}
		Check(named_error.find("removed.bak") != std::string::npos,
			  "a history's file given by name and missing fails it, named");
		std::filesystem::remove_all(dir);
	}

	{
		// oluies's review of #815, on a file of several sets in a history (sets_plain.bak: 1 a full, 2 a differential,
		// 3 a log backup of bak_sets, 4 another database's full). (3) The file's count of sets is its own, not its
		// first set's open: a first set that does not read leaves the others read. (4) A refresh of a file grown by an
		// appended set reads the new set: a set read before is kept when its SSET, where the file now places it,
		// carries its GUID, and read again when it does not.
		const auto dir = std::filesystem::temp_directory_path() /
						 ("mssql_backup_sets_" + std::to_string(reinterpret_cast<uintptr_t>(&db)));
		std::filesystem::remove_all(dir);
		std::filesystem::create_directories(dir);
		std::ifstream in(DIR + "sets/sets_plain.bak", std::ios::binary);
		const std::vector<uint8_t> whole((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		MemoryAccess file("sets_plain.bak", whole.data(), whole.size());
		const auto located = LocateMtfFileSets(file);
		const auto first = WalkMtfSet(file, located, 1);
		Check(located.count == 4 && first.blocks.size() > 3 && first.blocks[2].type == "SSET" &&
				  first.blocks[3].type == "VOLB",
			  "sets_plain: four sets, the first's SSET and VOLB placed");
		if (located.count == 4 && first.blocks.size() > 3) {
			const uint32_t mark = located.tape.soft_filemark_bytes;
			const size_t sset_at = static_cast<size_t>(first.blocks[2].offset);
			const size_t volb_at = static_cast<size_t>(first.blocks[3].offset);
			auto write = [&](const std::string &name, std::vector<uint8_t> bytes) {
				const auto path = dir / name;
				const bool existed = std::filesystem::exists(path);
				{
					std::ofstream out(path, std::ios::binary | std::ios::trunc);
					out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
				}
				if (existed) {
					// A new version tag (its time), as a file appended to or rewritten has.
					std::filesystem::last_write_time(path,
													 std::filesystem::last_write_time(path) + std::chrono::seconds(20));
				}
				return path.string();
			};
			auto prefix = [&](uint32_t sets) {
				return std::vector<uint8_t>(
					whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(located.bounds[sets - 1].close + mark));
			};
			auto family = [](const BackupHistory &history, uint32_t position) -> const HistoryFamily * {
				for (const auto &f : history.families) {
					if (f.position == position) {
						return &f;
					}
				}
				return nullptr;
			};
			auto skipped = [](const BackupHistory &history, const std::string &path) {
				for (const auto &s : history.skipped) {
					if (s.path == path) {
						return s.reason;
					}
				}
				return std::string();
			};

			// (3) The first set's SSET broken: the file's other sets are read, the first named.
			auto bad = whole;
			bad[sset_at] = 'X';
			const auto bad_path = write("first_broken.bak", bad);
			std::string bad_error;
			BackupHistory bad_history;
			try {
				bad_history = ReadBackupHistory(context, {bad_path});
			} catch (std::exception &e) {
				bad_error = e.what();
			}
			Check(bad_error.empty() && !family(bad_history, 1) && family(bad_history, 2) && family(bad_history, 3) &&
					  family(bad_history, 4) &&
					  skipped(bad_history, bad_path).find("not read as a backup") != std::string::npos,
				  "a file whose first set does not read: its sets 2-4 read, the first named (" + bad_error + ")");

			auto fails = [&](const std::string &path, uint32_t position) {
				return con
					.Query("SELECT * FROM mssql_backup_info('" + InLiteral(path) +
						   "', position := " + std::to_string(position) + ")")
					->HasError();
			};

			// (4) Two sets read, then the file grown by a third: the first two kept by their GUIDs -- set 1 kept though
			// its VOLB is broken now, which an open would refuse -- and the third read.
			try {
				const auto grow_path = write("grow.bak", prefix(2));
				const auto two = ReadBackupHistory(context, {grow_path});
				auto grown = prefix(3);
				grown[volb_at] = 'X';
				write("grow.bak", grown);
				const auto three = ReadBackupHistory(context, {grow_path}, &two);
				Check(two.families.size() == 2 && three.families.size() == 3 && family(three, 1) && family(three, 3) &&
						  skipped(three, grow_path).empty() && family(three, 1)->size == grown.size() &&
						  family(three, 1)->set.backup_set_guid.bytes == family(two, 1)->set.backup_set_guid.bytes &&
						  family(three, 3)->set.backup_name == "sets_plain_3",
					  "a file grown by a set: the sets read before kept by their GUIDs, at its new size; the new one "
					  "read");
				Check(fails(grow_path, 1), "the grown file's first set refuses an open (what the kept set proves)");

				// A set whose SSET no longer carries the GUID read before (the file rewritten) is read again.
				const auto one_path = write("one.bak", prefix(1));
				const auto one = ReadBackupHistory(context, {one_path});
				auto other = prefix(1);
				other[sset_at + 100] ^= 0xFF;  // its GUID's first byte, outside the common header's checksum
				write("one.bak", other);
				const auto again = ReadBackupHistory(context, {one_path}, &one);
				Check(family(one, 1) && family(again, 1) &&
						  family(again, 1)->set.backup_set_guid.bytes != family(one, 1)->set.backup_set_guid.bytes &&
						  family(again, 1)->set.backup_set_guid.bytes[0] ==
							  static_cast<uint8_t>(family(one, 1)->set.backup_set_guid.bytes[0] ^ 0xFF),
					  "a set whose SSET carries another GUID: read again");
			} catch (std::exception &e) {
				Check(false, std::string("a file grown by a set, or rewritten, refreshed: ") + e.what());
			}

			// The same with no filemark list: two sets read, then the file cut inside a fourth -- three whole sets, the
			// first two kept from the walk's SSETs, the third read, the fourth named.
			try {
				const auto walk_path = write("walk.bak", prefix(2));
				const auto walk_two = ReadBackupHistory(context, {walk_path});
				write("walk.bak",
					  std::vector<uint8_t>(whole.begin(),
										   whole.begin() + static_cast<std::ptrdiff_t>(located.bounds[3].tail - mark)));
				// The sets read before marked, so a set kept is told from one read again (no block of the walk can be
				// broken: the walk would stop there).
				auto marked = walk_two;
				for (auto &f : marked.families) {
					f.set.backup_name += " #kept";
				}
				const auto walk_three = ReadBackupHistory(context, {walk_path}, &marked);
				Check(
					walk_three.families.size() == 3 && family(walk_three, 1) && family(walk_three, 2) &&
						family(walk_three, 3) && family(walk_three, 1)->set.backup_name == "sets_plain_1 #kept" &&
						family(walk_three, 2)->set.backup_name == "sets_plain_2 #kept" &&
						family(walk_three, 3)->set.backup_name == "sets_plain_3" &&
						skipped(walk_three, walk_path).find("past the first 3") != std::string::npos,
					"a file grown into one with no filemark list: the two sets read before kept from the walk's SSETs, "
					"the third read, the fourth named");
			} catch (std::exception &e) {
				Check(false, std::string("a file grown into one with no filemark list, refreshed: ") + e.what());
			}

			// A compressed container (sets_comp.bak: 1 a full, 2 a differential, 3 a log backup): two sets read, then
			// grown by the third, its first set's last chain block zeroed (an open of it refused) -- kept by its
			// chain's first block.
			try {
				std::ifstream comp_in(DIR + "sets/sets_comp.bak", std::ios::binary);
				const std::vector<uint8_t> comp((std::istreambuf_iterator<char>(comp_in)),
												std::istreambuf_iterator<char>());
				MemoryAccess comp_file("sets_comp.bak", comp.data(), comp.size());
				const uint32_t block = 4096;  // sets_comp's block size
				const auto comp_sets = LocateContainerSets(comp_file, block);
				BlockChain chain;
				std::vector<SeekEntry> seek;
				Check(comp_sets.size() == 3 &&
						  OpenChainFromTail(comp_file, LocateFilemarks(comp_file, block, comp_sets, 1), chain, seek),
					  "sets_comp: three sets, the first's chain located");
				if (comp_sets.size() == 3 && !chain.checkpoints.empty()) {
					const auto last = FindBlock(comp_file, chain, chain.logical_size - 1);
					const auto comp_path = write(
						"grow_comp.bak",
						std::vector<uint8_t>(comp.begin(),
											 comp.begin() + static_cast<std::ptrdiff_t>(comp_sets[1].close + block)));
					const auto comp_two = ReadBackupHistory(context, {comp_path});
					auto comp_grown = comp;
					std::fill(comp_grown.begin() + static_cast<std::ptrdiff_t>(last.physical + 28),
							  comp_grown.begin() + static_cast<std::ptrdiff_t>(last.physical + 28 + last.payload), 0);
					write("grow_comp.bak", comp_grown);
					const auto comp_three = ReadBackupHistory(context, {comp_path}, &comp_two);
					Check(comp_two.families.size() == 2 && comp_three.families.size() == 3 && family(comp_three, 1) &&
							  family(comp_three, 3) && skipped(comp_three, comp_path).empty() &&
							  family(comp_three, 1)->set.backup_set_guid.bytes ==
								  family(comp_two, 1)->set.backup_set_guid.bytes &&
							  family(comp_three, 3)->set.backup_name == "sets_comp_3",
						  "a container grown by a set: the sets read before kept by their GUIDs; the new one read");
					Check(fails(comp_path, 1), "the grown container's first set refuses an open");
				}
			} catch (std::exception &e) {
				Check(false, std::string("a container grown by a set, refreshed: ") + e.what());
			}

			// A striped set's families share their SSET's GUID: a family file overwritten by its sibling is read again
			// (its family is not the one read before), so the refresh says what a first read of the files says.
			{
				std::ifstream s1_in(DIR + "sets/sets_stripe_1.bak", std::ios::binary);
				const std::vector<uint8_t> s1((std::istreambuf_iterator<char>(s1_in)),
											  std::istreambuf_iterator<char>());
				std::ifstream s2_in(DIR + "sets/sets_stripe_2.bak", std::ios::binary);
				const std::vector<uint8_t> s2((std::istreambuf_iterator<char>(s2_in)),
											  std::istreambuf_iterator<char>());
				const auto s1_path = write("stripe_1.bak", s1);
				const auto s2_path = write("stripe_2.bak", s2);
				std::string first_error;
				BackupHistory striped;
				try {
					striped = ReadBackupHistory(context, {s1_path, s2_path});
				} catch (std::exception &e) {
					first_error = e.what();
				}
				write("stripe_2.bak", s1);
				std::string fresh_error, refreshed_error;
				BackupHistory fresh, refreshed;
				try {
					fresh = ReadBackupHistory(context, {s1_path, s2_path});
				} catch (std::exception &e) {
					fresh_error = e.what();
				}
				try {
					refreshed = ReadBackupHistory(context, {s1_path, s2_path}, &striped);
				} catch (std::exception &e) {
					refreshed_error = e.what();
				}
				Check(first_error.empty() && !striped.versions.empty() && refreshed_error == fresh_error &&
						  refreshed.versions.size() == fresh.versions.size() &&
						  refreshed.skipped.size() == fresh.skipped.size(),
					  "a striped family overwritten by its sibling: refreshed as read afresh (" + first_error + " / " +
						  fresh_error + " / " + refreshed_error + ")");
			}
		}
		std::filesystem::remove_all(dir);
	}

	// Spec 090 C3's speed-ups, PR 2 (review of #855): a step's pages kept for a pair are served only where every log of
	// the step still opens -- one removed since (retention, a request that failed) gives the first call's answer, every
	// page compared, never the open's error.
	{
		const auto dir = std::filesystem::temp_directory_path() /
						 ("mssql_backup_step_kept_" + std::to_string(reinterpret_cast<uintptr_t>(&context)));
		std::filesystem::remove_all(dir);
		std::filesystem::create_directories(dir);
		for (const char *f : {"cf_full1.bak", "cf_log1.trn", "cf_log2.trn", "cf_full2.bak"}) {
			std::filesystem::copy_file(DIR + "chain_fulls/" + f, dir / f);
		}
		auto attach = con.Query("ATTACH '" + InLiteral((dir / "cf_*").string()) +
								"' AS kept (TYPE mssql_backup, history true, recovery true)");
		Check(!attach->HasError(), "the history attached" + (attach->HasError() ? ": " + attach->GetError() : ""));
		const std::string between =
			"SELECT count(*) FROM mssql_backup_table_changes('kept', 'dbo', 'k', start_version := 1, end_version := 4)";
		const int64_t first = ScalarInt(con, between);
		std::filesystem::remove(dir / "cf_log1.trn");  // a log of the step, neither version's
		const int64_t again = ScalarInt(con, between);
		Check(first > 0 && again == first,
			  "a step kept, one of its logs removed since: the same rows, the step's pages "
			  "unknown (" +
				  std::to_string(first) + ", then " + std::to_string(again) + ")");
		con.Query("DETACH kept");
		std::filesystem::remove_all(dir);
	}

	if (failures) {
		std::cout << failures << " check(s) failed" << std::endl;
		return 1;
	}
	std::cout << "all checks passed" << std::endl;
	return 0;
}
