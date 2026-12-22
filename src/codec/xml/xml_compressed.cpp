#include "codec/xml/xml_compressed.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_xpress.hpp"

#include <cstring>

namespace duckdb {
namespace mssql {
namespace codec {
namespace xml {

namespace {

constexpr size_t HEADER = 12;
constexpr size_t FRAME_ENTRY = 12;
constexpr uint32_t MAX_FRAME = 8040;
constexpr uint32_t MAX_VALUE = 0x7FFFFFFF;	// an xml value's most bytes

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
		   static_cast<uint32_t>(p[3]) << 24;
}

}  // namespace

bool UnwrapCompressedXml(const uint8_t *data, size_t size, std::vector<uint8_t> &out, std::string &why) {
	out.clear();
	if (size < HEADER + FRAME_ENTRY || !IsCompressedXml(data, size) || data[2] != 1 || data[3] != 0) {
		why = "a compressed xml value's header is not one this reader knows";
		return false;
	}
	const uint32_t total = U32(data + 8);
	if (U32(data + 4) != size - HEADER || total == 0 || total > MAX_VALUE) {
		why = "a compressed xml value of " + std::to_string(size) + " bytes whose header says " +
			  std::to_string(U32(data + 4)) + " and " + std::to_string(total) + " uncompressed";
		return false;
	}
	// The first frame lies past the last entry, so it says how many entries there are.
	const uint32_t first = U32(data + HEADER + 8);
	if (first <= HEADER || first > size || (first - HEADER) % FRAME_ENTRY != 0) {
		why = "a compressed xml value's first frame lies at " + std::to_string(first);
		return false;
	}
	// The frames one after another, whole, before any is decoded: none is read twice, so a value expands no more than
	// its bytes allow.
	uint64_t held = 0, end = first;
	for (size_t entry = HEADER; entry < first; entry += FRAME_ENTRY) {
		const uint32_t stored = U32(data + entry), length = U32(data + entry + 4), at = U32(data + entry + 8);
		held += length;
		if (stored == 0 || length == 0 || length > MAX_FRAME || at != end || stored > size - at || held > total) {
			why = "a compressed xml value has a frame of " + std::to_string(length) + " bytes from " +
				  std::to_string(stored) + " at " + std::to_string(at) + " of " + std::to_string(size);
			return false;
		}
		end += stored;
	}
	if (held != total) {
		why = "a compressed xml value's frames hold " + std::to_string(held) + " bytes, its header says " +
			  std::to_string(total);
		return false;
	}
	out.resize(total);
	uint8_t *to = out.data();
	for (size_t entry = HEADER; entry < first; entry += FRAME_ENTRY) {
		const uint32_t stored = U32(data + entry), length = U32(data + entry + 4), at = U32(data + entry + 8);
		if (stored == length) {
			std::memcpy(to, data + at, length);	 // taken as it is: not met, see the header
		} else {
			try {
				backup::XpressHuffmanDecode(data + at, stored, to, length);
			} catch (backup::FormatError &e) {
				why = std::string("a compressed xml value's frame does not decode: ") + e.what();
				return false;
			}
		}
		to += length;
	}
	return true;
}

}  // namespace xml
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
