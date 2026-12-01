// Spec 088 task 6: a clustered columnstore's rows (cs_rowgroup), from the fixture's backup (2022). No SQL Server.
//  - every CCI with a heap twin (cs_enc_dense / _few / _wide, cs_str, cs_str_local -- a TOMBSTONE beside the rowgroup
//    that replaced it --, cs_vld): ColumnstoreRows' rows equal the twin's as mssql_backup_scan reads it, row for row by
//    id, every column;
//  - cs_basic: a TOMBSTONE (skipped), a COMPRESSED rowgroup less its delete bitmap's 31 tuples (id % 97 = 5), an OPEN
//    delta store of 37 rows (10004-10040), a dropped column; the values are the fixture's formulas;
//  - cs_part: two partitions, each a COMPRESSED rowgroup less its deletes (id % 97 = 0) and a delta store of one row;
//  - cs_arch: COLUMNSTORE_ARCHIVE, every blob wrapped;
//  - DeleteBitmap on cs_basic's bitmap rowset: rowgroup 1, the 31 tuples, ascending;
//  - cs_basic's TOMBSTONE's delta store (kept until a REORGANIZE's cleanup, its sysrscols not told of the dropped
//    column) read through RecordStager::UseValuePrefix: its (max) values' prefix 0x21 in row (id 7) and as the first
//    byte of a value stored off row (id 500, 7,991 bytes in the delta store's LOB unit).

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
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

//! A CCI's rows through ColumnstoreRows, by id (column 0), every column; a second row of one id is a failure.
struct Read {
	Rows rows;
	size_t duplicates = 0;
	uint64_t compressed = 0, deleted = 0, delta = 0;
	std::vector<std::string> notes;
	std::string error;
	bool emptied = false;  // `out` held no row once Next said there were none left
};

Read ReadColumnstore(const PageStore &store, const BootstrapTables &bootstrap, const CatalogModel &model,
					 const ColumnstoreMetadata &metadata, const std::string &name) {
	Read out;
	out.error = ErrorOf([&]() {
		const CatalogTable *t = model.FindTable("dbo", name);
		if (!t) {
			throw std::runtime_error("no table " + name);
		}
		const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, name);
		std::vector<int32_t> column_ids;
		for (const auto &c : t->columns) {
			column_ids.push_back(c.column_id);
		}
		ColumnstoreRows rows(store, bootstrap, *t, index, column_ids, TypeForms());
		DataChunk chunk;
		chunk.Initialize(Allocator::DefaultAllocator(), rows.Types());
		chunk.SetChildCardinality(1);  // a stale row Next must clear when it has none left
		while (rows.Next(chunk)) {
			for (idx_t r = 0; r < chunk.size(); r++) {
				std::vector<Value> row;
				for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
					row.push_back(chunk.GetValue(c, r));
				}
				const int32_t id = row[0].GetValue<int32_t>();
				out.duplicates += out.rows.count(id);
				out.rows[id] = std::move(row);
			}
		}
		out.emptied = chunk.size() == 0;
		out.compressed = rows.compressed_rows;
		out.deleted = rows.deleted_rows;
		out.delta = rows.delta_rows;
		out.notes = rows.Notes();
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

std::string Joined(const std::vector<std::string> &notes) {
	std::string s;
	for (const auto &n : notes) {
		s += (s.empty() ? "" : "; ") + n;
	}
	return s;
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
		const Read mine = ReadColumnstore(store, bootstrap, model, metadata, twin.first);
		Rows heap;
		const std::string heap_error = ErrorOf([&]() { heap = ReadHeap(con, twin.second); });
		const std::string difference = Difference(mine.rows, heap);
		Check(mine.error.empty() && heap_error.empty() && mine.duplicates == 0 && difference.empty() &&
				  mine.notes.empty() && !heap.empty() && mine.emptied,
			  twin.first + ": " + std::to_string(mine.rows.size()) + " rows (" + std::to_string(mine.compressed) +
				  " compressed, " + std::to_string(mine.delta) + " from delta stores) equal " + twin.second + "'s " +
				  std::to_string(heap.size()) + " " + mine.error + heap_error + difference + Joined(mine.notes));
	}

	std::cout << "cs_basic: a TOMBSTONE, deletes, an OPEN delta store, a dropped column" << std::endl;
	{
		const Read mine = ReadColumnstore(store, bootstrap, model, metadata, "cs_basic");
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
		Check(mine.error.empty() && mine.duplicates == 0 && ids == want && mine.compressed == 2969 &&
				  mine.deleted == 31 && mine.delta == 37 && mine.notes.empty(),
			  "cs_basic: " + std::to_string(mine.rows.size()) + " rows, " + std::to_string(mine.compressed) +
				  " compressed less " + std::to_string(mine.deleted) + " deleted, " + std::to_string(mine.delta) +
				  " from the OPEN delta store (want 2969 / 31 / 37) " + mine.error + Joined(mine.notes));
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
		const Read mine = ReadColumnstore(store, bootstrap, model, metadata, "cs_part");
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
		Check(mine.error.empty() && mine.compressed == 1980 && mine.deleted == 20 && mine.delta == 2 &&
				  mine.duplicates == 2 && unequal == 2 && trickled && mine.notes.empty(),
			  "cs_part: " + std::to_string(mine.compressed) + " compressed less " + std::to_string(mine.deleted) +
				  " deleted, " + std::to_string(mine.delta) + " from delta stores (want 1980 / 20 / 2), the values " +
				  "the fixture's " + mine.error + Joined(mine.notes));
	}

	std::cout << "cs_arch: COLUMNSTORE_ARCHIVE" << std::endl;
	{
		const Read mine = ReadColumnstore(store, bootstrap, model, metadata, "cs_arch");
		size_t unequal = 0;
		for (int32_t id = 1; id <= 2500; id++) {
			auto r = mine.rows.find(id);
			const bool equal = r != mine.rows.end() && r->second[1] == Value::BIGINT(int64_t(id) * 7) &&
							   r->second[2] == Value("arch_" + std::to_string(id % 41)) &&
							   r->second[3] == Value::DOUBLE(id * 0.5);
			unequal += equal ? 0 : 1;
		}
		Check(mine.error.empty() && mine.rows.size() == 2500 && mine.compressed == 2500 && unequal == 0 &&
				  mine.notes.empty(),
			  "cs_arch: " + std::to_string(mine.rows.size()) + " rows, the fixture's (" + std::to_string(unequal) +
				  " unequal) " + mine.error + Joined(mine.notes));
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
