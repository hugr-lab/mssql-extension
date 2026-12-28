// Spec 090 restore mode: a backup's own log tail redone over its page copies, then its open transactions undone
// (backup_recovery). The page model's round trip (a copy's page read into it and rendered back holds the same
// records); one row record redone or undone over a built page (RedoRowRecord, UndoRowRecord), each operation and
// context of D2; and recovery of the committed fixtures whose tail changes rows -- open_tail (one transaction held
// open across a full), tail_window (changes at known points of the copy) -- each table of which the oracle lane
// compares with a RESTORE row for row (compare_rows.sh RECOVERY).

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "backup/backup_boot.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_cd_record.hpp"
#include "backup/backup_fuzzy.hpp"
#include "backup/backup_iam.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_page_spill.hpp"
#include "backup/backup_record.hpp"
#include "backup/backup_recovery.hpp"
#include "backup/backup_system_tables.hpp"
#include "duckdb.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_extension.hpp"

using namespace duckdb;
using namespace duckdb::mssql::backup;

static int failures = 0;

static constexpr uint8_t MODIFY_HEADER = 0x05;

static void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	failures += ok ? 0 : 1;
}

// ---------------------------------------------------------------- built pages and records
typedef std::vector<uint8_t> Bytes;

static void Put16(Bytes &b, size_t at, uint16_t v) {
	b[at] = static_cast<uint8_t>(v);
	b[at + 1] = static_cast<uint8_t>(v >> 8);
}

static Bytes Four(uint32_t v) {
	Bytes b(4);
	std::memcpy(b.data(), &v, 4);
	return b;
}

//! A FixedVar record of one int column (a null bitmap, the int at 4).
static std::string IntRow(uint32_t v) {
	std::string r("\x10\x00\x08\x00\x00\x00\x00\x00\x01\x00\x00", 11);
	std::memcpy(&r[4], &v, 4);
	return r;
}

//! IntRow's record with its int NULL: the null bitmap's bit set, the int's bytes zeros.
static std::string NullIntRow() {
	std::string r = IntRow(0);
	r[10] = 0x01;
	return r;
}

static Bytes AsBytes(const std::string &s) {
	return Bytes(s.begin(), s.end());
}

//! A key column of a fixed offset and length, ordered as `order` (RecoveryKeyColumn::order).
static RecoveryKeyColumn FixedKey(int16_t offset, uint16_t length, char order, uint16_t null_bit = 0) {
	RecoveryKeyColumn c;
	c.offset = offset;
	c.length = length;
	c.order = order;
	c.null_bit = null_bit;
	return c;
}

//! A clustered modify's key element: 0x16, the int key, its column count and null bitmap.
static Bytes KeyElement(uint32_t v) {
	Bytes k = {0x16};
	const Bytes f = Four(v);
	k.insert(k.end(), f.begin(), f.end());
	k.insert(k.end(), {0x01, 0x00, 0x00});
	return k;
}

//! A row log record's bytes: a fixed part of 62 bytes (MODIFY_ROW's offset @56 and size @58, DELETE_SPLIT's row
//! count @54), then its elements (a u16 count, the u16 lengths, each element 4-aligned).
struct BuiltRecord {
	Bytes bytes;
	LogRecord record;
};

static BuiltRecord Row(uint8_t op, uint8_t context, uint16_t slot, const std::vector<Bytes> &elements,
					   uint16_t offset = 0, uint16_t size = 0, uint16_t split_rows = 0) {
	BuiltRecord b;
	b.bytes.assign(62, 0);
	Put16(b.bytes, 54, split_rows);
	Put16(b.bytes, 56, offset);
	Put16(b.bytes, 58, size);
	Bytes counts(2 + 2 * elements.size(), 0);
	Put16(counts, 0, static_cast<uint16_t>(elements.size()));
	for (size_t i = 0; i < elements.size(); i++) {
		Put16(counts, 2 + 2 * i, static_cast<uint16_t>(elements[i].size()));
	}
	b.bytes.insert(b.bytes.end(), counts.begin(), counts.end());
	while (b.bytes.size() % 4) {
		b.bytes.push_back(0);
	}
	for (const auto &e : elements) {
		b.bytes.insert(b.bytes.end(), e.begin(), e.end());
		while (b.bytes.size() % 4) {
			b.bytes.push_back(0);
		}
	}
	LogRecord &r = b.record;
	r.op = op;
	r.context = context;
	r.has_page = true;
	r.has_slot = true;
	r.file = 1;
	r.page = 100;
	r.slot = slot;
	r.has_allocation_unit = true;
	r.allocation_unit = 0x0100000000640000ull;
	r.fixed_length = 62;
	return b;
}

//! Applies `b` (its bytes kept alive here); the FormatError's message, or "" when it applied.
static std::string Redo(RecoveredPage &p, BuiltRecord b, const RecoveryUnit &u) {
	b.record.bytes = b.bytes.data();
	b.record.length = static_cast<uint16_t>(b.bytes.size());
	try {
		RedoRowRecord(p, b.record, u);
		return std::string();
	} catch (FormatError &e) {
		return e.what();
	}
}

static std::string Undo(RecoveredPage &p, BuiltRecord b) {
	b.record.bytes = b.bytes.data();
	b.record.length = static_cast<uint16_t>(b.bytes.size());
	try {
		UndoRowRecord(p, b.record);
		return std::string();
	} catch (FormatError &e) {
		return e.what();
	}
}

static uint32_t IntOf(const std::string &rec) {
	uint32_t v = 0;
	if (rec.size() >= 8) {
		std::memcpy(&v, rec.data() + 4, 4);
	}
	return v;
}

//! The page's slots as their ints, "-" an empty slot, a ghost marked "g".
static std::string Ints(const RecoveredPage &p) {
	std::string out;
	for (const auto &s : p.slots) {
		out += (out.empty() ? "" : ",") +
			   (s.empty() ? std::string("-")
						  : std::to_string(IntOf(s)) + (((s[0] >> 1) & 7) == RECORD_GHOST_DATA ? "g" : ""));
	}
	return out;
}

static RecoveredPage DataPage(const std::vector<std::string> &rows) {
	RecoveredPage p = RecoveredPage::Formatted(PagePointer{100, 1}, 0x0100000000640000ull, 1, Lsn());
	p.slots = rows;
	return p;
}

static void RecordChecks() {
	constexpr uint8_t HEAP = 0x01, CLUSTERED = 0x02, TEXT_MIX = 0x05, GHOST = 0x13;
	RecoveryUnit heap;
	RecoveryUnit clustered;
	clustered.kind = RecoveryUnit::Kind::Clustered;
	clustered.key.push_back(FixedKey(4, 4, 's'));
	const Bytes lock = Four(0);

	std::cout << "Redo of one record over a heap page" << std::endl;
	{
		RecoveredPage p = DataPage({});
		Check(Redo(p, Row(log_op::INSERT_ROWS, HEAP, 0, {AsBytes(IntRow(1))}), heap).empty() &&
				  Redo(p, Row(log_op::INSERT_ROWS, HEAP, 2, {AsBytes(IntRow(3))}), heap).empty() && Ints(p) == "1,-,3",
			  "a heap's insert sets its slot, those between empty: " + Ints(p));
		Check(Redo(p, Row(log_op::MODIFY_ROW, HEAP, 0, {Four(1), Four(7)}, 4, 4), heap).empty() && Ints(p) == "7,-,3",
			  "a MODIFY_ROW rewrites the bytes at its offset: " + Ints(p));
		// A compensation record logs no before image: its size field, not the image, says how many bytes it replaces
		// (E6§5).
		Check(Redo(p, Row(log_op::MODIFY_ROW, HEAP, 0, {Bytes(), Four(8)}, 4, 4), heap).empty() && Ints(p) == "8,-,3",
			  "a compensation's MODIFY_ROW replaces `size` bytes: " + Ints(p));
		Check(Redo(p, Row(log_op::DELETE_ROWS, HEAP, 2, {AsBytes(IntRow(3))}), heap).empty() && Ints(p) == "8,-,-",
			  "a heap's delete empties its slot (the row's place kept): " + Ints(p));
		Check(!Redo(p, Row(log_op::DELETE_ROWS, HEAP, 1, {AsBytes(IntRow(3))}), heap).empty(),
			  "a delete of an empty slot is refused");
		Check(!Redo(p, Row(log_op::MODIFY_ROW, HEAP, 0, {Four(0), Four(0)}, 9, 4), heap).empty(),
			  "a modify past the record is refused");
		std::vector<uint8_t> rendered;
		Check(p.Render(rendered) && rendered[22] == 3 && rendered[8190 - 2] == 0 && rendered[8191 - 2] == 0,
			  "rendered: three slots, the empty ones at offset 0");
		// A heap insert names its slot: one past a page's slot array (a damaged tail) is refused, so no page of 65,536
		// slots is made; a model holding more slots than a page does not render (found by fuzz_backup_recovery: the
		// slot array was written past the page).
		Check(!Redo(p, Row(log_op::INSERT_ROWS, HEAP, 5000, {AsBytes(IntRow(4))}), heap).empty(),
			  "a heap insert past a page's slot array is refused");
		RecoveredPage many = DataPage({IntRow(1)});
		many.slots.resize(5001);
		many.slots[5000] = IntRow(2);
		Check(!many.Render(rendered), "a page of 5001 slots, empty ones but two, does not render");
		many.slots[5000].clear();
		Check(many.Render(rendered) && rendered[22] == 1 && rendered[23] == 0,
			  "with its last slots empty it renders without them, as the server gives them back");
	}

	std::cout << "Redo of one record over a clustered page" << std::endl;
	{
		RecoveredPage p = DataPage({IntRow(1), IntRow(3)});
		Check(Redo(p, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(IntRow(2)), Bytes(), lock}), clustered).empty() &&
				  Ints(p) == "1,2,3",
			  "a clustered insert shifts the slots after it: " + Ints(p));
		Check(
			Redo(p, Row(log_op::DELETE_ROWS, GHOST, 0, {AsBytes(IntRow(1))}), clustered).empty() && Ints(p) == "1g,2,3",
			"a delete in MARK_AS_GHOST ghosts the row in place: " + Ints(p));
		Check(Redo(p, Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(IntRow(1)), Bytes(), lock}), clustered).empty() &&
				  Ints(p) == "1,2,3",
			  "an insert over the row's own ghost replaces it (a ghosting delete compensated): " + Ints(p));
		Bytes offsets(4, 0), lengths(2, 0);
		Put16(offsets, 0, 4);
		Put16(lengths, 0, 4);
		Check(Redo(p,
				   Row(log_op::MODIFY_COLUMNS, CLUSTERED, 1,
					   {offsets, lengths, KeyElement(2), Bytes(), Four(2), Four(9)}),
				   clustered)
					  .empty() &&
				  Ints(p) == "1,9,3",
			  "a MODIFY_COLUMNS writes each range's after image: " + Ints(p));
		Check(Redo(p, Row(log_op::DELETE_SPLIT, CLUSTERED, 1, {}, 0, 0, 2), clustered).empty() && Ints(p) == "1",
			  "a split's delete removes its rows from the slot on: " + Ints(p));
		Check(
			Redo(p, Row(log_op::DELETE_ROWS, CLUSTERED, 0, {AsBytes(IntRow(1))}), clustered).empty() && p.slots.empty(),
			"a clustered delete (not ghosting) removes the slot");
		Check(!Redo(p, Row(log_op::INSERT_ROWS, CLUSTERED, 3, {AsBytes(IntRow(4)), Bytes(), lock}), clustered).empty(),
			  "a clustered insert past the slots is refused");
	}

	std::cout << "FORMAT_PAGE" << std::endl;
	{
		// The last page of a bulk load: logged as its head (header and records) and its slot array.
		Bytes image(8192, 0);
		image[0] = 1;
		image[1] = 1;
		Put16(image, 22, 1);
		const std::string row = IntRow(5);
		std::memcpy(&image[96], row.data(), row.size());
		Put16(image, 8190, 96);
		const Bytes head(image.begin(), image.begin() + 96 + 11), slots(image.end() - 2, image.end());
		RecoveredPage p;
		p.id = PagePointer{100, 1};
		Check(Redo(p, Row(log_op::FORMAT_PAGE, HEAP, 0xFFFF, {head, slots}), heap).empty() && Ints(p) == "5" &&
				  p.formatted && p.id.page == 100,
			  "a page laid out from its image's head and slot array holds its records: " + Ints(p));
		RecoveredPage whole;
		whole.id = PagePointer{100, 1};
		Check(Redo(whole, Row(log_op::FORMAT_PAGE, HEAP, 0xFFFF, {image}), heap).empty() && Ints(whole) == "5",
			  "a page laid out from its whole image: " + Ints(whole));
		RecoveredPage lob;
		lob.id = PagePointer{100, 1};
		Check(Redo(lob, Row(log_op::FORMAT_PAGE, TEXT_MIX, 0xFFFF, {}), heap).empty() && lob.header[1] == 3 &&
				  lob.slots.empty(),
			  "a FORMAT_PAGE with no image lays a TEXT_MIX page out empty, of type 3");
		// A slot array that does not match the header's slot count is an image of a form not known: refused, never laid
		// out empty (its rows would be dropped; review of #724).
		RecoveredPage odd;
		odd.id = PagePointer{100, 1};
		const Bytes wrong(4, 0);
		Check(!Redo(odd, Row(log_op::FORMAT_PAGE, HEAP, 0xFFFF, {head, wrong}), heap).empty(),
			  "a head whose slot array is not the header's count's is refused");
	}

	std::cout << "Physical undo over a heap page" << std::endl;
	{
		RecoveredPage p = DataPage({IntRow(1), IntRow(9)});
		Check(Undo(p, Row(log_op::INSERT_ROWS, HEAP, 1, {AsBytes(IntRow(9))})).empty() && Ints(p) == "1,-",
			  "an insert undone empties its slot: " + Ints(p));
		Check(Undo(p, Row(log_op::DELETE_ROWS, HEAP, 2, {AsBytes(IntRow(4))})).empty() && Ints(p) == "1,-,4",
			  "a delete undone puts its before image back: " + Ints(p));
		Check(Undo(p, Row(log_op::MODIFY_ROW, HEAP, 0, {Four(0), Four(1)}, 4, 4)).empty() && Ints(p) == "0,-,4",
			  "a modify undone writes its before image: " + Ints(p));
		Check(!Undo(p, Row(log_op::MODIFY_ROW, HEAP, 1, {Four(0), Four(1)}, 4, 4)).empty(),
			  "a modify undone on an empty slot is refused");
	}

	std::cout << "A page's header changed, a bulk operation's page laid out (spec 090 D12, C2a)" << std::endl;
	{
		// MODIFY_HEADER (op 0x05): the bytes after (its second element) at the header offset @56 -- a type (1), a next
		// page (16) --, the page's rows untouched; a pair that does not match, or bytes past the header, refused.
		RecoveredPage p = DataPage({IntRow(1)});
		Check(Redo(p, Row(MODIFY_HEADER, HEAP, 0, {Bytes{0x01}, Bytes{0x13}}, 1), heap).empty() && p.header[1] == 0x13,
			  "a page's type set (a shrink's old place, 0x13)");
		const Bytes next = {0x2a, 0, 0, 0, 1, 0};
		Check(Redo(p, Row(MODIFY_HEADER, HEAP, 0, {Bytes(6, 0), next}, 16), heap).empty() && p.header[16] == 0x2a &&
				  p.header[20] == 1,
			  "a page's next pointer set (its six bytes)");
		Check(Redo(p, Row(MODIFY_HEADER, HEAP, 0, {Bytes{1}, Bytes{2, 3}}, 1), heap).find("do not pair") !=
				  std::string::npos,
			  "bytes before and after of two lengths refused");
		Check(Redo(p, Row(MODIFY_HEADER, HEAP, 0, {Bytes{0, 0}, Bytes{1, 1}}, 95), heap).find("past the page header") !=
				  std::string::npos,
			  "bytes past the 96-byte header refused");
		for (uint16_t identity : {6, 24, 32, 40}) {
			Check(Redo(p, Row(MODIFY_HEADER, HEAP, 0, {Bytes{0, 0}, Bytes{1, 1}}, identity), heap)
						  .find("the page's identity") != std::string::npos,
				  "a change of the page's identity at offset " + std::to_string(identity) + " refused");
		}
		Check(Ints(p) == "1", "its rows untouched: " + Ints(p));

		// A bulk operation's page (LCX_BULK_OPERATION_PAGE, 0x1d): its FORMAT_PAGE of no image lays out an empty data
		// page; its rows are inserted in its unit's context, its type then set by a MODIFY_HEADER.
		RecoveredPage b = DataPage({IntRow(9)});
		Check(Redo(b, Row(log_op::FORMAT_PAGE, 0x1d, 0, {}), heap).empty() && b.slots.empty() && b.header[1] == 1,
			  "a bulk operation's page laid out empty, a data page");
		Check(Redo(b, Row(log_op::INSERT_ROWS, HEAP, 0, {AsBytes(IntRow(5))}), heap).empty() &&
				  Redo(b, Row(MODIFY_HEADER, 0x1d, 0, {Bytes{0x01}, Bytes{0x01}}, 1), heap).empty() && Ints(b) == "5",
			  "its rows inserted, its type set: " + Ints(b));

		// REORGANIZE's page (LCX_UNLINKED_REORG_PAGE, 0x1c): laid out as one of no table's rows (type 0x13), made a
		// data page, a page's rows moved to it.
		RecoveredPage m = DataPage({IntRow(9)});
		Check(
			Redo(m, Row(log_op::FORMAT_PAGE, 0x1c, 0, {}), clustered).empty() && m.slots.empty() && m.header[1] == 0x13,
			"a REORGANIZE's page laid out empty, no data page");
		Check(Redo(m, Row(MODIFY_HEADER, 0x1c, 0, {Bytes{0x13}, Bytes{0x01}}, 1), clustered).empty() &&
				  Redo(m, Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(IntRow(5))}), clustered).empty() &&
				  m.header[1] == 1 && Ints(m) == "5",
			  "made a data page, its rows inserted: " + Ints(m));
		Check(Undo(m, Row(MODIFY_HEADER, HEAP, 0, {Bytes{0x13}, Bytes{0x01}}, 1)).empty() && m.header[1] == 0x13,
			  "the change of its type undone");
	}

	std::cout << "Redo under row versioning: a heap's delete leaves a version ghost" << std::endl;
	{
		auto leaves = [&](BuiltRecord b) {
			b.bytes[59] = 0x04;
			return b;
		};
		// What the ghost cleanup's own delete logs: the 15-byte ghost.
		Bytes ghost_row(15, 0);
		ghost_row[0] = 0x4E;
		for (const bool cd : {false, true}) {
			RecoveryUnit unit;
			unit.cd = cd;
			RecoveredPage p = DataPage({IntRow(1), IntRow(2)});
			p.cd = cd;
			Bytes taken = ghost_row;
			taken[0] = cd ? 0x07 : 0x4E;
			const std::string form = cd ? " (ROW)" : "";
			Check(Redo(p, leaves(Row(log_op::DELETE_ROWS, HEAP, 0, {AsBytes(IntRow(1)), lock})), unit).empty() &&
					  p.slots[0].size() == 15 && static_cast<uint8_t>(p.slots[0][0]) == (cd ? 0x07 : 0x4E),
				  "a delete that leaves its ghost" + form);
			std::vector<uint8_t> rendered;
			Check(p.Render(rendered), "the page with it is laid out" + form);
			Check(Redo(p, Row(log_op::DELETE_ROWS, HEAP, 0, {taken, lock}), unit).empty() && p.slots[0].empty(),
				  "the ghost cleanup's delete takes it" + form);
			Check(!Redo(p, Row(log_op::DELETE_ROWS, HEAP, 0, {taken, lock}), unit).empty(),
				  "a delete of an empty slot is refused still" + form);
		}
		RecoveredPage p = DataPage({IntRow(1), IntRow(2)});
		Check(Redo(p, leaves(Row(log_op::DELETE_ROWS, HEAP, 1, {AsBytes(IntRow(2)), lock})), heap).empty() &&
				  Undo(p, leaves(Row(log_op::DELETE_ROWS, HEAP, 1, {AsBytes(IntRow(2)), lock}))).empty() &&
				  Ints(p) == "1,2",
			  "such a delete undone: " + Ints(p));

		// A PAGE heap's MODIFY_ROW of byte 61 0x00 is a rollback's compensation, no other record's.
		RecoveryUnit paged;
		paged.cd = paged.paged = true;
		RecoveredPage q = DataPage({IntRow(1)});
		BuiltRecord put_back = Row(log_op::MODIFY_ROW, HEAP, 0, {Bytes(), AsBytes(IntRow(3))}, 0, 0);
		Put16(put_back.bytes, 58, static_cast<uint16_t>(IntRow(1).size()));
		Check(!Redo(q, put_back, paged).empty() && Ints(q) == "1", "a PAGE heap's modify of byte 61 0x00 refused");
		put_back.record.flags = LogRecord::COMPENSATION;
		Check(Redo(q, put_back, paged).empty() && Ints(q) == "3", "a compensation's taken: " + Ints(q));
	}
}

// ---------------------------------------------------------------- the committed fixtures
struct Outcome {
	RecoveredState state;
	std::map<uint64_t, std::string> guarded;
	std::map<uint64_t, std::string> table_of;
	size_t units = 0;
	std::string error;
};

static Outcome Recover(ClientContext &context, const std::string &path) {
	Outcome out;
	try {
		auto headers = OpenBackupHeaders(context, std::vector<std::string>{path});
		auto pages = OpenBackupPages(context, *headers);
		const PageStore &store = *pages->store;
		Page boot;
		store.ReadLive(1, 9, boot, "the test");
		const BootstrapTables bootstrap = ReadBootstrapTables(store, ReadBootPage(boot));
		const CatalogModel model = BuildCatalogModel(store, bootstrap);
		RecoveryPlan plan = PlanRecovery(model);
		out.units = plan.units.size();
		out.guarded = plan.guarded;
		for (const auto &u : plan.units) {
			out.table_of[u.first] = u.second.table;
		}
		const auto &family = *headers->families.front();
		const auto &set = headers->Set();
		LogTailReader tail(family.Stream(), family.layout, LogBlockHeaderBytes(set.software_major));
		LogTailCursor cursor(tail);
		TailBounds bounds;
		bounds.first = set.first_lsn;
		bounds.last = set.last_lsn;
		bounds.checkpoint = set.checkpoint_lsn;
		out.state = RecoverTail(store, cursor, bounds, plan, nullptr);
	} catch (std::exception &e) {
		out.error = e.what();
	}
	return out;
}

static std::string Stats(const Outcome &o) {
	return std::to_string(o.units) + " units, " + std::to_string(o.state.redone) + " records redone, " +
		   std::to_string(o.state.undone) + " undone, " + std::to_string(o.state.open_transactions) + " open, " +
		   std::to_string(o.state.pages.size()) + " pages" + (o.error.empty() ? "" : ": " + o.error);
}

// Spec 090 D11: every record of a tail read again at its LSN through the runs its first pass recorded, through the
// family's stream as the reader opens it (a plain file, an XPRESS or a ZSTD container).
static void PositionChecks(ClientContext &context, const std::string &path) {
	auto headers = OpenBackupHeaders(context, std::vector<std::string>{path});
	const auto &family = *headers->families.front();
	const size_t header = LogBlockHeaderBytes(headers->Set().software_major);
	LogTailReader tail(family.Stream(), family.layout, header);
	LogTailCursor cursor(tail);
	std::vector<std::pair<Lsn, std::string>> seen;
	LogRecord r;
	while (cursor.Next(r)) {
		seen.emplace_back(r.lsn, std::string(reinterpret_cast<const char *>(r.bytes), r.length));
	}
	const LogRuns &runs = cursor.Runs();
	size_t same = 0;
	std::vector<uint8_t> block;
	LogRecord again;
	for (const auto &s : seen) {
		if (ReadLogRecordAt(family.Stream(), runs, header, s.first, block, again) &&
			std::string(reinterpret_cast<const char *>(again.bytes), again.length) == s.second &&
			again.lsn.vlf == s.first.vlf && again.lsn.block == s.first.block && again.lsn.slot == s.first.slot) {
			same++;
		}
	}
	Check(!seen.empty() && same == seen.size(),
		  path + ": " + std::to_string(same) + " of " + std::to_string(seen.size()) +
			  " records read again at their LSNs through " + std::to_string(runs.Runs().size()) + " runs");
}

// Spec 090 D11: the log map the summary's pass builds -- each unit's records read again through its spans, the same
// as the sequential pass gives them; the transaction table's open ones the summary's.
// `idle` where the tail may hold its checkpoint's records only, of no unit.
static void MapChecks(ClientContext &context, const std::string &path, bool idle) {
	auto headers = OpenBackupHeaders(context, std::vector<std::string>{path});
	const auto &family = *headers->families.front();
	const auto &set = headers->Set();
	const size_t header = LogBlockHeaderBytes(set.software_major);
	LogTailReader tail(family.Stream(), family.layout, header);
	std::map<uint64_t, std::vector<std::string>> by_unit;
	tail.ForEach([&](const LogRecord &r) {
		if (r.has_allocation_unit && r.has_page) {
			by_unit[r.allocation_unit].push_back(r.lsn.ToDecimal());
		}
	});
	LogMap map;
	const FuzzySummary summary =
		SummarizeLogTail(tail, set.first_lsn, set.last_lsn, set.checkpoint_lsn, std::function<void(uint64_t)>(), &map);
	size_t same = 0, spans = 0;
	for (const auto &u : by_unit) {
		std::vector<std::string> again;
		ForEachUnitRecord(family.Stream(), map, header, u.first,
						  [&](const LogRecord &r) { again.push_back(r.lsn.ToDecimal()); });
		same += again == u.second;
		spans += map.units.count(u.first) ? map.units.at(u.first).spans.size() : 0;
	}
	uint32_t open = 0;
	for (const auto &t : map.transactions) {
		open += t.second.Open() && !t.second.begin.IsZero();
	}
	Check(
		map.records != 0 && (idle || !by_unit.empty()) && same == by_unit.size() && map.units.size() == by_unit.size(),
		path + ": " + std::to_string(same) + " of " + std::to_string(by_unit.size()) +
			" units' records read again through their " + std::to_string(spans) + " spans (" +
			std::to_string(map.records) + " records, " + std::to_string(map.transactions.size()) +
			" transactions, the map " + std::to_string(map.MemoryBytes()) + " bytes)");
	Check(open == summary.open_transactions, path + ": the map's open transactions are the summary's (" +
												 std::to_string(open) + ", " +
												 std::to_string(summary.open_transactions) + ")");
}

// Spec 090 D11: a pass of recovery fed through the log map -- its units' records and the allocation records, merged by
// LSN, the outcomes from the transaction table -- gives what the same pass over the whole tail gives.
static std::string Differs(const RecoveredState &a, const RecoveredState &b) {
	if (a.unrecoverable != b.unrecoverable) {
		return "unrecoverable: " + std::to_string(a.unrecoverable.size()) + " vs " +
			   std::to_string(b.unrecoverable.size()) +
			   (a.unrecoverable.empty() ? "" : " (" + a.unrecoverable.begin()->second + ")") +
			   (b.unrecoverable.empty() ? "" : " (" + b.unrecoverable.begin()->second + ")");
	}
	if (a.pages.size() != b.pages.size()) {
		return "pages: " + std::to_string(a.pages.size()) + " vs " + std::to_string(b.pages.size());
	}
	std::vector<uint8_t> x, y;
	for (const auto &p : a.pages) {
		auto q = b.pages.find(p.first);
		if (q == b.pages.end() || p.second.Render(x) != q->second.Render(y) || x != y) {
			return "page " + std::to_string(p.first >> 32) + ":" + std::to_string(static_cast<uint32_t>(p.first));
		}
	}
	if (a.allocated != b.allocated) {
		return "allocated";
	}
	if (a.owner != b.owner || a.laid_out_at.size() != b.laid_out_at.size() || a.rowless != b.rowless) {
		return "owner / layouts";
	}
	if (a.open_transactions != b.open_transactions || a.laid_out_iam != b.laid_out_iam) {
		return "open transactions / IAM pages laid out";
	}
	if (a.changed_guarded != b.changed_guarded) {
		return "the guarded units the tail changed";
	}
	return std::string();
}

