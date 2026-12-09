//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_vld.hpp
//
// Spec 088 task 5: a segment of encoding 5 ("string store by value", VLD, lob type 7; E5§3.6), read a chunk at a
// time into its rows' values. The layout, unwrapped, 2-byte aligned:
//   +0  u32 1, 1, 0, w3, 7 (lob type at +16), B (+20), D, R (+28)     w3 as a segment's (not read: D5)
//   +32 u16 8
//   +34 B x 8 bookmarks, then R RLE entries (u32 value, u32 count)
//       u32 8, u32 S (string count), u32 8192                         the VLD header
//       u32 1, u32 4, u32 P, P x u32 page sizes                       the page size array
//       the P pages back to back: u32 9, u8 compression, u8 0, u16 common size, u32 count, then the body --
//       compression (its low 4 bits) 0 the bytes as they are, 1 a u16 (uncompressed size - 1) and MS-XCA
//       LZ77+Huffman; bit 0x10 the values are canonical (below)
// An uncompressed page holds `count` values of `common` bytes each, or with common = 0xFFFF the values back to back
// and then `count` u16 start offsets in REVERSE order (the last u16 is value 0's); 0xFFFE a NULL; a value ends where
// the next non-NULL one starts, the last at the offsets. An RLE value: bits 31..30 the kind (2 the next `count`
// rows are the values from the addressed one on, across pages; 1 they are all the addressed one), bits 29..15 the
// value's index in its page, bits 14..0 the page.
//
// A value is the column's as a row stores it (E5§3.3: a string's bytes, decimal(p > 18)'s sign byte and magnitude,
// datetimeoffset(p > 2)'s time, date and offset, a uniqueidentifier's 16 bytes, a (max) one with its 0x21 / 0x11
// prefix -- MaxEntry), so RecordStager's columnar input stages it and the codec's kernels convert it (task 3's rule).
// A page whose compression byte has bit 0x10 holds canonical values instead (measured on 2022, a decimal(19) only:
// each twice the unscaled integer, 8 bytes two's complement -- -0.0001 as -2, 0.0003 as 6 --, and a column whose
// doubled values do not all fit 64 bits keeps its row bytes, as decimal(28) / (38) do): each is halved and put in the
// column's record form (RecordForm::Pack), so the output is one form. Such a page of another type, or an odd value,
// is a FormatError.
// The reader holds the head (through the page sizes) and at most four decoded pages (a run costs a page's decode at
// most, a repeated run one value's copy); a chunk's values are copied into its own arena. Every count, run and offset
// is bounded before it is used; a segment whose runs do not cover exactly its row count, or address past its values, is
// a FormatError (invariants 1, 3). DuckDB-free (085 D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/columnstore/cs_values.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

static constexpr uint32_t VLD_LOB_TYPE = 7;
//! The most a VLD page holds uncompressed (E5: up to 64 KB), so its u16 of size - 1 bounds it.
static constexpr uint32_t VLD_PAGE_MAX = 65536;

//! Where a VLD segment's pages come from: `size` stored bytes of page `p` from `offset` (the page's whole, or its
//! header alone while the head is parsed), at a pointer valid until the next call.
class VldPageSource {
public:
	virtual ~VldPageSource() = default;
	virtual const uint8_t *Page(uint32_t p, uint64_t offset, uint32_t size) = 0;
};

//! The pages of a segment held whole, in place (`offset` from the segment's start).
class SpanPages : public VldPageSource {
public:
	explicit SpanPages(const uint8_t *segment) : segment_(segment) {}
	const uint8_t *Page(uint32_t p, uint64_t offset, uint32_t size) override {
		(void)p;
		(void)size;
		return segment_ + offset;
	}

private:
	const uint8_t *segment_;
};

class VldReader {
public:
	//! The head's bytes -- through the page size array -- of a segment from its first `size` bytes; 0 when they do
	//! not reach it.
	static uint64_t HeadBytes(const uint8_t *data, size_t size);

