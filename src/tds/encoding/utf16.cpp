//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// utf16.cpp
//
// UTF-8 <-> UTF-16LE conversion primitives, simdutf-backed.
//
// Spec 044 (Codec Layer Consolidation) folded what spec 043 introduced as
// src/tds/encoding/simdutf_wrappers.{hpp,cpp} back into the original
// utf16.{hpp,cpp} file path. The public function names are unchanged from
// the pre-spec-043 legacy converter; only the implementation behind them
// is now simdutf-backed.
//
// Invalid-input contract:
//   1. Pre-validate via simdutf::validate_utf8 (encode direction) or
//      validate_utf16le (decode direction).
//   2. Valid input -> SIMD fast path via convert_valid_*.
//   3. Invalid input:
//      - DECODE (UTF-16LE -> UTF-8): standard U+FFFD substitution, one
//        replacement per ill-formed code unit, decoding resumes at the next
//        unit (DecodeUtf16LeReplacing). Spec 055 D2 replaced the hand-rolled
//        converter here: it consumed the unit *following* an unpaired high
//        surrogate before emitting its single replacement, and dropped a
//        trailing high surrogate entirely — silent data loss, not replacement.
//      - ENCODE (UTF-8 -> UTF-16LE): the same substitution, one U+FFFD per
//        ill-formed sequence (Utf16LE*Replacing, spec 103 D7). A sequence ends
//        at the first byte that cannot continue it, and that byte is read as
//        itself. The converter before it took the 1-3 bytes behind a lead byte
//        unchecked, so a `]` or a `'` among them was lost from the SQL text.
//   4. Never throws on invalid input.
//===----------------------------------------------------------------------===//

#include "tds/encoding/utf16.hpp"

#include <simdutf.h>

#include <cstring>