static void MapRecoveryChecks(ClientContext &context, const std::string &path) {
	auto headers = OpenBackupHeaders(context, std::vector<std::string>{path});
	auto pages = OpenBackupPages(context, *headers);
	const PageStore &store = *pages->store;
	Page boot;
	store.ReadLive(1, 9, boot, "the test");
	const BootstrapTables bootstrap = ReadBootstrapTables(store, ReadBootPage(boot));
	const CatalogModel model = BuildCatalogModel(store, bootstrap);
	const auto &family = *headers->families.front();
	const auto &set = headers->Set();
	const size_t header = LogBlockHeaderBytes(set.software_major);
	LogTailReader tail(family.Stream(), family.layout, header);
	LogMap map;
	(void)SummarizeLogTail(tail, set.first_lsn, set.last_lsn, set.checkpoint_lsn, std::function<void(uint64_t)>(),
						   &map);
	TailBounds bounds;
	bounds.first = set.first_lsn;
	bounds.last = set.last_lsn;
	bounds.checkpoint = set.checkpoint_lsn;
	const PageFetch fetch = [&store](uint16_t file, uint32_t page, Page &out, bool whatever_allocated) {
		return whatever_allocated ? store.FetchAsCopied(file, page, out) : store.Fetch(file, page, out);
	};
	RecoveryContext ctx;
	ctx.map = &map;
	const RecoveryPlan passes[] = {PlanCatalogRecovery(model), PlanRecovery(model)};
	const char *names[] = {"pass 1 (the catalog, the allocation)", "pass 2 (the rows)"};
	for (int k = 0; k < 2; k++) {
		const RecoveryPlan &plan = passes[k];
		LogTailCursor whole(tail);
		const RecoveredState a = RecoverTail(store, whole, bounds, plan, nullptr);
		std::vector<uint64_t> units;
		for (const auto &u : plan.units) {
			if (u.first != BOOT_PAGE_UNIT) {  // as OpenedBackup::Recovered: its records come among the allocation ones
				units.push_back(u.first);
			}
		}
		for (const auto &d : plan.defining) {
			units.push_back(d.first);
		}
		for (const auto &g : plan.guarded) {
			units.push_back(g.first);
		}
		MapRecordCursor cursor(family.Stream(), map, header, units, true);
		const LogRecordSource next = [&cursor](LogRecord &r) { return cursor.Next(r); };
		const RecoveredState b = RecoverRecords(next, fetch, bounds, plan, nullptr, &ctx);
		const std::string differs = Differs(a, b);
		Check(differs.empty(), path + ": " + names[k] + " through the map as over the whole tail (" +
								   std::to_string(a.pages.size()) + " pages, " +
								   std::to_string(a.unrecoverable.size()) + " unrecoverable" +
								   (differs.empty() ? "" : "; differs: " + differs) + ")");
		if (k == 0) {
			continue;  // pass 1 keeps its pages on the heap: no spill
		}
		// Review of #743: the rows' pass through the map AND redo by page -- production's pair --, into DuckDB's
		// buffer manager (RecoverySpill, four buckets): the same pages, byte for byte, and the same verdicts.
		RecoverySpill spill(BufferManager::GetBufferManager(context),
							BufferManager::GetBufferManager(context).GetMaxMemory(), 0);
		RecoveryContext by_page = ctx;
		by_page.spill = &spill;
		MapRecordCursor again(family.Stream(), map, header, units, true);
		const LogRecordSource next_again = [&again](LogRecord &r) { return again.Next(r); };
		const RecoveredState c = RecoverRecords(next_again, fetch, bounds, plan, nullptr, &by_page);
		const auto handed = spill.Pages();
		std::string page_differs;
		std::vector<uint8_t> x, y;
		for (const auto &p : b.pages) {
			if (!p.second.Render(x) || !handed->Get(p.first, y) || x != y) {
				page_differs = " (page " + p.second.id.ToString() + ")";
				break;
			}
		}
		Check(c.pages.empty() && c.unrecoverable == b.unrecoverable && handed->Count() == b.pages.size() &&
				  page_differs.empty(),
			  path + ": the rows' pass through the map, redone by page in DuckDB's buffer manager, as on the heap (" +
				  std::to_string(handed->Count()) + " of " + std::to_string(b.pages.size()) + " pages" + page_differs +
				  ")");
	}
}

static void FixtureChecks(ClientContext &context) {
	std::cout << "Recovery through the log map (spec 090 D11)" << std::endl;
	for (const char *path :
		 {"test/data/backup/tail_window/tail_window_full.bak", "test/data/backup/open_tail/open_tail_full.bak"}) {
		MapRecoveryChecks(context, path);
	}
	{
		const char *more = std::getenv("MSSQL_TEST_BACKUP_POSITIONS");
		for (const std::string &path : StringUtil::Split(more ? more : "", ':')) {
			MapRecoveryChecks(context, path);
		}
	}
	std::cout << "A tail's log map (spec 090 D11)" << std::endl;
	for (const char *path :
		 {"test/data/backup/tail_window/tail_window_full.bak", "test/data/backup/open_tail/open_tail_full.bak"}) {
		MapChecks(context, path, false);
	}
	MapChecks(context, "test/data/backup/full_xpress.bak", true);
	{
		const char *more = std::getenv("MSSQL_TEST_BACKUP_POSITIONS");
		for (const std::string &path : StringUtil::Split(more ? more : "", ':')) {
			MapChecks(context, path, true);
		}
	}
	std::cout << "A tail's records read again at their LSNs (spec 090 D11)" << std::endl;
	for (const char *path : {"test/data/backup/tail_window/tail_window_full.bak", "test/data/backup/full_xpress.bak",
							 "test/data/backup/full_zstd.bak", "test/data/backup/open_tail/open_tail_diff.bak"}) {
		PositionChecks(context, path);
	}
	// Generated backups taken under writes (their tails long, compressed ones too), outside the repository:
	// MSSQL_TEST_BACKUP_POSITIONS, paths separated by ':'.
	const char *more = std::getenv("MSSQL_TEST_BACKUP_POSITIONS");
	for (const std::string &path : StringUtil::Split(more ? more : "", ':')) {
		PositionChecks(context, path);
	}
	std::cout << "A copy older than the tail's last layout of its page (RecoveredPages::laid_out_at)" << std::endl;
	{
		auto headers = OpenBackupHeaders(context, std::vector<std::string>{"test/data/backup/full.bak"});
		auto pages = OpenBackupPages(context, *headers);
		Page copy;
		Check(pages->store->Fetch(1, 9, copy) == PageState::Present, "the boot page is copied");
		const uint64_t key = RecoveredPages::Key(1, 9);
		RecoveredPages over;
		over.owner[key] = 1;
		Lsn later = copy.header.lsn;
		later.block++;
		over.laid_out_at[key] = later;
		const PageStore laid_out_after(pages->index, *pages->allocation, &over);
		Page out;
		Check(laid_out_after.Fetch(1, 9, out) == PageState::Pending,
			  "laid out in the tail after its copy, with no state: the copy is an earlier use's, Pending");
		over.laid_out_at[key] = copy.header.lsn;
		const PageStore laid_out_before(pages->index, *pages->allocation, &over);
		Check(laid_out_before.Fetch(1, 9, out) == PageState::Present,
			  "laid out at or before its copy's LSN: the copy holds it");
	}
	std::cout << "test/data/backup/open_tail/open_tail_full.bak" << std::endl;
	{
		const Outcome o = Recover(context, "test/data/backup/open_tail/open_tail_full.bak");
		Check(o.error.empty() && o.units == 4, "recovered: " + Stats(o));
		Check(o.state.open_transactions == 1 && o.state.undone == 20,
			  "the one transaction open at LastLSN undone, its 20 row records (open_tail_open.sql)");
		Check(o.state.unrecoverable.empty() && o.guarded.empty(), "every table recovered");
	}
	std::cout << "test/data/backup/tail_window/tail_window_full.bak" << std::endl;
	{
		const Outcome o = Recover(context, "test/data/backup/tail_window/tail_window_full.bak");
		Check(o.error.empty() && o.state.redone > 1000 && o.state.undone > 0, "recovered: " + Stats(o));
		Check(o.state.open_transactions == 1, "one transaction open at LastLSN (tw_parallel)");
		std::set<std::string> ddl;
		bool worded = true;
		for (const auto &u : o.state.unrecoverable) {
			auto t = o.table_of.find(u.first);
			ddl.insert(t == o.table_of.end() ? "?" : t->second);
			worded = worded && u.second.find("DDL in the tail") != std::string::npos;
		}
		const std::set<std::string> expected = {"dbo.open_grown",		  "dbo.open_truncated", "dbo.rebuilt",
												"dbo.rollback_truncated", "dbo.truncated",		"dbo.widened"};
		std::string names;
		for (const auto &n : ddl) {
			names += " " + n;
		}
		Check(ddl == expected && worded,
			  "unrecoverable: exactly the tables whose catalog rows the tail changed, as DDL in the tail:" + names);
		bool formatted = false;
		for (const auto &f : o.state.formatted) {
			formatted = formatted || !f.second.empty();
		}
		Check(formatted && !o.state.allocated.empty(), "pages laid out in the tail and PFS bytes the tail set, kept");
	}
}

// ---------------------------------------------------------------- recovery over built records (RecoverRecords)
// Run whole -- redo, the LSN rule, the undo of the open transactions newest first, the compensation records' skip,
// undo by key, the PFS bytes, the guards -- over a tail and copies built here (review of #724: these rested on the
// fixtures' counts alone).
static constexpr uint64_t UNIT = 0x0100000000640000ull;	 // Row()'s
static constexpr uint64_t OTHER_UNIT = 0x0100000000650000ull;
static constexpr uint64_t CATALOG_UNIT = 0x0100000000070000ull;

static Lsn At(uint32_t block) {
	Lsn l;
	l.vlf = 1;
	l.block = block;
	l.slot = 1;
	return l;
}

struct BuiltTail {
	std::vector<BuiltRecord> records;
	BuiltRecord &Add(uint32_t block, BuiltRecord b, uint64_t transaction, uint16_t flags = 0, Lsn previous = Lsn()) {
		b.record.lsn = At(block);
		b.record.transaction = transaction;
		b.record.flags = flags;
		b.record.previous = previous;
		records.push_back(std::move(b));
		return records.back();
	}
	void Mark(uint32_t block, uint8_t op, uint64_t transaction) {
		BuiltRecord b = Row(op, 0, 0, {});
		b.record.has_page = b.record.has_slot = b.record.has_allocation_unit = false;
		Add(block, std::move(b), transaction);
	}
};

static Page CopyOf(RecoveredPage p, uint32_t block) {
	p.lsn = At(block);
	Page out;
	p.Render(out.bytes);
	out.header = ReadPageHeader(out.bytes.data());
	return out;
}

static std::string GhostRow(uint32_t v) {
	std::string r = IntRow(v);
	r[0] = static_cast<char>(0x10 | (RECORD_GHOST_DATA << 1));
	return r;
}

//! The tail recovered over `copies` (page 100 of file 1 and others, by PageKey) with `plan`. `missing` is told of each
//! page asked for that has no copy, and may throw.
static RecoveredState RecoverBuilt(BuiltTail &tail, const std::map<uint64_t, Page> &copies, const RecoveryPlan &plan,
								   const std::function<void(uint64_t)> &grow = nullptr,
								   const std::function<void(uint32_t)> &missing = nullptr) {
	size_t i = 0;
	const LogRecordSource next = [&](LogRecord &r) {
		if (i == tail.records.size()) {
			return false;
		}
		BuiltRecord &b = tail.records[i++];
		r = b.record;
		r.bytes = b.bytes.data();
		r.length = static_cast<uint16_t>(b.bytes.size());
		return true;
	};
	const PageFetch fetch = [&](uint16_t file, uint32_t page, Page &out, bool) {
		auto it = copies.find(RecoveredState::PageKey(file, page));
		if (it == copies.end()) {
			if (missing) {
				missing(page);
			}
			return PageState::NotLive;
		}
		out = it->second;
		return PageState::Present;
	};
	TailBounds bounds;
	bounds.first = bounds.last = At(100000);  // the whole tail before LastLSN; no checkpoint to find
	RecoveredState state = RecoverRecords(next, fetch, bounds, plan, grow);
	if (!plan.allocation) {
		// Spec 090 D11 step 1.5b: the same tail with the records redo needs kept by page (three buckets) and the pages
		// redone one at a time, handed as they are done: the same pages, byte for byte, and the same verdicts.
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
		} spill;
		i = 0;
		RecoveryContext ctx;
		ctx.spill = &spill;
		std::string why;
		bool same = true;
		try {
			const RecoveredState spilled = RecoverRecords(next, fetch, bounds, plan, grow, &ctx);
			same = spilled.pages.empty() && spilled.unrecoverable == state.unrecoverable &&
				   spill.pages.size() == state.pages.size();
			for (const auto &p : state.pages) {
				std::vector<uint8_t> rendered;
				p.second.Render(rendered);
				auto handed = spill.pages.find(p.first);
				if (handed == spill.pages.end() || handed->second != rendered) {
					same = false;
					why = " (page " + p.second.id.ToString() + ")";
				}
			}
		} catch (FormatError &e) {
			same = false;
			why = std::string(": ") + e.what();
		}
		Check(same,
			  "spill: the pages redone one at a time from their records kept by page, the same pages and the same "
			  "verdicts" +
				  why);
	}
	return state;
}

static std::string PageInts(const RecoveredState &s, uint32_t page = 100) {
	auto it = s.pages.find(RecoveredState::PageKey(1, page));
	return it == s.pages.end() ? std::string("(none)") : Ints(it->second);
}

