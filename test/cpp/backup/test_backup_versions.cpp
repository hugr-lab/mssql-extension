// Backups under accelerated database recovery: UndoneTransactions, AbortedTransactions and VersionResolver
// (backup/backup_versions.hpp).
//
// The records, tags and log records are those of synthetic databases made on throwaway containers (SQL Server 2025,
// 2026-12-22; specs/085-backup-reader-core/research/adr). The version store's page is crafted around a version taken
// from one, and so are the damaged ones.

#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "backup/backup_aborted.hpp"
#include "backup/backup_versions.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	failures += ok ? 0 : 1;
}

std::vector<uint8_t> Hex(const std::string &hex) {
	std::vector<uint8_t> out;
	for (size_t i = 0; i + 1 < hex.size(); i += 2) {
		out.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
	}
	return out;
}

void Put(std::vector<uint8_t> &out, size_t at, uint64_t v, size_t bytes) {
	for (size_t i = 0; i < bytes; i++) {
		out[at + i] = static_cast<uint8_t>(v >> (8 * i));
	}
}

struct Pages : VersionPages {
	std::map<uint64_t, std::vector<uint8_t>> pages;
	int reads = 0;
	bool ReadPage(uint16_t file, uint32_t page, std::vector<uint8_t> &out, std::string &why) override {
		reads++;
		auto p = pages.find((static_cast<uint64_t>(file) << 32) | page);
		if (p == pages.end()) {
			why = "not in the backup";
			return false;
		}
		out = p->second;
		return true;
	}
	//! A version store page of one row: `version`, pushed by `transaction` in its nested id `nested`.
	void Add(uint16_t file, uint32_t page, uint64_t transaction, uint32_t nested, const std::vector<uint8_t> &version,
			 uint32_t rest = 0) {
		std::vector<uint8_t> row(62, 0);
		row[0] = 0x30;
		Put(row, 2, 62, 2);
		Put(row, 4, transaction, 8);
		Put(row, 20, nested, 4);
		Put(row, 36, rest, 4);
		Put(row, 40, rest ? 1 : 0, 2);
		const size_t start = 62 + 2 + 2 + 2 + 2;
		row.resize(start);
		Put(row, 62, 10, 2);
		Put(row, 66, 1, 2);
		Put(row, 68, start + version.size(), 2);
		row.insert(row.end(), version.begin(), version.end());
		std::vector<uint8_t> bytes(8192, 0);
		bytes[0] = 1;
		bytes[1] = 1;
		Put(bytes, 22, 1, 2);
		Put(bytes, 32, page, 4);
		Put(bytes, 36, file, 2);
		std::copy(row.begin(), row.end(), bytes.begin() + 96);
		Put(bytes, 8190, 96, 2);
		pages[(static_cast<uint64_t>(file) << 32) | page] = bytes;
	}
};

const char *const UPDATED =
	"70000c0001000000ffffffff030000010017006f726967010000000203fcff1a0500000000"
	"0100000004000000040000000800080038c9475a01000000";
const char *const BEFORE = "30000c000100000001000000030000010017006f726967";
const char *const INSERTED = "70000c00640000006400000003000001001a0061626f727465640a0000000300fcff1a0500000000";
const char *const TWICE = "70000c0006000000591b0000030000010017006f726967090c0080010000001a0500000000";
const char *const DELETED =
	"7c000c0001000000010000000300000100170"
	"06f726967020000000100fcff1a0500000000";
constexpr uint64_t T = 0x51a;

using Outcome = ResolvedRecord::Outcome;

ResolvedRecord Resolve(const UndoneTransactions &undone, Pages &pages, const std::vector<uint8_t> &record,
					   TaggedForm form = TaggedForm::FixedVar) {
	VersionResolver r(undone, pages);
	ResolvedRecord out;
	r.Resolve(record.data(), record.size(), form, "a test's row", out);
	return out;
}

