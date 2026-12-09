// Spec 088 task 1: a clustered columnstore index's catalog (cs_catalog) and its blobs (cs_container), on
// test/data/backup/columnstore (2022: OPEN, COMPRESSED and TOMBSTONE rowgroups, a delete bitmap, a dropped column,
// a (max) column, COLUMNSTORE_ARCHIVE, two partitions). The rowgroups, segments and dictionaries the reader finds equal
// the server's views right after the backup (columnstore_golden.sql); every blob reads to its on_disk_size, a wrapped
// one unwraps, and a segment of encodings 1-4 then satisfies its header's size (invariant 1's first half: 48 +
// 8(B + R + U)). E5's wrapped blobs unwrap to their raw bytes. No SQL Server.

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "backup/backup_boot.hpp"
#include "backup/backup_bytes.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_function_common.hpp"
#include "backup/backup_opened.hpp"
#include "backup/columnstore/cs_catalog.hpp"
#include "backup/columnstore/cs_container.hpp"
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

std::string ReadFile(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	std::stringstream s;
	s << in.rdbuf();
	return s.str();
}

//! A golden file's rows (sqlcmd -s '|' -W): its header, the dashes and an informational line left out.
std::vector<std::vector<std::string>> Golden(const std::string &name) {
	std::vector<std::vector<std::string>> rows;
	std::istringstream in(ReadFile(DIR + name));
	std::string line;
	bool header = true;
	while (std::getline(in, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		if (line.empty() || line.find('|') == std::string::npos || line.rfind("Warning", 0) == 0 || line[0] == '-') {
			continue;
		}
		if (header) {
			header = false;
			continue;
		}
		std::vector<std::string> fields;
		std::stringstream s(line);
		std::string f;
		while (std::getline(s, f, '|')) {
			fields.push_back(f);
		}
		rows.push_back(fields);
	}
	return rows;
}

std::string Join(const std::vector<std::string> &fields) {
	std::string out;
	for (size_t i = 0; i < fields.size(); i++) {
		out += (i ? "|" : "") + fields[i];
	}
	return out;
}

uint32_t U32(const std::string &b, size_t at) {
	uint32_t v;
	std::memcpy(&v, b.data() + at, 4);
	return v;
}

//! A blob's stored bytes held in memory (the reader's are its LOB tree's pages): OpenUnwrapped's input in the tests.
class SpanBlob : public BlobBytes {
public:
	explicit SpanBlob(std::string bytes) : bytes_(std::move(bytes)) {}
	uint64_t Size() const override {
		return bytes_.size();
	}
	void Read(uint64_t offset, size_t size, uint8_t *out) override {
		if (offset > bytes_.size() || size > bytes_.size() - offset) {
			throw FormatError("backup: the span: a read past it");
		}
		std::memcpy(out, bytes_.data() + offset, size);
	}
	uint64_t HeldBytes() const override {
		return bytes_.size();
	}
	void Use(const BlobPageFetch &fetch) override {
		(void)fetch;
	}
	void Prefetch() override {}

private:
	std::string bytes_;
};

//! A blob that claims `size` bytes and holds `real` of them (zeros past `head`): each read's size recorded, a read past
//! `real` refused -- what a crafted segment's claims meet in a stream (the review of #750).
class ClaimingBlob : public BlobBytes {
public:
	ClaimingBlob(std::string head, uint64_t size, uint64_t real) : head_(std::move(head)), size_(size), real_(real) {}
	uint64_t Size() const override {
		return size_;
	}
	void Read(uint64_t offset, size_t size, uint8_t *out) override {
		largest = std::max<uint64_t>(largest, size);
		if (offset > real_ || size > real_ - offset) {
			throw FormatError("backup: the claiming blob: a read past its " + std::to_string(real_) + " bytes");
		}
		for (size_t i = 0; i < size; i++) {
			out[i] = offset + i < head_.size() ? static_cast<uint8_t>(head_[offset + i]) : 0;
		}
	}
	uint64_t HeldBytes() const override {
		return 0;
	}
	void Use(const BlobPageFetch &fetch) override {
		(void)fetch;
	}
	void Prefetch() override {}
	uint64_t largest = 0;

private:
	std::string head_;
	uint64_t size_, real_;
};

//! `blob`'s bytes read `step` at a time, forward, then backward.
std::pair<std::string, std::string> ReadInSteps(BlobBytes &blob, size_t step) {
	const size_t n = static_cast<size_t>(blob.Size());
	std::string forward(n, '\0'), backward(n, '\0');
	for (size_t at = 0; at < n; at += step) {
		blob.Read(at, std::min(step, n - at), reinterpret_cast<uint8_t *>(&forward[at]));
	}
	for (size_t end = n; end > 0;) {
		const size_t at = end > step ? end - step : 0;
		blob.Read(at, end - at, reinterpret_cast<uint8_t *>(&backward[at]));
		end = at;
	}
	return std::make_pair(forward, backward);
}

}  // namespace

