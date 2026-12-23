// Spec 085 PR 2b step 6: the catalog's LOB tree reader over synthetic text pages, handed over by a
// callback: an in-row root over DATA fragments and over an INTERNAL node, and every bound a crafted
// tree must hit by name -- a child claiming more than its parent (refused before it is read), a
// fragment referenced twice, a slot count past the page, a page of another allocation unit, a value
// past the caller's bound, a leaf whose size is not its parent's claim, a pointer of another kind.

#include <algorithm>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "backup/backup_filestream.hpp"
#include "backup/backup_lob.hpp"
#include "backup/columnstore/cs_container.hpp"

using namespace duckdb::mssql::backup;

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

constexpr uint32_t OBJECT = 7;
constexpr uint64_t UNIT = static_cast<uint64_t>(OBJECT) << 16;

void Put(std::vector<uint8_t> &b, size_t at, uint64_t v, size_t bytes) {
	for (size_t i = 0; i < bytes; i++) {
		b[at + i] = static_cast<uint8_t>(v >> (8 * i));
	}
}

void Append(std::string &b, uint64_t v, size_t bytes) {
	for (size_t i = 0; i < bytes; i++) {
		b.push_back(static_cast<char>(v >> (8 * i)));
	}
}

// A text page of `records` (each a fragment record's bytes), from offset 96, slot i the i-th.
std::vector<uint8_t> TextPage(uint32_t number, const std::vector<std::string> &records, uint32_t object = OBJECT) {
	std::vector<uint8_t> p(PAGE_SIZE, 0);
	p[0] = 1;  // header version
	p[1] = 3;  // a text page (TEXT_MIX)
	Put(p, 22, records.size(), 2);
	Put(p, 24, object, 4);
	Put(p, 32, number, 4);
	Put(p, 36, 1, 2);
	size_t at = 96;
	for (size_t i = 0; i < records.size(); i++) {
		std::copy(records[i].begin(), records[i].end(), p.begin() + static_cast<long>(at));
		Put(p, PAGE_SIZE - 2 - 2 * i, at, 2);
		at += records[i].size();
	}
	return p;
}

// A fragment record of type `type` with `body` after its 14-byte header.
std::string Fragment(uint16_t type, const std::string &body) {
	std::string r;
	r.push_back(0x08);
	r.push_back(0x00);
	Append(r, 14 + body.size(), 2);
	Append(r, 0x1234, 8);  // blob id
	Append(r, type, 2);
	return r + body;
}

std::string Data(const std::string &bytes) {
	return Fragment(3, bytes);
}

struct Link {
	uint64_t cumulative;
	uint32_t page;
	uint16_t slot;
};

std::string Internal(const std::vector<Link> &links) {
	std::string body;
	Append(body, links.size(), 2);	// maxlinks
	Append(body, links.size(), 2);	// curlinks
	Append(body, 0, 2);				// level
	for (const auto &l : links) {
		Append(body, l.cumulative, 8);
		Append(body, l.page, 4);
		Append(body, 1, 2);
		Append(body, l.slot, 2);
	}
	return Fragment(2, body);
}

std::string Root(const std::vector<Link> &links, uint8_t kind = 4, uint8_t level = 0) {
	std::string r;
	r.push_back(static_cast<char>(kind));
	r.push_back(0);
	r.push_back(static_cast<char>(level));
	r.append(9, '\0');
	for (const auto &l : links) {
		Append(r, l.cumulative, 4);
		Append(r, l.page, 4);
		Append(r, 1, 2);
		Append(r, l.slot, 2);
	}
	return r;
}

struct Pages {
	std::map<uint32_t, std::vector<uint8_t>> pages;
	size_t fetched = 0;
	LobPageFetch Fetch() {
		return [this](const PagePointer &at, Page &out) {
			fetched++;
			out.bytes = pages.at(at.page);
			out.header = ReadPageHeader(out.bytes.data());
		};
	}
};

std::string SmallRoot(const std::string &bytes) {
	std::string body;
	Append(body, bytes.size(), 2);
	Append(body, 0, 4);
	return Fragment(0, body + bytes);
}

std::string LargeRoot(const std::vector<Link> &links, uint16_t level) {
	std::string body;
	Append(body, 5, 2);	 // maxlinks
	Append(body, links.size(), 2);
	Append(body, level, 2);
	Append(body, 0, 4);
	for (const auto &l : links) {
		Append(body, l.cumulative, 4);
		Append(body, l.page, 4);
		Append(body, 1, 2);
		Append(body, l.slot, 2);
	}
	return Fragment(5, body);
}

std::string InternalAt(const std::vector<Link> &links, uint16_t level) {
	std::string r = Internal(links);
	r[14 + 4] = static_cast<char>(level);
	return r;
}

// The 16-byte pointer to a root record, and a row-overflow pointer.
std::string RootPointer(uint32_t page, uint16_t slot) {
	std::string r;
	Append(r, 0x12340000, 8);
	Append(r, page, 4);
	Append(r, 1, 2);
	Append(r, slot, 2);
	return r;
}

std::string Overflow(uint32_t length, uint32_t page, uint16_t slot) {
	std::string r(1, '\x02');
	r.append(11, '\0');
	Append(r, length, 4);
	Append(r, page, 4);
	Append(r, 1, 2);
	Append(r, slot, 2);
	return r;
}