static void RecoveryChecks() {
	constexpr uint8_t HEAP = 0x01, CLUSTERED = 0x02, PFS = 0x0b, GHOST = 0x13;
	const uint64_t key = RecoveredState::PageKey(1, 100);
	RecoveryPlan heap_plan;
	heap_plan.units[UNIT].table = "dbo.h";
	RecoveryPlan clustered_plan;
	RecoveryUnit &cu = clustered_plan.units[UNIT];
	cu.kind = RecoveryUnit::Kind::Clustered;
	cu.key.push_back(FixedKey(4, 4, 's'));
	cu.table = "dbo.c";

	std::cout << "Recovery of a built tail: redo and the LSN rule" << std::endl;
	{
		std::map<uint64_t, Page> copies = {{key, CopyOf(DataPage({IntRow(1)}), 5)}};
		BuiltTail tail;
		tail.Mark(1, log_op::BEGIN_XACT, 7);
		tail.Add(3, Row(log_op::INSERT_ROWS, HEAP, 2, {AsBytes(IntRow(3))}), 7);  // before the copy: in it already
		tail.Add(6, Row(log_op::INSERT_ROWS, HEAP, 1, {AsBytes(IntRow(2))}), 7);
		tail.Mark(7, log_op::COMMIT_XACT, 7);
		const RecoveredState s = RecoverBuilt(tail, copies, heap_plan);
		Check(PageInts(s) == "1,2" && s.redone == 1 && s.unrecoverable.empty(),
			  "a committed insert redone, one at or before the copy's LSN not: " + PageInts(s));
	}

	std::cout << "Recovery of a built tail: undo" << std::endl;
	{
		std::map<uint64_t, Page> copies = {{key, CopyOf(DataPage({IntRow(1)}), 1)}};
		BuiltTail tail;
		tail.Mark(2, log_op::BEGIN_XACT, 8);
		tail.Add(3, Row(log_op::INSERT_ROWS, HEAP, 1, {AsBytes(IntRow(5))}), 8);
		const RecoveredState s = RecoverBuilt(tail, copies, heap_plan);
		Check(PageInts(s) == "1,-" && s.open_transactions == 1 && s.undone == 1,
			  "an open transaction's heap insert redone, then undone: " + PageInts(s));

		// MODIFY_COLUMNS: element 0 the offsets (before, after), 1 the lengths, 4 + 2i the before images, 5 + 2i the
		// after images.
		BuiltTail columns;
		columns.Mark(2, log_op::BEGIN_XACT, 9);
		Bytes offsets(4, 0), lengths(2, 0);
		Put16(offsets, 0, 4);
		Put16(offsets, 2, 4);
		Put16(lengths, 0, 4);
		columns.Add(3, Row(log_op::MODIFY_COLUMNS, HEAP, 0, {offsets, lengths, Bytes(), Bytes(), Four(1), Four(7)}), 9);
		const RecoveredState m = RecoverBuilt(columns, copies, heap_plan);
		Check(PageInts(m) == "1" && m.redone == 1 && m.undone == 1,
			  "an open MODIFY_COLUMNS redone (1 -> 7) and undone: " + PageInts(m));

		// Clustered: a row ghosted by the open transaction is put back by its key.
		std::map<uint64_t, Page> clustered = {{key, CopyOf(DataPage({IntRow(1), IntRow(3)}), 1)}};
		BuiltTail ghost;
		ghost.Mark(2, log_op::BEGIN_XACT, 10);
		ghost.Add(3, Row(log_op::DELETE_ROWS, GHOST, 1, {AsBytes(IntRow(3))}), 10);
		const RecoveredState g = RecoverBuilt(ghost, clustered, clustered_plan);
		Check(PageInts(g) == "1,3" && g.unrecoverable.empty(),
			  "an open delete's ghost found by its key and put back: " + PageInts(g));

		// A rollback under way at LastLSN: its compensation record (undo-next = the record before the insert) undid
		// the insert already, so undo passes over it -- undone again it would look for a row that is gone.
		BuiltTail rolled;
		rolled.Mark(2, log_op::BEGIN_XACT, 11);
		rolled.Add(3, Row(log_op::INSERT_ROWS, CLUSTERED, 2, {AsBytes(IntRow(5))}), 11, 0, At(2));
		rolled.Add(4, Row(log_op::DELETE_ROWS, CLUSTERED, 2, {AsBytes(IntRow(5))}), 11, LogRecord::COMPENSATION, At(2));
		const RecoveredState r = RecoverBuilt(rolled, clustered, clustered_plan);
		Check(PageInts(r) == "1,3" && r.unrecoverable.empty(),
			  "a compensation record's undo-next passes over what it undid: " + PageInts(r) +
				  (r.unrecoverable.empty() ? "" : " / " + r.unrecoverable.begin()->second));

		// EXPUNGE_ROWS (committed): the ghost removed, the slots after it shifted.
		std::map<uint64_t, Page> ghosted = {{key, CopyOf(DataPage({IntRow(1), GhostRow(2), IntRow(3)}), 1)}};
		BuiltTail expunge;
		expunge.Mark(2, log_op::BEGIN_XACT, 12);
		expunge.Add(3, Row(log_op::EXPUNGE_ROWS, CLUSTERED, 1, {}), 12);
		expunge.Mark(4, log_op::COMMIT_XACT, 12);
		const RecoveredState e = RecoverBuilt(expunge, ghosted, clustered_plan);
		Check(PageInts(e) == "1,3", "an EXPUNGE_ROWS removes the ghost: " + PageInts(e));
	}

	std::cout << "Recovery of a built tail: a REORGANIZE's page move open at LastLSN" << std::endl;
	for (const bool open : {false, true}) {
		RecoveryPlan plan;
		RecoveryUnit unit;
		unit.kind = RecoveryUnit::Kind::Clustered;
		unit.key = {FixedKey(4, 4, 's')};
		plan.units[UNIT] = unit;
		RecoveredPage from = DataPage({IntRow(1), IntRow(2)});
		std::map<uint64_t, Page> copies = {{RecoveredState::PageKey(1, 100), CopyOf(from, 1)}};
		auto type_of = [](const RecoveredState &st, uint32_t page) {
			auto it = st.pages.find(RecoveredState::PageKey(1, page));
			return it == st.pages.end() ? -1 : static_cast<int>(it->second.header[1]);
		};
		auto on = [](BuiltRecord b, uint32_t page) {
			b.record.page = page;
			return b;
		};
		BuiltTail t;
		t.Mark(2, log_op::BEGIN_XACT, 36);
		t.Add(3, on(Row(log_op::FORMAT_PAGE, 0x1c, 0, {}), 101), 36);
		t.Add(4, on(Row(MODIFY_HEADER, 0x1c, 0, {Bytes{0x13}, Bytes{0x01}}, 1), 101), 36);
		t.Add(5, on(Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(IntRow(1)), Bytes(), Bytes(4, 0)}), 101), 36);
		t.Add(6, on(Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(IntRow(2)), Bytes(), Bytes(4, 0)}), 101), 36);
		t.Add(7, Row(MODIFY_HEADER, CLUSTERED, 0, {Bytes{0x01}, Bytes{0x13}}, 1), 36);
		if (!open) {
			t.Mark(8, log_op::COMMIT_XACT, 36);
		}
		const RecoveredState st = RecoverBuilt(t, copies, plan);
		Check(st.unrecoverable.empty() && type_of(st, 100) == (open ? 1 : 0x13) &&
				  type_of(st, 101) == (open ? 0x13 : 1) && PageInts(st, open ? 100 : 101) == "1,2",
			  std::string(open ? "undone" : "committed") + ": the old page's type " + std::to_string(type_of(st, 100)) +
				  ", the new one's " + std::to_string(type_of(st, 101)) + ", rows " + PageInts(st, open ? 100 : 101));
	}

	std::cout << "Recovery of a built tail: an IAM page's bits (pass 1)" << std::endl;
	{
		constexpr uint8_t IAM = 0x0a;
		// An IAM page (type 10) of UNIT: slot 0 its header record, slot 1 the bitmap (4 + 8 bytes: bits 32-95).
		auto iam_page = [](uint32_t page) {
			RecoveredPage p = RecoveredPage::Formatted(PagePointer{page, 1}, UNIT, 10, Lsn());
			p.slots = {std::string("\x00\x00\x08\x00\x00\x00\x00\x00", 8),
					   std::string("\x00\x00\x0c\x00\x00\x00\x00\x00\x00\x00\x00\x00", 12)};
			return p;
		};
		auto set_bits = [](uint32_t page, uint16_t first, uint16_t count, bool value) {
			BuiltRecord b = Row(log_op::SET_BITS, IAM, 1, {});
			b.bytes.resize(std::max<size_t>(b.bytes.size(), 56), 0);
			Put16(b.bytes, 48, first);
			Put16(b.bytes, 50, count);
			Put16(b.bytes, 52, value ? 1 : 0);
			b.record.page = page;
			b.record.fixed_length = 54;
			return b;
		};
		auto bitmap = [](const RecoveredState &s, uint32_t page) {
			auto it = s.pages.find(RecoveredState::PageKey(1, page));
			if (it == s.pages.end() || it->second.slots.size() < 2) {
				return -1;
			}
			return static_cast<int>(static_cast<uint8_t>(it->second.slots[1][4]));
		};
		RecoveryPlan plan;
		plan.allocation = true;
		std::map<uint64_t, Page> copies = {{RecoveredState::PageKey(1, 200), CopyOf(iam_page(200), 1)},
										   {RecoveredState::PageKey(1, 201), CopyOf(iam_page(201), 1)}};
		BuiltTail tail;
		tail.Mark(2, log_op::BEGIN_XACT, 30);
		tail.Add(3, set_bits(200, 32, 2, true), 30);  // two extents taken, committed
		tail.Mark(4, log_op::COMMIT_XACT, 30);
		tail.Mark(5, log_op::BEGIN_XACT, 31);
		tail.Add(6, set_bits(200, 34, 1, true), 31);  // a third by the transaction open at LastLSN
		// Page 201 laid out after its copy: its copy is an earlier use's, never redone over.
		BuiltRecord format = Row(log_op::FORMAT_PAGE, IAM, 0, {});
		format.record.page = 201;
		tail.Mark(7, log_op::BEGIN_XACT, 33);
		tail.Add(8, std::move(format), 33);
		tail.Add(9, set_bits(201, 32, 1, true), 33);
		tail.Mark(10, log_op::COMMIT_XACT, 33);
		const RecoveredState s = RecoverBuilt(tail, copies, plan);
		Check(bitmap(s, 200) == 0x03 && s.unrecoverable.empty(),
			  "a committed SET_BITS redone over the IAM page's copy, an open one undone: " +
				  std::to_string(bitmap(s, 200)));
		Check(s.laid_out_iam.count(RecoveredState::PageKey(1, 201)) && bitmap(s, 201) == -1,
			  "an IAM page laid out by a record that does not say what it maps is not redone over (laid_out_iam)");

		// One whose FORMAT_PAGE says what it maps (as the server's do) is made from it: its chain's page before it, the
		// first page it maps, its number. What it lists is set by the records after it: bits, single pages (a chain's
		// new first page is given the ones of the page that leaves it), or its rows whole (a page SHRINKFILE moves).
		auto pointer = [](uint32_t to_page, uint16_t file) {
			Bytes b = Four(to_page);
			b.push_back(static_cast<uint8_t>(file));
			b.push_back(0);
			return b;
		};
		auto lay = [&](uint32_t page, uint32_t prev, uint32_t start, uint32_t sequence) {
			BuiltRecord b = Row(log_op::FORMAT_PAGE, IAM, 0, {});
			b.bytes.assign(88, 0);
			b.record.fixed_length = 80;
			b.record.page = page;
			auto put = [&b](size_t at, const Bytes &v) { std::copy(v.begin(), v.end(), b.bytes.begin() + at); };
			put(52, pointer(prev, prev ? 1 : 0));
			put(68, pointer(start, 3));
			put(76, Four(sequence));
			return b;
		};
		auto change = [&](uint32_t page, uint16_t slot, uint16_t at, const Bytes &from, const Bytes &to) {
			BuiltRecord b = Row(log_op::MODIFY_ROW, IAM, slot, {from, to}, at, static_cast<uint16_t>(to.size()));
			b.record.page = page;
			return b;
		};
		auto link = [&](uint32_t page, uint16_t at, uint32_t from, uint32_t to) {
			BuiltRecord b = Row(MODIFY_HEADER, IAM, 0, {pointer(from, from ? 1 : 0), pointer(to, to ? 1 : 0)}, at);
			b.record.page = page;
			return b;
		};
		// The page as the reader of IAM pages has it: its links, number, first page mapped, single pages, first
		// extents.
		auto told = [](const RecoveredState &st, uint32_t page) {
			auto it = st.pages.find(RecoveredState::PageKey(1, page));
			if (it == st.pages.end()) {
				return std::string("none");
			}
			Page out;
			it->second.Render(out.bytes);
			out.header = ReadPageHeader(out.bytes.data());
			const IamPage iam = ReadIamPage(out);
			return out.header.prev.ToString() + " " + out.header.next.ToString() + " #" + std::to_string(iam.sequence) +
				   " from " + iam.start.ToString() + " single " + iam.single[0].ToString() + " bits " +
				   std::to_string(iam.extents[0]);
		};
		auto tail_of = [&](std::vector<BuiltRecord> records, bool commit) {
			BuiltTail t;
			t.Mark(2, log_op::BEGIN_XACT, 34);
			uint32_t at = 3;
			for (auto &r : records) {
				t.Add(at++, std::move(r), 34);
			}
			if (commit) {
				t.Mark(at, log_op::COMMIT_XACT, 34);
			}
			return RecoverBuilt(t, copies, plan);
		};
		Bytes singles(48, 0);
		const Bytes single = pointer(77, 1);
		std::copy(single.begin(), single.end(), singles.begin());
		const RecoveredState added =
			tail_of({lay(201, 200, 511232, 1), link(200, 16, 0, 201), set_bits(201, 32, 1, true), link(201, 8, 200, 0),
					 change(201, 0, 46, Bytes(48, 0), singles)},
					true);
		Check(added.unrecoverable.empty() && added.laid_out_iam.empty() &&
				  told(added, 201) == "0:0 0:0 #1 from 3:511232 single 1:77 bits 1",
			  "an IAM page added, then its chain's first, given a single page: " + told(added, 201));
		std::string header(94, '\0');
		header[2] = 94;
		header[4] = 1;
		header[44] = 3;
		std::string bits(7992, '\0');
		bits[2] = 0x38;
		bits[3] = 0x1F;
		bits[4] = 0x10;
		for (const bool open : {false, true}) {
			const RecoveredState mv = tail_of(
				{lay(201, 0, 0, 0), link(201, 8, 0, 200), link(201, 16, 0, 202),
				 change(201, 0, 0, Bytes(94, 0), AsBytes(header)), change(201, 1, 0, Bytes(7992, 0), AsBytes(bits)),
				 set_bits(201, 32, 1, true), link(200, 16, 0, 201)},
				!open);
			auto it = mv.pages.find(RecoveredState::PageKey(1, 200));
			const std::string next =
				it == mv.pages.end() ? "none" : std::to_string(static_cast<uint8_t>(it->second.header[16]));
			Check(mv.unrecoverable.empty() && next == (open ? "0" : "201") &&
					  told(mv, 201) == std::string(open ? "0:0 0:0" : "1:200 1:202") + " #1 from 3:0 single 0:0 bits " +
										   (open ? "16" : "17"),
				  std::string("an IAM page moved, its rows written whole") + (open ? ", open at LastLSN: " : ": ") +
					  told(mv, 201) + "; the page before it links to " + next);
		}
		Check(tail_of({lay(201, 0, 0, 0), change(201, 1, 7990, Bytes(4, 0), Bytes(4, 1))}, true)
					  .unrecoverable.count(UNIT) == 1,
			  "a change past an IAM page's row refused");
		Check(tail_of({lay(201, 0, 0, 0), link(201, 4, 0, 1)}, true).unrecoverable.count(UNIT) == 1,
			  "a change of its links and more refused");

		// Review of #894: a fixed part that ends before what the page maps says nothing of it (the bytes there would be
		// an element's); a made page freed and laid out again as an interior page of its unit is no IAM page any more.
		BuiltRecord short_part = lay(201, 0, 0, 0);
		short_part.record.fixed_length = 76;
		const RecoveredState cut = tail_of({std::move(short_part), set_bits(201, 32, 1, true)}, true);
		Check(cut.laid_out_iam.count(RecoveredState::PageKey(1, 201)) && told(cut, 201) == "none" &&
				  cut.unrecoverable.empty(),
			  "an IAM page laid out by a record too short to say what it maps is not made");
		BuiltRecord interior = Row(log_op::FORMAT_PAGE, 0x04, 0, {});
		interior.record.page = 201;
		const RecoveredState again =
			tail_of({lay(201, 0, 0, 0), set_bits(201, 32, 1, true), std::move(interior)}, true);
		Check(told(again, 201) == "none" && again.rowless.count(RecoveredState::PageKey(1, 201)) &&
				  again.unrecoverable.empty(),
			  "a made IAM page laid out again as an interior page is dropped: " + told(again, 201));
		const RecoveredState twice =
			tail_of({lay(201, 0, 0, 0), set_bits(201, 32, 1, true), lay(201, 0, 511232, 2)}, true);
		Check(told(twice, 201) == "0:0 0:0 #2 from 3:511232 single 0:0 bits 0",
			  "and one laid out again as an IAM page is the later one: " + told(twice, 201));

		// A page of the table's rows freed and laid out again as its IAM page: the catalog's state of it is the page,
		// the table's of the earlier use.
		RecoveredPages base;
		RecoveredPages table;
		const uint64_t both = RecoveredState::PageKey(1, 201);
		base.pages[both] = std::vector<uint8_t>(PAGE_SIZE, 10);
		table.pages[both] = std::vector<uint8_t>(PAGE_SIZE, 1);
		table.base = &base;
		std::vector<uint8_t> read;
		const bool own = table.PageBytes(both, read) && read[0] == 1;
		base.rowless.insert(both);
		Check(own && table.PageBytes(both, read) && read[0] == 10,
			  "a page laid out again for no rows is the catalog's");
		base.pages.clear();
		base.laid_out.insert(both);
		Check(!table.PageBytes(both, read), "and none's where the catalog could not make it");
		base.laid_out.clear();
		Check(!table.PageBytes(both, read) && !table.Holds(both) && table.Rewrote(both),
			  "nor the table's where the catalog holds no state of it (laid out again as an interior page)");

		BuiltTail past;
		past.Mark(2, log_op::BEGIN_XACT, 32);
		past.Add(3, set_bits(200, 90, 8, true), 32);  // bits 90-97: past the 12-byte record
		past.Mark(4, log_op::COMMIT_XACT, 32);
		const RecoveredState p = RecoverBuilt(past, copies, plan);
		Check(p.unrecoverable.count(UNIT) && p.unrecoverable.at(UNIT).find("past its record") != std::string::npos,
			  "a SET_BITS past its record makes the IAM's unit unrecoverable");
		// A SET_BITS in the IAM context naming a data page, or an IAM page's header record (review of #738): no bit
		// flipped in another record, the unit unrecoverable.
		std::map<uint64_t, Page> data_copy = {{RecoveredState::PageKey(1, 200), CopyOf(DataPage({IntRow(1)}), 1)}};
		BuiltTail on_data;
		on_data.Mark(2, log_op::BEGIN_XACT, 34);
		on_data.Add(3, set_bits(200, 32, 1, true), 34);
		on_data.Mark(4, log_op::COMMIT_XACT, 34);
		const RecoveredState d = RecoverBuilt(on_data, data_copy, plan);
		Check(d.unrecoverable.count(UNIT) && d.unrecoverable.at(UNIT).find("not an IAM page") != std::string::npos,
			  "a SET_BITS on a page that is not an IAM page: unrecoverable, nothing flipped");
		BuiltTail on_header;
		on_header.Mark(2, log_op::BEGIN_XACT, 35);
		BuiltRecord header_bits = set_bits(200, 32, 1, true);
		header_bits.record.slot = 0;
		on_header.Add(3, std::move(header_bits), 35);
		on_header.Mark(4, log_op::COMMIT_XACT, 35);
		const RecoveredState h0 = RecoverBuilt(on_header, copies, plan);
		Check(h0.unrecoverable.count(UNIT) && bitmap(h0, 200) == -1,
			  "a SET_BITS on an IAM page's header record: unrecoverable, its page not kept");
	}

	std::cout << "Recovery of a built tail: sysallocunits' ROOT_CHANGE (pass 1)" << std::endl;
	{
		// sysallocunits' unit and a row of it: auid 0x0100000001090000 (object 0x109, index 0x100) at 4, pgfirst at
		// 27, pgroot at 33, pgfirstiam at 39 (6 bytes each), the counters to 69.
		constexpr uint64_t SAU = 0x0000000000070000ull;
		RecoveryPlan plan;
		plan.allocation = true;
		RecoveryUnit &su = plan.units[SAU];
		su.kind = RecoveryUnit::Kind::Clustered;
		su.key.push_back(FixedKey(4, 8, 's'));
		su.table = "sys.sysallocunits";
		std::string row("\x10\x00\x45\x00", 4);
		row.append(std::string("\x00\x00\x09\x01\x00\x00\x00\x01", 8));
		row.append(69 - 12, '\0');
		row.append(std::string("\x0b\x00\x00\x00", 4));					 // 11 columns, a null bitmap of two bytes
		row.replace(33, 6, std::string("\x28\x02\x00\x00\x01\x00", 6));	 // pgroot 1:552
		RecoveredPage page = RecoveredPage::Formatted(PagePointer{100, 1}, SAU, 1, Lsn());
		page.slots = {row};
		const std::map<uint64_t, Page> copies = {{key, CopyOf(page, 1)}};
		// The field's offset as the server writes it (fields 3-5 and 6-8 are 0, 1 and 2 again: measured on 2025,
		// chain's c12; on 2022 and 2025, xml_window), or `offset` when given.
		auto root_change = [&](uint32_t field, uint32_t new_page, uint32_t old_page, uint32_t offset = 0) {
			static const uint32_t OFFSETS[] = {33, 27, 39};
			BuiltRecord b = Row(0x13, CLUSTERED, 0, {});
			b.bytes.assign(96, 0);
			auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&b.bytes[at], &v, 4); };
			put32(48, field);
			put32(64, 0x109);
			Put16(b.bytes, 68, 0x100);
			put32(72, new_page);
			Put16(b.bytes, 76, new_page ? 1 : 0);
			put32(80, old_page);
			Put16(b.bytes, 84, old_page ? 1 : 0);
			put32(88, offset ? offset : OFFSETS[field % 3]);
			b.record.fixed_length = 96;
			b.record.allocation_unit = SAU;
			return b;
		};
		auto field = [](const RecoveredState &s, size_t at) {
			auto it = s.pages.find(RecoveredState::PageKey(1, 100));
			if (it == s.pages.end() || it->second.slots.empty() || it->second.slots[0].size() < at + 4) {
				return static_cast<uint32_t>(0xffffffff);
			}
			uint32_t v = 0;
			std::memcpy(&v, it->second.slots[0].data() + at, 4);
			return v;
		};
		BuiltTail tail;
		tail.Mark(2, log_op::BEGIN_XACT, 40);
		tail.Add(3, root_change(2, 0x921, 0), 40);	// its first IAM page set, committed
		tail.Mark(4, log_op::COMMIT_XACT, 40);
		tail.Mark(5, log_op::BEGIN_XACT, 41);
		tail.Add(6, root_change(1, 0x777, 0), 41);	// its first page set and given back (a rollback)
		tail.Add(7, root_change(1, 0, 0x777), 41, LogRecord::COMPENSATION, At(5));
		tail.Mark(8, log_op::ABORT_XACT, 41);
		tail.Mark(9, log_op::BEGIN_XACT, 42);
		tail.Add(10, root_change(0, 0x229, 0x228), 42);	 // a root split left open at LastLSN
		const RecoveredState s = RecoverBuilt(tail, copies, plan);
		Check(field(s, 39) == 0x921 && field(s, 27) == 0 && field(s, 33) == 0x228 && s.unrecoverable.empty(),
			  "a committed ROOT_CHANGE redone, a rolled-back one given back, an open one undone by its key: " +
				  std::to_string(field(s, 39)) + " / " + std::to_string(field(s, 27)) + " / " +
				  std::to_string(field(s, 33)) +
				  (s.unrecoverable.empty() ? "" : " / " + s.unrecoverable.begin()->second));
		// Fields 3, 4 and 5 (chain's c12: a clustered columnstore index made under BULK_LOGGED; a shrink moving a first
		// IAM page): the same three fields of the row.
		BuiltTail again;
		again.Mark(2, log_op::BEGIN_XACT, 44);
		again.Add(3, root_change(5, 0x2af, 0), 44);
		again.Add(4, root_change(4, 0x200, 0), 44);
		again.Add(5, root_change(3, 0x201, 0x228), 44);
		again.Mark(6, log_op::COMMIT_XACT, 44);
		const RecoveredState a = RecoverBuilt(again, copies, plan);
		Check(field(a, 39) == 0x2af && field(a, 27) == 0x200 && field(a, 33) == 0x201 && a.unrecoverable.empty(),
			  "ROOT_CHANGE fields 3, 4 and 5 redone as the root, first page and first IAM page: " +
				  std::to_string(field(a, 39)) + " / " + std::to_string(field(a, 27)) + " / " +
				  std::to_string(field(a, 33)) +
				  (a.unrecoverable.empty() ? "" : " / " + a.unrecoverable.begin()->second));
		// Fields 6, 7 and 8 (xml_window, issue #813: a primary XML index REBUILT in a tail, on 2022 and 2025): the same
		// three again.
		BuiltTail rebuilt;
		rebuilt.Mark(2, log_op::BEGIN_XACT, 45);
		rebuilt.Add(3, root_change(8, 0x2b0, 0), 45);
		rebuilt.Add(4, root_change(7, 0x202, 0), 45);
		rebuilt.Add(5, root_change(6, 0x203, 0x228), 45);
		rebuilt.Mark(6, log_op::COMMIT_XACT, 45);
		const RecoveredState x = RecoverBuilt(rebuilt, copies, plan);
		Check(field(x, 39) == 0x2b0 && field(x, 27) == 0x202 && field(x, 33) == 0x203 && x.unrecoverable.empty(),
			  "ROOT_CHANGE fields 6, 7 and 8 redone as the root, first page and first IAM page: " +
				  std::to_string(field(x, 39)) + " / " + std::to_string(field(x, 27)) + " / " +
				  std::to_string(field(x, 33)) +
				  (x.unrecoverable.empty() ? "" : " / " + x.unrecoverable.begin()->second));
		// A field past 8, a field at another field's offset, a field at no field's offset: not measured.
		const std::vector<std::pair<BuiltRecord, std::string>> unknowns = {
			{root_change(9, 0x1, 0, 33), "field 9"},
			{root_change(5, 0x1, 0, 33), "field 5 at the root's offset"},
			{root_change(8, 0x1, 0, 33), "field 8 at the root's offset"},
			{root_change(0, 0x1, 0, 45), "field 0 at offset 45"}};
		for (const auto &unknown_record : unknowns) {
			BuiltTail unknown;
			unknown.Mark(2, log_op::BEGIN_XACT, 43);
			unknown.Add(3, unknown_record.first, 43);
			unknown.Mark(4, log_op::COMMIT_XACT, 43);
			const RecoveredState u = RecoverBuilt(unknown, copies, plan);
			Check(u.unrecoverable.count(SAU) && u.unrecoverable.at(SAU).find("ROOT_CHANGE") != std::string::npos,
				  "a ROOT_CHANGE of a layout not known (" + unknown_record.second +
					  ") makes sysallocunits unrecoverable");
		}
		RecoveryPlan other = plan;
		other.units[SAU].table = "sys.sysrowsets";
		const RecoveredState o = RecoverBuilt(tail, copies, other);
		Check(!o.pages.count(key) && o.unrecoverable.empty(), "a ROOT_CHANGE on another unit is passed over");
	}

	std::cout << "Recovery of a built tail: a changed page with no copy, laid out again for no rows" << std::endl;
	{
		// Page 101 has no copy; the tail changes a row of it (no base), takes it (its PFS byte), then -- or not -- lays
		// it out again as an interior page of the same unit (the oracle lane's 2017 load_xpress: a leaf emptied,
		// freed, taken again).
		const std::map<uint64_t, Page> copies = {{key, CopyOf(DataPage({IntRow(1)}), 1)}};
		auto tail_of = [&](bool interior) {
			BuiltTail t;
			t.Mark(2, log_op::BEGIN_XACT, 60);
			BuiltRecord expunge = Row(log_op::EXPUNGE_ROWS, CLUSTERED, 0, {});
			expunge.record.page = 101;
			t.Add(3, std::move(expunge), 60);
			BuiltRecord pfs = Row(log_op::MODIFY_ROW, PFS, 1, {Bytes(1, 0x00), Bytes(1, 0x40)}, 4 + 101, 1);
			pfs.record.page = 1;
			t.Add(4, std::move(pfs), 60);
			if (interior) {
				BuiltRecord format = Row(log_op::FORMAT_PAGE, 0x03, 0, {});
				format.record.page = 101;
				t.Add(5, std::move(format), 60);
			}
			t.Mark(6, log_op::COMMIT_XACT, 60);
			return t;
		};
		BuiltTail changed = tail_of(false);
		const RecoveredState c = RecoverBuilt(changed, copies, clustered_plan);
		Check(c.unrecoverable.count(UNIT) && c.unrecoverable.at(UNIT).find("no copy") != std::string::npos,
			  "a page changed by the tail with no copy, still the unit's row page: unrecoverable");
		// The page is asked for again to word that: a file that fails then (no FormatError) does not take its place
		// (in either of RecoverBuilt's two runs).
		size_t asked = 0, thrown = 0;
		BuiltTail failing = tail_of(false);
		const RecoveredState f = RecoverBuilt(failing, copies, clustered_plan, nullptr, [&](uint32_t page) {
			if (page == 101 && ++asked % 2 == 0) {
				thrown++;
				throw std::runtime_error("the connection was lost");
			}
		});
		Check(thrown == 2 && f.unrecoverable == c.unrecoverable,
			  "the same with the file failing as the reason is asked for: the same verdict (" + std::to_string(thrown) +
				  " thrown)");
		BuiltTail laid_out = tail_of(true);
		const RecoveredState l = RecoverBuilt(laid_out, copies, clustered_plan);
		Check(l.unrecoverable.empty(),
			  "the same page laid out again as an interior page of the unit: none of its rows" +
				  (l.unrecoverable.empty() ? std::string() : " / " + l.unrecoverable.begin()->second));
	}

	std::cout << "Recovery of a built tail: a guarded unit's rows changed" << std::endl;
	{
		RecoveryPlan plan;
		plan.guarded[UNIT] = "dbo.g: PAGE compression";
		plan.guarded[OTHER_UNIT] = "dbo.q: PAGE compression";
		const std::map<uint64_t, Page> copies = {{key, CopyOf(DataPage({IntRow(1)}), 1)}};
		BuiltTail tail;
		tail.Mark(2, log_op::BEGIN_XACT, 50);
		tail.Add(3, Row(log_op::INSERT_ROWS, HEAP, 1, {AsBytes(IntRow(2))}), 50);
		tail.Mark(4, log_op::COMMIT_XACT, 50);
		const RecoveredState s = RecoverBuilt(tail, copies, plan);
		Check(s.changed_guarded.count(UNIT) && !s.changed_guarded.count(OTHER_UNIT) && s.pages.empty(),
			  "a guarded unit whose rows the tail changed is told, not recovered; one it did not change is not told");
	}

	std::cout << "Recovery of a built tail: the PFS bytes" << std::endl;
	{
		std::map<uint64_t, Page> copies = {{key, CopyOf(DataPage({IntRow(1)}), 1)}};
		auto pfs = [&](uint32_t pfs_page, uint16_t offset, uint8_t before, uint8_t after) {
			BuiltRecord b = Row(log_op::MODIFY_ROW, PFS, 1, {Bytes(1, before), Bytes(1, after)}, offset, 1);
			b.record.page = pfs_page;
			return b;
		};
		BuiltTail tail;
		tail.Mark(2, log_op::BEGIN_XACT, 13);
		tail.Add(3, pfs(1, 4 + 100, 0x00, 0x40), 13);  // page 100 taken, committed
		tail.Mark(4, log_op::COMMIT_XACT, 13);
		tail.Mark(5, log_op::BEGIN_XACT, 14);
		tail.Add(6, pfs(1, 4 + 101, 0x00, 0x40), 14);  // page 101 taken by the open transaction
		const RecoveredState s = RecoverBuilt(tail, copies, heap_plan);
		auto allocated = [&](uint32_t page) {
			auto it = s.allocated.find(RecoveredState::PageKey(1, page));
			return it == s.allocated.end() ? -1 : (it->second ? 1 : 0);
		};
		Check(allocated(100) == 1 && allocated(101) == 0,
			  "a committed allocation kept, an open one undone (its before image)");
		BuiltTail stray;
		stray.Mark(2, log_op::BEGIN_XACT, 15);
		stray.Add(3, pfs(5, 4 + 100, 0x00, 0x40), 15);	// page 5 is no PFS page
		stray.Mark(4, log_op::COMMIT_XACT, 15);
		const RecoveredState t = RecoverBuilt(stray, copies, heap_plan);
		Check(t.unrecoverable.count(UNIT) && t.allocated.empty(),
			  "a PFS record on a page that is no PFS page marks nothing, its unit unrecoverable");
		BuiltTail past;
		past.Mark(2, log_op::BEGIN_XACT, 16);
		BuiltRecord wide = Row(log_op::MODIFY_ROW, PFS, 1, {Bytes(16, 0), Bytes(16, 0x40)}, 4 + 8080, 16);
		wide.record.page = 1;
		past.Add(3, std::move(wide), 16);
		past.Mark(4, log_op::COMMIT_XACT, 16);
		const RecoveredState w = RecoverBuilt(past, copies, heap_plan);
		Check(w.unrecoverable.count(UNIT) && w.allocated.empty(), "a PFS record past its interval marks nothing");
	}

	std::cout << "Recovery of a built tail: the guards" << std::endl;
	{
		std::map<uint64_t, Page> copies = {{key, CopyOf(DataPage({IntRow(1), IntRow(3)}), 1)}};
		// DDL in the tail: a catalog row (keyed by its allocation unit id) changed names the unit.
		RecoveryPlan defining = clustered_plan;
		defining.defining[CATALOG_UNIT].id = DefiningUnit::Id::AllocationUnit;
		defining.defining[CATALOG_UNIT].table = "sysallocunits";
		Bytes key_element = {0x16};
		for (int b = 0; b < 8; b++) {
			key_element.push_back(static_cast<uint8_t>(UNIT >> (8 * b)));
		}
		BuiltTail ddl;
		ddl.Mark(2, log_op::BEGIN_XACT, 20);
		BuiltRecord change = Row(log_op::MODIFY_ROW, CLUSTERED, 0, {Four(0), Four(1), key_element}, 20, 4);
		change.record.allocation_unit = CATALOG_UNIT;
		ddl.Add(3, std::move(change), 20);
		ddl.Mark(4, log_op::COMMIT_XACT, 20);
		const RecoveredState d = RecoverBuilt(ddl, copies, defining);
		Check(d.unrecoverable.count(UNIT) == 1, "a catalog row naming the unit changed by the tail: unrecoverable");

		// A page split under way at LastLSN: its DELETE_SPLIT cannot be undone.
		BuiltTail split;
		split.Mark(2, log_op::BEGIN_XACT, 21);
		split.Add(3, Row(log_op::DELETE_SPLIT, CLUSTERED, 1, {}, 0, 0, 1), 21);
		const RecoveredState sp = RecoverBuilt(split, copies, clustered_plan);
		Check(sp.unrecoverable.count(UNIT) == 1, "a split under way at LastLSN: unrecoverable");
		BuiltTail done;
		done.Mark(2, log_op::BEGIN_XACT, 22);
		done.Add(3, Row(log_op::DELETE_SPLIT, CLUSTERED, 1, {}, 0, 0, 1), 22);
		done.Mark(4, log_op::COMMIT_XACT, 22);
		const RecoveredState dn = RecoverBuilt(done, copies, clustered_plan);
		Check(dn.unrecoverable.empty() && PageInts(dn) == "1", "a split committed is redone: " + PageInts(dn));

		// An operation of unknown effect on the unit's rows, a row operation in a context not known.
		BuiltTail unknown;
		unknown.Mark(2, log_op::BEGIN_XACT, 23);
		unknown.Add(3, Row(0x0e, CLUSTERED, 0, {}), 23);
		unknown.Mark(4, log_op::COMMIT_XACT, 23);
		Check(RecoverBuilt(unknown, copies, clustered_plan).unrecoverable.count(UNIT) == 1,
			  "an operation of unknown effect on the rows: unrecoverable");
		BuiltTail ignored;
		ignored.Mark(2, log_op::BEGIN_XACT, 24);
		// MODIFY_HEADER, a page's next pointer (spec 090 D12, C2a: redone at its offset, no row changed); an operation
		// D2 passes over on the rows (0x8c); an interior page's row.
		ignored.Add(3, Row(0x05, CLUSTERED, 0, {Bytes(6, 0), Bytes{0x2a, 0, 0, 0, 1, 0}}, 16), 24);
		ignored.Add(4, Row(0x8c, CLUSTERED, 0, {}), 24);
		ignored.Add(5, Row(log_op::INSERT_ROWS, 0x04, 0, {AsBytes(IntRow(9))}), 24);  // an interior page's row
		ignored.Mark(6, log_op::COMMIT_XACT, 24);
		const RecoveredState ig = RecoverBuilt(ignored, copies, clustered_plan);
		auto ig_page = ig.pages.find(RecoveredState::PageKey(1, 100));
		Check(ig.unrecoverable.empty() && PageInts(ig) == "1,3" && ig_page != ig.pages.end() &&
				  ig_page->second.header[16] == 0x2a,
			  "MODIFY_HEADER redone with no row changed (its next pointer set), an ignored operation and an "
			  "interior page's row change passed over: " +
				  PageInts(ig));
		BuiltTail context;
		context.Mark(2, log_op::BEGIN_XACT, 25);
		context.Add(3, Row(log_op::INSERT_ROWS, 0x0d, 0, {AsBytes(IntRow(9))}), 25);
		context.Mark(4, log_op::COMMIT_XACT, 25);
		Check(RecoverBuilt(context, copies, clustered_plan).unrecoverable.count(UNIT) == 1,
			  "a row operation in a context not known: unrecoverable");

		// A transaction with no BEGIN in the tail and no end.
		BuiltTail unbegun;
		unbegun.Add(3, Row(log_op::INSERT_ROWS, HEAP, 2, {AsBytes(IntRow(9))}), 26);
		Check(RecoverBuilt(unbegun, copies, heap_plan).unrecoverable.count(UNIT) == 1,
			  "a change by a transaction with no BEGIN and no end: unrecoverable");
		BuiltTail ended;
		ended.Add(3, Row(log_op::INSERT_ROWS, HEAP, 2, {AsBytes(IntRow(9))}), 27);
		ended.Mark(4, log_op::COMMIT_XACT, 27);
		Check(RecoverBuilt(ended, copies, heap_plan).unrecoverable.empty(),
			  "one with no BEGIN that ends in the tail is redone");

		// A record longer than a page refused; a page later laid out by a unit not recovered is not this unit's.
		BuiltTail grown;
		grown.Mark(2, log_op::BEGIN_XACT, 28);
		for (uint32_t i = 0; i < 3; i++) {
			grown.Add(3 + i, Row(log_op::MODIFY_ROW, HEAP, 0, {Bytes(), Bytes(4000, 1)}, 4, 0), 28);
		}
		grown.Mark(10, log_op::COMMIT_XACT, 28);
		Check(RecoverBuilt(grown, copies, heap_plan).unrecoverable.count(UNIT) == 1,
			  "a record grown past a page: unrecoverable");
		BuiltTail taken;
		taken.Mark(2, log_op::BEGIN_XACT, 29);
		taken.Add(3, Row(log_op::INSERT_ROWS, HEAP, 2, {AsBytes(IntRow(9))}), 29);
		BuiltRecord laid = Row(log_op::FORMAT_PAGE, HEAP, 0xFFFF, {});
		laid.record.allocation_unit = OTHER_UNIT;
		taken.Add(4, std::move(laid), 29);
		taken.Mark(5, log_op::COMMIT_XACT, 29);
		const RecoveredState tk = RecoverBuilt(taken, copies, heap_plan);
		Check(!tk.pages.count(key) && tk.owner.count(key) && tk.owner.at(key) == OTHER_UNIT,
			  "a page another unit laid out later is that unit's: its state here dropped");

		// A SplitPage transaction's insert into a defining unit passes only as a split's move (a DELETE_SPLIT after
		// it); one a user named SplitPage, with no DELETE_SPLIT, is judged at its end.
		const std::string name = std::string("S\0p\0l\0i\0t\0P\0a\0g\0e\0", 18);
		std::string catalog_row("\x10\x00\x0c\x00", 4);
		for (int b = 0; b < 8; b++) {
			catalog_row.push_back(static_cast<char>(UNIT >> (8 * b)));
		}
		auto split_tail = [&](bool with_delete_split) {
			BuiltTail t;
			t.Add(2, Row(log_op::BEGIN_XACT, 0, 0, {AsBytes(name)}), 31);
			BuiltRecord insert = Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(catalog_row)});
			insert.record.allocation_unit = CATALOG_UNIT;
			t.Add(3, std::move(insert), 31);
			if (with_delete_split) {
				BuiltRecord moved = Row(log_op::DELETE_SPLIT, CLUSTERED, 0, {}, 0, 0, 1);
				moved.record.allocation_unit = CATALOG_UNIT;
				t.Add(4, std::move(moved), 31);
			}
			t.Mark(5, log_op::COMMIT_XACT, 31);
			return t;
		};
		BuiltTail real = split_tail(true), named = split_tail(false);
		Check(RecoverBuilt(real, copies, defining).unrecoverable.empty(), "a split's move of a catalog row passes");
		Check(RecoverBuilt(named, copies, defining).unrecoverable.count(UNIT) == 1,
			  "a transaction named SplitPage that inserts a catalog row with no DELETE_SPLIT is judged");

		// A FORMAT_PAGE with an element but no image of a known form: refused, never laid out empty.
		BuiltTail small;
		small.Mark(2, log_op::BEGIN_XACT, 32);
		small.Add(3, Row(log_op::FORMAT_PAGE, HEAP, 0xFFFF, {Four(1)}), 32);
		small.Mark(4, log_op::COMMIT_XACT, 32);
		Check(RecoverBuilt(small, copies, heap_plan).unrecoverable.count(UNIT) == 1,
			  "a FORMAT_PAGE with an element that is no image: unrecoverable");

		// Clustered undo grows a record by its before images only up to a page.
		BuiltTail undo_grown;
		undo_grown.Mark(2, log_op::BEGIN_XACT, 33);
		for (uint32_t i = 0; i < 2; i++) {
			undo_grown.Add(3 + i,
						   Row(log_op::MODIFY_ROW, CLUSTERED, 0, {Bytes(8000, 1), Bytes(), KeyElement(1)}, 11, 0), 33);
		}
		Check(RecoverBuilt(undo_grown, copies, clustered_plan).unrecoverable.count(UNIT) == 1,
			  "a clustered undo growing a record past a page: unrecoverable");
	}

	std::cout << "Recovery of a built tail: undo by key, the pages with no base, the reservation (review of #724)"
			  << std::endl;
	{
		const uint64_t other_key = RecoveredState::PageKey(1, 101);
		// A row moved off its logged page by a split after the change: its ghost found where the split's INSERT_ROWS
		// put it (the moves the tail's splits log: no index of the whole table, owner 2026-12-06).
		std::map<uint64_t, Page> moved = {{key, CopyOf(DataPage({IntRow(1)}), 9)},
										  {other_key, CopyOf(DataPage({GhostRow(3)}), 9)}};
		const std::string split_begin = std::string("S\0p\0l\0i\0t\0P\0a\0g\0e\0", 18);
		BuiltTail away;
		away.Mark(2, log_op::BEGIN_XACT, 40);
		away.Add(3, Row(log_op::DELETE_ROWS, GHOST, 1, {AsBytes(IntRow(3))}), 40);	// the copies hold it already
		away.Add(4, Row(log_op::BEGIN_XACT, 0, 0, {AsBytes(split_begin)}), 41);
		BuiltRecord split_insert = Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(GhostRow(3))});
		split_insert.record.page = 101;
		away.Add(5, std::move(split_insert), 41);
		away.Add(6, Row(log_op::DELETE_SPLIT, CLUSTERED, 1, {}, 0, 0, 1), 41);
		away.Mark(7, log_op::COMMIT_XACT, 41);
		const RecoveredState a = RecoverBuilt(away, moved, clustered_plan);
		Check(a.unrecoverable.empty() && PageInts(a, 101) == "3",
			  "an open delete's ghost found where a split moved it: " + PageInts(a, 101));
		// The same ghost on another page with no split's record moving it there: not searched for (the tail would
		// log the move), the delete not undone -- the unit unrecoverable, never a row put back twice.
		BuiltTail unlogged;
		unlogged.Mark(2, log_op::BEGIN_XACT, 42);
		unlogged.Add(3, Row(log_op::DELETE_ROWS, GHOST, 1, {AsBytes(IntRow(3))}), 42);
		const RecoveredState u = RecoverBuilt(unlogged, moved, clustered_plan);
		Check(
			u.unrecoverable.empty() && PageInts(u, 100) == "1,3",
			"an open delete's ghost moved by no logged split: not searched for, the row put back on its logged page in "
			"key order (its ghost elsewhere never read as a row): " +
				PageInts(u, 100));
		// Its ghost gone: the row put back on its logged page in key order (CompareKeys).
		std::map<uint64_t, Page> gone = {{key, CopyOf(DataPage({IntRow(1), IntRow(5)}), 9)}};
		BuiltTail expunged;
		expunged.Mark(2, log_op::BEGIN_XACT, 41);
		expunged.Add(3, Row(log_op::DELETE_ROWS, GHOST, 1, {AsBytes(IntRow(3))}), 41);
		const RecoveredState g = RecoverBuilt(expunged, gone, clustered_plan);
		Check(g.unrecoverable.empty() && PageInts(g) == "1,3,5",
			  "a deleted row whose ghost is gone re-inserted in key order: " + PageInts(g));
		// A clustered insert undone: found by its key and made a ghost, as the server's compensation leaves it.
		std::map<uint64_t, Page> two = {{key, CopyOf(DataPage({IntRow(1), IntRow(3)}), 1)}};
		BuiltTail insert;
		insert.Mark(2, log_op::BEGIN_XACT, 42);
		insert.Add(3, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(IntRow(2)), Bytes(), Four(0)}), 42);
		const RecoveredState in = RecoverBuilt(insert, two, clustered_plan);
		Check(in.unrecoverable.empty() && PageInts(in) == "1,2g,3" && in.undone == 1,
			  "an open clustered insert redone, then undone by its key into a ghost, as the server's compensation "
			  "leaves it: " +
				  PageInts(in));

		// NoteDefining: a MODIFY_ROW within the catalog row's ignored bytes (a counter) changes nothing; one whose key
		// cannot be read names every table.
		RecoveryPlan counted = clustered_plan;
		counted.units[OTHER_UNIT].table = "dbo.other";
		DefiningUnit &d = counted.defining[CATALOG_UNIT];
		d.id = DefiningUnit::Id::AllocationUnit;
		d.table = "sysallocunits";
		d.ignored_from = 16;
		d.ignored_to = 24;
		BuiltTail counter;
		counter.Mark(2, log_op::BEGIN_XACT, 43);
		BuiltRecord bump = Row(log_op::MODIFY_ROW, CLUSTERED, 0, {Four(0), Four(1)}, 16, 4);
		bump.record.allocation_unit = CATALOG_UNIT;
		counter.Add(3, std::move(bump), 43);
		counter.Mark(4, log_op::COMMIT_XACT, 43);
		Check(RecoverBuilt(counter, two, counted).unrecoverable.empty(),
			  "a catalog row's counter changed by the tail: nothing named");
		BuiltTail keyless;
		keyless.Mark(2, log_op::BEGIN_XACT, 44);
		BuiltRecord blind = Row(log_op::MODIFY_ROW, CLUSTERED, 0, {Four(0), Four(1)}, 40, 4);
		blind.record.allocation_unit = CATALOG_UNIT;
		keyless.Add(3, std::move(blind), 44);
		keyless.Mark(4, log_op::COMMIT_XACT, 44);
		const RecoveredState k = RecoverBuilt(keyless, two, counted);
		Check(k.unrecoverable.count(UNIT) && k.unrecoverable.count(OTHER_UNIT),
			  "a catalog row changed with no key to read: every table named");

		// A rolled-back transaction named SplitPage: its key-less compensation passes (its insert is judged at its
		// end, naming its own table only).
		const std::string split_name = std::string("S\0p\0l\0i\0t\0P\0a\0g\0e\0", 18);
		std::string catalog_row("\x10\x00\x0c\x00", 4);
		for (int b = 0; b < 8; b++) {
			catalog_row.push_back(static_cast<char>(UNIT >> (8 * b)));
		}
		BuiltTail rolled_split;
		rolled_split.Add(2, Row(log_op::BEGIN_XACT, 0, 0, {AsBytes(split_name)}), 45);
		BuiltRecord ins = Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(catalog_row)});
		ins.record.allocation_unit = CATALOG_UNIT;
		rolled_split.Add(3, std::move(ins), 45);
		BuiltRecord clr = Row(log_op::DELETE_ROWS, CLUSTERED, 0, {});
		clr.record.allocation_unit = CATALOG_UNIT;
		rolled_split.Add(4, std::move(clr), 45, LogRecord::COMPENSATION, At(2));
		rolled_split.Mark(5, log_op::ABORT_XACT, 45);
		const RecoveredState rs = RecoverBuilt(rolled_split, two, counted);
		Check(rs.unrecoverable.count(UNIT) == 1 && rs.unrecoverable.count(OTHER_UNIT) == 0,
			  "a rolled-back SplitPage's compensation names no other table");

		// A page changed with no base: unrecoverable when it is live at the end and still the unit's; not when it was
		// freed, nor when another unit laid it out since.
		auto pfs = [&](uint32_t page, uint8_t after) {
			BuiltRecord b =
				Row(log_op::MODIFY_ROW, PFS, 1, {Bytes(1, 0), Bytes(1, after)}, static_cast<uint16_t>(4 + page), 1);
			b.record.page = 1;
			return b;
		};
		auto unbased = [&](bool freed, bool retaken) {
			BuiltTail t;
			t.Mark(2, log_op::BEGIN_XACT, 46);
			t.Add(3, pfs(101, 0x40), 46);
			BuiltRecord row = Row(log_op::INSERT_ROWS, HEAP, 0, {AsBytes(IntRow(9))});
			row.record.page = 101;
			t.Add(4, std::move(row), 46);
			if (freed) {
				t.Add(5, pfs(101, 0x00), 46);
			}
			if (retaken) {
				BuiltRecord laid = Row(log_op::FORMAT_PAGE, 0x03, 0xFFFF, {});
				laid.record.page = 101;
				laid.record.allocation_unit = OTHER_UNIT;
				t.Add(6, std::move(laid), 46);
			}
			t.Mark(7, log_op::COMMIT_XACT, 46);
			return t;
		};
		BuiltTail live = unbased(false, false), freed = unbased(true, false), retaken = unbased(false, true);
		Check(RecoverBuilt(live, two, heap_plan).unrecoverable.count(UNIT) == 1,
			  "a live page changed with no copy to redo it over: unrecoverable");
		Check(RecoverBuilt(freed, two, heap_plan).unrecoverable.empty(), "the same page freed by the end: recovered");
		Check(RecoverBuilt(retaken, two, heap_plan).unrecoverable.empty(),
			  "the same page laid out by another unit since: not this unit's");
		// Review of step 1.5b: every unit that changed such a page is judged, not the first alone -- redo by page
		// meets the page's records in another order across units, and the second unit escaped its verdict.
		RecoveryPlan two_units = heap_plan;
		two_units.units[OTHER_UNIT].table = "dbo.other";
		BuiltTail both;
		both.Mark(2, log_op::BEGIN_XACT, 46);
		both.Add(3, pfs(101, 0x40), 46);
		uint32_t block = 4;
		for (uint64_t unit : {UNIT, OTHER_UNIT}) {
			BuiltRecord row = Row(log_op::INSERT_ROWS, HEAP, 0, {AsBytes(IntRow(9))});
			row.record.page = 101;
			row.record.allocation_unit = unit;
			both.Add(block++, std::move(row), 46);
		}
		both.Mark(7, log_op::COMMIT_XACT, 46);
		const RecoveredState judged = RecoverBuilt(both, two, two_units);
		Check(judged.unrecoverable.count(UNIT) == 1 && judged.unrecoverable.count(OTHER_UNIT) == 1,
			  "a live page two units changed with no copy: both unrecoverable");

		// The reservation: a SplitPage transaction's deferred insert counts while it waits (asked at the 1,024th
		// record).
		uint64_t asked = 0;
		std::string big_row = catalog_row + std::string(7000, 'x');
		BuiltTail grown;
		grown.Add(2, Row(log_op::BEGIN_XACT, 0, 0, {AsBytes(split_name)}), 47);
		BuiltRecord big = Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(big_row)});
		big.record.allocation_unit = CATALOG_UNIT;
		grown.Add(3, std::move(big), 47);
		for (uint32_t i = 0; i < 1100; i++) {
			grown.Add(4 + i, Row(0x05, HEAP, 0, {}), 48);  // MODIFY_HEADER of no planned unit
		}
		RecoverBuilt(grown, two, counted, [&](uint64_t bytes) { asked = std::max(asked, bytes); });
		Check(asked >= 7000, "a deferred split move's bytes reserved while it waits: " + std::to_string(asked));

		// A DELETE_SPLIT of another unit is no move of this one's insert: judged at the end.
		BuiltTail elsewhere;
		elsewhere.Add(2, Row(log_op::BEGIN_XACT, 0, 0, {AsBytes(split_name)}), 49);
		BuiltRecord ins2 = Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(catalog_row)});
		ins2.record.allocation_unit = CATALOG_UNIT;
		elsewhere.Add(3, std::move(ins2), 49);
		BuiltRecord other_split = Row(log_op::DELETE_SPLIT, CLUSTERED, 0, {}, 0, 0, 1);
		other_split.record.allocation_unit = OTHER_UNIT;
		elsewhere.Add(4, std::move(other_split), 49);
		elsewhere.Mark(5, log_op::COMMIT_XACT, 49);
		Check(RecoverBuilt(elsewhere, two, counted).unrecoverable.count(UNIT) == 1,
			  "a SplitPage insert whose DELETE_SPLIT is another unit's is judged");

		// The pages laid out for no rows (an interior page), which a recovered scan may pass over, and not a bulk
		// operation's page.
		BuiltTail laid;
		laid.Mark(2, log_op::BEGIN_XACT, 50);
		BuiltRecord interior = Row(log_op::FORMAT_PAGE, 0x04, 0xFFFF, {});
		interior.record.page = 102;
		laid.Add(3, std::move(interior), 50);
		BuiltRecord bulk = Row(log_op::FORMAT_PAGE, 0x1d, 0xFFFF, {});
		bulk.record.page = 103;
		laid.Add(4, std::move(bulk), 50);
		laid.Mark(5, log_op::COMMIT_XACT, 50);
		const RecoveredState ld = RecoverBuilt(laid, two, clustered_plan);
		Check(ld.rowless.count(RecoveredState::PageKey(1, 102)) && !ld.rowless.count(RecoveredState::PageKey(1, 103)),
			  "an interior page laid out for no rows; a bulk operation's page not");
	}

	std::cout << "Recovery of a built tail: the third review of #724" << std::endl;
	{
		// Undo by key looks on the record's own unit's pages only: a page another planned unit laid out later in the
		// tail -- its row of the same key there -- is not touched, and the first unit is unrecoverable.
		RecoveryPlan two_units = clustered_plan;
		two_units.units[OTHER_UNIT] = two_units.units[UNIT];
		two_units.units[OTHER_UNIT].table = "dbo.v";
		std::map<uint64_t, Page> page_of_u = {{key, CopyOf(DataPage({IntRow(1)}), 1)}};
		BuiltTail retaken_page;
		retaken_page.Mark(2, log_op::BEGIN_XACT, 60);  // U's transaction, open at LastLSN
		retaken_page.Add(3, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(IntRow(5)), Bytes(), Four(0)}), 60);
		retaken_page.Mark(4, log_op::BEGIN_XACT, 61);  // V's, committed: the page laid out for V, its row 5
		BuiltRecord v_format = Row(log_op::FORMAT_PAGE, CLUSTERED, 0xFFFF, {});
		v_format.record.allocation_unit = OTHER_UNIT;
		retaken_page.Add(5, std::move(v_format), 61);
		BuiltRecord v_row = Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(IntRow(5)), Bytes(), Four(0)});
		v_row.record.allocation_unit = OTHER_UNIT;
		retaken_page.Add(6, std::move(v_row), 61);
		retaken_page.Mark(7, log_op::COMMIT_XACT, 61);
		const RecoveredState rp = RecoverBuilt(retaken_page, page_of_u, two_units);
		Check(rp.unrecoverable.count(UNIT) == 1 && rp.unrecoverable.count(OTHER_UNIT) == 0 && PageInts(rp) == "5",
			  "an open insert's undo does not touch another unit's page of the same key: " + PageInts(rp));

		// A nullable key column is no key undo reads (its NULL's bytes are a value's too).
		auto planned_key = [](uint32_t status) {
			CatalogModel model;
			CatalogTable t;
			t.schema_name = "dbo";
			t.name = "k";
			t.shape = TableShape::Clustered;
			CatalogUnit cu;
			cu.unit.auid = UNIT;
			cu.unit.type = 1;
			cu.unit.owner_id = 0x0100000000640000ull;
			cu.index_id = 1;
			t.units.push_back(cu);
			CatalogPartition part;
			part.rowset_id = cu.unit.owner_id;
			part.layout = 0;
			t.partitions.push_back(part);
			RowsetLayout layout;
			layout.table = "dbo.k";
			PhysicalColumn c;
			c.name = "id";
			c.xtype = XTYPE_INT;
			c.offset = 4;
			c.ordkey = 1;
			c.status = status;
			c.null_bit = 1;
			layout.columns.push_back(c);
			t.layouts.push_back(layout);
			model.tables.push_back(t);
			const RecoveryUnit unit = PlanRecovery(model).units[UNIT];
			std::string nulls;
			for (const auto &c : unit.key) {
				nulls += c.null_bit ? "/null" + std::to_string(c.null_bit) : std::string();
			}
			return std::to_string(unit.key.size()) + nulls;
		};
		Check(planned_key(0x80) == "1" && planned_key(0) == "1/null1",
			  "an int key is read by undo, a nullable one with its null bit: " + planned_key(0x80) + ", " +
				  planned_key(0));

		// The owners' offsets come from the reader's literal layouts.
		{
			CatalogModel model;
			auto system = [&](const std::string &name, uint64_t auid) {
				CatalogTable t;
				t.type = "S";
				t.schema_name = "sys";
				t.name = name;
				CatalogUnit cu;
				cu.unit.auid = auid;
				cu.unit.type = 1;
				cu.index_id = 1;
				t.units.push_back(cu);
				model.tables.push_back(t);
			};
			system("sysrowsets", 0x11);
			system("sysallocunits", 0x22);
			const RecoveryPlan plan = PlanRecovery(model);
			Check(plan.defining.at(0x11).owner_at == 13 &&
					  plan.defining.at(0x11).owner == DefiningUnit::Id::ObjectIndex &&
					  plan.defining.at(0x22).owner_at == 13 && plan.defining.at(0x22).owner == DefiningUnit::Id::Rowset,
				  "sysrowsets' owner is its idmajor, sysallocunits' its ownerid, at offset 13");
		}

		// Spec 090 PR 4: a clustered columnstore's units planned by their rowsets' roles -- its columnstore rowset's
		// (in row and LOB) physically, an OPEN delta store's keyed by its hidden NOT NULL int, a TOMBSTONE's with no
		// key (no layout: the scan reads none of its rows), its delete bitmap (PAGE) as a CD unit keyed by its own
		// (rowgroup, tuple) --; a rowset of no role neither (spec 089 PR 1d), and a delete bitmap of no layout guarded
		// for its records.
		{
			CatalogModel model;
			CatalogTable t;
			t.schema_name = "dbo";
			t.name = "cci";
			t.shape = TableShape::Columnstore;
			t.decodable = true;
			const uint64_t cs = 0x0100000000700000ull, open_ds = 0x0100000000710000ull, tomb_ds = 0x0100000000720000ull,
						   bitmap = 0x0100000000730000ull, stray = 0x0100000000740000ull;
			auto unit = [&](uint64_t auid, uint64_t rowset, uint8_t type, uint8_t compression) {
				CatalogUnit cu;
				cu.unit.auid = auid;
				cu.unit.type = type;
				cu.unit.owner_id = rowset;
				cu.index_id = 1;
				cu.compression = compression;
				t.units.push_back(cu);
			};
			unit(0xA1, cs, 1, 3);
			unit(0xA2, cs, 2, 3);
			unit(0xA3, open_ds, 1, 0);
			unit(0xA4, open_ds, 2, 0);
			unit(0xA5, tomb_ds, 1, 0);
			unit(0xA6, bitmap, 1, 2);
			unit(0xA7, stray, 1, 0);
			CatalogPartition part;
			part.rowset_id = cs;
			part.compression = 3;
			part.layout = CatalogRowgroup::NO_LAYOUT;
			CatalogRowgroup compressed, open, tomb;
			compressed.id = 0;
			compressed.state = 3;
			open.id = 1;
			open.state = 1;
			open.delta_store = open_ds;
			open.layout = 0;
			tomb.id = 2;
			tomb.state = 4;
			tomb.delta_store = tomb_ds;
			part.rowgroups = {compressed, open, tomb};
			part.delete_bitmap = bitmap;
			part.delete_bitmap_layout = 1;
			t.partitions.push_back(part);
			RowsetLayout layout;
			layout.table = "dbo.cci";
			PhysicalColumn hidden;
			hidden.xtype = XTYPE_INT;
			hidden.offset = 4;
			hidden.ordkey = 1;
			hidden.status = 0x480;
			PhysicalColumn v;
			v.name = "v";
			v.xtype = XTYPE_INT;
			v.offset = 8;
			v.status = 0x80;
			v.null_bit = 2;
			layout.columns = {hidden, v};
			t.layouts.push_back(layout);
			// The delete bitmap's own layout: (rowgroup, tuple), two NOT NULL int columns, its key, PAGE-compressed.
			RowsetLayout bitmap_layout;
			bitmap_layout.table = "dbo.cci's delete bitmap";
			bitmap_layout.compression = 2;
			PhysicalColumn rowgroup_col, tuple_col;
			rowgroup_col.xtype = tuple_col.xtype = XTYPE_INT;
			rowgroup_col.offset = 4;
			tuple_col.offset = 8;
			rowgroup_col.ordkey = 1;
			tuple_col.ordkey = 2;
			rowgroup_col.status = tuple_col.status = 0x80;
			bitmap_layout.columns = {rowgroup_col, tuple_col};
			t.layouts.push_back(bitmap_layout);
			model.tables.push_back(t);
			const RecoveryPlan plan = PlanRecovery(model);
			auto kind = [&](uint64_t auid) -> std::string {
				auto u = plan.units.find(auid);
				if (u == plan.units.end()) {
					return plan.guarded.count(auid) ? "guarded" : "none";
				}
				const RecoveryUnit &r = u->second;
				std::string k = r.kind == RecoveryUnit::Kind::Lob	 ? "lob"
								: r.kind == RecoveryUnit::Kind::Heap ? "heap"
																	 : "clustered";
				for (const auto &c : r.key) {
					k += "/" + std::to_string(c.offset) + "+" + std::to_string(c.length) + c.order;
				}
				return k;
			};
			const std::string got = kind(0xA1) + " " + kind(0xA2) + " " + kind(0xA3) + " " + kind(0xA4) + " " +
									kind(0xA5) + " " + kind(0xA6) + " " + kind(0xA7);
			Check(got == "lob lob clustered/4+4s lob clustered clustered/1+4s/1+4s none",
				  "a columnstore's rowsets planned by role: " + got);
			Check(plan.units.count(0xA6) && plan.units.at(0xA6).cd && plan.units.at(0xA6).paged &&
					  plan.units.at(0xA6).layout && plan.units.at(0xA6).key_layout,
				  "its delete bitmap a PAGE CD unit, with its layout and its key elements' (spec 090 PR 4c)");
			// Spec 089 PR 1d: a rowset of no role -- the mapping index beside B-tree indexes (ownertype 5), which holds
			// none of the rows the scan reads -- is neither planned nor guarded, as a nonclustered index's (D2).
			Check(!plan.guarded.count(0xA7) && !plan.units.count(0xA7) && plan.guarded_by_records.empty(),
				  "a rowset of no role neither planned nor guarded");
			// Its base units -- what D11's status and restore mode's coverage are over -- are those planned: not the
			// rowset of no role; and every unit of a columnstore its catalog does not describe, which restore mode
			// guards.
			const std::vector<uint64_t> base = BaseUnitsOf(model.tables.back());
			Check(base.size() == 6 && std::find(base.begin(), base.end(), 0xA7) == base.end(),
				  "its base units: its six of a role (" + std::to_string(base.size()) + ")");
			// A delete bitmap whose layout could not be had: guarded for its records alone, exact as copied when the
			// tail holds none of them.
			model.tables.back().partitions.back().delete_bitmap_layout = CatalogRowgroup::NO_LAYOUT;
			const RecoveryPlan no_layout = PlanRecovery(model);
			Check(no_layout.guarded.count(0xA6) &&
					  no_layout.guarded.at(0xA6).find("delete bitmap") != std::string::npos &&
					  no_layout.guarded_by_records.count(0xA6) == 1 && no_layout.guarded_by_records.size() == 1,
				  "a delete bitmap of no layout guarded for its records, named");
			model.tables.back().partitions.back().delete_bitmap_layout = 1;
			// A columnstore its catalog does not describe (its rowgroups not read: 2017's compressed syscsrowgroups
			// that pass 1 could not recover) is guarded whole, none of its units waived when untouched.
			model.tables.back().decodable = false;
			model.tables.back().reason = "the columnstore metadata: syscsrowgroups could not be recovered";
			const RecoveryPlan whole = PlanRecovery(model);
			Check(BaseUnitsOf(model.tables.back()).size() == 7,
				  "one its catalog does not describe: every unit its base");
			Check(whole.units.empty() && whole.guarded.size() == 7 && whole.guarded_by_records.empty() &&
					  whole.guarded.at(0xA3).find("does not describe") != std::string::npos,
				  "a columnstore its catalog does not describe guarded whole: " + whole.guarded.at(0xA3));
		}

		// #724's fourth review: a nullable int key (undo by key off, its null bit 1). A row whose key is NULL, its
		// bytes zeros, inserted at the slot of a ghost of key 0 goes in before it -- not over it --, so the
		// EXPUNGE_ROWS of the ghost after it removes the ghost, not the row of key 1: rows NULL and 1.
		RecoveryPlan nullable = clustered_plan;
		nullable.units[UNIT].key[0].null_bit = 1;
		std::map<uint64_t, Page> ghost_zero = {{key, CopyOf(DataPage({GhostRow(0), IntRow(1)}), 1)}};
		BuiltTail null_insert;
		null_insert.Mark(2, log_op::BEGIN_XACT, 66);
		null_insert.Add(3, Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(NullIntRow()), Bytes(), Four(0)}), 66);
		null_insert.Mark(4, log_op::COMMIT_XACT, 66);
		null_insert.Add(5, Row(log_op::EXPUNGE_ROWS, CLUSTERED, 1, {}), 0);
		const RecoveredState ni = RecoverBuilt(null_insert, ghost_zero, nullable);
		const auto &nis = ni.pages.count(key) ? ni.pages.at(key).slots : std::vector<std::string>();
		Check(ni.unrecoverable.empty() && nis.size() == 2 && nis[0] == NullIntRow() && nis[1] == IntRow(1),
			  "a NULL key of zero bytes goes in before a ghost of key 0, not over it: " + PageInts(ni));
		// Its own ghost (a NULL key, ghosted) is still replaced by its re-insert -- even when the ghost's NULL keeps
		// bytes of its own: two NULLs are one key of a unique index (compared by the flag, not the bytes).
		std::string null_ghost = NullIntRow();
		null_ghost[0] = static_cast<char>(0x10 | (RECORD_GHOST_DATA << 1));
		null_ghost[4] = 0x05;
		std::map<uint64_t, Page> ghost_null = {{key, CopyOf(DataPage({null_ghost, IntRow(1)}), 1)}};
		BuiltTail null_again;
		null_again.Mark(2, log_op::BEGIN_XACT, 67);
		null_again.Add(3, Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(NullIntRow()), Bytes(), Four(0)}), 67);
		null_again.Mark(4, log_op::COMMIT_XACT, 67);
		const RecoveredState na = RecoverBuilt(null_again, ghost_null, nullable);
		const auto &nas = na.pages.count(key) ? na.pages.at(key).slots : std::vector<std::string>();
		Check(na.unrecoverable.empty() && nas.size() == 2 && nas[0] == NullIntRow() && nas[1] == IntRow(1),
			  "a NULL key re-inserted over its own ghost replaces it: " + PageInts(na));
		// An open transaction on such a unit (spec 090 PR 4a): its insert of the NULL key undone by that key -- the
		// row of NULL found, not the ghost of key 0 its bytes equal.
		BuiltTail null_open;
		null_open.Mark(2, log_op::BEGIN_XACT, 68);
		null_open.Add(3, Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(NullIntRow()), Bytes(), Four(0)}), 68);
		const RecoveredState no = RecoverBuilt(null_open, ghost_zero, nullable);
		Check(no.unrecoverable.empty() && PageInts(no) == "0g,0g,1",
			  "an open insert of a NULL key undone by its key (its ghost), beside a ghost of key 0: " + PageInts(no));

		// A compensation re-inserting a row over its own ghost on a clustered unit whose key undo cannot read (a
		// uniquifier): the ghost replaced, not shifted -- else every later record of the page lands a slot off.
		RecoveryPlan keyless = clustered_plan;
		keyless.units[UNIT].key.clear();
		std::map<uint64_t, Page> pair = {{key, CopyOf(DataPage({IntRow(1), IntRow(3)}), 1)}};
		BuiltTail undone_delete;
		undone_delete.Mark(2, log_op::BEGIN_XACT, 63);
		undone_delete.Add(3, Row(log_op::DELETE_ROWS, GHOST, 1, {AsBytes(IntRow(3))}), 63);
		undone_delete.Add(4, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(IntRow(3)), Bytes(), Four(0)}), 63,
						  LogRecord::COMPENSATION, At(2));
		undone_delete.Mark(5, log_op::ABORT_XACT, 63);
		undone_delete.Mark(6, log_op::BEGIN_XACT, 64);
		undone_delete.Add(7, Row(log_op::MODIFY_ROW, CLUSTERED, 1, {Four(3), Four(7)}, 4, 4), 64);
		undone_delete.Mark(8, log_op::COMMIT_XACT, 64);
		const RecoveredState ud = RecoverBuilt(undone_delete, pair, keyless);
		Check(ud.unrecoverable.empty() && PageInts(ud) == "1,7",
			  "a rolled-back delete on a keyless clustered unit: its row back in its slot: " + PageInts(ud));

		// The page's copy is another unit's and newer than the open insert (taken before the copy): undo looks no
		// row up there and leaves no state of it.
		RecoveredPage v_page = RecoveredPage::Formatted(PagePointer{100, 1}, OTHER_UNIT, 1, Lsn());
		v_page.slots = {IntRow(5)};
		std::map<uint64_t, Page> newer = {{key, CopyOf(v_page, 9)}};
		BuiltTail before_copy;
		before_copy.Mark(2, log_op::BEGIN_XACT, 65);
		before_copy.Add(3, Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(IntRow(5)), Bytes(), Four(0)}), 65);
		const RecoveredState bc = RecoverBuilt(before_copy, newer, two_units);
		Check(bc.unrecoverable.count(UNIT) == 1 && !bc.pages.count(key),
			  "another unit's newer copy is neither searched nor taken into the recovered pages");

		// A catalog row the tail inserts for a rowset or a unit made in the tail names its table by its owner: a
		// partition function's SPLIT (measured on 2025: a sysrowsets and a sysallocunits row inserted, no row of an
		// existing id changed).
		RecoveryPlan owned = clustered_plan;
		owned.units[UNIT].object_id = 77;
		owned.units[UNIT].rowset_id = 0x0100000000640000ull;
		auto inserted = [&](DefiningUnit::Id key_kind, DefiningUnit::Id owner_kind, const std::string &row) {
			RecoveryPlan p = owned;
			DefiningUnit &d = p.defining[CATALOG_UNIT];
			d.id = key_kind;
			d.table = key_kind == DefiningUnit::Id::Rowset ? "sysrowsets" : "sysallocunits";
			d.owner_at = 13;
			d.owner = owner_kind;
			BuiltTail t;
			t.Mark(2, log_op::BEGIN_XACT, 62);
			BuiltRecord ins = Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(row)});
			ins.record.allocation_unit = CATALOG_UNIT;
			t.Add(3, std::move(ins), 62);
			t.Mark(4, log_op::COMMIT_XACT, 62);
			return RecoverBuilt(t, page_of_u, p).unrecoverable.count(UNIT) == 1;
		};
		auto le = [](uint64_t v, size_t n) {
			std::string s;
			for (size_t i = 0; i < n; i++) {
				s.push_back(static_cast<char>(v >> (8 * i)));
			}
			return s;
		};
		const std::string head("\x10\x00\x20\x00", 4);
		const std::string new_rowset = le(0x0100000000990000ull, 8);
		Check(inserted(DefiningUnit::Id::Rowset, DefiningUnit::Id::ObjectIndex,
					   head + new_rowset + std::string(1, '\x01') + le(77, 4) + le(1, 4) + std::string(8, '\0')),
			  "a sysrowsets row inserted for a new rowset of the table names it (idmajor)");
		Check(!inserted(DefiningUnit::Id::Rowset, DefiningUnit::Id::ObjectIndex,
						head + new_rowset + std::string(1, '\x01') + le(77, 4) + le(2, 4) + std::string(8, '\0')),
			  "one for a nonclustered index (idminor 2) names nothing");
		Check(inserted(DefiningUnit::Id::AllocationUnit, DefiningUnit::Id::Rowset,
					   head + le(0x0100000000aa0000ull, 8) + std::string(1, '\x02') + le(0x0100000000640000ull, 8) +
						   std::string(8, '\0')),
			  "a sysallocunits row inserted for a unit of an existing rowset names its table (ownerid)");
	}

	std::cout << "A copy's records" << std::endl;
	{
		// A version ghost (a row deleted under row versioning: no fixed part) is no row: its slot keeps
		// its first byte and version tag, by which accelerated database recovery finds the row again.
		RecoveredPage versioned =
			DataPage({IntRow(1), std::string("\x4e\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00", 14)});
		bool read = true;
		RecoveredPage back;
		try {
			back = RecoveredPage::FromCopy(CopyOf(versioned, 1));
		} catch (FormatError &) {
			read = false;
		}
		Check(read && back.slots.size() == 2 && back.slots[1].size() == 15 &&
				  (static_cast<uint8_t>(back.slots[1][0]) & 0x4e) == 0x4e,
			  "a version ghost keeps its first byte and its tag, no row");
		RecoveredPage damaged = DataPage({IntRow(1), std::string("\x10\x00\xff\x7f", 4)});
		bool refused = false;
		try {
			(void)RecoveredPage::FromCopy(CopyOf(damaged, 1));
		} catch (FormatError &) {
			refused = true;
		}
		Check(refused, "a copied record that does not read is refused, not taken as an empty slot");
		Page many = CopyOf(DataPage({IntRow(1)}), 1);
		Put16(many.bytes, 22, 5000);
		many.header = ReadPageHeader(many.bytes.data());
		bool past = false;
		try {
			(void)RecoveredPage::FromCopy(many);
		} catch (FormatError &) {
			past = true;
		}
		Check(past, "a copy whose slot count runs past a page is refused, not read as empty");
	}
}

