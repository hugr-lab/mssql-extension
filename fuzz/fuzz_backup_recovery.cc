// Fuzz harness: spec 090's restore mode -- one page under recovery and the row records redone or undone over it.
//
// A .bak is untrusted input (spec 085 § Security): its page copies and its log tail's records both. The input:
//   byte 0      options: bits 0-1 the unit's kind (0 a heap, 1 a clustered index keyed by an int at 4, 2 a LOB
//               unit, 3 a clustered index with no key undo reads), bit 2 the records undone (a heap's or a LOB
//               unit's, physically) instead of redone;
//   u16 H, then H bytes   the page's head (its header and records), at its start;
//   u16 S, then S bytes   its slot array, at its end (the page between them zeros);
//   records     each a u16 n, then n bytes: op, context, u16 slot, u16 fixed-part length, and the record's bytes
//               (its fixed part, then its row-log elements: a u16 count, the u16 lengths, the elements 4-aligned).
// The page is read into the model (RecoveredPage::FromCopy), each record applied (RedoRowRecord / UndoRowRecord),
// and the page rendered and read back. Every malformed input must end in a FormatError; any sanitizer report,
// signal, hang or other exception is a real bug.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_log_tail.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_recovery.hpp"

using namespace duckdb::mssql::backup;

static volatile size_t g_sink = 0;

static uint16_t Take16(const uint8_t *&p, const uint8_t *end) {
	if (end - p < 2) {
		p = end;
		return 0;
	}
	const uint16_t v = static_cast<uint16_t>(p[0] | (p[1] << 8));
	p += 2;
	return v;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 1) {
		return 0;
	}
	const uint8_t options = data[0];
	const uint8_t *p = data + 1;
	const uint8_t *end = data + size;

	Page copy;
	copy.bytes.assign(PAGE_SIZE, 0);
	size_t head = std::min<size_t>(Take16(p, end), PAGE_SIZE);
	head = std::min<size_t>(head, static_cast<size_t>(end - p));
	std::memcpy(copy.bytes.data(), p, head);
	p += head;
	size_t tail = std::min<size_t>(Take16(p, end), PAGE_SIZE - head);
	tail = std::min<size_t>(tail, static_cast<size_t>(end - p));
	std::memcpy(copy.bytes.data() + PAGE_SIZE - tail, p, tail);
	p += tail;
	copy.header = ReadPageHeader(copy.bytes.data());

	RecoveryUnit unit;
	switch (options & 3) {
	case 0:
		unit.kind = RecoveryUnit::Kind::Heap;
		break;
	case 1:
		unit.kind = RecoveryUnit::Kind::Clustered;
		unit.key.emplace_back(4, 4);
		unit.key_order = "s";
		break;
	case 2:
		unit.kind = RecoveryUnit::Kind::Lob;
		break;
	default:
		unit.kind = RecoveryUnit::Kind::Clustered;
		break;
	}
	const bool undo = (options & 4) != 0;

	RecoveredPage page = RecoveredPage::FromCopy(copy);
	for (uint32_t i = 0; i < 256 && p < end; i++) {
		const size_t n = std::min<size_t>(Take16(p, end), static_cast<size_t>(end - p));
		if (n < 6) {
			break;
		}
		const uint8_t *r = p;
		p += n;
		LogRecord record;
		record.lsn.vlf = 1;
		record.lsn.block = i;
		record.lsn.slot = 1;
		record.op = r[0];
		record.context = r[1];
		record.has_page = true;
		record.has_slot = true;
		record.file = 1;
		record.page = 100;
		record.slot = static_cast<uint16_t>(r[2] | (r[3] << 8));
		record.has_allocation_unit = true;
		record.allocation_unit = 0x0100000000640000ull;
		record.bytes = r + 6;
		record.length = static_cast<uint16_t>(n - 6);
		record.fixed_length = std::min<uint16_t>(static_cast<uint16_t>(r[4] | (r[5] << 8)), record.length);
		try {
			if (undo) {
				UndoRowRecord(page, record);
			} else {
				RedoRowRecord(page, record, unit);
			}
		} catch (FormatError &) {
		}
		g_sink += page.slots.size();
	}

	std::vector<uint8_t> rendered;
	if (page.Render(rendered)) {
		Page back;
		back.bytes = rendered;
		back.header = ReadPageHeader(back.bytes.data());
		const RecoveredPage again = RecoveredPage::FromCopy(back);
		g_sink += again.slots.size() + again.MemoryBytes();
		for (uint16_t s = 0; s < back.header.slot_count; s++) {
			const size_t at = PAGE_SIZE - 2 - 2 * static_cast<size_t>(s);
			g_sink += StoredRecordLength(rendered.data(), back.header.slot_count,
										 static_cast<uint16_t>(rendered[at] | (rendered[at + 1] << 8)));
		}
	}
	return 0;
}
