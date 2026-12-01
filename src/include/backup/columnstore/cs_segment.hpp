//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_segment.hpp
//
// Spec 088 task 2: a columnstore segment of encodings 1-4 (lob type 3, E5§3) read into its rows' data ids. The
// layout, unwrapped (cs_container):
//   +0  u32 1, u32 1, u32 0, u32 w3   not read (w3 varies by version and segment, E5b: no check, D5)
//   +16 u32 3                         lob type
//   +20 u32 B   bookmarks             +24 u32 D   bookmark distance (seek aids, not needed to decode)
//   +28 u32 R   the RLE array's size in 8-byte units
//   +32 u16 8,  u16 W   bit-pack width          +36 u32 U   bit-pack 64-bit words
//   +40 i64 M   MinId
//   +48 B x 8 bookmarks, R x 8 the RLE array, U x 8 the bit-pack array; 48 + 8(B + R + U) = the size.
// The RLE array, in row order: narrow entries (encodings 1-3) (u32 value, u32 count), bit 31 of the value set = a
// bit-packed run of `count` values from bit-pack index ~value, else `count` rows of data id `value`; wide entries
// (encoding 4, 64-bit ids) (u64 value, u32 count, u32 flag), flag 1 = a bit-packed run at ~value, 0 a repeated
// run (no other flag seen in E5's 123 segments: refused). A zero count carries nothing (the array ends in such an
// entry). Bit-packed runs consume the array contiguously from index 0.
// Bit-pack: floor(64 / W) values per little-endian u64, least significant first, never straddling a word, W one of
// 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 16, 21, 32, 64 (E5: all 15 seen); a data id is M + the value (int64 wrap).
//
// Invariant 1 (spec 088 § Design) is checked at the parse: the size, and the runs covering exactly the
// segment's row_count. A segment that fails it, or holds another lob type or width, is a FormatError naming it --
// its column's NULLs in its rowgroup for the scan (D5), never a wrong value. The ids are unpacked a run at a time
// by a kernel per width over whole words (D2).
//
// Read a chunk at a time: the reader holds the head (header, bookmarks, RLE array: 48 + 8(B + R) bytes) and asks a
// WordSource for the bit-pack words each chunk's runs use -- bit-packed runs consume the array in row order, so a
// chunk of n rows needs at most ceil(n / floor(64 / W)) + 1 words (16 KB for 2048 rows at W 64), never the
// whole array. The
// scan's source reads them from the segment's LOB pages (task 7), as DuckDB's Parquet reader decodes a column chunk
// page by page; a segment held whole is read in place (SpanWords). DuckDB-free (085 D15).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

//! A segment's header, from its first 48 bytes.
static constexpr size_t SEGMENT_HEADER_SIZE = 48;
static constexpr uint32_t SEGMENT_LOB_TYPE = 3;

//! One of the 15 bit-pack widths a segment holds.
bool KnownBitWidth(uint32_t width);

//! Where a segment's bit-pack words come from.
class WordSource {
public:
	virtual ~WordSource() = default;
	//! Words [first, first + count) of the bit-pack array, at a pointer valid until the next call. The reader asks
	//! only for words its runs use, which the parse checked are within the array's U.
	virtual const uint8_t *Words(uint64_t first, uint64_t count) = 0;
};

//! The words of a segment held in memory whole, in place.
class SpanWords : public WordSource {
public:
	explicit SpanWords(const uint8_t *words) : words_(words) {}
	const uint8_t *Words(uint64_t first, uint64_t count) override {
		(void)count;
		return words_ + 8 * first;
	}

private:
	const uint8_t *words_;
};

//! A run of a segment's RLE array.
struct SegmentRun {
	uint64_t rows = 0;
	bool packed = false;
	int64_t value = 0;		 // a repeated run's data id
	uint64_t packed_at = 0;	 // a bit-packed run's first index in the bit-pack array
};

//! A segment of encodings 1-4, parsed and checked, read in row order.
class SegmentReader {
public:
	//! The head's bytes, 48 + 8(B + R), from the segment's first `size` bytes; 0 when fewer than 48.
	static uint64_t HeadBytes(const uint8_t *data, size_t size);

	//! Parses the head of a segment of `segment_size` bytes (unwrapped): `head`, at least HeadBytes of it, not kept;
	//! `wide` for encoding 4; its words from `words`, which must outlive the reader. A FormatError naming `what` for
	//! a head shorter than its header says, another lob type, a size other than 48 + 8(B + R + U), a wide array of an
	//! odd unit count or an entry flagged other than 0 / 1, an unknown width (or 0 under a bit-packed run), runs that
	//! do not cover exactly `row_count` rows, or a bit-packed run out of order or past the array's U x floor(64 / W)
	//! values.
	SegmentReader(const uint8_t *head, size_t head_size, uint64_t segment_size, bool wide, uint64_t row_count,
				  WordSource &words, const std::string &what);
	//! A segment held whole: the `size` bytes at `data`, which must outlive the reader; its words read in place.
	SegmentReader(const uint8_t *data, size_t size, bool wide, uint64_t row_count, const std::string &what);

	uint32_t Width() const {
		return width_;
	}
	int64_t MinId() const {
		return min_id_;
	}
	const std::vector<SegmentRun> &Runs() const {
		return runs_;
	}
	//! Rows read so far, and the segment's.
	uint64_t Position() const {
		return position_;
	}
	uint64_t RowCount() const {
		return row_count_;
	}

	//! The data ids of the next `n` rows into `out`; `n` is at most RowCount() - Position().
	void Next(int64_t *out, size_t n);

private:
	typedef void (*Unpack)(const uint8_t *words, uint64_t index, size_t count, int64_t min_id, int64_t *out);

	void Parse(const uint8_t *head, size_t head_size, uint64_t segment_size, bool wide, const std::string &what);

	std::unique_ptr<SpanWords> own_words_;	// a segment held whole
	WordSource *words_ = nullptr;
	uint32_t width_ = 0;
	uint64_t per_ = 0;	// values a word: floor(64 / W)
	int64_t min_id_ = 0;
	uint64_t row_count_ = 0;
	std::vector<SegmentRun> runs_;
	Unpack unpack_ = nullptr;
	// The cursor: the run, and the rows of it already read.
	size_t run_ = 0;
	uint64_t in_run_ = 0;
	uint64_t position_ = 0;
};

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
