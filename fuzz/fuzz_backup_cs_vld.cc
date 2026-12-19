// Fuzz harness: a columnstore segment of encoding 5 (spec 088 task 5, cs_vld), DuckDB-free. The input: byte 0's low
// 2 bits the column's form (0 none; 1, 2, 3 a decimal(19, 4), (28, 0), (38, 10), whose canonical pages are read into
// 9, 13, 17 bytes), bytes 1-4 the row count (little-endian), the rest the segment, unwrapped. Checked beyond "no
// crash", for a segment the reader takes: it reads its row count of values a chunk at a time (capped at 2^16 rows),
// and the same values again from its head alone through a source that copies just the page asked for (a read past it
// is ASan's). A refusal is a FormatError. Seeds: E5's segments and the fixture's (fuzz/corpus/backup_cs_vld).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/columnstore/cs_vld.hpp"

using namespace duckdb::mssql::backup;
using namespace duckdb::mssql::backup::columnstore;

static void Require(bool ok) {
	if (!ok) {
		__builtin_trap();
	}
}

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

//! Every value of `reader` (up to `cap` rows), a NULL as an empty marker.
static std::vector<std::string> ReadAll(VldReader &reader, uint64_t cap) {
	std::vector<std::string> out;
	const uint8_t *data[2048];
	uint32_t sizes[2048];
	bool nulls[2048];
	size_t chunk = 1;
	while (reader.Position() < cap) {
		const size_t n = static_cast<size_t>(std::min<uint64_t>(cap - reader.Position(), chunk));
		reader.Next(n, data, sizes, nulls);
		for (size_t k = 0; k < n; k++) {
			out.push_back(nulls[k] ? std::string("\xff\xfe NULL")
								   : std::string(reinterpret_cast<const char *>(data[k]), sizes[k]));
		}
		chunk = chunk * 5 % 2047 + 1;
	}
	return out;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 5) {
		return 0;
	}
	const RecordForm forms[] = {RecordForm(), RecordForm::Of(106, 19, 4), RecordForm::Of(106, 28, 0),
								RecordForm::Of(106, 38, 10)};
	const RecordForm form = forms[data[0] & 3];
	uint64_t rows = 0;
	for (int i = 3; i >= 0; i--) {
		rows = rows << 8 | data[1 + i];
	}
	const std::vector<uint8_t> segment(data + 5, data + size);
	const uint64_t cap = std::min<uint64_t>(rows, 1 << 16);
	try {
		VldReader whole(segment.data(), segment.size(), rows, form, "the input");
		const std::vector<std::string> a = ReadAll(whole, cap);
		Require(a.size() == cap && whole.Position() == cap);
		const uint64_t head_bytes = VldReader::HeadBytes(segment.data(), segment.size());
		const std::vector<uint8_t> head(segment.begin(), segment.begin() + static_cast<std::ptrdiff_t>(head_bytes));
		CopyingPages pages(segment.data());
		VldReader paged(head.data(), head.size(), segment.size(), rows, pages, form, "the input");
		Require(ReadAll(paged, cap) == a);
	} catch (FormatError &) {
	}
	return 0;
}
