//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// codec/string_heap.hpp
//
// Spec 099 D2: a chunk's output string heap, asked for at its worst case (one pass over the values: the common case)
// and, when DuckDB's memory_limit refuses that -- the heap also rounds a block up to a power of two, so a 190 MB value
// of a code page asked for 1 GiB --, asked for again at what a second pass measures the output needs. Measured first
// where a low limit closes the chunk (ColumnStaging::measure_output): a worst case that just fits leaves the operators
// above the scan nothing.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/types/string_type.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"

namespace duckdb {
namespace mssql {
namespace codec {

template <class MEASURE>
string_t EmptyStringWithin(Vector &out, idx_t bound, bool measure_first, MEASURE measure) {
	if (measure_first) {
		return StringVector::EmptyString(out, MinValue<idx_t>(bound, measure()));
	}
	try {
		return StringVector::EmptyString(out, bound);
	} catch (OutOfMemoryException &) {
		const idx_t needed = measure();
		if (needed >= bound) {
			throw;
		}
		return StringVector::EmptyString(out, needed);
	}
}

//! A bound on the UTF-8 that `units` UTF-16 code units convert to, tight where Utf8UpperBound (3 a unit) is not: 1
//! byte a unit below U+0080, 2 below U+0800, 3 above -- a surrogate pair's 4 bytes within its two units' 6, an unpaired
//! surrogate's U+FFFD (3 bytes) within its 3.
inline idx_t TightUtf8Bound(const char16_t *src, idx_t units) {
	idx_t bytes = 0;
	for (idx_t i = 0; i < units; i++) {
		const char16_t u = src[i];
		bytes += u < 0x80 ? 1 : (u < 0x800 ? 2 : 3);
	}
	return bytes;
}

}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
