#include "backup/columnstore/cs_dictionary.hpp"

#include "backup/backup_bytes.hpp"

#include <algorithm>
#include <memory>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

namespace {

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
		   static_cast<uint32_t>(p[3]) << 24;
}

constexpr size_t HANDLES_AT = 0x50;
constexpr size_t PLAIN_DATA_AT = 24;
constexpr size_t HUFFMAN_DATA_AT = 160;
constexpr int MAX_CODE_LENGTH = 15;

//! A string's byte count after its first byte `b0`: the second byte read by `next` only when b0 has bit 7.
template <class NEXT>
uint32_t LengthPrefix(uint8_t b0, NEXT next) {
	if (b0 < 0x80) {
		return b0;
	}
	const uint8_t b1 = next();
	return (b0 & 0x7Fu) | (b1 & 0x80u) | (static_cast<uint32_t>(b1 & 0x7Fu) << 8);
}

//! A page's canonical Huffman code over byte values: codes assigned in (length, byte value) order. Decoded by
//! length -- the first code and count of each length, the symbols in code order -- with no table of 2^max entries:
//! O(256) to build, so a dictionary of many pages costs what its bytes do.
class Huffman {
public:
	Huffman(const uint8_t *lengths, const std::string &what) {
		uint8_t length[256];
		for (int i = 0; i < 128; i++) {
			length[2 * i] = lengths[i] & 0x0F;
			length[2 * i + 1] = lengths[i] >> 4;
		}
		// The Kraft sum in units of 2^-15: a whole code sums to exactly 2^15. One symbol alone is a code too (as
		// deflate's: its one code of length 1); any other short sum leaves codes that decode to nothing.
		uint32_t kraft = 0;
		int symbols = 0;
		for (int s = 0; s < 256; s++) {
			if (length[s] != 0) {
				kraft += 1u << (MAX_CODE_LENGTH - length[s]);
				count_[length[s]]++;
				symbols++;
			}
		}
		if (kraft != (1u << MAX_CODE_LENGTH) && !(symbols == 1 && kraft == (1u << (MAX_CODE_LENGTH - 1)))) {
			throw FormatError("backup: " + what + "'s Huffman code lengths do not make a whole code");
		}
		int at = 0;
		for (int l = 1; l <= MAX_CODE_LENGTH; l++) {
			for (int s = 0; s < 256; s++) {
				if (length[s] == l) {
					symbol_[at++] = static_cast<uint8_t>(s);
				}
			}
		}
	}
	//! The symbol whose code begins the 15 bits `peek` (most significant first), and its length in `bits`; false
	//! for bits that begin no code (an incomplete one-symbol code's other half).
	bool Decode(uint32_t peek, uint8_t &symbol, int &bits) const {
		uint32_t code = 0, first = 0;
		int index = 0;
		for (int l = 1; l <= MAX_CODE_LENGTH; l++) {
			code |= (peek >> (MAX_CODE_LENGTH - l)) & 1;
			const uint32_t count = count_[l];
			if (code - first < count) {
				symbol = symbol_[index + static_cast<int>(code - first)];
				bits = l;
				return true;
			}
			index += static_cast<int>(count);
			first = (first + count) << 1;
			code <<= 1;
		}
		return false;
	}

private:
	uint16_t count_[MAX_CODE_LENGTH + 1] = {};
	uint8_t symbol_[256] = {};
};

//! A bit stream of 16-bit little-endian words, most significant bit first; past its end, zero bits.
class BitStream {
public:
	BitStream(const uint8_t *data, size_t bytes, uint64_t bits) : data_(data), bytes_(bytes), bits_(bits) {}
	//! The bits the page says it holds (at most its bytes'): a code read past them is refused.
	uint64_t Bits() const {
		return bits_;
	}
	//! The `n` (1 to 16) bits from bit `at`.
	uint32_t Peek(uint64_t at, int n) const {
		const uint64_t word = at / 16;
		const uint32_t window = Word(word) << 16 | Word(word + 1);
		return (window << (at % 16)) >> (32 - n);
	}

private:
	uint32_t Word(uint64_t w) const {
		const uint64_t at = 2 * w;
		const uint32_t lo = at < bytes_ ? data_[at] : 0;
		const uint32_t hi = at + 1 < bytes_ ? data_[at + 1] : 0;
		return lo | hi << 8;
	}
	const uint8_t *data_;
	size_t bytes_;
	uint64_t bits_;
};

}  // namespace