// Spec 090 C2b (review of #820): a redo stage whose run gave a unit up on a page's copy, no state of the page made, is
// not resumed from when a later log backup carries the page -- the whole path's run, over that copy, may not give it
// up --; with nothing carried it is, the unit given up as before.
static void StageFailedCopyChecks() {
	std::cout << "Redo stages: a unit given up on a page's copy, with no state of the page" << std::endl;
	RecoveryPlan plan;
	plan.units[UNIT].table = "dbo.t";
	// Page 100's copy is another unit's: UNIT's MODIFY_ROW on it gives UNIT up, and no state of the page is made.
	RecoveredPage other = RecoveredPage::Formatted(PagePointer{100, 1}, OTHER_UNIT, 1, Lsn());
	other.slots = {IntRow(1)};
	const std::map<uint64_t, Page> copies = {{RecoveredState::PageKey(1, 100), CopyOf(other, 1)}};
	const PageFetch fetch = [&copies](uint16_t file, uint32_t page, Page &out, bool) {
		auto it = copies.find(RecoveredState::PageKey(file, page));
		if (it == copies.end()) {
			return PageState::NotLive;
		}
		out = it->second;
		return PageState::Present;
	};
	BuiltTail tail;
	tail.Add(5, Row(log_op::MODIFY_ROW, 0x01, 0, {Bytes(4, 0), Bytes(4, 1)}, 4, 4), 0);
	size_t i = 0;
	const LogRecordSource next = [&tail, &i](LogRecord &r) {
		if (i == tail.records.size()) {
			return false;
		}
		BuiltRecord &b = tail.records[i++];
		r = b.record;
		r.bytes = b.bytes.data();
		r.length = static_cast<uint16_t>(b.bytes.size());
		return true;
	};
	TailBounds bounds;
	bounds.first = bounds.last = At(100000);
	const LogMap map;
	RecoveryRun early(fetch, plan, nullptr, map);
	early.Redo(next, bounds);
	std::vector<uint8_t> stage;
	early.Save([&stage](const uint8_t *b, size_t n) { stage.insert(stage.end(), b, b + n); });
	const RecoveredState alone = early.Finish(bounds);
	Check(alone.unrecoverable.count(UNIT) && alone.pages.empty(),
		  "a record on a page whose copy is another unit's gives its unit up, no state of the page kept");
	auto source = [&stage](size_t &at) {
		return StageSource([&stage, &at](uint8_t *out, size_t n) {
			if (at + n > stage.size()) {
				throw FormatError("the stage read past its end");
			}
			std::memcpy(out, stage.data() + at, n);
			at += n;
		});
	};
	const uint64_t key = RecoveredState::PageKey(1, 100);
	size_t at = 0;
	RecoveryRun carried(fetch, plan, nullptr, map);
	Check(!carried.Load(source(at), [key](uint64_t k) { return k == key; }),
		  "not resumed from when a later log backup carries the page the unit was given up on");
	at = 0;
	RecoveryRun resumed(fetch, plan, nullptr, map);
	const bool loaded = resumed.Load(source(at), [](uint64_t) { return false; });
	Check(loaded && at == stage.size() && resumed.Finish(bounds).unrecoverable.count(UNIT),
		  "resumed from with nothing carried, the unit given up as the run before it gave it up");
	// The page's liveness was read from PFS 1:1 and GAM / SGAM 1:2 / 1:3 (its copy fetched as live): a later log
	// backup carrying one of them -- a BULK_LOGGED one carries its interval's -- changes what the whole path's run
	// fetches; another page carried does not.
	for (uint32_t allocation : {1u, 2u, 3u}) {
		at = 0;
		RecoveryRun over(fetch, plan, nullptr, map);
		Check(!over.Load(source(at), [allocation](uint64_t k) { return k == RecoveredState::PageKey(1, allocation); }),
			  "not resumed from when a later log backup carries allocation page 1:" + std::to_string(allocation) +
				  ", which the stage's liveness was read from");
	}
	at = 0;
	RecoveryRun unrelated(fetch, plan, nullptr, map);
	Check(unrelated.Load(source(at), [](uint64_t k) { return k == RecoveredState::PageKey(1, 8100); }),
		  "resumed from when a later log backup carries a page of another PFS interval");

	// A copy that does not read (its slot count past a page): the unit given up, no state; and an IAM record on a page
	// that is not an IAM page (pass 1): its unit given up, no state. Each page's key kept for Load.
	auto refused = [&](const RecoveryPlan &p, const std::map<uint64_t, Page> &pages, BuiltTail &t, uint32_t page,
					   const std::string &what) {
		const PageFetch f = [&pages](uint16_t file, uint32_t id, Page &out, bool) {
			auto it = pages.find(RecoveredState::PageKey(file, id));
			if (it == pages.end()) {
				return PageState::NotLive;
			}
			out = it->second;
			return PageState::Present;
		};
		size_t n = 0;
		const LogRecordSource records = [&t, &n](LogRecord &r) {
			if (n == t.records.size()) {
				return false;
			}
			BuiltRecord &b = t.records[n++];
			r = b.record;
			r.bytes = b.bytes.data();
			r.length = static_cast<uint16_t>(b.bytes.size());
			return true;
		};
		RecoveryRun run(f, p, nullptr, map);
		run.Redo(records, bounds);
		std::vector<uint8_t> saved;
		run.Save([&saved](const uint8_t *b, size_t len) { saved.insert(saved.end(), b, b + len); });
		const RecoveredState done = run.Finish(bounds);
		size_t from = 0;
		RecoveryRun again(f, p, nullptr, map);
		const bool taken = again.Load(StageSource([&saved, &from](uint8_t *out, size_t len) {
										  if (from + len > saved.size()) {
											  throw FormatError("the stage read past its end");
										  }
										  std::memcpy(out, saved.data() + from, len);
										  from += len;
									  }),
									  [page](uint64_t k) { return k == RecoveredState::PageKey(1, page); });
		Check(done.unrecoverable.count(UNIT) && done.pages.empty() && !taken,
			  what + ": its unit given up with no state, the stage not resumed from when the page is carried");
	};
	Page unreadable = CopyOf(DataPage({IntRow(1)}), 1);
	unreadable.header.slot_count = 5000;
	BuiltTail on_unreadable;
	on_unreadable.Add(5, Row(log_op::MODIFY_ROW, 0x01, 0, {Bytes(4, 0), Bytes(4, 1)}, 4, 4), 0);
	refused(plan, {{RecoveredState::PageKey(1, 100), unreadable}}, on_unreadable, 100, "a copy that does not read");
	RecoveryPlan pass1;
	pass1.allocation = true;
	pass1.units[UNIT].table = "dbo.t";
	BuiltRecord bits = Row(log_op::SET_BITS, 0x0a, 1, {});
	bits.bytes.resize(std::max<size_t>(bits.bytes.size(), 56), 0);
	Put16(bits.bytes, 48, 32);
	Put16(bits.bytes, 50, 1);
	Put16(bits.bytes, 52, 1);
	bits.record.page = 200;
	bits.record.fixed_length = 54;
	BuiltTail on_data;
	on_data.Add(5, std::move(bits), 0);
	refused(pass1, {{RecoveredState::PageKey(1, 200), CopyOf(DataPage({IntRow(1)}), 1)}}, on_data, 200,
			"an IAM record on a page that is not an IAM page");
}

