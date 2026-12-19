// Fuzz harness: spec 090's restore mode -- one page under recovery and the row records redone or undone over it.
//
// A .bak is untrusted input (spec 085 § Security): its page copies and its log tail's records both. The input:
//   byte 0      options: bits 0-1 the unit's kind (0 a heap, 1 a clustered index keyed by an int at 4, 2 a LOB
//               unit, 3 a clustered index with no key undo reads), bit 2 the records undone (a heap's or a LOB
//               unit's, physically) instead of redone; bit 3 the records run as a tail through RecoverRecords (Run:
//               redo, the undo of the open transactions with their compensation records, the PFS bytes, the
//               guards), each record's bytes then led by its transaction (u8) and flags (u8: bit 0 a compensation
//               record, its undo-next the record (flags >> 4) + 1 before; bit 1 on the PFS page 1; bit 2 of a catalog
//               unit that defines the unit; bit 3 on another page, which the backup holds no copy of); bit 4 the
//               redo-then-undo property instead (review of #724): the input's descriptors (u8 kind -- insert,
//               delete, modify --, u8 slot, u8 offset, u8 n, n bytes) become a heap's records consistent with the
//               page, run as one transaction open at LastLSN, and the page recovered must be the page copied; bit 6
//               with bit 3, pass 1 (spec 090 PR 2): the IAM pages' bits, the unit keyed as sysallocunits (its
//               ROOT_CHANGE rewritten into a MODIFY_ROW); bit 7 with kind 1, the int key nullable (its null bit 1:
//               redo's ghost match and undo read the null bitmap; #724's fourth review), with kind 3 a key of
//               variable columns -- a nullable descending varbinary, a uniquifier -- and a bit (spec 090 PR 4a); bit 5
//               with kind 0 or 1, the unit ROW-compressed (spec 090 PR 4b): its records CD records, kind 1 keyed by its
//               first column, an int (its key elements CD records of the key), each record's elements also read as a
//               row's key and as a key element (with bit 3 the catalog unit then defines it by rowset, as bit 5 says);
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
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_log_map.hpp"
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

static constexpr uint64_t UNIT = 0x0100000000640000ull;
static constexpr uint64_t CATALOG_UNIT = 0x0100000000070000ull;

static Lsn At(uint32_t block) {
	Lsn l;
	l.vlf = 1;
	l.block = block;
	l.slot = 1;
	return l;
}

// A row record's bytes as the tail holds them: a fixed part of 62 bytes (MODIFY_ROW's offset @56, size @58), then its
// elements (a u16 count, the u16 lengths, each element 4-aligned).
static std::vector<uint8_t> RowBytes(const std::vector<std::vector<uint8_t>> &elements, uint16_t offset = 0,
									 uint16_t size = 0) {
	std::vector<uint8_t> b(62, 0);
	b[56] = static_cast<uint8_t>(offset);
	b[57] = static_cast<uint8_t>(offset >> 8);
	b[58] = static_cast<uint8_t>(size);
	b[59] = static_cast<uint8_t>(size >> 8);
	b.push_back(static_cast<uint8_t>(elements.size()));
	b.push_back(0);
	for (const auto &e : elements) {
		b.push_back(static_cast<uint8_t>(e.size()));
		b.push_back(static_cast<uint8_t>(e.size() >> 8));
	}
	while (b.size() % 4) {
		b.push_back(0);
	}
	for (const auto &e : elements) {
		b.insert(b.end(), e.begin(), e.end());
		while (b.size() % 4) {
			b.push_back(0);
		}
	}
	return b;
}

struct Built {
	std::vector<uint8_t> bytes;
	LogRecord record;
};

