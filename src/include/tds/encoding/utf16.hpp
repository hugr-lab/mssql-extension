//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// utf16.hpp
//
// UTF-8 <-> UTF-16LE conversion primitives, simdutf-backed (post spec 044).
//
// Spec 044 (Codec Layer Consolidation) folded the simdutf wrapper that
// spec 043 introduced as src/tds/encoding/simdutf_wrappers.{hpp,cpp} back
// into this header's pre-spec-043 path. Public function names are unchanged
// from the pre-spec-043 legacy converter API; the implementation behind them
// is now simdutf-backed.
//
// Invalid-input contract:
//   1. Pre-validate input via simdutf::validate_utf8 (encode direction) or
//      validate_utf16le (decode direction).
//   2. Valid input -> SIMD fast path via convert_valid_*.
//   3. Invalid input -> U+FFFD for each ill-formed sequence, everything
//      else kept (utf16.cpp; spec 055 D2 to decode, spec 103 D7 to encode).
//      UTF-16 is never more than twice the UTF-8 bytes, ill-formed included,
//      and every length function gives what the encoder then writes.
//   4. Never throws on invalid input.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace tds {
namespace encoding {

/// Encode a UTF-8 string to UTF-16LE bytes. Bitwise-identical to the
/// pre-spec-043 hand-rolled converter on valid UTF-8 input.
std::vector<uint8_t> Utf16LEEncode(const std::string &input);

/// Decode UTF-16LE bytes to a UTF-8 string.
/// `byte_length` is in bytes (not code units). Bitwise-identical to the
/// pre-spec-043 hand-rolled converter on valid UTF-16LE input.
std::string Utf16LEDecode(const uint8_t *data, size_t byte_length);

/// Convenience overload taking a byte vector.
std::string Utf16LEDecode(const std::vector<uint8_t> &data);

/// Number of bytes the input would occupy when encoded as UTF-16LE.
/// Equal to `Utf16LEEncode(input).size()` but avoids the allocation.
size_t Utf16LEByteLength(const std::string &input);

/// W3 (spec 054): sized single-validation variant. Returns the UTF-16LE
/// byte length AND reports the validation verdict in one call, so the
/// caller can follow up with Utf16LEEncodeValidDirect without re-validating
/// (one validate + one length + one convert per value total). On invalid
/// input `valid_utf8` is false and the returned length counts a U+FFFD for
/// each ill-formed sequence, as Utf16LEEncode / Utf16LEEncodeDirect write it.
size_t Utf16LEByteLengthView(const char *input, size_t input_len, bool &valid_utf8);

/// W3 (spec 054): convert KNOWN-VALID UTF-8 (as established by a prior
/// Utf16LEByteLengthView call on the same bytes) without re-validating.
/// `output` needs capacity for the length that call returned. Unlike
/// Utf16LEEncodeDirect, an unaligned `output` stays on the simdutf path
/// (converted via a thread-local scratch and memcpy'd) without validating
/// again. Returns bytes written.
size_t Utf16LEEncodeValidDirect(const char *input, size_t input_len, uint8_t *output);

/// R1 (spec 054): decode-side sized single-validation pair. Validates the
/// UTF-16LE input once and returns the UTF-8 byte length the conversion
/// will produce, or SIZE_MAX when the input is invalid (caller then uses
/// Utf16LEDecode, which replaces what is ill-formed). Unaligned
/// `data` is handled via an internal scratch copy.
size_t Utf8LengthFromUtf16LEView(const uint8_t *data, size_t byte_length);

/// R1 (spec 054): convert KNOWN-VALID UTF-16LE (per a prior
/// Utf8LengthFromUtf16LEView call on the same bytes) directly into `out`
/// — no re-validation, no intermediate std::string. `out` needs capacity
/// for the length that call returned. Returns bytes written.
size_t Utf16LEDecodeValidInto(const uint8_t *data, size_t byte_length, char *out);

/// Encode UTF-8 directly into a caller-owned output buffer. Returns the
/// number of UTF-16LE bytes written. `output` must have capacity for at
/// least `input_len * 2` bytes. An `output` that is not 2-byte aligned is
/// written through a scratch buffer, with the same bytes.
size_t Utf16LEEncodeDirect(const char *input, size_t input_len, uint8_t *output);

/// D4 debug counters (spec 054): number of conversions on THIS thread that
/// left the fast path: invalid UTF input, which takes a replacing fallback,
/// and an unaligned output of Utf16LEEncodeDirect, which goes through scratch. Thread-local so per-stream / per-writer
/// deltas can be attributed without atomics: snapshot before a chunk, subtract after — each FillChunk / WriteRows call
/// runs entirely on one thread. The sizing pass (Utf16LEByteLength) is deliberately NOT counted to avoid counting the
/// same value twice on the size-then-encode path.
uint64_t Utf16FallbackCount();

//===----------------------------------------------------------------------===//
// Test-only re-export of the private replacing converter (utf16.cpp), for the
// microbenchmark and the LOGIN7 unit test, which define MSSQL_BENCH_BUILD. The
// extension is built without it.
//===----------------------------------------------------------------------===//

#ifdef MSSQL_BENCH_BUILD

namespace testing {

std::vector<uint8_t> Utf16LEEncodeReplacing(const std::string &input);
size_t Utf16LEByteLengthReplacing(const std::string &input);
size_t Utf16LEEncodeDirectReplacing(const char *input, size_t input_len, uint8_t *output);

}  // namespace testing

#endif	// MSSQL_BENCH_BUILD

}  // namespace encoding
}  // namespace tds
}  // namespace duckdb
