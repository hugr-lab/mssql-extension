// Spec 088 task 3: a columnstore segment of encoding 1, 2 or 4 read as its column's values -- cs_values puts each data
// id's canonical value in its record form, RecordStager's columnar input (StageColumn) stages it through the
// column's arm and the codec's kernels convert it, as for a rowstore table. Truth: the rowstore. The fixture
// (test/data/backup/columnstore, 2022) holds three columnstores of every non-string type a CCI takes -- cs_enc_dense
// (encoding 1, a few by value), cs_enc_few (2), cs_enc_wide (4; the narrow types 1), NULL on every 11th row -- each
// beside the same rows as a heap (*_rows), read by mssql_backup_scan. Every row of each columnstore, matched by id,
// equals its heap row, under both datetime2_7_as forms, read a chunk at a time (each column's ids for the chunk
// alone); an encoding 2 column's chunk again as a dictionary vector over its decoded dictionary (DictionaryColumn),
// equal to the flat values. And the refusals. No SQL Server.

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
#include "backup/backup_function_common.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_container.hpp"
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

struct Opened {
	std::unique_ptr<OpenedHeaders> headers;
	std::unique_ptr<OpenedPages> pages;
	BootstrapTables bootstrap;
	CatalogModel model;
	ColumnstoreMetadata metadata;
};

std::string Blob(const Opened &o, const ColumnstorePartition &p, const std::string &data_ptr, int64_t size,
				 uint32_t version, const std::string &what) {
	const std::string stored = ReadBlob(*o.pages->store, p.lob_unit, data_ptr, size, what);
	return (version & BLOB_WRAPPED)
			   ? UnwrapBlob(reinterpret_cast<const uint8_t *>(stored.data()), stored.size(), 1 << 26, what)
			   : stored;
}

//! A column of a columnstore's rowgroup 0, read: its segment's values in record form, for the stager.
struct ColumnValues {
	std::string segment;  // unwrapped
	std::unique_ptr<SegmentReader> reader;
	std::unique_ptr<ValueDictionary> primary, secondary;
	std::unique_ptr<SegmentValues> values;
	std::unique_ptr<DictionaryColumn> dictionary;  // encoding 2
	int encoding = 0;
	uint64_t rows = 0;
};