void Rows() {
	Pages pages;
	UndoneTransactions none, whole, nested;
	whole.Add(T);
	nested.AddNested(T, 2, 5);
	Check(none.Empty() && !whole.Empty() && !nested.Empty(), "a set is empty until a transaction is named");
	Check(Resolve(none, pages, Hex(UPDATED)).outcome == Outcome::AsStored, "no transaction undone: as stored");

	auto r = Resolve(whole, pages, Hex(UPDATED));
	Check(r.outcome == Outcome::Rebuilt && r.bytes == Hex(BEFORE), "an update beside its row is put back");
	Check(Resolve(nested, pages, Hex(UPDATED)).outcome == Outcome::AsStored, "its nested id is not a rolled-back one");
	Check(Resolve(whole, pages, Hex(INSERTED)).outcome == Outcome::NoRow, "an inserted row is none");
	Check(Resolve(nested, pages, Hex(DELETED)).bytes == Hex(BEFORE), "a delete that changed no byte is a row again");
	Check(Resolve(none, pages, Hex(DELETED)).outcome == Outcome::NoRow, "a deleted row is none");

	// Changed twice: the version store has the first change, which has the row before it beside it.
	r = Resolve(whole, pages, Hex(TWICE));
	Check(r.outcome == Outcome::NotFound && r.missing == VersionMissing::Unreadable, "a store page not read is said");
	pages.Add(1, 0xc09, T, 2, Hex(UPDATED));
	r = Resolve(whole, pages, Hex(TWICE));
	Check(r.outcome == Outcome::Rebuilt && r.bytes == Hex(BEFORE), "a version is followed through the store");
	r = Resolve(nested, pages, Hex(TWICE));
	std::vector<uint8_t> first = Hex(UPDATED);
	first.resize(Hex(BEFORE).size());
	first[0] = 0x30;
	Check(r.outcome == Outcome::Rebuilt && r.bytes == first, "a savepoint's rollback stops at the version before it");
	pages.Add(1, 0xc09, T + 1, 2, Hex(UPDATED));
	r = Resolve(whole, pages, Hex(TWICE));
	Check(r.outcome == Outcome::NotFound && r.missing == VersionMissing::Cleaned,
		  "another transaction's row is not it");
	std::vector<uint8_t> file3 = Hex(TWICE);
	file3[file3.size() - 10] = 3;
	pages.Add(3, 0xc09, T, 2, Hex(UPDATED));
	Check(Resolve(whole, pages, file3).bytes == Hex(BEFORE), "a version store in file 3 is not an insert's tag");
	std::vector<uint8_t> loop = Hex(TWICE);
	pages.Add(1, 0xc09, T, 2, loop);
	Check(Resolve(whole, pages, loop).outcome == Outcome::NotFound, "a version that names itself ends");

	// A string grown: two differences, the end offset and the bytes.
	const auto grown =
		Hex("70000c000100000001000000030000010019006f7269676162010000004205fcff1a0500000000"
			"02000000020000000200000006000000040000001100110013001300000000000000000017006f726967");
	r = Resolve(whole, pages, grown);
	Check(r.outcome == Outcome::Rebuilt && r.bytes == Hex(BEFORE), "a difference of two parts");
	// Three and five parts, a byte of the fixed columns each: their old bytes begin 16 bytes a part past the count.
	for (uint32_t parts : {3u, 5u}) {
		const auto before = Hex(BEFORE);
		auto many = Hex(UPDATED);
		const size_t at = before.size() + VERSION_TAG_BYTES;
		std::copy(before.begin() + 4, before.end(), many.begin() + 4);
		many.resize(at);
		many.resize(at + 4 + 16 * parts, 0xEE);
		Put(many, at, parts, 4);
		for (uint32_t i = 0; i < parts; i++) {
			const size_t offset = 4 + i;
			Put(many, at + 4 + 8 * i, 1, 4);
			Put(many, at + 8 + 8 * i, 1, 4);
			Put(many, at + 4 + 8 * parts + 4 * i, offset, 2);
			Put(many, at + 6 + 8 * parts + 4 * i, offset, 2);
			many.push_back(before[offset]);
			many[offset] = 0x5A;
		}
		Put(many, before.size() + 4, ((4 + 17 * parts) << 5) | 2, 2);
		r = Resolve(whole, pages, many);
		Check(r.outcome == Outcome::Rebuilt && r.bytes == before,
			  "a difference of " + std::to_string(parts) + " parts");
	}
	auto same = Hex(UPDATED);
	Put(same, Hex(BEFORE).size() + 4, (4 << 5) | 2, 2);
	Put(same, Hex(BEFORE).size() + VERSION_TAG_BYTES, 0, 4);
	Check(Resolve(whole, pages, same).bytes == first, "a difference of no parts: the tag alone changed");
	auto damaged = Hex(UPDATED);
	const size_t diff = Hex(BEFORE).size() + VERSION_TAG_BYTES;
	int bad = 0, tried = 0;
	for (size_t at : {diff, diff + 4, diff + 8, diff + 12, diff + 14}) {
		auto d = damaged;
		d[at + 1] = 0x7f;
		bad += Resolve(whole, pages, d).outcome == Outcome::NotFound;
		tried++;
	}
	Check(bad == tried, "a damaged difference is not found, never read past");
	auto longer = damaged;
	longer.push_back(0);
	Put(longer, Hex(BEFORE).size() + 4, (25 << 5) | 2, 2);
	Check(Resolve(whole, pages, longer).outcome == Outcome::NotFound, "a difference of another length than its tag's");
	auto cut = damaged;
	cut.resize(diff + 3);
	Check(Resolve(whole, pages, cut).outcome == Outcome::NotFound, "a difference cut off");
	// The server freed the store's page and gave it to another table: its slot is no record of the store.
	pages.Add(1, 0xc09, T, 2, Hex(UPDATED));
	auto &reused = pages.pages[(static_cast<uint64_t>(1) << 32) | 0xc09];
	const auto stored = reused;
	Put(reused, 96 + 2, 33330, 2);
	r = Resolve(whole, pages, Hex(TWICE));
	Check(r.outcome == Outcome::NotFound && r.missing == VersionMissing::Cleaned, "a reused store page is not found");
	reused = stored;
	pages.Add(1, 0xc09, T, 2, {});
	Check(Resolve(whole, pages, Hex(TWICE)).outcome == Outcome::NotFound, "a version of no bytes is not found");
	pages.Add(1, 0xc09, T, 2, {0x30, 0x00});
	Check(Resolve(whole, pages, Hex(TWICE)).outcome == Outcome::NotFound, "a version cut short is not found");
	// Two versions that name each other end after a few steps, not at the cap.
	std::vector<uint8_t> second = Hex(TWICE);
	second[second.size() - 14] = 0x0a;
	pages.Add(1, 0xc09, T, 2, second);
	pages.Add(1, 0xc0a, T, 2, Hex(TWICE));
	pages.reads = 0;
	r = Resolve(whole, pages, Hex(TWICE));
	Check(r.outcome == Outcome::NotFound && pages.reads < 20, "versions that name each other end at once");

	// So do versions with a whole record beside them between, which are steps as well.
	auto beside = [&](const std::vector<uint8_t> &inner) {
		auto row = Hex(BEFORE);
		row[0] |= 0x40;
		const auto tag = Hex("010000000100fcff1a0500000000");
		row.insert(row.end(), tag.begin(), tag.end());
		Put(row, Hex(BEFORE).size() + 4, (inner.size() << 5) | 1, 2);
		row.insert(row.end(), inner.begin(), inner.end());
		return row;
	};
	pages.Add(1, 0xc09, T, 2, beside(second));
	pages.Add(1, 0xc0a, T, 2, beside(second));
	pages.reads = 0;
	r = Resolve(whole, pages, beside(Hex(TWICE)));
	Check(r.outcome == Outcome::NotFound && r.why == "versions that name one another",
		  "versions that loop through whole records end at once");

	auto other = Hex(INSERTED);
	other[other.size() - 10] = 0;
	r = Resolve(whole, pages, other);
	Check(r.outcome == Outcome::NotFound && r.missing == VersionMissing::Unknown, "a tag of a form not met is said");
}