// Spec 090 D11 step 1.5b: records kept by page in three buckets, each handed back in two pieces (an entry cut across
// them, as the buffer manager's blocks may cut one), and the pages handed.
struct MapSpill : PageSpill {
	std::vector<std::vector<uint8_t>> buckets = std::vector<std::vector<uint8_t>>(3);
	std::map<uint64_t, std::vector<uint8_t>> pages;
	size_t Buckets() const override {
		return buckets.size();
	}
	void Keep(size_t bucket, const uint8_t *bytes, size_t size) override {
		buckets[bucket].insert(buckets[bucket].end(), bytes, bytes + size);
	}
	void Read(size_t bucket, const std::function<void(const uint8_t *, size_t)> &chunk) override {
		// In two pieces, an entry cut across them: as the buffer manager's blocks may cut one.
		const std::vector<uint8_t> b = std::move(buckets[bucket]);
		buckets[bucket].clear();
		const size_t half = b.size() / 2;
		chunk(b.data(), half);
		chunk(b.data() + half, b.size() - half);
	}
	void Emit(uint64_t key, const std::vector<uint8_t> &p) override {
		pages[key] = p;
	}
	void Retract(uint64_t key) override {
		pages.erase(key);
	}
};

static RecoveredState Recover(std::vector<Built> &tail, const Page &copy, const RecoveryPlan &plan) {
	size_t i = 0;
	const LogRecordSource next = [&](LogRecord &r) {
		if (i == tail.size()) {
			return false;
		}
		Built &b = tail[i++];
		r = b.record;
		r.bytes = b.bytes.data();
		r.length = static_cast<uint16_t>(b.bytes.size());
		r.fixed_length = std::min<uint16_t>(r.fixed_length, r.length);
		return true;
	};
	const PageFetch fetch = [&](uint16_t file, uint32_t page, Page &out, bool) {
		if (file != 1 || page != 100) {
			return PageState::NotLive;
		}
		out = copy;
		return PageState::Present;
	};
	const std::function<void(uint64_t)> grow = [](uint64_t bytes) {
		if (bytes > (256ull << 20)) {
			throw FormatError("past the harness's memory");
		}
	};
	TailBounds bounds;
	bounds.first = bounds.last = At(1000000);
	RecoveredState state = RecoverRecords(next, fetch, bounds, plan, grow);
	if (!plan.allocation) {
		// Spec 090 D11 step 1.5b's property: the records kept by page and the pages redone one at a time -- the same
		// pages, byte for byte, and the same verdicts.
		MapSpill spill;
		i = 0;
		RecoveryContext ctx;
		ctx.spill = &spill;
		RecoveredState spilled;
		try {
			spilled = RecoverRecords(next, fetch, bounds, plan, grow, &ctx);
		} catch (FormatError &) {
			abort();  // recovery without the spill ended: redoing by page cannot change that
		}
		if (!spilled.pages.empty() || spilled.unrecoverable != state.unrecoverable ||
			spill.pages.size() != state.pages.size()) {
			abort();
		}
		for (const auto &p : state.pages) {
			std::vector<uint8_t> rendered;
			p.second.Render(rendered);
			auto handed = spill.pages.find(p.first);
			if (handed == spill.pages.end() || handed->second != rendered) {
				abort();
			}
		}
		// Review of #743: the same records fed as production feeds them -- through the tail's log map (the outcomes
		// from its transaction table, its pages' layouts), the units' and the allocation records only -- on the heap
		// and by page: the two the same. (Against the run above nothing is held: the map's outcomes are the whole
		// tail's, these built records may not be one.)
		LogMapBuilder builder(bounds.last);
		for (auto &b : tail) {
			LogRecord r = b.record;
			r.bytes = b.bytes.data();
			r.length = static_cast<uint16_t>(b.bytes.size());
			r.fixed_length = std::min<uint16_t>(r.fixed_length, r.length);
			builder.Add(r);
		}
		const LogMap map = builder.Finish(LogRuns());
		std::vector<size_t> fed;
		for (size_t k = 0; k < tail.size(); k++) {
			LogRecord r = tail[k].record;
			r.bytes = tail[k].bytes.data();
			r.length = static_cast<uint16_t>(tail[k].bytes.size());
			r.fixed_length = std::min<uint16_t>(r.fixed_length, r.length);
			if ((r.has_allocation_unit &&
				 (plan.units.count(r.allocation_unit) || plan.defining.count(r.allocation_unit))) ||
				IsAllocationRecord(r)) {
				fed.push_back(k);
			}
		}
		size_t j = 0;
		const LogRecordSource through_map = [&](LogRecord &r) {
			if (j == fed.size()) {
				return false;
			}
			Built &b = tail[fed[j++]];
			r = b.record;
			r.bytes = b.bytes.data();
			r.length = static_cast<uint16_t>(b.bytes.size());
			r.fixed_length = std::min<uint16_t>(r.fixed_length, r.length);
			return true;
		};
		RecoveryContext mapped;
		mapped.map = &map;
		RecoveredState heap;
		bool heap_ended = false;
		try {
			heap = RecoverRecords(through_map, fetch, bounds, plan, grow, &mapped);
		} catch (FormatError &) {
			heap_ended = true;
		}
		MapSpill by_page_spill;
		RecoveryContext by_page = mapped;
		by_page.spill = &by_page_spill;
		j = 0;
		RecoveredState paged;
		bool paged_ended = false;
		try {
			paged = RecoverRecords(through_map, fetch, bounds, plan, grow, &by_page);
		} catch (FormatError &) {
			paged_ended = true;
		}
		if (heap_ended != paged_ended) {
			abort();
		}
		if (!heap_ended) {
			if (!paged.pages.empty() || paged.unrecoverable != heap.unrecoverable ||
				by_page_spill.pages.size() != heap.pages.size()) {
				abort();
			}
			for (const auto &p : heap.pages) {
				std::vector<uint8_t> rendered;
				p.second.Render(rendered);
				auto handed = by_page_spill.pages.find(p.first);
				if (handed == by_page_spill.pages.end() || handed->second != rendered) {
					abort();
				}
			}
		}
	}
	return state;
}