struct MapSink : LobSink {
	std::string data;
	std::vector<LobNode> nodes;
	void Data(const uint8_t *d, size_t n) override {
		data.append(reinterpret_cast<const char *>(d), n);
	}
	void Node(const LobNode &node) override {
		nodes.push_back(node);
	}
};

constexpr uint64_t OVERFLOW_UNIT = static_cast<uint64_t>(OBJECT + 2) << 16;

LobValue Walk(Pages &p, const std::string &pointer, LobWalk mode, MapSink &sink, uint64_t lob = UNIT,
			  uint64_t overflow = OVERFLOW_UNIT, uint64_t max_bytes = 1 << 20) {
	const OffRowPointer parsed =
		ParseOffRowPointer(reinterpret_cast<const uint8_t *>(pointer.data()), pointer.size(), "the test value");
	LobUnits units;
	units.lob = lob;
	units.row_overflow = overflow;
	return WalkLob(p.Fetch(), parsed, units, mode, max_bytes, "the test value", sink);
}

std::string Read(Pages &p, const std::string &root, uint64_t max_bytes = 1 << 20) {
	return ReadLobValue(p.Fetch(), root, UNIT, "the test value", max_bytes);
}

// Spec 101 E8: a FILESTREAM value's 48-byte pointer, its file in pieces of a backup and of the one under it.
void FileStreamValues() {
	const std::string bytes = "0123456789abcdefghij";
	MemoryAccess file("files", reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
	auto name = [](uint16_t slot) {
		FileStreamName n;
		n.vlf = 0x27;
		n.block = 0x1c8;
		n.slot = slot;
		return n;
	};
	auto piece = [&](uint16_t slot, uint64_t size, uint64_t offset, uint32_t length, uint64_t at) {
		FileStreamPiece f;
		f.name = name(slot);
		f.size = size;
		f.file_offset = offset;
		f.length = length;
		f.data_offset = at;
		return f;
	};
	FileStreams full, diff;
	// 1 in two pieces out of order, 2 empty, 3 with a gap, 4 cut short, 5 in both.
	full.Add(file, {piece(1, 10, 6, 4, 6), piece(1, 10, 0, 6, 0), piece(2, 0, 0, 0, 0), piece(3, 9, 5, 4, 0),
					piece(3, 9, 0, 4, 0), piece(4, 9, 0, 4, 0), piece(5, 3, 0, 3, 0)});
	full.Finish();
	diff.Add(file, {piece(5, 2, 0, 2, 10), piece(6, 3, 0, 3, 12)});
	diff.Finish();
	diff.SetBase(&full);
	auto pointer = [](uint16_t slot) {
		std::string r;
		Append(r, 3, 4);
		r.append(32, '\0');
		Append(r, 0x27, 4);
		Append(r, 0x1c8, 4);
		Append(r, slot, 4);
		return r;
	};
	Pages none;
	auto walk = [&](const std::string &at, const FileStreams *files, LobWalk mode, uint64_t &length,
					uint64_t max = 1 << 20) {
		MapSink sink;
		LobUnits units;
		units.files = files;
		length = WalkLob(none.Fetch(),
						 ParseOffRowPointer(reinterpret_cast<const uint8_t *>(at.data()), at.size(), "the test value"),
						 units, mode, max, "the test value", sink)
					 .length;
		return sink.data;
	};
	uint64_t n = 0;
	Check(name(0x3b).Text() == "00000027-000001c8-003b", "a FILESTREAM file's name");
	Check(walk(pointer(1), &full, LobWalk::Assemble, n) == "0123456789" && n == 10, "a file in two pieces");
	Check(walk(pointer(1), &full, LobWalk::MapOnly, n).empty() && n == 10, "its length alone, nothing read");
	Check(walk(pointer(2), &full, LobWalk::Assemble, n).empty() && n == 0, "an empty file");
	Check(
		walk(pointer(5), &diff, LobWalk::Assemble, n) == "ab" && walk(pointer(6), &diff, LobWalk::Assemble, n) == "cde",
		"a differential's own file, not its full's of the name");
	Check(walk(pointer(1), &diff, LobWalk::Assemble, n) == "0123456789", "a file the differential does not carry");
	auto unread = [&](uint16_t slot, const FileStreams *files, const std::string &want, uint64_t max = 1 << 20) {
		std::string e;
		try {
			walk(pointer(slot), files, LobWalk::Assemble, n, max);
		} catch (UnreadablePageError &x) {
			e = x.what();
		}
		Check(e.find(want) != std::string::npos, "that value alone unread: " + e);
	};
	unread(3, &full, "in one run of pieces (byte 4)");
	unread(4, &full, "carries 4 bytes of its FILESTREAM file 00000027-000001c8-0004, not 9");
	// Of one LSN: two paths are two files, neither read (1; 2 with other sizes; two empty ones, 3, are one value).
	auto other = [&](FileStreamPiece f) {
		f.path_hash = 1;
		return f;
	};
	FileStreams two;
	two.Add(file, {piece(1, 4, 0, 4, 0), other(piece(1, 4, 0, 4, 4)), piece(2, 0, 0, 0, 0), other(piece(2, 4, 0, 4, 4)),
				   piece(3, 0, 0, 0, 0), other(piece(3, 0, 0, 0, 0))});
	two.Finish();
	unread(1, &two, "carries two files named 00000027-000001c8-0001");
	unread(2, &two, "carries two files named 00000027-000001c8-0002");
	Check(walk(pointer(3), &two, LobWalk::Assemble, n).empty() && n == 0, "two empty files of one LSN");
	// One path is one file, its last whole copy: 1 the same again, 2 grown and in pieces, 3 its later copy cut short,
	// 4 once empty, 5 no copy whole, 6 the later copy of another size cut short: not the older bytes in silence.
	FileStreams twice;
	twice.Add(file, {piece(1, 4, 0, 4, 0), piece(1, 4, 0, 4, 4), piece(2, 3, 0, 3, 0), piece(2, 5, 0, 3, 10),
					 piece(2, 5, 3, 2, 13), piece(3, 4, 0, 4, 0), piece(3, 4, 0, 2, 10), piece(4, 0, 0, 0, 0),
					 piece(4, 2, 0, 2, 6), piece(5, 6, 0, 4, 0), piece(5, 6, 0, 4, 10), piece(6, 4, 0, 4, 0),
					 piece(6, 8, 0, 4, 0)});
	twice.Finish();
	auto read = [&](const FileStreams &files, uint16_t slot) {
		return walk(pointer(slot), &files, LobWalk::Assemble, n);
	};
	Check(read(twice, 1) == "4567" && n == 4, "a file carried twice, its last copy");
	Check(read(twice, 2) == "abcde" && n == 5, "a file carried again after it grew");
	Check(read(twice, 3) == "0123", "a file whose later copy is cut short");
	Check(read(twice, 4) == "67", "a file carried empty, then with its bytes");
	unread(5, &twice, "in one run of pieces (byte 4)");
	unread(6, &twice, "in one run of pieces (byte 4)");
	// Striped, the pieces added stripe by stripe: 1 one copy over both, 2 two copies, one of them whole in a stripe, 3
	// two copies over both, 4 of two sizes.
	const std::string more = "0123456789abcdefghij";
	MemoryAccess stripe("stripe", reinterpret_cast<const uint8_t *>(more.data()), more.size());
	FileStreams striped;
	striped.Add(file, {piece(1, 8, 4, 4, 4), piece(2, 8, 4, 4, 14), piece(2, 8, 0, 8, 0), piece(3, 8, 0, 4, 0),
					   piece(3, 8, 0, 4, 0), piece(4, 8, 0, 8, 0)});
	striped.Add(stripe, {piece(1, 8, 0, 4, 0), piece(2, 8, 0, 4, 10), piece(3, 8, 4, 4, 4), piece(3, 8, 4, 4, 4),
						 piece(4, 4, 0, 4, 0)});
	striped.Finish();
	Check(read(striped, 1) == "01234567", "a file over two stripes");
	Check(read(striped, 2) == "01234567", "a copy whole in one stripe, none of the other's pieces");
	Check(read(striped, 3) == "01234567", "a file carried twice over two stripes");
	unread(4, &striped, "in one run of pieces (byte 8)");
	unread(7, &diff, "does not carry its FILESTREAM file 00000027-000001c8-0007");
	unread(1, nullptr, "is not read here");
	unread(1, &full, "more than the 9 a value holds", 9);
	const std::string shorter = pointer(1).substr(0, 47);
	Check(!ErrorOf([&]() { walk(shorter, &full, LobWalk::Assemble, n); }).empty(), "a pointer of 47 bytes refused");
}

}  // namespace

