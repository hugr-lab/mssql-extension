// Fuzz harness: the MS_XPRESS (LZ77 + Huffman, [MS-XCA] 2.2) block decoder (spec 085 task 5).
//
// The first two bytes choose the declared output size (1 .. 65536, as a container block's `unit ×
// 512` bounds it); the rest is the compressed payload. The decoder must write exactly that many
// bytes or throw a FormatError: a sanitizer report (a write past the output, a read past the input)
// or any other exception is a real bug. Spec 097 D8 (review of #702): where the whole decode succeeds, the
// prefix decoder (XpressHuffmanDecodePrefix) of 1, 40 and half the output gives the output's first bytes, and of
// the stream's first 1 KB (what a probe reads) the same 40 -- else the harness traps.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_xpress.hpp"

using namespace duckdb::mssql::backup;

static volatile size_t g_sink = 0;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 2) {
		return 0;
	}
	const size_t output = (static_cast<size_t>(data[0]) | (static_cast<size_t>(data[1]) << 8)) + 1;
	std::vector<uint8_t> out(output);
	try {
		XpressHuffmanDecode(data + 2, size - 2, out.data(), out.size());
		g_sink += out[output - 1];
	} catch (FormatError &) {
		return 0;
	}
	const size_t input = size - 2;
	for (size_t prefix : {size_t(1), size_t(40), output / 2}) {
		prefix = std::min(std::max<size_t>(prefix, 1), output);
		for (size_t given : {input, std::min<size_t>(input, 1024)}) {
			if (given < input && prefix > 40) {
				continue;  // 1 KB of stream is a probe's, for its 40 bytes
			}
			std::vector<uint8_t> head(prefix);
			try {
				XpressHuffmanDecodePrefix(data + 2, given, head.data(), prefix);
			} catch (FormatError &) {
				if (given == input) {
					__builtin_trap();  // the whole decode took this stream: its prefix must too
				}
				continue;  // a probe's 1 KB may hold too little: it decodes the block whole then
			}
			if (std::memcmp(head.data(), out.data(), prefix) != 0) {
				__builtin_trap();
			}
		}
	}
	return 0;
}