void Moved() {
	// A heap's moved row (SQL Server 2022): its difference is of the record without the back pointer, two bytes
	// shorter.
	Pages pages;
	UndoneTransactions whole;
	whole.Add(0xabe2);
	std::string u;
	for (int i = 0; i < 40; i++) {
		u += "75";
	}
	const auto moved = Hex("72000c00fa5a0d000900000003000002003d004780" + u +
						   "0004fd11000001005400"
						   "0f0000008204fcffe2ab00000000"
						   "01000000330000001000000008000800"
						   "4000728b08000000030000010018006969696969");
	auto r = Resolve(whole, pages, moved);
	Check(r.outcome == Outcome::Rebuilt && r.bytes == Hex("30000c00fa5a0d0008000000030000010018006969696969"),
		  "a moved row's difference is of the record without its back pointer");
	// Its back pointer the only variable column: the record without it has no such section.
	const auto alone =
		Hex("72000c0001000000090000000300060100"
			"1d80"
			"0004fd11000001005400"
			"0f0000000203fcffe2ab00000000"
			"01000000040000000400000008000800"
			"4000728b01000000");
	r = Resolve(whole, pages, alone);
	Check(r.outcome == Outcome::Rebuilt && r.bytes == Hex("10000c000100000001000000030006"),
		  "nor has it a section of variable columns when that was the only one");
	// Bit 0x2000 of a stored version's slot is no part of it.
	UndoneTransactions updated;
	updated.Add(T);
	pages.Add(1, 0xc09, T, 2, Hex(UPDATED));
	auto flagged = Hex(TWICE);
	Put(flagged, flagged.size() - 8, 0x2000, 2);
	Check(Resolve(updated, pages, flagged).bytes == Hex(BEFORE), "a stored version's slot without its flag");
}

