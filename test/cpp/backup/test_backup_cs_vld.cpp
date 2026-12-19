// Spec 088 task 5: a columnstore segment of encoding 5 (VLD) read a chunk at a time (cs_vld). Three sources:
//  - E5's segments (test/data/backup/columnstore/blobs/vld, 2025): a vector column on compressed pages (five fixed
//    width, one variable with a NULL), and 8-byte values on fixed-width compressed pages -- their rows' values equal
//    E5's clean-room decoder's (expected.txt), read in chunks of DuckDB's 2048 and of random sizes, whole and through a
//    source that copies just the page asked for (a read past it is outside it, which ASan sees);
//  - the fixture's cs_vld (2022): decimal(38) / numeric(28) / decimal(19), datetimeoffset(3) / (7),
//    uniqueidentifier, binary(16), char(20) stored by value, decimal(19)'s canonical pages (twice the unscaled value,
//    odd values of both signs) and one at int64's edges (its row bytes), NULL on every 11th row -- each row, its values
//    staged through RecordStager's columnar input (StageColumnBytes) and the codec's kernels, equals the heap's
//    (cs_vld_rows) as mssql_backup_scan reads it;
//  - the refusals, on a segment built here. No SQL Server.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "backup/backup_boot.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_type_forms.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_container.hpp"
#include "backup/columnstore/cs_segment.hpp"
#include "backup/columnstore/cs_values.hpp"
#include "backup/columnstore/cs_vld.hpp"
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

const std::string DIR = "test/data/backup/columnstore/";

std::string ReadFile(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	std::stringstream s;
	s << in.rdbuf();
	return s.str();
}

std::string Hex(const uint8_t *p, size_t n) {
	static const char *digits = "0123456789abcdef";
	std::string s;
	for (size_t i = 0; i < n; i++) {
		s += digits[p[i] >> 4];
		s += digits[p[i] & 15];
	}
	return s;
}

//! The page asked for, copied into a buffer of exactly its size.
class CopyingPages : public VldPageSource {
public:
	explicit CopyingPages(const uint8_t *segment) : segment_(segment) {}
	const uint8_t *Page(uint32_t p, uint64_t offset, uint32_t size) override {
		(void)p;
		page_.assign(segment_ + offset, segment_ + offset + size);
		return page_.data();
	}

private:
	const uint8_t *segment_;
	std::vector<uint8_t> page_;
};

//! A reader's every row, in chunks of `chunk` (0: random sizes): FNV-1a 64 as expected.txt states it, the first
//! and the last value.
std::string ReadAll(VldReader &reader, size_t chunk, std::mt19937_64 &rng) {
	uint64_t h = 0xcbf29ce484222325ull;
	auto eat = [&](const uint8_t *p, size_t n) {
		for (size_t i = 0; i < n; i++) {
			h = (h ^ p[i]) * 0x100000001b3ull;
		}
	};
	std::string first, last;
	const uint8_t *data[2048];
	uint32_t sizes[2048];
	bool nulls[2048];
	while (reader.Position() < reader.RowCount()) {
		const size_t left = static_cast<size_t>(reader.RowCount() - reader.Position());
		const size_t n = std::min<size_t>(left, chunk ? chunk : 1 + rng() % 2048);
		const bool at_start = reader.Position() == 0;
		reader.Next(n, data, sizes, nulls);
		for (size_t k = 0; k < n; k++) {
			const std::string value = nulls[k] ? "NULL" : Hex(data[k], std::min<uint32_t>(24, sizes[k]));
			if (at_start && k == 0) {
				first = value;
			}
			last = value;
			if (nulls[k]) {
				const uint8_t mark = 0xFF;
				eat(&mark, 1);
			} else {
				const uint8_t prefix[5] = {0, static_cast<uint8_t>(sizes[k]), static_cast<uint8_t>(sizes[k] >> 8),
										   static_cast<uint8_t>(sizes[k] >> 16), static_cast<uint8_t>(sizes[k] >> 24)};
				eat(prefix, 5);
				eat(data[k], sizes[k]);
			}
		}
	}
	char hash[17];
	std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(h));
	return std::to_string(reader.RowCount()) + "|" + hash + "|" + first + "|" + last;
}