// Spec 090 C4 (acceptance 9): test/backup/log_record_kinds.txt -- every kind of log record the oracle lane meets, and
// what recovery does with it -- is the redo's own choice (RecordKindOf), line by line; its names are the ones
// mssql_backup_transaction_records lists (LogOperationName / LogContextName), each a code the reader knows.
static void RecordKindChecks() {
	std::cout << "The log record kinds the oracle lane meets, against the redo's choice" << std::endl;
	std::ifstream in("test/backup/log_record_kinds.txt");
	Check(in.good(), "test/backup/log_record_kinds.txt opens");
	auto code_of = [](const std::string &name, std::string (*name_of)(uint8_t), int &code) {
		for (int c = 0; c < 256; c++) {
			if (name_of(static_cast<uint8_t>(c)) == name) {
				code = c;
				return true;
			}
		}
		return false;
	};
	std::string line;
	size_t lines = 0;
	std::set<std::pair<int, std::string>> seen;
	while (std::getline(in, line)) {
		if (line.empty() || line[0] == '#') {
			continue;
		}
		std::vector<std::string> parts;
		size_t at = 0;
		for (size_t bar; (bar = line.find('|', at)) != std::string::npos; at = bar + 1) {
			parts.push_back(line.substr(at, bar - at));
		}
		parts.push_back(line.substr(at));
		Check(parts.size() == 4, "operation|context|kind|why: " + line);
		if (parts.size() != 4) {
			continue;
		}
		const std::string boot_suffix = " on 1:9";
		std::string context = parts[1];
		const bool on_boot_page =
			context.size() > boot_suffix.size() &&
			context.compare(context.size() - boot_suffix.size(), boot_suffix.size(), boot_suffix) == 0;
		if (on_boot_page) {
			context.resize(context.size() - boot_suffix.size());
		}
		int op = -1;
		int ctx = -1;
		Check(code_of(parts[0], LogOperationName, op) && parts[0].find("0x") == std::string::npos,
			  "an operation the reader names: " + parts[0]);
		Check(code_of(context, LogContextName, ctx) && context.find("0x") == std::string::npos,
			  "a context the reader names: " + parts[1]);
		Check(seen.insert({op * 256 + ctx, on_boot_page ? "1:9" : ""}).second, "listed once: " + line);
		LogRecord r;
		r.op = static_cast<uint8_t>(op);
		r.context = static_cast<uint8_t>(ctx);
		r.has_page = true;
		r.file = 1;
		r.page = on_boot_page ? 9 : 100;
		r.has_slot = true;
		Check(RecordKindName(RecordKindOf(r)) == parts[2], "redo takes " + parts[0] + " in " + parts[1] + " as " +
															   RecordKindName(RecordKindOf(r)) + ", the list says " +
															   parts[2]);
		lines++;
	}
	Check(lines >= 70, "the list holds the census's kinds (" + std::to_string(lines) + ")");
}

// Spec 090 C4 (review of #824): pass 1 redoes the boot page's row -- a MODIFY_ROW on 1:9 of BOOT_PAGE_UNIT, in any
// context -- and nothing else of that unit (the allocation pages' records are no planned unit's); a record of the row
// it cannot apply, or one on 1:9 naming another unit, gives the boot page up (its copy read, the check after recovery
// naming why: OpenedBackup::Recovered).
static void BootPageChecks() {
	std::cout << "Recovery of a built tail: the boot page's row (pass 1)" << std::endl;
	const RecoveryPlan plan = PlanCatalogRecovery(CatalogModel());
	Check(plan.units.count(BOOT_PAGE_UNIT) == 1 && plan.units.size() == 1, "pass 1 plans the boot page's unit");
	RecoveredPage boot = RecoveredPage::Formatted(PagePointer{9, 1}, BOOT_PAGE_UNIT, 13, Lsn());
	std::string row(400, '\0');
	row[2] = static_cast<char>(400 & 0xff);	 // statusA 0x00, its fixed part 400 bytes long
	row[3] = static_cast<char>(400 >> 8);
	row[314] = static_cast<char>(0xa0);	 // the level, 160
	boot.slots = {row};
	const std::map<uint64_t, Page> copies = {{RecoveredState::PageKey(1, 9), CopyOf(boot, 1)}};
	auto boot_row = [](uint8_t context, uint16_t offset, uint8_t before, uint8_t after) {
		BuiltRecord b = Row(log_op::MODIFY_ROW, context, 0, {Bytes(1, before), Bytes(1, after)}, offset, 1);
		b.record.page = 9;
		b.record.allocation_unit = BOOT_PAGE_UNIT;
		return b;
	};
	auto byte_at = [](const RecoveredState &s, size_t at) {
		auto it = s.pages.find(RecoveredState::PageKey(1, 9));
		return it == s.pages.end() || it->second.slots.empty() || it->second.slots[0].size() <= at
				   ? -1
				   : static_cast<int>(static_cast<uint8_t>(it->second.slots[0][at]));
	};
	auto level = [&byte_at](const RecoveredState &s) { return byte_at(s, 314); };
	BuiltTail tail;
	tail.Add(3, boot_row(0x17, 336, 0, 1), 0);	// a checkpoint's (no transaction)
	tail.Mark(4, log_op::BEGIN_XACT, 40);
	tail.Add(5, boot_row(0x14, 314, 0xa0, 0x8c), 40);  // SET COMPATIBILITY_LEVEL = 140
	tail.Mark(6, log_op::COMMIT_XACT, 40);
	tail.Add(7, boot_row(0x0d, 336, 1, 2), 0);	// the next object id's context
	// A record of the allocation pages' (the same unit): no planned unit's, nothing given up.
	BuiltRecord header = Row(log_op::MODIFY_ROW, 0x11, 0, {Bytes(4, 0), Bytes(4, 1)}, 0, 4);
	header.record.page = 0;
	header.record.allocation_unit = BOOT_PAGE_UNIT;
	tail.Add(8, std::move(header), 0);
	const RecoveredState s = RecoverBuilt(tail, copies, plan);
	Check(
		level(s) == 0x8c && byte_at(s, 336) == 2 && s.unrecoverable.empty(),
		"the boot page's row redone in every context (0x14 the level, 0x17 then 0x0d byte 336), the allocation pages' "
		"record no planned unit's: level " +
			std::to_string(level(s)) + ", byte 336 " + std::to_string(byte_at(s, 336)) +
			(s.unrecoverable.empty() ? "" : " / " + s.unrecoverable.begin()->second));
	BuiltTail past;
	past.Add(3, boot_row(0x14, 1000, 0, 1), 0);	 // past its 400 bytes
	const RecoveredState p = RecoverBuilt(past, copies, plan);
	Check(p.unrecoverable.count(BOOT_PAGE_UNIT) && level(p) == -1,
		  "a record of the row it cannot apply gives the boot page up, no state of it kept");
	BuiltTail other;
	BuiltRecord named = boot_row(0x14, 314, 0xa0, 0x8c);
	named.record.allocation_unit = UNIT;
	other.Add(3, std::move(named), 0);
	RecoveryPlan with_unit = plan;	// the unit it names planned too: the record is still no unit's
	with_unit.units[UNIT].table = "dbo.t";
	const RecoveredState o = RecoverBuilt(other, copies, with_unit);
	Check(o.unrecoverable.count(BOOT_PAGE_UNIT) &&
			  o.unrecoverable.at(BOOT_PAGE_UNIT).find("naming allocation unit") != std::string::npos &&
			  !o.unrecoverable.count(UNIT),
		  "a record on 1:9 naming another unit gives the boot page up, by name, and not the unit it names");
	BuiltTail slotless;
	BuiltRecord no_slot = boot_row(0x14, 314, 0xa0, 0x8c);
	no_slot.record.has_slot = false;
	slotless.Add(3, std::move(no_slot), 0);
	const RecoveredState n = RecoverBuilt(slotless, copies, plan);
	Check(n.unrecoverable.count(BOOT_PAGE_UNIT) &&
			  n.unrecoverable.at(BOOT_PAGE_UNIT).find("no slot") != std::string::npos,
		  "a record on 1:9 with no slot gives the boot page up, by name");
}

// Spec 090 (row counts, review of #827): a rowset's count set by a transaction open at a version's LastLSN does not
// stand there (undone), and stands at a later one where the transaction committed -- the same whether that version
// reads the whole path or resumes over the earlier one's redo stage, which reads none of these records again.
static void RowCountBaseStageChecks() {
	std::cout << "Redo stages: a row count set by a transaction open at the stage's LastLSN" << std::endl;
	static constexpr uint64_t ROWSET = 0x0102030405060708ull;
	static constexpr uint64_t T = 31;
	RecoveryPlan plan;
	plan.allocation = true;	 // pass 1's
	plan.units[UNIT].table = "sys.sysrowsets";
	plan.row_counts_unit = UNIT;
	plan.rowset_id_at = 4;	// a row of the rowset id (8 bytes at 4) and its count (8 bytes at 12)
	plan.row_count_at = 12;
	std::string row("\x10\x00\x14\x00", 4);
	row.append(reinterpret_cast<const char *>(&ROWSET), 8);
	row.append(8, '\0');
	row.append("\x02\x00\x00", 3);
	RecoveredPage page = RecoveredPage::Formatted(PagePointer{100, 1}, UNIT, 1, Lsn());
	page.slots = {row};
	const std::map<uint64_t, Page> copies = {{RecoveredState::PageKey(1, 100), CopyOf(page, 1)}};
	const PageFetch fetch = [&copies](uint16_t file, uint32_t p, Page &out, bool) {
		auto it = copies.find(RecoveredState::PageKey(file, p));
		if (it == copies.end()) {
			return PageState::NotLive;
		}
		out = it->second;
		return PageState::Present;
	};
	// T sets the count (a TRUNCATE's rcrows) at block 20; the first version ends at 50, T commits at 60, the second
	// version ends at 100.
	Bytes count(8, 0);
	count[0] = 7;
	Bytes key(9, 0);
	key[0] = 0x16;
	std::memcpy(&key[1], &ROWSET, 8);
	BuiltTail tail;
	tail.Mark(10, log_op::BEGIN_XACT, T);
	tail.Add(20, Row(log_op::MODIFY_ROW, 0x01, 0, {Bytes(8, 0), count, key}, 12, 8), T);
	tail.Mark(60, log_op::COMMIT_XACT, T);
	auto from = [&tail](size_t first) {
		auto i = std::make_shared<size_t>(first);
		return LogRecordSource([&tail, i](LogRecord &r) {
			if (*i == tail.records.size()) {
				return false;
			}
			BuiltRecord &b = tail.records[(*i)++];
			r = b.record;
			r.bytes = b.bytes.data();
			r.length = static_cast<uint16_t>(b.bytes.size());
			return true;
		});
	};
	TailBounds first, second;
	first.first = second.first = At(1);
	first.last = At(50);
	second.last = At(100);
	LogMap open_map, committed_map;
	open_map.transactions[T].begin = committed_map.transactions[T].begin = At(10);
	open_map.transactions[T].last = At(20);
	committed_map.transactions[T].last = committed_map.transactions[T].end = At(60);
	committed_map.transactions[T].committed = true;
	auto base_of = [](const RecoveredState &s) {
		auto b = s.row_count_base.find(ROWSET);
		return b == s.row_count_base.end() ? std::string("none") : b->second.ToDecimal();
	};

	RecoveryRun early(fetch, plan, nullptr, open_map);
	early.Redo(from(0), first);
	std::vector<uint8_t> stage;
	early.Save([&stage](const uint8_t *b, size_t n) { stage.insert(stage.end(), b, b + n); });
	const std::string alone = base_of(early.Finish(first));
	Check(alone == "none", "a count set by a transaction open at LastLSN is not a base there: " + alone);
	auto source = [&stage](size_t &at) {
		return StageSource([&stage, &at](uint8_t *out, size_t n) {
			if (at + n > stage.size()) {
				throw FormatError("the stage read past its end");
			}
			std::memcpy(out, stage.data() + at, n);
			at += n;
		});
	};
	RecoveryRun whole(fetch, plan, nullptr, committed_map);
	whole.Redo(from(0), second);
	const std::string fresh = base_of(whole.Finish(second));
	Check(fresh == At(20).ToDecimal(), "read whole, the count T set is the base once T committed: " + fresh);
	size_t at = 0;
	RecoveryRun resumed(fetch, plan, nullptr, committed_map);
	const bool loaded = resumed.Load(source(at), [](uint64_t) { return false; });
	resumed.Redo(from(2), second);	// the records after the stage's: T's COMMIT
	const std::string over = base_of(resumed.Finish(second));
	Check(loaded && at == stage.size() && over == fresh,
		  "resumed over the stage, the same base as read whole: " + over + ", " + fresh);
	at = 0;
	RecoveryRun still_open(fetch, plan, nullptr, open_map);
	const bool reloaded = still_open.Load(source(at), [](uint64_t) { return false; });
	Check(reloaded && base_of(still_open.Finish(second)) == "none",
		  "resumed over the stage with T still open at the later LastLSN: no base");
}

// Spec 090 (row counts): the rows' pass counts the rows a unit's records insert and delete, but those whose record says
// it changes no count (byte 60's 0x80): a forwarded record inserted, a stub deleted, a row a LOP_HOBT_DELTA counts, and
// the compensation of each; the records undone are taken back.
static void RowCountChecks() {
	std::cout << "Recovery of a built tail: the rows a unit's records count" << std::endl;
	RecoveryPlan plan;
	plan.units[UNIT].table = "dbo.h";
	plan.units[UNIT].rowset_id = 1;
	std::string forwarded = IntRow(2);
	forwarded[0] = static_cast<char>(0x10 | (RECORD_FORWARDED << 1));
	auto count = [](const RecoveredState &s) {
		auto it = s.row_delta.find(UNIT);
		return it == s.row_delta.end() ? 0 : it->second;
	};
	auto insert = [](uint16_t slot, int32_t value) {
		return Row(log_op::INSERT_ROWS, 0x01, slot, {AsBytes(IntRow(value))});
	};
	auto undo_insert = [](uint16_t slot) { return Row(log_op::DELETE_ROWS, 0x01, slot, {}); };
	auto uncounted = [](BuiltRecord b) {
		b.bytes[60] |= 0x80;
		return b;
	};
	// T60: a row inserted (3), a forwarded record inserted (4: a row moved, no row), both rolled back (their
	// compensations log no image).
	BuiltTail rolled;
	rolled.Mark(2, log_op::BEGIN_XACT, 60);
	rolled.Add(3, insert(0, 1), 60, 0, At(2));
	rolled.Add(4, uncounted(Row(log_op::INSERT_ROWS, 0x01, 1, {AsBytes(forwarded)})), 60, 0, At(3));
	rolled.Add(6, uncounted(undo_insert(1)), 60, LogRecord::COMPENSATION, At(3));
	rolled.Add(7, undo_insert(0), 60, LogRecord::COMPENSATION, At(2));
	rolled.Mark(8, log_op::ABORT_XACT, 60);
	const RecoveredState r = RecoverBuilt(rolled, {}, plan);
	Check(count(r) == 0,
		  "a rolled-back insert and a rolled-back forwarding count nothing: " + std::to_string(count(r)));
	// T61: two rows inserted and left open at LastLSN: undone, taken back.
	BuiltTail open;
	open.Mark(2, log_op::BEGIN_XACT, 61);
	open.Add(3, insert(0, 1), 61, 0, At(2));
	open.Add(4, insert(1, 2), 61, 0, At(3));
	const RecoveredState o = RecoverBuilt(open, {}, plan);
	Check(count(o) == 0, "rows inserted by a transaction open at LastLSN are taken back: " + std::to_string(count(o)));
	// T62: committed -- a row deleted (a primary record), two inserted.
	BuiltTail done;
	done.Mark(2, log_op::BEGIN_XACT, 62);
	done.Add(3, insert(0, 1), 62, 0, At(2));
	done.Add(4, insert(1, 2), 62, 0, At(3));
	done.Add(5, Row(log_op::DELETE_ROWS, 0x01, 0, {AsBytes(IntRow(1))}), 62, 0, At(4));
	done.Mark(6, log_op::COMMIT_XACT, 62);
	const RecoveredState d = RecoverBuilt(done, {}, plan);
	Check(count(d) == 1, "two rows inserted and one deleted, committed: +1, " + std::to_string(count(d)));
	// T63 - T65: an INSERT ... SELECT whose rows, after the first page's, its LOP_HOBT_DELTA counts.
	auto load = [&](BuiltTail &tail, uint64_t t) {
		tail.Mark(2, log_op::BEGIN_XACT, t);
		tail.Add(3, insert(0, 1), t, 0, At(2));
		tail.Add(4, uncounted(insert(1, 2)), t, 0, At(3));
		tail.Add(5, uncounted(insert(2, 3)), t, 0, At(4));
	};
	BuiltTail loaded;
	load(loaded, 63);
	loaded.Mark(8, log_op::COMMIT_XACT, 63);
	const RecoveredState l = RecoverBuilt(loaded, {}, plan);
	Check(count(l) == 1, "a load's rows its HOBT_DELTA counts are not counted here: +1, " + std::to_string(count(l)));
	BuiltTail left_open;
	load(left_open, 64);
	const RecoveredState p = RecoverBuilt(left_open, {}, plan);
	Check(count(p) == 0, "nor taken back when the load is open at LastLSN: " + std::to_string(count(p)));
	BuiltTail undone;
	load(undone, 65);
	undone.Add(9, uncounted(undo_insert(2)), 65, LogRecord::COMPENSATION, At(4));
	undone.Add(10, uncounted(undo_insert(1)), 65, LogRecord::COMPENSATION, At(3));
	undone.Add(11, undo_insert(0), 65, LogRecord::COMPENSATION, At(2));
	undone.Mark(20, log_op::ABORT_XACT, 65);
	const RecoveredState u = RecoverBuilt(undone, {}, plan);
	Check(count(u) == 0, "a load rolled back counts nothing: " + std::to_string(count(u)));
	// T66: a forwarded row's DELETE -- its forwarded record the row's, its stub none -- rolled back.
	std::string stub(9, '\0');
	stub[0] = static_cast<char>(RECORD_FORWARDING_STUB << 1);
	BuiltTail moved;
	moved.Mark(2, log_op::BEGIN_XACT, 66);
	moved.Add(3, insert(0, 1), 66, 0, At(2));
	moved.Add(4, uncounted(Row(log_op::INSERT_ROWS, 0x01, 1, {AsBytes(stub)})), 66, 0, At(3));
	moved.Add(5, Row(log_op::DELETE_ROWS, 0x01, 0, {AsBytes(IntRow(1))}), 66, 0, At(4));
	moved.Add(6, uncounted(Row(log_op::DELETE_ROWS, 0x01, 1, {AsBytes(stub)})), 66, 0, At(5));
	moved.Add(7, uncounted(Row(log_op::INSERT_ROWS, 0x01, 1, {AsBytes(stub)})), 66, LogRecord::COMPENSATION, At(5));
	moved.Add(8, insert(0, 1), 66, LogRecord::COMPENSATION, At(4));
	moved.Mark(9, log_op::COMMIT_XACT, 66);
	const RecoveredState m = RecoverBuilt(moved, {}, plan);
	Check(count(m) == 1, "a forwarded row deleted and put back is the one row it was: " + std::to_string(count(m)));
	// T67: a shrink's SwapPage: a page's rows put on another as one insert, no delete logged; and a user's insert.
	for (const char *name : {"SwapPage", "MoveRowsLeft"}) {
		std::vector<uint8_t> utf16;
		for (const char *c = name; *c; c++) {
			utf16.push_back(static_cast<uint8_t>(*c));
			utf16.push_back(0);
		}
		BuiltTail swapped;
		BuiltRecord begin = Row(log_op::BEGIN_XACT, 0, 0, {utf16});
		begin.record.has_page = begin.record.has_slot = begin.record.has_allocation_unit = false;
		swapped.Add(2, std::move(begin), 67);
		swapped.Add(3, insert(0, 1), 67, 0, At(2));
		swapped.Mark(4, log_op::COMMIT_XACT, 67);
		swapped.Mark(5, log_op::BEGIN_XACT, 68);
		swapped.Add(6, insert(1, 2), 68, 0, At(5));
		swapped.Mark(7, log_op::COMMIT_XACT, 68);
		const RecoveredState w = RecoverBuilt(swapped, {}, plan);
		Check(count(w) == 1,
			  std::string(name) + "'s insert moves rows, the user's is one: " + std::to_string(count(w)));
	}
	// The version cleaner's records: a REVERT_ROW (in a system transaction of its own) counts what it says, a
	// STRIP_VERSIONS (in none) the ghosts made rows again less the rows removed.
	auto cleaned = [&](std::vector<BuiltRecord> records) {
		BuiltTail tail;
		tail.Mark(2, log_op::BEGIN_XACT, 69);
		tail.Add(3, insert(0, 1), 69, 0, At(2));
		tail.Add(4, insert(1, 2), 69, 0, At(3));
		tail.Mark(5, log_op::COMMIT_XACT, 69);
		uint32_t at = 6;
		for (auto &b : records) {
			if (b.record.op == log_op::REVERT_ROW) {
				tail.Mark(at, log_op::BEGIN_XACT, 70 + at);
				tail.Add(at + 1, std::move(b), 70 + at, 0, At(at));
				tail.Mark(at + 2, log_op::COMMIT_XACT, 70 + at);
			} else {
				tail.Add(at, std::move(b), 0);
			}
			at += 3;
		}
		const RecoveredState s = RecoverBuilt(tail, {}, plan);
		return s.unrecoverable.empty() ? count(s) : -100;
	};
	Check(cleaned({Row(log_op::REVERT_ROW, 0x01, 1, {Bytes(), {0xff, 0xff, 0xff, 0xff}})}) == 1,
		  "a row the version cleaner takes away counts as its record says: -1");
	Check(cleaned({Row(log_op::REVERT_ROW, 0x01, 2, {AsBytes(IntRow(3)), {1, 0, 0, 0}})}) == 3,
		  "one it puts back in an empty slot: +1");
	Check(cleaned({Row(log_op::REVERT_ROW, 0x01, 1, {AsBytes(IntRow(3)), Bytes()})}) == 2,
		  "a row put back over another form of it: no change");
	Check(cleaned({Row(log_op::REVERT_ROW, 0x01, 1, {AsBytes(IntRow(3)), {0xff, 0xff, 0xff, 0xff}})}) == 1,
		  "a ghost put back over a row: -1");
	auto strip = [&](const Bytes &dropped, const Bytes &ghosts, const Bytes &removed, uint8_t freed, uint8_t rows,
					 const Bytes &uncounted_rows = Bytes()) {
		BuiltRecord b = Row(log_op::STRIP_VERSIONS, 0x1a, 0, {dropped, ghosts, removed, Bytes(), uncounted_rows});
		b.bytes[48] = freed;
		b.bytes[52] = rows;
		return b;
	};
	std::string ghost = IntRow(3);
	ghost[0] = static_cast<char>((ghost[0] & ~0x0e) | (RECORD_GHOST_DATA << 1) | 0x40);
	ghost.append(14, '\0');
	const uint8_t row = static_cast<uint8_t>(IntRow(1).size());
	Check(cleaned({strip({0}, {0}, {2}, row, 1)}) == 1, "a STRIP_VERSIONS that removes a row: -1");
	Check(cleaned({strip({0}, {0}, {2}, row, 1, {1, 0, 0, 0, 0, 0, 0, 0})}) == 2,
		  "one that removes a row no count held: no change");
	Check(cleaned({strip({0}, {0}, {2}, row, 1, {0, 0, 0, 0x80, 0, 0, 0, 0})}) == 1 &&
			  cleaned({strip({0}, {0}, {2}, row, 1, {1, 0, 0, 0, 1, 0, 0, 0})}) == 1,
		  "more of them than it removes is no count of them");
	Check(cleaned({uncounted(insert(2, 3)), Row(log_op::REVERT_ROW, 0x01, 2, {AsBytes(ghost), Bytes()}),
				   strip({0}, {4}, {0}, 14, 1)}) == 3,
		  "one that makes a ghost a row again: +1");
	// A recovery under row versions is given the transactions it undoes, or is refused.
	bool refused = false;
	try {
		TailBounds bounds;
		bounds.row_versions = true;
		const PageFetch no_pages;
		const LogMap no_map;
		RecoveryRun run(no_pages, plan, nullptr, no_map);
		run.Redo([](LogRecord &) { return false; }, bounds);
	} catch (const std::logic_error &) {
		refused = true;
	}
	Check(refused, "row versions without the undone transactions: refused");
}

// Review of #743: the log map takes nothing at or past LastLSN, as the fuzzy summary does -- a COMMIT there would end
// a transaction RESTORE rolls back, a FORMAT_PAGE there move a page's owner.
static void MapBoundChecks() {
	constexpr uint8_t HEAP = 0x01;
	BuiltTail t;
	t.Mark(2, log_op::BEGIN_XACT, 47);
	t.Add(3, Row(log_op::INSERT_ROWS, HEAP, 0, {AsBytes(IntRow(9))}), 47);
	BuiltRecord laid = Row(log_op::FORMAT_PAGE, HEAP, 0xFFFF, {});
	laid.record.page = 101;
	laid.record.allocation_unit = OTHER_UNIT;
	t.Add(6, std::move(laid), 0);
	t.Mark(7, log_op::COMMIT_XACT, 47);
	const auto build = [&t](const Lsn &last) {
		LogMapBuilder builder(last);
		for (auto &b : t.records) {
			LogRecord r = b.record;
			r.bytes = b.bytes.data();
			r.length = static_cast<uint16_t>(b.bytes.size());
			builder.Add(r);
		}
		return builder.Finish(LogRuns());
	};
	const LogMap bounded = build(At(5)), whole = build(Lsn());
	Check(bounded.transactions.count(47) && bounded.transactions.at(47).Open() && bounded.records == 2 &&
			  !bounded.formats.count(RecoveredState::PageKey(1, 101)),
		  "the log map: a COMMIT and a FORMAT_PAGE past LastLSN not taken (the transaction open at LastLSN)");
	Check(whole.transactions.count(47) && !whole.transactions.at(47).Open() &&
			  whole.formats.count(RecoveredState::PageKey(1, 101)),
		  "the log map with no bound: the same records taken");
}

