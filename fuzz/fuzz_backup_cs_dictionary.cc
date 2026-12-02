// Fuzz harness: a columnstore's string dictionary (spec 088 task 4, cs_dictionary), DuckDB-free: plain and Huffman
// pages, the length prefix, the canonical code. The input is the dictionary, unwrapped. Checked beyond "no crash":
// a dictionary the parser takes has its entries within the bytes it decoded (offsets ascending, the last its total,
// under the bound), decodes the same twice, and each entry parses as a (max) value or is refused with a
// FormatError; encoding 3's slots of ids around its entries are each an entry, the empty or the NULL slot, or a
// FormatError. A refusal is a FormatError. The input sits in a buffer of its own size, so ASan sees a read past it.
// Seeds: E5's dictionaries and the columnstore fixture's (fuzz/corpus/backup_cs_dictionary).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/columnstore/cs_dictionary.hpp"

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
	try {
		StringDictionary d(input.data(), input.size(), bound, "the input");
		Require(d.Bytes() <= bound);
		// Review of #705: entries do not overlap on their page, so they decode to at most a page's data -- a plain
		// one's bytes, a Huffman one's bits (UTF-16: two bytes a symbol of at least a bit): 16 times the input at most.
		Require(d.Bytes() <= 16 * static_cast<uint64_t>(input.size()));
		uint64_t total = 0;
		for (size_t k = 0; k < d.Size(); k++) {
			Require(d.Data(k) >= d.Data(0) && d.Length(k) <= d.Bytes());
			total += d.Length(k);
			try {
				const MaxEntry e = ParseMaxEntry(d.Data(k), d.Length(k), "an entry");
				Require(e.off_row ? (e.pointer.size() == 16 && d.Length(k) == 22)
								  : (e.size + 1 == d.Length(k) && e.data == d.Data(k) + 1));
			} catch (FormatError &) {
			}
		}
		Require(total == d.Bytes());
		StringDictionary again(input.data(), input.size(), bound, "the input");
		Require(again.Size() == d.Size() && again.Bytes() == d.Bytes() &&
				(d.Bytes() == 0 || std::memcmp(again.Data(0), d.Data(0), static_cast<size_t>(d.Bytes())) == 0));
		Segment segment;
		segment.encoding = 3;
		segment.has_nulls = true;
		segment.null_value = 2;
		const int64_t last = static_cast<int64_t>(d.Size()) + 3;
		StringSlots slots(segment, &d, last, &d, "slots");
		for (int64_t id : {int64_t(0), int64_t(2), int64_t(3), int64_t(4), last, last + 1, last + 4, 2 * last + 1,
						   int64_t(-1), INT64_MIN, INT64_MAX}) {
			uint32_t slot = 0;
			try {
				slots.Slots(&id, 1, &slot);
				Require(slot < slots.DictionarySize() || slot == slots.EmptySlot() || slot == slots.NullSlot());
			} catch (FormatError &) {
			}
		}
	} catch (FormatError &) {
	}
	return 0;
}