static bool SameRows(std::vector<std::string> a, std::vector<std::string> b) {
	while (!a.empty() && a.back().empty()) {
		a.pop_back();
	}
	while (!b.empty() && b.back().empty()) {
		b.pop_back();
	}
	return a == b;
}

// Bit 4: a heap's records made consistent with the page (each applied to a scratch model first), one transaction open
// at LastLSN: redo then undo must give back the page as copied.
static void RedoUndoProperty(const Page &copy, const uint8_t *p, const uint8_t *end) {
	RecoveredPage original;
	try {
		original = RecoveredPage::FromCopy(copy);
	} catch (FormatError &) {
		return;
	}
	RecoveredPage scratch = original;
	RecoveryPlan plan;
	plan.units[UNIT].kind = RecoveryUnit::Kind::Heap;
	std::vector<Built> tail;
	auto add = [&](uint8_t op, uint16_t slot, std::vector<uint8_t> bytes) {
		Built b;
		b.bytes = std::move(bytes);
		LogRecord &r = b.record;
		r.lsn = At(static_cast<uint32_t>(tail.size() + 1));
		r.op = op;
		r.transaction = 1;
		r.fixed_length = 62;
		if (op < 0x80) {
			r.context = 0x01;
			r.has_page = r.has_slot = r.has_allocation_unit = true;
			r.file = 1;
			r.page = 100;
			r.slot = slot;
			r.allocation_unit = UNIT;
		}
		tail.push_back(std::move(b));
		return &tail.back().record;
	};
	add(0x80, 0, RowBytes({}));
	for (uint32_t i = 0; i < 64 && end - p >= 4; i++) {
		const uint8_t kind = p[0] % 3, slot = p[1], offset = p[2];
		const size_t n = std::min<size_t>(p[3], static_cast<size_t>(end - p - 4));
		const std::vector<uint8_t> data(p + 4, p + 4 + n);
		p += 4 + n;
		std::vector<uint8_t> bytes;
		uint8_t op = 0;
		if (kind == 0) {
			if ((slot < scratch.slots.size() && !scratch.slots[slot].empty()) || data.empty()) {
				continue;
			}
			op = 0x02;
			bytes = RowBytes({data});
		} else if (slot >= scratch.slots.size() || scratch.slots[slot].empty()) {
			continue;
		} else if (kind == 1) {
			const std::string &rec = scratch.slots[slot];
			op = 0x03;
			bytes = RowBytes({std::vector<uint8_t>(rec.begin(), rec.end())});
		} else {
			const std::string &rec = scratch.slots[slot];
			const size_t at = offset % (rec.size() + 1);
			const size_t replaced = std::min<size_t>(n, rec.size() - at);
			op = 0x04;
			bytes = RowBytes({std::vector<uint8_t>(rec.begin() + at, rec.begin() + at + replaced), data},
							 static_cast<uint16_t>(at), static_cast<uint16_t>(replaced));
		}
		LogRecord *r = add(op, slot, bytes);
		r->bytes = tail.back().bytes.data();
		r->length = static_cast<uint16_t>(tail.back().bytes.size());
		try {
			RedoRowRecord(scratch, *r, plan.units[UNIT]);
		} catch (FormatError &) {
			tail.pop_back();  // not consistent with the page: left out
		}
	}
	Page base = copy;
	base.header.lsn = Lsn();  // every record redone
	RecoveredState state;
	try {
		state = Recover(tail, base, plan);
	} catch (FormatError &) {
		return;
	}
	if (!state.unrecoverable.empty()) {
		return;
	}
	auto it = state.pages.find(RecoveredState::PageKey(1, 100));
	if (it != state.pages.end() && !SameRows(it->second.slots, original.slots)) {
		__builtin_trap();  // redo then undo did not give back the page as copied
	}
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
		unit.key.emplace_back();
		unit.key[0].offset = 4;
		unit.key[0].length = 4;
		unit.key[0].order = 's';
		if (options & 0x80) {
			// A nullable key (#724's fourth review): its NULL flag read from the null bitmap beside its bytes.
			unit.key[0].null_bit = 1;
		}
		break;
	case 2:
		unit.kind = RecoveryUnit::Kind::Lob;
		break;
	default:
		unit.kind = RecoveryUnit::Kind::Clustered;
		if (options & 0x80) {
			// Spec 090 PR 4a: keyed by variable columns -- a nullable varbinary (the record's second variable column,
			// descending, zero-padded order) and a uniquifier (its first) -- and a bit (at 4, bit 1).
			unit.key.resize(3);
			unit.key[0].offset = -2;
			unit.key[0].null_bit = 2;
			unit.key[0].descending = true;
			unit.key[0].order = 'p';
			unit.key[1].offset = 4;
			unit.key[1].length = 1;
			unit.key[1].bit_column = true;
			unit.key[1].bit_position = 1;
			unit.key[1].order = 'u';
			unit.key[2].offset = -1;
			unit.key[2].uniquifier = true;
			unit.key[2].order = 'u';
		}
		break;
	}
	if ((options & 0x20) && (options & 3) <= 1) {
		// Spec 090 PR 4b: a ROW-compressed rowset's in-row unit -- a heap, or clustered on an int k (CD index 0) beside
		// an int v -- whose keys are read through 086's CdRow, as PlanRecovery lays it out.
		unit.cd = true;
		if ((options & 3) == 1) {
			auto layout = std::make_shared<RowsetLayout>();
			layout->table = "dbo.f";
			layout->compression = 1;
			PhysicalColumn k, v;
			k.name = "k";
			k.xtype = XTYPE_INT;
			k.offset = -1;
			k.null_bit = 1;
			k.ordkey = 1;
			k.status = (options & 0x80) ? 0 : 0x80;
			v.name = "v";
			v.xtype = XTYPE_INT;
			v.offset = -2;
			v.null_bit = 2;
			v.status = 0x80;
			layout->columns = {k, v};
			auto key_layout = std::make_shared<RowsetLayout>(*layout);
			key_layout->columns.resize(1);
			unit.layout = layout;
			unit.key_layout = key_layout;
			unit.key[0].offset = 1;
			unit.key[0].index = 0;
		}
	}
	const bool undo = (options & 4) != 0;
	if (options & 0x10) {
		RedoUndoProperty(copy, p, end);
		return 0;
	}
	if (options & 0x08) {
		// The records as a tail through RecoverRecords: a catalog unit defining the unit, the unit itself.
		RecoveryPlan plan;
		plan.units[UNIT] = unit;
		plan.defining[CATALOG_UNIT].id = (options & 0x20) ? DefiningUnit::Id::Rowset : DefiningUnit::Id::AllocationUnit;
		plan.defining[CATALOG_UNIT].table = "sysallocunits";
		if (options & 0x40) {
			// Pass 1 (spec 090 PR 2): the IAM pages' bits (SET_BITS in context 0x0a) and the unit keyed as
			// sysallocunits, whose ROOT_CHANGE is rewritten into a MODIFY_ROW.
			plan.allocation = true;
			RecoveryUnit &u = plan.units[UNIT];
			u = RecoveryUnit();
			u.kind = RecoveryUnit::Kind::Clustered;
			u.key.assign(1, RecoveryKeyColumn());
			u.key[0].offset = 4;
			u.key[0].length = 8;
			u.key[0].order = 's';
			u.table = "sys.sysallocunits";
		}
		std::vector<Built> tail;
		for (uint32_t i = 0; i < 256 && p < end; i++) {
			const size_t n = std::min<size_t>(Take16(p, end), static_cast<size_t>(end - p));
			if (n < 8) {
				break;
			}
			const uint8_t *r = p;
			p += n;
			Built b;
			b.bytes.assign(r + 8, r + n);
			LogRecord &record = b.record;
			record.lsn = At(i + 1);
			record.op = r[0];
			record.context = r[1];
			record.transaction = r[6];
			const uint8_t flags = r[7];
			record.flags = (flags & 1) ? LogRecord::COMPENSATION : 0;
			record.previous = At(i > (flags >> 4) ? i - (flags >> 4) : 0);
			record.has_page = record.has_slot = true;
			record.file = 1;
			record.page = (flags & 2) ? 1 : (flags & 8) ? 101 : 100;
			record.slot = static_cast<uint16_t>(r[2] | (r[3] << 8));
			record.has_allocation_unit = true;
			record.allocation_unit = (flags & 4) ? CATALOG_UNIT : UNIT;
			record.fixed_length = static_cast<uint16_t>(r[4] | (r[5] << 8));
			tail.push_back(std::move(b));
		}
		try {
			RecoveredState state = Recover(tail, copy, plan);
			std::vector<uint8_t> rendered;
			for (const auto &pg : state.pages) {
				g_sink += pg.second.Render(rendered) ? rendered.size() : 1;
			}
			g_sink += state.allocated.size() + state.owner.size() + state.unrecoverable.size();
		} catch (FormatError &) {
		}
		return 0;
	}

	RecoveredPage page;
	try {
		page = RecoveredPage::FromCopy(copy, unit.cd);
	} catch (FormatError &) {
		return 0;  // a slot pointing at a record that does not read: refused
	}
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
		if (unit.cd && !unit.key.empty()) {
			// Every element read as a CD row's key and as a CD key element: never past it, whatever it holds.
			try {
				for (const auto &e : RowLogElements(record, "a fuzzed row record")) {
					const std::string bytes(reinterpret_cast<const char *>(e.data), e.length);
					g_sink += RecoveryKeyOf(unit, bytes).size() + RecoveryIndexKey(unit, e.data, e.length).size();
				}
			} catch (FormatError &) {
			}
		}
		g_sink += page.slots.size();
	}

	std::vector<uint8_t> rendered;
	if (page.Render(rendered)) {
		Page back;
		back.bytes = rendered;
		back.header = ReadPageHeader(back.bytes.data());
		try {
			const RecoveredPage again = RecoveredPage::FromCopy(back, unit.cd);
			g_sink += again.slots.size() + again.MemoryBytes();
		} catch (FormatError &) {
			// a record the records applied made that does not read back: refused on the way in, not a crash
		}
		for (uint16_t s = 0; s < back.header.slot_count; s++) {
			const size_t at = PAGE_SIZE - 2 - 2 * static_cast<size_t>(s);
			g_sink += StoredRecordLength(rendered.data(), back.header.slot_count,
										 static_cast<uint16_t>(rendered[at] | (rendered[at + 1] << 8)), unit.cd);
		}
	}
	return 0;
}
