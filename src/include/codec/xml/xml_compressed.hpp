//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// codec/xml/xml_compressed.hpp
//
// An xml value of a table with XML_COMPRESSION = ON (SQL Server 2022 on; sysrowsets.status 0x4000000), as stored: a
// value that gains by it is a wrapper over its MS-BINXML, any other is the MS-BINXML as it is (measured on 2022 and
// 2025, in row and off row, over no compression, ROW and PAGE). Little-endian:
//
//   E8 E8, u16 1, u32 the bytes after this 12-byte header, u32 the MS-BINXML's size;
//   a frame each 8,040 bytes of it: u32 stored size, u32 its size, u32 where it lies from the value's first byte;
//   the frames, one after another, each MS-XCA LZ77 + Huffman (085's XpressHuffmanDecode).
//
// A value any frame of which does not compress is stored unwrapped, whole (measured on 2025), so no frame is met stored
// as it is.
//
// DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace codec {
namespace xml {

//! Whether the value is wrapped: MS-BINXML begins with DF FF.
inline bool IsCompressedXml(const uint8_t *data, size_t size) {
	return size >= 2 && data[0] == 0xE8 && data[1] == 0xE8;
}

//! The bytes a wrapped value says it holds uncompressed (its header's, unchecked), else `size`: what rendering it
//! takes.
inline size_t UncompressedXmlSize(const uint8_t *data, size_t size) {
	return !IsCompressedXml(data, size) || size < 12
			   ? size
			   : static_cast<size_t>(data[8]) | static_cast<size_t>(data[9]) << 8 |
					 static_cast<size_t>(data[10]) << 16 | static_cast<size_t>(data[11]) << 24;
}

//! The MS-BINXML a wrapped value holds, into `out`; false with `why` for one that is not laid out as above.
bool UnwrapCompressedXml(const uint8_t *data, size_t size, std::vector<uint8_t> &out, std::string &why);

}  // namespace xml
}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
