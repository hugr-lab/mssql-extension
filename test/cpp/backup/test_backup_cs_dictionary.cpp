// Spec 088 task 4: a columnstore's string dictionaries (cs_dictionary). E5's dictionaries (2025;
// test/data/backup/columnstore/blobs/dictionaries) -- plain pages, Huffman blob type 2 and blob type 1 (UTF-16 of one
// high byte), uniqueidentifiers, (max) entries inline and off row -- decode to the entries E5's clean-room decoder
// gives (expected.txt: count, FNV-1a, first and last); a (max) entry's two forms; encoding 3's slots; the refusals.
// DuckDB-free, no SQL Server.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/columnstore/cs_dictionary.hpp"

using namespace duckdb::mssql::backup;
using namespace duckdb::mssql::backup::columnstore;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::string ErrorOf(const std::function<void()> &f) {
	try {
		f();
	} catch (std::exception &e) {
		return e.what();
	}
	return std::string();
}

const std::string DIR = "test/data/backup/columnstore/blobs/dictionaries/";

std::string ReadFile(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	std::stringstream s;
	s << in.rdbuf();
	return s.str();
}

std::string Hex(const uint8_t *p, size_t n) {
	static const char *digits = "0123456789abcdef";
	std::string s;
	for (size_t i = 0; i < n; i++) {
		s += digits[p[i] >> 4];
		s += digits[p[i] & 15];
	}
	return s;
}

void Put32(std::vector<uint8_t> &b, size_t at, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		b[at + i] = static_cast<uint8_t>(v >> (8 * i));
	}
}

//! A one-page plain dictionary of `strings` (each under 128 bytes).
std::vector<uint8_t> Plain(const std::vector<std::string> &strings) {
	std::vector<uint8_t> data;
	std::vector<uint32_t> offsets;
	for (const auto &s : strings) {
		offsets.push_back(static_cast<uint32_t>(data.size()));
		data.push_back(static_cast<uint8_t>(s.size()));
		data.insert(data.end(), s.begin(), s.end());
	}
	const size_t n = strings.size(), page = 24 + data.size();
	std::vector<uint8_t> b(0x50 + 8 * n + 4 + page, 0);
	Put32(b, 0, 1);
	Put32(b, 4, 3);
	Put32(b, 0x40, static_cast<uint32_t>(n));
	Put32(b, 0x4c, 1);
	for (size_t k = 0; k < n; k++) {
		Put32(b, 0x50 + 8 * k, offsets[k]);
	}
	Put32(b, 0x50 + 8 * n, static_cast<uint32_t>(page));
	const size_t p = 0x50 + 8 * n + 4;
	Put32(b, p, 5);
	Put32(b, p + 20, static_cast<uint32_t>(data.size()));
	std::memcpy(&b[p + 24], data.data(), data.size());
	return b;
}

}  // namespace

