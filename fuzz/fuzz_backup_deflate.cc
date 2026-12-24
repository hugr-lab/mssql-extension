// Fuzz harness: a QAT_DEFLATE block's decoder (spec 101 E9): gzip members end to end, over libdeflate itself.
//
// The first two bytes choose the declared output size (1 .. 65536, as a container block's `unit x 512` bounds it); the
// rest is the block's payload. The decoder must write exactly that many bytes or throw a FormatError, and give the same
// again: a sanitizer report (a write past the output, a read past the input), any other exception or a trap is a bug.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_deflate.hpp"

using namespace duckdb::mssql::backup;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 2) {
		return 0;
	}
	const size_t output = (static_cast<size_t>(data[0]) | (static_cast<size_t>(data[1]) << 8)) + 1;
	// A copy of its own size, so that a read past the payload is one past an allocation.
	const std::vector<uint8_t> input(data + 2, data + size);
	std::vector<uint8_t> out(output, 0x5A);
	try {
		GzipDecode(input.data(), input.size(), out.data(), out.size());
	} catch (FormatError &) {
		return 0;
	}
	// Every byte written: over another filling the same bytes come out.
	std::vector<uint8_t> again(output, 0xA5);
	GzipDecode(input.data(), input.size(), again.data(), again.size());
	if (out != again) {
		__builtin_trap();
	}
	return 0;
}
