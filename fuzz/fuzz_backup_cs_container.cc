// Fuzz harness: a columnstore blob's container (spec 088, cs_container's UnwrapBlob; the review of #705's B4),
// DuckDB-free: its first word (0), then each frame's uncompressed and compressed sizes and its MS-XCA (XPRESS Huffman)
// stream, or its bytes as they are when the two sizes are equal. The input is the blob as stored. Checked beyond "no
// crash": an unwrapped blob is no larger than the bound it was given, nor than its frames can make (each at most
// CONTAINER_FRAME_MAX), and the same twice; under a smaller bound it is refused, never cut. A refusal is a FormatError.
// Spec 088 task 7: the same blob read on demand (OpenUnwrapped over the input held as a blob) is refused exactly where
// UnwrapBlob refuses it -- at the open, or at the read of the frame that does not decode -- and otherwise gives its
// bytes read in pieces of sizes the input's last bytes pick, forward and then backward.
// The review of #750: a segment's head read through a blob (ReadSegmentHead, as encodings 1-4 and 5 read it) from the
// input held as a blob, and from its content read on demand, is a prefix of the bytes no longer than they are -- never
// a read past them (SpanBlob traps). The input sits in a buffer of its own size, so ASan sees a read past it. Seeds:
// the columnstore fixture's wrapped blobs (fuzz/corpus/backup_cs_container).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/columnstore/cs_container.hpp"

using namespace duckdb::mssql::backup;
using namespace duckdb::mssql::backup::columnstore;

namespace {

class SpanBlob : public BlobBytes {
public:
	explicit SpanBlob(const std::vector<uint8_t> &bytes) : bytes_(bytes) {}
	uint64_t Size() const override {
		return bytes_.size();
	}
	void Read(uint64_t offset, size_t size, uint8_t *out) override {
		if (offset > bytes_.size() || size > bytes_.size() - offset) {
			__builtin_trap();  // OpenUnwrapped reads only within what it indexed
		}
		if (size > 0) {
			std::memcpy(out, bytes_.data() + offset, size);
		}
	}
	uint64_t HeldBytes() const override {
		return 0;
	}
	void Use(const BlobPageFetch &fetch) override {
		(void)fetch;
	}
	void Prefetch() override {}

private:
	const std::vector<uint8_t> &bytes_;
};

//! The input read on demand: its content, or empty with `refused` when OpenUnwrapped or a read refuses it.
std::string ReadOnDemand(const std::vector<uint8_t> &input, uint64_t bound, bool &refused) {
	refused = false;
	std::string out;
	try {
		auto blob = OpenUnwrapped(std::unique_ptr<BlobBytes>(new SpanBlob(input)), bound, "the input");
		const size_t n = static_cast<size_t>(blob->Size());
		out.assign(n, '\0');
		const size_t step = 1 + (input.empty() ? 0 : (input.back() * 257u + input[input.size() / 2]) % 70000u);
		for (size_t at = 0; at < n; at += step) {
			blob->Read(at, std::min(step, n - at), reinterpret_cast<uint8_t *>(&out[at]));
		}
		std::string back(n, '\0');
		for (size_t end = n; end > 0;) {
			const size_t at = end > step ? end - step : 0;
			blob->Read(at, end - at, reinterpret_cast<uint8_t *>(&back[at]));
			end = at;
		}
		if (back != out) {
			__builtin_trap();
		}
	} catch (FormatError &) {
		refused = true;
		out.clear();
	}
	return out;
}

}  // namespace

static void Require(bool ok) {
	if (!ok) {
		__builtin_trap();
	}
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	const std::vector<uint8_t> input(data, data + size);
	const uint64_t bound = uint64_t(1) << 24;
	std::string whole;
	bool on_demand_refused = false;
	const std::string on_demand = ReadOnDemand(input, bound, on_demand_refused);
	try {
		whole = UnwrapBlob(input.data(), input.size(), bound, "the input");
	} catch (FormatError &) {
		Require(on_demand_refused);
		return 0;
	}
	Require(!on_demand_refused && on_demand == whole);
	for (bool vld : {false, true}) {
		SpanBlob stored(input);
		const std::vector<uint8_t> head = ReadSegmentHead(stored, vld);
		Require(head.size() <= input.size() && std::equal(head.begin(), head.end(), input.begin()));
		auto content = OpenUnwrapped(std::unique_ptr<BlobBytes>(new SpanBlob(input)), bound, "the input");
		const std::vector<uint8_t> content_head = ReadSegmentHead(*content, vld);
		Require(content_head.size() <= whole.size() &&
				(content_head.empty() || std::memcmp(content_head.data(), whole.data(), content_head.size()) == 0));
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