// ---------------------------------------------------------------- undo by key, every key shape (spec 090 PR 4a)
static std::string Hex(const std::string &hex) {
	std::string out;
	for (size_t i = 0; hex != "-" && i + 1 < hex.size(); i += 2) {
		out.push_back(static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16)));
	}
	return out;
}

static RecoveryKeyColumn VarKey(int16_t n, char order, uint16_t null_bit = 0) {
	RecoveryKeyColumn c;
	c.offset = static_cast<int16_t>(-n);
	c.order = order;
	c.null_bit = null_bit;
	return c;
}

static RecoveryKeyColumn UniquifierKey(int16_t n) {
	RecoveryKeyColumn c = VarKey(n, 'u');
	c.uniquifier = true;
	return c;
}

static RecoveryKeyColumn BitKey(int16_t offset, uint8_t position) {
	RecoveryKeyColumn c = FixedKey(offset, 1, 'u');
	c.bit_column = true;
	c.bit_position = position;
	return c;
}

//! A key of one column (RecoveryKeyOf's form): its NULL flag, then the value -- a variable one's length before it.
static std::string OneKey(const RecoveryKeyColumn &c, const std::string &value, bool null = false) {
	std::string k(1, null ? '\x01' : '\x00');
	if (!null && c.offset < 0 && !c.uniquifier) {
		k.push_back(static_cast<char>(value.size() & 0xff));
		k.push_back(static_cast<char>(value.size() >> 8));
	}
	return null ? k : k + value;
}

//! A record of k_v's form (E27): a at 4, f char(10) at 8, the key varchar as its one variable column.
static std::string VarRow(const std::string &key, uint32_t a) {
	std::string r("\x30\x00\x12\x00", 4);
	r.append(reinterpret_cast<const char *>(&a), 4);
	r.append("x         ");
	r.append("\x03\x00\x00\x01\x00", 5);
	const uint16_t end = static_cast<uint16_t>(r.size() + 2 + key.size());
	r.push_back(static_cast<char>(end & 0xff));
	r.push_back(static_cast<char>(end >> 8));
	return r + key;
}

//! The key element of a modify of a VarRow (E27's m1): an index record of the varchar alone.
static Bytes VarKeyElement(const std::string &key) {
	std::string e("\x36\x01\x00\x00\x01\x00", 6);
	const uint16_t end = static_cast<uint16_t>(8 + key.size());
	e.push_back(static_cast<char>(end & 0xff));
	e.push_back(static_cast<char>(end >> 8));
	return AsBytes(e + key);
}

//! The unit PlanRecovery makes of a clustered table of `columns` (one partition, one layout); `compression` its
//! rowset's and layout's (1 ROW: every column a CD index).
static RecoveryUnit PlannedUnit(const std::vector<PhysicalColumn> &columns, uint8_t compression = 0) {
	CatalogModel model;
	CatalogTable t;
	t.schema_name = "dbo";
	t.name = "k";
	t.shape = TableShape::Clustered;
	CatalogUnit cu;
	cu.unit.auid = UNIT;
	cu.unit.type = 1;
	cu.unit.owner_id = 0x0100000000640000ull;
	cu.index_id = 1;
	cu.compression = compression;
	t.units.push_back(cu);
	CatalogPartition part;
	part.rowset_id = cu.unit.owner_id;
	part.layout = 0;
	t.partitions.push_back(part);
	RowsetLayout layout;
	layout.table = "dbo.k";
	layout.compression = compression;
	layout.columns = columns;
	t.layouts.push_back(layout);
	model.tables.push_back(t);
	return PlanRecovery(model).units[UNIT];
}

static PhysicalColumn Column(const char *name, uint8_t xtype, int16_t offset, uint16_t null_bit, int16_t ordkey,
							 uint32_t status, uint16_t length = 0) {
	PhysicalColumn c;
	c.name = name;
	c.xtype = xtype;
	c.offset = offset;
	c.null_bit = null_bit;
	c.ordkey = ordkey;
	c.status = status;
	c.length = length;
	return c;
}

//! A VarRow as a ghost (its record type 6).
static std::string GhostVarRow(const std::string &key, uint32_t a) {
	std::string r = VarRow(key, a);
	r[0] = static_cast<char>((r[0] & ~0x0e) | (RECORD_GHOST_DATA << 1));
	return r;
}

static void KeyChecks() {
	constexpr uint8_t CLUSTERED = 0x02, GHOST = 0x13;
	std::cout << "Undo by key: a unit's key planned from its layout (k_vu's sysrscols, E27)" << std::endl;
	{
		// A nullable varchar (the second variable column), an int, a descending bit, a fixed CLR type, the uniquifier
		// (status 0x90, the first variable column, the key's last).
		PhysicalColumn bit = Column("b", XTYPE_BIT, 8, 4, 3, 0x88);
		bit.bit_position = 2;
		const RecoveryUnit u =
			PlannedUnit({Column("u", XTYPE_INT, -1, 1, 5, 0x90), Column("s", XTYPE_VARCHAR, -2, 2, 1, 0),
						 Column("n", XTYPE_INT, 4, 3, 2, 0x80), bit, Column("clr", XTYPE_CLR, 9, 5, 4, 0x80, 6),
						 Column("v", XTYPE_INT, 15, 6, 0, 0x80)});
		const bool shape = u.key.size() == 5 && u.key[0].offset == -2 && u.key[0].null_bit == 2 &&
						   u.key[0].order == '?' && u.key[1].offset == 4 && u.key[1].length == 4 &&
						   u.key[1].null_bit == 0 && u.key[1].order == 's' && u.key[2].bit_column &&
						   u.key[2].bit_position == 2 && u.key[2].length == 1 && u.key[2].descending &&
						   u.key[3].offset == 9 && u.key[3].length == 6 && u.key[3].order == 'b' &&
						   u.key[4].uniquifier && u.key[4].offset == -1 && u.key[4].order == 'u';
		Check(shape, "a key of every form planned in key order, the uniquifier last, a fixed CLR type by its bytes");
	}

	std::cout << "Undo by key: a key read from a record and from a modify's key element (E27, 2022)" << std::endl;
	{
		// Each a row's record and the key element of a modify of it, measured: the same key from both.
		struct Measured {
			const char *what;
			std::vector<RecoveryKeyColumn> key;
			const char *record;
			const char *element;
		};
		RecoveryKeyColumn desc = FixedKey(8, 4, 's');
		desc.descending = true;
		const std::vector<Measured> cases = {
			{"a varchar key",
			 {VarKey(1, '?')},
			 "30001200f90300007820202020202020202003000001001f006b65792d3137",
			 "3601000001000e006b65792d3137"},
			{"an int and a uniquifier of 1",
			 {FixedKey(4, 4, 's'), UniquifierKey(1)},
			 "3000160002000000ef030000782020202020202020200400000100210001000000",
			 "36020000000200000100100001000000"},
			{"an int and a uniquifier of 0, left out of the record",
			 {FixedKey(4, 4, 's'), UniquifierKey(1)},
			 "1000160001000000eb03000078202020202020202020040000",
			 "36010000000200000100100000000000"},
			{"a NULL key, its record's bytes not zeros",
			 {FixedKey(4, 4, 's', 1)},
			 "1000160006000000e903000078202020202020202020030001",
			 "1600000000010001"},
			{"a nullable key's value",
			 {FixedKey(4, 4, 's', 1)},
			 "1000160009000000f103000078202020202020202020030000",
			 "1609000000010000"},
			{"an ascending and a descending int",
			 {FixedKey(4, 4, 's'), desc},
			 "10001000020000000c000000f4030000030000",
			 "16020000000c000000020000"},
			{"a NULL varchar, an int and a uniquifier the record leaves out",
			 {VarKey(2, '?', 2), FixedKey(4, 4, 's'), UniquifierKey(1)},
			 "10000c000e000000f6030000040002",
			 "360e00000003000102000e00120000000000"},
			{"a varchar, an int and a uniquifier stored empty",
			 {VarKey(2, '?', 2), FixedKey(4, 4, 's'), UniquifierKey(1)},
			 "30000c000a000000f20300000400000200150017006732",
			 "360a000000030000020010001400673200000000"},
			{"two bit columns around an int, packed in one byte",
			 {BitKey(4, 0), FixedKey(5, 4, 's'), BitKey(4, 1)},
			 "10000d000f07000000ef030000050000",
			 "162707000000030000"},
			{"a tinyint, a smallint, a bit and an int in key order",
			 {FixedKey(4, 1, 'u'), FixedKey(5, 2, 's'), BitKey(7, 0), FixedKey(8, 4, 's')},
			 "100010000209000109000000f1030000050000",
			 "160209000109000000040000"},
		};
		for (const auto &m : cases) {
			RecoveryUnit u;
			u.kind = RecoveryUnit::Kind::Clustered;
			u.key = m.key;
			const std::string element = Hex(m.element);
			const std::string from_record = RecoveryKeyOf(u, Hex(m.record));
			const std::string from_element =
				RecoveryIndexKey(u, reinterpret_cast<const uint8_t *>(element.data()), element.size());
			Check(!from_record.empty() && from_record == from_element,
				  std::string(m.what) + ": the record's key is the key element's");
		}
		// The NULL key is not the key of the value its bytes hold, nor of 0.
		RecoveryUnit nullable;
		nullable.key = {FixedKey(4, 4, 's', 1)};
		Check(RecoveryKeyOf(nullable, Hex("1000160006000000e903000078202020202020202020030001")) ==
				  OneKey(nullable.key[0], "", true),
			  "a NULL key is its flag alone, whatever bytes the record keeps");
		// A record shorter than its key, or a variable column stored off row: no key.
		RecoveryUnit var;
		var.key = {VarKey(1, '?')};
		std::string off_row = Hex("30001200f90300007820202020202020202003000001001f806b65792d3137");
		Check(RecoveryKeyOf(var, off_row).empty() && RecoveryKeyOf(var, Hex("3000")).empty() &&
				  RecoveryKeyOf(RecoveryUnit(), off_row).empty(),
			  "no key from a record that does not hold one");
	}

	std::cout << "Undo by key: the index's order of every key type (E27: the server's leaf order, 2022)" << std::endl;
	{
		struct Vector {
			const char *type;
			char order;
			const char *a;
			const char *b;
		};
		static const Vector VECTORS[] = {
			{"guid", 'g', "00000000000000000000000000000000", "00000001000000000000000000000000"},
			{"guid", 'g', "b02300aeb6e82e44ab088323d24e7c7f", "836188256fb1064a9ba08329c4b1c507"},
			{"guid", 'g', "0ede2754872c304c9281ffe46efab4a6", "ffffffffffffffffffffffffffffffff"},
			{"money", 's', "0000000000000080", "00ae959d7d7dfeff"},
			{"money", 's', "08614218ee020000", "8014307e26030000"},
			{"money", 's', "856142bc447a0100", "ffffffffffffff7f"},
			{"money", 's', "ffffffffffffffff", "0000000000000000"},
			{"smallmoney", 's', "9a97f288", "6718e389"},
			{"smallmoney", 's', "64b76fff", "8a4cb6ff"},
			{"smallmoney", 's', "79c0fe76", "56e02e77"},
			{"smallmoney", 's', "0631ebff", "b6b15a00"},
			{"decimal9", 'd', "0077cb743b", "00a84e673b"},
			{"decimal9", 'd', "00d9416401", "00dd5d6101"},
			{"decimal9", 'd', "01bfdb6d3b", "01c491843b"},
			{"decimal9", 'd', "00aab10b00", "0118660100"},
			{"decimal28", 'd', "0037fa0fcc6ac80a5720437212", "0090dca75863a7c6072ebfa210"},
			{"decimal28", 'd', "01b7d51efa407b48c914790600", "01eeff4ae2b9ff0f7a76010700"},
			{"decimal28", 'd', "01ee66c9dfe9feec99c8415e11", "010014f7a6f9c9422a504ca611"},
			{"decimal28", 'd', "006e23d8747e2be636b1090000", "018028306c2374f2b792130000"},
			{"numeric38", 'd', "00800d52522b6cdb4a3a17e3a59e2f0100", "0058a6e1d04ca0a90e3fbb50d3b50a0100"},
			{"numeric38", 'd', "0100105235c6b045f489f7a7e205000000", "011048db4df90ed32a5d2adf3707000000"},
			{"numeric38", 'd', "01c4231e85fb1ab0bb3cfd1f3230350100", "01801b3813a1d2487018b9c5a9d8370100"},
			{"numeric38", 'd', "0001000000000000000000000000000000", "0100000000000000000000000000000000"},
			{"float", 'f', "9c7500883ce437fe", "f86354e70171f1c9"},
			{"float", 'f', "13f0095e78f3b139", "2bd39d757589b239"},
			{"float", 'f', "6994bc66a806f449", "9c7500883ce4377e"},
			{"float", 'f', "59f3f8c21f6ea581", "0000000000000000"},
			{"real", 'f', "aaa928ee", "59011eee"},
			{"real", 'f', "ef35ea2b", "85c00c2c"},
			{"real", 'f', "3cff0d6e", "3122486e"},
			{"real", 'f', "499a57ab", "ef35ea2b"},
			{"datetime", 't', "656e6b010868ffff", "81ccf9005e6affff"},
			{"datetime", 't', "15e77c0115b81600", "dad36a0177bb1600"},
			{"datetime", 't', "7831a000c4202d00", "5b40ed0026222d00"},
			{"datetime", 't', "debfde00a8faffff", "c68fbe00770a0000"},
			{"smalldatetime", 'm', "27021800", "b8035f00"},
			{"smalldatetime", 'm', "39043b7b", "1f05757b"},
			{"smalldatetime", 'm', "230428fd", "5904b6fd"},
			{"date", 'u', "a80800", "681500"},
			{"date", 'u', "1de51a", "84e61a"},
			{"date", 'u', "0d8f37", "8b9337"},
			{"time7", 'u', "c553744a00", "666f7e4a00"},
			{"time7", 'u', "ba6ffa3f5f", "238adbac5f"},
			{"time7", 'u', "38b74bdbc8", "61e83812c9"},
			{"datetime2", '2', "6c30b195624f1000", "e434073520901500"},
			{"datetime2", '2', "dd18bae49185c71b", "0ab4420a2f9cc81b"},
			{"datetime2", '2', "70472ae45968ad37", "e49eb0c66c30b437"},
			{"datetime2_0", '2', "274600110800", "ce7900aa1200"},
			{"datetime2_0", '2', "acd20016191d", "c0b800201d1d"},
			{"datetime2_0", '2', "271100a8b237", "c94c0128b737"},
			{"datetimeoffset", 'o', "e44707f175b91f00c501", "36bb2329330323001300"},
			{"datetimeoffset", 'o', "f6ed3bd97cbe801ceafd", "219aa18fb10e811cbdfe"},
			{"datetimeoffset", 'o', "1444bd3fc70cad370a01", "2901599655bfb2379bfe"},
			{"datetimeoffset", 'o', "e44707f175b91f00c501", "36bb2329330323001300"},
			{"binary4", 'b', "0003f6d0", "0011d7ad"},
			{"binary4", 'b', "7f9b8897", "7fb66429"},
			{"binary4", 'b', "ff63e142", "ff8cc7da"},
			{"varbinary", 'p', "-", "002e430adfec"},
			{"varbinary", 'p', "86d7", "87"},
			{"varbinary", 'p', "fff206", "fff3dc3fc2ebdd"},
			{"varbinary", 'p', "00cbed98572f034b", "00d2a1"},
			{"varbinary_equal", 'p', "-", "0000"},
			{"varbinary_equal", 'p', "01", "010000"},
			{"varbinary_equal", 'p', "00", "-"},
			{"hierarchyid", 'h', "-", "2dea93e02110"},
			{"hierarchyid", 'h', "bb71e0", "bb793ec939"},
			{"hierarchyid", 'h', "c9fc3c68", "c9fc3c84"},
			{"hierarchyid", 'h', "-", "2dea93e02110"},
			// Values the server stored (fixture vardecimal): -1.5, 0, 1E-38, 0.5, 1, 1.5, 12, 34, 100, 1E12.
			{"vardecimal", 'v', "402580", "-"},
			{"vardecimal", 'v', "-", "9a19"},
			{"vardecimal", 'v', "9a19", "bf7d"},
			{"vardecimal", 'v', "bf7d", "c019"},
			{"vardecimal", 'v', "c019", "c02580"},
			{"vardecimal", 'v', "c02580", "c11e"},
			{"vardecimal", 'v', "c11e", "c155"},
			{"vardecimal", 'v', "c155", "c219"},
			{"vardecimal", 'v', "c219", "cc19"},
			{"vardecimal", 'v', "4219", "4155"},	// -100, -34
			{"vardecimal", 'v', "402580", "4019"},	// -1.5, -1
			{"vardecimal", 'v', "4019", "3f7d"}};	// -1, -0.5
		size_t ordered = 0, equal = 0, vectors = 0;
		for (const auto &v : VECTORS) {
			vectors++;
			const bool variable = v.order == 'p' || v.order == 'h' || v.order == 'v';
			const std::string a = Hex(v.a), b = Hex(v.b);
			RecoveryUnit u;
			u.key = {variable ? VarKey(1, v.order) : FixedKey(4, static_cast<uint16_t>(a.size()), v.order)};
			const std::string ka = OneKey(u.key[0], a), kb = OneKey(u.key[0], b);
			if (std::string(v.type) == "varbinary_equal") {
				equal += CompareRecoveryKeys(u, ka, kb) == 0 && CompareRecoveryKeys(u, kb, ka) == 0 ? 1 : 0;
				continue;
			}
			const bool ok = CompareRecoveryKeys(u, ka, kb) < 0 && CompareRecoveryKeys(u, kb, ka) > 0 &&
							CompareRecoveryKeys(u, ka, ka) == 0;
			ordered += ok ? 1 : 0;
			if (!ok) {
				Check(false, std::string(v.type) + ": " + v.a + " before " + v.b);
			}
		}
		Check(ordered + equal == vectors && equal == 3,
			  std::to_string(ordered) + " neighbours of the server's leaf order ordered as it, " +
				  std::to_string(equal) + " varbinary values equal padded with zero bytes");
		// datetimeoffset: by its UTC instant (time, then date), the offset aside.
		RecoveryUnit dto;
		dto.key = {FixedKey(4, 10, 'o')};
		const std::string early = OneKey(dto.key[0], Hex("6400000000"
														 "0a0b0c"
														 "5802")),	// time 100, +600
			late = OneKey(dto.key[0], Hex("c800000000"
										  "0a0b0c"
										  "a8fd")),	 // time 200, -600
			same = OneKey(dto.key[0], Hex("6400000000"
										  "0a0b0c"
										  "0000"));	 // time 100, +0
		Check(CompareRecoveryKeys(dto, early, late) < 0 && CompareRecoveryKeys(dto, early, same) == 0,
			  "datetimeoffset ordered by its UTC instant, two values equal at UTC equal whatever their offsets");
		// Descending, and NULL: first ascending, last descending (the whole order reversed).
		RecoveryUnit asc, des;
		asc.key = {FixedKey(4, 4, 's', 1)};
		des.key = asc.key;
		des.key[0].descending = true;
		const std::string null = OneKey(asc.key[0], "", true), five = OneKey(asc.key[0], Hex("05000000")),
						  minus = OneKey(asc.key[0], Hex("fbffffff"));
		Check(CompareRecoveryKeys(asc, null, minus) < 0 && CompareRecoveryKeys(asc, minus, five) < 0 &&
				  CompareRecoveryKeys(des, five, minus) < 0 && CompareRecoveryKeys(des, minus, null) < 0 &&
				  CompareRecoveryKeys(des, null, null) == 0,
			  "ascending: NULL, -5, 5; descending: 5, -5, NULL");
		// A string key: equal bytes are equal; any other pair is refused by name.
		RecoveryUnit text;
		text.key = {VarKey(1, '?')};
		std::string refused;
		try {
			CompareRecoveryKeys(text, OneKey(text.key[0], "a"), OneKey(text.key[0], "b"));
		} catch (FormatError &e) {
			refused = e.what();
		}
		Check(CompareRecoveryKeys(text, OneKey(text.key[0], "a"), OneKey(text.key[0], "a")) == 0 &&
				  refused.find("collation") != std::string::npos,
			  "a string key: the same bytes equal, an order refused by name: " + refused);
		// A key of another width than its type reads (a crafted catalog: a uniqueidentifier of 4 bytes): refused,
		// never read past.
		RecoveryUnit narrow;
		narrow.key = {FixedKey(4, 4, 'g')};
		std::string width;
		try {
			CompareRecoveryKeys(narrow, OneKey(narrow.key[0], Hex("01000000")), OneKey(narrow.key[0], Hex("02000000")));
		} catch (FormatError &e) {
			width = e.what();
		}
		Check(width.find("width") != std::string::npos, "a key value narrower than its type refused: " + width);
	}

	std::cout << "Undo by key over a built tail: a varchar key, a uniquifier, a re-insert in key order" << std::endl;
	{
		const uint64_t page = RecoveredState::PageKey(1, 100);
		RecoveryPlan plan;
		RecoveryUnit &u = plan.units[UNIT];
		u.kind = RecoveryUnit::Kind::Clustered;
		u.key = {VarKey(1, '?')};
		u.table = "dbo.k_v";
		// An open transaction: a modify of 'b' (its a 2 -> 20), a ghosting delete of 'c', an insert of 'bb' between
		// them: each undone by its varchar key, newest first.
		std::map<uint64_t, Page> copies = {
			{page, CopyOf(DataPage({VarRow("a", 1), VarRow("b", 2), VarRow("c", 3)}), 1)}};
		BuiltTail open;
		open.Mark(2, log_op::BEGIN_XACT, 80);
		open.Add(3, Row(log_op::MODIFY_ROW, CLUSTERED, 1, {Four(2), Four(20), VarKeyElement("b")}, 4, 4), 80);
		open.Add(4, Row(log_op::DELETE_ROWS, GHOST, 2, {AsBytes(VarRow("c", 3))}), 80);
		open.Add(5, Row(log_op::INSERT_ROWS, CLUSTERED, 2, {AsBytes(VarRow("bb", 9)), Bytes(), Four(0)}), 80);
		const RecoveredState s = RecoverBuilt(open, copies, plan);
		const auto &slots = s.pages.count(page) ? s.pages.at(page).slots : std::vector<std::string>();
		Check(s.unrecoverable.empty() && slots.size() == 4 && slots[0] == VarRow("a", 1) &&
				  slots[1] == VarRow("b", 2) && slots[2] == GhostVarRow("bb", 9) && slots[3] == VarRow("c", 3),
			  "an open modify, delete and insert on a varchar key undone by it (the insert a ghost): " + PageInts(s));

		// Rows of one key told apart by their uniquifier (an empty variable column of 0, a stored 1): a modify of the
		// second undone on it, not on the first.
		RecoveryPlan dup;
		RecoveryUnit &d = dup.units[UNIT];
		d.kind = RecoveryUnit::Kind::Clustered;
		d.key = {FixedKey(4, 4, 's'), UniquifierKey(1)};
		d.table = "dbo.k_u";
		const std::string first = Hex("1000160001000000eb03000078202020202020202020040000"),	 // k 1, a 1003
			second = Hex("3000160001000000ef030000782020202020202020200400000100210001000000");	 // k 1, a 1007, uniq 1
		std::map<uint64_t, Page> pair = {{page, CopyOf(DataPage({first, second}), 1)}};
		BuiltTail modify;
		modify.Mark(2, log_op::BEGIN_XACT, 81);
		modify.Add(
			3,
			Row(log_op::MODIFY_ROW, CLUSTERED, 1,
				{AsBytes(Hex("ef030000")), AsBytes(Hex("57040000")), AsBytes(Hex("36010000000200000100100001000000"))},
				8, 4),
			81);
		const RecoveredState m = RecoverBuilt(modify, pair, dup);
		const auto &ms = m.pages.count(page) ? m.pages.at(page).slots : std::vector<std::string>();
		Check(m.unrecoverable.empty() && ms.size() == 2 && ms[0] == first && ms[1] == second,
			  "a modify of the row of uniquifier 1 undone on it, beside the row of 0");

		// A row deleted with no ghost left (a delete that removed its slot): re-inserted in the index's order --
		// varbinary's, zero-padded --, or refused by name for a string key.
		RecoveryPlan bin = plan;
		bin.units[UNIT].key = {VarKey(1, 'p')};
		std::map<uint64_t, Page> three = {
			{page, CopyOf(DataPage({VarRow(Hex("01"), 1), VarRow(Hex("0200"), 2), VarRow(Hex("03"), 3)}), 1)}};
		BuiltTail removed;
		removed.Mark(2, log_op::BEGIN_XACT, 82);
		removed.Add(3, Row(log_op::DELETE_ROWS, CLUSTERED, 1, {AsBytes(VarRow(Hex("0200"), 2))}), 82);
		const RecoveredState r = RecoverBuilt(removed, three, bin);
		Check(r.unrecoverable.empty() && PageInts(r) == "1,2,3",
			  "a varbinary row with no ghost re-inserted in the index's order: " + PageInts(r));
		const RecoveredState t = RecoverBuilt(removed, three, plan);
		Check(t.unrecoverable.count(UNIT) == 1 && t.unrecoverable.at(UNIT).find("collation") != std::string::npos,
			  "a string key's row with no ghost: unrecoverable by name: " +
				  (t.unrecoverable.count(UNIT) ? t.unrecoverable.at(UNIT) : std::string("(recovered)")));
	}

	std::cout << "A row inserted into a ghost's slot, by the server's mark (E27: INSERT_ROWS u16 @58, 0x2)"
			  << std::endl;
	{
		RecoveryUnit u;
		u.kind = RecoveryUnit::Kind::Clustered;
		u.key = {VarKey(1, '?')};
		// 'B' over the ghost of 'b' under a case-insensitive collation: marked, it takes the ghost's slot; unmarked
		// (a key of other bytes, before the ghost), it goes in before it.
		RecoveredPage marked = DataPage({VarRow("a", 1), GhostVarRow("b", 2), VarRow("c", 3)});
		RecoveredPage unmarked = marked;
		const std::string m =
			Redo(marked, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(VarRow("B", 20)), Bytes(), Four(0)}, 0, 2), u);
		const std::string n =
			Redo(unmarked, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(VarRow("B", 20)), Bytes(), Four(0)}), u);
		Check(m.empty() && marked.slots.size() == 3 && marked.slots[1] == VarRow("B", 20) && n.empty() &&
				  unmarked.slots.size() == 4 && unmarked.slots[2] == GhostVarRow("b", 2),
			  "a marked insert takes the ghost's slot whatever its key's bytes; an unmarked one goes in before it");
		RecoveredPage live = DataPage({VarRow("a", 1), VarRow("b", 2)});
		Check(Redo(live, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(VarRow("B", 20)), Bytes(), Four(0)}, 0, 2),
				   u) == "an insert into a ghost's slot that holds no ghost",
			  "a marked insert where no ghost is: refused");

		// An open transaction deleting 'b' and inserting it again (marked): the insert undone back into the ghost, the
		// delete then finds it -- a string key, never re-inserted by order.
		const uint64_t page = RecoveredState::PageKey(1, 100);
		RecoveryPlan plan;
		plan.units[UNIT] = u;
		plan.units[UNIT].table = "dbo.k_v";
		std::map<uint64_t, Page> copies = {
			{page, CopyOf(DataPage({VarRow("a", 1), VarRow("b", 2), VarRow("c", 3)}), 1)}};
		BuiltTail again;
		again.Mark(2, log_op::BEGIN_XACT, 90);
		again.Add(3, Row(log_op::DELETE_ROWS, GHOST, 1, {AsBytes(VarRow("b", 2))}), 90);
		again.Add(4, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(VarRow("b", 22)), Bytes(), Four(0)}, 0, 2), 90);
		const RecoveredState a = RecoverBuilt(again, copies, plan);
		const auto &as = a.pages.count(page) ? a.pages.at(page).slots : std::vector<std::string>();
		Check(a.unrecoverable.empty() && as.size() == 3 && as[1] == VarRow("b", 2),
			  "an open delete and re-insert of a string key undone through its ghost: " + PageInts(a));
		// Re-inserted as 'B' (equal only under the collation): the ghost undo finds is of other bytes -- refused by
		// name.
		BuiltTail variant;
		variant.Mark(2, log_op::BEGIN_XACT, 91);
		variant.Add(3, Row(log_op::DELETE_ROWS, GHOST, 1, {AsBytes(VarRow("b", 2))}), 91);
		variant.Add(4, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(VarRow("B", 22)), Bytes(), Four(0)}, 0, 2), 91);
		const RecoveredState v = RecoverBuilt(variant, copies, plan);
		Check(v.unrecoverable.count(UNIT) == 1 && v.unrecoverable.at(UNIT).find("collation") != std::string::npos,
			  "an open delete and a re-insert equal only under the collation: unrecoverable by name");
		// The same re-insert unmarked (a version that logs no mark, review of #773): redo puts it into its ghost's slot
		// by the key's bytes, and its undo leaves that ghost for the delete's undo -- a string key, recovered.
		BuiltTail plain;
		plain.Mark(2, log_op::BEGIN_XACT, 92);
		plain.Add(3, Row(log_op::DELETE_ROWS, GHOST, 1, {AsBytes(VarRow("b", 2))}), 92);
		plain.Add(4, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(VarRow("b", 22)), Bytes(), Four(0)}), 92);
		const RecoveredState un = RecoverBuilt(plain, copies, plan);
		const auto &uns = un.pages.count(page) ? un.pages.at(page).slots : std::vector<std::string>();
		Check(un.unrecoverable.empty() && uns.size() == 3 && uns[0] == VarRow("a", 1) && uns[1] == VarRow("b", 2) &&
				  uns[2] == VarRow("c", 3),
			  "an open delete and an unmarked re-insert of a string key undone through its ghost: " + PageInts(un));

		// A page that does not fit with its ghosts (undone inserts kept as ghosts, a row undo grew back) is rendered
		// without them, each a freed slot: the same rows.
		RecoveredPage crowded = DataPage({});
		for (int i = 0; i < 10; i++) {
			std::string rec(1000, static_cast<char>('a' + i));
			rec[0] = static_cast<char>(i % 2 ? 0x10 | (RECORD_GHOST_DATA << 1) : 0x10);
			crowded.slots.push_back(rec);
		}
		std::vector<uint8_t> rendered;
		bool freed = crowded.Render(rendered);
		for (size_t i = 0; freed && i < crowded.slots.size(); i++) {
			const uint16_t at =
				static_cast<uint16_t>(rendered[PAGE_SIZE - 2 - 2 * i] | (rendered[PAGE_SIZE - 1 - 2 * i] << 8));
			freed = i % 2 ? at == 0 : at >= 96 && std::memcmp(rendered.data() + at, crowded.slots[i].data(), 1000) == 0;
		}
		Check(freed && (rendered[22] | (rendered[23] << 8)) == 10,
			  "a page of five rows and five ghosts of 1,000 bytes each: rendered with its ghosts as freed slots");
	}
}

