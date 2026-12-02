// Fuzz harness: a columnstore blob's container (spec 088, cs_container's UnwrapBlob; the review of #705's B4),
// DuckDB-free: its first word (0), then each frame's uncompressed and compressed sizes and its MS-XCA (XPRESS Huffman)
// stream, or its bytes as they are when the two sizes are equal. The input is the blob as stored. Checked beyond "no
// crash": an unwrapped blob is no larger than the bound it was given, nor than its frames can make (each at most
// CONTAINER_FRAME_MAX), and the same twice; under a smaller bound it is refused, never cut. A refusal is a FormatError.
// The input sits in a buffer of its own size, so ASan sees a read past it. Seeds: the columnstore fixture's wrapped
// blobs (fuzz/corpus/backup_cs_container).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/columnstore/cs_container.hpp"

using namespace duckdb::mssql::backup;
using namespace duckdb::mssql::backup::columnstore;

static void Require(bool ok) {
	if (!ok) {
		__builtin_trap();
	}
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	const std::vector<uint8_t> input(data, data + size);
	const uint64_t bound = uint64_t(1) << 24;
	std::string whole;
	try {
		whole = UnwrapBlob(input.data(), input.size(), bound, "the input");
	} catch (FormatError &) {
		return 0;
	}
	Require(whole.size() <= bound);
	// Each frame is at least its 8-byte entry in the table and outputs at most CONTAINER_FRAME_MAX.
	Require(whole.size() <= (static_cast<uint64_t>(input.size()) / 8 + 1) * CONTAINER_FRAME_MAX);
	Require(UnwrapBlob(input.data(), input.size(), bound, "the input") == whole);
	if (!whole.empty()) {
		bool refused = false;
		try {
			UnwrapBlob(input.data(), input.size(), whole.size() - 1, "the input");
		} catch (FormatError &) {
			refused = true;
		}
		Require(refused);
	}
	return 0;
}
