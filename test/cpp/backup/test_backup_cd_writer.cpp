// Spec 090 PR 4c: the CD record writer and the PAGE encoder (backup_cd_writer), on the bytes E22 and E23 measured
// (the records test_backup_cd and test_backup_page_ci read): each record read, put in ROW form, encoded back against
// its page's compression information, and compared with what the server stored, to its structural end. The
// backup SQL tests (make test-backup-cd-roundtrip, a CI lane) and the oracle lane do the same on every compressed
// record the scan reads, under MSSQL_TEST_BACKUP_CD_ROUNDTRIP=1. DuckDB-free.

#include <cstdint>
#include <cstdio>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_cd_record.hpp"
#include "backup/backup_cd_writer.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

std::vector<uint8_t> Hex(const std::string &hex) {
	std::vector<uint8_t> out;
	for (size_t i = 0; i + 1 < hex.size(); i += 2) {
		out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
	}
	return out;
}

std::string ToHex(const uint8_t *data, size_t size) {
	std::string out;
	char b[3];
	for (size_t i = 0; i < size; i++) {
		snprintf(b, sizeof(b), "%02x", data[i]);
		out += b;
	}
	return out;
}

std::string ErrorOf(const std::function<void()> &f) {
	try {
		f();
	} catch (FormatError &e) {
		return e.what();
	}
	return "";
}

//! An 8 KB page: `ci` at 96 (empty: none) and the records after it, a slot each.
struct TestPage {
	std::vector<uint8_t> bytes = std::vector<uint8_t>(8192, 0);
	std::vector<uint16_t> slots;

	TestPage(const std::string &ci, const std::vector<std::string> &records) {
		auto c = Hex(ci);
		std::copy(c.begin(), c.end(), bytes.begin() + 96);
		size_t at = 96 + c.size();
		for (const auto &r : records) {
			auto b = Hex(r);
			std::copy(b.begin(), b.end(), bytes.begin() + at);
			slots.push_back(static_cast<uint16_t>(at));
			at += b.size();
		}
		for (size_t s = 0; s < slots.size(); s++) {
			bytes[8192 - 2 - 2 * s] = static_cast<uint8_t>(slots[s]);
			bytes[8192 - 1 - 2 * s] = static_cast<uint8_t>(slots[s] >> 8);
		}
	}
	size_t SlotArray() const {
		return 8192 - 2 * slots.size();
	}
};

//! A record of a page with no compression information (a ROW page) written back from its parts: its bytes.
std::string RowWritten(const std::string &hex) {
	TestPage page("", {hex});
	CdRecord record;
	ReadCdRecord(page.bytes.data(), 8192, page.SlotArray(), page.slots[0], "t", record);
	std::vector<uint8_t> out;
	std::vector<std::vector<uint8_t>> scratch;
	const size_t length = CdRecordRowForm(record, nullptr, out, scratch, "t");
	return ToHex(out.data(), length);
}

//! The record's structural bytes (E26: a record padded to 9 bytes keeps whatever its padding held).
std::string Structural(const std::string &hex, size_t length) {
	return hex.substr(0, 2 * length);
}

// E23's t_dict page (test_backup_page_ci): an anchor ('charlie' for c, 'zebra' for e), 16 dictionary entries.
const char *DICT_CI =
	"060000180076000105806010636861726c69657a6562726110002400260029002c002f003200350038003b003e0041004600"
	"4c00520058005e00787879798186a0830d408493e0861a8087a1208927c08aae608c35008dbba000e5652c670012b6c3"
	"ba1000616c70686100627261766f0064656c7461";

}  // namespace