void Put32(std::vector<uint8_t> &b, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		b.push_back(static_cast<uint8_t>(v >> (8 * i)));
	}
}

//! A VLD segment of `runs` (value, count) over one variable-width page of "ab", NULL, "cde".
std::vector<uint8_t> Built(const std::vector<std::pair<uint32_t, uint32_t>> &runs, uint32_t strings = 3,
						   uint8_t compression = 0) {
	std::vector<uint8_t> page;
	Put32(page, 9);
	page.push_back(compression);
	page.push_back(0);
	page.push_back(0xFF);
	page.push_back(0xFF);
	Put32(page, 3);
	for (char c : std::string("abcde")) {
		page.push_back(static_cast<uint8_t>(c));
	}
	for (uint16_t offset : {uint16_t(2), uint16_t(0xFFFE), uint16_t(0)}) {	// reverse order: value 2's first
		page.push_back(static_cast<uint8_t>(offset));
		page.push_back(static_cast<uint8_t>(offset >> 8));
	}
	std::vector<uint8_t> b;
	for (uint32_t v : {1u, 1u, 0u, 10u, VLD_LOB_TYPE, 0u, 0u, static_cast<uint32_t>(runs.size() + 1)}) {
		Put32(b, v);
	}
	b.push_back(8);
	b.push_back(0);
	for (const auto &r : runs) {
		Put32(b, r.first);
		Put32(b, r.second);
	}
	Put32(b, 0);
	Put32(b, 0);
	for (uint32_t v : {8u, strings, 8192u, 1u, 4u, 1u, static_cast<uint32_t>(page.size())}) {
		Put32(b, v);
	}
	b.insert(b.end(), page.begin(), page.end());
	return b;
}

//! A VLD segment of `runs` over `pages` (each a whole page: header and body), `strings` values in all.
std::vector<uint8_t> BuiltPages(const std::vector<std::pair<uint32_t, uint32_t>> &runs,
								const std::vector<std::vector<uint8_t>> &pages, uint32_t strings) {
	std::vector<uint8_t> b;
	for (uint32_t v : {1u, 1u, 0u, 10u, VLD_LOB_TYPE, 0u, 0u, static_cast<uint32_t>(runs.size() + 1)}) {
		Put32(b, v);
	}
	b.push_back(8);
	b.push_back(0);
	for (const auto &r : runs) {
		Put32(b, r.first);
		Put32(b, r.second);
	}
	Put32(b, 0);
	Put32(b, 0);
	for (uint32_t v : {8u, strings, 8192u, 1u, 4u, static_cast<uint32_t>(pages.size())}) {
		Put32(b, v);
	}
	for (const auto &p : pages) {
		Put32(b, static_cast<uint32_t>(p.size()));
	}
	for (const auto &p : pages) {
		b.insert(b.end(), p.begin(), p.end());
	}
	return b;
}

//! A fixed-width page of `values` 8-byte integers, its compression byte `compression`.
std::vector<uint8_t> FixedPage(const std::vector<int64_t> &values, uint8_t compression) {
	std::vector<uint8_t> page;
	Put32(page, 9);
	page.push_back(compression);
	page.push_back(0);
	page.push_back(8);
	page.push_back(0);
	Put32(page, static_cast<uint32_t>(values.size()));
	for (int64_t v : values) {
		Put32(page, static_cast<uint32_t>(v));
		Put32(page, static_cast<uint32_t>(static_cast<uint64_t>(v) >> 32));
	}
	return page;
}

uint32_t Address(uint32_t kind, uint32_t index, uint32_t page) {
	return kind << 30 | index << 15 | page;
}

}  // namespace

