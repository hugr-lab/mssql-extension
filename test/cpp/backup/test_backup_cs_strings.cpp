// Spec 088 task 4: a columnstore's strings under encoding 3 read as dictionary vectors -- each segment's string
// dictionaries (cs_dictionary: plain and Huffman pages) decoded once through the column's kernels (DictionaryColumn
// over StringEntries: a (max) value inline or off row, ReadOffRowEntry), a chunk's values a dictionary vector by slot
// (StringSlots: NULL, the empty string, the primary's, the secondary's). Truth: the rowstore. The fixture
// (test/data/backup/columnstore, 2022): cs_str (REBUILD: global primary dictionaries, the (max) columns a primary
// and a secondary) and cs_str_local (the same rows through the tuple mover: rowgroups' own dictionaries, empty ones),
// every string, binary and uniqueidentifier form, NULL on every 11th row, beside their rows as a heap, cs_str_rows.
// Every row of their compressed rowgroups, read a chunk at a time and matched by id, equals its heap row as
// mssql_backup_scan reads it. No SQL Server.

#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "backup/backup_boot.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_container.hpp"
#include "backup/columnstore/cs_dictionary.hpp"
#include "backup/columnstore/cs_segment.hpp"
#include "backup/columnstore/cs_values.hpp"
#include "backup/columnstore/cs_vectors.hpp"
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

std::string Blob(const PageStore &store, const ColumnstorePartition &p, const std::string &data_ptr, int64_t size,
				 uint32_t version, const std::string &what) {
	const std::string stored = ReadBlob(store, p.lob_unit, data_ptr, size, what);
	return (version & BLOB_WRAPPED)
			   ? UnwrapBlob(reinterpret_cast<const uint8_t *>(stored.data()), stored.size(), 1 << 28, what)
			   : stored;
}

//! A string column of one rowgroup, read: its segment, dictionaries, slots and dictionary vector.
struct StringColumn {
	std::string segment;
	std::unique_ptr<SegmentReader> reader;
	std::unique_ptr<StringDictionary> primary, secondary;
	std::unique_ptr<StringSlots> slots;
	std::unique_ptr<DictionaryColumn> dictionary;
};

}  // namespace