int main() {
	std::cout << "Columnstore catalog and blobs (spec 088 task 1)" << std::endl;
	DuckDB db(nullptr);
	Connection con(db);
	auto &context = *con.context;

	std::cout << "E5's wrapped blobs" << std::endl;
	for (const char *name : {"cs_arch.1_c4_s0_e3.seg", "cs_arch.1_c4_d0.dict", "cs_str.1_c18_d0.dict"}) {
		const std::string wrapped = ReadFile(DIR + "blobs/" + name);
		const std::string raw = ReadFile(DIR + "blobs/" + name + ".raw");
		std::string got;
		const std::string error = ErrorOf([&]() {
			got = UnwrapBlob(reinterpret_cast<const uint8_t *>(wrapped.data()), wrapped.size(), 1 << 26, name);
		});
		Check(error.empty() && got == raw,
			  std::string(name) + ": unwrapped to its " + std::to_string(raw.size()) + " raw bytes " + error);
	}

	std::cout << "A container that is not one" << std::endl;
	{
		const std::string wrapped = ReadFile(DIR + "blobs/cs_arch.1_c4_s0_e3.seg");
		auto unwrap = [](const std::string &b) {
			return ErrorOf(
				[&]() { UnwrapBlob(reinterpret_cast<const uint8_t *>(b.data()), b.size(), 1 << 26, "the test"); });
		};
		std::string bad = wrapped;
		bad[0] = 1;
		Check(unwrap(bad).find("first word is not 0") != std::string::npos, "a first word other than 0: refused");
		Check(unwrap(wrapped.substr(0, 10)).find("inside a frame header") != std::string::npos,
			  "cut inside a frame header: refused");
		Check(unwrap(wrapped.substr(0, wrapped.size() - 1)).find("left") != std::string::npos,
			  "a frame longer than the bytes left: refused");
		bad = wrapped;
		std::memset(&bad[4], 0, 4);
		Check(unwrap(bad).find("frame of 0 bytes") != std::string::npos, "a frame of 0 bytes: refused");
		bad = wrapped;
		const uint32_t big = CONTAINER_FRAME_MAX + 1;
		std::memcpy(&bad[4], &big, 4);
		Check(!unwrap(bad).empty(), "a frame past 65,536 bytes: refused");
		bad = wrapped;
		bad[20] ^= 0x5A;
		bad[40] ^= 0x5A;
		Check(!unwrap(bad).empty(), "corrupt MS-XCA bytes: refused, not read");
		std::string stored = std::string(4, '\0');
		const uint32_t n = 5;
		stored.append(reinterpret_cast<const char *>(&n), 4);
		stored.append(reinterpret_cast<const char *>(&n), 4);
		stored += "abcde";
		std::string got;
		const std::string error = ErrorOf(
			[&]() { got = UnwrapBlob(reinterpret_cast<const uint8_t *>(stored.data()), stored.size(), 1 << 26, "t"); });
		Check(error.empty() && got == "abcde", "a frame of compressed = uncompressed: taken as it is");
		Check(ErrorOf([&]() {
				  UnwrapBlob(reinterpret_cast<const uint8_t *>(wrapped.data()), wrapped.size(), 1000, "the test");
			  }).find("more than 1000 bytes") != std::string::npos,
			  "a total past the caller's bound: refused before it is decoded");
	}

	std::cout << "A wrapped blob read where it is wanted (spec 088 task 7: OpenUnwrapped)" << std::endl;
	{
		for (const char *name : {"cs_arch.1_c4_s0_e3.seg", "cs_arch.1_c4_d0.dict", "cs_str.1_c18_d0.dict"}) {
			const std::string wrapped = ReadFile(DIR + "blobs/" + name);
			const std::string raw = ReadFile(DIR + "blobs/" + name + ".raw");
			bool equal = true;
			const std::string error = ErrorOf([&]() {
				auto blob = OpenUnwrapped(std::unique_ptr<BlobBytes>(new SpanBlob(wrapped)), 1 << 26, name);
				equal = blob->Size() == raw.size();
				for (size_t step : {size_t(1), size_t(7), size_t(4096), size_t(70000)}) {
					const auto read = ReadInSteps(*blob, step);
					equal = equal && read.first == raw && read.second == raw;
				}
			});
			Check(error.empty() && equal,
				  std::string(name) + ": its " + std::to_string(raw.size()) +
					  " raw bytes, read 1, 7, 4096 and 70,000 at a time, forward and backward " + error);
		}
		// Three frames, each stored as it is: 65,536 bytes, 3, 65,536; reads across their edges.
		std::string content, stored(4, '\0');
		for (uint32_t size : {uint32_t(65536), uint32_t(3), uint32_t(65536)}) {
			std::string frame(size, '\0');
			for (uint32_t i = 0; i < size; i++) {
				frame[i] = static_cast<char>((content.size() + i) * 31 % 251);
			}
			stored.append(reinterpret_cast<const char *>(&size), 4);
			stored.append(reinterpret_cast<const char *>(&size), 4);
			stored += frame;
			content += frame;
		}
		bool equal = true;
		std::string error = ErrorOf([&]() {
			auto blob = OpenUnwrapped(std::unique_ptr<BlobBytes>(new SpanBlob(stored)), 1 << 26, "three frames");
			equal = blob->Size() == content.size();
			for (size_t step : {size_t(2), size_t(65535), size_t(65537), size_t(131075)}) {
				const auto read = ReadInSteps(*blob, step);
				equal = equal && read.first == content && read.second == content;
			}
		});
		Check(error.empty() && equal, "three frames stored as they are, read across their edges " + error);
		// Refused as UnwrapBlob refuses: at the open (the frames' sizes), or at the read of a frame that does not
		// decode.
		const std::string wrapped = ReadFile(DIR + "blobs/cs_arch.1_c4_s0_e3.seg");
		auto open = [](const std::string &b, uint64_t bound) {
			return ErrorOf([&]() {
				auto blob = OpenUnwrapped(std::unique_ptr<BlobBytes>(new SpanBlob(b)), bound, "the test");
				std::string all(static_cast<size_t>(blob->Size()), '\0');
				blob->Read(0, all.size(), reinterpret_cast<uint8_t *>(&all[0]));
			});
		};
		std::string bad = wrapped;
		bad[0] = 1;
		Check(open(bad, 1 << 26).find("first word is not 0") != std::string::npos,
			  "a first word other than 0: refused");
		Check(open(wrapped.substr(0, 10), 1 << 26).find("inside a frame header") != std::string::npos,
			  "cut inside a frame header: refused");
		Check(open(wrapped.substr(0, wrapped.size() - 1), 1 << 26).find("left") != std::string::npos,
			  "a frame longer than the bytes left: refused");
		bad = wrapped;
		std::memset(&bad[4], 0, 4);
		Check(open(bad, 1 << 26).find("frame of 0 bytes") != std::string::npos, "a frame of 0 bytes: refused");
		bad = wrapped;
		bad[20] ^= 0x5A;
		bad[40] ^= 0x5A;
		Check(!open(bad, 1 << 26).empty(), "corrupt MS-XCA bytes: refused at the read, not read");
		Check(open(wrapped, 1000).find("more than 1000 bytes") != std::string::npos,
			  "a total past the caller's bound: refused at the open");
	}

	std::cout << "A crafted blob's claims meet no allocation ahead of its bytes (the review of #750)" << std::endl;
	{
		// 100,000 frames of a byte, each claiming 64 KiB (6.5 GB): the open sums them and keeps no index; a frame is
		// indexed as a read reaches it. The first frame is stored as it is, so it reads.
		std::string stored(4, '\0');
		const uint32_t three = 3, claim = 65536, one = 1;
		stored.append(reinterpret_cast<const char *>(&three), 4);
		stored.append(reinterpret_cast<const char *>(&three), 4);
		stored += "abc";
		for (int i = 0; i < 100000; i++) {
			stored.append(reinterpret_cast<const char *>(&claim), 4);
			stored.append(reinterpret_cast<const char *>(&one), 4);
			stored.push_back('\x01');
		}
		uint64_t size = 0, held_open = 0, held_read = 0;
		std::string first(3, '\0'), error_last;
		const std::string error = ErrorOf([&]() {
			auto blob = OpenUnwrapped(std::unique_ptr<BlobBytes>(new SpanBlob(stored)), uint64_t(1) << 40, "claims");
			size = blob->Size();
			held_open = blob->HeldBytes() - stored.size();
			blob->Read(0, 3, reinterpret_cast<uint8_t *>(&first[0]));
			held_read = blob->HeldBytes() - stored.size();
			error_last = ErrorOf([&]() {
				uint8_t byte;
				blob->Read(blob->Size() - 1, 1, &byte);
			});
		});
		Check(error.empty() && size == 3 + uint64_t(100000) * 65536 && first == "abc",
			  "the claims summed at the open, the first frame read " + error);
		Check(held_open <= 3 * 65536 && held_read <= 3 * 65536 + 1024,
			  "no index of its frames held at the open nor at the first read (" + std::to_string(held_open) + ", " +
				  std::to_string(held_read) + " bytes past the stored)");
		Check(!error_last.empty(), "the last frame's byte does not decode: refused at its read " + error_last);

		// A segment head claiming 2^28 bookmarks (2 GiB) in a blob claiming 4 GiB that holds 1 MiB: read as its
		// bytes come, never asked for more at once than it already read and 64 KiB.
		std::string header(64, '\0');
		const uint32_t many = 1u << 28;
		std::memcpy(&header[20], &many, 4);
		for (bool vld : {false, true}) {
			ClaimingBlob blob(header, uint64_t(1) << 32, 1 << 20);
			const std::string head_error = ErrorOf([&]() { ReadSegmentHead(blob, vld); });
			Check(head_error.find("past its 1048576 bytes") != std::string::npos && blob.largest <= (1 << 20),
				  std::string(vld ? "encoding 5's" : "encodings 1-4's") + " head claiming 2 GiB: its reads at most " +
					  std::to_string(blob.largest) + " bytes " + head_error);
		}
		// An encoding-5 page claiming 1 GiB: its buffer grown as its bytes are read.
		ClaimingBlob pages_blob(std::string(), uint64_t(1) << 32, 1 << 20);
		BlobPages pages(pages_blob);
		const std::string page_error = ErrorOf([&]() { pages.Page(0, 0, 1u << 30); });
		Check(
			page_error.find("past its 1048576 bytes") != std::string::npos && pages_blob.largest <= (1 << 20),
			"a page claiming 1 GiB: its reads at most " + std::to_string(pages_blob.largest) + " bytes " + page_error);
	}

	std::cout << "The catalog against the server's views" << std::endl;
	auto headers = OpenBackupHeaders(context, std::vector<std::string>{DIR + "columnstore_full.bak"});
	auto pages = OpenBackupPages(context, *headers);
	Page boot;
	pages->store->ReadLive(1, 9, boot, "the test");
	const BootstrapTables bootstrap = ReadBootstrapTables(*pages->store, ReadBootPage(boot));
	const CatalogModel model = BuildCatalogModel(*pages->store, bootstrap);
	ColumnstoreMetadata metadata;
	std::string error = ErrorOf([&]() { metadata = ColumnstoreMetadata::Read(*pages->store, bootstrap, true); });
	Check(error.empty(), "syscsrowgroups, syscscolsegments, syscsdictionaries read " + error);

	// The reader's catalog of set `set`'s every clustered columnstore against the server's views of it, right after its
	// backup.
	auto against_server = [&](const std::string &set, const CatalogModel &model, const BootstrapTables &bootstrap,
							  const ColumnstoreMetadata &metadata, size_t expected,
							  std::map<std::string, ColumnstoreIndex> &indexes) {
		std::vector<std::string> rowgroups, segments, dictionaries;
		std::string unmapped_what;
		std::set<std::string> locators;	 // tables with a segment past their live columns: a B-tree's row locator
		std::string error;
		// Every clustered columnstore of the fixture (cs_*; the *_rows heaps beside cs_enc_* are rowstore).
		std::vector<std::string> names;
		for (const auto &t : model.tables) {
			if (t.schema_name == "dbo" && t.name.compare(0, 3, "cs_") == 0 &&
				t.name.find("_rows") == std::string::npos) {
				names.push_back(t.name);
			}
		}
		Check(names.size() == expected, set + ": " + std::to_string(names.size()) + " columnstore tables");
		for (const auto &name_string : names) {
			const char *name = name_string.c_str();
			const CatalogTable *t = model.FindTable("dbo", name);
			Check(t && t->shape == TableShape::Columnstore, std::string(name) + ": a columnstore in the model");
			if (!t) {
				continue;
			}
			ColumnstoreIndex index;
			error = ErrorOf([&]() { index = metadata.IndexOf(bootstrap, t->object_id, name); });
			Check(error.empty(), std::string(name) + ": its index " + error);
			for (const auto &p : index.partitions) {
				std::map<int32_t, std::string> column_of;
				for (const auto &c : ColumnsOf(bootstrap, t->object_id, p.columnstore)) {
					column_of[c.hbcolid] = c.name;
				}
				const std::string at = std::string(name) + "|" + std::to_string(p.partition_number) + "|";
				for (const auto &g : p.rowgroups) {
					rowgroups.push_back(at + std::to_string(g.id) + "|" + std::to_string(static_cast<int>(g.State())) +
										"|" + std::to_string(g.row_count));
				}
				for (const auto &s : p.segments) {
					auto c = column_of.find(s.hbcolid);
					if (c == column_of.end()) {
						// none: the server deletes a dropped column's segments; but the row locator a B-tree maps
						// to, a hidden column past the live ones
						if (!column_of.empty() && s.hbcolid > column_of.rbegin()->first) {
							locators.insert(name);
						} else {
							unmapped_what += " " + std::string(name) + ":segment:hbcolid " + std::to_string(s.hbcolid) +
											 ":encoding " + std::to_string(s.encoding);
						}
						continue;
					}
					char magnitude[32];
					std::snprintf(magnitude, sizeof(magnitude), "%.1f", s.magnitude);
					segments.push_back(at + c->second + "|" + std::to_string(s.rowgroup) + "|" +
									   std::to_string(static_cast<int32_t>(s.version)) + "|" +
									   std::to_string(s.encoding) + "|" + std::to_string(s.row_count) + "|" +
									   (s.has_nulls ? "1" : "0") + "|" + std::to_string(s.base_id) + "|" + magnitude +
									   "|" + std::to_string(s.primary_dictionary) + "|" +
									   std::to_string(s.secondary_dictionary) + "|" + std::to_string(s.min_data_id) +
									   "|" + std::to_string(s.max_data_id) + "|" + std::to_string(s.null_value) + "|" +
									   std::to_string(s.on_disk_size));
				}
				for (const auto &d : p.dictionaries) {
					auto c = column_of.find(d.hbcolid);
					if (c == column_of.end()) {
						unmapped_what += " " + std::string(name) + ":dictionary:hbcolid " + std::to_string(d.hbcolid);
						continue;
					}
					dictionaries.push_back(at + c->second + "|" + std::to_string(d.id) + "|" +
										   std::to_string(static_cast<int32_t>(d.version)) + "|" +
										   std::to_string(d.type) + "|" + std::to_string(d.last_id) + "|" +
										   std::to_string(d.entry_count) + "|" + std::to_string(d.on_disk_size));
				}
			}
			indexes[name] = index;
		}
		auto compare = [](const char *what, const std::vector<std::vector<std::string>> &golden,
						  std::vector<std::string> got) {
			std::vector<std::string> want;
			for (const auto &row : golden) {
				want.push_back(Join(row));
			}
			std::sort(want.begin(), want.end());
			std::sort(got.begin(), got.end());
			size_t first = 0;
			while (first < want.size() && first < got.size() && want[first] == got[first]) {
				first++;
			}
			Check(!want.empty() && want == got,
				  std::string(what) + ": " + std::to_string(got.size()) + " equal the server's " +
					  std::to_string(want.size()) +
					  (want == got ? std::string()
								   : " (first difference: want '" + (first < want.size() ? want[first] : "") +
										 "', got '" + (first < got.size() ? got[first] : "") + "')"));
		};
		compare((set + " rowgroups").c_str(), Golden(set + ".rowgroups.txt"), rowgroups);
		compare((set + " segments").c_str(), Golden(set + ".segments.txt"), segments);
		compare((set + " dictionaries").c_str(), Golden(set + ".dictionaries.txt"), dictionaries);
		// A CCI beside B-tree indexes (cs_pk) holds a hidden column, the row locator they map to: the server lists its
		// segments under column_id 65535, no column of sys.columns (measured on 2022), so its goldens have none; the
		// scan never projects it. Anything else of no live column is a fault (a dropped column's segments are deleted).
		const std::set<std::string> with_btree =
			set == "columnstore_more_full" ? std::set<std::string>({"cs_pk"}) : std::set<std::string>();
		Check(unmapped_what.empty() && locators == with_btree,
			  set + ": no segment or dictionary of a column that is not live, but a B-tree's row locator (" +
				  std::to_string(locators.size()) + " tables)" + unmapped_what);
	};
	std::map<std::string, ColumnstoreIndex> indexes;
	against_server("columnstore_full", model, bootstrap, metadata, 9, indexes);
	{
		// Spec 088 task 8: columns added after compression (their segments in the old rowgroup), a CCI beside B-tree
		// indexes, incompressible (max) values past 64 KB in their dictionaries.
		auto more_headers = OpenBackupHeaders(context, std::vector<std::string>{DIR + "columnstore_more_full.bak"});
		auto more_pages = OpenBackupPages(context, *more_headers);
		Page more_boot;
		more_pages->store->ReadLive(1, 9, more_boot, "the test");
		const BootstrapTables more_bootstrap = ReadBootstrapTables(*more_pages->store, ReadBootPage(more_boot));
		const CatalogModel more_model = BuildCatalogModel(*more_pages->store, more_bootstrap);
		const ColumnstoreMetadata more_metadata = ColumnstoreMetadata::Read(*more_pages->store, more_bootstrap, true);
		std::map<std::string, ColumnstoreIndex> more_indexes;
		against_server("columnstore_more_full", more_model, more_bootstrap, more_metadata, 4, more_indexes);
	}

	std::cout << "Rowsets by role, the column mapping" << std::endl;
	{
		const ColumnstoreIndex &basic = indexes["cs_basic"];
		const ColumnstoreIndex &part = indexes["cs_part"];
		const ColumnstoreIndex &arch = indexes["cs_arch"];
		Check(basic.partitions.size() == 1 && basic.partitions[0].delete_bitmap != 0 &&
				  basic.partitions[0].delta_stores.size() == 2 && basic.partitions[0].lob_unit != 0 &&
				  basic.partitions[0].compression == 3,
			  "cs_basic: one partition, a delete bitmap, two delta stores (OPEN, TOMBSTONE), a LOB unit, COLUMNSTORE");
		Check(part.partitions.size() == 2 && part.partitions[0].partition_number == 1 &&
				  part.partitions[1].partition_number == 2 && part.partitions[0].delta_stores.size() == 1 &&
				  part.partitions[1].delta_stores.size() == 1 &&
				  part.partitions[0].columnstore != part.partitions[1].columnstore,
			  "cs_part: two partitions, each its own columnstore and delta store");
		Check(arch.partitions.size() == 1 && arch.partitions[0].compression == 4, "cs_arch: COLUMNSTORE_ARCHIVE");
		const auto columns = ColumnsOf(bootstrap, basic.object_id, basic.partitions[0].columnstore);
		bool gap = columns.size() == 13;
		for (const auto &c : columns) {
			gap = gap && c.name != "gone" && c.hbcolid == c.column_id + 1;
		}
		Check(gap, "cs_basic: 13 stored columns, the dropped one not, each hbcolid its column id + 1");
		const auto part1 = ColumnsOf(bootstrap, part.object_id, part.partitions[0].columnstore);
		const auto part2 = ColumnsOf(bootstrap, part.object_id, part.partitions[1].columnstore);
		bool same = part1.size() == 2 && part2.size() == 2;
		for (size_t i = 0; same && i < part1.size(); i++) {
			same = part1[i].hbcolid == part2[i].hbcolid && part1[i].name == part2[i].name;
		}
		Check(same, "cs_part: each partition's rowset maps the same two columns");
	}

	std::cout << "Every blob" << std::endl;
	{
		size_t blobs = 0, wrapped = 0, sized = 0, sized_ok = 0;
		std::string first_error;
		for (const auto &entry : indexes) {
			for (const auto &p : entry.second.partitions) {
				auto read = [&](const std::string &data_ptr, int64_t on_disk_size, uint32_t version,
								const std::string &what) {
					std::string content;
					const std::string e = ErrorOf([&]() {
						const std::string stored = ReadBlob(*pages->store, p.lob_unit, data_ptr, on_disk_size, what);
						content = (version & BLOB_WRAPPED)
									  ? UnwrapBlob(reinterpret_cast<const uint8_t *>(stored.data()), stored.size(),
												   1 << 26, what)
									  : stored;
					});
					if (!e.empty() && first_error.empty()) {
						first_error = e;
					}
					blobs++;
					wrapped += (version & BLOB_WRAPPED) ? 1 : 0;
					return content;
				};
				for (const auto &s : p.segments) {
					const std::string what =
						entry.first + " segment " + std::to_string(s.hbcolid) + "/" + std::to_string(s.rowgroup);
					const std::string content = read(s.data_ptr, s.on_disk_size, s.version, what);
					if (s.encoding >= 1 && s.encoding <= 4 && content.size() >= 48 && U32(content, 16) == 3) {
						const uint64_t b = U32(content, 20), r = U32(content, 28), u = U32(content, 36);
						sized++;
						sized_ok += 48 + 8 * (b + r + u) == content.size() ? 1 : 0;
					}
				}
				for (const auto &d : p.dictionaries) {
					read(d.data_ptr, d.on_disk_size, d.version,
						 entry.first + " dictionary " + std::to_string(d.hbcolid) + "/" + std::to_string(d.id));
				}
			}
		}
		// The server's own counts (the goldens): every segment and dictionary a blob, those of encodings 1-4 sized.
		const auto golden_segments = Golden("columnstore_full.segments.txt");
		size_t golden_sized = 0;
		for (const auto &row : golden_segments) {
			golden_sized += (row.size() > 5 && row[5] >= "1" && row[5] <= "4") ? 1 : 0;
		}
		const size_t golden_blobs = golden_segments.size() + Golden("columnstore_full.dictionaries.txt").size();
		Check(first_error.empty() && blobs == golden_blobs,
			  std::to_string(blobs) + " of the server's " + std::to_string(golden_blobs) +
				  " blobs read to their on_disk_size, " + std::to_string(wrapped) + " of them unwrapped " +
				  first_error);
		Check(sized == golden_sized && sized == sized_ok,
			  std::to_string(sized_ok) + " of " + std::to_string(sized) + " (the server's " +
				  std::to_string(golden_sized) + ") segments of encodings 1-4: 48 + 8(B + R + U) = their size");
	}

	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
