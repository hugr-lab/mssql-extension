// Spec 088 task 2: a columnstore segment of encodings 1-4 read into its data ids (cs_segment). Three sources:
//  - segments built here for each of the 15 bit-pack widths, narrow and wide, repeated and bit-packed runs of
//    random lengths (a run starting inside a word), read in chunks of random sizes: equal to a value-at-a-time
//    reading of what was built; and read a chunk at a time from the head alone, the words through a source that
//    copies just what a chunk asks for (ASan sees a read past it): no request past ceil(chunk / floor(64 / W)) + 1
//    words;
//  - E5's segments (test/data/backup/columnstore/blobs/segments, 2025): their ids' count, FNV-1a and ends equal
//    E5's clean-room decoder's (expected.txt), read whole and by DuckDB's chunk of 2048;
//  - every segment of encodings 1-4 of test/data/backup/columnstore (2022): it parses (invariant 1), and its ids'
//    extremes, NULLs aside, mapped into the value domain, equal min_data_id / max_data_id (encoding 2: within its
//    dictionary's ids, the values being task 4's).
// A width-0 segment of repeated runs, a zero-count entry among them. And the refusals: another lob type, a size off
// its header, runs short of or past row_count, a bit-packed run out of order, past the array or under width 0, an
// unknown width, a wide array of an odd unit count, a wide entry flagged 2. No SQL Server.

#include <cstdint>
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
#include "backup/backup_function_common.hpp"
#include "backup/backup_opened.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_container.hpp"
#include "backup/columnstore/cs_segment.hpp"
#include "duckdb.hpp"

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
const size_t STANDARD_VECTOR_SIZE_TEST = 2048;	// DuckDB's chunk

std::string ReadFile(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	std::stringstream s;
	s << in.rdbuf();
	return s.str();
}

void Put32(std::vector<uint8_t> &b, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		b.push_back(static_cast<uint8_t>(v >> (8 * i)));
	}
}

void Put64(std::vector<uint8_t> &b, uint64_t v) {
	Put32(b, static_cast<uint32_t>(v));
	Put32(b, static_cast<uint32_t>(v >> 32));
}

struct Built {
	std::vector<uint8_t> bytes;
	std::vector<int64_t> ids;
};

//! A segment of width `w`: repeated and bit-packed runs alternating, of random lengths, ending in a zero entry.
Built Build(uint32_t w, bool wide, std::mt19937_64 &rng, int64_t min_id) {
	const uint32_t per = 64 / w;
	const uint64_t mask = w == 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1;
	std::vector<uint64_t> packed;
	std::vector<uint8_t> rle;
	Built b;
	const int runs = 2 + static_cast<int>(rng() % 12);
	for (int i = 0; i < runs; i++) {
		const uint32_t rows = 1 + static_cast<uint32_t>(rng() % 300);
		if (i % 2 == 1) {
			const uint64_t at = packed.size();
			for (uint32_t k = 0; k < rows; k++) {
				const uint64_t v = rng() & mask;
				packed.push_back(v);
				b.ids.push_back(static_cast<int64_t>(static_cast<uint64_t>(min_id) + v));
			}
			if (wide) {
				Put64(rle, ~at);
				Put32(rle, rows);
				Put32(rle, 1);
			} else {
				Put32(rle, static_cast<uint32_t>(~at));
				Put32(rle, rows);
			}
		} else {
			const int64_t value = wide ? static_cast<int64_t>(rng()) : static_cast<int64_t>(rng() % 0x7FFFFFFF);
			b.ids.insert(b.ids.end(), rows, value);
			if (wide) {
				Put64(rle, static_cast<uint64_t>(value));
				Put32(rle, rows);
				Put32(rle, 0);
			} else {
				Put32(rle, static_cast<uint32_t>(value));
				Put32(rle, rows);
			}
		}
	}
	if (wide) {	 // the terminating entry
		Put64(rle, 0);
		Put64(rle, 0);
	} else {
		Put64(rle, 0);
	}
	const uint32_t units = static_cast<uint32_t>(rle.size() / 8);
	const uint32_t words = static_cast<uint32_t>((packed.size() + per - 1) / per);
	std::vector<uint8_t> &s = b.bytes;
	Put32(s, 1);
	Put32(s, 1);
	Put32(s, 0);
	Put32(s, 10);
	Put32(s, SEGMENT_LOB_TYPE);
	Put32(s, 1);  // one bookmark
	Put32(s, 64);
	Put32(s, units);
	s.push_back(8);
	s.push_back(0);
	s.push_back(static_cast<uint8_t>(w));
	s.push_back(static_cast<uint8_t>(w >> 8));
	Put32(s, words);
	Put64(s, static_cast<uint64_t>(min_id));
	Put64(s, 0);  // the bookmark
	s.insert(s.end(), rle.begin(), rle.end());
	for (uint32_t i = 0; i < words; i++) {
		uint64_t word = 0;
		for (uint32_t k = 0; k < per && i * per + k < packed.size(); k++) {
			word |= packed[i * per + k] << (k * w % 64);
		}
		Put64(s, word);
	}
	return b;
}

