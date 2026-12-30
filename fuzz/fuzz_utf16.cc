// Fuzz harness: the UTF-16LE decoder and encoder.
//
// The TDS layer decodes server-supplied UTF-16LE for column names, string values
// and ENVCHANGE payloads (Utf16LEDecode), and encodes SQL text, names and values
// that need not be valid UTF-8 (Utf16LEEncode / Utf16LEEncodeDirect, sized by
// Utf16LEByteLength). Raw bytes, odd lengths and lone surrogates included,
// exercise both.
//
// Oracles of the encoder (spec 103 D7), on any input: the length functions give
// what the encoder writes, at most twice the input, into a buffer of exactly that
// bound at either alignment; and no `]` or `'` is lost to a sequence before it.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include "tds/encoding/utf16.hpp"

static volatile std::size_t g_sink = 0;

static void Require(bool ok) {
	if (!ok) {
		std::abort();
	}
}

static void CheckEncode(const std::string &in) {
	using namespace duckdb::tds::encoding;
	const std::vector<uint8_t> out = Utf16LEEncode(in);
	Require(Utf16LEByteLength(in) == out.size());
	Require(out.size() <= in.size() * 2 && out.size() % 2 == 0);
	for (size_t offset = 0; offset < 2; offset++) {
		std::vector<uint8_t> direct(offset + in.size() * 2);
		const size_t n = Utf16LEEncodeDirect(in.data(), in.size(), direct.data() + offset);
		Require(n == out.size() && (n == 0 || std::memcmp(direct.data() + offset, out.data(), n) == 0));
	}
	size_t delimiters_in = 0;
	for (char c : in) {
		delimiters_in += c == ']' || c == '\'';
	}
	size_t delimiters_out = 0;
	for (size_t i = 0; i < out.size(); i += 2) {
		delimiters_out += out[i + 1] == 0 && (out[i] == ']' || out[i] == '\'');
	}
	Require(delimiters_in == delimiters_out);
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	try {
		std::string text = duckdb::tds::encoding::Utf16LEDecode(data, size);
		g_sink += text.size();
		CheckEncode(std::string(reinterpret_cast<const char *>(data), size));
	} catch (const std::exception &) {
		// Rejected malformed input — expected, not a bug.
	}
	return 0;
}