StringDictionary::StringDictionary(const uint8_t *data, size_t size, uint64_t max_bytes, const std::string &what) {
	auto refuse = [&](const std::string &why) { throw FormatError("backup: " + what + " (a dictionary): " + why); };
	if (size < HANDLES_AT) {
		refuse("shorter than its headers");
	}
	if (U32(data + 4) != 3) {
		refuse("lob type " + std::to_string(U32(data + 4)) + ", not 3 (a string dictionary)");
	}
	const uint64_t count = U32(data + 0x40), pages = U32(data + 0x4c);
	if (HANDLES_AT + 8 * count + 4 * pages > size) {
		refuse(std::to_string(count) + " handles and " + std::to_string(pages) + " pages past its " +
			   std::to_string(size) + " bytes");
	}
	// The pages, each checked within the dictionary.
	struct PageView {
		const uint8_t *at;
		uint32_t size;
	};
	std::vector<PageView> page(static_cast<size_t>(pages));
	uint64_t at = HANDLES_AT + 8 * count + 4 * pages;
	for (size_t p = 0; p < page.size(); p++) {
		const uint32_t page_size = U32(data + HANDLES_AT + 8 * count + 4 * p);
		if (page_size > size - at) {
			refuse("page " + std::to_string(p) + " of " + std::to_string(page_size) + " bytes past its end");
		}
		page[p] = {data + at, page_size};
		at += page_size;
	}
	// Each page's decoder, built at its first handle.
	std::vector<std::unique_ptr<Huffman>> huffman(page.size());
	std::vector<bool> counted(page.size(), false);
	// Where each page's last entry ended (a byte of a plain page, a bit of a Huffman one): an entry starts at or past
	// it (review of #705: handles naming one entry again made a 553 KB dictionary 2.1 GB of entries; the server's lie
	// one after another, every committed dictionary's), so the entries are no more than their pages' data decodes to.
	std::vector<uint64_t> page_end(page.size(), 0);
	offsets_.reserve(static_cast<size_t>(count) + 1);
	offsets_.push_back(0);
	for (uint64_t k = 0; k < count; k++) {
		const uint32_t offset = U32(data + HANDLES_AT + 8 * k), p = U32(data + HANDLES_AT + 8 * k + 4);
		const std::string entry = "entry " + std::to_string(k);
		if (p >= page.size()) {
			refuse(entry + " on page " + std::to_string(p) + " of " + std::to_string(page.size()));
		}
		const PageView &pv = page[p];
		if (pv.size < PLAIN_DATA_AT) {
			refuse("page " + std::to_string(p) + " shorter than its header");
		}
		if (offset < page_end[p]) {
			refuse(entry + " at " + std::to_string(offset) + " of page " + std::to_string(p) +
				   ", before the end of the entry before it there (" + std::to_string(page_end[p]) + ")");
		}
		const uint32_t kind = U32(pv.at);
		if (!counted[p] && (kind == 5 || kind == 6)) {
			counted[p] = true;
			const uint32_t blob_type = kind == 6 && pv.size >= HUFFMAN_DATA_AT ? U32(pv.at + 12) : 0;
			plain_pages += kind == 5 ? 1 : 0;
			huffman1_pages += blob_type == 1 ? 1 : 0;
			huffman2_pages += blob_type == 2 ? 1 : 0;
		}
		if (kind == 5) {
			const uint32_t data_size = U32(pv.at + 20);
			if (data_size > pv.size - PLAIN_DATA_AT) {
				refuse("page " + std::to_string(p) + "'s data past the page");
			}
			const uint8_t *strings = pv.at + PLAIN_DATA_AT;
			uint64_t pos = offset;
			auto next = [&]() -> uint8_t {
				if (pos >= data_size) {
					refuse(entry + "'s length past its page's data");
				}
				return strings[pos++];
			};
			const uint8_t b0 = next();
			const uint32_t length = LengthPrefix(b0, next);
			if (length > data_size - pos) {
				refuse(entry + " of " + std::to_string(length) + " bytes past its page's data");
			}
			if (bytes_.size() + length > max_bytes) {
				refuse("entries past " + std::to_string(max_bytes) + " bytes");
			}
			bytes_.insert(bytes_.end(), strings + pos, strings + pos + length);
			page_end[p] = pos + length;
		} else if (kind == 6) {
			if (pv.size < HUFFMAN_DATA_AT) {
				refuse("page " + std::to_string(p) + " shorter than its Huffman header");
			}
			const uint32_t blob_type = U32(pv.at + 12), bit_count = U32(pv.at + 16), data_size = U32(pv.at + 24);
			if (blob_type != 1 && blob_type != 2) {
				refuse("page " + std::to_string(p) + "'s Huffman blob type " + std::to_string(blob_type));
			}
			if (data_size > pv.size - HUFFMAN_DATA_AT || bit_count > 8 * static_cast<uint64_t>(data_size)) {
				refuse("page " + std::to_string(p) + "'s bit stream past the page");
			}
			if (!huffman[p]) {
				huffman[p].reset(new Huffman(pv.at + 29, what + " page " + std::to_string(p)));
			}
			const Huffman &code = *huffman[p];
			const BitStream bits(pv.at + HUFFMAN_DATA_AT, data_size, bit_count);
			uint64_t pos = offset;
			auto next = [&]() -> uint8_t {
				if (pos >= bits.Bits()) {
					refuse(entry + " past its page's bit stream");
				}
				uint8_t symbol = 0;
				int length = 0;
				if (!code.Decode(bits.Peek(pos, MAX_CODE_LENGTH), symbol, length)) {
					refuse(entry + ": bits that begin no code of its page");
				}
				pos += static_cast<uint64_t>(length);
				if (pos > bits.Bits()) {
					refuse(entry + " past its page's bit stream");
				}
				return symbol;
			};
			const uint8_t b0 = next();
			const uint32_t length = LengthPrefix(b0, next);
			if (blob_type == 1 && (length & 1) != 0) {
				refuse(entry + "'s UTF-16 length " + std::to_string(length) + " is odd");
			}
			// A coded symbol is at least a bit: a length past the bits left cannot be decoded.
			if (length / (blob_type == 1 ? 2 : 1) > bits.Bits() - pos) {
				refuse(entry + " of " + std::to_string(length) + " bytes past its page's bit stream");
			}
			if (bytes_.size() + length > max_bytes) {
				refuse("entries past " + std::to_string(max_bytes) + " bytes");
			}
			const size_t from = bytes_.size();
			bytes_.resize(from + length);
			uint8_t *out = bytes_.data() + from;
			if (blob_type == 2) {
				for (uint32_t i = 0; i < length; i++) {
					out[i] = next();
				}
			} else {
				const uint8_t high = pv.at[28];
				for (uint32_t i = 0; i < length; i += 2) {
					out[i] = next();
					out[i + 1] = high;
				}
			}
			page_end[p] = pos;
		} else {
			refuse("page " + std::to_string(p) + " of sub-lob type " + std::to_string(kind) + ", not 5 or 6");
		}
		offsets_.push_back(bytes_.size());
	}
}