int main() {
	std::cout << "Columnstore strings (spec 088 task 4)" << std::endl;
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

	// The heap's rows, by id.
	std::map<int32_t, std::vector<Value>> heap;
	{
		auto result = con.Query("SELECT * FROM mssql_backup_scan('" + PATH + "', 'dbo', 'cs_str_rows')");
		Check(!result->HasError(), "cs_str_rows read " + (result->HasError() ? result->GetError() : std::string()));
		while (auto chunk = result->Fetch()) {
			for (idx_t r = 0; r < chunk->size(); r++) {
				std::vector<Value> row;
				for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
					row.push_back(chunk->GetValue(c, r));
				}
				heap[row[0].GetValue<int32_t>()] = std::move(row);
			}
		}
		Check(heap.size() == 3000, std::to_string(heap.size()) + " heap rows");
	}

	uint32_t plain = 0, huffman1 = 0, huffman2 = 0, with_secondary = 0, primary_and_secondary = 0, empty_slots = 0,
			 null_slots_agree = 0, string_columns = 0;
	size_t off_row = 0;
	for (const char *name : {"cs_str", "cs_str_local"}) {
		const CatalogTable *t = model.FindTable("dbo", name);
		size_t compared = 0, unequal = 0, compressed_rows = 0, rowgroups = 0;
		std::string first_unequal;
		const std::string error = ErrorOf([&]() {
			const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, name);
			const ColumnstorePartition &p = index.partitions.at(0);
			std::map<std::string, int32_t> hbcolid;
			for (const auto &m : ColumnsOf(bootstrap, t->object_id, p.columnstore)) {
				hbcolid[m.name] = m.hbcolid;
			}
			TypeForms forms;
			for (const auto &g : p.rowgroups) {
				if (g.State() != RowgroupState::Compressed) {
					continue;
				}
				rowgroups++;
				compressed_rows += static_cast<size_t>(g.row_count);
				// The id column (encoding 1) through the stager; the strings as dictionary vectors.
				const CatalogColumn &id_column = t->columns[0];
				const Segment *id_segment = p.FindSegment(g.id, hbcolid.at(id_column.name));
				const std::string id_raw =
					Blob(store, p, id_segment->data_ptr, id_segment->on_disk_size, id_segment->version, "id");
				SegmentReader id_reader(reinterpret_cast<const uint8_t *>(id_raw.data()), id_raw.size(), false,
										static_cast<uint64_t>(id_segment->row_count), "id");
				SegmentValues id_values(*id_segment, RecordForm::Of(id_column.system_type_id, 0, 0), nullptr, 0,
										nullptr, "id");
				RecordStager id_stager(*t, std::vector<int32_t>{id_column.column_id}, forms);
				std::vector<StringColumn> columns(t->columns.size());
				for (size_t i = 1; i < t->columns.size(); i++) {
					const CatalogColumn &c = t->columns[i];
					const Segment *s = p.FindSegment(g.id, hbcolid.at(c.name));
					const std::string what = std::string(name) + "." + c.name + " rowgroup " + std::to_string(g.id);
					if (s->encoding != 3) {
						throw std::runtime_error(what + ": encoding " + std::to_string(s->encoding) + ", not 3");
					}
					StringColumn &sc = columns[i];
					sc.segment = Blob(store, p, s->data_ptr, s->on_disk_size, s->version, what);
					sc.reader.reset(new SegmentReader(reinterpret_cast<const uint8_t *>(sc.segment.data()),
													  sc.segment.size(), false, static_cast<uint64_t>(s->row_count),
													  what));
					int64_t primary_last_id = 0;
					auto dictionary = [&](int32_t id, std::unique_ptr<StringDictionary> &out) {
						const Dictionary *d = id >= 0 ? p.FindDictionary(s->hbcolid, id) : nullptr;
						if (!d) {
							return int64_t(0);
						}
						const std::string bytes =
							Blob(store, p, d->data_ptr, d->on_disk_size, d->version, what + " dictionary");
						out.reset(new StringDictionary(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(),
													   1ull << 30, what + " dictionary"));
						plain += out->plain_pages;
						huffman1 += out->huffman1_pages;
						huffman2 += out->huffman2_pages;
						const bool max_column = c.max_length == -1;
						for (size_t k = 0; max_column && k < out->Size(); k++) {
							off_row += out->Length(k) > 0 && out->Data(k)[0] == 0x11 ? 1 : 0;
						}
						return d->last_id;
					};
					primary_last_id = dictionary(s->primary_dictionary, sc.primary);
					dictionary(s->secondary_dictionary, sc.secondary);
					with_secondary += sc.secondary ? 1 : 0;
					primary_and_secondary += sc.primary && sc.secondary ? 1 : 0;
					sc.slots.reset(new StringSlots(*s, sc.primary.get(), primary_last_id, sc.secondary.get(), what));
					StringEntries entries(sc.primary.get(), sc.secondary.get(), c.max_length == -1, &store, p.lob_unit,
										  what);
					sc.dictionary.reset(new DictionaryColumn(*t, c.column_id, forms, entries, true));
					null_slots_agree += sc.dictionary->NullSlot() == sc.slots->NullSlot() ? 1 : 0;
					string_columns++;
				}
				std::vector<int64_t> ids(STANDARD_VECTOR_SIZE);
				std::vector<uint8_t> buffer(STANDARD_VECTOR_SIZE * 8);
				std::vector<uint32_t> slots(STANDARD_VECTOR_SIZE);
				bool nulls[STANDARD_VECTOR_SIZE];
				DataChunk id_out;
				id_out.Initialize(Allocator::DefaultAllocator(), id_stager.Types());
				for (uint64_t at = 0; at < id_reader.RowCount(); at += STANDARD_VECTOR_SIZE) {
					const idx_t n =
						static_cast<idx_t>(std::min<uint64_t>(STANDARD_VECTOR_SIZE, id_reader.RowCount() - at));
					id_out.Reset();
					id_stager.BeginChunk(id_out);
					id_reader.Next(ids.data(), n);
					id_values.Records(ids.data(), n, buffer.data(), nulls);
					id_stager.StageColumn(0, buffer.data(), nulls, n);
					id_stager.CommitColumns(n);
					id_stager.FinalizeChunk(id_out);
					std::vector<Vector> values;
					for (size_t i = 1; i < columns.size(); i++) {
						columns[i].reader->Next(ids.data(), n);
						columns[i].slots->Slots(ids.data(), n, slots.data());
						for (idx_t k = 0; k < n; k++) {
							empty_slots += slots[k] == columns[i].slots->EmptySlot() ? 1 : 0;
						}
						values.emplace_back(columns[i].dictionary->Type());
						columns[i].dictionary->Slice(slots.data(), n, values.back());
					}
					for (idx_t r = 0; r < n; r++, compared++) {
						const int32_t id = id_out.GetValue(0, r).GetValue<int32_t>();
						auto h = heap.find(id);
						for (size_t i = 1; i < columns.size(); i++) {
							const Value mine = values[i - 1].GetValue(r);
							if (h == heap.end() || !Value::NotDistinctFrom(mine, h->second[i])) {
								unequal++;
								if (first_unequal.empty()) {
									const std::string theirs = h == heap.end() ? "(no row)" : h->second[i].ToString();
									first_unequal = "id " + std::to_string(id) + " " + t->columns[i].name + ": " +
													mine.ToString().substr(0, 60) + " vs the heap's " +
													theirs.substr(0, 60);
								}
							}
						}
					}
				}
			}
		});
		Check(error.empty() && compared == compressed_rows && compared > 0 && unequal == 0,
			  std::string(name) + ": " + std::to_string(compared) + " rows of " + std::to_string(rowgroups) +
				  " compressed rowgroups, " + std::to_string(t->columns.size() - 1) +
				  " string columns, equal the heap's " + error + first_unequal);
	}
	// Measured on the fixture (2022); a regeneration that changes them says what it changed.
	Check(null_slots_agree == string_columns && string_columns == 38,
		  std::to_string(null_slots_agree) + " of " + std::to_string(string_columns) +
			  " columns: the dictionary vector's NULL slot is the slots'");
	Check(plain == 23 && huffman1 == 2 && huffman2 == 16,
		  std::to_string(plain) + " plain, " + std::to_string(huffman1) + " Huffman blob type 1, " +
			  std::to_string(huffman2) + " Huffman blob type 2 pages read");
	Check(with_secondary == 22 && primary_and_secondary == 3,
		  std::to_string(with_secondary) + " segments with a secondary dictionary, " +
			  std::to_string(primary_and_secondary) + " of them beside a primary");
	Check(off_row == 16 && empty_slots == 1364,
		  std::to_string(off_row) + " (max) entries off row read; " + std::to_string(empty_slots) + " empty strings");

	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
