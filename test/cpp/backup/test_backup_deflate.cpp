// Spec 101 E9: GzipDecode over the frames SQL Server's QATzip writes (built here from stored and fixed-Huffman deflate
// blocks) and over damaged ones. The committed samples are read by test/sql/backup/mssql_backup_qat.test.

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_deflate.hpp"

using namespace duckdb::mssql::backup;

static int failures = 0;

static void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "ok    " : "FAIL  ") << what << std::endl;
	failures += ok ? 0 : 1;
}

static void Put32(std::string &s, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		s.push_back(static_cast<char>(v >> (8 * i)));
	}
}

static uint32_t Crc32(const std::string &data) {
	uint32_t crc = 0xFFFFFFFFu;
	for (unsigned char c : data) {
		crc ^= c;
		for (int i = 0; i < 8; i++) {
			crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
		}
	}
	return ~crc;
}

//! A member as QATzip frames it: flags 4 (extra), the extra field 'QZ' of 8 bytes (both sizes), `deflate`, CRC, size.
static std::string Member(const std::string &deflate, const std::string &data) {
	std::string m("\x1f\x8b\x08\x04\0\0\0\0\0\xff\x0c\0QZ\x08\0", 16);
	Put32(m, static_cast<uint32_t>(data.size()));
	Put32(m, static_cast<uint32_t>(deflate.size()));
	m += deflate;
	Put32(m, Crc32(data));
	Put32(m, static_cast<uint32_t>(data.size()));
	return m;
}

//! `data` (under 64 KB) as one stored deflate block.
static std::string Stored(const std::string &data) {
	const uint16_t n = static_cast<uint16_t>(data.size());
	const uint16_t c = static_cast<uint16_t>(~n);
	std::string d(1, '\x01');
	d.push_back(static_cast<char>(n & 0xFF));
	d.push_back(static_cast<char>(n >> 8));
	d.push_back(static_cast<char>(c & 0xFF));
	d.push_back(static_cast<char>(c >> 8));
	return d + data;
}

//! The bytes `input` decodes to in a block of `size`, or "error: ..."; `guard` bytes past the block stay as they were.
static std::string Decode(const std::string &input, size_t size) {
	std::vector<uint8_t> out(size + 16, 0xA5);
	std::string error;
	try {
		GzipDecode(reinterpret_cast<const uint8_t *>(input.data()), input.size(), out.data(), size);
	} catch (FormatError &e) {
		error = std::string("error: ") + e.what();
	}
	for (size_t i = size; i < out.size(); i++) {
		if (out[i] != 0xA5) {
			return "error: written past the block";
		}
	}
	return error.empty() ? std::string(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(size)) : error;
}

int main() {
	std::string page;
	for (int i = 0; i < 8192; i++) {
		page.push_back(static_cast<char>(i * 7 + i / 256));
	}
	const std::string member = Member(Stored(page), page);
	Check(Decode(member, page.size()) == page, "a member of QATzip's frame");
	// zlib's own fixed-Huffman block of 10 'a' (literals and a match at distance 1).
	const std::string tens(10, 'a');
	const std::string fixed("\x4b\x4c\x84\x01\x00", 5);
	Check(Decode(Member(fixed, tens), tens.size()) == tens, "a fixed-Huffman block with a match");
	Check(Decode(member + Member(fixed, tens), page.size() + tens.size()) == page + tens,
		  "two members, as QATzip cuts an input past its buffer");

	auto refused = [](const std::string &got, const std::string &want, const std::string &what) {
		Check(got.find("error: QAT_DEFLATE block: ") == 0 && got.find(want) != std::string::npos,
			  what + ": " + got.substr(0, 120));
	};
	refused(Decode(member, page.size() - 1), "decodes to more than the block's 8191 bytes",
			"a member longer than its block");
	refused(Decode(member, page.size() + 1), "decodes to 8192 bytes, not the block's 8193",
			"one shorter than its block");
	refused(Decode(member + "x", page.size()), "no valid gzip member at byte " + std::to_string(member.size()),
			"a byte after the member");
	refused(Decode(member.substr(0, member.size() - 1), page.size()), "no valid gzip member at byte 0",
			"one cut short");
	refused(Decode(std::string(), page.size()), "no valid gzip member at byte 0 of 0", "an empty payload");
	std::string flipped = member;
	flipped[100] = static_cast<char>(flipped[100] ^ 1);
	refused(Decode(flipped, page.size()), "no valid gzip member", "a changed byte (its CRC)");
	refused(Decode(page, page.size()), "no valid gzip member", "bytes of no gzip member");

	std::cout << (failures ? "FAILED: " + std::to_string(failures) + " check(s)" : "all checks passed") << std::endl;
	return failures ? 1 : 0;
}
