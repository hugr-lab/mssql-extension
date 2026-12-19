// Fuzz harness: a columnstore segment of encodings 1-4 read into its data ids (spec 088 task 2, cs_segment),
// DuckDB-free. The input: byte 0's low bit says wide (encoding 4), bytes 1-4 the row count (little-endian), the
// rest the segment, unwrapped. Checked beyond "no crash", for a segment the reader takes: its runs are the RLE
// array's entries with a count, read again here from the bytes (value, count, packed and its index, the bit-packed
// ones contiguous from 0), summing to the row count; its ids (read in chunks, capped at 2^20 rows: one entry can
// claim 2^32) are the runs' -- a bit-packed run's by a value-at-a-time reading of the same words. A refusal is a
// FormatError. The segment sits in a buffer of its own size, so ASan sees a read past it. Seeds: E5's segments and
// the fixture's (fuzz/corpus/backup_cs_segment). And read again from its head alone, a chunk of 2048 at a time,
// its words through a source that copies just what a chunk asks for into a buffer of their size (a read past them
// is ASan's): the same ids.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/columnstore/cs_segment.hpp"

using namespace duckdb::mssql::backup;
using namespace duckdb::mssql::backup::columnstore;

static void Require(bool ok) {
	if (!ok) {
		__builtin_trap();
	}
}

class CopyingWords : public WordSource {
public:
	explicit CopyingWords(const uint8_t *words) : words_(words) {}
	const uint8_t *Words(uint64_t first, uint64_t count) override {
		window_.assign(words_ + 8 * first, words_ + 8 * (first + count));
		return window_.data();
	}

private:
	const uint8_t *words_;
	std::vector<uint8_t> window_;
};

static uint64_t Le(const uint8_t *p, int n) {
	uint64_t v = 0;
	for (int i = n - 1; i >= 0; i--) {
		v = v << 8 | p[i];
	}
	return v;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 5) {
		return 0;
	}
	const bool wide = (data[0] & 1) != 0;
	const uint64_t rows = Le(data + 1, 4);
	const std::vector<uint8_t> segment(data + 5, data + size);
	try {
		SegmentReader reader(segment.data(), segment.size(), wide, rows, "the input");
		Require(reader.RowCount() == rows && reader.Position() == 0);
		// The bit-pack array, as the header places it (the reader checked 48 + 8(B + R + U) = the size).
		const uint64_t bookmarks = Le(segment.data() + 20, 4), units = Le(segment.data() + 28, 4);
		const uint8_t *rle = segment.data() + SEGMENT_HEADER_SIZE + 8 * bookmarks;
		const uint8_t *words = rle + 8 * units;
		const uint32_t width = reader.Width();
		// The runs, read again from the bytes.
		const auto &runs = reader.Runs();
		size_t k = 0;
		uint64_t total = 0, packed_next = 0;
		for (uint64_t i = 0; i < (wide ? units / 2 : units); i++) {
			const uint64_t value = wide ? Le(rle + 16 * i, 8) : Le(rle + 8 * i, 4);
			const uint64_t count = wide ? Le(rle + 16 * i + 8, 4) : Le(rle + 8 * i + 4, 4);
			const bool packed = wide ? Le(rle + 16 * i + 12, 4) == 1 : (value >> 31) != 0;
			if (count == 0) {
				continue;
			}
			Require(k < runs.size() && runs[k].rows == count && runs[k].packed == packed);
			if (packed) {
				const uint64_t at = wide ? ~value : (~value & 0xFFFFFFFFull);
				Require(runs[k].packed_at == at && at == packed_next);
				packed_next += count;
			} else {
				Require(runs[k].value == static_cast<int64_t>(value));
			}
			total += count;
			k++;
		}
		Require(k == runs.size() && total == rows);
		const uint64_t cap = std::min<uint64_t>(rows, uint64_t(1) << 20);
		std::vector<int64_t> ids(static_cast<size_t>(cap));
		uint64_t at = 0;
		size_t chunk = 1;
		while (at < cap) {
			const size_t n = static_cast<size_t>(std::min<uint64_t>(cap - at, chunk));
			reader.Next(ids.data() + at, n);
			at += n;
			chunk = chunk * 3 % 4093 + 1;  // chunks of varying sizes
		}
		Require(reader.Position() == cap);
		uint64_t row = 0;
		for (const auto &run : reader.Runs()) {
			for (uint64_t k = 0; k < run.rows && row < cap; k++, row++) {
				int64_t want = run.value;
				if (run.packed) {
					const uint64_t per = 64 / width, index = run.packed_at + k;
					const uint64_t word = Le(words + 8 * (index / per), 8);
					const uint64_t mask = width == 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
					const uint64_t raw = (word >> ((index % per) * width % 64)) & mask;
					want = static_cast<int64_t>(static_cast<uint64_t>(reader.MinId()) + raw);
				}
				Require(ids[static_cast<size_t>(row)] == want);
			}
		}
		{
			const uint64_t head_bytes = SegmentReader::HeadBytes(segment.data(), segment.size());
			const std::vector<uint8_t> head(segment.begin(), segment.begin() + static_cast<std::ptrdiff_t>(head_bytes));
			CopyingWords source(segment.data() + head_bytes);
			SegmentReader chunked(head.data(), head.size(), segment.size(), wide, rows, source, "the input");
			std::vector<int64_t> again(static_cast<size_t>(cap));
			for (uint64_t at = 0; at < cap; at += 2048) {
				chunked.Next(again.data() + at, static_cast<size_t>(std::min<uint64_t>(2048, cap - at)));
			}
			Require(again == ids);
		}
	} catch (FormatError &) {
	}
	return 0;
}
