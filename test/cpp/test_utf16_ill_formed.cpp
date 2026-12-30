// test/cpp/test_utf16_ill_formed.cpp
//
// Spec 103 D7: UTF-8 that is not well-formed, encoded as UTF-16LE. One U+FFFD stands for each ill-formed sequence
// (Unicode ch. 3, 3.9, "maximal subpart") and every other byte is kept: a `]` or a `'` behind a cut-short sequence is
// part of the SQL text, and the converter before this one took it for a continuation byte.
//
// Does NOT require a running SQL Server; run with `make test-cpp`.

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "query/mssql_identifier.hpp"
#include "tds/encoding/utf16.hpp"

using namespace duckdb::tds::encoding;

static int g_failures = 0;

static void Check(const std::string &what, bool ok) {
	if (!ok) {
		++g_failures;
		std::cerr << "FAIL: " << what << "\n";
	}
}

static std::string Hex(const std::string &text) {
	static const char DIGITS[] = "0123456789ABCDEF";
	std::string out;
	for (char c : text) {
		out += DIGITS[static_cast<uint8_t>(c) >> 4];
		out += DIGITS[static_cast<uint8_t>(c) & 0x0F];
		out += ' ';
	}
	return out;
}

static bool EndsInHighSurrogate(const std::vector<uint8_t> &wire) {
	return !wire.empty() && (wire.back() & 0xFC) == 0xD8;
}

//! What holds for any bytes at all. Returns the encoded value.
static std::vector<uint8_t> CheckInvariants(const std::string &in) {
	const auto out = Utf16LEEncode(in);
	bool ok = Utf16LEByteLength(in) == out.size() && out.size() <= 2 * in.size() && out.size() % 2 == 0;
	bool valid = false;
	ok = ok && Utf16LEByteLengthView(in.data(), in.size(), valid) == out.size();
	ok = ok && valid == duckdb::mssql::IsWellFormedUtf8(in);
	ok = ok && !EndsInHighSurrogate(out);
	// Into a buffer of exactly the bound, at an even and at an odd address; the byte after it stays.
	for (size_t offset = 0; offset < 2; offset++) {
		std::vector<uint8_t> direct(offset + 2 * in.size() + 1, 0xAA);
		const size_t n = Utf16LEEncodeDirect(in.data(), in.size(), direct.data() + offset);
		ok = ok && n == out.size() && (n == 0 || std::memcmp(direct.data() + offset, out.data(), n) == 0) &&
			 direct.back() == 0xAA;
	}
	// The ASCII characters, in their order: none taken by the sequence before it, none made up.
	std::string ascii_in;
	for (char c : in) {
		if (static_cast<uint8_t>(c) < 0x80) {
			ascii_in += c;
		}
	}
	std::string ascii_out;
	for (size_t i = 0; i + 1 < out.size(); i += 2) {
		if (out[i + 1] == 0 && out[i] < 0x80) {
			ascii_out += static_cast<char>(out[i]);
		}
	}
	Check("invariants of " + Hex(in), ok && ascii_in == ascii_out);
	return out;
}

static void CheckDecodesTo(const std::string &in, const std::string &expected) {
	const auto out = CheckInvariants(in);
	const auto text = Utf16LEDecode(out);
	Check(Hex(in) + "gives " + Hex(text) + ", expected " + Hex(expected), text == expected);
}

