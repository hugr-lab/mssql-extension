// Spec 090 restore mode: a backup's own log tail redone over its page copies, then its open transactions undone
// (backup_recovery). The page model's round trip (a copy's page read into it and rendered back holds the same
// records); one row record redone or undone over a built page (RedoRowRecord, UndoRowRecord), each operation and
// context of D2; and recovery of the committed fixtures whose tail changes rows -- open_tail (one transaction held
// open across a full), tail_window (changes at known points of the copy) -- each table of which the oracle lane
// compares with a RESTORE row for row (compare_rows.sh RECOVERY).

#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "backup/backup_boot.hpp"
#include "backup/backup_catalog_model.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record.hpp"
#include "backup/backup_recovery.hpp"
#include "backup/backup_system_tables.hpp"
#include "duckdb.hpp"
#include "mssql_extension.hpp"

using namespace duckdb;
using namespace duckdb::mssql::backup;

static int failures = 0;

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

static Bytes AsBytes(const std::string &s) {
	return Bytes(s.begin(), s.end());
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
	clustered.key.emplace_back(4, 4);
	clustered.key_order = "s";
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
		Check(!many.Render(rendered), "a page of 5001 slots, empty ones but one, does not render");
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
		// A slot array that does not match the header's slot count is no image: the page laid out empty.
		RecoveredPage odd;
		odd.id = PagePointer{100, 1};
		const Bytes wrong(4, 0);
		Check(Redo(odd, Row(log_op::FORMAT_PAGE, HEAP, 0xFFFF, {head, wrong}), heap).empty() && odd.slots.empty(),
			  "a head whose slot array is not the header's count's is not taken as an image");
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
		UnitPageLister list = [&](uint64_t auid) {
			for (const auto &u : bootstrap.allocation_units) {
				if (u.auid == auid) {
					return UnitPages(store, u);
				}
			}
			return std::vector<PagePointer>();
		};
		TailBounds bounds;
		bounds.first = set.first_lsn;
		bounds.last = set.last_lsn;
		bounds.checkpoint = set.checkpoint_lsn;
		out.state = RecoverTail(store, cursor, bounds, plan, list, nullptr);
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

static void FixtureChecks(ClientContext &context) {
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
	FixtureChecks(context);

	std::cout << (failures ? "FAILED: " + std::to_string(failures) : std::string("all checks passed")) << std::endl;
	return failures ? 1 : 0;
}