//! The heap's rows, by id: what the rowstore reader reads them as.
std::map<int32_t, std::vector<Value>> HeapRows(Connection &con, const std::string &table, const std::string &form) {
	std::map<int32_t, std::vector<Value>> rows;
	auto result = con.Query("SELECT * FROM mssql_backup_scan('" + PATH + "', 'dbo', '" + table +
							"', datetime2_7_as := '" + form + "')");
	if (result->HasError()) {
		Check(false, table + ": " + result->GetError());
		return rows;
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

}  // namespace

int main() {
	std::cout << "Columnstore values (spec 088 task 3)" << std::endl;
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	Connection con(db);
	auto &context = *con.context;

	Opened o;
	o.headers = OpenBackupHeaders(context, std::vector<std::string>{PATH});
	o.pages = OpenBackupPages(context, *o.headers);
	Page boot;
	o.pages->store->ReadLive(1, 9, boot, "the test");
	o.bootstrap = ReadBootstrapTables(*o.pages->store, ReadBootPage(boot));
	o.model = BuildCatalogModel(*o.pages->store, o.bootstrap);
	o.metadata = ColumnstoreMetadata::Read(*o.pages->store, o.bootstrap, true);

	std::map<std::string, std::set<int>> coverage;	// type -> encodings read
	for (const char *form : {"timestamp_ns", "timestamp"}) {
		std::cout << "datetime2_7_as '" << form << "'" << std::endl;
		TypeForms forms;
		forms.datetime2_read =
			std::string(form) == "timestamp" ? MSSQLDatetime2Read::Microseconds : MSSQLDatetime2Read::Nanoseconds;
		for (const char *name : {"cs_enc_dense", "cs_enc_few", "cs_enc_wide"}) {
			const CatalogTable *t = o.model.FindTable("dbo", name);
			const auto heap = HeapRows(con, std::string(name) + "_rows", form);
			size_t compared = 0, unequal = 0, null_values = 0, dictionary_vectors = 0, dictionary_values = 0,
				   dictionary_chunks = 0;
			std::string first_unequal;
			const std::string error = ErrorOf([&]() {
				const ColumnstoreIndex index = o.metadata.IndexOf(o.bootstrap, t->object_id, name);
				const ColumnstorePartition &p = index.partitions.at(0);
				std::map<std::string, int32_t> hbcolid;
				for (const auto &m : ColumnsOf(o.bootstrap, t->object_id, p.columnstore)) {
					hbcolid[m.name] = m.hbcolid;
				}
				std::vector<int32_t> column_ids;
				for (const auto &c : t->columns) {
					column_ids.push_back(c.column_id);
				}
				RecordStager stager(*t, column_ids, forms);
				std::vector<ColumnValues> columns(t->columns.size());
				for (size_t i = 0; i < t->columns.size(); i++) {
					const CatalogColumn &c = t->columns[i];
					const Segment *s = p.FindSegment(0, hbcolid.at(c.name));
					const std::string what = std::string(name) + "." + c.name;
					ColumnValues &cv = columns[i];
					cv.segment = Blob(o, p, s->data_ptr, s->on_disk_size, s->version, what);
					cv.reader.reset(new SegmentReader(reinterpret_cast<const uint8_t *>(cv.segment.data()),
													  cv.segment.size(), s->encoding == 4,
													  static_cast<uint64_t>(s->row_count), what));
					cv.encoding = s->encoding;
					cv.rows = static_cast<uint64_t>(s->row_count);
					int64_t primary_last_id = 0;
					auto dictionary = [&](int32_t id, std::unique_ptr<ValueDictionary> &out) {
						const Dictionary *d = id >= 0 ? p.FindDictionary(s->hbcolid, id) : nullptr;
						if (d) {
							const std::string bytes =
								Blob(o, p, d->data_ptr, d->on_disk_size, d->version, what + " dictionary");
							out.reset(new ValueDictionary(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(),
														  what + " dictionary"));
							return d->last_id;
						}
						return int64_t(0);
					};
					if (s->encoding == 2) {
						primary_last_id = dictionary(s->primary_dictionary, cv.primary);
						dictionary(s->secondary_dictionary, cv.secondary);
					}
					const RecordForm rf = RecordForm::Of(c.system_type_id, c.precision, c.scale);
					if (rf.width != stager.StageWidth(i)) {
						throw std::runtime_error(what + ": its record form is " + std::to_string(rf.width) +
												 " bytes, the stager's " + std::to_string(stager.StageWidth(i)));
					}
					cv.values.reset(
						new SegmentValues(*s, rf, cv.primary.get(), primary_last_id, cv.secondary.get(), what));
					if (s->encoding == 2) {
						cv.dictionary.reset(new DictionaryColumn(*t, c.column_id, forms, *cv.values));
					}
					coverage[c.system_type_name +
							 (c.system_type_id == 106 || c.system_type_id == 108
								  ? "(" + std::to_string(c.precision) + "," + std::to_string(c.scale) + ")"
							  : c.system_type_id == 41 || c.system_type_id == 42 || c.system_type_id == 43
								  ? "(" + std::to_string(c.scale) + ")"
								  : "")]
						.insert(s->encoding);
				}
				// A chunk at a time: each column's ids read for the chunk alone, never the segment's whole.
				const uint64_t rows = columns[0].rows;
				std::vector<std::vector<int64_t>> chunk_ids(columns.size());
				std::vector<uint8_t> buffer(STANDARD_VECTOR_SIZE * 16);
				bool nulls[STANDARD_VECTOR_SIZE];
				DataChunk out;
				out.Initialize(Allocator::DefaultAllocator(), stager.Types());
				for (uint64_t at = 0; at < rows; at += STANDARD_VECTOR_SIZE) {
					const idx_t n = static_cast<idx_t>(std::min<uint64_t>(STANDARD_VECTOR_SIZE, rows - at));
					out.Reset();
					stager.BeginChunk(out);
					for (size_t i = 0; i < columns.size(); i++) {
						chunk_ids[i].resize(n);
						columns[i].reader->Next(chunk_ids[i].data(), n);
						columns[i].values->Records(chunk_ids[i].data(), n, buffer.data(), nulls);
						for (idx_t k = 0; k < n; k++) {
							null_values += nulls[k] ? 1 : 0;
						}
						stager.StageColumn(i, buffer.data(), nulls, n);
					}
					stager.CommitColumns(n);
					stager.FinalizeChunk(out);
					// Encoding 2 again as a dictionary vector over its decoded dictionary: equal to the flat values.
					for (size_t i = 0; i < columns.size(); i++) {
						if (!columns[i].dictionary) {
							continue;
						}
						Vector sliced(columns[i].dictionary->Type());
						columns[i].dictionary->Slice(*columns[i].values, chunk_ids[i].data(), n, sliced);
						dictionary_chunks++;
						dictionary_vectors += sliced.GetVectorType() == VectorType::DICTIONARY_VECTOR ? 1 : 0;
						for (idx_t r = 0; r < n; r++) {
							dictionary_values++;
							if (!Value::NotDistinctFrom(sliced.GetValue(r), out.GetValue(i, r))) {
								unequal++;
								if (first_unequal.empty()) {
									first_unequal = t->columns[i].name + " row " + std::to_string(r) +
													" as a dictionary vector: " + sliced.GetValue(r).ToString() +
													", flat " + out.GetValue(i, r).ToString();
								}
							}
						}
					}
					for (idx_t r = 0; r < out.size(); r++) {
						const int32_t id = out.GetValue(0, r).GetValue<int32_t>();
						auto h = heap.find(id);
						compared++;
						for (idx_t c = 0; c < out.ColumnCount(); c++) {
							const Value mine = out.GetValue(c, r);
							const bool equal =
								h != heap.end() && c < h->second.size() && Value::NotDistinctFrom(mine, h->second[c]);
							if (!equal) {
								unequal++;
								if (first_unequal.empty()) {
									first_unequal = "id " + std::to_string(id) + " " + t->columns[c].name + ": " +
													mine.ToString() + " vs the heap's " +
													(h != heap.end() && c < h->second.size() ? h->second[c].ToString()
																							 : "(no row)");
								}
							}
						}
					}
				}
			});
			Check(error.empty() && compared == heap.size() && compared == 3000 && unequal == 0 &&
					  dictionary_chunks > 0 && dictionary_vectors == dictionary_chunks,
				  std::string(name) + ": " + std::to_string(compared) + " rows of " +
					  std::to_string(t->columns.size()) + " columns (" + std::to_string(null_values) +
					  " NULL values) equal the heap's " + std::to_string(heap.size()) + "; " +
					  std::to_string(dictionary_values) + " values of encoding 2 as " +
					  std::to_string(dictionary_vectors) + " dictionary vectors " + error + first_unequal);
		}
	}

	// A dictionary of a rowgroup alone (bulk load, the tuple mover: a secondary with no primary, E5§3.5):
	// cs_basic.flag, bit = id % 2, in its COMPRESSED rowgroup 1.
	std::cout << "A secondary dictionary alone" << std::endl;
	{
		const CatalogTable *t = o.model.FindTable("dbo", "cs_basic");
		size_t rows = 0, wrong = 0;
		bool secondary_only = false;
		const std::string error = ErrorOf([&]() {
			const ColumnstoreIndex index = o.metadata.IndexOf(o.bootstrap, t->object_id, "cs_basic");
			const ColumnstorePartition &p = index.partitions.at(0);
			std::map<std::string, int32_t> hbcolid;
			for (const auto &m : ColumnsOf(o.bootstrap, t->object_id, p.columnstore)) {
				hbcolid[m.name] = m.hbcolid;
			}
			const CatalogColumn *id_column = nullptr, *flag_column = nullptr;
			for (const auto &c : t->columns) {
				id_column = c.name == "id" ? &c : id_column;
				flag_column = c.name == "flag" ? &c : flag_column;
			}
			const Segment *id_segment = p.FindSegment(1, hbcolid.at("id"));
			const Segment *flag_segment = p.FindSegment(1, hbcolid.at("flag"));
			secondary_only = flag_segment->encoding == 2 && flag_segment->primary_dictionary < 0 &&
							 flag_segment->secondary_dictionary >= 0;
			const Dictionary *d = p.FindDictionary(flag_segment->hbcolid, flag_segment->secondary_dictionary);
			const std::string dictionary_bytes =
				Blob(o, p, d->data_ptr, d->on_disk_size, d->version, "flag dictionary");
			ValueDictionary secondary(reinterpret_cast<const uint8_t *>(dictionary_bytes.data()),
									  dictionary_bytes.size(), "flag dictionary");
			const std::string id_raw =
				Blob(o, p, id_segment->data_ptr, id_segment->on_disk_size, id_segment->version, "id");
			const std::string flag_raw =
				Blob(o, p, flag_segment->data_ptr, flag_segment->on_disk_size, flag_segment->version, "flag");
			SegmentReader id_reader(reinterpret_cast<const uint8_t *>(id_raw.data()), id_raw.size(), false,
									static_cast<uint64_t>(id_segment->row_count), "id");
			SegmentReader flag_reader(reinterpret_cast<const uint8_t *>(flag_raw.data()), flag_raw.size(), false,
									  static_cast<uint64_t>(flag_segment->row_count), "flag");
			SegmentValues id_values(*id_segment, RecordForm::Of(id_column->system_type_id, 0, 0), nullptr, 0, nullptr,
									"id");
			SegmentValues flag_values(*flag_segment, RecordForm::Of(flag_column->system_type_id, 0, 0), nullptr, 0,
									  &secondary, "flag");
			RecordStager stager(*t, std::vector<int32_t>{id_column->column_id, flag_column->column_id}, TypeForms());
			std::vector<int64_t> ids(STANDARD_VECTOR_SIZE);
			std::vector<uint8_t> buffer(STANDARD_VECTOR_SIZE * 8);
			bool nulls[STANDARD_VECTOR_SIZE];
			DataChunk out;
			out.Initialize(Allocator::DefaultAllocator(), stager.Types());
			for (uint64_t at = 0; at < id_reader.RowCount(); at += STANDARD_VECTOR_SIZE) {
				const idx_t n = static_cast<idx_t>(std::min<uint64_t>(STANDARD_VECTOR_SIZE, id_reader.RowCount() - at));
				out.Reset();
				stager.BeginChunk(out);
				id_reader.Next(ids.data(), n);
				id_values.Records(ids.data(), n, buffer.data(), nulls);
				stager.StageColumn(0, buffer.data(), nulls, n);
				flag_reader.Next(ids.data(), n);
				flag_values.Records(ids.data(), n, buffer.data(), nulls);
				stager.StageColumn(1, buffer.data(), nulls, n);
				stager.CommitColumns(n);
				stager.FinalizeChunk(out);
				for (idx_t r = 0; r < n; r++, rows++) {
					const int32_t id = out.GetValue(0, r).GetValue<int32_t>();
					wrong += Value::NotDistinctFrom(out.GetValue(1, r), Value::BOOLEAN(id % 2 == 1)) ? 0 : 1;
				}
			}
		});
		Check(error.empty() && secondary_only && rows == 3000 && wrong == 0,
			  "cs_basic.flag, its rowgroup's own dictionary: " + std::to_string(rows) + " rows, " +
				  std::to_string(wrong) + " not id % 2 " + error);
	}

	std::cout << "A chunk an Append left part of a row in" << std::endl;
	{
		const CatalogTable *t = o.model.FindTable("dbo", "cs_enc_dense");
		RecordStager stager(*t, std::vector<int32_t>{t->columns[0].column_id}, TypeForms());
		DataChunk out;
		out.Initialize(Allocator::DefaultAllocator(), stager.Types());
		stager.BeginChunk(out);
		const uint8_t value[4] = {1, 0, 0, 0};
		const bool none[1] = {false};
		stager.StageColumn(0, value, none, 1);
		Check(ErrorOf([&]() { stager.StageColumn(0, value, none, 1); }).find("staged twice") != std::string::npos,
			  "a column staged twice in a round");
		Check(ErrorOf([&]() { stager.CommitColumns(2); }).find("was given") != std::string::npos,
			  "a commit of more rows than staged");
		stager.CommitColumns(1);
		Check(stager.Count() == 1, "a round committed: one row");
	}

	std::cout << "Types x encodings read" << std::endl;
	size_t cells = 0;
	for (const auto &c : coverage) {
		std::string encodings;
		for (int e : c.second) {
			encodings += (encodings.empty() ? "" : ", ") + std::to_string(e);
			cells++;
		}
		std::cout << "       " << c.first << ": " << encodings << std::endl;
	}
	// Measured on the fixture (2022): 58 of the 24 types' encodings 1, 2 and 4 (bit only 2; datetime2(0) / (7) and
	// time(7) never 1, the narrow types never 4).
	Check(cells >= 58, std::to_string(cells) + " type x encoding cells");

	std::cout << "Refused" << std::endl;
	{
		Segment s;
		s.encoding = 1;
		s.magnitude = 1;
		const RecordForm text = RecordForm::Of(167, 0, 0);	// varchar: encodings 3 / 5
		Check(ErrorOf([&]() { SegmentValues v(s, text, nullptr, 0, nullptr, "t"); }).find("do not hold") !=
				  std::string::npos,
			  "a string column");
		s.encoding = 3;
		Check(ErrorOf([&]() {
				  SegmentValues v(s, RecordForm::Of(56, 10, 0), nullptr, 0, nullptr, "t");
			  }).find("encoding 3") != std::string::npos,
			  "encoding 3");
		s.encoding = 2;
		Check(ErrorOf([&]() {
				  SegmentValues v(s, RecordForm::Of(56, 10, 0), nullptr, 0, nullptr, "t");
			  }).find("no dictionary") != std::string::npos,
			  "encoding 2 with no dictionary");
		s.encoding = 1;
		s.magnitude = 2.5;
		Check(ErrorOf([&]() {
				  SegmentValues v(s, RecordForm::Of(56, 10, 0), nullptr, 0, nullptr, "t");
			  }).find("magnitude") != std::string::npos,
			  "an integer domain's magnitude 2.5");
		// A dictionary of two int32 entries; an id past them (invariant 3).
		std::vector<uint8_t> d(64, 0);
		d[4] = 2;
		d[48] = 4;
		d[52] = 2;
		ValueDictionary dictionary(d.data(), d.size(), "d");
		s.encoding = 2;
		SegmentValues v(s, RecordForm::Of(56, 10, 0), &dictionary, 4, nullptr, "t");
		const int64_t ids[] = {3, 4, 5};
		uint8_t out[12];
		bool n[3];
		Check(ErrorOf([&]() { v.Records(ids, 2, out, n); }).empty(), "ids 3 and 4 in the dictionary");
		Check(ErrorOf([&]() { v.Records(ids, 3, out, n); }).find("in none of its dictionaries") != std::string::npos,
			  "id 5 past it");
		d[4] = 3;
		Check(ErrorOf([&]() { ValueDictionary x(d.data(), d.size(), "d"); }).find("not a non-string") !=
				  std::string::npos,
			  "a string dictionary");
		d[4] = 2;
		d[52] = 3;
		Check(ErrorOf([&]() { ValueDictionary x(d.data(), d.size(), "d"); }).find("claims 3 entries") !=
				  std::string::npos,
			  "entries past its size");
		// Review of #705 (B6): a float column's dictionary of 4-byte entries would be read as other bits.
		d[52] = 2;
		ValueDictionary narrow(d.data(), d.size(), "d");
		Check(ErrorOf([&]() {
				  SegmentValues f(s, RecordForm::Of(62, 53, 0), &narrow, 4, nullptr, "t");
			  }).find("4-byte entries") != std::string::npos,
			  "a float column's dictionary of 4-byte entries");
		// And a canonical value past its column's width (a corrupt base): NULL, counted, not a narrower width's bytes.
		Segment wide;
		wide.encoding = 4;
		wide.base_id = 1 << 20;
		SegmentValues small(wide, RecordForm::Of(52, 5, 0), nullptr, 0, nullptr, "t");	// smallint
		const int64_t small_ids[] = {0, -(1 << 20) + 7};
		uint8_t small_out[4];
		bool small_nulls[2];
		small.Records(small_ids, 2, small_out, small_nulls);
		Check(small_nulls[0] && !small_nulls[1] && small_out[2] == 7 && small.TakeOutOfRange() == 1 &&
				  small.TakeOutOfRange() == 0,
			  "a smallint's value past its two bytes: NULL and counted, one within them read");
	}

	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