void Short() {
	// A short row's version before is whole after the tag, where a difference would be longer: taken for "a delete that
	// changed no byte", the aborted value was the row's.
	Pages pages;
	UndoneTransactions none, whole;
	whole.Add(0x54d);
	const auto update =
		Hex("500010000c0000000c00000000000000020000"
			"010000006102fcff4d0500000000"
			"100010000c0000000200000000000000020000");
	auto r = Resolve(whole, pages, update);
	Check(r.outcome == Outcome::Rebuilt && r.bytes == Hex("100010000c0000000200000000000000020000"),
		  "a short row's version, whole beside it");
	Check(Resolve(none, pages, update).outcome == Outcome::AsStored, "a committed one is as stored");
	auto cut = update;
	cut.pop_back();
	Check(Resolve(whole, pages, cut).outcome == Outcome::NotFound, "one that runs past its page");
	r = Resolve(whole, pages, Hex("0302228c8c3d0000002101fcff4d05000000000102228c8200000000"), TaggedForm::Compressed);
	Check(r.outcome == Outcome::Rebuilt && r.bytes == Hex("0102228c8200000000"), "a short CD record's, whole");
	// Its difference is of the record padded to nine bytes.
	r = Resolve(whole, pages,
				Hex("0302228b8c3d000000a203fcff4d0500000000"
					"010000000900000009000000000000008a5576030102228b8701000000"),
				TaggedForm::Compressed);
	Check(r.outcome == Outcome::Rebuilt && r.bytes == Hex("0102228b8701000000"), "a short CD record's difference");
	// The whole one has a tag of its own, of another aborted transaction that inserted the row.
	whole.Add(0x54c);
	auto two = update;
	two.resize(33);
	const auto inserted = Hex("500010000c0000000200000000000000020000010000000300fcff4c0500000000");
	two.insert(two.end(), inserted.begin(), inserted.end());
	Put(two, 19 + 4, (inserted.size() << 5) | 1, 2);
	Check(Resolve(whole, pages, two).outcome == Outcome::NoRow, "a whole version's own tag is followed");
}