//! Every id of `reader`, in chunks of random sizes.
std::vector<int64_t> ReadAll(SegmentReader &reader, std::mt19937_64 &rng) {
	std::vector<int64_t> out(reader.RowCount());
	while (reader.Position() < reader.RowCount()) {
		const size_t left = static_cast<size_t>(reader.RowCount() - reader.Position());
		const size_t n = std::min<size_t>(left, 1 + rng() % 700);
		const size_t at = static_cast<size_t>(reader.Position());
		reader.Next(out.data() + at, n);
	}
	return out;
}

//! The words a reader asks for, copied into a buffer of exactly their size (a read past them is outside it, which
//! ASan sees), with the most one request asked for -- what a chunk holds of the bit-pack array.
class CopyingWords : public WordSource {
public:
	explicit CopyingWords(const uint8_t *words) : words_(words) {}
	const uint8_t *Words(uint64_t first, uint64_t count) override {
		window_.assign(words_ + 8 * first, words_ + 8 * (first + count));
		most = std::max(most, count);
		requests++;
		return window_.data();
	}
	uint64_t most = 0, requests = 0;

private:
	const uint8_t *words_;
	std::vector<uint8_t> window_;
};

//! `segment` read a chunk of `chunk` rows at a time from its head alone (a copy of HeadBytes) and a copying source:
//! equal to `expected`, and no request past ceil(chunk / floor(64 / W)) + 1 words.
bool ReadsByChunk(const std::vector<uint8_t> &segment, bool wide, const std::vector<int64_t> &expected, size_t chunk,
				  std::string &why) {
	const uint64_t head_bytes = SegmentReader::HeadBytes(segment.data(), segment.size());
	const std::vector<uint8_t> head(segment.begin(), segment.begin() + static_cast<std::ptrdiff_t>(head_bytes));
	CopyingWords words(segment.data() + head_bytes);
	SegmentReader reader(head.data(), head.size(), segment.size(), wide, expected.size(), words, "chunked");
	std::vector<int64_t> ids(expected.size());
	for (size_t at = 0; at < ids.size(); at += chunk) {
		reader.Next(ids.data() + at, std::min(chunk, ids.size() - at));
	}
	const uint64_t per = reader.Width() == 0 ? 1 : 64 / reader.Width();
	const uint64_t bound = reader.Width() == 0 ? 0 : (chunk + per - 1) / per + 1;
	if (ids != expected || words.most > bound) {
		why = "chunks of " + std::to_string(chunk) + ": " + (ids != expected ? "other ids" : "") + " a request of " +
			  std::to_string(words.most) + " words, the bound " + std::to_string(bound);
		return false;
	}
	return true;
}

uint64_t Fnv(const std::vector<int64_t> &ids) {
	uint64_t h = 0xcbf29ce484222325ull;
	for (int64_t v : ids) {
		for (int i = 0; i < 8; i++) {
			h ^= static_cast<uint8_t>(static_cast<uint64_t>(v) >> (8 * i));
			h *= 0x100000001b3ull;
		}
	}
	return h;
}

}  // namespace