// ---------------------------------------------------------------- ROW compression (spec 090 PR 4b, E26)
//! A CD record (E22): `header` (0x01 a row, 0x0d a ghost, 0x11 a forwarded record, 0x19 a key element), the column
//! count, the CD array (low nibble first, an odd count's last nibble 1, as the server writes it: E26), the short
//! values, a long region when a value is past 8 bytes (header bit 0x20); a row padded to 9 bytes. Each value: "-" NULL,
//! "" EMPTY, "b1" a bit of 1, else its hex.
static std::string Cd(uint8_t header, const std::vector<std::string> &values, bool pad = true) {
	std::vector<uint8_t> codes;
	std::string shorts, longs;
	std::vector<uint16_t> ends;
	for (const auto &v : values) {
		if (v == "-") {
			codes.push_back(0);
		} else if (v.empty()) {
			codes.push_back(1);
		} else if (v == "b1") {
			codes.push_back(11);
		} else {
			const std::string b = Hex(v);
			if (b.size() <= 8) {
				codes.push_back(static_cast<uint8_t>(b.size() + 1));
				shorts += b;
			} else {
				codes.push_back(10);
				longs += b;
				ends.push_back(static_cast<uint16_t>(longs.size()));
			}
		}
	}
	std::string r(1, static_cast<char>(header | (ends.empty() ? 0 : 0x20)));
	r.push_back(static_cast<char>(values.size()));
	for (size_t i = 0; i < codes.size(); i += 2) {
		r.push_back(static_cast<char>(codes[i] | ((i + 1 < codes.size() ? codes[i + 1] : 1) << 4)));
	}
	r += shorts;
	if (!ends.empty()) {
		r.push_back(1);
		r.push_back(static_cast<char>(ends.size() & 0xff));
		r.push_back(static_cast<char>(ends.size() >> 8));
		for (uint16_t e : ends) {
			r.push_back(static_cast<char>(e & 0xff));
			r.push_back(static_cast<char>(e >> 8));
		}
		r += longs;
	}
	while (pad && r.size() < 9) {
		r.push_back('\0');
	}
	return r;
}

//! r_c's form (E26): k int, the key; v int; as CD records, an int in its sign-flipped short form.
static std::vector<PhysicalColumn> CdIntColumns() {
	return {Column("k", XTYPE_INT, -1, 1, 1, 0x80), Column("v", XTYPE_INT, -2, 2, 0, 0x80)};
}

//! The int's short CD form (E22): big-endian, as few bytes as hold it, its top bit flipped.
static std::string CdInt(int32_t v) {
	int bytes = 1;
	while (bytes < 4 && (v < -(1 << (8 * bytes - 1)) || v >= (1 << (8 * bytes - 1)))) {
		bytes++;
	}
	const uint32_t u = static_cast<uint32_t>(v) ^ (1u << (8 * bytes - 1));
	static const char *digits = "0123456789abcdef";
	std::string hex;
	for (int i = bytes - 1; i >= 0; i--) {
		const uint8_t b = static_cast<uint8_t>(u >> (8 * i));
		hex.push_back(digits[b >> 4]);
		hex.push_back(digits[b & 15]);
	}
	return hex;
}

static std::string CdRowOf(int32_t k, int32_t v) {
	return Cd(0x01, {CdInt(k), CdInt(v)});
}

//! The CD records' keys on a page under recovery: each slot's k, "-" an empty slot, a ghost marked "g".
static std::string CdInts(const RecoveredPage &p, const RecoveryUnit &u) {
	std::string out;
	for (const auto &rec : p.slots) {
		std::string item = "-";
		if (!rec.empty()) {
			const std::string key = RecoveryKeyOf(u, rec);
			int32_t k = 0;
			if (key.size() == 5) {
				std::memcpy(&k, key.data() + 1, 4);
			}
			item = (key.size() == 5 ? std::to_string(k) : std::string("?")) + ((rec[0] >> 2 & 7) == 3 ? "g" : "");
		}
		out += (out.empty() ? "" : ",") + item;
	}
	return out;
}

static void RowCompressionChecks() {
	constexpr uint8_t HEAP = 0x01, CLUSTERED = 0x02, GHOST = 0x13;
	std::cout << "ROW compression: a ROW unit planned with its layouts (spec 090 PR 4b)" << std::endl;
	{
		const RecoveryUnit u = PlannedUnit(CdIntColumns(), 1);
		Check(u.cd && u.layout && u.key_layout && u.key.size() == 1 && u.key[0].offset == 1 && u.key[0].length == 4 &&
				  u.key[0].index == 0 && u.key_layout->columns.size() == 1 && u.key_layout->columns[0].offset == -1,
			  "a ROW clustered unit: CD records, its key a fixed int found by its layout index, its key elements' "
			  "layout the key alone");
		const RecoveryUnit plain = PlannedUnit({Column("k", XTYPE_INT, 4, 1, 1, 0x80)});
		Check(!plain.cd && !plain.layout && plain.key.size() == 1 && plain.key[0].offset == 4,
			  "an uncompressed unit as before");
	}

	std::cout << "ROW compression: a key read from a CD record and from a modify's key element (E26's follow-up)"
			  << std::endl;
	{
		struct Measured {
			const char *what;
			std::vector<PhysicalColumn> columns;
			std::string record;
			std::string element;
			std::string key;  // RecoveryKeyOf's form, hex
		};
		PhysicalColumn b1 = Column("b1", XTYPE_BIT, -1, 1, 1, 0x80), b2 = Column("b2", XTYPE_BIT, -3, 3, 3, 0x80);
		b1.bit_position = 0;
		b2.bit_position = 1;
		const std::vector<Measured> cases = {
			{"r_c's int key 101 (element 19 01 12 e5)", CdIntColumns(), CdRowOf(101, 1000), Hex("190112e5"),
			 "0065000000"},
			{"r_vk's varchar key 'key-0101' (element 19 01 19 ...)",
			 {Column("k", XTYPE_VARCHAR, -1, 1, 1, 0x80), Column("v", XTYPE_INT, -2, 2, 0, 0x80)},
			 Cd(0x01, {"6b65792d30313031", CdInt(7)}),
			 Hex("6b65792d30313031").insert(0, Hex("190119")),
			 "0008006b65792d30313031"},
			{"a varchar key past 8 bytes, in the long region",
			 {Column("k", XTYPE_VARCHAR, -1, 1, 1, 0x80), Column("v", XTYPE_INT, -2, 2, 0, 0x80)},
			 Cd(0x01, {"6b65792d3031303130", CdInt(7)}),
			 Cd(0x19, {"6b65792d3031303130"}, false),
			 "0009006b65792d3031303130"},
			{"r_u's key 100 and uniquifier 2 (element 19 02 22 e4 82)",
			 {Column("u", XTYPE_INT, -1, 1, 2, 0x90), Column("k", XTYPE_INT, -2, 2, 1, 0x80),
			  Column("v", XTYPE_INT, -3, 3, 0, 0x80)},
			 Cd(0x01, {"82", "e4", CdInt(1007)}),
			 Hex("190222e482"),
			 "00640000000002000000"},
			{"a uniquifier of 0: EMPTY in the record, left out of the element",
			 {Column("u", XTYPE_INT, -1, 1, 2, 0x90), Column("k", XTYPE_INT, -2, 2, 1, 0x80),
			  Column("v", XTYPE_INT, -3, 3, 0, 0x80)},
			 Cd(0x01, {"", "e4", CdInt(1007)}),
			 Hex("190112e4"),
			 "00640000000000000000"},
			{"a NULL key",
			 {Column("k", XTYPE_INT, -1, 1, 1, 0), Column("v", XTYPE_INT, -2, 2, 0, 0x80)},
			 Cd(0x01, {"-", CdInt(7)}),
			 Cd(0x19, {"-"}, false),
			 "01"},
			{"two bits around an int",
			 {b1, Column("i", XTYPE_INT, -2, 2, 2, 0x80), b2, Column("v", XTYPE_INT, -4, 4, 0, 0x80)},
			 Cd(0x01, {"b1", CdInt(-300), "", CdInt(7)}),
			 Cd(0x19, {"b1", CdInt(-300), ""}, false),
			 "000100d4feffff0000"},
		};
		for (const auto &m : cases) {
			const RecoveryUnit u = PlannedUnit(m.columns, 1);
			const std::string from_record = RecoveryKeyOf(u, m.record);
			const std::string from_element =
				RecoveryIndexKey(u, reinterpret_cast<const uint8_t *>(m.element.data()), m.element.size());
			Check(!from_record.empty() && from_record == from_element && from_record == Hex(m.key),
				  std::string(m.what) + ": the record's key is the key element's, in the uncompressed form");
		}
		const RecoveryUnit u = PlannedUnit(CdIntColumns(), 1);
		const std::string row = CdRowOf(101, 1000);
		Check(RecoveryIndexKey(u, reinterpret_cast<const uint8_t *>(row.data()), row.size()).empty() &&
				  RecoveryKeyOf(u, Hex("190112e5")).empty() && RecoveryKeyOf(u, Hex("0102")).empty(),
			  "a row is no key element, a key element no row, a short record no key");
	}

	std::cout << "ROW compression: version tags in redo (accelerated database recovery)" << std::endl;
	{
		const RecoveryUnit u = PlannedUnit(CdIntColumns(), 1);
		// The deleting transaction's: a delete that changed no byte (kind 1, nothing kept), transaction 0x10d6.
		const std::string tag = Hex("010000000100fcffd61000000000");
		const std::string row = CdRowOf(1, 1);	// shorter than a record's 9 bytes: padded
		const std::string body = row.substr(0, 5);
		RecoveredPage p = DataPage({row, CdRowOf(2, 1000)});
		p.cd = true;
		Check(Redo(p, Row(log_op::DELETE_ROWS, GHOST, 0, {AsBytes(row), AsBytes(tag), Bytes()}), u).empty() &&
				  p.slots[0].size() == body.size() + 14 && p.slots[0].substr(1) == body.substr(1) + tag &&
				  (p.slots[0][0] & 0x1f) == 0x0f,
			  "a short row made a ghost has its tag at its values' end, not after its padding (2019): " +
				  std::to_string(p.slots[0].size()) + " bytes");
		// The cleaner's delete logs no tag: the row is gone for every reader, whatever its tag named.
		Check(Redo(p, Row(log_op::DELETE_ROWS, GHOST, 0, {AsBytes(row), Bytes(), Bytes()}), u).empty() &&
				  p.slots[0].size() == body.size() + 14 && p.slots[0].substr(body.size() + 8) == std::string(6, '\0'),
			  "a ghost made with no tag names no transaction any more, its size kept");
		// 0x40: a whole record in a ghost's place.
		BuiltRecord whole = Row(log_op::MODIFY_ROW, CLUSTERED, 0, {AsBytes(row), AsBytes(CdRowOf(1, 1001)), Bytes()}, 0,
								static_cast<uint16_t>(row.size()));
		whole.bytes[61] = 0x40;
		Check(Redo(p, whole, u).empty() && p.slots[0] == CdRowOf(1, 1001), "a whole record takes a ghost's place");
		BuiltRecord longer = Row(log_op::MODIFY_ROW, CLUSTERED, 0,
								 {AsBytes(row), AsBytes(CdRowOf(1, 1001) + std::string(9000, '\0')), Bytes()}, 0,
								 static_cast<uint16_t>(row.size()));
		longer.bytes[61] = 0x40;
		Check(!Redo(p, longer, u).empty() && p.slots[0] == CdRowOf(1, 1001),
			  "a whole record longer than a page: refused");
	}

	std::cout << "Rows put back and cleaned of their versions (accelerated database recovery)" << std::endl;
	{
		constexpr uint8_t CLEANUP = 0x1a;
		RecoveryUnit clustered, heap, lob;
		clustered.kind = RecoveryUnit::Kind::Clustered;
		lob.kind = RecoveryUnit::Kind::Lob;
		const std::string tag = Hex("010000000100fcffd61000000000");
		auto tagged = [&](uint32_t v, uint8_t type) {
			std::string r = IntRow(v);
			r[0] = static_cast<char>(0x50 | (type << 1));
			return r + tag;
		};
		// REVERT_ROW: the committed record whole; an empty one takes the row away, its slot too but on a heap.
		RecoveredPage p = DataPage({tagged(1, 0), tagged(2, 0), IntRow(3)});
		Check(Redo(p, Row(log_op::REVERT_ROW, CLUSTERED, 0, {AsBytes(IntRow(9))}), clustered).empty() &&
				  Redo(p, Row(log_op::REVERT_ROW, CLUSTERED, 1, {Bytes()}), clustered).empty() && Ints(p) == "9,3",
			  "a row put back, an aborted insert's taken away with its slot: " + Ints(p));
		RecoveredPage h = DataPage({tagged(1, 0), IntRow(2)});
		Check(Redo(h, Row(log_op::REVERT_ROW, 0x01, 0, {Bytes()}), heap).empty() &&
				  Redo(h, Row(log_op::REVERT_ROW, 0x01, 3, {AsBytes(IntRow(4))}), heap).empty() && Ints(h) == "-,2,-,4",
			  "on a heap the slot stays, and one past the last is made: " + Ints(h));
		// A LOB page's too, as the server empties a table's fragments: slot by slot, upwards (adr_columnstore_chain).
		RecoveredPage l = DataPage({IntRow(1), IntRow(2), IntRow(3)});
		bool emptied = true;
		for (uint16_t slot = 0; slot < 3; slot++) {
			emptied = emptied && Redo(l, Row(log_op::REVERT_ROW, 0x03, slot, {Bytes()}), lob).empty();
		}
		Check(emptied && Ints(l) == "-,-,-", "on a LOB page no slot moves: " + Ints(l));
		Check(!Redo(p, Row(log_op::REVERT_ROW, CLUSTERED, 7, {AsBytes(IntRow(9))}), clustered).empty(),
			  "a row put back past the page's slots: refused");

		// STRIP_VERSIONS: three bitmaps of slots -- a version dropped, a ghost a row again, a row removed.
		const size_t row = IntRow(1).size();
		auto strip = [&](uint32_t freed, uint32_t rows) {
			BuiltRecord b = Row(log_op::STRIP_VERSIONS, CLEANUP, 0, {{0x01}, {0x02}, {0x04}, Bytes(), Bytes()});
			for (int i = 0; i < 4; i++) {
				b.bytes[48 + i] = static_cast<uint8_t>(freed >> (8 * i));
				b.bytes[52 + i] = static_cast<uint8_t>(rows >> (8 * i));
			}
			return b;
		};
		auto rows_of = [&]() {
			return DataPage({tagged(1, 0), tagged(2, RECORD_GHOST_DATA), tagged(3, 0), IntRow(4)});
		};
		const uint32_t freed = static_cast<uint32_t>(14 + 14 + row + 14 + 2);
		RecoveredPage c = rows_of();
		Check(Redo(c, strip(freed, 3), clustered).empty() && c.slots.size() == 3 && c.slots[0] == IntRow(1) &&
				  c.slots[1] == IntRow(2) && c.slots[2] == IntRow(4),
			  "versions dropped, a ghost made a row again, an aborted insert's row removed with its slot: " + Ints(c));
		RecoveredPage hc = rows_of();
		Check(Redo(hc, strip(freed, 3), heap).empty() && Ints(hc) == "1,2,-,4", "on a heap no slot moves: " + Ints(hc));
		// On a LOB page nor: a row removed, the others as they are.
		BuiltRecord gone = Row(log_op::STRIP_VERSIONS, CLEANUP, 0, {{0x00}, {0x00}, {0x02}, Bytes(), Bytes()});
		gone.bytes[48] = static_cast<uint8_t>(row + 14);
		gone.bytes[52] = 1;
		RecoveredPage lc = DataPage({IntRow(1), tagged(2, 0), IntRow(3)});
		Check(Redo(lc, gone, lob).empty() && Ints(lc) == "1,-,3", "nor on a LOB page: " + Ints(lc));
		RecoveredPage wrong = rows_of(), fewer = rows_of();
		Check(!Redo(wrong, strip(freed + 1, 3), clustered).empty() && !Redo(fewer, strip(freed, 2), clustered).empty(),
			  "bytes or rows other than the record counts: refused");

		// A delete whose version tag is neither absent nor 14 bytes is not taken for a final one.
		RecoveredPage d = DataPage({tagged(1, 0)});
		Check(!Redo(d, Row(log_op::DELETE_ROWS, GHOST, 0, {AsBytes(tagged(1, 0)), Bytes(20), Bytes()}), clustered)
				   .empty(),
			  "a delete's version tag of a form not known: refused");

		// What a delete leaves is no longer than a page's record.
		std::string left(9000, 'x');
		left[0] = 0x5c;	 // a ghost with a version tag
		RecoveredPage lh = DataPage({IntRow(1)});
		Check(
			!Redo(lh, Row(log_op::DELETE_ROWS, HEAP, 0, {AsBytes(IntRow(1)), AsBytes(left), Bytes()}), heap).empty() &&
				Ints(lh) == "1",
			"a delete that leaves a record longer than a page: refused");

		// A page that does not fit with its ghosts: one is kept only where its tag names a transaction the state is
		// without, a committed delete's (or no transaction's) never.
		auto big = [&](uint8_t type, const std::string &t) {
			std::string r(4003, 'x');
			r[0] = static_cast<char>((t.empty() ? 0x10 : 0x50) | (type << 1));
			r[1] = 0;
			r[2] = static_cast<char>(4000 & 0xff);
			r[3] = static_cast<char>(4000 >> 8);
			r[4000] = 1;
			r[4001] = 0;
			r[4002] = 0;
			return r + t;
		};
		RecoveredPage full = DataPage({big(RECORD_GHOST_DATA, tag), big(0, ""), big(0, "")});
		Bytes out;
		const bool snapshot = full.Render(out);
		UndoneTransactions others, its_own;
		const uint64_t deleter = ReadVersionTag(reinterpret_cast<const uint8_t *>(tag.data())).transaction;
		others.Add(deleter + 1);
		its_own.Add(deleter);
		full.undone = &others;
		const bool committed = full.Render(out);
		full.undone = &its_own;
		const bool kept = full.Render(out);
		const bool wide = full.Render(out, nullptr, 65536) && out.size() == 65536 && out[22] == 3;
		full.slots[0] = big(RECORD_GHOST_DATA, tag.substr(0, 8) + std::string(6, '\0'));
		const bool final_delete = full.Render(out);
		Check(
			snapshot && committed && !kept && wide && final_delete,
			"a ghost with a version tag gives its room up unless its transaction may be undone; a wide page holds all");
	}

	std::cout << "ROW compression: redo and undo of CD records over a built tail" << std::endl;
	{
		const uint64_t page = RecoveredState::PageKey(1, 100);
		RecoveryPlan plan;
		plan.units[UNIT] = PlannedUnit(CdIntColumns(), 1);
		plan.units[UNIT].table = "dbo.r_c";
		const RecoveryUnit &u = plan.units[UNIT];
		RecoveredPage base = DataPage({CdRowOf(1, 1000), CdRowOf(2, 1000), CdRowOf(3, 1000)});
		base.cd = true;
		std::map<uint64_t, Page> copies = {{page, CopyOf(base, 1)}};
		// Committed: v of k 1 changed in place (its short value's two bytes at 4), k 3 ghosted, k 4 inserted.
		BuiltTail committed;
		committed.Mark(2, log_op::BEGIN_XACT, 70);
		committed.Add(3,
					  Row(log_op::MODIFY_ROW, CLUSTERED, 0,
						  {AsBytes(Hex("83e8")), AsBytes(Hex("83e9")), AsBytes(Cd(0x19, {CdInt(1)}, false))}, 4, 2),
					  70);
		committed.Add(4, Row(log_op::DELETE_ROWS, GHOST, 2, {AsBytes(CdRowOf(3, 1000))}), 70);
		committed.Add(5, Row(log_op::INSERT_ROWS, CLUSTERED, 3, {AsBytes(CdRowOf(4, 1000)), Bytes(), Four(0)}), 70);
		committed.Mark(6, log_op::COMMIT_XACT, 70);
		const RecoveredState c = RecoverBuilt(committed, copies, plan);
		const auto &cs = c.pages.count(page) ? c.pages.at(page).slots : std::vector<std::string>();
		Check(c.unrecoverable.empty() && cs.size() == 4 && cs[0] == CdRowOf(1, 1001) && (cs[2][0] & 0xff) == 0x0d &&
				  cs[3] == CdRowOf(4, 1000),
			  "committed: a modify on the stored record, a ghosting delete (CD type 3), an insert: " +
				  (c.pages.count(page) ? CdInts(c.pages.at(page), u) : std::string("(none)")));

		// Open at LastLSN: the same changes undone by key -- the modify through its CD key element, the ghost found by
		// its key, the insert left a ghost.
		BuiltTail open;
		open.Mark(2, log_op::BEGIN_XACT, 71);
		open.Add(3,
				 Row(log_op::MODIFY_ROW, CLUSTERED, 0,
					 {AsBytes(Hex("83e8")), AsBytes(Hex("83e9")), AsBytes(Cd(0x19, {CdInt(1)}, false))}, 4, 2),
				 71);
		open.Add(4, Row(log_op::DELETE_ROWS, GHOST, 2, {AsBytes(CdRowOf(3, 1000))}), 71);
		open.Add(5, Row(log_op::INSERT_ROWS, CLUSTERED, 3, {AsBytes(CdRowOf(4, 1000)), Bytes(), Four(0)}), 71);
		const RecoveredState o = RecoverBuilt(open, copies, plan);
		const std::string ints = o.pages.count(page) ? CdInts(o.pages.at(page), u) : std::string("(none)");
		const auto &os = o.pages.count(page) ? o.pages.at(page).slots : std::vector<std::string>();
		Check(o.unrecoverable.empty() && ints == "1,2,3,4g" && os[0] == CdRowOf(1, 1000) && os[2] == CdRowOf(3, 1000),
			  "open: a modify, a ghosting delete and an insert undone by their CD keys: " + ints);

		// A row deleted with its slot (no ghost) re-inserted in the index's order of the uncompressed ints -- not of
		// their CD bytes (-1 is 7f, 1 is 81, 300 is 812c).
		RecoveredPage signs = DataPage({CdRowOf(-1, 7), CdRowOf(1, 7), CdRowOf(300, 7)});
		signs.cd = true;
		std::map<uint64_t, Page> pair = {{page, CopyOf(signs, 1)}};
		BuiltTail removed;
		removed.Mark(2, log_op::BEGIN_XACT, 72);
		removed.Add(3, Row(log_op::DELETE_ROWS, CLUSTERED, 1, {AsBytes(CdRowOf(1, 7))}), 72);
		const RecoveredState r = RecoverBuilt(removed, pair, plan);
		const std::string order = r.pages.count(page) ? CdInts(r.pages.at(page), u) : std::string("(none)");
		Check(r.unrecoverable.empty() && order == "-1,1,300",
			  "a CD row with no ghost re-inserted in its key's order: " + order);

		// A binary(4) key re-inserted in the order of its bytes as they are (review: KeyOrder took a CD unit's binary
		// key for a varbinary, its first two bytes for a length); and a binary under ANSI_PADDING OFF, stored and read
		// unpadded, keyed as a variable column, as in a FixedVar record.
		RecoveryPlan binary;
		binary.units[UNIT] =
			PlannedUnit({Column("k", XTYPE_BINARY, -1, 1, 1, 0x80, 4), Column("v", XTYPE_INT, -2, 2, 0, 0x80)}, 1);
		binary.units[UNIT].table = "dbo.r_b";
		const RecoveryUnit &bu = binary.units[UNIT];
		auto bin_row = [](const char *k) { return Cd(0x01, {k, CdInt(7)}); };
		// Their last two bytes in the other order: read as a varbinary, the row would go in after 03000002.
		RecoveredPage bins =
			DataPage({bin_row("01000004"), bin_row("02000003"), bin_row("03000002"), bin_row("04000001")});
		bins.cd = true;
		std::map<uint64_t, Page> bin_copy = {{page, CopyOf(bins, 1)}};
		BuiltTail bin_removed;
		bin_removed.Mark(2, log_op::BEGIN_XACT, 75);
		bin_removed.Add(3, Row(log_op::DELETE_ROWS, CLUSTERED, 1, {AsBytes(bin_row("02000003"))}), 75);
		const RecoveredState b = RecoverBuilt(bin_removed, bin_copy, binary);
		const auto &bs = b.pages.count(page) ? b.pages.at(page).slots : std::vector<std::string>();
		Check(bu.key.size() == 1 && bu.key[0].order == 'b' && b.unrecoverable.empty() && bs.size() == 4 &&
				  bs[1] == bin_row("02000003"),
			  "a CD binary(4) key: ordered by its bytes, a row with no ghost re-inserted between its neighbours");
		PhysicalColumn unpadded = Column("k", XTYPE_BINARY, -1, 1, 1, 0, 6);
		unpadded.unpadded = true;
		const RecoveryUnit pu = PlannedUnit({unpadded, Column("v", XTYPE_INT, -2, 2, 0, 0x80)}, 1);
		const std::string unpadded_row = Cd(0x01, {"0102", CdInt(7)}), unpadded_element = Cd(0x19, {"0102"}, false);
		const std::string from_row = RecoveryKeyOf(pu, unpadded_row);
		Check(pu.key.size() == 1 && pu.key[0].offset < 0 && pu.key[0].order == 'p' && from_row == Hex("0002000102") &&
				  from_row == RecoveryIndexKey(pu, reinterpret_cast<const uint8_t *>(unpadded_element.data()),
											   unpadded_element.size()),
			  "a CD binary under ANSI_PADDING OFF: a variable key, zero-padded order, the record's key the element's");
		// A CD row whose key does not decode: its insert refused, never taken for a unit with no key.
		RecoveredPage keyed = base;
		Check(Redo(keyed, Row(log_op::INSERT_ROWS, CLUSTERED, 1, {AsBytes(Hex("0102000000000000")), Bytes(), Four(0)}),
				   u) == "an inserted CD row whose key does not read",
			  "an inserted CD row whose key does not read: refused");

		// The matrix's other cells refused by name: a MODIFY_COLUMNS, a byte 61 of 0x20.
		RecoveredPage p = base;
		BuiltRecord ranges = Row(log_op::MODIFY_ROW, CLUSTERED, 0, {AsBytes(Hex("83e8")), AsBytes(Hex("83e9"))}, 4, 2);
		ranges.bytes[61] = 0x20;
		const std::string byte61 = Redo(p, ranges, u);
		const std::string columns = Redo(p, Row(log_op::MODIFY_COLUMNS, CLUSTERED, 0, {Bytes(4), Bytes(2)}), u);
		Check(byte61.find("byte 61") != std::string::npos && columns.find("MODIFY_COLUMNS") != std::string::npos &&
				  p.slots[0] == CdRowOf(1, 1000),
			  "a ROW record of byte 61 0x20 and a MODIFY_COLUMNS refused: " + byte61 + "; " + columns);

		// A page of CD ghosts that does not fit them: rendered without them (a CD ghost is told by its type bits 2-4).
		RecoveredPage crowded = DataPage({});
		crowded.cd = true;
		for (int i = 0; i < 10; i++) {
			std::string rec = Cd(i % 2 ? 0x0d : 0x01, {std::string(2000, 'a')});
			crowded.slots.push_back(rec.substr(0, 1000));
		}
		std::vector<uint8_t> rendered;
		bool freed = crowded.Render(rendered);
		for (size_t i = 0; freed && i < crowded.slots.size(); i++) {
			const uint16_t at =
				static_cast<uint16_t>(rendered[PAGE_SIZE - 2 - 2 * i] | (rendered[PAGE_SIZE - 1 - 2 * i] << 8));
			freed = i % 2 ? at == 0 : at >= 96;
		}
		Check(freed,
			  "a page of five CD rows and five CD ghosts of 1,000 bytes: rendered with its ghosts as freed slots");
	}

	std::cout << "ROW compression: a heap's row forwarded and undone (E26: CD type 4, a stub of type 2)" << std::endl;
	{
		RecoveryPlan plan;
		RecoveryUnit &h = plan.units[UNIT];
		h.kind = RecoveryUnit::Kind::Heap;
		h.cd = true;
		h.table = "dbo.r_h";
		RecoveredPage from = DataPage({CdRowOf(1, 1000), CdRowOf(2, 1000)});
		from.cd = true;
		RecoveredPage to = RecoveredPage::Formatted(PagePointer{101, 1}, UNIT, 1, Lsn());
		to.cd = true;
		to.slots = {CdRowOf(9, 9)};
		const std::map<uint64_t, Page> copies = {{RecoveredState::PageKey(1, 100), CopyOf(from, 1)},
												 {RecoveredState::PageKey(1, 101), CopyOf(to, 1)}};
		// The row of k 2 grown past its page: the forwarded record (its back pointer -- page 100, file 1, slot 1 --
		// after its data) inserted on page 101, the row turned into a stub (09, page 101, file 1, slot 1).
		const std::string forwarded = Cd(0x11, {CdInt(2), std::string(40, 'f')}, false) + Hex("640000000100"
																							  "0100");
		const std::string stub =
			Hex("09"
				"65000000"
				"0100"
				"0100");
		const std::string row = CdRowOf(2, 1000);
		auto on = [](BuiltRecord b, uint32_t page) {
			b.record.page = page;
			return b;
		};
		BuiltTail committed;
		committed.Mark(2, log_op::BEGIN_XACT, 73);
		committed.Add(3, on(Row(log_op::INSERT_ROWS, HEAP, 1, {AsBytes(forwarded), Bytes(), Four(0)}), 101), 73);
		committed.Add(
			4, Row(log_op::MODIFY_ROW, HEAP, 1, {AsBytes(row), AsBytes(stub)}, 0, static_cast<uint16_t>(row.size())),
			73);
		committed.Mark(5, log_op::COMMIT_XACT, 73);
		const RecoveredState c = RecoverBuilt(committed, copies, plan);
		const uint64_t k100 = RecoveredState::PageKey(1, 100), k101 = RecoveredState::PageKey(1, 101);
		const bool forwarded_ok = c.unrecoverable.empty() && c.pages.count(k100) && c.pages.count(k101) &&
								  c.pages.at(k100).slots.size() == 2 && c.pages.at(k100).slots[1] == stub &&
								  c.pages.at(k101).slots.size() == 2 && c.pages.at(k101).slots[1] == forwarded;
		// Its copy read back: the stub cut at 9 bytes, the forwarded record at its back pointer's end (CD walk).
		bool read_back = false;
		if (forwarded_ok) {
			std::vector<uint8_t> a, b;
			c.pages.at(k100).Render(a);
			c.pages.at(k101).Render(b);
			Page pa, pb;
			pa.bytes = a;
			pa.header = ReadPageHeader(a.data());
			pb.bytes = b;
			pb.header = ReadPageHeader(b.data());
			const RecoveredPage ra = RecoveredPage::FromCopy(pa, true), rb = RecoveredPage::FromCopy(pb, true);
			read_back = ra.slots.size() == 2 && ra.slots[1] == stub && rb.slots.size() == 2 && rb.slots[1] == forwarded;
		}
		Check(forwarded_ok && read_back,
			  "committed: the forwarded record inserted, the row made a stub; read back from their pages whole");

		BuiltTail open;
		open.Mark(2, log_op::BEGIN_XACT, 74);
		open.Add(3, on(Row(log_op::INSERT_ROWS, HEAP, 1, {AsBytes(forwarded), Bytes(), Four(0)}), 101), 74);
		open.Add(4,
				 Row(log_op::MODIFY_ROW, HEAP, 1, {AsBytes(row), AsBytes(stub)}, 0, static_cast<uint16_t>(row.size())),
				 74);
		const RecoveredState o = RecoverBuilt(open, copies, plan);
		Check(o.unrecoverable.empty() && o.pages.count(k100) && o.pages.at(k100).slots[1] == row &&
				  o.pages.count(k101) && o.pages.at(k101).slots.size() == 2 && o.pages.at(k101).slots[1].empty(),
			  "open: the stub made the row again, the forwarded record's slot freed");
	}
}