int main() {
	std::cout << "Columnstore encoding 5 (spec 088 task 5)" << std::endl;
	std::mt19937_64 rng(5);

	std::cout << "E5's segments against E5's decoder" << std::endl;
	{
		std::istringstream in(ReadFile(DIR + "blobs/vld/expected.txt"));
		std::string line;
		size_t compared = 0;
		while (std::getline(in, line)) {
			if (line.empty() || line[0] == '#') {
				continue;
			}
			std::vector<std::string> f;
			std::stringstream s(line);
			std::string x;
			while (std::getline(s, x, '|')) {
				f.push_back(x);
			}
			if (f.size() != 5) {
				Check(false, "expected.txt: " + line);
				continue;
			}
			const std::string raw = ReadFile(DIR + "blobs/vld/" + f[0]);
			const uint8_t *data = reinterpret_cast<const uint8_t *>(raw.data());
			const uint64_t rows = std::stoull(f[1]);
			const std::string want = f[1] + "|" + f[2] + "|" + f[3] + "|" + f[4];
			std::string whole, random, copied;
			uint32_t compressed = 0, fixed = 0, variable = 0;
			const std::string error = ErrorOf([&]() {
				VldReader a(data, raw.size(), rows, RecordForm(), f[0]);
				whole = ReadAll(a, 2048, rng);
				compressed = a.compressed_pages;
				fixed = a.fixed_pages;
				variable = a.variable_pages;
				VldReader b(data, raw.size(), rows, RecordForm(), f[0]);
				random = ReadAll(b, 0, rng);
				const uint64_t head_bytes = VldReader::HeadBytes(data, raw.size());
				const std::vector<uint8_t> head(data, data + head_bytes);
				CopyingPages pages(data);
				VldReader c(head.data(), head.size(), raw.size(), rows, pages, RecordForm(), f[0]);
				copied = ReadAll(c, 2048, rng);
			});
			Check(error.empty() && whole == want && random == want && copied == want,
				  f[0] + ": " + f[1] + " rows as E5's, whole, at random and page by page (" +
					  std::to_string(compressed) + " compressed, " + std::to_string(fixed) + " fixed, " +
					  std::to_string(variable) + " variable pages) " + error);
			compared++;
		}
		Check(compared == 2, std::to_string(compared) + " of E5's segments compared");
	}

	std::cout << "The fixture's cs_vld against its heap" << std::endl;
	{
		DuckDB db(nullptr);
		db.LoadStaticExtension<MssqlExtension>();
		Connection con(db);
		auto &context = *con.context;
		const std::string path = DIR + "columnstore_full.bak";
		std::map<int32_t, std::vector<Value>> heap;
		auto result = con.Query("SELECT * FROM mssql_backup_scan('" + path + "', 'dbo', 'cs_vld_rows')");
		while (auto chunk = result->Fetch()) {
			for (idx_t r = 0; r < chunk->size(); r++) {
				std::vector<Value> row;
				for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
					row.push_back(chunk->GetValue(c, r));
				}
				heap[row[0].GetValue<int32_t>()] = std::move(row);
			}
		}
		auto headers = OpenBackupHeaders(context, std::vector<std::string>{path});
		auto pages = OpenBackupPages(context, *headers);
		const PageStore &store = *pages->store;
		Page boot;
		store.ReadLive(1, 9, boot, "the test");
		const BootstrapTables bootstrap = ReadBootstrapTables(store, ReadBootPage(boot));
		const CatalogModel model = BuildCatalogModel(store, bootstrap);
		const ColumnstoreMetadata metadata = ColumnstoreMetadata::Read(store, bootstrap, true);
		const CatalogTable *t = model.FindTable("dbo", "cs_vld");
		size_t compared = 0, unequal = 0, null_values = 0, encoding5 = 0;
		uint32_t compressed = 0, fixed = 0, variable = 0, canonical = 0;
		std::string first_unequal;
		const std::string error = ErrorOf([&]() {
			const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, "cs_vld");
			const ColumnstorePartition &p = index.partitions.at(0);
			std::map<std::string, int32_t> hbcolid;
			for (const auto &m : ColumnsOf(bootstrap, t->object_id, p.columnstore)) {
				hbcolid[m.name] = m.hbcolid;
			}
			std::vector<int32_t> column_ids;
			for (const auto &c : t->columns) {
				column_ids.push_back(c.column_id);
			}
			RecordStager stager(*t, column_ids, TypeForms());
			// The id column (encoding 1) by task 3's path; every other column by value.
			std::vector<std::string> raw(t->columns.size());
			std::unique_ptr<SegmentReader> id_reader;
			std::unique_ptr<SegmentValues> id_values;
			std::vector<std::unique_ptr<VldReader>> readers(t->columns.size());
			for (size_t i = 0; i < t->columns.size(); i++) {
				const CatalogColumn &c = t->columns[i];
				const Segment *s = p.FindSegment(0, hbcolid.at(c.name));
				const std::string stored = ReadBlob(store, p.lob_unit, s->data_ptr, s->on_disk_size, c.name);
				raw[i] = (s->version & BLOB_WRAPPED) ? UnwrapBlob(reinterpret_cast<const uint8_t *>(stored.data()),
																  stored.size(), 1 << 28, c.name)
													 : stored;
				const uint8_t *bytes = reinterpret_cast<const uint8_t *>(raw[i].data());
				if (i == 0) {
					id_reader.reset(
						new SegmentReader(bytes, raw[i].size(), false, static_cast<uint64_t>(s->row_count), "id"));
					id_values.reset(
						new SegmentValues(*s, RecordForm::Of(c.system_type_id, 0, 0), nullptr, 0, nullptr, "id"));
					continue;
				}
				if (s->encoding != 5) {
					throw std::runtime_error(c.name + ": encoding " + std::to_string(s->encoding) + ", not 5");
				}
				encoding5++;
				readers[i].reset(new VldReader(bytes, raw[i].size(), static_cast<uint64_t>(s->row_count),
											   RecordForm::Of(c.system_type_id, c.precision, c.scale), c.name));
			}
			DataChunk out;
			out.Initialize(Allocator::DefaultAllocator(), stager.Types());
			std::vector<int64_t> ids(STANDARD_VECTOR_SIZE);
			std::vector<uint8_t> buffer(STANDARD_VECTOR_SIZE * 8);
			const uint8_t *data[STANDARD_VECTOR_SIZE];
			uint32_t sizes[STANDARD_VECTOR_SIZE];
			bool nulls[STANDARD_VECTOR_SIZE];
			for (uint64_t at = 0; at < id_reader->RowCount(); at += STANDARD_VECTOR_SIZE) {
				const idx_t n =
					static_cast<idx_t>(std::min<uint64_t>(STANDARD_VECTOR_SIZE, id_reader->RowCount() - at));
				out.Reset();
				stager.BeginChunk(out);
				id_reader->Next(ids.data(), n);
				id_values->Records(ids.data(), n, buffer.data(), nulls);
				stager.StageColumn(0, buffer.data(), nulls, n);
				for (size_t i = 1; i < readers.size(); i++) {
					readers[i]->Next(n, data, sizes, nulls);
					for (idx_t k = 0; k < n; k++) {
						null_values += nulls[k] ? 1 : 0;
					}
					stager.StageColumnBytes(i, data, sizes, nulls, n);
				}
				stager.CommitColumns(n);
				stager.FinalizeChunk(out);
				for (idx_t r = 0; r < out.size(); r++, compared++) {
					const int32_t id = out.GetValue(0, r).GetValue<int32_t>();
					auto h = heap.find(id);
					for (idx_t c = 1; c < out.ColumnCount(); c++) {
						const Value mine = out.GetValue(c, r);
						if (h == heap.end() || !Value::NotDistinctFrom(mine, h->second[c])) {
							unequal++;
							if (first_unequal.empty()) {
								first_unequal = "id " + std::to_string(id) + " " + t->columns[c].name + ": " +
												mine.ToString() + " vs the heap's " +
												(h == heap.end() ? "(no row)" : h->second[c].ToString());
							}
						}
					}
				}
			}
			for (const auto &r : readers) {
				if (r) {
					compressed += r->compressed_pages;
					fixed += r->fixed_pages;
					variable += r->variable_pages;
					canonical += r->canonical_pages;
				}
			}
		});
		Check(error.empty() && heap.size() == 3000 && compared == 3000 && unequal == 0 && encoding5 == 10,
			  "cs_vld: " + std::to_string(compared) + " rows of " + std::to_string(encoding5) + " columns by value (" +
				  std::to_string(null_values) + " NULL values) equal the heap's " + std::to_string(heap.size()) + " " +
				  error + first_unequal);
		// Measured on the fixture (2022): every page variable-width (NULLs among its values); 2 canonical pages, d19's
		// and odd's (edge's doubled values pass 64 bits: its row bytes).
		Check(variable == 10 && canonical == 2 && compressed > 0,
			  std::to_string(compressed) + " compressed, " + std::to_string(fixed) + " fixed, " +
				  std::to_string(variable) + " variable, " + std::to_string(canonical) + " canonical pages decoded");
	}

	std::cout << "A segment built here" << std::endl;
	{
		// Rows: value 0 ("ab") twice, then values 0..2 ("ab", NULL, "cde").
		const std::vector<uint8_t> b = Built({{Address(1, 0, 0), 2}, {Address(2, 0, 0), 3}});
		std::vector<std::string> got;
		const std::string e = ErrorOf([&]() {
			VldReader r(b.data(), b.size(), 5, RecordForm(), "built");
			const uint8_t *data[5];
			uint32_t sizes[5];
			bool nulls[5];
			r.Next(5, data, sizes, nulls);
			for (int k = 0; k < 5; k++) {
				got.push_back(nulls[k] ? "NULL" : std::string(reinterpret_cast<const char *>(data[k]), sizes[k]));
			}
		});
		Check(e.empty() && got == std::vector<std::string>({"ab", "ab", "ab", "NULL", "cde"}),
			  "a repeated run and a consecutive one, a NULL among them " + e);
		// Review of #705 (B2): 2048 repeat runs of one row each, of one value: the chunk holds the value once.
		{
			const std::vector<std::pair<uint32_t, uint32_t>> runs(2048, std::make_pair(Address(1, 0, 0), 1u));
			const std::vector<uint8_t> repeated = Built(runs);
			VldReader r(repeated.data(), repeated.size(), 2048, RecordForm(), "built");
			std::vector<const uint8_t *> data(2048);
			std::vector<uint32_t> sizes(2048);
			std::unique_ptr<bool[]> nulls(new bool[2048]);
			r.Next(2048, data.data(), sizes.data(), nulls.get());
			bool shared = true;
			for (size_t k = 0; k < 2048; k++) {
				shared = shared && !nulls[k] && sizes[k] == 2 && data[k] == data[0];
			}
			Check(shared && std::string(reinterpret_cast<const char *>(data[0]), 2) == "ab",
				  "2048 repeat runs of one value: its one place in the chunk");
		}
		auto refused = [&](std::vector<uint8_t> bytes, uint64_t rows, const char *expect,
						   const RecordForm &form = RecordForm()) {
			const std::string error = ErrorOf([&]() {
				VldReader r(bytes.data(), bytes.size(), rows, form, "t");
				std::vector<const uint8_t *> data(rows);
				std::vector<uint32_t> sizes(rows);
				std::unique_ptr<bool[]> nulls(new bool[rows]);
				r.Next(rows, data.data(), sizes.data(), nulls.get());
			});
			return error.find(expect) != std::string::npos;
		};
		std::vector<uint8_t> bad = b;
		bad[16] = 3;
		Check(refused(bad, 5, "lob type 3"), "another lob type");
		bad = b;
		bad.push_back(0);
		Check(refused(bad, 5, "its pages end at"), "pages ending before the segment does");
		Check(refused(Built({{Address(2, 0, 0), 3}}, 4), 3, "its header 4"), "page counts not its header's S");
		Check(refused(Built({{Address(3, 0, 0), 3}}), 3, "kind 3"), "an RLE entry of kind 3");
		Check(refused(Built({{Address(1, 3, 0), 3}}), 3, "addressing value 3"), "a value past its page");
		Check(refused(Built({{Address(1, 0, 1), 3}}), 3, "of 1 pages"), "a page past the segment's");
		Check(refused(Built({{Address(2, 1, 0), 3}}), 3, "past its 3"), "a consecutive run past the values");
		Check(refused(Built({{Address(2, 0, 0), 3}}), 4, "its runs hold 3 rows"), "runs short of the row count");
		Check(refused(Built({{Address(2, 0, 0), 3}}), 2, "more than its 2"), "runs past the row count");
		Check(refused(Built({{Address(2, 0, 0), 3}}, 3, 2), 3, "compression 2"), "a page of another compression");
		Check(refused(Built({{Address(2, 0, 0), 3}}, 3, 0x40), 3, "bits other than"),
			  "a compression byte of an unknown bit");
		Check(refused(Built({{Address(2, 0, 0), 3}}, 3, 0x10), 3, "not a decimal"),
			  "a page of canonical values for a column not a decimal (a string)");
		Check(refused(Built({{Address(2, 0, 0), 3}}, 3, 0x10), 3, "a canonical value of 2 bytes",
					  RecordForm::Of(106, 19, 4)),
			  "a canonical value not 8 bytes");
		bad = Built({{Address(2, 0, 0), 3}});
		bad[bad.size() - 2] = 9;  // value 0's offset 9, past value 2's start
		Check(refused(bad, 3, "past the next's"), "offsets out of order");
		bad = Built({{Address(2, 0, 0), 3}});
		bad[bad.size() - 6] = 40;  // value 2's offset 40, past the strings
		Check(refused(bad, 3, "past the next's"), "an offset past the values");
		const size_t page_at = bad.size() - (12 + 5 + 6);  // the built page's first byte
		bad = Built({{Address(2, 0, 0), 3}});
		bad[page_at] = 8;
		Check(refused(bad, 3, "sub-lob type 8"), "a page of another sub-lob type");
		bad = Built({{Address(2, 0, 0), 3}});
		bad[page_at - 4] = 200;	 // the page's size past the segment
		Check(refused(bad, 3, "past its end"), "a page past the segment's end");
		bad = Built({{Address(2, 0, 0), 3}});
		bad[page_at + 8] = 0x01;  // a count of 65,539: past what a page holds
		bad[page_at + 10] = 0x01;
		Check(refused(bad, 3, "past 65536"), "a page of more values than a page holds");
		// Fixed width: two values of 8 bytes on a page of 4.
		std::vector<uint8_t> fixed = FixedPage({1, 2}, 0);
		fixed.resize(fixed.size() - 12);
		Check(refused(BuiltPages({{Address(2, 0, 0), 2}}, {fixed}, 2), 2, "past its 4 bytes"),
			  "fixed-width values past their page");
		// A compressed page of one value whose u16 of size - 1 is cut short.
		std::vector<uint8_t> compressed = FixedPage({}, 1);
		compressed[8] = 1;
		compressed.push_back(0);
		Check(refused(BuiltPages({{Address(2, 0, 0), 1}}, {compressed}, 1), 1, "shorter than its compressed header"),
			  "a compressed page shorter than its header");
		// One 8-byte value on an uncompressed page whose body is past 64 KB.
		std::vector<uint8_t> big = FixedPage({7}, 0);
		big.resize(12 + VLD_PAGE_MAX + 1, 0);
		Check(refused(BuiltPages({{Address(2, 0, 0), 1}}, {big}, 1), 1, "past a page's 65536"),
			  "an uncompressed page past 64 KB");
		// What its decoded pages can hold (the review of #750): as many pages as it caches, each its largest page's
		// body and offsets -- an uncompressed one's stored bytes, a compressed one's VLD_PAGE_MAX.
		{
			const std::vector<uint8_t> page = FixedPage({7, 8, 9}, 0);
			const uint64_t one = (page.size() - 12) + 8 * 3 + 1;
			auto bound = [&](const std::vector<std::vector<uint8_t>> &pages) {
				const std::vector<uint8_t> b =
					BuiltPages({{Address(2, 0, 0), uint32_t(3 * pages.size())}}, pages, uint32_t(3 * pages.size()));
				uint64_t bytes = 0;
				const std::string error = ErrorOf([&]() {
					bytes = VldReader(b.data(), b.size(), 3 * pages.size(), RecordForm(), "t").DecodedBytesBound();
				});
				return error.empty() ? bytes : uint64_t(0);
			};
			Check(bound({page}) == one, "one page: its body and offsets (" + std::to_string(bound({page})) + ")");
			const std::vector<std::vector<uint8_t>> six(6, page);
			Check(bound(six) == 4 * one, "six pages: the four it caches (" + std::to_string(bound(six)) + ")");
			std::vector<uint8_t> packed = FixedPage({7, 8, 9}, 1);
			Check(bound({page, packed}) == 2 * (VLD_PAGE_MAX + 8 * 3 + 1),
				  "a compressed page: VLD_PAGE_MAX its body, the largest for both slots (" +
					  std::to_string(bound({page, packed})) + ")");
		}
		Check(refused(BuiltPages({{Address(2, 0, 0), 1}}, {FixedPage({3}, 0x10)}, 1), 1, "an odd canonical value",
					  RecordForm::Of(106, 19, 4)),
			  "an odd canonical value");
		Check(refused(BuiltPages({{Address(2, 0, 0), 1}}, {FixedPage({4}, 0x10)}, 1), 1, "10 digits or more",
					  RecordForm::Of(106, 9, 2)),
			  "canonical values for a decimal(9), whose 4 bytes would cut them");
		const std::vector<uint8_t> whole = Built({{Address(2, 0, 0), 3}});
		const uint64_t head_bytes = VldReader::HeadBytes(whole.data(), whole.size());
		SpanPages span(whole.data());
		Check(ErrorOf([&]() {
				  VldReader r(whole.data(), head_bytes - 1, whole.size(), 3, span, RecordForm(), "t");
			  }).find("short of its page sizes") != std::string::npos,
			  "a head shorter than its page sizes");
	}

	std::cout << "Canonical values in every decimal width" << std::endl;
	{
		// -3 and 5 stored doubled; read into decimal(19) / (28) / (38): a sign byte and 8 / 12 / 16 bytes of magnitude.
		for (uint8_t precision : {uint8_t(19), uint8_t(28), uint8_t(38)}) {
			const RecordForm form = RecordForm::Of(106, precision, 0);
			const std::vector<uint8_t> s = BuiltPages({{Address(2, 0, 0), 2}}, {FixedPage({-6, 10}, 0x10)}, 2);
			std::string got;
			const std::string e = ErrorOf([&]() {
				VldReader r(s.data(), s.size(), 2, form, "canonical");
				const uint8_t *data[2];
				uint32_t sizes[2];
				bool nulls[2];
				r.Next(2, data, sizes, nulls);
				got = Hex(data[0], sizes[0]) + " " + Hex(data[1], sizes[1]);
			});
			const std::string zeros((form.width - 2) * 2, '0');
			const std::string want = "0003" + zeros + " 0105" + zeros;
			Check(e.empty() && got == want, "decimal(" + std::to_string(precision) + "): " + got + " " + e);
		}
	}

	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