void Compressed() {
	// A ROW record of two columns (1, 'ab'), its header 0x03: tagged; the version store's version in ROW form.
	Pages pages;
	UndoneTransactions whole;
	whole.Add(T);
	const auto before =
		Hex("0102328261620000"
			"00");
	pages.Add(1, 0xc09, T, 1, before);
	auto r = Resolve(whole, pages,
					 Hex("0302328161"
						 "62"
						 "090c0080010000001a0500000000"),
					 TaggedForm::Compressed);
	Check(r.outcome == Outcome::Rebuilt && r.bytes[0] == 0x01 && r.row_form,
		  "a compressed row's version is in ROW form");
	const auto ghost =
		Hex("07"
			"090c0080010000001a0500000000");
	r = Resolve(whole, pages, ghost, TaggedForm::Compressed);
	Check(r.outcome == Outcome::Rebuilt && r.row_form, "a version ghost's row is in the store");
}

void GhostForwarded() {
	// 0x62 0x01: a heap's moved row deleted here, or moved on; the stub where it was first says which.
	Pages pages;
	UndoneTransactions whole;
	whole.Add(T);
	pages.Add(1, 0xc09, T, 1, Hex(BEFORE));
	std::vector<uint8_t> record = Hex("620104000100128000049a01000001003700");
	const auto tag = Hex("090c0080010000001a0500000000");
	record.insert(record.end(), tag.begin(), tag.end());
	std::vector<uint8_t> home(PAGE_SIZE, 0);
	Put(home, 0, 0x0101, 2);
	Put(home, 22, 0x38, 2);
	Put(home, PAGE_SIZE - 2 - 2 * 0x37, 200, 2);
	home[200] = 0x04;
	Put(home, 201, 427, 4);
	Put(home, 205, 1, 2);
	Put(home, 207, 9, 2);
	const uint64_t key = (uint64_t(1) << 32) | 0x19a;
	pages.pages[key] = home;
	VersionResolver resolver(whole, pages);
	ResolvedRecord out;
	RecordPlace here, elsewhere;
	here.file = elsewhere.file = 1;
	here.page = 427;
	elsewhere.page = 426;
	here.slot = elsewhere.slot = 9;
	auto resolve = [&](const RecordPlace *place) {
		resolver.Resolve(record.data(), record.size(), TaggedForm::FixedVar, "a test record", out, place);
		return out.outcome;
	};
	Check(resolve(&here) == ResolvedRecord::Outcome::Rebuilt,
		  "a moved row deleted where its stub names is there again");
	Check(out.moved && out.home.file == 1 && out.home.page == 0x19a && out.home.slot == 0x37,
		  "its place where it was first");
	Check(resolve(&elsewhere) == ResolvedRecord::Outcome::NoRow, "one that moved on is read where its stub names");
	Check(resolve(nullptr) == ResolvedRecord::Outcome::NotFound, "without its place it is not said to be either");
	const UndoneTransactions none;
	VersionResolver plain(none, pages);
	plain.Resolve(record.data(), record.size(), TaggedForm::FixedVar, "a test record", out, &here);
	Check(out.outcome == ResolvedRecord::Outcome::NoRow, "a committed one is no row");
	Check(ReadRecordBytes(record.data(), record.size(), 0, "a test record").Type() == RECORD_GHOST_DATA,
		  "and every reader takes it for a ghost");
}