//! Spec 090 PR 4c: a COMPRESSION_INFO's record (E26: a 52-byte fixed part, its kind u32 @48; kinds 1 and 3 then u16 1,
//! u16 the CI's length, the CI; kind 0 four zero bytes), on page 100 of the unit.
static BuiltRecord CompressionInfoRecord(uint32_t kind, const std::string &ci, uint8_t context = 0x02) {
	BuiltRecord b;
	b.bytes.assign(52, 0);
	for (int i = 0; i < 4; i++) {
		b.bytes[48 + i] = static_cast<uint8_t>(kind >> (8 * i));
	}
	if (kind == 0) {
		b.bytes.insert(b.bytes.end(), 4, 0);
	} else {
		Bytes head(4, 0);
		Put16(head, 0, 1);
		Put16(head, 2, static_cast<uint16_t>(ci.size()));
		b.bytes.insert(b.bytes.end(), head.begin(), head.end());
		b.bytes.insert(b.bytes.end(), ci.begin(), ci.end());
	}
	while (b.bytes.size() % 4) {
		b.bytes.push_back(0);
	}
	LogRecord &r = b.record;
	r.op = log_op::COMPRESSION_INFO;
	r.context = context;
	r.has_page = true;
	r.has_slot = true;
	r.file = 1;
	r.page = 100;
	r.slot = 0xFFFF;
	r.has_allocation_unit = true;
	r.allocation_unit = 0x0100000000640000ull;
	r.fixed_length = 52;
	return b;
}

//! Spec 090 PR 4c (review of #797): a CI of `anchor` and a dictionary of `entries` entries of `entry_bytes` bytes each
//! (E23: flags 0x06, the dictionary's offset and the CI's size, the anchor, then the dictionary: its count, each
//! entry's end, the entries) -- a CI as large as a real page's.
static std::string DictionaryCi(const std::string &anchor, size_t entries, size_t entry_bytes) {
	std::string dictionary(2 + 2 * entries, '\0');
	dictionary[0] = static_cast<char>(entries & 0xff);
	dictionary[1] = static_cast<char>(entries >> 8);
	for (size_t i = 0; i < entries; i++) {
		const size_t stop = 2 + 2 * entries + (i + 1) * entry_bytes;
		dictionary[2 + 2 * i] = static_cast<char>(stop & 0xff);
		dictionary[3 + 2 * i] = static_cast<char>(stop >> 8);
	}
	for (size_t i = 0; i < entries; i++) {
		dictionary += std::string(entry_bytes, static_cast<char>('a' + i % 26));
	}
	const size_t at = 7 + anchor.size(), size = at + dictionary.size();
	std::string ci = std::string("\x06\x00\x00", 3);
	ci.push_back(static_cast<char>(at & 0xff));
	ci.push_back(static_cast<char>(at >> 8));
	ci.push_back(static_cast<char>(size & 0xff));
	ci.push_back(static_cast<char>(size >> 8));
	return ci + anchor + dictionary;
}

//! Spec 090 PR 4c: a PAGE unit's pages under recovery -- the CI a COMPRESSION_INFO gives, a split's moves in PAGE form
//! decoded against it, the render in PAGE form and back, a FORMAT_PAGE clearing it -- and the matrix's refusals.
static void PageCompressionChecks() {
	std::cout << "PAGE compression: the CI in a page's state, a split's 0x10 moves, the render, the refusals"
			  << std::endl;
	constexpr uint8_t CLUSTERED = 0x02, HEAP = 0x01;
	RecoveryUnit u = PlannedUnit(CdIntColumns(), 2);
	Check(u.cd && u.paged && u.kind == RecoveryUnit::Kind::Clustered, "a PAGE rowset's in-row unit: cd and paged");
	// A CI of an anchor alone: k none, v 1000 -- so a v of 1000 is EMPTY in PAGE form.
	const std::string anchor = Cd(0x01, {"-", CdInt(1000)}, false);
	std::string ci = std::string("\x02\x00\x00", 3);
	ci.push_back(static_cast<char>((5 + anchor.size()) & 0xff));
	ci.push_back(static_cast<char>((5 + anchor.size()) >> 8));
	ci += anchor;
	auto paged_page = [](const std::vector<std::string> &rows) {
		RecoveredPage p = DataPage(rows);
		p.cd = p.paged = true;
		return p;
	};

	RecoveredPage p = paged_page({CdRowOf(1, 1000), CdRowOf(2, 1001)});
	Check(Redo(p, CompressionInfoRecord(1, ci), u).empty() && p.ci == ci && (p.header[2] & 0x80),
		  "Compress_Page: the page's CI, its header's 0x80 set");
	const std::string before = p.ci;
	Check(Redo(p, CompressionInfoRecord(0, std::string()), u).empty() && p.ci == before,
		  "Reset_PageModCnt: nothing a reader reads changed");
	std::vector<uint8_t> rendered;
	const bool fits = p.Render(rendered);
	Check(fits && (rendered[2] & 0x80) && std::memcmp(rendered.data() + 96, ci.data(), ci.size()) == 0,
		  "rendered: its CI at offset 96, the flag set");
	if (fits) {
		Page copy;
		copy.bytes = rendered;
		copy.header = ReadPageHeader(copy.bytes.data());
		const uint16_t slot0 = static_cast<uint16_t>(rendered[PAGE_SIZE - 2] | (rendered[PAGE_SIZE - 1] << 8));
		CdRecord stored;
		ReadCdRecord(rendered.data(), PAGE_SIZE, PAGE_SIZE - 4, slot0, "t", stored);
		const RecoveredPage back = RecoveredPage::FromCopy(copy, true, true);
		Check(stored.values[1].code == CD_EMPTY && back.ci == ci && back.slots == p.slots,
			  "its records in PAGE form (v 1000 EMPTY under the anchor), read back into the same ROW form");
	}
	// A split's move in PAGE form (byte 61 0x10): k 3, v 1000 as the anchor's EMPTY, decoded into its ROW form.
	BuiltRecord moved = Row(log_op::INSERT_ROWS, CLUSTERED, 2, {AsBytes(Cd(0x01, {CdInt(3), ""})), Bytes(), Four(0)});
	moved.bytes[61] = 0x10;
	Check(Redo(p, moved, u).empty() && p.slots.size() == 3 && p.slots[2] == CdRowOf(3, 1000),
		  "a split's move of byte 61 0x10: decoded against the page's CI into the ROW form");
	// MODIFY_COLUMNS of 0x20: ranges on the ROW form (v of k 1: its two bytes at 4).
	BuiltRecord columns = Row(log_op::MODIFY_COLUMNS, CLUSTERED, 0,
							  {AsBytes(Hex("04000000")), AsBytes(Hex("0200")), AsBytes(Cd(0x19, {CdInt(1)}, false)),
							   Bytes(), Bytes(), AsBytes(Hex("83e9"))});
	columns.bytes[61] = 0x20;
	Check(Redo(p, columns, u).empty() && p.slots[0] == CdRowOf(1, 1001), "a MODIFY_COLUMNS of 0x20 on the ROW form");

	// The refusals: 0x10 on a page with no CI, a MODIFY_ROW of a clustered PAGE rowset, a COMPRESSION_INFO of another
	// kind or on a page of a rowset that is not PAGE-compressed.
	RecoveredPage bare = paged_page({CdRowOf(1, 1000)});
	const std::string no_ci = Redo(bare, moved, u);
	BuiltRecord modify = Row(log_op::MODIFY_ROW, CLUSTERED, 0, {AsBytes(Hex("83e8")), AsBytes(Hex("83e9"))}, 4, 2);
	const std::string row_modify = Redo(bare, modify, u);
	const std::string kind2 = Redo(bare, CompressionInfoRecord(2, ci), u);
	RecoveryUnit row = u;
	row.paged = false;
	const std::string on_row = Redo(bare, CompressionInfoRecord(1, ci), row);
	Check(no_ci.find("no CI") != std::string::npos && row_modify.find("byte 61") != std::string::npos &&
			  kind2.find("kind 2") != std::string::npos && on_row.find("not PAGE-compressed") != std::string::npos &&
			  bare.slots[0] == CdRowOf(1, 1000) && bare.ci.empty(),
		  "refused, the page unchanged: " + no_ci + "; " + row_modify + "; " + kind2 + "; " + on_row);
	// A heap's page the rows SHRINKFILE moves fill gets its CI as a clustered one's does.
	RecoveryUnit heap = u;
	heap.kind = RecoveryUnit::Kind::Heap;
	Check(Redo(bare, CompressionInfoRecord(1, ci, HEAP), heap).empty() && !bare.ci.empty() &&
			  bare.slots[0] == CdRowOf(1, 1000),
		  "a COMPRESSION_INFO on a heap's page");
	// A PAGE heap's MODIFY_ROW of 0x20, on a page with no CI (page_window: the review of #771's first point).
	RecoveredPage heap_page = paged_page({CdRowOf(1, 1000)});
	BuiltRecord heap_modify = Row(log_op::MODIFY_ROW, HEAP, 0, {AsBytes(Hex("83e8")), AsBytes(Hex("83e9"))}, 4, 2);
	heap_modify.bytes[61] = 0x20;
	Check(Redo(heap_page, heap_modify, heap).empty() && heap_page.slots[0] == CdRowOf(1, 1001),
		  "a PAGE heap's MODIFY_ROW of 0x20 on a page with no CI: ranges on the ROW form");

	// A FORMAT_PAGE with no image: the page laid out empty, its CI gone and its flag clear (the review of #771's third
	// point).
	BuiltRecord format = Row(log_op::FORMAT_PAGE, CLUSTERED, 0, {});
	Check(Redo(p, format, u).empty() && p.ci.empty() && !(p.header[2] & 0x80) && p.slots.empty() && p.paged,
		  "a FORMAT_PAGE: the page empty, no CI, its 0x80 clear");
	p.slots = {CdRowOf(5, 1000)};
	Check(p.Render(rendered) && !(rendered[2] & 0x80), "rendered with no CI: its records in ROW form, no flag");

	// A page with a CI holding a ghost (CD type 3, encoded with its type kept) and a forwarding stub (written whole):
	// rendered and read back into the same state.
	RecoveredPage mixed = paged_page(
		{Cd(0x0d, {CdInt(1), CdInt(1000)}), std::string("\x09\x65\x00\x00\x00\x01\x00\x00\x00", 9), CdRowOf(2, 1000)});
	mixed.ci = ci;
	mixed.header[2] |= 0x80;
	const bool mixed_fits = mixed.Render(rendered);
	Check(mixed_fits, "a page with a CI, a ghost and a stub: rendered");
	if (mixed_fits) {
		Page copy;
		copy.bytes = rendered;
		copy.header = ReadPageHeader(copy.bytes.data());
		const RecoveredPage back = RecoveredPage::FromCopy(copy, true, true);
		Check(back.slots == mixed.slots && back.ci == ci, "read back: the ghost in ROW form, the stub whole");
		// The same page logged whole (a FORMAT_PAGE's image): its CI and its records in ROW form taken from the image.
		RecoveredPage imaged = paged_page({});
		BuiltRecord image =
			Row(log_op::FORMAT_PAGE, CLUSTERED, 0, {AsBytes(std::string(rendered.begin(), rendered.end()))});
		Check(Redo(imaged, image, u).empty() && imaged.ci == ci && imaged.slots == mixed.slots,
			  "a FORMAT_PAGE's image of a PAGE page: its CI and its records in ROW form");
	}
	// A record that does not encode against the CI: not rendered, and why said.
	RecoveredPage broken = paged_page({std::string("\x01\x02\xd2", 3)});
	broken.ci = ci;
	std::string why;
	Check(!broken.Render(rendered, &why) && !why.empty(),
		  "a record that does not encode: not rendered, why said: " + why);

	// The review of step 2's first finding: a row an open transaction deleted, then moved by a split into a new page in
	// PAGE form (a Copy_CompressionInfo, then the move, byte 61 0x10) whose key column is prefix-coded against the
	// anchor: its key noted in its ROW form, so undo finds its ghost where the split put it.
	{
		const uint64_t from_key = RecoveredState::PageKey(1, 100);
		RecoveryPlan plan;
		plan.units[UNIT] = u;
		// k anchored at 1000 (two bytes 83e8): k 1003 (83eb) in PAGE form is a prefix of 1 and the suffix eb.
		const std::string k_anchor = Cd(0x01, {CdInt(1000), "-"}, false);
		std::string k_ci = std::string("\x02\x00\x00", 3);
		k_ci.push_back(static_cast<char>((5 + k_anchor.size()) & 0xff));
		k_ci.push_back(static_cast<char>((5 + k_anchor.size()) >> 8));
		k_ci += k_anchor;
		RecoveredPage source = paged_page({CdRowOf(1000, 5), CdRowOf(1003, 7)});
		std::map<uint64_t, Page> copies = {{from_key, CopyOf(source, 9)}};
		const std::string split_begin = std::string("S\0p\0l\0i\0t\0P\0a\0g\0e\0", 18);
		BuiltTail tail;
		tail.Mark(10, log_op::BEGIN_XACT, 50);
		tail.Add(11, Row(log_op::DELETE_ROWS, 0x13, 1, {AsBytes(CdRowOf(1003, 7))}), 50);  // ghosted, left open
		tail.Add(12, Row(log_op::BEGIN_XACT, 0, 0, {AsBytes(split_begin)}), 51);
		BuiltRecord laid = Row(log_op::FORMAT_PAGE, CLUSTERED, 0, {});
		laid.record.page = 101;
		tail.Add(13, std::move(laid), 51);
		BuiltRecord copied = CompressionInfoRecord(3, k_ci);
		copied.record.page = 101;
		tail.Add(14, std::move(copied), 0);
		BuiltRecord move =
			Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(Cd(0x0d, {"01eb", CdInt(7)})), Bytes(), Four(0)});
		move.bytes[61] = 0x10;
		move.record.page = 101;
		tail.Add(15, std::move(move), 51);
		tail.Add(16, Row(log_op::DELETE_SPLIT, CLUSTERED, 1, {}, 0, 0, 1), 51);
		tail.Mark(17, log_op::COMMIT_XACT, 51);
		const RecoveredState state = RecoverBuilt(tail, copies, plan);
		const auto moved_to = state.pages.find(RecoveredState::PageKey(1, 101));
		const bool found = moved_to != state.pages.end() && moved_to->second.slots.size() == 1 &&
						   moved_to->second.slots[0] == CdRowOf(1003, 7) && moved_to->second.ci == k_ci;
		Check(
			state.unrecoverable.empty() && found,
			"an open delete's ghost moved by a split in PAGE form (its key prefix-coded): found there and undone, the "
			"page's CI the copied one" +
				(state.unrecoverable.empty() ? std::string() : ": " + state.unrecoverable.begin()->second));
	}

	// The review of #797, point 2: a split's moves into a page a FORMAT_PAGE laid out from an image that carries a CI
	// (and no Copy_CompressionInfo after it) are decoded against the image's CI, as redo decodes them, not against the
	// page's copy's older one: the moved ghost's key is noted, and undo finds it.
	{
		RecoveryPlan plan;
		plan.units[UNIT] = u;
		const std::string k_anchor = Cd(0x01, {CdInt(1000), "-"}, false);
		const std::string old_anchor = Cd(0x01, {CdInt(2000), "-"}, false);	 // 01eb against it: k 2027, not 1003
		auto anchor_ci = [](const std::string &a) {
			std::string c = std::string("\x02\x00\x00", 3);
			c.push_back(static_cast<char>((5 + a.size()) & 0xff));
			c.push_back(static_cast<char>((5 + a.size()) >> 8));
			return c + a;
		};
		const std::string k_ci = anchor_ci(k_anchor);
		RecoveredPage source = paged_page({CdRowOf(1000, 5), CdRowOf(1003, 7)});
		RecoveredPage older = paged_page({});
		older.id = PagePointer{101, 1};
		older.ci = anchor_ci(old_anchor);
		older.header[2] |= 0x80;
		std::map<uint64_t, Page> copies = {{RecoveredState::PageKey(1, 100), CopyOf(source, 9)},
										   {RecoveredState::PageKey(1, 101), CopyOf(older, 9)}};
		RecoveredPage imaged = paged_page({});
		imaged.id = PagePointer{101, 1};
		imaged.ci = k_ci;
		imaged.header[2] |= 0x80;
		std::vector<uint8_t> image;
		const bool image_fits = imaged.Render(image);
		const std::string split_begin = std::string("S\0p\0l\0i\0t\0P\0a\0g\0e\0", 18);
		BuiltTail tail;
		tail.Mark(10, log_op::BEGIN_XACT, 50);
		tail.Add(11, Row(log_op::DELETE_ROWS, 0x13, 1, {AsBytes(CdRowOf(1003, 7))}), 50);  // ghosted, left open
		tail.Add(12, Row(log_op::BEGIN_XACT, 0, 0, {AsBytes(split_begin)}), 51);
		BuiltRecord laid = Row(log_op::FORMAT_PAGE, CLUSTERED, 0, {Bytes(image.begin(), image.end())});
		laid.record.page = 101;
		tail.Add(13, std::move(laid), 51);
		BuiltRecord move =
			Row(log_op::INSERT_ROWS, CLUSTERED, 0, {AsBytes(Cd(0x0d, {"01eb", CdInt(7)})), Bytes(), Four(0)});
		move.bytes[61] = 0x10;
		move.record.page = 101;
		tail.Add(14, std::move(move), 51);
		tail.Add(15, Row(log_op::DELETE_SPLIT, CLUSTERED, 1, {}, 0, 0, 1), 51);
		tail.Mark(16, log_op::COMMIT_XACT, 51);
		const RecoveredState state = RecoverBuilt(tail, copies, plan);
		const auto moved_to = state.pages.find(RecoveredState::PageKey(1, 101));
		const bool found = moved_to != state.pages.end() && moved_to->second.slots.size() == 1 &&
						   moved_to->second.slots[0] == CdRowOf(1003, 7) && moved_to->second.ci == k_ci;
		Check(image_fits && state.unrecoverable.empty() && found,
			  "a split's move into a page laid out from an image with a CI: decoded against the image's CI (not the "
			  "copy's), the ghost found there and undone" +
				  (state.unrecoverable.empty() ? std::string() : ": " + state.unrecoverable.begin()->second));
	}

	// The review of #797, point 1: the CI kept for a split's moves is a split's, not every compressed page's. Each
	// check runs a tail twice, with a CI of an anchor alone and with one of 3 KB, on a unit an open transaction
	// changed; the difference in the most bytes the recovery reports is what the CIs' size costs.
	{
		RecoveryPlan plan;
		plan.units[UNIT] = u;
		const std::string big_ci = DictionaryCi(anchor, 100, 30);
		constexpr uint32_t PAGES = 1200;
		std::map<uint64_t, Page> copies;
		for (uint32_t i = 0; i <= PAGES; i++) {
			RecoveredPage page = paged_page({CdRowOf(static_cast<int32_t>(i), 1000)});
			page.id = PagePointer{100 + i, 1};
			copies[RecoveredState::PageKey(1, 100 + i)] = CopyOf(page, 9);
		}
		auto most = [&](BuiltTail &tail, bool &recovered) {
			uint64_t bytes = 0;
			const RecoveredState s =
				RecoverBuilt(tail, copies, plan, [&](uint64_t b) { bytes = std::max<uint64_t>(bytes, b); });
			recovered = s.unrecoverable.empty();
			return bytes;
		};
		const uint64_t grown = PAGES * static_cast<uint64_t>(big_ci.size() - ci.size());

		// Compress_Page (kind 1) on every page: no move follows one (measured), so none is kept beside the page's own
		// CI -- the bytes grow by the CIs once (the pages' states), not twice.
		auto compressed = [&](const std::string &each) {
			BuiltTail tail;
			tail.Mark(10, log_op::BEGIN_XACT, 60);
			tail.Add(11, Row(log_op::DELETE_ROWS, 0x13, 0, {AsBytes(CdRowOf(0, 1000))}), 60);  // the unit held
			for (uint32_t i = 1; i <= PAGES; i++) {
				BuiltRecord c = CompressionInfoRecord(1, each);
				c.record.page = 100 + i;
				tail.Add(11 + i, std::move(c), 0);
			}
			return tail;
		};
		BuiltTail small_tail = compressed(ci), big_tail = compressed(big_ci);
		bool small_ok = false, big_ok = false;
		const uint64_t small = most(small_tail, small_ok), big = most(big_tail, big_ok);
		Check(small_ok && big_ok && big - small < grown * 3 / 2,
			  "Compress_Page on " + std::to_string(PAGES) + " pages: the bytes grow by their CIs once (" +
				  std::to_string(big - small) + " for " + std::to_string(grown) + ")");

		// FORMAT_PAGE images that carry a CI, by a load (no split): none kept beside the pages' own either.
		auto imaged = [&](const std::string &each) {
			BuiltTail tail;
			tail.Mark(10, log_op::BEGIN_XACT, 60);
			tail.Add(11, Row(log_op::DELETE_ROWS, 0x13, 0, {AsBytes(CdRowOf(0, 1000))}), 60);  // the unit held
			tail.Mark(12, log_op::BEGIN_XACT, 61);
			for (uint32_t i = 1; i <= PAGES; i++) {
				RecoveredPage page = paged_page({});
				page.id = PagePointer{100 + i, 1};
				page.ci = each;
				page.header[2] |= 0x80;
				std::vector<uint8_t> image;
				page.Render(image);
				BuiltRecord laid = Row(log_op::FORMAT_PAGE, CLUSTERED, 0, {Bytes(image.begin(), image.end())});
				laid.record.page = 100 + i;
				tail.Add(12 + i, std::move(laid), 61);
			}
			tail.Mark(13 + PAGES, log_op::COMMIT_XACT, 61);
			return tail;
		};
		BuiltTail small_images = imaged(ci), big_images = imaged(big_ci);
		const uint64_t small_imaged = most(small_images, small_ok), big_imaged = most(big_images, big_ok);
		Check(small_ok && big_ok && big_imaged - small_imaged < grown * 3 / 2,
			  "a load's " + std::to_string(PAGES) +
				  " pages laid out from images with a CI: the bytes grow by their CIs once (" +
				  std::to_string(big_imaged - small_imaged) + " for " + std::to_string(grown) + ")");

		// A split's Copy_CompressionInfo, its move, and an ordinary insert into the new page after them: the kept CI
		// goes at the insert. Without the insert each split's stays (the page's next change may be a move still).
		auto splits = [&](const std::string &each, bool insert_after) {
			BuiltTail tail;
			uint32_t at = 10;
			tail.Mark(at++, log_op::BEGIN_XACT, 60);
			tail.Add(at++, Row(log_op::DELETE_ROWS, 0x13, 0, {AsBytes(CdRowOf(0, 1000))}), 60);	 // the unit held
			const std::string split_begin = std::string("S\0p\0l\0i\0t\0P\0a\0g\0e\0", 18);
			for (uint32_t i = 1; i <= PAGES / 4; i++) {
				const uint64_t split = 1000 + i, insert = 5000 + i;
				const uint32_t page = 100 + PAGES + i;
				tail.Add(at++, Row(log_op::BEGIN_XACT, 0, 0, {AsBytes(split_begin)}), split);
				BuiltRecord laid = Row(log_op::FORMAT_PAGE, CLUSTERED, 0, {});
				laid.record.page = page;
				tail.Add(at++, std::move(laid), split);
				BuiltRecord copied = CompressionInfoRecord(3, each);
				copied.record.page = page;
				tail.Add(at++, std::move(copied), 0);
				BuiltRecord move =
					Row(log_op::INSERT_ROWS, CLUSTERED, 0,
						{AsBytes(Cd(0x01, {CdInt(static_cast<int32_t>(20000 + 2 * i)), ""})), Bytes(), Four(0)});
				move.bytes[61] = 0x10;
				move.record.page = page;
				tail.Add(at++, std::move(move), split);
				tail.Mark(at++, log_op::COMMIT_XACT, split);
				if (insert_after) {
					tail.Mark(at++, log_op::BEGIN_XACT, insert);
					BuiltRecord row = Row(log_op::INSERT_ROWS, CLUSTERED, 1,
										  {AsBytes(CdRowOf(static_cast<int32_t>(20001 + 2 * i), 1000))});
					row.record.page = page;
					tail.Add(at++, std::move(row), insert);
					tail.Mark(at++, log_op::COMMIT_XACT, insert);
				}
			}
			return tail;
		};
		const uint64_t kept = (PAGES / 4) * static_cast<uint64_t>(big_ci.size() - ci.size());
		BuiltTail small_kept = splits(ci, false), big_kept = splits(big_ci, false);
		BuiltTail small_gone = splits(ci, true), big_gone = splits(big_ci, true);
		bool a = false, b = false, c = false, d = false;
		const uint64_t with_kept = most(big_kept, a) - most(small_kept, b);
		const uint64_t with_gone = most(big_gone, c) - most(small_gone, d);
		Check(a && b && c && d && with_gone + kept / 2 < with_kept,
			  "a split's kept CI goes at the new page's next ordinary record: " + std::to_string(with_gone) +
				  " bytes for the CIs' size with an insert after each split, " + std::to_string(with_kept) +
				  " without (" + std::to_string(kept) + " a copy of each)");
	}
}

int main() {
	DuckDB db(nullptr);
	db.LoadStaticExtension<MssqlExtension>();
	Connection con(db);
	auto &context = *con.context;

	std::cout << "The page model: a copy read into it and rendered back" << std::endl;
	{
		auto headers = OpenBackupHeaders(context, std::vector<std::string>{"test/data/backup/full.bak"});
		auto pages = OpenBackupPages(context, *headers);
		const PageStore &store = *pages->store;
		size_t pages_seen = 0, same = 0;
		for (uint32_t page = 16; page < 400; page++) {
			Page copy;
			if (store.Fetch(1, page, copy) != PageState::Present || copy.header.type != 1) {
				continue;
			}
			pages_seen++;
			const RecoveredPage model = RecoveredPage::FromCopy(copy);
			std::vector<uint8_t> rendered;
			bool equal = model.Render(rendered) && model.slots.size() == copy.header.slot_count;
			// Each slot's record the same bytes (records repacked: the offsets may differ, not the records).
			for (uint16_t s = 0; equal && s < copy.header.slot_count; s++) {
				auto offset = [](const std::vector<uint8_t> &b, uint16_t slot) {
					return static_cast<uint16_t>(b[PAGE_SIZE - 2 - 2 * slot] | (b[PAGE_SIZE - 1 - 2 * slot] << 8));
				};
				const uint16_t a = offset(copy.bytes, s), b = offset(rendered, s);
				const std::string &rec = model.slots[s];
				equal = rec.empty()
							? (a < 96 && b == 0)
							: (b >= 96 && std::memcmp(rendered.data() + b, copy.bytes.data() + a, rec.size()) == 0);
			}
			same += equal ? 1 : 0;
		}
		Check(pages_seen > 10 && same == pages_seen,
			  std::to_string(same) + " of " + std::to_string(pages_seen) + " data pages: their records rendered back");
	}

	RecordChecks();
	RecoveryChecks();
	StageFailedCopyChecks();
	BootPageChecks();
	RowCountChecks();
	RowCountBaseStageChecks();
	RecordKindChecks();
	MapBoundChecks();
	KeyChecks();
	RowCompressionChecks();
	PageCompressionChecks();
	FixtureChecks(context);

	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("all checks passed")) << std::endl;
	return failures ? 1 : 0;
}