int main() {
	const std::string R = "\xEF\xBF\xBD";  // U+FFFD

	// A lead byte and what cannot continue it: that byte is kept.
	CheckDecodesTo("\xE0x]", R + "x]");
	CheckDecodesTo("\xE0x'", R + "x'");
	CheckDecodesTo("\xC2]]", R + "]]");
	CheckDecodesTo("\xF0''x", R + "''x");
	// Overlong forms, `'` and `]` spelled in two bytes among them.
	CheckDecodesTo("\xC0\x80", R + R);
	CheckDecodesTo("\xC0\xA7", R + R);
	CheckDecodesTo("\xC1\x9D", R + R);
	CheckDecodesTo("\xE0\x80\xA7", R + R + R);
	CheckDecodesTo("\xF0\x80\x80\xA7", R + R + R + R);
	// A surrogate, and values past U+10FFFF.
	CheckDecodesTo("\xED\xA0\x80", R + R + R);
	CheckDecodesTo("\xF4\x90\x80\x80", R + R + R + R);
	CheckDecodesTo("\xF5\x80\x80\x80", R + R + R + R);
	// Cut short: one replacement for all of the sequence that is there.
	CheckDecodesTo("\xF0\x9F\x98", R);
	CheckDecodesTo("\xF0\x9F\x98]", R + "]");
	CheckDecodesTo("\xC2", R);
	CheckDecodesTo("a\xE2\x82", "a" + R);
	// Bytes that start nothing.
	CheckDecodesTo("a\x80\xBF\xFE\xFF]", "a" + R + R + R + R + "]");
	// The Unicode standard's own example (table 3-8).
	CheckDecodesTo(
		"a\xF1\x80\x80\xE1\x80\xC2"
		"b\x80"
		"c\x80\xBF"
		"d",
		"a" + R + R + R + "b" + R + "c" + R + R + "d");
	// Well-formed neighbours are untouched.
	CheckDecodesTo("\xC3\xA9\xFF\xF0\x9F\x98\x80\xE0\xE2\x82\xAC",
				   "\xC3\xA9" + R + "\xF0\x9F\x98\x80" + R + "\xE2\x82\xAC");
	// A lone continuation byte behind a whole character, which is not taken apart.
	CheckDecodesTo("\xF0\x9F\x98\x80\x80]", "\xF0\x9F\x98\x80" + R + "]");
	CheckDecodesTo("\xC3\xA9\xA9]", "\xC3\xA9" + R + "]");
	CheckDecodesTo("", "");

	// Every string of up to 5 bytes over the bytes Table 3-7 tells apart, 200,000 or so of them.
	const uint8_t alphabet[] = {0x27, 0x5D, 0x80, 0x90, 0xA0, 0xBF, 0xC1, 0xC3, 0xE0, 0xE2, 0xED, 0xF4};
	const size_t letters = sizeof(alphabet);
	size_t strings = 0;
	for (size_t len = 1; len <= 5; len++) {
		std::vector<size_t> at(len, 0);
		for (;;) {
			std::string in;
			for (size_t i : at) {
				in += static_cast<char>(alphabet[i]);
			}
			CheckInvariants(in);
			strings++;
			size_t i = 0;
			while (i < len && ++at[i] == letters) {
				at[i++] = 0;
			}
			if (i == len) {
				break;
			}
		}
	}

	// The ill-formed place at every offset of a text several SIMD blocks long, after ASCII and after wider characters.
	for (const std::string &filler :
		 {std::string("a"), std::string("\xC3\xA9"), std::string("\xE2\x82\xAC"), std::string("\xF0\x9F\x98\x80")}) {
		for (size_t before = 0; before <= 200; before++) {
			for (const std::string &bad : {std::string("\xE0"), std::string("\xF0\x9F\x98"), std::string("\xC1\x9D")}) {
				std::string head;
				std::string tail;
				for (size_t i = 0; i < before; i++) {
					head += filler;
					tail += i % 3 ? filler : "]";
				}
				const std::string replaced = bad == "\xC1\x9D" ? R + R : R;
				CheckDecodesTo(head + bad + "']" + tail, head + replaced + "']" + tail);
				// A second one behind `before` well-formed characters: read one by one, then by simdutf again.
				CheckDecodesTo(bad + tail + bad + "']" + head, replaced + tail + replaced + "']" + head);
			}
		}
	}

	std::cout << strings << " short strings; " << (g_failures ? "FAILED\n" : "All tests passed\n");
	return g_failures ? 1 : 0;
}