//! A page of one record, `record` at `slot`.
std::vector<uint8_t> PageOf(uint16_t slot, const std::vector<uint8_t> &record) {
	std::vector<uint8_t> page(PAGE_SIZE, 0);
	Put(page, 0, 0x0101, 2);
	Put(page, 22, slot + 1u, 2);
	Put(page, PAGE_SIZE - 2 - 2u * slot, 200, 2);
	std::copy(record.begin(), record.end(), page.begin() + 200);
	return page;
}

void LeftCopies() {
	// The row first at 1:10:3 lies at 1:30:5, as its stub says; a copy of it at 1:20:7 is one it has left.
	const std::vector<uint8_t> stub = Hex("041e00000001000500");
	const std::vector<uint8_t> moved =
		Hex("3200080001000000010000010019800004"
			"0a00000001000300");
	const std::vector<uint8_t> cd_stub = Hex("091e00000001000500");
	const uint64_t file = uint64_t(1) << 32;
	RecordPlace home, now, old;
	home.file = now.file = old.file = 1;
	home.page = 10;
	home.slot = 3;
	now.page = 30;
	now.slot = 5;
	old.page = 20;
	old.slot = 7;
	const UndoneTransactions none;
	auto left = [&](Pages &pages, const RecordPlace &place, TaggedForm form = TaggedForm::FixedVar) {
		VersionResolver resolver(none, pages);
		return resolver.Left(home, place, form);
	};
	Pages pages;
	pages.pages[file | 10] = PageOf(3, stub);
	pages.pages[file | 30] = PageOf(5, moved);
	Check(!left(pages, now), "the record its stub names is the row");
	Check(left(pages, old), "one its stub does not name is a copy the row has left");
	std::vector<uint8_t> ghost = moved;
	ghost[1] = 1;
	pages.pages[file | 30] = PageOf(5, ghost);
	Check(left(pages, old), "the place named holding the row deleted, too");
	pages.pages[file | 30] = PageOf(5, Hex(BEFORE));
	Check(!left(pages, old), "the place named holding another row, the copy is read");
	pages.pages[file | 30] = PageOf(4, moved);
	Check(!left(pages, old), "the place named empty, the copy is read");
	pages.pages.erase(file | 30);
	Check(!left(pages, old), "the place named not in the backup, the copy is read");
	pages.pages[file | 10] = PageOf(3, Hex(BEFORE));
	Check(left(pages, old), "the row is back at its first place");
	pages.pages[file | 10] = PageOf(2, stub);
	Check(left(pages, old), "the row is gone from its first place");
	pages.pages.erase(file | 10);
	Check(!left(pages, old), "its first place not in the backup, the copy is read");
	// ROW and PAGE: the stub's header is 0x09.
	pages.pages[file | 10] = PageOf(3, cd_stub);
	Check(!left(pages, now, TaggedForm::Compressed), "a CD stub names its record");
	const std::vector<uint8_t> cd_moved = Hex("1103231681df81616761696e0a00000001000300");
	pages.pages[file | 30] = PageOf(5, cd_moved);
	Check(left(pages, old, TaggedForm::Compressed), "a CD copy its stub does not name is left");
	Check(!left(pages, now, TaggedForm::Compressed), "the one it names is the row");
	pages.pages[file | 30] = PageOf(5, Hex("1001015b"));
	Check(!left(pages, old, TaggedForm::Compressed), "a CD stub naming no such record keeps the copy");
}

