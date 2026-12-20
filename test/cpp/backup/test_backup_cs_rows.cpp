// Spec 088 tasks 6-7: a clustered columnstore's rows, from the fixture's backup (2022). No SQL Server.
//  - every CCI with a heap twin (cs_enc_dense / _few / _wide, cs_str, cs_str_local -- its rowgroup's own
//    dictionaries --, cs_vld): mssql_backup_scan's rows (its units on DuckDB's tasks, and on one) equal the twin's,
//    row for row by id, every column;
//  - cs_basic: a TOMBSTONE (skipped), a COMPRESSED rowgroup less its delete bitmap's 31 tuples (id % 97 = 5), an OPEN
//    delta store of 37 rows (10004-10040), a dropped column; the values are the fixture's formulas;
//  - cs_part: two partitions, each a COMPRESSED rowgroup less its deletes (id % 97 = 0) and a delta store of one row;
//  - cs_arch: COLUMNSTORE_ARCHIVE, every blob wrapped;
//  - DeleteBitmap on cs_basic's bitmap rowset: rowgroup 1, the 31 tuples, ascending;
//  - cs_basic's TOMBSTONE's delta store (kept until a REORGANIZE's cleanup, its sysrscols not told of the dropped
//    column) read through RecordStager::UseValuePrefix: its (max) values' prefix 0x21 in row (id 7) and as the first
//    byte of a value stored off row (id 500, 7,991 bytes in the delta store's LOB unit);
//  - RowgroupReader on cs_basic's compressed rowgroup with every column, one and none: the same rows, each tuple once,
//    and only the projected columns' blobs read (acceptance 3, counted);
//  - StageColumnBytes refusing a round before staging any of it.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "backup/backup_boot.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_rowgroup.hpp"
#include "duckdb.hpp"
#include "mssql_extension.hpp"

using namespace duckdb;
using namespace duckdb::mssql::backup;
using namespace duckdb::mssql::backup::columnstore;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::string ErrorOf(const std::function<void()> &f) {
	try {
		f();
	} catch (std::exception &e) {
		return e.what();
	}
	return std::string();
}

const std::string PATH = "test/data/backup/columnstore/columnstore_full.bak";

typedef std::map<int32_t, std::vector<Value>> Rows;

//! A table's rows through mssql_backup_scan (the CCI's units: its rowgroups by RowgroupReader, its delta stores by the
//! rowstore scan), by id (column 0), every column; a second row of one id counted.
struct Read {
	Rows rows;
	size_t duplicates = 0;
	std::string error;
};

Read ReadScan(Connection &con, const std::string &name, const std::string &options = "") {
	Read out;
	out.error = ErrorOf([&]() {
		auto result =
			con.Query("SELECT * FROM mssql_backup_scan('" + PATH + "', 'dbo', '" + name + "'" + options + ")");
		if (result->HasError()) {
			throw std::runtime_error(result->GetError());
		}
		while (auto chunk = result->Fetch()) {
			for (idx_t r = 0; r < chunk->size(); r++) {
				std::vector<Value> row;
				for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
					row.push_back(chunk->GetValue(c, r));
				}
				const int32_t id = row[0].GetValue<int32_t>();
				out.duplicates += out.rows.count(id);
				out.rows[id] = std::move(row);
			}
		}
	});
	return out;
}

Rows ReadHeap(Connection &con, const std::string &name) {
	Rows rows;
	auto result = con.Query("SELECT * FROM mssql_backup_scan('" + PATH + "', 'dbo', '" + name + "')");
	if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
	while (auto chunk = result->Fetch()) {
		for (idx_t r = 0; r < chunk->size(); r++) {
			std::vector<Value> row;
			for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
				row.push_back(chunk->GetValue(c, r));
			}
			rows[row[0].GetValue<int32_t>()] = std::move(row);
		}
	}
	return rows;
}

//! The first difference between `mine` and `want`, empty when they are equal.
std::string Difference(const Rows &mine, const Rows &want) {
	if (mine.size() != want.size()) {
		return std::to_string(mine.size()) + " rows vs " + std::to_string(want.size());
	}
	for (const auto &w : want) {
		auto m = mine.find(w.first);
		if (m == mine.end()) {
			return "no row of id " + std::to_string(w.first);
		}
		for (size_t c = 0; c < w.second.size(); c++) {
			if (c >= m->second.size() || !Value::NotDistinctFrom(m->second[c], w.second[c])) {
				return "id " + std::to_string(w.first) + " column " + std::to_string(c) + ": " +
					   (c < m->second.size() ? m->second[c].ToString() : "(none)") + " vs " + w.second[c].ToString();
			}
		}
	}
	return std::string();
}

}  // namespace