namespace duckdb {
namespace tds {
namespace encoding {

namespace {

constexpr uint32_t REPLACEMENT_CHARACTER = 0xFFFD;

// Read one character of UTF-8 that may be ill-formed at `in` (len > 0) into
// `cp`; returns the bytes it takes. An ill-formed sequence is one U+FFFD and as
// long as Unicode's "maximal subpart" (ch. 3, 3.9): the lead byte and the bytes
// that could continue it, by Table 3-7's range for each position. So an overlong
// form, a surrogate and a value past U+10FFFF end at their first impossible
// byte, and a byte that starts nothing is a sequence of its own.
inline size_t NextScalar(const uint8_t *in, size_t len, uint32_t &cp) {
	const uint8_t lead = in[0];
	if (lead < 0x80) {
		cp = lead;
		return 1;
	}
	size_t size;
	uint8_t low = 0x80;
	uint8_t high = 0xBF;
	if (lead >= 0xC2 && lead <= 0xDF) {
		size = 2;
		cp = lead & 0x1Fu;
	} else if (lead >= 0xE0 && lead <= 0xEF) {
		size = 3;
		cp = lead & 0x0Fu;
		low = lead == 0xE0 ? 0xA0 : low;
		high = lead == 0xED ? 0x9F : high;
	} else if (lead >= 0xF0 && lead <= 0xF4) {
		size = 4;
		cp = lead & 0x07u;
		low = lead == 0xF0 ? 0x90 : low;
		high = lead == 0xF4 ? 0x8F : high;
	} else {
		cp = REPLACEMENT_CHARACTER;
		return 1;
	}
	for (size_t n = 1; n < size; n++) {
		if (n == len || in[n] < low || in[n] > high) {
			cp = REPLACEMENT_CHARACTER;
			return n;
		}
		cp = (cp << 6) | (in[n] & 0x3Fu);
		low = 0x80;
		high = 0xBF;
	}
	return size;
}

// Bytes in a row with nothing replaced, after which WalkUtf8 gives the text back
// to simdutf.
constexpr size_t WELL_FORMED_RUN = 32;

// Walk UTF-8 that may be ill-formed: `on_valid(data, size)` for a well-formed
// run, `on_scalar(cp)` for a character read by itself, U+FFFD for each ill-formed
// sequence. The length and the encoding both come from this walk, so they cannot
// disagree. simdutf finds an ill-formed place, so a long text with one bad byte
// costs about what a valid one does; but it reads its block again to do so, so
// behind that place the text is read a character at a time, until
// WELL_FORMED_RUN: in a Latin-1 text every other byte may be such a place.
template <class ON_VALID, class ON_SCALAR>
void WalkUtf8(const char *input, size_t len, ON_VALID &&on_valid, ON_SCALAR &&on_scalar) {
	const uint8_t *in = reinterpret_cast<const uint8_t *>(input);
	const uint8_t *const end = in + len;
	while (in < end) {
		const size_t left = static_cast<size_t>(end - in);
		const simdutf::result r = simdutf::validate_utf8_with_errors(reinterpret_cast<const char *>(in), left);
		if (r.error == simdutf::error_code::SUCCESS) {
			on_valid(reinterpret_cast<const char *>(in), left);
			return;
		}
		// End the run where a character starts, whatever byte of the ill-formed sequence simdutf's
		// kernel names: on_valid's conversion trusts its run.
		size_t valid = r.count;
		while (valid > 0 && (in[valid] & 0xC0) == 0x80) {
			valid--;
		}
		if (valid > 0) {
			on_valid(reinterpret_cast<const char *>(in), valid);
			in += valid;
		}
		for (size_t run = 0; in < end && run < WELL_FORMED_RUN;) {
			uint32_t cp;
			const size_t size = NextScalar(in, static_cast<size_t>(end - in), cp);
			on_scalar(cp);
			in += size;
			run = cp == REPLACEMENT_CHARACTER ? 0 : run + size;
		}
	}
}

size_t Utf16LEByteLengthReplacing(const char *input, size_t input_len) {
	size_t units = 0;
	WalkUtf8(
		input, input_len, [&](const char *run, size_t size) { units += simdutf::utf16_length_from_utf8(run, size); },
		[&](uint32_t cp) { units += cp < 0x10000 ? 1 : 2; });
	return units * 2;
}

// Any alignment of `output`; at most input_len * 2 bytes, as for valid input.
size_t Utf16LEEncodeDirectReplacing(const char *input, size_t input_len, uint8_t *output) {
	uint8_t *out = output;
	const auto put = [&](uint32_t unit) {
		*out++ = static_cast<uint8_t>(unit);
		*out++ = static_cast<uint8_t>(unit >> 8);
	};
	WalkUtf8(
		input, input_len, [&](const char *run, size_t size) { out += Utf16LEEncodeValidDirect(run, size, out); },
		[&](uint32_t cp) {
			if (cp < 0x10000) {
				put(cp);
				return;
			}
			put(0xD800 + ((cp - 0x10000) >> 10));
			put(0xDC00 + ((cp - 0x10000) & 0x3FF));
		});
	return static_cast<size_t>(out - output);
}

std::vector<uint8_t> Utf16LEEncodeReplacing(const std::string &input) {
	std::vector<uint8_t> result(Utf16LEByteLengthReplacing(input.data(), input.size()));
	Utf16LEEncodeDirectReplacing(input.data(), input.size(), result.data());
	return result;
}

// Retention cap for the reusable per-thread scratch buffer, in char16_t
// units (64K units = 128 KB per thread). Inputs above the cap are serviced
// through the caller's local vector — freed at scope exit — so a single huge
// nvarchar(max) value cannot pin ~2x its size in every worker thread for the
// thread's remaining lifetime.
constexpr size_t MAX_RETAINED_SCRATCH_UNITS = 64 * 1024;

// Pick the scratch buffer for `units` char16_t: the grow-only per-thread
// buffer below the retention cap, else the caller's `local`. The returned
// buffer has size() >= units.
std::vector<char16_t> &ScratchFor(size_t units, std::vector<char16_t> &local) {
	static thread_local std::vector<char16_t> retained;
	std::vector<char16_t> &chosen = units <= MAX_RETAINED_SCRATCH_UNITS ? retained : local;
	if (chosen.size() < units) {
		chosen.resize(units);
	}
	return chosen;
}

// Return a 2-byte-aligned char16_t view of `data` (code_units > 0). Aligned
// input is returned directly; unaligned input is copied into a scratch
// buffer (thread-local under the retention cap, else `local`) first. The
// view is valid until the next ScratchFor/AlignedUtf16View call on this
// thread or until `local` is destroyed, whichever the copy landed in.
const char16_t *AlignedUtf16View(const uint8_t *data, size_t code_units, std::vector<char16_t> &local) {
	if ((reinterpret_cast<uintptr_t>(data) & 0x1u) == 0u) {
		return reinterpret_cast<const char16_t *>(data);
	}
	std::vector<char16_t> &scratch = ScratchFor(code_units, local);
	std::memcpy(scratch.data(), data, code_units * 2);
	return scratch.data();
}

// Decode UTF-16LE that is NOT valid UTF-16, using standard U+FFFD substitution.
//
// SQL Server NVARCHAR is UCS-2, so an unpaired surrogate is a legal value on the
// wire and must not fail a query. simdutf is strictly conformant and rejects it,
// hence this path.
//
// Semantics are WHATWG maximal-subpart: each ill-formed code unit becomes
// exactly one U+FFFD, and decoding resumes at the NEXT unit. That matters — the
// hand-rolled converter this replaces consumed the unit *after* an unpaired high
// surrogate before emitting its single replacement, so `D800 0041` lost the 'A'
// entirely, and a high surrogate in the final position produced no output at
// all. Both were silent data loss rather than replacement.
//
// simdutf has no lossy mode (checked through 6.1.1), so the loop converts each
// valid run in bulk and splices replacements between them. Bulk conversion of
// the runs is why this is also ~1.3x faster than the scalar converter it
// replaces (spec 055 D2).
std::string DecodeUtf16LeReplacing(const char16_t *src, size_t code_units) {
	static const char kReplacement[] = "\xEF\xBF\xBD";	// U+FFFD

	std::string result;
	// One replacement per unit is the worst case; 3 bytes/unit also covers every
	// well-formed BMP run, so a single reserve holds for both.
	result.reserve(code_units * 3);

	size_t pos = 0;
	while (pos < code_units) {
		// Locate the next ill-formed unit WITHOUT converting: the conversion
		// entry points all write through their output pointer, so they cannot be
		// used as a probe.
		const simdutf::result r = simdutf::validate_utf16le_with_errors(src + pos, code_units - pos);
		const bool ok = r.error == simdutf::error_code::SUCCESS;
		const size_t valid_units = ok ? code_units - pos : r.count;

		if (valid_units > 0) {
			const size_t out_bytes = simdutf::utf8_length_from_utf16le(src + pos, valid_units);
			const size_t base = result.size();
			result.resize(base + out_bytes);
			if (out_bytes > 0) {
				// The byte count is already known — utf8_length_from_utf16le just
				// computed it over the same run simdutf declared valid — so the
				// return is discarded. Assigned rather than (void)-cast because
				// GCC ignores a void cast on warn_unused_result.
				const size_t written = simdutf::convert_valid_utf16le_to_utf8(src + pos, valid_units, &result[base]);
				(void)written;
			}
		}
		if (ok) {
			return result;
		}
		result.append(kReplacement, 3);
		pos += valid_units + 1;	 // step over exactly the offending unit
	}
	return result;
}

}  // anonymous namespace

//===----------------------------------------------------------------------===//
// Public simdutf-backed UTF-16LE conversion primitives.
//===----------------------------------------------------------------------===//

// D4 (spec 054): per-thread count of fallback conversions — see the
// header comment on Utf16FallbackCount(). Incremented only on the fallback
// (already-slow) path; never read on the fast path.
static thread_local uint64_t utf16_fallback_count = 0;

uint64_t Utf16FallbackCount() {
	return utf16_fallback_count;
}

std::vector<uint8_t> Utf16LEEncode(const std::string &input) {
	if (input.empty()) {
		return {};
	}

	const char *src = input.data();
	const size_t src_len = input.size();

	if (!simdutf::validate_utf8(src, src_len)) {
		utf16_fallback_count++;
		return Utf16LEEncodeReplacing(input);
	}

	const size_t code_units = simdutf::utf16_length_from_utf8(src, src_len);
	std::vector<uint8_t> result(code_units * 2);
	if (code_units == 0) {
		return result;
	}

	char16_t *out = reinterpret_cast<char16_t *>(result.data());
	const size_t written = simdutf::convert_valid_utf8_to_utf16le(src, src_len, out);
	result.resize(written * 2);
	return result;
}

size_t Utf16LEEncodeDirect(const char *input, size_t input_len, uint8_t *output) {
	if (input_len == 0) {
		return 0;
	}

	if (!simdutf::validate_utf8(input, input_len)) {
		utf16_fallback_count++;
		return Utf16LEEncodeDirectReplacing(input, input_len, output);
	}

	// An odd address: through a scratch buffer.
	if ((reinterpret_cast<uintptr_t>(output) & 0x1u) != 0u) {
		return Utf16LEEncodeValidDirect(input, input_len, output);
	}

	char16_t *out = reinterpret_cast<char16_t *>(output);
	const size_t written = simdutf::convert_valid_utf8_to_utf16le(input, input_len, out);
	return written * 2;
}

size_t Utf16LEByteLength(const std::string &input) {
	if (input.empty()) {
		return 0;
	}

	if (!simdutf::validate_utf8(input.data(), input.size())) {
		return Utf16LEByteLengthReplacing(input.data(), input.size());
	}

	return simdutf::utf16_length_from_utf8(input.data(), input.size()) * 2;
}

size_t Utf16LEByteLengthView(const char *input, size_t input_len, bool &valid_utf8) {
	if (input_len == 0) {
		valid_utf8 = true;
		return 0;
	}
	valid_utf8 = simdutf::validate_utf8(input, input_len);
	if (!valid_utf8) {
		// NOT counted as a fallback here — the follow-up encode call counts
		// it once (see the Utf16FallbackCount contract in the header).
		return Utf16LEByteLengthReplacing(input, input_len);
	}
	return simdutf::utf16_length_from_utf8(input, input_len) * 2;
}

size_t Utf16LEEncodeValidDirect(const char *input, size_t input_len, uint8_t *output) {
	if (input_len == 0) {
		return 0;
	}
	if ((reinterpret_cast<uintptr_t>(output) & 0x1u) == 0u) {
		char16_t *out = reinterpret_cast<char16_t *>(output);
		return simdutf::convert_valid_utf8_to_utf16le(input, input_len, out) * 2;
	}
	// Unaligned destination (odd offset inside a packet buffer): convert via
	// a scratch buffer, then memcpy. Stays on the simdutf path — the old
	// Utf16LEEncodeDirect fell back to the scalar legacy converter here, which
	// silently serialized ~half of all BCP string values through the slow
	// path (buffer parity is arbitrary after variable-width tokens).
	std::vector<char16_t> local;
	std::vector<char16_t> &scratch = ScratchFor(input_len, local);
	const size_t units = simdutf::convert_valid_utf8_to_utf16le(input, input_len, scratch.data());
	std::memcpy(output, scratch.data(), units * 2);
	return units * 2;
}

std::string Utf16LEDecode(const uint8_t *data, size_t byte_length) {
	if (byte_length == 0) {
		return {};
	}

	const size_t code_units = byte_length / 2;
	std::vector<char16_t> local;
	const char16_t *src = AlignedUtf16View(data, code_units, local);
	if (!simdutf::validate_utf16le(src, code_units)) {
		utf16_fallback_count++;
		return DecodeUtf16LeReplacing(src, code_units);
	}

	const size_t out_bytes = simdutf::utf8_length_from_utf16le(src, code_units);
	std::string result(out_bytes, '\0');
	if (out_bytes == 0) {
		return result;
	}
	const size_t written = simdutf::convert_valid_utf16le_to_utf8(src, code_units, &result[0]);
	result.resize(written);
	return result;
}

std::string Utf16LEDecode(const std::vector<uint8_t> &data) {
	return Utf16LEDecode(data.data(), data.size());
}

size_t Utf8LengthFromUtf16LEView(const uint8_t *data, size_t byte_length) {
	if (byte_length == 0) {
		return 0;
	}
	const size_t code_units = byte_length / 2;
	// TDS wire payloads come out of vector<uint8_t> (malloc-aligned), so the
	// unaligned copy inside AlignedUtf16View is defensive only.
	std::vector<char16_t> local;
	const char16_t *src = AlignedUtf16View(data, code_units, local);
	if (!simdutf::validate_utf16le(src, code_units)) {
		// NOT counted as a fallback — the caller's legacy decode call
		// counts it once (Utf16FallbackCount contract).
		return SIZE_MAX;
	}
	return simdutf::utf8_length_from_utf16le(src, code_units);
}

size_t Utf16LEDecodeValidInto(const uint8_t *data, size_t byte_length, char *out) {
	if (byte_length == 0) {
		return 0;
	}
	const size_t code_units = byte_length / 2;
	std::vector<char16_t> local;
	const char16_t *src = AlignedUtf16View(data, code_units, local);
	return simdutf::convert_valid_utf16le_to_utf8(src, code_units, out);
}

//===----------------------------------------------------------------------===//
// Test-only re-export of the private replacing converter: its output for valid
// input must be the fast path's. Visible only when MSSQL_BENCH_BUILD is defined
// (the microbenchmark and the LOGIN7 unit test), never in the extension.
//===----------------------------------------------------------------------===//

#ifdef MSSQL_BENCH_BUILD

namespace testing {

std::vector<uint8_t> Utf16LEEncodeReplacing(const std::string &input) {
	return ::duckdb::tds::encoding::Utf16LEEncodeReplacing(input);
}

size_t Utf16LEByteLengthReplacing(const std::string &input) {
	return ::duckdb::tds::encoding::Utf16LEByteLengthReplacing(input.data(), input.size());
}

size_t Utf16LEEncodeDirectReplacing(const char *input, size_t input_len, uint8_t *output) {
	return ::duckdb::tds::encoding::Utf16LEEncodeDirectReplacing(input, input_len, output);
}

}  // namespace testing

#endif	// MSSQL_BENCH_BUILD

}  // namespace encoding
}  // namespace tds
}  // namespace duckdb