void Lobs() {
	// A LOB fragment changed in place, and one deleted: the version, too long for one row of the store, in two.
	Pages pages;
	UndoneTransactions whole;
	whole.Add(T);
	std::vector<uint8_t> before(8000, 'o');
	before[0] = 0x08;
	before[1] = 0;
	Put(before, 2, before.size(), 2);
	const std::vector<uint8_t> head(before.begin(), before.begin() + 5000), tail(before.begin() + 5000, before.end());
	pages.Add(1, 0xc09, T, 1, head, 0xd00);
	pages.Add(1, 0xd00, T, 1, tail);
	// The rest is at the row's slot, 0 here.
	const auto tag = Hex("090c0080010000001a0500000000");
	std::vector<uint8_t> after = before;
	after[0] = 0x48;
	std::fill(after.begin() + 14, after.end(), 'n');
	after.insert(after.end(), tag.begin(), tag.end());
	Check(Resolve(whole, pages, after, TaggedForm::Lob).bytes == before, "a LOB fragment's version kept in two rows");
	std::vector<uint8_t> ghost(1, 0x4e);
	ghost.insert(ghost.end(), tag.begin(), tag.end());
	Check(Resolve(whole, pages, ghost, TaggedForm::Lob).bytes == before, "a deleted fragment is there again");
	pages.pages.erase(pages.pages.find((uint64_t(1) << 32) | 0xd00));
	Check(Resolve(whole, pages, after, TaggedForm::Lob).missing == VersionMissing::Unreadable, "its rest not read");
	Put(after, 2, 9000, 2);
	bool refused = false;
	try {
		Resolve(whole, pages, after, TaggedForm::Lob);
	} catch (FormatError &) {
		refused = true;
	}
	Check(refused, "a fragment longer than its page is refused");
}

LogRecord Log(uint8_t op, uint8_t context, uint64_t transaction, const std::vector<uint8_t> &bytes) {
	LogRecord r;
	r.op = op;
	r.context = context;
	r.transaction = transaction;
	r.bytes = bytes.data();
	r.length = static_cast<uint16_t>(bytes.size());
	r.fixed_length = static_cast<uint16_t>(bytes[2] | (bytes[3] << 8));
	return r;
}

std::vector<uint8_t> List(uint8_t context, const std::vector<std::vector<uint32_t>> &entries) {
	std::vector<uint8_t> b(28 + 80 * entries.size(), 0);
	Put(b, 2, 24, 2);
	b[22] = 0x98;
	b[23] = context;
	Put(b, 24, 1, 2);
	Put(b, 26, 80 * entries.size(), 2);
	for (size_t i = 0; i < entries.size(); i++) {
		Put(b, 28 + 80 * i, entries[i][0], 4);
		if (entries[i].size() == 3) {
			Put(b, 28 + 80 * i + 32, entries[i][1], 4);
			Put(b, 28 + 80 * i + 36, entries[i][2], 4);
		}
	}
	return b;
}

