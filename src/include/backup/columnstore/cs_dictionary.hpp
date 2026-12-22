//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_dictionary.hpp
//
// Spec 088 task 4: a columnstore's string dictionaries (sys.column_store_dictionaries.type 3; E5§3.5), unwrapped:
//   +0x00 u32 1, u32 3 (lob type), u32 0                 the dictionary header
//   +0x0c u32 4, u32 N - 1, u32 8192, u32 2, zeros        the string store header (not read: D5)
//   +0x38 u32 1, u32 8, u32 N                             the handle array header: N at +0x40
//   +0x44 u32 1, u32 4, u32 P                             the page size array header: P at +0x4c
//   +0x50 N handles (u32 offset, u32 page), P u32 page sizes, then the P pages back to back
// A page, sub-lob type 5 (plain): u32 5, u32 0, u32 count, u32 0, u32 0, u32 data size at +20, the strings from +24,
// a handle's offset a byte offset. Sub-lob type 6 (Huffman): u32 6, u32 0, u32 count, u32 blob type at +12 (1 or
// 2), u32 bit count, u32 decoder bit size, u32 data size at +24, u8 character set code at +28, 128 bytes of 4-bit
// code lengths of byte values 0..255 (low nibble first) at +29, 3 bytes, the bit stream from +160; a handle's offset
// a bit offset. The code is canonical (codes in (length, byte value) order, the Kraft sum exactly 1), its bits read
// from 16-bit little-endian words most significant first (MS-XCA's reader). Blob type 2 codes the strings byte by
// byte; blob type 1 is UTF-16 text whose characters share one high byte, the character set code: only the length
// prefix and each character's low byte are coded.
// Every string is [len][bytes]: len = b0 when b0 < 0x80, else (b0 & 0x7F) | (b1 & 0x80) | ((b1 & 0x7F) << 8).
//
// An entry is the value as the column stores it in a row -- a code page's bytes, UTF-8, UTF-16LE, a binary's, a
// uniqueidentifier's 16; char / nchar / binary padded to n -- so the reader's kernels convert it (task 3's rule).
// A (max) or json column's entry carries a prefix byte (MaxEntry): 0x21 the value inline, 0x11 a 22-byte pointer
// to an ordinary LOB tree in the index's LOB unit whose content is the blob container (cs_container's
// ReadOffRowEntry). Encoding 3's data ids (StringSlots): 2 NULL, 3 the empty string (in no dictionary), 4 ..
// primary.last_id the primary's entry id - 4, larger the secondary's id - primary.last_id - 4; with no primary, the
// secondary's id - 4. DuckDB-free (085 D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/columnstore/cs_catalog.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

//! A string dictionary, every entry decoded.
class StringDictionary {
public:
	//! The dictionary's `size` bytes at `data` (unwrapped). A FormatError naming `what` for another lob type, counts
	//! past the bytes, a handle of no page or past its page's data, a page of another sub-lob type or Huffman blob
	//! type, a Huffman code whose lengths do not make a whole code (Kraft sum not 1), a string running past its
	//! page's data (or bit stream), an odd blob type 1 length, or entries decoding to more than `max_bytes`.
	StringDictionary(const uint8_t *data, size_t size, uint64_t max_bytes, const std::string &what);

	size_t Size() const {
		return offsets_.size() - 1;
	}
	const uint8_t *Data(size_t k) const {
		return bytes_.data() + offsets_[k];
	}
	uint32_t Length(size_t k) const {
		return static_cast<uint32_t>(offsets_[k + 1] - offsets_[k]);
	}
	//! The entries' bytes in all.
	uint64_t Bytes() const {
		return bytes_.size();
	}
	//! Its pages by kind, of those its entries are on: plain, Huffman blob type 1, Huffman blob type 2.
	uint32_t plain_pages = 0, huffman1_pages = 0, huffman2_pages = 0;

private:
	std::vector<uint8_t> bytes_;	 // every entry, back to back
	std::vector<uint64_t> offsets_;	 // N + 1
};

//! A (max) / json value as a dictionary, encoding 5 or a delta store's row stores it: inline (0x21, `data` / `size` the
//! value), or off row (0x11: `length` the value's bytes, `pointer` the LOB tree's root as data_ptr's 16-byte form -- an
//! id, then the RID u32 page, u16 file, u16 slot).
struct MaxEntry {
	bool off_row = false;
	const uint8_t *data = nullptr;
	uint32_t size = 0;
	uint32_t length = 0;
	std::string pointer;
};
//! The value of the `size` bytes at `data`; a FormatError naming `what` for another prefix or a pointer not 22 bytes.
MaxEntry ParseMaxEntry(const uint8_t *data, size_t size, const std::string &what);

//! Encoding 3's data ids as slots of its dictionaries' entries: the primary's k at k, the secondary's k at the
//! primary's size + k, the empty string (id 3) at EmptySlot(), a NULL at NullSlot().
class StringSlots {
public:
	//! `primary` (its `primary_last_id`) and `secondary`, either null when the segment has none. A FormatError naming
	//! `what` for another encoding than 3 or no dictionary.
	StringSlots(const Segment &segment, const StringDictionary *primary, int64_t primary_last_id,
				const StringDictionary *secondary, const std::string &what);
	size_t DictionarySize() const;
	uint32_t EmptySlot() const {
		return static_cast<uint32_t>(DictionarySize());
	}
	uint32_t NullSlot() const {
		return static_cast<uint32_t>(DictionarySize() + 1);
	}
	//! Each of `count` data ids' slot; an id in no dictionary (and not 2 or 3) is a FormatError (invariant 3).
	void Slots(const int64_t *ids, size_t count, uint32_t *slots) const;

private:
	bool has_nulls_ = false;
	int64_t null_value_ = 0;
	const StringDictionary *primary_ = nullptr;
	int64_t primary_last_id_ = 0;
	const StringDictionary *secondary_ = nullptr;
	std::string what_;
};

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