int main() {
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	Connection con(db);
	auto &context = *con.context;
	auto headers = OpenBackupHeaders(context, std::vector<std::string>{PATH});
	auto pages = OpenBackupPages(context, *headers);
	const PageStore &store = *pages->store;
	Page boot;
	store.ReadLive(1, 9, boot, "the test");
	const BootstrapTables bootstrap = ReadBootstrapTables(store, ReadBootPage(boot));
	const CatalogModel model = BuildCatalogModel(store, bootstrap);
	const ColumnstoreMetadata metadata = ColumnstoreMetadata::Read(store, bootstrap, true);

	std::cout << "Columnstores against their heap twins" << std::endl;
	const std::vector<std::pair<std::string, std::string>> twins = {
		{"cs_enc_dense", "cs_enc_dense_rows"}, {"cs_enc_few", "cs_enc_few_rows"},
		{"cs_enc_wide", "cs_enc_wide_rows"},   {"cs_str", "cs_str_rows"},
		{"cs_str_local", "cs_str_rows"},	   {"cs_vld", "cs_vld_rows"}};
	for (const auto &twin : twins) {
		// Its units read by DuckDB's tasks, and by one (max_threads := 1): the same rows.
		const Read mine = ReadScan(con, twin.first);
		const Read single = ReadScan(con, twin.first, ", max_threads := 1");
		Rows heap;
		const std::string heap_error = ErrorOf([&]() { heap = ReadHeap(con, twin.second); });
		const std::string difference = Difference(mine.rows, heap) + Difference(single.rows, heap);
		Check(mine.error.empty() && single.error.empty() && heap_error.empty() && mine.duplicates == 0 &&
				  single.duplicates == 0 && difference.empty() && !heap.empty(),
			  twin.first + ": " + std::to_string(mine.rows.size()) + " rows equal " + twin.second + "'s " +
				  std::to_string(heap.size()) + ", on DuckDB's tasks and on one " + mine.error + single.error +
				  heap_error + difference);
	}

	std::cout << "cs_basic: a TOMBSTONE, deletes, an OPEN delta store, a dropped column" << std::endl;
	{
		const Read mine = ReadScan(con, "cs_basic");
		std::set<int32_t> want;
		for (int32_t id = 1; id <= 3000; id++) {
			if (id % 97 != 5) {
				want.insert(id);
			}
		}
		for (int32_t id = 10004; id <= 10040; id++) {
			want.insert(id);
		}
		std::set<int32_t> ids;
		for (const auto &r : mine.rows) {
			ids.insert(r.first);
		}
		Check(mine.error.empty() && mine.duplicates == 0 && ids == want,
			  "cs_basic: " + std::to_string(mine.rows.size()) +
				  " rows, the compressed rowgroup's less id % 97 = 5 and "
				  "the OPEN delta store's 10004-10040 " +
				  mine.error);
		const CatalogTable *t = model.FindTable("dbo", "cs_basic");
		std::map<std::string, size_t> at;
		for (size_t c = 0; c < t->columns.size(); c++) {
			at[t->columns[c].name] = c;
		}
		Check(at.count("gone") == 0 && at.size() == 13, "cs_basic: 13 columns, the dropped one not among them");
		size_t unequal = 0;
		std::string first;
		auto expect = [&](int32_t id, const std::string &column, const Value &v) {
			auto r = mine.rows.find(id);
			if (r == mine.rows.end() || !Value::NotDistinctFrom(r->second[at.at(column)], v)) {
				unequal++;
				if (first.empty()) {
					first = "id " + std::to_string(id) + " " + column + ": " +
							(r == mine.rows.end() ? "(no row)" : r->second[at.at(column)].ToString()) + " vs " +
							v.ToString();
				}
			}
		};
		// REPLICATE of an nvarchar(17) returns at most 8,000 bytes, whole repetitions: 235 of the 600.
		const std::string longer = [] {
			std::string s;
			for (int i = 0; i < 235; i++) {
				s += "длинное значение ";
			}
			return s;
		}();
		for (int32_t id : want) {
			if (id > 3000) {
				expect(id, "big", Value::BIGINT(id));
				expect(id, "small", Value(LogicalType::SMALLINT));
				expect(id, "name", Value("trickle"));
				expect(id, "uname", Value("поток"));
				expect(id, "note", Value("open"));
				continue;
			}
			expect(id, "big", Value::BIGINT(int64_t(id) * 1000003));
			expect(id, "small", Value::SMALLINT(static_cast<int16_t>(id % 32000)));
			expect(id, "flag", Value::BOOLEAN(id % 2 == 1));
			expect(id, "ratio", Value::DOUBLE(id * 0.25));
			expect(id, "name", Value("name_" + std::to_string(id % 97)));
			expect(id, "uname", id % 3 == 0 ? Value(LogicalType::VARCHAR) : Value("имя_" + std::to_string(id % 89)));
			expect(id, "note", Value(id % 500 == 0 ? longer : "n" + std::to_string(id)));
			expect(id, "code", Value(std::string(1, static_cast<char>('A' + id % 26)) + "x"));
		}
		Check(unequal == 0, "cs_basic: big, small, flag, ratio, name, uname, note, code are the fixture's (" +
								std::to_string(unequal) + " unequal) " + first);
		const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, "cs_basic");
		std::string bitmap_error;
		size_t count = 0;
		std::vector<uint32_t> tuples;
		bitmap_error = ErrorOf([&]() {
			const DeleteBitmap bitmap =
				DeleteBitmap::Read(store, bootstrap, t->object_id, index.partitions.at(0).delete_bitmap, "cs_basic");
			count = bitmap.Count();
			tuples = bitmap.Of(1);
		});
		// The TOMBSTONE's delta store, read as a delta store is.
		std::map<int32_t, Value> notes;
		size_t tombstone_rows = 0;
		const std::string tombstone_error = ErrorOf([&]() {
			const Rowgroup *tombstone = nullptr;
			for (const auto &g : index.partitions.at(0).rowgroups) {
				tombstone = g.State() == RowgroupState::Tombstone ? &g : tombstone;
			}
			const SysRowset *rowset = nullptr;
			for (const SysRowset *r : bootstrap.RowsetsOf(t->object_id)) {
				rowset = tombstone && r->rowset_id == tombstone->delta_store ? r : rowset;
			}
			if (!rowset) {
				throw std::runtime_error("no TOMBSTONE delta store");
			}
			const RowsetLayout layout = bootstrap.LayoutOf(t->object_id, *rowset);
			RecordStager stager(*t, {t->columns[at.at("id")].column_id, t->columns[at.at("note")].column_id},
								TypeForms());
			stager.UseLayout(layout);
			stager.UseValuePrefix();
			const LobPageFetch fetch = [&store](const PagePointer &p, Page &out) {
				store.ReadLive(p.file, p.page, out, "the test");
			};
			LobUnits units;
			units.lob = bootstrap.FindLobUnit(rowset->rowset_id)->auid;
			stager.UseOffRow(&fetch, units);
			const SysAllocUnit &unit = bootstrap.InRowUnit(rowset->rowset_id, "the test");
			DataChunk out;
			out.Initialize(Allocator::DefaultAllocator(), stager.Types());
			Page page;
			auto flush = [&]() {
				stager.FinalizeChunk(out);
				for (idx_t r = 0; r < out.size(); r++) {
					notes[out.GetValue(0, r).GetValue<int32_t>()] = out.GetValue(1, r);
				}
				tombstone_rows += out.size();
				out.Reset();
				stager.BeginChunk(out);
			};
			stager.BeginChunk(out);
			for (const PagePointer &p : UnitPages(store, unit)) {
				if (!ReadUnitDataPage(store, unit, p, "the test", page)) {
					continue;
				}
				for (uint16_t s = 0; s < page.header.slot_count; s++) {
					const RecordView record =
						ReadSlot(page.bytes.data(), PAGE_SIZE, page.header.slot_count, s, "the test");
					if (record.Type() != RECORD_PRIMARY) {
						continue;
					}
					stager.Append(record);
					if (stager.Full()) {
						flush();
					}
				}
			}
			flush();
		});
		Check(tombstone_error.empty() && tombstone_rows == 3000 && notes.count(7) && notes.count(500) &&
				  notes[7] == Value("n7") && notes[500] == Value(longer) && notes[2000] == Value(longer),
			  "cs_basic's TOMBSTONE delta store: " + std::to_string(tombstone_rows) +
				  " rows, note's prefix dropped in row (id 7) and off row (ids 500, 2000) " + tombstone_error);
		Check(bitmap_error.empty() && count == 31 && tuples.size() == 31 &&
				  std::is_sorted(tuples.begin(), tuples.end()) &&
				  std::adjacent_find(tuples.begin(), tuples.end()) == tuples.end() && tuples.back() < 3000,
			  "cs_basic's delete bitmap: " + std::to_string(count) + " tuples, all of rowgroup 1, ascending " +
				  bitmap_error);
	}

	std::cout << "cs_part: two partitions, each with deletes and a delta store" << std::endl;
	{
		// On one task the units come in order, a partition's rowgroup before its delta store.
		const Read mine = ReadScan(con, "cs_part", ", max_threads := 1");
		std::map<int32_t, std::string> want;
		for (int32_t id = 1; id <= 2000; id++) {
			if (id % 97 != 0) {
				want[id] = "p" + std::to_string(id % 23);
			}
		}
		size_t unequal = 0;
		for (const auto &w : want) {
			auto r = mine.rows.find(w.first);
			unequal += r == mine.rows.end() || r->second[1] != Value(w.second) ? 1 : 0;
		}
		// The trickled rows' ids repeat compressed ones (5, 1500): the map by id keeps the delta store's, read last.
		auto t5 = mine.rows.find(5), t1500 = mine.rows.find(1500);
		const bool trickled = t5 != mine.rows.end() && t5->second[1] == Value("trickle5") && t1500 != mine.rows.end() &&
							  t1500->second[1] == Value("trickle1500");
		Check(mine.error.empty() && mine.rows.size() + mine.duplicates == 1982 && mine.duplicates == 2 &&
				  unequal == 2 && trickled,
			  "cs_part: " + std::to_string(mine.rows.size() + mine.duplicates) +
				  " rows of two partitions (want 1980 compressed and 2 from delta stores), the values the fixture's " +
				  mine.error);
	}

	std::cout << "cs_arch: COLUMNSTORE_ARCHIVE" << std::endl;
	{
		const Read mine = ReadScan(con, "cs_arch");
		size_t unequal = 0;
		for (int32_t id = 1; id <= 2500; id++) {
			auto r = mine.rows.find(id);
			const bool equal = r != mine.rows.end() && r->second[1] == Value::BIGINT(int64_t(id) * 7) &&
							   r->second[2] == Value("arch_" + std::to_string(id % 41)) &&
							   r->second[3] == Value::DOUBLE(id * 0.5);
			unequal += equal ? 0 : 1;
		}
		Check(mine.error.empty() && mine.rows.size() == 2500 && unequal == 0,
			  "cs_arch: " + std::to_string(mine.rows.size()) + " rows, the fixture's (" + std::to_string(unequal) +
				  " unequal) " + mine.error);
	}

	std::cout << "A segment read a window at a time (spec 088 task 7), the windows 8 bytes" << std::endl;
	{
		// Each read of a segment's words a window of its own: every leaf's and every ARCHIVE frame's edge crossed by
		// one. No segment held whole meanwhile (the fixture's are under SmallSegmentBytes: read whole above).
		SetSegmentWindowForTests(8);
		for (const auto &twin : twins) {
			const Read mine = ReadScan(con, twin.first);
			Rows heap;
			const std::string heap_error = ErrorOf([&]() { heap = ReadHeap(con, twin.second); });
			const std::string difference = Difference(mine.rows, heap);
			Check(mine.error.empty() && heap_error.empty() && difference.empty() && !heap.empty(),
				  twin.first + " through 8-byte windows: its " + std::to_string(mine.rows.size()) + " rows equal " +
					  twin.second + "'s " + mine.error + heap_error + difference);
		}
		const Read windowed = ReadScan(con, "cs_arch");
		SetSegmentWindowForTests(0);
		const Read whole = ReadScan(con, "cs_arch");
		Check(windowed.error.empty() && whole.error.empty() && windowed.rows.size() == 2500 &&
				  Difference(windowed.rows, whole.rows).empty(),
			  "cs_arch (COLUMNSTORE_ARCHIVE) through 8-byte windows: the rows read with the reader's own " +
				  windowed.error + whole.error);
	}

	std::cout << "A primary dictionary shared by the readers (spec 088 task 7, D4)" << std::endl;
	{
		// Every rowgroup of a CCI whose string column has a primary, read with the readers' primaries shared (all alive
		// at once) and each its own: the same values, the shared primaries decoded once each.
		const CatalogTable *t = nullptr;
		for (const auto &table : model.tables) {
			t = table.name == "cs_str" ? &table : t;
		}
		const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, "cs_str");
		std::vector<int32_t> every;
		for (const auto &c : t->columns) {
			every.push_back(c.column_id);
		}
		auto values = [](RowgroupReader &reader) {
			std::vector<std::string> out;
			DataChunk chunk;
			chunk.Initialize(Allocator::DefaultAllocator(), reader.Types());
			while (reader.Next(chunk)) {
				for (idx_t r = 0; r < chunk.size(); r++) {
					std::string row;
					for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
						row += chunk.GetValue(c, r).ToString() + "|";
					}
					out.push_back(row);
				}
			}
			return out;
		};
		PrimaryDictionaries shared;
		std::vector<std::unique_ptr<RowgroupReader>> alive;
		size_t rowgroups = 0, primaries = 0, unequal = 0;
		std::set<std::pair<uint64_t, int32_t>> columns;
		for (const auto &p : index.partitions) {
			auto bitmap = std::make_shared<const DeleteBitmap>(
				DeleteBitmap::Read(store, bootstrap, t->object_id, p.delete_bitmap, "cs_str"));
			for (const auto &g : p.rowgroups) {
				if (g.State() != RowgroupState::Compressed) {
					continue;
				}
				for (const auto &s : p.segments) {
					if (s.rowgroup == g.id && s.primary_dictionary >= 0) {
						columns.insert(std::make_pair(p.columnstore, s.hbcolid));
					}
				}
				// Two readers of it alive at once (as two tasks of a partition's rowgroups are), and one of its own.
				for (int twice = 0; twice < 2; twice++) {
					alive.emplace_back(new RowgroupReader(store, bootstrap, *t, p, g, every, TypeForms(), bitmap,
														  BlobPageFetch(), BlobReadRunner(), LobLeavesAhead(),
														  &shared));
				}
				RowgroupReader own(store, bootstrap, *t, p, g, every, TypeForms(), bitmap);
				const std::vector<std::string> mine = values(own);
				unequal += values(*alive[alive.size() - 2]) == mine && values(*alive.back()) == mine ? 0 : 1;
				rowgroups++;
			}
		}
		primaries = columns.size();
		Check(rowgroups > 0 && primaries > 0 && unequal == 0 && shared.builds.load() == primaries,
			  "cs_str: " + std::to_string(rowgroups) +
				  " rowgroup(s) read alike by two readers sharing and one alone, " + std::to_string(primaries) +
				  " primaries decoded " + std::to_string(shared.builds.load()) + " times while held");
		alive.clear();
		const auto &p = index.partitions[0];
		auto bitmap = std::make_shared<const DeleteBitmap>(
			DeleteBitmap::Read(store, bootstrap, t->object_id, p.delete_bitmap, "cs_str"));
		for (const auto &g : p.rowgroups) {
			if (g.State() == RowgroupState::Compressed) {
				RowgroupReader again(store, bootstrap, *t, p, g, every, TypeForms(), bitmap, BlobPageFetch(),
									 BlobReadRunner(), LobLeavesAhead(), &shared);
				break;
			}
		}
		Check(shared.builds.load() > primaries, "no reader holding them: a primary decoded again when next needed");
	}

	std::cout << "A shared primary under threads, and one that does not build (the review of #750)" << std::endl;
	{
		// cs_str's compressed rowgroups read by four threads at once, each reader sharing the primaries: each thread
		// reads what a reader of its own reads.
		const CatalogTable *t = nullptr;
		for (const auto &table : model.tables) {
			t = table.name == "cs_str" ? &table : t;
		}
		const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, "cs_str");
		std::vector<int32_t> every;
		for (const auto &c : t->columns) {
			every.push_back(c.column_id);
		}
		auto values = [](RowgroupReader &reader) {
			std::string out;
			DataChunk chunk;
			chunk.Initialize(Allocator::DefaultAllocator(), reader.Types());
			while (reader.Next(chunk)) {
				for (idx_t r = 0; r < chunk.size(); r++) {
					for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
						out += chunk.GetValue(c, r).ToString() + "|";
					}
					out += "\n";
				}
			}
			return out;
		};
		const auto &p = index.partitions[0];
		auto bitmap = std::make_shared<const DeleteBitmap>(
			DeleteBitmap::Read(store, bootstrap, t->object_id, p.delete_bitmap, "cs_str"));
		std::vector<const Rowgroup *> groups;
		std::string own;
		for (const auto &g : p.rowgroups) {
			if (g.State() == RowgroupState::Compressed) {
				groups.push_back(&g);
				RowgroupReader alone(store, bootstrap, *t, p, g, every, TypeForms(), bitmap);
				own += values(alone);
			}
		}
		PrimaryDictionaries shared;
		std::vector<std::string> read(4);
		std::vector<std::string> errors(4);
		std::vector<std::thread> threads;
		for (size_t i = 0; i < read.size(); i++) {
			threads.emplace_back([&, i]() {
				errors[i] = ErrorOf([&]() {
					for (int round = 0; round < 3; round++) {
						std::string all;
						for (const Rowgroup *g : groups) {
							RowgroupReader reader(store, bootstrap, *t, p, *g, every, TypeForms(), bitmap,
												  BlobPageFetch(), BlobReadRunner(), LobLeavesAhead(), &shared);
							all += values(reader);
						}
						read[i] = all;
					}
				});
			});
		}
		for (auto &thread : threads) {
			thread.join();
		}
		size_t unequal = 0;
		for (size_t i = 0; i < read.size(); i++) {
			unequal += errors[i].empty() && read[i] == own ? 0 : 1;
		}
		size_t both = 0;  // segments of a primary and a secondary: a combined column over the shared primary
		for (const auto &segment : p.segments) {
			both += segment.primary_dictionary >= 0 && segment.secondary_dictionary >= 0 ? 1 : 0;
		}
		Check(!groups.empty() && !own.empty() && unequal == 0 && both > 0,
			  "cs_str: " + std::to_string(groups.size()) + " rowgroup(s) read by four threads sharing its primaries (" +
				  std::to_string(both) + " segments of a primary and a secondary), as a reader alone reads them " +
				  errors[0]);

		// A build that meets a FormatError: refused with it from then on, not built again; any other error builds
		// again.
		PrimaryDictionaries cache;
		int calls = 0;
		auto format = [&]() -> std::shared_ptr<SharedPrimary> {
			calls++;
			throw FormatError("backup: the test's primary does not decode");
		};
		const std::string first = ErrorOf([&]() { cache.Get(1, 2, 3, "p", true, format); });
		const std::string second = ErrorOf([&]() { cache.Get(1, 2, 3, "p", true, format); });
		Check(calls == 1 && first == second && first.find("does not decode") != std::string::npos,
			  "a primary that does not decode: refused again with its error, read once (" + std::to_string(calls) +
				  " builds) " + second);
		int other = 0;
		auto io = [&]() -> std::shared_ptr<SharedPrimary> {
			if (++other == 1) {
				throw std::runtime_error("the test's read failed");
			}
			return std::make_shared<SharedPrimary>();
		};
		Check(cache.Holds(1, 2, 3, "p", true), "a refused primary: held, so a rowgroup's prefetch does not read it");
		// A pending page (a FormatError the scan's policy tells apart, and that may read next time): not kept, and
		// rethrown as itself.
		int pending = 0;
		auto page = [&]() -> std::shared_ptr<SharedPrimary> {
			pending++;
			throw PendingPageError("backup: the test's page is pending", nullptr);
		};
		bool pending_kind = true;
		for (int i = 0; i < 2; i++) {
			try {
				cache.Get(1, 2, 5, "p", true, page);
				pending_kind = false;
			} catch (PendingPageError &) {
			} catch (...) {
				pending_kind = false;
			}
		}
		Check(pending == 2 && pending_kind && !cache.Holds(1, 2, 5, "p", true),
			  "a pending page: rethrown as one, built again by the next caller (" + std::to_string(pending) + ")");
		const std::string failed = ErrorOf([&]() { cache.Get(1, 2, 4, "p", true, io); });
		std::shared_ptr<const SharedPrimary> built;
		const std::string retried = ErrorOf([&]() { built = cache.Get(1, 2, 4, "p", true, io); });
		Check(!failed.empty() && retried.empty() && built && other == 2,
			  "a primary whose read failed: built again by the next caller (" + std::to_string(other) + " builds) " +
				  retried);

		// A primary is known by its blob too (review of spec 089 PR 1d): one id in two blobs is two primaries, each
		// shared by the readers of its blob, where an id alone would hand one blob's readers the other's.
		PrimaryDictionaries blobs;
		int builds = 0;
		auto make = [&]() -> std::shared_ptr<SharedPrimary> {
			builds++;
			return std::make_shared<SharedPrimary>();
		};
		auto a = blobs.Get(1, 2, 3, "blob a", true, make);
		auto a_again = blobs.Get(1, 2, 3, "blob a", true, make);
		auto b = blobs.Get(1, 2, 3, "blob b", true, make);
		Check(builds == 2 && a == a_again && a != b && blobs.Holds(1, 2, 3, "blob b", true) &&
				  !blobs.Holds(1, 2, 3, "blob c", true),
			  "one id in two blobs: two primaries, each shared by the readers of its blob (" + std::to_string(builds) +
				  " builds)");
	}

	std::cout << "Rowgroup elimination (spec 088 task 7c): each column filtered at its bounds, the heap's rows"
			  << std::endl;
	{
		// A rowgroup is ruled out by its segment's min and max read as the column reads: a bound read off by a step (a
		// scale, a unit, an offset) rules out one that holds rows at it. So each column of the encodings' twins is
		// filtered at its heap's min and max by each comparison, and IS NULL / IS NOT NULL: the counts the heap's.
		size_t checks = 0, unequal = 0;
		std::string first;
		auto rows = [&](const std::string &sql) {
			std::vector<std::vector<std::string>> out;
			auto r = con.Query(sql);
			if (r->HasError()) {
				out.push_back({"error: " + r->GetError()});
				return out;
			}
			while (auto chunk = r->Fetch()) {
				for (idx_t i = 0; i < chunk->size(); i++) {
					std::vector<std::string> row;
					for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
						const Value v = chunk->GetValue(c, i);
						row.push_back(v.IsNull() ? "NULL" : v.ToString());
					}
					out.push_back(row);
				}
			}
			return out;
		};
		auto count = [&](const std::string &table, const std::string &where) {
			return rows("SELECT count(*) FROM mssql_backup_scan('" + PATH + "', 'dbo', '" + table + "') WHERE " +
						where)[0][0];
		};
		// And each column past its max: its rowgroup ruled out but where its statistics are none (a float or a
		// datetimeoffset under encodings 1 and 2, a datetime2(7) out of TIMESTAMP_NS's range), named below: the
		// statistics checked to be there, not only never wrong (review of the rebased 7c).
		con.Query("SET logging_storage = 'memory'");
		con.Query("SET logging_level = 'info'");
		con.Query("SET enable_logging = true");
		std::string kept_past_max;
		auto ruled_out_one = [&]() {
			return !rows("SELECT 1 FROM duckdb_logs WHERE message LIKE '%1 of 1 compressed rowgroups ruled out%'")
						.empty();
		};
		for (const auto &twin : std::vector<std::pair<std::string, std::string>>{{"cs_enc_dense", "cs_enc_dense_rows"},
																				 {"cs_enc_few", "cs_enc_few_rows"},
																				 {"cs_enc_wide", "cs_enc_wide_rows"}}) {
			const auto columns =
				rows("SELECT column_name, column_type FROM (DESCRIBE SELECT * FROM mssql_backup_scan('" + PATH +
					 "', 'dbo', '" + twin.second + "'))");
			for (const auto &column : columns) {
				const std::string name = "\"" + column[0] + "\"";
				const std::string type = column[1];
				const auto bounds = rows("SELECT min(" + name + ")::VARCHAR, max(" + name +
										 ")::VARCHAR FROM "
										 "mssql_backup_scan('" +
										 PATH + "', 'dbo', '" + twin.second + "')");
				std::vector<std::string> wheres = {name + " IS NULL", name + " IS NOT NULL"};
				for (size_t b = 0; b < 2; b++) {
					if (bounds[0][b] == "NULL") {
						continue;
					}
					const std::string k = "CAST('" + bounds[0][b] + "' AS " + type + ")";
					for (const char *op : {"=", "<", "<=", ">", ">="}) {
						wheres.push_back(name + " " + op + " " + k);
					}
				}
				for (const auto &where : wheres) {
					const std::string mine = count(twin.first, where), heap = count(twin.second, where);
					checks++;
					if (mine != heap || mine.rfind("error", 0) == 0) {
						unequal++;
						first = first.empty() ? twin.first + " WHERE " + where + ": " + mine + " / " + heap : first;
					}
				}
				if (bounds[0][1] != "NULL") {
					con.Query("CALL truncate_duckdb_logs()");
					count(twin.first, name + " > CAST('" + bounds[0][1] + "' AS " + type + ")");
					kept_past_max += ruled_out_one() ? "" : twin.first + "." + column[0] + " ";
				}
			}
		}
		Check(kept_past_max ==
				  "cs_enc_dense.f cs_enc_dense.r cs_enc_dense.o0 cs_enc_dense.o2 cs_enc_few.f cs_enc_few.r "
				  "cs_enc_few.o0 cs_enc_few.o2 cs_enc_few.f10 cs_enc_few.r10 "
				  "cs_enc_wide.d27 ",
			  "a filter past a column's max rules its rowgroup out but where it has no statistics (" + kept_past_max +
				  ")");
		// datetime2(7) as TIMESTAMP (microseconds) holds the years TIMESTAMP_NS does not (cs_enc_few's every one,
		// none read above, cs_enc_wide's bounds): its bounds then rule out.
		std::string d27_kept;
		for (const char *table : {"cs_enc_few", "cs_enc_wide"}) {
			const std::string scan =
				std::string("mssql_backup_scan('") + PATH + "', 'dbo', '" + table + "', datetime2_7_as := 'timestamp')";
			const std::string heap = std::string("mssql_backup_scan('") + PATH + "', 'dbo', '" + table +
									 "_rows', datetime2_7_as := 'timestamp')";
			const std::string max = rows("SELECT max(d27)::VARCHAR FROM " + heap)[0][0];
			const std::string at = rows("SELECT count(*) FROM " + scan + " WHERE d27 >= TIMESTAMP '" + max + "'")[0][0],
							  at_heap =
								  rows("SELECT count(*) FROM " + heap + " WHERE d27 >= TIMESTAMP '" + max + "'")[0][0];
			con.Query("CALL truncate_duckdb_logs()");
			const std::string past =
				rows("SELECT count(*) FROM " + scan + " WHERE d27 > TIMESTAMP '" + max + "'")[0][0];
			d27_kept += at != at_heap || past != "0" || !ruled_out_one()
							? std::string(table) + " " + at + "/" + at_heap + "/" + past + " "
							: "";
		}
		Check(d27_kept.empty(), "datetime2(7) as TIMESTAMP: kept at its max, ruled out past it (" + d27_kept + ")");
		Check(checks > 300 && unequal == 0, std::to_string(checks) +
												" filters at the columns' bounds, the heaps' counts (" +
												std::to_string(unequal) + " unequal) " + first);
		// And it does rule out: a filter past a column's max reads no rowgroup.
		con.Query("CALL truncate_duckdb_logs()");
		const std::string none = count("cs_enc_dense", "i > 2147483646"),
						  kept = count("cs_enc_dense", "i <= 2147483646");
		std::string log;
		for (const auto &row : rows("SELECT message FROM duckdb_logs WHERE message LIKE '%ruled out%'")) {
			log += row[0] + " | ";
		}
		Check(none == "0" && kept != "0" && log.find("1 of 1 compressed rowgroups ruled out") != std::string::npos &&
				  log.find("0 of 1 compressed rowgroups ruled out") != std::string::npos,
			  "a filter past a column's max rules its rowgroup out, one its rows pass keeps it (" + log + ")");
		con.Query("SET enable_logging = false");
	}

	std::cout << "RowgroupReader: projection (D4) and the delete bitmap" << std::endl;
	{
		// cs_basic's COMPRESSED rowgroup 1: read with every column, with id alone, and with none (count(*)).
		const CatalogTable *t = model.FindTable("dbo", "cs_basic");
		const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, "cs_basic");
		const ColumnstorePartition &p = index.partitions.at(0);
		const Rowgroup *g = nullptr;
		for (const auto &x : p.rowgroups) {
			g = x.State() == RowgroupState::Compressed ? &x : g;
		}
		auto bitmap = std::make_shared<const DeleteBitmap>(
			DeleteBitmap::Read(store, bootstrap, t->object_id, p.delete_bitmap, "cs_basic"));
		struct Pass {
			uint64_t returned = 0, deleted = 0, blobs = 0, held = 0, stored = 0;
			bool tuples_kept = true;  // every tuple returned once, ascending, none deleted
			std::string error;
		};
		auto pass = [&](const std::vector<int32_t> &ids) {
			Pass out;
			out.error = ErrorOf([&]() {
				RowgroupReader reader(store, bootstrap, *t, p, *g, ids, TypeForms(), bitmap);
				const std::map<int32_t, int32_t> hb = HbColIds(bootstrap, t->object_id, p.columnstore);
				std::vector<int32_t> hbcolids;
				for (int32_t id : ids) {
					hbcolids.push_back(hb.at(id));
				}
				out.stored = RowgroupReader::OpenBytes(p, *g, hbcolids);
				DataChunk chunk;
				chunk.Initialize(Allocator::DefaultAllocator(), reader.Types());
				int64_t last = -1;
				const auto &deleted = bitmap->Of(g->id);
				while (reader.Next(chunk)) {
					for (uint32_t tuple : reader.Tuples()) {
						out.tuples_kept = out.tuples_kept && static_cast<int64_t>(tuple) > last &&
										  !std::binary_search(deleted.begin(), deleted.end(), tuple);
						last = tuple;
					}
					out.tuples_kept = out.tuples_kept && reader.Tuples().size() == chunk.size();
				}
				out.returned = reader.returned_rows;
				out.deleted = reader.deleted_rows;
				out.blobs = reader.blobs_read;
				out.held = reader.HeldBytes();
			});
			return out;
		};
		std::vector<int32_t> every;
		int32_t id_column = 0;
		for (const auto &c : t->columns) {
			every.push_back(c.column_id);
			id_column = c.name == "id" ? c.column_id : id_column;
		}
		const Pass all = pass(every), one = pass({id_column}), none = pass({});
		Check(all.error.empty() && one.error.empty() && none.error.empty() && all.returned == 2969 &&
				  all.deleted == 31 && one.returned == 2969 && none.returned == 2969 && all.tuples_kept &&
				  one.tuples_kept && none.tuples_kept,
			  "rowgroup 1: 2969 rows returned and 31 deleted with 13, 1 and no columns, each tuple once, ascending (" +
				  std::to_string(all.returned) + " / " + std::to_string(all.deleted) + ") " + all.error + one.error +
				  none.error);
		// Spec 088 task 7: a segment is read a window at a time, so what a reader holds is its heads, maps and windows
		// and its dictionaries decoded; what its open reserves (OpenBytes) grows with the columns read.
		Check(one.blobs == 1 && none.blobs == 0 && all.blobs > 13 && one.held > 0 && all.held > one.held &&
				  all.stored > one.stored && one.stored > 0 && none.held == 0 && none.stored == 0,
			  "projection reads only its columns' blobs: " + std::to_string(all.blobs) +
				  " for every column (segments "
				  "and dictionaries), " +
				  std::to_string(one.blobs) + " for id, " + std::to_string(none.blobs) + " for none; held " +
				  std::to_string(all.held) + " / " + std::to_string(one.held) + " bytes");
	}

	std::cout << "RowgroupReader: blobs read side by side (spec 088 task 7b), and reads that fail among them"
			  << std::endl;
	{
		// The scan's runner is DuckDB's ASYNC pool; here threads of the test's own, every job at once, so the jobs run
		// as they would there, concurrently, each with a page source of its own (the review of #719: no test ran
		// them on more than one thread, nor a failing read among them).
		const CatalogTable *t = model.FindTable("dbo", "cs_basic");
		const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, "cs_basic");
		const ColumnstorePartition &p = index.partitions.at(0);
		const Rowgroup *g = nullptr;
		for (const auto &x : p.rowgroups) {
			g = x.State() == RowgroupState::Compressed ? &x : g;
		}
		auto bitmap = std::make_shared<const DeleteBitmap>(
			DeleteBitmap::Read(store, bootstrap, t->object_id, p.delete_bitmap, "cs_basic"));
		std::vector<int32_t> every;
		for (const auto &c : t->columns) {
			every.push_back(c.column_id);
		}
		const BlobPageFetch plain = StorePageFetch(store);
		// Fails for every page (its name is the blob's: "a LOB fragment of <table> ... column <name>").
		const BlobPageFetch no_pages = [](const PagePointer &, Page &, const std::string &name) {
			throw FormatError("injected failure: " + name);
		};
		auto threads_with = [](const BlobPageFetch &fetch, std::atomic<int> &ran) -> BlobReadRunner {
			return [fetch, &ran](std::vector<std::function<void(const BlobPageFetch &)>> &jobs) {
				std::vector<std::thread> pool;
				for (auto &job : jobs) {
					pool.emplace_back([&job, &fetch, &ran]() {
						job(fetch);
						ran++;
					});
				}
				for (auto &thread : pool) {
					thread.join();
				}
			};
		};
		std::string notes;
		auto read = [&](const BlobPageFetch &fetch, const BlobReadRunner &run, std::string &rows) {
			notes.clear();
			return ErrorOf([&]() {
				RowgroupReader reader(store, bootstrap, *t, p, *g, every, TypeForms(), bitmap, fetch, run);
				DataChunk chunk;
				chunk.Initialize(Allocator::DefaultAllocator(), reader.Types());
				while (reader.Next(chunk)) {
					rows += chunk.ToString();
				}
				for (const auto &note : reader.Notes()) {
					notes += note.text + "\n";
				}
			});
		};
		// The reader's own fetch, counted: the jobs map the segments, read their heads and read the dictionaries; the
		// reader's fetch then reads the segments' words and pages a window at a time (spec 088 task 7), fewer pages
		// than one after another.
		std::atomic<int> own_pages{0};
		const BlobPageFetch counted = [&plain, &own_pages](const PagePointer &at, Page &out, const std::string &name) {
			own_pages++;
			plain(at, out, name);
		};
		std::atomic<int> ran_side{0}, ran_failing{0}, ran_both{0};
		std::string serial, side, failing, both;
		const std::string serial_error = read(counted, nullptr, serial);
		const int serial_pages = own_pages.exchange(0);
		const std::string side_error = read(counted, threads_with(plain, ran_side), side);
		const int side_pages = own_pages.exchange(0);
		Check(serial_error.empty() && side_error.empty() && !serial.empty() && side == serial && ran_side.load() > 1 &&
				  serial_pages > 0 && side_pages < serial_pages,
			  "side by side on " + std::to_string(ran_side.load()) + " threads: the rows read one after another, " +
				  std::to_string(serial_pages) + " pages through the reader's own fetch then, " +
				  std::to_string(side_pages) + " now " + serial_error + side_error);
		// Every read fails side by side: each blob read again one after another, the rows the same.
		const std::string failing_error = read(nullptr, threads_with(no_pages, ran_failing), failing);
		Check(failing_error.empty() && failing == serial && ran_failing.load() > 1,
			  "reads that fail side by side are read again: the same rows " + failing_error);
		const std::string clean_notes = notes;
		// They fail again, one after another: what the reader could not read is said by column (D5), the column read
		// as NULL, as it is without the reads side by side.
		const std::string both_error = read(no_pages, threads_with(no_pages, ran_both), both);
		Check(both_error.empty() &&
				  notes.find("injected failure: a LOB fragment of dbo.cs_basic") != std::string::npos &&
				  both != serial && clean_notes.empty(),
			  "a read that fails again: said by column, read as NULL (" + both_error + notes.substr(0, 200) + ")");
	}

	std::cout << "RowgroupReader: chunks cut by their encoding-5 bytes" << std::endl;
	{
		// cs_vld's ten columns by value, read with a limit of 1,000 bytes a chunk (a few rows each): the windows read
		// ahead carried into the next chunks, the rows the same as one read with the default.
		const CatalogTable *t = model.FindTable("dbo", "cs_vld");
		const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, "cs_vld");
		const ColumnstorePartition &p = index.partitions.at(0);
		std::vector<int32_t> ids;
		for (const auto &c : t->columns) {
			ids.push_back(c.column_id);
		}
		auto read = [&](uint64_t limit, size_t &chunks, uint64_t &peeked, bool &bounded) {
			Rows rows;
			RowgroupReader reader(store, bootstrap, *t, p, p.rowgroups.at(0), ids, TypeForms(), nullptr);
			if (limit) {
				reader.LimitBytes(limit);
			}
			DataChunk chunk;
			chunk.Initialize(Allocator::DefaultAllocator(), reader.Types());
			while (true) {
				const uint64_t bytes = reader.PeekChunkBytes();
				if (!reader.Next(chunk)) {
					break;
				}
				chunks++;
				peeked += bytes;
				// A chunk past the limit holds one row (one row at least).
				bounded = bounded && (limit == 0 || bytes <= limit || chunk.size() == 1);
				for (idx_t r = 0; r < chunk.size(); r++) {
					std::vector<Value> row;
					for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
						row.push_back(chunk.GetValue(c, r));
					}
					rows[row[0].GetValue<int32_t>()] = std::move(row);
				}
			}
			return rows;
		};
		size_t whole_chunks = 0, cut_chunks = 0;
		uint64_t whole_bytes = 0, cut_bytes = 0;
		bool whole_bounded = true, cut_bounded = true;
		Rows whole, cut;
		const std::string error = ErrorOf([&]() {
			whole = read(0, whole_chunks, whole_bytes, whole_bounded);
			cut = read(1000, cut_chunks, cut_bytes, cut_bounded);
		});
		const std::string difference = Difference(cut, whole);
		Check(error.empty() && whole.size() == 3000 && difference.empty() && whole_chunks == 2 && cut_chunks > 100 &&
				  cut_bounded && whole_bytes == cut_bytes && whole_bytes > 0,
			  "3000 rows in " + std::to_string(whole_chunks) + " chunks and in " + std::to_string(cut_chunks) +
				  " cut at 1,000 bytes, the same rows; " + std::to_string(whole_bytes) + " / " +
				  std::to_string(cut_bytes) + " bytes peeked " + error + difference);
	}

	std::cout << "RecordStager::StageColumnBytes refuses a round before staging any of it" << std::endl;
	{
		// A file's value that is no value of the column, after values that are (spec 088 D5): the column is left as it
		// was, so the reader stages it again as NULLs -- not an InternalException for a column part-staged.
		const CatalogTable *t = model.FindTable("dbo", "cs_str");
		int32_t nfew = 0;
		for (const auto &c : t->columns) {
			nfew = c.name == "c_nfew" ? c.column_id : nfew;
		}
		std::string refused, after;
		idx_t rows = 0;
		Value first;
		after = ErrorOf([&]() {
			RecordStager stager(*t, {t->columns[0].column_id, nfew}, TypeForms());
			DataChunk out;
			out.Initialize(Allocator::DefaultAllocator(), stager.Types());
			stager.BeginChunk(out);
			const uint8_t id[8] = {1, 0, 0, 0, 2, 0, 0, 0};
			const bool no_nulls[2] = {false, false};
			stager.StageColumn(0, id, no_nulls, 2);
			const uint8_t good[2] = {'a', 0}, odd[3] = {'b', 0, 'c'};
			const uint8_t *data[2] = {good, odd};
			const uint32_t sizes[2] = {2, 3};
			refused = ErrorOf([&]() { stager.StageColumnBytes(1, data, sizes, no_nulls, 2); });
			const bool all_null[2] = {true, true};
			stager.StageColumnBytes(1, data, sizes, all_null, 2);
			stager.CommitColumns(2);
			stager.FinalizeChunk(out);
			rows = out.size();
			first = out.GetValue(1, 0);
		});
		Check(refused.find("not a whole number of UTF-16 units") != std::string::npos && after.empty() && rows == 2 &&
				  first.IsNull(),
			  "an odd UTF-16 value in row 2 refused (" + refused + "), the column then staged as NULLs " + after);
	}

	std::cout << (failures == 0 ? "All passed" : std::to_string(failures) + " failed") << std::endl;
	return failures == 0 ? 0 : 1;
}