void Lists() {
	AbortedTransactions a;
	const auto none = List(0x16, {});
	a.Take(Log(0x98, 0x16, 0, none));
	Check(a.Undone().Empty() && a.Doubt().empty(), "an empty list names none");
	const auto whole = List(0x16, {{0x510}, {0x77b}});
	a.Take(Log(0x98, 0x16, 0, whole));
	const auto nested = List(0x26, {{0x44c, 3, 5}, {0x4a4, 3, 5}, {0x4a4, 8, 13}});
	a.Take(Log(0x98, 0x26, 0, nested));
	const UndoneTransactions &u = a.Undone();
	Check(u.Undone(0x510, 1) && u.Undone(0x77b, 9) && !u.Undone(0x44c, 1), "the checkpoint's whole transactions");
	Check(u.Undone(0x4a4, 3) && !u.Undone(0x4a4, 6) && u.Undone(0x4a4, 13) && !u.Undone(0x4a4, 14),
		  "a transaction's two rollbacks to savepoints");
	Check(u.Names(0x4a4) && !u.Names(0x4a5), "a page is asked by the transaction");
	UndoneTransactions merged;
	const std::pair<uint32_t, uint32_t> added[] = {{20, 22}, {3, 5}, {8, 13}, {3, 5}, {30, 31}, {4, 21}};
	for (auto &r : added) {
		merged.AddNested(1, r.first, r.second);
	}
	Check(!merged.Undone(1, 2) && merged.Undone(1, 3) && merged.Undone(1, 7) && merged.Undone(1, 22) &&
			  !merged.Undone(1, 23) && merged.Undone(1, 31) && !merged.Undone(1, 32),
		  "ranges in any order, again, and one over others");

	const auto savepoint =
		Hex("00002c003100000080080000350183004c0400000000f40003000000050000003100000080080000340100"
			"0067ab0300");
	AbortedTransactions late;
	late.Take(Log(0xF4, 0, 0x44c, savepoint));
	Check(late.Undone().Undone(0x44c, 4) && !late.Undone().Undone(0x44c, 2), "a savepoint's rollback in the log");
	const auto abort = Hex("0000500032000000605800000100820010050000000082166c678b0127b50000");
	late.Take(Log(0x82, 0x16, 0x510, abort));
	Check(late.Undone().Undone(0x510, 7), "an abort left to the version store");
	late.Take(Log(0x82, 0, 0x44b, abort));
	Check(!late.Undone().Names(0x44b), "one undone on its pages is none");
	Check(late.Forgotten().empty(), "none forgotten yet");
	const auto forget = Hex("0000240000000000000000000000000010050000000085240000000000000000000000002f000000");
	late.Take(Log(0x85, 0x25, 0x510, forget));
	Check(late.Forgotten().empty(), "one about to be undone on its pages is not forgotten");
	late.Take(Log(0x85, 0x24, 0x510, forget));
	late.Take(Log(0x85, 0x24, 0x44c, forget));
	Check(late.Forgotten().size() == 2 && late.Undone().Undone(0x510, 7) && late.Undone().Undone(0x44c, 4),
		  "two the cleaner is done with, still named for a page copied before");
	AbortedTransactions again;
	again.Take(Log(0x85, 0x24, 0x44c, forget));
	again.Take(Log(0xF4, 0, 0x44c, savepoint));
	Check(again.Forgotten().empty() && again.Undone().Undone(0x44c, 4), "undone after it was forgotten: undone");
	UndoneTransactions after = late.Undone();
	after.Add(0x600);
	for (uint64_t t : late.Forgotten()) {
		after.Forget(t);
	}
	Check(!after.Names(0x510) && !after.Names(0x44c) && after.Undone(0x600, 1), "whole and nested ones forgotten");
	AbortedTransactions bare;
	auto cut = List(0x16, {});
	cut.resize(24);
	bare.Take(Log(0x98, 0x16, 0, cut));
	Check(!bare.Doubt().empty(), "a list with no contents is doubted");
	AbortedTransactions past;
	auto beyond = List(0x16, {{1}});
	Put(beyond, 26, 8000, 2);
	past.Take(Log(0x98, 0x16, 0, beyond));
	Check(!past.Doubt().empty(), "a list past its record is doubted, not an error");
	auto odd = List(0x16, {{1}});
	Put(odd, 26, 72, 2);
	late.Take(Log(0x98, 0x16, 0, odd));
	Check(!late.Doubt().empty(), "a list of another layout is doubted");
}

void Holds() {
	Pages pages;
	pages.Add(1, 7, 1, 1, Hex(BEFORE));
	std::vector<uint8_t> page = pages.pages.begin()->second;
	const auto row = Hex(UPDATED);
	std::copy(row.begin(), row.end(), page.begin() + 96);
	UndoneTransactions whole, other;
	whole.Add(T);
	other.Add(T + 1);
	Check(VersionResolver(whole, pages).PageHolds(page.data(), TaggedForm::FixedVar, "a page"), "a page with its tag");
	Check(!VersionResolver(other, pages).PageHolds(page.data(), TaggedForm::FixedVar, "a page"), "a page without");
	Check(pages.reads == 0, "nothing resolved");
}

}  // namespace

int main() {
	Rows();
	Short();
	Compressed();
	Moved();
	GhostForwarded();
	LeftCopies();
	Lobs();
	Lists();
	Holds();
	std::cout << (failures ? "FAILED" : "PASSED") << std::endl;
	return failures ? 1 : 0;
}