int main() {
	std::cout << "LOB trees (spec 085 PR 2b step 6)" << std::endl;
	Pages p;
	FileStreamValues();
	p.pages[100] = TextPage(100, {Data("hello"), Data("abc")});
	p.pages[101] = TextPage(101, {Internal({{5, 100, 0}, {8, 100, 1}})});

	Check(Read(p, Root({{5, 100, 0}, {8, 100, 1}})) == "helloabc", "a root over two DATA fragments");
	Check(Read(p, Root({{8, 101, 0}}, 4, 1)) == "helloabc", "a root over an INTERNAL node over two DATA fragments");

	auto refused = [&](const std::string &root, const std::string &want, const std::string &what,
					   uint64_t max = 1 << 20) {
		const std::string e = ErrorOf([&]() { Read(p, root, max); });
		Check(e.find(want) != std::string::npos, what + ": " + e);
	};
	// A child claiming more than its parent, refused before it is fetched.
	p.pages[102] = TextPage(102, {Internal({{5, 100, 0}, {100000, 100, 1}})});
	p.fetched = 0;
	refused(Root({{8, 102, 0}}, 4, 1), "where its parent claims 8", "a child claiming more than its parent");
	Check(p.fetched == 2, "... is refused before it is read (2 pages fetched: the node and its first child)");
	refused(Root({{5, 100, 0}, {10, 100, 0}}), "referenced twice", "a fragment referenced twice");
	p.pages[103] = TextPage(103, {Data("x")});
	Put(p.pages[103], 22, 0xFFFF, 2);
	refused(Root({{1, 103, 5000}}), "more than it holds", "a slot count past the page");
	p.pages[104] = TextPage(104, {Data("hello")}, OBJECT + 1);
	refused(Root({{5, 104, 0}}), "not the value's unit", "a page of another allocation unit");
	refused(Root({{5, 100, 0}, {8, 100, 1}}), "more than the 4", "a value past the caller's bound", 4);
	Check(Read(p, Root({{5, 100, 0}, {7, 100, 1}})) == "helloab",
		  "the last DATA fragment holding more than its link claims: its first claimed bytes (a truncating .WRITE)");
	refused(Root({{3, 100, 0}, {6, 100, 1}}), "holds 5 bytes where its parent claims 3",
			"... but not a fragment before the last");
	refused(Root({{6, 100, 0}}), "holds 5 bytes where its parent claims 6",
			"a leaf whose size is not its parent's claim");
	refused(Root({{5, 100, 0}}, 2), "kind 2", "a row-overflow pointer, to the catalog reader");
	// Kind 5 is the sparse vector (spec 086 E24), not an in-row root: refused by name (review of #626).
	refused(Root({{5, 100, 0}}, 5), "kind 5", "a kind-5 value, the sparse vector's tag, is no in-row root");
	refused(Root({{5, 100, 0}, {5, 100, 1}}), "do not ascend", "root links whose sizes do not ascend");
	refused(Root({{5, 100, 2}}), "past the page's 2", "a slot past the page's slots");

	std::cout << "Off-row forms and the walk (spec 085 PR 3, E21)" << std::endl;
	auto form_of = [](const std::string &b) {
		return ParseOffRowPointer(reinterpret_cast<const uint8_t *>(b.data()), b.size(), "v").form;
	};
	for (char first : {'\x00', '\x02', '\x04', '\x05'}) {
		std::string pointer = RootPointer(100, 0);
		pointer[0] = first;
		Check(form_of(pointer) == OffRowForm::RootPointer,
			  "16 bytes: a root pointer, whatever its first byte (" + std::to_string(int(first)) + ")");
	}
	Check(form_of(Overflow(5, 100, 0)) == OffRowForm::RowOverflow, "24 bytes of kind 2: row-overflow");
	Check(form_of(Root({{5, 100, 0}})) == OffRowForm::InRowRoot, "12 + 12n bytes of kind 4: an in-row root");
	const std::string odd(20, '\x07');
	Check(ErrorOf([&]() { form_of(odd); }).find("none of the forms") != std::string::npos,
		  "any other shape is refused by name");

	p.pages[200] = TextPage(200, {SmallRoot("tiny"), LargeRoot({{5, 100, 0}, {8, 100, 1}}, 0),
								  Fragment(8, std::string(10, '\0')), Data("x"), LargeRoot({{8, 101, 0}}, 1)});
	{
		MapSink s;
		const LobValue v = Walk(p, RootPointer(200, 0), LobWalk::Assemble, s);
		Check(s.data == "tiny" && v.length == 4 && !v.is_null, "a root pointer to a SMALL_ROOT");
	}
	{
		MapSink s;
		const LobValue v = Walk(p, RootPointer(200, 1), LobWalk::Assemble, s);
		Check(s.data == "helloabc" && v.length == 8, "a root pointer to a LARGE_ROOT over two DATA fragments");
	}
	{
		MapSink s;
		const LobValue v = Walk(p, RootPointer(200, 2), LobWalk::Assemble, s);
		Check(v.is_null && v.length == 0 && s.data.empty(), "a NULL root is a NULL value");
	}
	{
		MapSink s;
		const LobValue v = Walk(p, RootPointer(200, 4), LobWalk::Assemble, s);
		Check(s.data == "helloabc" && v.length == 8, "a LARGE_ROOT of level 1 over an INTERNAL node");
	}
	p.pages[300] = TextPage(300, {Data("hello")}, OBJECT + 2);
	{
		MapSink s;
		const LobValue v = Walk(p, Overflow(5, 300, 0), LobWalk::Assemble, s);
		Check(s.data == "hello" && v.length == 5, "row-overflow: one DATA fragment on the overflow unit");
	}
	auto walk_refused = [&](const std::string &pointer, const std::string &want, const std::string &what,
							uint64_t lob = UNIT) {
		MapSink s;
		const std::string e = ErrorOf([&]() { Walk(p, pointer, LobWalk::Assemble, s, lob); });
		Check(e.find(want) != std::string::npos, what + ": " + e);
	};
	walk_refused(Overflow(5, 100, 0), "not the value's unit", "row-overflow naming the LOB unit");
	walk_refused(RootPointer(300, 0), "not the value's unit", "a root pointer naming the overflow unit");
	walk_refused(RootPointer(200, 3), "is a root record of fragment type 3", "a root pointer to a DATA fragment");
	walk_refused(Root({{8, 101, 0}}), "where its parent's level 0 names data",
				 "an in-row root of level 0 over an INTERNAL node");
	p.pages[201] = TextPage(201, {InternalAt({{8, 101, 0}}, 1)});
	Check(Read(p, Root({{8, 201, 0}}, 4, 2)) == "helloabc", "a root of level 2 over INTERNAL nodes of levels 1 and 0");
	walk_refused(Root({{8, 101, 0}}, 4, 2), "is at level 0 where its parent names level 1",
				 "an INTERNAL node at another level than its parent names");
	p.pages[202] = TextPage(202, {Fragment(8, std::string(10, '\0'))});
	walk_refused(Root({{1, 202, 0}}), "fragment type 8", "a NULL fragment below a root");
	walk_refused(Root({{5, 100, 0}}), "has no LOB_DATA unit", "a rowset without a LOB unit", 0);
	walk_refused(Overflow(6, 300, 0), "holds 5 bytes where its parent claims 6",
				 "a row-overflow fragment of another length than the pointer's");
	p.pages[203] = TextPage(203, {LargeRoot({{5, 100, 0}, {9, 100, 1}}, 0)});
	walk_refused(RootPointer(203, 0), "holds 3 bytes where its parent claims 4", "a LARGE_ROOT whose links over-claim");
	std::string short_small = SmallRoot("tiny");
	short_small[14] = 100;	// a size past the record
	p.pages[204] = TextPage(204, {short_small});
	{
		MapSink s;
		const std::string e = ErrorOf([&]() { Walk(p, RootPointer(204, 0), LobWalk::Assemble, s); });
		Check(!e.empty(), "... refused: " + e);
	}

	std::cout << "The bound, before anything past it is read" << std::endl;
	auto bounded = [&](const std::string &pointer, uint64_t max, size_t fetches, const std::string &what) {
		MapSink s;
		p.fetched = 0;
		const std::string e = ErrorOf([&]() { Walk(p, pointer, LobWalk::Assemble, s, UNIT, OVERFLOW_UNIT, max); });
		Check(e.find("more than the " + std::to_string(max)) != std::string::npos && p.fetched == fetches,
			  what + " (" + std::to_string(p.fetched) + " page(s) read): " + e);
	};
	bounded(RootPointer(200, 0), 3, 1, "a SMALL_ROOT of 4 bytes past a bound of 3");
	bounded(RootPointer(200, 1), 7, 1, "a LARGE_ROOT of 8 bytes past a bound of 7, its children unread");
	bounded(Overflow(5, 300, 0), 4, 0, "row-overflow of 5 bytes past a bound of 4, nothing read");
	bounded(Root({{5, 100, 0}, {8, 100, 1}}), 7, 0, "an in-row root of 8 bytes past a bound of 7, nothing read");

	std::cout << "Map-only walks read no leaf" << std::endl;
	{
		MapSink s;
		p.fetched = 0;
		const LobValue v = Walk(p, Root({{5, 100, 0}, {8, 100, 1}}), LobWalk::MapOnly, s);
		Check(p.fetched == 0 && v.length == 8 && s.data.empty(), "an in-row root of level 0: no page read");
		Check(s.nodes.size() == 2 && s.nodes[0].offset == 0 && s.nodes[0].length == 5 && s.nodes[1].offset == 5 &&
				  s.nodes[1].length == 3 && s.nodes[1].page.page == 100 && s.nodes[1].slot == 1 &&
				  s.nodes[1].fragment_type == 3 && s.nodes[1].depth == 1,
			  "... its leaves listed with their places and ranges");
	}
	{
		MapSink s;
		p.fetched = 0;
		Walk(p, RootPointer(200, 1), LobWalk::MapOnly, s);
		Check(p.fetched == 1 && s.nodes.size() == 3 && s.nodes[0].depth == 0 && s.nodes[0].fragment_type == 5 &&
				  s.nodes[0].length == 8,
			  "a root pointer: its root record read, its leaves not");
	}
	{
		MapSink s;
		p.fetched = 0;
		Walk(p, RootPointer(200, 4), LobWalk::MapOnly, s);
		Check(p.fetched == 2 && s.nodes.size() == 4, "a level-1 root: the root and the INTERNAL node read");
	}
	{
		MapSink s;
		p.fetched = 0;
		Walk(p, Overflow(5, 300, 0), LobWalk::MapOnly, s);
		Check(p.fetched == 0 && s.nodes.size() == 1 && s.nodes[0].length == 5, "row-overflow: no page read");
	}
	{
		MapSink s;
		const std::string e = ErrorOf([&]() { Walk(p, Root({{5, 100, 0}, {10, 100, 0}}), LobWalk::MapOnly, s); });
		Check(e.find("referenced twice") != std::string::npos, "a leaf listed twice is refused unread: " + e);
	}
	{
		// More fragments than the linear lookup holds: the set takes over, and a repeat is still found.
		std::vector<Link> links;
		for (uint16_t i = 0; i < 40; i++) {
			links.push_back({uint64_t(i + 1), 400, i});
		}
		links.push_back({41, 400, 3});
		std::vector<std::string> ones(40, Data("z"));
		p.pages[400] = TextPage(400, ones);
		p.pages[401] = TextPage(401, {InternalAt(links, 0)});
		MapSink s;
		const std::string e = ErrorOf([&]() { Walk(p, Root({{41, 401, 0}}, 4, 1), LobWalk::MapOnly, s); });
		Check(e.find("referenced twice") != std::string::npos, "... past 32 fragments too: " + e);
		links.pop_back();
		p.pages[402] = TextPage(402, {InternalAt(links, 0)});
		MapSink t;
		const LobValue v = Walk(p, Root({{40, 402, 0}}, 4, 1), LobWalk::Assemble, t);
		Check(v.length == 40 && t.data == std::string(40, 'z'), "40 distinct fragments assemble");
	}

	{
		// LobFragmentRecord (the LOB tail): a node's record as stored, or none where the slot holds no
		// fragment of the unit -- what two states' versions of a node are compared by.
		Pages q;
		const std::string first = Data("hello"), second = SmallRoot("abc");
		q.pages[500] = TextPage(500, {first, second});
		auto data_page = TextPage(501, {Data("x")});
		data_page[1] = 1;  // a data page, not a text page
		q.pages[501] = data_page;
		auto freed = TextPage(502, {Data("y"), Data("z")});
		Put(freed, PAGE_SIZE - 4, 0, 2);  // slot 1 freed
		q.pages[502] = freed;
		auto torn = TextPage(503, {Data("w")});
		Put(torn, 98, 9000, 2);	 // a length past the slot array
		q.pages[503] = torn;
		auto record = [&](uint32_t page, uint16_t slot, uint64_t unit = UNIT) {
			Page out;
			PagePointer at;
			at.file = 1;
			at.page = page;
			q.Fetch()(at, out);
			return LobFragmentRecord(out, slot, unit);
		};
		Check(record(500, 0) == first && record(500, 1) == second, "each slot's record, by its own length");
		Check(record(500, 2).empty(), "a slot past the page's: none");
		Check(record(500, 0, OVERFLOW_UNIT).empty(), "another unit's page: none");
		Check(record(501, 0).empty(), "a page that is no text page: none");
		Check(record(502, 0) == Data("y") && record(502, 1).empty(), "a freed slot: none");
		Check(record(503, 0).empty(), "a length past the slot array: none");
	}

	std::cout << "A value's leaves read ahead of its walk (spec 097 task 10, 1)" << std::endl;
	{
		// An in-row root of level 1 over two INTERNAL nodes, two leaves each, every leaf on a page of its own.
		Pages q;
		q.pages[600] = TextPage(600, {Data("aaaa")});
		q.pages[601] = TextPage(601, {Data("bbbb")});
		q.pages[602] = TextPage(602, {Data("cccc")});
		q.pages[603] = TextPage(603, {Data("dddd")});
		q.pages[610] = TextPage(610, {InternalAt({{4, 600, 0}, {8, 601, 0}}, 0)});
		q.pages[611] = TextPage(611, {InternalAt({{4, 602, 0}, {8, 603, 0}}, 0)});
		const std::string root = Root({{8, 610, 0}, {16, 611, 0}}, 4, 1);
		const OffRowPointer pointer =
			ParseOffRowPointer(reinterpret_cast<const uint8_t *>(root.data()), root.size(), "the test value");
		LobUnits units;
		units.lob = UNIT;
		// What the walk fetches and what is read ahead, in the order it happens.
		std::vector<std::string> events;
		LobPageFetch logged = [&](const PagePointer &at, Page &out) {
			events.push_back("F" + std::to_string(at.page));
			q.Fetch()(at, out);
		};
		LobLeavesAhead ahead;
		ahead.read = [&](const std::vector<PagePointer> &pages) {
			std::string e = "R";
			for (const auto &page : pages) {
				e += std::to_string(page.page) + ",";
			}
			events.push_back(e);
		};
		ahead.min_bytes = 16;
		ahead.window_pages = 2;
		auto walk = [&](const LobPageFetch &fetch) {
			MapSink s;
			WalkLob(fetch, pointer, units, LobWalk::Assemble, 1 << 20, "the test value", s);
			return s.data;
		};
		const std::string value = walk(LeavesReadAhead(logged, pointer, 16, units, 1 << 20, "the test value", ahead));
		auto joined = [&]() {
			std::string all;
			for (const auto &e : events) {
				all += e + " ";
			}
			return all;
		};
		Check(value == "aaaabbbbccccdddd", "the value read ahead is the value");
		Check(joined() == "R610,611, F610 F611 F610 R600,601, F600 F601 F611 R602,603, F602 F603 ",
			  "a level's nodes read ahead before the map reads the first, each window of leaves before the walk "
			  "reaches its first leaf (" +
				  joined() + ")");
		events.clear();
		const std::string under = walk(LeavesReadAhead(logged, pointer, 15, units, 1 << 20, "the test value", ahead));
		Check(under == "aaaabbbbccccdddd" && joined().find('R') == std::string::npos,
			  "a value under min_bytes: nothing read ahead, no map (" + joined() + ")");
		events.clear();
		LobLeavesAhead none = ahead;
		none.read = nullptr;
		walk(LeavesReadAhead(logged, pointer, 16, units, 1 << 20, "the test value", none));
		Check(joined() == "F610 F600 F601 F611 F602 F603 ", "no read given: the walk as before (" + joined() + ")");
		// A tree the map refuses: the walk itself meets the error and says it, in its own words.
		q.pages[612] = TextPage(612, {InternalAt({{4, 600, 0}, {100000, 601, 0}}, 0)});
		const std::string bad = Root({{8, 612, 0}, {16, 611, 0}}, 4, 1);
		const OffRowPointer bad_pointer =
			ParseOffRowPointer(reinterpret_cast<const uint8_t *>(bad.data()), bad.size(), "the test value");
		LobPageFetch fetch;
		bool mapped = true;
		try {
			fetch = LeavesReadAhead(logged, bad_pointer, 16, units, 1 << 20, "the test value", ahead);
		} catch (...) {
			mapped = false;
		}
		std::string error;
		try {
			MapSink s;
			WalkLob(fetch, bad_pointer, units, LobWalk::Assemble, 1 << 20, "the test value", s);
		} catch (std::exception &e) {
			error = e.what();
		}
		Check(mapped && error.find("where its parent claims 8") != std::string::npos,
			  "a tree the map refuses: nothing thrown by it, the walk's own error (" + error + ")");
		// An internal node on the page of the leaf after it (a text-mix page holds both): the window is read as the
		// walk reaches that leaf, not at its parent's read of the same page (the review of #744: a leaf matched by its
		// page alone).
		q.pages[640] = TextPage(640, {InternalAt({{4, 600, 0}, {8, 601, 0}}, 0)});
		q.pages[650] = TextPage(650, {Data("cccc"), InternalAt({{4, 650, 0}, {8, 603, 0}}, 0)});
		const std::string shared = Root({{8, 640, 0}, {16, 650, 1}}, 4, 1);
		const OffRowPointer shared_pointer =
			ParseOffRowPointer(reinterpret_cast<const uint8_t *>(shared.data()), shared.size(), "the test value");
		events.clear();
		MapSink s;
		WalkLob(LeavesReadAhead(logged, shared_pointer, 16, units, 1 << 20, "the test value", ahead), shared_pointer,
				units, LobWalk::Assemble, 1 << 20, "the test value", s);
		Check(s.data == "aaaabbbbccccdddd" &&
				  joined() == "R640,650, F640 F650 F640 R600,601, F600 F601 F650 R650,603, F650 F603 ",
			  "a leaf on its parent's page: its window read as the walk reaches it (" + joined() + ")");
	}

	std::cout << "A columnstore blob read a leaf at a time, its leaves read ahead (spec 088 task 7)" << std::endl;
	{
		// A root of level 1 over two INTERNAL nodes, three leaves each, every leaf on a page of its own: StoredBlob
		// maps the leaves at the open, reads a window of them ahead at Prefetch and as the reads reach the next, each
		// leaf through the fetch Use() last gave.
		Pages q;
		const std::vector<std::string> bytes = {"aaaa", "bbbb", "cccc", "dddd", "eeee", "ffff"};
		for (uint32_t i = 0; i < 6; i++) {
			q.pages[600 + i] = TextPage(600 + i, {Data(bytes[i])});
		}
		q.pages[610] = TextPage(610, {InternalAt({{4, 600, 0}, {8, 601, 0}, {12, 602, 0}}, 0)});
		q.pages[611] = TextPage(611, {InternalAt({{4, 603, 0}, {8, 604, 0}, {12, 605, 0}}, 0)});
		q.pages[700] = TextPage(700, {LargeRoot({{12, 610, 0}, {24, 611, 0}}, 1)});
		std::vector<std::string> events;
		auto fetch_as = [&](const std::string &tag) {
			return columnstore::BlobPageFetch([&, tag](const PagePointer &at, Page &out, const std::string &name) {
				(void)name;
				events.push_back(tag + std::to_string(at.page));
				q.Fetch()(at, out);
			});
		};
		LobLeavesAhead ahead;
		ahead.read = [&](const std::vector<PagePointer> &pages) {
			std::string e = "R";
			for (const auto &page : pages) {
				e += std::to_string(page.page) + ",";
			}
			events.push_back(e);
		};
		ahead.window_pages = 2;
		auto joined = [&]() {
			std::string all;
			for (const auto &e : events) {
				all += e + " ";
			}
			events.clear();
			return all;
		};
		std::string value(24, '\0'), error;
		std::string opened, prefetched, first, rest;
		error = ErrorOf([&]() {
			auto blob = columnstore::OpenStoredBlob(fetch_as("F"), UNIT, RootPointer(700, 0), 24, "the blob", &ahead);
			opened = joined();
			blob->Prefetch();
			prefetched = joined();
			blob->Read(0, 6, reinterpret_cast<uint8_t *>(&value[0]));
			first = joined();
			blob->Use(fetch_as("G"));  // the next task's fetch
			blob->Read(6, 18, reinterpret_cast<uint8_t *>(&value[6]));
			rest = joined();
		});
		Check(error.empty() && value == "aaaabbbbccccddddeeeeffff",
			  "the blob's bytes, read across its leaves " + error);
		Check(opened == "F700 R610,611, F610 F611 ",
			  "the open maps the leaves from the root and its nodes, the nodes read ahead (" + opened + ")");
		Check(prefetched == "R600,601, ", "Prefetch reads the first window ahead (" + prefetched + ")");
		Check(first == "F600 F601 ", "the first read fetches its two leaves, already read ahead (" + first + ")");
		Check(
			rest == "R602,603, G602 G603 R604,605, G604 G605 ",
			"after Use, the leaves through the new fetch, each window read ahead as the reads reach it (" + rest + ")");
		// No read given: the leaves fetched one by one, nothing read ahead.
		LobLeavesAhead none = ahead;
		none.read = nullptr;
		error = ErrorOf([&]() {
			auto blob = columnstore::OpenStoredBlob(fetch_as("F"), UNIT, RootPointer(700, 0), 24, "the blob", &none);
			blob->Prefetch();
			blob->Read(0, 24, reinterpret_cast<uint8_t *>(&value[0]));
		});
		const std::string plain = joined();
		Check(error.empty() && plain == "F700 F610 F611 F600 F601 F602 F603 F604 F605 ",
			  "no read given: the leaves fetched as read (" + plain + ")");
		// A size other than the tree's: refused at the open.
		error = ErrorOf(
			[&]() { columnstore::OpenStoredBlob(fetch_as("F"), UNIT, RootPointer(700, 0), 25, "the blob", &ahead); });
		joined();
		Check(error.find("its on_disk_size 25") != std::string::npos,
			  "a size other than its leaves': refused " + error);
	}

	std::cout << "A page's values read ahead together (spec 097 task 10, 1, step 2)" << std::endl;
	{
		Pages q;
		q.pages[600] = TextPage(600, {Data("aaaa")});
		q.pages[601] = TextPage(601, {Data("bbbb")});
		q.pages[602] = TextPage(602, {Data("cccc")});
		q.pages[603] = TextPage(603, {Data("dddd")});
		q.pages[610] = TextPage(610, {InternalAt({{4, 600, 0}, {8, 601, 0}}, 0)});
		q.pages[611] = TextPage(611, {InternalAt({{4, 602, 0}, {8, 603, 0}}, 0)});
		q.pages[612] = TextPage(612, {InternalAt({{4, 600, 0}, {100000, 601, 0}}, 0)});
		q.pages[620] = TextPage(620, {Data("eeee")});
		q.pages[621] = TextPage(621, {Data("ffff")});
		q.pages[630] = TextPage(630, {InternalAt({{4, 620, 0}, {8, 621, 0}}, 0)});
		const std::string a = Root({{8, 610, 0}, {16, 611, 0}}, 4, 1);	// 16 bytes over two INTERNAL nodes
		const std::string b = Root({{8, 630, 0}}, 4, 1);				// 8 bytes over an INTERNAL node, two leaves
		const std::string bad = Root({{8, 612, 0}, {16, 611, 0}}, 4, 1);
		LobUnits units;
		units.lob = UNIT;
		std::vector<std::string> reads;
		LobLeavesAhead ahead;
		ahead.read = [&](const std::vector<PagePointer> &pages) {
			std::string e;
			for (const auto &page : pages) {
				e += std::to_string(page.page) + ",";
			}
			reads.push_back(e);
		};
		ahead.min_bytes = 8;
		ahead.window_pages = 10;
		std::vector<uint32_t> fetched;	// the pages the maps read
		LobPageFetch logged = [&](const PagePointer &at, Page &out) {
			fetched.push_back(at.page);
			q.Fetch()(at, out);
		};
		auto run = [&](const std::vector<std::string> &values) {
			reads.clear();
			fetched.clear();
			bool thrown = false;
			try {
				ReadValuesLeavesAhead(values, logged, units, 1 << 20, ahead);
			} catch (...) {
				thrown = true;
			}
			std::string all = thrown ? "thrown " : "";
			for (const auto &r : reads) {
				all += r + " ";
			}
			return all;
		};
		Check(run({a, b}) == "610,611, 600,601,602,603,620,621, ",
			  "two values: each mapped (a level's nodes read ahead), then their leaves together, in order (" +
				  run({a, b}) + ")");
		ahead.window_pages = 3;
		Check(run({a, b}) == "610,611, 600,601,602, ",
			  "one window: the leaves past it left to their walks (" + run({a, b}) + ")");
		ahead.window_pages = 10;
		ahead.min_bytes = 9;
		const std::string under = run({a, b, a});
		Check(under == "610,611, 610,611, 600,601,602,603,600,601,602,603, " &&
				  std::find(fetched.begin(), fetched.end(), 630u) == fetched.end(),
			  "a value under min_bytes, its length known from its pointer: not mapped, its node not read (" + under +
				  ")");
		Check(run({a, b}).empty() && fetched.empty(),
			  "one value left of min_bytes or more: nothing, not even its map (its walk reads its own ahead)");
		Check(run({b, b}).empty() && fetched.empty(), "every value under min_bytes: nothing mapped, nothing read");
		ahead.min_bytes = 8;
		Check(run({bad, b}) == "612,611, 620,621, ",
			  "a value whose map fails: left to its walk, nothing thrown (" + run({bad, b}) + ")");
		Check(run({a}).empty() && fetched.empty(), "one value: nothing (its walk reads its own ahead)");
		// The maps go no further than the window takes (the review of #744: a page's every value mapped whole, its
		// list held): a value's map stops at a window's leaves, and a run at a window of its values'.
		ahead.window_pages = 2;
		Check(run({a, b}) == "610,611, 600,601, " && std::find(fetched.begin(), fetched.end(), 611u) == fetched.end(),
			  "a value's map stops at the window's leaves: its second node not read (" + run({a, b}) + ")");
		const std::vector<std::string> many(32, a);	 // 16 runs of two values
		std::string sixteen;
		for (int i = 0; i < 16; i++) {
			sixteen += "610,611, ";	 // each run's first value: its level read ahead
		}
		const std::string all = run(many);
		Check(all == sixteen + "600,601, " && std::count(fetched.begin(), fetched.end(), 610u) == 16,
			  "a run stops at a window's leaves of its own: each run's second value not mapped (" + all + ")");
		// Values behind 16-byte root pointers (text, ntext, image; a MAX type stored out of row): never candidates,
		// their length their root's -- each root would be read for a page of mostly small values (the review of #744,
		// measured); a large one's walk reads its own ahead.
		q.pages[660] = TextPage(660, {LargeRoot({{4, 600, 0}, {8, 601, 0}}, 0)});
		q.pages[661] = TextPage(661, {LargeRoot({{4, 602, 0}, {8, 603, 0}}, 0)});
		ahead.window_pages = 10;
		const std::string roots = run({RootPointer(660, 0), RootPointer(661, 0)});
		Check(roots.empty() && fetched.empty(), "root pointers: no root read, nothing read ahead (" + roots + ")");
		const std::string mixed = run({RootPointer(660, 0), a, b});
		Check(mixed == "610,611, 600,601,602,603,620,621, " &&
				  std::find(fetched.begin(), fetched.end(), 660u) == fetched.end(),
			  "beside root pointers, the others mapped as before (" + mixed + ")");
	}

	std::cout << (failures ? "FAILED" : "PASSED") << " (" << failures << " failure(s))" << std::endl;
	return failures ? 1 : 0;
}