int main() {
	std::cout << "Columnstore segments (spec 088 task 2)" << std::endl;
	std::mt19937_64 rng(88);

	std::cout << "Built segments, every width" << std::endl;
	for (uint32_t w : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 12u, 16u, 21u, 32u, 64u}) {
		for (bool wide : {false, true}) {
			size_t segments = 0, equal = 0;
			std::string error;
			for (int trial = 0; trial < 40; trial++) {
				const int64_t min_id = wide ? static_cast<int64_t>(rng()) : static_cast<int64_t>(rng() % 1000) - 500;
				const Built b = Build(w, wide, rng, min_id);
				segments++;
				const std::string e = ErrorOf([&]() {
					SegmentReader reader(b.bytes.data(), b.bytes.size(), wide, b.ids.size(), "built");
					std::string why;
					const bool chunked = ReadsByChunk(b.bytes, wide, b.ids, 1 + rng() % 2048, why) &&
										 ReadsByChunk(b.bytes, wide, b.ids, STANDARD_VECTOR_SIZE_TEST, why);
					equal += ReadAll(reader, rng) == b.ids && chunked ? 1 : 0;
					if (!chunked && error.empty()) {
						error = why;
					}
				});
				if (!e.empty() && error.empty()) {
					error = e;
				}
			}
			Check(equal == segments, "width " + std::to_string(w) + (wide ? " wide" : " narrow") + ": " +
										 std::to_string(equal) + " of " + std::to_string(segments) + " equal " + error);
		}
	}

	std::cout << "E5's segments against E5's decoder" << std::endl;
	{
		std::istringstream in(ReadFile(DIR + "blobs/segments/expected.txt"));
		std::string line;
		size_t blobs = 0;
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
			if (f.size() != 8) {
				Check(false, "expected.txt: " + line);
				continue;
			}
			const std::string raw = ReadFile(DIR + "blobs/segments/" + f[0]);
			const bool wide = f[1] == "4";
			const uint64_t rows = std::stoull(f[4]);
			std::vector<int64_t> ids;
			uint32_t width = 0;
			const std::string error = ErrorOf([&]() {
				SegmentReader reader(reinterpret_cast<const uint8_t *>(raw.data()), raw.size(), wide, rows, f[0]);
				width = reader.Width();
				ids = ReadAll(reader, rng);
			});
			char hash[17];
			std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(Fnv(ids)));
			std::string why;
			const bool chunked = error.empty() && ReadsByChunk(std::vector<uint8_t>(raw.begin(), raw.end()), wide, ids,
															   STANDARD_VECTOR_SIZE_TEST, why);
			const bool ok = chunked && !ids.empty() && std::to_string(width) == f[2] && ids.size() == rows &&
							hash == f[5] && std::to_string(ids.front()) == f[6] && std::to_string(ids.back()) == f[7];
			Check(ok, f[0] + ": width " + f[2] + ", " + f[4] + " ids as E5's " + error);
			blobs++;
		}
		// Nine: widths 2-16 narrow, and a wide one (64) holding a repeated run of a raw 64-bit id.
		Check(blobs == 9, std::to_string(blobs) + " of E5's segments compared");
	}

	std::cout << "Every segment of the fixture" << std::endl;
	{
		DuckDB db(nullptr);
		Connection con(db);
		auto &context = *con.context;
		auto headers = OpenBackupHeaders(context, std::vector<std::string>{DIR + "columnstore_full.bak"});
		auto pages = OpenBackupPages(context, *headers);
		Page boot;
		pages->store->ReadLive(1, 9, boot, "the test");
		const BootstrapTables bootstrap = ReadBootstrapTables(*pages->store, ReadBootPage(boot));
		const CatalogModel model = BuildCatalogModel(*pages->store, bootstrap);
		const ColumnstoreMetadata metadata = ColumnstoreMetadata::Read(*pages->store, bootstrap, true);
		size_t read = 0, matched = 0, ids = 0;
		std::string first_error, first_mismatch;
		for (const auto &table : model.tables) {
			if (table.shape != TableShape::Columnstore) {
				continue;
			}
			const char *name = table.name.c_str();
			const CatalogTable *t = &table;
			const ColumnstoreIndex index = metadata.IndexOf(bootstrap, t->object_id, name);
			for (const auto &p : index.partitions) {
				std::map<int32_t, uint8_t> xtype_of;  // hbcolid -> the column's system type
				for (const auto &m : ColumnsOf(bootstrap, t->object_id, p.columnstore)) {
					for (const auto &c : t->columns) {
						if (c.name == m.name) {
							xtype_of[m.hbcolid] = c.system_type_id;
						}
					}
				}
				for (const auto &s : p.segments) {
					if (s.encoding < 1 || s.encoding > 4) {
						continue;
					}
					const std::string what =
						std::string(name) + " segment " + std::to_string(s.hbcolid) + "/" + std::to_string(s.rowgroup);
					const bool floating = xtype_of[s.hbcolid] == 62 || xtype_of[s.hbcolid] == 59;  // float, real
					const bool offset = xtype_of[s.hbcolid] == 43;								   // datetimeoffset
					const std::string e = ErrorOf([&]() {
						const std::string stored =
							ReadBlob(*pages->store, p.lob_unit, s.data_ptr, s.on_disk_size, what);
						const std::string raw = (s.version & BLOB_WRAPPED)
													? UnwrapBlob(reinterpret_cast<const uint8_t *>(stored.data()),
																 stored.size(), 1 << 26, what)
													: stored;
						SegmentReader reader(reinterpret_cast<const uint8_t *>(raw.data()), raw.size(), s.encoding == 4,
											 static_cast<uint64_t>(s.row_count), what);
						const std::vector<int64_t> all = ReadAll(reader, rng);
						// The ids' extremes, NULLs aside, mapped into the domain min_data_id / max_data_id are in
						// (measured on the fixture): encoding 1 (id + base) x magnitude, a float's IEEE bits of
						// (id + base) / magnitude; 4 id + base; 3 the ids; 2 (values in the dictionary, task 4)
						// the ids within its dictionary's [3, last_id]. Ordered as the values are: a float's bits as
						// the double, a datetimeoffset's by its UTC instant (the low 48 bits, its offset above).
						auto less = [&](int64_t a, int64_t b) {
							if (floating) {
								double x, y;
								std::memcpy(&x, &a, 8);
								std::memcpy(&y, &b, 8);
								return x < y;
							}
							if (offset) {
								return (a & 0xFFFFFFFFFFFFll) < (b & 0xFFFFFFFFFFFFll);
							}
							return a < b;
						};
						int64_t lo = 0, hi = 0;
						bool any = false;
						for (int64_t id : all) {
							// NULL: null_value is an id under encodings 1-3, a value (id + base_id) under 4 (measured:
							// cs_enc_wide's i, base -2146345036, null_value -2146345036, its NULLs id 0).
							const int64_t null_key = s.encoding == 4 ? id + s.base_id : id;
							if (s.has_nulls && null_key == s.null_value) {
								continue;
							}
							int64_t v = id;
							if (s.encoding == 1) {
								if (floating) {
									const double d = static_cast<double>(id + s.base_id) / s.magnitude;
									std::memcpy(&v, &d, 8);
								} else {
									v = (id + s.base_id) * static_cast<int64_t>(s.magnitude);
								}
							} else if (s.encoding == 4) {
								v = id + s.base_id;
							}
							lo = !any || less(v, lo) ? v : lo;
							hi = !any || less(hi, v) ? v : hi;
							any = true;
						}
						bool ok;
						if (s.encoding == 2) {
							// With no primary dictionary the ids index the secondary (a rowgroup's local one).
							const Dictionary *d = p.FindDictionary(
								s.hbcolid, s.primary_dictionary >= 0 ? s.primary_dictionary : s.secondary_dictionary);
							ok = any && d && lo >= 3 && hi <= d->last_id;
						} else {
							ok = any && lo == s.min_data_id && hi == s.max_data_id;
						}
						if (!ok && first_mismatch.empty()) {
							first_mismatch = what + " (encoding " + std::to_string(s.encoding) + "): [" +
											 std::to_string(lo) + ", " + std::to_string(hi) + "], its metadata [" +
											 std::to_string(s.min_data_id) + ", " + std::to_string(s.max_data_id) + "]";
						}
						ids += all.size();
						matched += ok ? 1 : 0;
					});
					if (!e.empty() && first_error.empty()) {
						first_error = e;
					}
					read++;
				}
			}
		}
		// The server's segments of encodings 1-4 (its view, columnstore_full.segments.txt: encoding_type is field 6).
		size_t golden = 0;
		{
			std::istringstream g(ReadFile(DIR + "columnstore_full.segments.txt"));
			std::string row;
			while (std::getline(g, row)) {
				std::vector<std::string> f;
				std::stringstream s(row);
				std::string x;
				while (std::getline(s, x, '|')) {
					f.push_back(x);
				}
				golden += (f.size() > 5 && f[5].size() == 1 && f[5][0] >= '1' && f[5][0] <= '4') ? 1 : 0;
			}
		}
		Check(first_error.empty() && read == golden, std::to_string(read) + " of the server's " +
														 std::to_string(golden) + " segments parsed (invariant 1) " +
														 first_error);
		Check(matched == read, std::to_string(matched) + " of " + std::to_string(read) + " segments' " +
								   std::to_string(ids) + " ids: their extremes, mapped, are the segment's min / max " +
								   first_mismatch);
	}

	std::cout << "Width 0: repeated runs only" << std::endl;
	{
		// (5 x 10), a zero-count entry (carries nothing), (9 x 3), the terminator; no bit-pack array.
		std::vector<uint8_t> s;
		for (uint32_t v : {1u, 1u, 0u, 10u, SEGMENT_LOB_TYPE, 0u, 64u, 4u}) {
			Put32(s, v);
		}
		s.push_back(8);
		s.push_back(0);
		s.push_back(0);
		s.push_back(0);
		Put32(s, 0);
		Put64(s, 0);
		for (uint32_t v : {5u, 10u, 7u, 0u, 9u, 3u, 0u, 0u}) {
			Put32(s, v);
		}
		std::vector<int64_t> want(10, 5);
		want.insert(want.end(), 3, 9);
		std::vector<int64_t> got;
		const std::string e = ErrorOf([&]() {
			SegmentReader reader(s.data(), s.size(), false, 13, "width 0");
			got = ReadAll(reader, rng);
		});
		Check(e.empty() && got == want, "13 ids of two runs, the zero-count entry between them carrying none " + e);
	}

	std::cout << "Refused" << std::endl;
	{
		const Built b = Build(9, false, rng, 3);
		auto refused = [&](std::vector<uint8_t> bytes, uint64_t rows, const char *expect) {
			const std::string e = ErrorOf([&]() { SegmentReader r(bytes.data(), bytes.size(), false, rows, "t"); });
			return e.find(expect) != std::string::npos;
		};
		std::vector<uint8_t> bad = b.bytes;
		bad[16] = 7;
		Check(refused(bad, b.ids.size(), "lob type 7"), "another lob type");
		bad = b.bytes;
		bad.push_back(0);
		Check(refused(bad, b.ids.size(), "48 + 8(B + R + U)"), "a size off its header");
		Check(refused(b.bytes, b.ids.size() + 1, "its runs hold"), "runs short of row_count");
		Check(refused(b.bytes, b.ids.size() - 1, "more than its"), "runs past row_count");
		bad = b.bytes;
		bad[34] = 11;
		Check(refused(bad, b.ids.size(), "width 11"), "an unknown width");
		// The first bit-packed run (entry 1) moved to index 1: out of order.
		bad = b.bytes;
		const size_t entry1 = SEGMENT_HEADER_SIZE + 8 + 8;
		const uint32_t moved = ~uint32_t(1);
		std::memcpy(&bad[entry1], &moved, 4);
		Check(refused(bad, b.ids.size(), "a bit-packed run of"), "a bit-packed run out of order");
		bad = b.bytes;
		bad[36] = 0;
		bad[37] = 0;
		bad.resize(bad.size() - 8 * (b.bytes[36] | b.bytes[37] << 8));
		Check(refused(bad, b.ids.size(), "a bit-packed run of"), "a bit-packed run past the array");
		bad = b.bytes;
		bad[34] = 0;
		bad[35] = 0;
		Check(refused(bad, b.ids.size(), "under bit-pack width 0"), "a bit-packed run under width 0");
		// Wide: the first entry (a repeated run) flagged 2; the last unit dropped, the array an odd count of units.
		const Built w = Build(16, true, rng, 3);
		auto refused_wide = [&](std::vector<uint8_t> bytes, const char *expect) {
			const std::string e =
				ErrorOf([&]() { SegmentReader r(bytes.data(), bytes.size(), true, w.ids.size(), "t"); });
			return e.find(expect) != std::string::npos;
		};
		bad = w.bytes;
		bad[SEGMENT_HEADER_SIZE + 8 + 12] = 2;
		Check(refused_wide(bad, "flagged 2"), "a wide entry flagged 2");
		bad = w.bytes;
		const uint32_t units = bad[28] | bad[29] << 8 | bad[30] << 16 | static_cast<uint32_t>(bad[31]) << 24;
		const uint32_t fewer = units - 1;
		std::memcpy(&bad[28], &fewer, 4);
		bad.erase(bad.begin() + SEGMENT_HEADER_SIZE + 8 + 8 * fewer, bad.begin() + SEGMENT_HEADER_SIZE + 8 + 8 * units);
		Check(refused_wide(bad, "units"), "a wide array of an odd unit count");
	}

	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
