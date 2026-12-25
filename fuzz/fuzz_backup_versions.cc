// Fuzz harness: a row's versions under accelerated database recovery (backup/backup_versions.hpp).
//
// The input: byte 0 the record form (0 FixedVar, 1 Compressed, 2 LOB; modulo 3), byte 1 flags (bit 0: transaction 1 is
// undone whole; bit 1: transaction 2's nested ids 1 to 9 are; bit 2: the record's place is given), then up to two
// pages, padded with zeros to 8 KB: page 1:1, whose every slot is resolved, and page 1:2, the version store's (or a
// moved row's first one). Every other page is not in the backup. Each slot goes through VersionResolver::Resolve and
// the page through PageHolds; the first slots of both pages go through Left. A rebuilt record's bytes are read, and read
// again as a record of its form. Every malformed input must end in a FormatError or a NotFound; any sanitizer report,
// trap, signal, hang or other exception is a real bug.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_cd_record.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_versions.hpp"

using namespace duckdb::mssql::backup;

static volatile size_t g_sink = 0;

namespace {

class TwoPages : public VersionPages {
public:
	std::vector<uint8_t> pages[2];
	bool ReadPage(uint16_t file, uint32_t page, std::vector<uint8_t> &out, std::string &why) override {
		if (file != 1 || page < 1 || page > 2) {
			why = "not in the backup";
			return false;
		}
		out = pages[page - 1];
		return true;
	}
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 2) {
		return 0;
	}
	const TaggedForm form = data[0] % 3 == 0   ? TaggedForm::FixedVar
							: data[0] % 3 == 1 ? TaggedForm::Compressed
											   : TaggedForm::Lob;
	const uint8_t flags = data[1];
	TwoPages pages;
	size_t at = 2;
	for (auto &page : pages.pages) {
		page.assign(PAGE_SIZE, 0);
		const size_t take = std::min<size_t>(size - at, PAGE_SIZE);
		std::copy(data + at, data + at + take, page.begin());
		at += take;
	}
	UndoneTransactions undone;
	if (flags & 1) {
		undone.Add(1);
	}
	if (flags & 2) {
		undone.AddNested(2, 1, 9);
	}
	VersionResolver resolver(undone, pages);
	const uint8_t *page = pages.pages[0].data();
	try {
		g_sink += resolver.PageHolds(page, form, "fuzz");
	} catch (const FormatError &) {
	}
	// A moved row's copy: the first slots of each page as the row's first place, the other's as the copy's.
	for (uint16_t s = 0; form != TaggedForm::Lob && s < 8; s++) {
		for (uint32_t p = 1; p <= 2; p++) {
			RecordPlace home, place;
			home.file = place.file = 1;
			home.page = p;
			home.slot = s;
			place.page = 3 - p;
			place.slot = 7;
			g_sink += resolver.Left(home, place, form);
		}
	}
	const size_t slots = static_cast<size_t>(page[22] | (page[23] << 8));
	if (96 + 2 * slots > PAGE_SIZE) {
		return 0;
	}
	const size_t slot_array = PAGE_SIZE - 2 * slots;
	PageCompression ci;	 // a PAGE page's, where its header says there is one
	if (form == TaggedForm::Compressed && (page[2] & 0x80)) {
		try {
			ReadPageCompression(page, PAGE_SIZE, slot_array, "fuzz", ci);
		} catch (const FormatError &) {
			return 0;
		}
	}
	ResolvedRecord out;
	for (size_t s = 0; s < slots; s++) {
		const size_t offset = static_cast<size_t>(page[PAGE_SIZE - 2 - 2 * s] | (page[PAGE_SIZE - 1 - 2 * s] << 8));
		if (offset < 96 || offset >= slot_array) {
			continue;
		}
		RecordPlace place;
		place.file = 1;
		place.page = 1;
		place.slot = static_cast<uint16_t>(s);
		try {
			resolver.Resolve(page + offset, slot_array - offset, form, "fuzz", out, flags & 4 ? &place : nullptr, &ci);
		} catch (const FormatError &) {
			continue;
		}
		g_sink += static_cast<size_t>(out.outcome) + out.why.size();
		if (out.outcome != ResolvedRecord::Outcome::Rebuilt) {
			continue;
		}
		for (uint8_t b : out.bytes) {
			g_sink += b;
		}
		try {
			if (form == TaggedForm::Compressed) {
				CdRecord cd;
				ReadCdBytes(out.bytes.data(), out.bytes.size(), "fuzz", cd);
				g_sink += cd.end;
			} else if (form == TaggedForm::FixedVar) {
				g_sink += ReadRecordBytes(out.bytes.data(), out.bytes.size(), 0, "fuzz").End();
			}
		} catch (const FormatError &) {
		}
	}
	return 0;
}