int main() {
	std::cout << "test_backup_cd_writer (spec 090 PR 4c)" << std::endl;

	std::cout << "a ROW record written back from its parts (E22's records)" << std::endl;
	{
		const std::string padded = "010222838100000080";  // id 3, v 1: five bytes, padded to 9
		Check(RowWritten(padded) == Structural(padded, 5), "two one-byte values: 5 bytes, the rest padding");
		const std::string clusters =
			"012022220222222022022222202202222220198181828384867988898b8c8d72909192936b9697989a9b649d9f";
		Check(RowWritten(clusters) == clusters, "32 columns: the cluster array's 25 short bytes of the first cluster");
		const std::string forwarded = "3102a28301010004006162636490010000010035";
		Check(RowWritten(forwarded + "00") == forwarded + "00",
			  "a forwarded record: its long region, its back pointer");
		const std::string tagged = "03022282940800000009000e00a60300000000";
		Check(RowWritten(tagged) == tagged, "a version tag after the data");
		const std::string tagged_forwarded =
			"3302a28301010004006162636490010000010035"
			"00"
			"0800000009000a009f0300000000";
		Check(RowWritten(tagged_forwarded) == tagged_forwarded,
			  "a tagged forwarded record: the back pointer, then the tag");
		const std::string ghost = "0d0232846734000000";
		Check(RowWritten(ghost) == Structural(ghost, 6), "a ghost (CD type 3) keeps its columns");
	}
	std::cout << "a long region over three clusters" << std::endl;
	{
		std::vector<uint8_t> codes(70, 0);
		codes[0] = 2;
		for (int c : {6, 7, 41, 42, 66}) {
			codes[c - 1] = CD_LONG;
		}
		std::string cd;
		for (size_t i = 0; i < 70; i += 2) {
			char b[3];
			snprintf(b, sizeof(b), "%x%x", codes[i + 1], codes[i]);
			cd += b;
		}
		std::string rec = "2146" + cd + "0100" + "81" + "010500" + "0a0014001e0028003200" + "0202";
		for (char ch : std::string("abcde")) {
			for (int k = 0; k < 10; k++) {
				char b[3];
				snprintf(b, sizeof(b), "%02x", static_cast<unsigned>(ch));
				rec += b;
			}
		}
		Check(RowWritten(rec) == rec, "70 columns: the end offsets, then a long count per cluster but the last");
	}
	std::cout << "an odd column count: the CD array's unused high nibble is 1 (E26)" << std::endl;
	{
		CdParts parts;
		const uint8_t one = 0x81, two = 0x82, three = 0x83;
		parts.fields = {{2, false, &one, 1}, {2, false, &two, 1}, {2, false, &three, 1}};
		std::vector<uint8_t> out;
		const size_t length = WriteCdRecord(parts, out, "t");
		Check(ToHex(out.data(), length) ==
					  "010322128182"
					  "83" &&
				  out.size() == 9,
			  "three one-byte values: CD array 22 12, padded to 9");
	}
	std::cout << "a PAGE page's records: into ROW form and back (E23's t_dict)" << std::endl;
	{
		const std::vector<std::string> records = {"0105c2cc1c810e020b01", "0105121c1182036f89"};
		TestPage page(DICT_CI, records);
		PageCompression ci;
		ReadPageCompression(page.bytes.data(), 8192, page.SlotArray(), "t_dict", ci);
		PageEncoder encoder(ci);
		for (size_t s = 0; s < records.size(); s++) {
			CdRecord stored;
			ReadCdRecord(page.bytes.data(), 8192, page.SlotArray(), page.slots[s], "t_dict", stored);
			std::vector<uint8_t> row;
			std::vector<std::vector<uint8_t>> scratch;
			const size_t row_length = CdRecordRowForm(stored, &ci, row, scratch, "t_dict");
			CdRecord row_form;
			ReadCdBytes(row.data(), row.size(), "t_dict", row_form);
			Check(row_form.column_count == 5 && row_length >= 9,
				  "slot " + std::to_string(s) + ": a ROW record of 5 columns");
			std::vector<uint8_t> again;
			const size_t length = encoder.Encode(row_form, again, "t_dict");
			Check(ToHex(again.data(), length) == Structural(records[s], length) && length <= stored.end,
				  "slot " + std::to_string(s) + ": encoded back as stored (symbols, an anchor's EMPTY)");
			Check(ErrorOf([&] { CheckCdRoundTrip(stored, &ci, "t_dict"); }).empty(),
				  "slot " + std::to_string(s) + ": the test switch's check passes");
		}
		// Slot 1's c is EMPTY under the anchor: in ROW form the anchor's value whole ('charlie').
		CdRecord stored;
		ReadCdRecord(page.bytes.data(), 8192, page.SlotArray(), page.slots[1], "t_dict", stored);
		std::vector<uint8_t> row;
		std::vector<std::vector<uint8_t>> scratch;
		CdRecordRowForm(stored, &ci, row, scratch, "t_dict");
		CdRecord row_form;
		ReadCdBytes(row.data(), row.size(), "t_dict", row_form);
		const CdValue &c = row_form.values[1];
		Check(c.code == CD_LONG - 2 &&
				  std::string(reinterpret_cast<const char *>(row_form.data + c.offset), c.size) == "charlie",
			  "slot 1: c in ROW form is 'charlie', a 7-byte short value");
	}
	std::cout << "a two-byte prefix length (E23's t_long)" << std::endl;
	{
		std::string anchor_s(200, 'p');
		anchor_s += "-10";
		std::string anchor_b(150, 'q');
		anchor_b += "10";
		const std::string hex_s = ToHex(reinterpret_cast<const uint8_t *>(anchor_s.data()), anchor_s.size());
		const std::string hex_b = ToHex(reinterpret_cast<const uint8_t *>(anchor_b.data()), anchor_b.size());
		char ends[16];
		snprintf(ends, sizeof(ends), "%02x%02x%02x%02x", static_cast<unsigned>(anchor_s.size() & 0xff),
				 static_cast<unsigned>(anchor_s.size() >> 8),
				 static_cast<unsigned>((anchor_s.size() + anchor_b.size()) & 0xff),
				 static_cast<unsigned>((anchor_s.size() + anchor_b.size()) >> 8));
		const std::string anchor = std::string("2103a00a") + "010200" + ends + hex_s + hex_b;
		const size_t size = 5 + anchor.size() / 2;
		char head[16];
		snprintf(head, sizeof(head), "020000%02x%02x", static_cast<unsigned>(size & 0xff),
				 static_cast<unsigned>(size >> 8));
		const std::string record = "010332138180ca8097";
		TestPage page(std::string(head) + anchor, {record});
		PageCompression ci;
		ReadPageCompression(page.bytes.data(), 8192, page.SlotArray(), "t_long", ci);
		CdRecord stored;
		ReadCdRecord(page.bytes.data(), 8192, page.SlotArray(), page.slots[0], "t_long", stored);
		std::vector<uint8_t> row;
		std::vector<std::vector<uint8_t>> scratch;
		CdRecordRowForm(stored, &ci, row, scratch, "t_long");
		CdRecord row_form;
		ReadCdBytes(row.data(), row.size(), "t_long", row_form);
		Check(row_form.values[1].code == CD_LONG && row_form.values[1].size == 202 && row_form.values[2].size == 151,
			  "in ROW form: 202 and 151 bytes, long values");
		PageEncoder encoder(ci);
		std::vector<uint8_t> again;
		const size_t length = encoder.Encode(row_form, again, "t_long");
		Check(ToHex(again.data(), length) == Structural(record, stored.end),
			  "encoded back: prefix lengths 0x80ca and 0x8097, no suffix");
	}
	std::cout << "the other layouts: a two-byte column count, a complex value, a ghost forwarded record" << std::endl;
	{
		CdParts parts;
		const uint8_t one = 0x81;
		parts.fields.resize(130);
		parts.fields[129] = {2, false, &one, 1};
		std::vector<uint8_t> out;
		const size_t length = WriteCdRecord(parts, out, "t");
		CdRecord back;
		ReadCdBytes(out.data(), out.size(), "t", back);
		Check(out[1] == 0x80 && out[2] == 130 && back.column_count == 130 && back.values[129].code == 2 &&
				  RowWritten(ToHex(out.data(), length)) == ToHex(out.data(), length),
			  "130 columns: a two-byte column count (0x80 0x82), five clusters, written back as read");
		const uint8_t pointer[3] = {1, 2, 3};
		CdParts complex;
		complex.fields = {{2, false, &one, 1}, {CD_LONG, true, pointer, 3}};
		out.clear();
		const size_t complex_length = WriteCdRecord(complex, out, "t");
		ReadCdBytes(out.data(), out.size(), "t", back);
		Check(back.values[1].complex && back.values[1].size == 3 &&
				  RowWritten(ToHex(out.data(), complex_length)) == ToHex(out.data(), complex_length),
			  "a complex long value: its end offset's bit 15, kept as it is");
		const std::string ghost_forwarded =
			"17003002000001006000080000000900"
			"1b00210400000000";
		Check(RowWritten(ghost_forwarded) == ghost_forwarded,
			  "a ghost forwarded record (E23, 0x17): no columns, its back pointer and its version tag");
	}
	std::cout << "prefix lengths at 0x7f / 0x80, and an empty value under an anchor" << std::endl;
	{
		// A CI of an anchor alone: id none, v 200 bytes of 'a'.
		const std::string a200(200, 'a');
		CdParts anchor_parts;
		anchor_parts.fields = {{CD_NULL, false, nullptr, 0},
							   {CD_LONG, false, reinterpret_cast<const uint8_t *>(a200.data()), 200}};
		std::vector<uint8_t> anchor;
		const size_t anchor_length = WriteCdRecord(anchor_parts, anchor, "anchor", false);
		const size_t size = 5 + anchor_length;
		char head[16];
		snprintf(head, sizeof(head), "020000%02x%02x", static_cast<unsigned>(size & 0xff),
				 static_cast<unsigned>(size >> 8));
		const std::string ci_hex = std::string(head) + ToHex(anchor.data(), anchor_length);
		struct Case {
			std::string v;
			std::string encoded;  // v's PAGE bytes: its prefix length, then its suffix
			const char *what;
		};
		const std::vector<Case> cases = {
			{std::string(127, 'a') + "b", "7f62", "a prefix of 127: one byte, 0x7f"},
			{std::string(128, 'a') + "b", "808062", "a prefix of 128: two bytes, 0x80 0x80"},
			{std::string(), "00", "an empty value under a non-empty anchor: a prefix of 0, no suffix"},
			{a200, "", "the anchor's value: EMPTY"},
		};
		for (const Case &c : cases) {
			CdParts row_parts;
			const uint8_t id = 0x81;
			row_parts.fields = {{2, false, &id, 1},
								{CdCodeForSize(c.v.size()), false, reinterpret_cast<const uint8_t *>(c.v.data()),
								 static_cast<uint16_t>(c.v.size())}};
			std::vector<uint8_t> row_bytes;
			WriteCdRecord(row_parts, row_bytes, "t");
			CdRecord row_form;
			ReadCdBytes(row_bytes.data(), row_bytes.size(), "t", row_form);
			TestPage page(ci_hex, {});
			PageCompression ci;
			ReadPageCompression(page.bytes.data(), 8192, page.SlotArray(), "t", ci);
			PageEncoder encoder(ci);
			std::vector<uint8_t> encoded;
			const size_t length = encoder.Encode(row_form, encoded, "t");
			CdRecord page_form;
			ReadCdBytes(encoded.data(), encoded.size(), "t", page_form);
			const CdValue &v = page_form.values[1];
			const bool empty = c.encoded.empty();
			const bool bytes_ok = empty ? v.code == CD_EMPTY
										: ToHex(page_form.data + v.offset, v.size) == c.encoded &&
											  v.code == CdCodeForSize(c.encoded.size() / 2);
			// And back: the encoded record on a page with that CI, put in ROW form again.
			TestPage back_page(ci_hex, {ToHex(encoded.data(), length < 9 ? 9 : length)});
			PageCompression back_ci;
			ReadPageCompression(back_page.bytes.data(), 8192, back_page.SlotArray(), "t", back_ci);
			CdRecord stored;
			ReadCdRecord(back_page.bytes.data(), 8192, back_page.SlotArray(), back_page.slots[0], "t", stored);
			std::vector<uint8_t> again;
			std::vector<std::vector<uint8_t>> scratch;
			const size_t again_length = CdRecordRowForm(stored, &back_ci, again, scratch, "t");
			Check(bytes_ok && ToHex(again.data(), again_length) == ToHex(row_bytes.data(), again_length) &&
					  again_length <= row_bytes.size(),
				  c.what);
		}
	}
	std::cout << "the check names a difference" << std::endl;
	{
		// An odd column count whose unused nibble the server left 0: the writer's is 1 (E26), so byte 3 differs.
		TestPage page("", {"010322028182830000"});
		CdRecord record;
		ReadCdRecord(page.bytes.data(), 8192, page.SlotArray(), page.slots[0], "t", record);
		Check(ErrorOf([&] { CheckCdRoundTrip(record, nullptr, "t"); }).find("byte 3 differs") != std::string::npos,
			  "a stored byte the writer does not write is named");
	}
	std::cout << "what is refused" << std::endl;
	{
		CdParts parts;
		const uint8_t one = 0x81;
		parts.fields = {{3, false, &one, 1}};
		std::vector<uint8_t> out;
		Check(ErrorOf([&] { WriteCdRecord(parts, out, "t"); }).find("has code 3 and 1 bytes") != std::string::npos,
			  "a short code whose size is not its own");
		TestPage page("", {"099101000001000000"});
		CdRecord stub;
		ReadCdRecord(page.bytes.data(), 8192, page.SlotArray(), page.slots[0], "t", stub);
		std::vector<std::vector<uint8_t>> scratch;
		Check(ErrorOf([&] { CdRecordRowForm(stub, nullptr, out, scratch, "t"); }).find("forwarding stub") !=
				  std::string::npos,
			  "a forwarding stub is kept whole by the render, never rewritten");
		Check(ErrorOf([&] { CheckCdRoundTrip(stub, nullptr, "t"); }).empty(), "the check passes a stub over");
	}
	if (failures) {
		std::cout << failures << " check(s) FAILED" << std::endl;
		return 1;
	}
	std::cout << "all checks passed" << std::endl;
	return 0;
}