int main() {
	std::cout << "Columnstore string dictionaries (spec 088 task 4)" << std::endl;

	std::cout << "E5's dictionaries against E5's decoder" << std::endl;
	{
		std::istringstream in(ReadFile(DIR + "expected.txt"));
		std::string line;
		size_t compared = 0;
		while (std::getline(in, line)) {
			if (line.empty() || line[0] == '#') {
				continue;
			}
			std::vector<std::string> f;
			std::stringstream s(line);
			std::string x;
			while (std::getline(s, x, '|')) {
				f.push_back(x);
			}
			if (f.size() != 6) {
				Check(false, "expected.txt: " + line);
				continue;
			}
			const std::string raw = ReadFile(DIR + f[0]);
			std::string got;
			const std::string error = ErrorOf([&]() {
				StringDictionary d(reinterpret_cast<const uint8_t *>(raw.data()), raw.size(), 1ull << 30, f[0]);
				uint64_t h = 0xcbf29ce484222325ull;
				for (size_t k = 0; k < d.Size(); k++) {
					const uint32_t n = d.Length(k);
					uint8_t len[4] = {static_cast<uint8_t>(n), static_cast<uint8_t>(n >> 8),
									  static_cast<uint8_t>(n >> 16), static_cast<uint8_t>(n >> 24)};
					for (uint8_t b : len) {
						h = (h ^ b) * 0x100000001b3ull;
					}
					for (uint32_t i = 0; i < n; i++) {
						h = (h ^ d.Data(k)[i]) * 0x100000001b3ull;
					}
				}
				char hash[17];
				std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(h));
				const size_t last = d.Size() - 1;
				got = std::to_string(d.Size()) + "|" + hash + "|" +
					  Hex(d.Data(0), std::min<uint32_t>(24, d.Length(0))) + "|" +
					  Hex(d.Data(last), std::min<uint32_t>(24, d.Length(last)));
			});
			const std::string want = f[1] + "|" + f[3] + "|" + f[4] + "|" + f[5];
			Check(error.empty() && got == want, f[0] + " (" + f[2] + "): " + f[1] + " entries as E5's " + error);
			compared++;
		}
		Check(compared == 10, std::to_string(compared) + " of E5's dictionaries compared");
	}

	std::cout << "(max) entries" << std::endl;
	{
		const std::string inline_raw = ReadFile(DIR + "cs_str.1_c17_d0.dict");
		StringDictionary inline_d(reinterpret_cast<const uint8_t *>(inline_raw.data()), inline_raw.size(), 1 << 30,
								  "i");
		const MaxEntry a = ParseMaxEntry(inline_d.Data(0), inline_d.Length(0), "a");
		Check(!a.off_row && a.size == inline_d.Length(0) - 1 &&
				  std::string(reinterpret_cast<const char *>(a.data), a.size) == "short_247",
			  "0x21: the value inline (short_247)");
		const std::string off_raw = ReadFile(DIR + "cs_str.1_c17_d1.dict");
		StringDictionary off_d(reinterpret_cast<const uint8_t *>(off_raw.data()), off_raw.size(), 1 << 30, "o");
		const MaxEntry b = ParseMaxEntry(off_d.Data(0), off_d.Length(0), "b");
		Check(b.off_row && b.length == 9004 && b.pointer.size() == 16 &&
				  Hex(reinterpret_cast<const uint8_t *>(b.pointer.data()), 16) == "00002a0a00000000a010000001000d00",
			  "0x11: a 9,004-byte value off row, its root's id and RID");
		const uint8_t bad[3] = {0x31, 1, 2};
		Check(ErrorOf([&]() { ParseMaxEntry(bad, 3, "x"); }).find("neither") != std::string::npos, "another prefix");
	}

	std::cout << "Encoding 3's slots" << std::endl;
	{
		const std::vector<uint8_t> p = Plain({"a", "b", "c"}), s = Plain({"x", "y"});
		StringDictionary primary(p.data(), p.size(), 1 << 20, "p"), secondary(s.data(), s.size(), 1 << 20, "s");
		Segment segment;
		segment.encoding = 3;
		segment.has_nulls = true;
		segment.null_value = 2;
		StringSlots both(segment, &primary, 6, &secondary, "both");
		// The primary's ids 4 .. last_id 6; the secondary's own ids start over past it: entry k at last_id + 4 + k.
		const int64_t ids[] = {2, 3, 4, 6, 10, 11};
		uint32_t slots[6];
		both.Slots(ids, 6, slots);
		Check(slots[0] == both.NullSlot() && slots[1] == both.EmptySlot() && slots[2] == 0 && slots[3] == 2 &&
				  slots[4] == 3 && slots[5] == 4 && both.NullSlot() == 6,
			  "NULL, the empty string, the primary's 0 and 2, the secondary's 0 and 1");
		const int64_t past[] = {12}, between[] = {7};
		Check(ErrorOf([&]() { both.Slots(past, 1, slots); }).find("in none") != std::string::npos, "an id past both");
		Check(ErrorOf([&]() { both.Slots(between, 1, slots); }).find("in none") != std::string::npos,
			  "an id of the secondary's reserved ones (last_id + 1)");
		StringSlots alone(segment, nullptr, 0, &secondary, "alone");
		const int64_t own[] = {4, 5};
		alone.Slots(own, 2, slots);
		Check(slots[0] == 0 && slots[1] == 1, "a secondary alone: id - 4");
	}

	std::cout << "Refused" << std::endl;
	{
		const std::vector<uint8_t> good = Plain({"abc", "de"});
		auto refused = [&](std::vector<uint8_t> b, const char *expect, uint64_t max_bytes = 1 << 20) {
			const std::string e = ErrorOf([&]() { StringDictionary d(b.data(), b.size(), max_bytes, "t"); });
			return e.find(expect) != std::string::npos;
		};
		std::vector<uint8_t> bad = good;
		Put32(bad, 4, 2);
		Check(refused(bad, "not 3"), "a non-string dictionary");
		// Review of #705 (B1): a handle naming the entry before it again -- many such made a dictionary decode to
		// thousands of times its bytes.
		bad = good;
		Put32(bad, 0x50 + 8, 0);
		Check(refused(bad, "before the end of the entry before it"), "two handles naming one entry");
		bad = good;
		Put32(bad, 0x40, 1000);
		Check(refused(bad, "past its"), "handles past its bytes");
		bad = good;
		Put32(bad, 0x50 + 4, 1);
		Check(refused(bad, "on page 1 of 1"), "a handle of no page");
		bad = good;
		Put32(bad, 0x50, 200);
		Check(refused(bad, "past its page's data"), "a handle past its page's data");
		bad = good;
		bad[0x50 + 8 * 2 + 4 + 24] = 0x50;	// the first string claims 80 bytes
		Check(refused(bad, "past its page's data"), "a string past its page's data");
		Check(refused(good, "past 4 bytes", 4), "entries past max_bytes");
		bad = good;
		Put32(bad, 0x50 + 8 * 2 + 4, 6);  // a Huffman page whose header the page cannot hold
		Check(refused(bad, "Huffman header"), "a Huffman page shorter than its header");
		bad = good;
		Put32(bad, 0x50 + 8 * 2, 5000);	 // the page's size past the dictionary
		Check(refused(bad, "past its end"), "a page past the dictionary's end");
		bad = good;
		Put32(bad, 0x50 + 8 * 2 + 4, 7);
		Check(refused(bad, "sub-lob type 7"), "a page of another sub-lob type");
		// One Huffman page, one handle at bit 0, `data` its 4 bytes of zero bits.
		const size_t page = 0x50 + 8 + 4;
		auto huffman = [&](uint32_t blob_type, uint32_t bit_count, uint32_t data_size) {
			std::vector<uint8_t> h(page + 160 + 4, 0);
			Put32(h, 4, 3);
			Put32(h, 0x40, 1);
			Put32(h, 0x4c, 1);
			Put32(h, 0x50 + 8, 164);
			Put32(h, page, 6);
			Put32(h, page + 12, blob_type);
			Put32(h, page + 16, bit_count);
			Put32(h, page + 24, data_size);
			return h;
		};
		std::vector<uint8_t> h = huffman(2, 32, 4);
		h[page + 29] = 0x22;  // bytes 0 and 1 of length 2: a Kraft sum of 1/2, two symbols
		Check(refused(h, "whole code"), "a Huffman code whose Kraft sum is not 1");
		h[page + 29] = 0x01;  // byte 0 alone, of length 1: deflate's one-symbol code
		std::string e = ErrorOf([&]() {
			StringDictionary d(h.data(), h.size(), 1 << 20, "one");
			if (d.Size() != 1 || d.Length(0) != 0) {
				throw std::runtime_error("not one empty entry");
			}
		});
		Check(e.empty(), "a one-symbol Huffman code: its one entry, empty " + e);
		h = huffman(3, 32, 4);
		h[page + 29] = 0x11;
		Check(refused(h, "blob type 3"), "another Huffman blob type");
		h = huffman(2, 32, 100);
		h[page + 29] = 0x11;
		Check(refused(h, "bit stream past the page"), "a bit stream past its page");
		h = huffman(2, 64, 4);
		h[page + 29] = 0x11;
		Check(refused(h, "bit stream past the page"), "a bit count past its bit stream");
		// Blob type 1: bytes 0x01 and 0x41 of length 1 -- zero bits decode 0x01, a length of one byte: odd for UTF-16.
		h = huffman(1, 32, 4);
		h[page + 29] = 0x10;
		h[page + 29 + 32] = 0x10;
		Check(refused(h, "is odd"), "an odd UTF-16 length under blob type 1");
		const uint8_t not_a_pointer[22] = {0x11, 0x00};
		Check(ErrorOf([&]() { ParseMaxEntry(not_a_pointer, 22, "x"); }).find("0x11 0x01") != std::string::npos,
			  "a 0x11 entry not followed by 0x01");
	}

	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