MaxEntry ParseMaxEntry(const uint8_t *data, size_t size, const std::string &what) {
	MaxEntry e;
	if (size >= 1 && data[0] == 0x21) {
		e.data = data + 1;
		e.size = static_cast<uint32_t>(size - 1);
		e.length = e.size;
		return e;
	}
	if (size == 22 && data[0] == 0x11 && data[1] == 0x01) {
		e.off_row = true;
		e.length = U32(data + 2);
		e.pointer.assign(reinterpret_cast<const char *>(data + 6), 16);
		return e;
	}
	throw FormatError("backup: " + what + ": a (max) value of " + std::to_string(size) + " bytes, prefix " +
					  (size ? std::to_string(data[0]) : std::string("none")) +
					  ", neither 0x21 inline nor a 0x11 0x01 pointer");
}

StringSlots::StringSlots(const Segment &segment, const StringDictionary *primary, int64_t primary_last_id,
						 const StringDictionary *secondary, const std::string &what)
	: has_nulls_(segment.has_nulls),
	  null_value_(segment.null_value),
	  primary_(primary),
	  primary_last_id_(primary_last_id),
	  secondary_(secondary),
	  what_(what) {
	if (segment.encoding != 3) {
		throw FormatError("backup: " + what + ": encoding " + std::to_string(segment.encoding) + ", not 3");
	}
	if (!primary && !secondary) {
		throw FormatError("backup: " + what + ": encoding 3 with no dictionary");
	}
}

size_t StringSlots::DictionarySize() const {
	return (primary_ ? primary_->Size() : 0) + (secondary_ ? secondary_->Size() : 0);
}

void StringSlots::Slots(const int64_t *ids, size_t count, uint32_t *slots) const {
	const size_t primary = primary_ ? primary_->Size() : 0;
	for (size_t k = 0; k < count; k++) {
		const int64_t id = ids[k];
		if (has_nulls_ && id == null_value_) {
			slots[k] = NullSlot();
			continue;
		}
		if (id == 3) {
			slots[k] = EmptySlot();
			continue;
		}
		// Unsigned: an id below 4 wraps past every dictionary, a defined miss.
		if (primary_ && id <= primary_last_id_) {
			const uint64_t e = static_cast<uint64_t>(id) - 4;
			if (e < primary) {
				slots[k] = static_cast<uint32_t>(e);
				continue;
			}
		} else if (secondary_) {
			const uint64_t e = static_cast<uint64_t>(id) - static_cast<uint64_t>(primary_ ? primary_last_id_ : 0) - 4;
			if (e < secondary_->Size()) {
				slots[k] = static_cast<uint32_t>(primary + e);
				continue;
			}
		}
		throw FormatError("backup: " + what_ + ": data id " + std::to_string(id) + " is in none of its dictionaries");
	}
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