	//! Parses the head of a segment of `segment_size` bytes (`head`, at least HeadBytes of it, not kept) whose pages
	//! come from `pages` (which must outlive the reader), and reads each page's header. A FormatError naming `what` for
	//! another lob type, pages that do not end at the segment's size, a page shorter than its header or of another
	//! sub-lob type, page counts not summing to S, an RLE entry of another kind or addressing past its page or the
	//! values, or runs not covering exactly `row_count` rows.
	//! `form`: the column's record form, for a page of canonical values (a FormatError when it has none).
	VldReader(const uint8_t *head, size_t head_size, uint64_t segment_size, uint64_t row_count, VldPageSource &pages,
			  const RecordForm &form, const std::string &what);
	//! A segment held whole: the `size` bytes at `data`, which must outlive the reader.
	VldReader(const uint8_t *data, size_t size, uint64_t row_count, const RecordForm &form, const std::string &what);

	//! The next `n` rows' values (`n` at most RowCount() - Position()): `data[k]` / `sizes[k]`, valid until the next
	//! call, `nulls[k]` for a NULL. A page that does not decode -- another compression, an MS-XCA stream that is not
	//! its size, values or offsets past its body, offsets out of order -- is a FormatError naming it.
	void Next(size_t n, const uint8_t **data, uint32_t *sizes, bool *nulls);

	uint64_t Position() const {
		return position_;
	}
	uint64_t RowCount() const {
		return row_count_;
	}
	//! What its decoded pages can hold at once, from its pages' headers (read by the parse): as many pages as it
	//! caches, each its largest body -- an uncompressed page's stored bytes, a compressed one's VLD_PAGE_MAX -- and its
	//! largest page's values' offsets and NULLs (a slot keeps the capacity of the largest it held).
	uint64_t DecodedBytesBound() const;
	//! What it holds at most: its runs, its pages' places and its decoded pages.
	uint64_t HeldBytesBound() const;
	//! Its largest page's stored bytes (a source reading pages where they lie holds one).
	uint64_t LargestStoredPage() const;
	//! Pages decoded so far, by kind (a page decoded again counts again).
	uint32_t compressed_pages = 0, fixed_pages = 0, variable_pages = 0, canonical_pages = 0;

private:
	struct Run {
		uint64_t rows;
		uint64_t first;	 // the value index (over all pages) it starts at
		bool repeat;	 // kind 1: every row the value `first`
	};
	struct PageInfo {
		uint64_t offset;  // from the segment's start
		uint32_t size;
		uint64_t first;	 // its first value's index
		uint32_t count;
		uint32_t body_bound;  // its body decoded, at most (its header's compression byte)
	};
	struct Decoded {
		uint32_t page = UINT32_MAX;
		std::vector<uint8_t> body;	// uncompressed
		std::vector<uint32_t> start, end;
		std::vector<bool> null;
		bool canonical = false;	 // its values canonical 8-byte integers, put in the record form as read
	};
	void Parse(const uint8_t *head, size_t head_size, uint64_t segment_size, const std::string &what);
	const Decoded &Load(uint32_t page);
	//! Value `value` into the arena for row `row` of the chunk: its NULL, size and place in `at`.
	void ReadValue(uint64_t value, size_t row, uint32_t *sizes, bool *nulls, std::vector<uint64_t> &at);
	uint32_t PageOf(uint64_t value) const;

	std::unique_ptr<SpanPages> own_pages_;
	VldPageSource *pages_ = nullptr;
	std::string what_;
	RecordForm form_;
	uint64_t row_count_ = 0;
	std::vector<Run> runs_;
	std::vector<PageInfo> page_;
	//! The pages decoded last: a value's page is decoded once while a chunk's runs stay among them.
	static constexpr int CACHED_PAGES = 4;
	Decoded cache_[CACHED_PAGES];
	int next_slot_ = 0;
	std::vector<uint8_t> arena_;
	//! The chunk's values read into the arena, by value index: the row whose place a later read of one shares.
	std::unordered_map<uint64_t, size_t> read_;
	// The cursor.
	size_t run_ = 0;
	uint64_t in_run_ = 0;
	uint64_t position_ = 0;
};

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
