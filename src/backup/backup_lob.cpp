#include "backup/backup_lob.hpp"

#include "backup/backup_filestream.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_record.hpp"
#include "backup/backup_versions.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <tuple>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr size_t ROOT_HEADER = 12;
constexpr size_t ROOT_LINK = 12;
constexpr size_t ROW_OVERFLOW_SIZE = 24;
constexpr size_t ROOT_POINTER_SIZE = 16;
constexpr size_t FILE_POINTER_SIZE = 48;
constexpr size_t FILE_POINTER_NAME_AT = 36;
constexpr uint16_t FRAGMENT_SMALL_ROOT = 0;
constexpr uint16_t FRAGMENT_INTERNAL = 2;
constexpr uint16_t FRAGMENT_DATA = 3;
constexpr uint16_t FRAGMENT_LARGE_ROOT = 5;
constexpr uint16_t FRAGMENT_NULL = 8;
constexpr size_t MAX_DEPTH = 16;
// A child never claims more than its parent and every node holds at least one byte, so the value's
// bound bounds the bytes and the nodes; this bounds the page reads of a tree of one-byte fragments.
constexpr size_t MAX_NODES = 1u << 20;
// Fragments looked up linearly before a set is built (Reader::FirstVisit).
constexpr size_t SEEN_LINEAR = 32;

//! What a node's parent says it is: a root record (behind a 16-byte root pointer), a DATA fragment
//! (a level-0 parent, row-overflow), or an INTERNAL node one level below its parent's.
struct Expect {
	enum Kind : uint8_t { Root, Leaf, Inner } kind;
	uint16_t level;
	//! A DATA fragment named by its parent's last link: it may hold more than the link claims (a
	//! truncating .WRITE leaves the last leaf's tail stale, lob.sql on 2022), its first claimed bytes the
	//! value's. Never for row-overflow: its pointer's length is exact.
	bool last;
};

struct Reader {
	Reader(const LobPageFetch &fetch_p, LobWalk mode_p, const std::string &what_p, LobSink &sink_p)
		: fetch(fetch_p), mode(mode_p), what(what_p), sink(sink_p) {}

	const LobPageFetch &fetch;
	mutable PageVersions versions;
	mutable ResolvedRecord resolved;
	LobWalk mode;
	const std::string &what;
	LobSink &sink;
	uint64_t unit = 0;
	size_t nodes = 0;
	bool is_null = false;
	// A tree references each fragment once. Most values are a handful of fragments, so the first ones are
	// looked up in a vector and a set is built only past it: no allocation per row for a row-overflow
	// value or a small root (review of PR 3 S1).
	typedef std::tuple<uint16_t, uint32_t, uint16_t> FragmentId;
	std::vector<FragmentId> seen_few;
	std::set<FragmentId> seen_many;

	//! A node's page buffer, by depth: a node's body is read while its children are (one level down), and
	//! the buffers stay with the thread, so a walk allocates and clears no page.
	static Page &PageAt(size_t depth) {
		static thread_local std::vector<std::unique_ptr<Page>> pages;
		while (pages.size() <= depth) {
			pages.push_back(std::unique_ptr<Page>(new Page()));
		}
		return *pages[depth];
	}

	bool FirstVisit(const PagePointer &at, uint16_t slot) {
		const FragmentId id = std::make_tuple(at.file, at.page, slot);
		if (seen_many.empty()) {
			for (const auto &f : seen_few) {
				if (f == id) {
					return false;
				}
			}
			if (seen_few.size() < SEEN_LINEAR) {
				seen_few.push_back(id);
				return true;
			}
			seen_many.insert(seen_few.begin(), seen_few.end());
		}
		return seen_many.insert(id).second;
	}

	[[noreturn]] void Fail(const PagePointer &at, uint16_t slot, const std::string &why) const {
		throw FormatError("backup: the LOB fragment at " + at.ToString() + " slot " + std::to_string(slot) + " of " +
						  what + " " + why);
	}

	void Count(const PagePointer &at, uint16_t slot, size_t depth) {
		if (depth > MAX_DEPTH) {
			Fail(at, slot, "lies deeper than " + std::to_string(MAX_DEPTH) + " levels");
		}
		if (++nodes > MAX_NODES) {
			Fail(at, slot, "is one of more than " + std::to_string(MAX_NODES) + " fragments");
		}
		if (!FirstVisit(at, slot)) {
			Fail(at, slot, "is referenced twice");
		}
	}

	//! The fragment record at (at, slot), checked: a text page of the form's unit, a slot in use, a
	//! record of type 4 whose length fits it. Its bytes are `page`'s, which must outlive the result.
	ByteReader Fragment(const PagePointer &at, uint16_t slot, Page &page) const {
		fetch(at, page);
		if (page.bytes.size() != PAGE_SIZE) {
			Fail(at, slot, "is on a page of " + std::to_string(page.bytes.size()) + " bytes");
		}
		if (page.header.type != static_cast<uint8_t>(PageType::TextMix) &&
			page.header.type != static_cast<uint8_t>(PageType::TextTree)) {
			Fail(at, slot, "is on a page of type " + std::to_string(page.header.type) + ", not a text page");
		}
		if (page.header.AllocationUnit() != unit) {
			Fail(at, slot,
				 "is on a page of allocation unit " + std::to_string(page.header.AllocationUnit()) +
					 ", not the value's unit " + std::to_string(unit));
		}
		if (static_cast<size_t>(page.header.slot_count) * 2 + PAGE_HEADER_SIZE > PAGE_SIZE) {
			Fail(at, slot, "is on a page of " + std::to_string(page.header.slot_count) + " slots, more than it holds");
		}
		if (slot >= page.header.slot_count) {
			Fail(at, slot, "names a slot past the page's " + std::to_string(page.header.slot_count));
		}
		const size_t slot_at = PAGE_SIZE - 2 - 2 * static_cast<size_t>(slot);
		if (static_cast<uint16_t>(page.bytes[slot_at] | (page.bytes[slot_at + 1] << 8)) < PAGE_HEADER_SIZE) {
			Fail(at, slot, "names a freed slot");
		}
		const RecordView record = ReadSlot(page.bytes.data(), PAGE_SIZE, page.header.slot_count, slot, what.c_str());
		if (VersionResolver *resolver =
				PageVersions::Tagged(record.data, TaggedForm::Lob) ? versions.Of(page) : nullptr) {
			// Accelerated database recovery: an update of an aborted transaction changed the fragment in place.
			resolver->Resolve(record.data, record.limit, TaggedForm::Lob, what.c_str(), resolved);
			const bool gone = resolved.outcome == ResolvedRecord::Outcome::NoRow;
			if (gone || resolved.outcome == ResolvedRecord::Outcome::NotFound) {
				// The value is not known, its row is: read as one on a page that does not read (NULL, or refused). A
				// fragment that is not the database's is reached from a row read as its page has it (NotFound).
				throw UnreadablePageError("backup: " + what + ": the fragment at page " + at.ToString() + " slot " +
											  std::to_string(slot) +
											  (gone ? " was written by an aborted transaction, or is deleted"
													: " was changed by an aborted transaction, and the version before "
													  "is not found: " +
														  resolved.why),
										  page.versions);
			}
			if (resolved.outcome == ResolvedRecord::Outcome::Rebuilt) {
				// `page` holds what the caller reads: the version in the page's place.
				page.bytes = resolved.bytes;
				page.versions = nullptr;
				const ByteReader version(page.bytes.data(), page.bytes.size(), what.c_str());
				const uint16_t size = version.U16(2);
				if (size < 14 || size > page.bytes.size()) {
					Fail(at, slot, "has a version of a length of " + std::to_string(size));
				}
				return ByteReader(page.bytes.data(), size, what.c_str());
			}
		}
		if (record.Type() != 4) {
			Fail(at, slot, "is a record of type " + std::to_string(record.Type()) + ", not a LOB fragment");
		}
		const ByteReader r(record.data, record.limit, what.c_str());
		const uint16_t length = r.U16(2);
		if (length < 14 || length > record.limit) {
			Fail(at, slot, "has a length of " + std::to_string(length));
		}
		return ByteReader(record.data, length, what.c_str());
	}

	//! A leaf a map-only walk does not read: its place and length are its parent's link.
	void Unread(const PagePointer &at, uint16_t slot, uint64_t offset, uint64_t length, size_t depth) {
		Count(at, slot, depth);
		sink.Node(LobNode{at, slot, offset, length, static_cast<uint8_t>(depth), FRAGMENT_DATA});
	}

	//! A node's fragment type against what its parent says it is; a SMALL_ROOT root record's size against
	//! `bound`.
	void CheckType(const PagePointer &at, uint16_t slot, const ByteReader &body, uint16_t type, uint64_t bound,
				   Expect expect) const {
		if (expect.kind == Expect::Leaf && type != FRAGMENT_DATA) {
			Fail(at, slot, "is of fragment type " + std::to_string(type) + " where its parent's level 0 names data");
		}
		if (expect.kind == Expect::Inner && type != FRAGMENT_INTERNAL) {
			Fail(at, slot,
				 "is of fragment type " + std::to_string(type) + " where its parent's level names an internal node");
		}
		if (expect.kind != Expect::Root) {
			return;
		}
		// A root record is a SMALL_ROOT, a LARGE_ROOT or a NULL one (E21); a SMALL_ROOT's size is the
		// value's, within the bound.
		if (type != FRAGMENT_SMALL_ROOT && type != FRAGMENT_LARGE_ROOT && type != FRAGMENT_NULL) {
			Fail(at, slot, "is a root record of fragment type " + std::to_string(type));
		}
		if (type == FRAGMENT_SMALL_ROOT && body.U16(14) > bound) {
			throw FormatError("backup: " + what + " is a value of " + std::to_string(body.U16(14)) +
							  " bytes, more than the " + std::to_string(bound) + " the reader takes");
		}
	}

	//! A node of links (an INTERNAL node, or a LARGE_ROOT root record) and the children they name, in
	//! order: each link's cumulative size ascends, within what the node covers, and the last is all of it.
	uint64_t Links(const PagePointer &at, uint16_t slot, const ByteReader &body, uint16_t type, uint64_t offset,
				   uint64_t expected, uint64_t bound, size_t depth, Expect expect) {
		const uint16_t count = body.U16(16);
		const uint16_t level = body.U16(18);
		if (expect.kind == Expect::Inner && level != expect.level) {
			Fail(at, slot,
				 "is at level " + std::to_string(level) + " where its parent names level " +
					 std::to_string(expect.level));
		}
		const bool wide = type == FRAGMENT_INTERNAL;
		const size_t first = wide ? 20 : 24, step = wide ? 16 : 12;
		body.Require(first, step * count);
		if (expect.kind == Expect::Root) {
			// A root record: what its links add up to is the value's length, checked against the bound
			// before any child is read.
			expected =
				count ? (wide ? body.U64(first + step * (count - 1u)) : body.U32(first + step * (count - 1u))) : 0;
			if (expected > bound) {
				throw FormatError("backup: " + what + " is a value of " + std::to_string(expected) +
								  " bytes, more than the " + std::to_string(bound) + " the reader takes");
			}
		}
		sink.Node(LobNode{at, slot, offset, expected, static_cast<uint8_t>(depth), static_cast<uint8_t>(type)});
		const Expect child =
			level == 0 ? Expect{Expect::Leaf, 0, false} : Expect{Expect::Inner, uint16_t(level - 1u), false};
		if (sink.WantsChildren()) {
			std::vector<PagePointer> pages;
			pages.reserve(count);
			for (uint16_t i = 0; i < count; i++) {
				pages.push_back(ReadPagePointer(body, first + step * i + (wide ? 8 : 4)));
			}
			sink.Children(pages, level == 0);
		}
		uint64_t previous = 0;
		for (uint16_t i = 0; i < count; i++) {
			const size_t link = first + step * i;
			const uint64_t cumulative = wide ? body.U64(link) : body.U32(link);
			const size_t pointer = link + (wide ? 8 : 4);
			if (cumulative <= previous) {
				Fail(at, slot, "has links whose sizes do not ascend");
			}
			if (cumulative > expected) {
				Fail(at, slot,
					 "has a link to " + std::to_string(cumulative) + " bytes where its parent claims " +
						 std::to_string(expected));
			}
			Expect named = child;
			named.last = i + 1u == count;
			Child(ReadPagePointer(body, pointer), body.U16(pointer + 6), offset + previous, cumulative - previous,
				  depth + 1, named);
			previous = cumulative;
		}
		if (previous != expected) {
			Fail(at, slot,
				 "holds " + std::to_string(previous) + " bytes where its parent claims " + std::to_string(expected));
		}
		return expected;
	}

	//! The node at (at, slot), covering `expected` bytes from `offset` (a root record: whatever it
	//! holds, within `bound`). Returns the bytes it covers.
	uint64_t Node(const PagePointer &at, uint16_t slot, uint64_t offset, uint64_t expected, uint64_t bound,
				  size_t depth, Expect expect) {
		Count(at, slot, depth);
		Page &page = PageAt(depth);
		const ByteReader body = Fragment(at, slot, page);
		const uint16_t type = body.U16(12);
		CheckType(at, slot, body, type, bound, expect);
		switch (type) {
		case FRAGMENT_DATA:
			return Leaf(at, slot, body, 14, body.Size() - 14u, offset, expected, depth, type, expect);
		case FRAGMENT_SMALL_ROOT:
			return Leaf(at, slot, body, 20, body.U16(14), offset, expected, depth, type, expect);
		case FRAGMENT_NULL:
			sink.Node(LobNode{at, slot, offset, 0, static_cast<uint8_t>(depth), static_cast<uint8_t>(type)});
			is_null = true;
			return 0;
		case FRAGMENT_INTERNAL:
		case FRAGMENT_LARGE_ROOT:
			return Links(at, slot, body, type, offset, expected, bound, depth, expect);
		default:
			Fail(at, slot, "is of fragment type " + std::to_string(type) + ", which the reader does not know");
		}
	}

	void Child(const PagePointer &at, uint16_t slot, uint64_t offset, uint64_t length, size_t depth, Expect expect) {
		if (expect.kind == Expect::Leaf && mode == LobWalk::MapOnly) {
			Unread(at, slot, offset, length, depth);
			return;
		}
		Node(at, slot, offset, length, length, depth, expect);
	}

	uint64_t Leaf(const PagePointer &at, uint16_t slot, const ByteReader &body, size_t from, size_t size,
				  uint64_t offset, uint64_t expected, size_t depth, uint16_t type, Expect expect) {
		if (expect.kind == Expect::Root) {
			expected = size;  // a SMALL_ROOT root record: its size is the value's
		}
		// A DATA fragment may hold more than its parent claims: a truncating .WRITE rewrites the links, not
		// the last leaf, whose tail is then stale (measured, lob.sql on 2022: 8,040 bytes held, 5,880
		// claimed). The value is its first `expected` bytes; fewer than claimed is a broken tree.
		if (size < expected || (size != expected && !(type == FRAGMENT_DATA && expect.last))) {
			Fail(at, slot,
				 "holds " + std::to_string(size) + " bytes where its parent claims " + std::to_string(expected));
		}
		const uint8_t *data = body.Bytes(from, static_cast<size_t>(expected));
		sink.Node(LobNode{at, slot, offset, expected, static_cast<uint8_t>(depth), static_cast<uint8_t>(type)});
		if (mode == LobWalk::Assemble) {
			sink.Data(data, static_cast<size_t>(expected));
		}
		return expected;
	}
};

class StringSink : public LobSink {
public:
	std::string out;
	void Data(const uint8_t *data, size_t size) override {
		out.append(reinterpret_cast<const char *>(data), size);
	}
};

class NoBytes : public LobSink {
public:
	void Data(const uint8_t *data, size_t size) override {
		(void)data;
		(void)size;
	}
};

}  // namespace

OffRowPointer ParseOffRowPointer(const uint8_t *bytes, size_t size, const std::string &what) {
	if (size > 0xFFFF) {
		throw FormatError("backup: " + what + " is a complex column of " + std::to_string(size) + " bytes");
	}
	OffRowPointer p;
	p.bytes = bytes;
	p.size = static_cast<uint16_t>(size);
	const ByteReader r(bytes, size, what.c_str());
	if (size == ROOT_POINTER_SIZE) {
		// Its first byte is the blob id's low byte, not a kind (E21): the length alone decides.
		p.form = OffRowForm::RootPointer;
		return p;
	}
	const uint8_t kind = r.U8(0);
	if (kind == 2 && size == ROW_OVERFLOW_SIZE) {
		p.form = OffRowForm::RowOverflow;
		p.length = r.U32(12);
		return p;
	}
	// Kind 4 only: kind 5 is the sparse vector (E24), never seen as a value of its own (E21; review of #626).
	if (kind == 4) {
		if (size < ROOT_HEADER + ROOT_LINK || (size - ROOT_HEADER) % ROOT_LINK != 0) {
			throw FormatError("backup: " + what + "'s in-row LOB root is " + std::to_string(size) +
							  " bytes, not a header and whole links");
		}
		// Every link checked before any is followed: ascending, so the last is the total, which the walk
		// checks against its bound before reading a node (review of #549).
		uint64_t ascending = 0;
		for (size_t i = 0; i < (size - ROOT_HEADER) / ROOT_LINK; i++) {
			const uint64_t cumulative = r.U32(ROOT_HEADER + ROOT_LINK * i);
			if (cumulative <= ascending) {
				throw FormatError("backup: " + what + "'s in-row LOB root has links whose sizes do not ascend");
			}
			ascending = cumulative;
		}
		p.form = OffRowForm::InRowRoot;
		p.length = ascending;
		return p;
	}
	if (size == FILE_POINTER_SIZE && r.U32(0) == 3) {
		p.form = OffRowForm::File;
		return p;
	}
	throw FormatError("backup: " + what + " is an off-row value of " + std::to_string(size) + " bytes and kind " +
					  std::to_string(kind) + ", which is none of the forms the reader knows");
}

FileStreamName FileNameOf(const OffRowPointer &pointer) {
	const ByteReader r(pointer.bytes, pointer.size, "a FILESTREAM value's pointer");
	FileStreamName name;
	name.vlf = r.U32(FILE_POINTER_NAME_AT);
	name.block = r.U32(FILE_POINTER_NAME_AT + 4);
	name.slot = r.U16(FILE_POINTER_NAME_AT + 8);
	return name;
}

//! WalkLob of a FILESTREAM value.
static LobValue WalkFile(const OffRowPointer &pointer, const LobUnits &units, LobWalk mode, uint64_t max_bytes,
						 const std::string &what, LobSink &sink) {
	const FileStreamName name = FileNameOf(pointer);
	LobValue value;
	std::string why = "its FILESTREAM file " + name.Text() + " is not read here";
	if (!units.files || !units.files->Find(name, value.length, why)) {
		throw UnreadableFileError("backup: " + what + ": " + why);
	}
	if (value.length > max_bytes) {
		throw UnreadableFileError("backup: " + what + "'s FILESTREAM file " + name.Text() + " is of " +
								  std::to_string(value.length) + " bytes, more than the " + std::to_string(max_bytes) +
								  " a value holds");
	}
	if (mode == LobWalk::Assemble) {
		units.files->Read(name, [&sink](const uint8_t *data, size_t size) { sink.Data(data, size); });
	}
	return value;
}

LobValue WalkLob(const LobPageFetch &fetch, const OffRowPointer &pointer, const LobUnits &units, LobWalk mode,
				 uint64_t max_bytes, const std::string &what, LobSink &sink) {
	if (pointer.form == OffRowForm::File) {
		return WalkFile(pointer, units, mode, max_bytes, what, sink);
	}
	Reader reader(fetch, mode, what, sink);
	const ByteReader r(pointer.bytes, pointer.size, what.c_str());
	LobValue value;
	const bool overflow = pointer.form == OffRowForm::RowOverflow;
	reader.unit = overflow ? units.row_overflow : units.lob;
	if (reader.unit == 0) {
		throw FormatError("backup: " + what + " is stored off row, but its rowset has no " +
						  (overflow ? "ROW_OVERFLOW_DATA" : "LOB_DATA") + " unit");
	}
	if (pointer.form != OffRowForm::RootPointer && pointer.length > max_bytes) {
		throw FormatError("backup: " + what + " is a value of " + std::to_string(pointer.length) +
						  " bytes, more than the " + std::to_string(max_bytes) + " the reader takes");
	}
	switch (pointer.form) {
	case OffRowForm::File:
		break;	// above
	case OffRowForm::RowOverflow:
		reader.Child(ReadPagePointer(r, 16), r.U16(22), 0, pointer.length, 1, Expect{Expect::Leaf, 0, false});
		value.length = pointer.length;
		break;
	case OffRowForm::RootPointer:
		value.length =
			reader.Node(ReadPagePointer(r, 8), r.U16(14), 0, 0, max_bytes, 0, Expect{Expect::Root, 0, false});
		value.is_null = reader.is_null;
		break;
	case OffRowForm::InRowRoot: {
		const uint16_t level = r.U8(2);
		const Expect child =
			level == 0 ? Expect{Expect::Leaf, 0, false} : Expect{Expect::Inner, uint16_t(level - 1u), false};
		const size_t links = (pointer.size - ROOT_HEADER) / ROOT_LINK;
		if (sink.WantsChildren()) {
			std::vector<PagePointer> pages;
			pages.reserve(links);
			for (size_t i = 0; i < links; i++) {
				pages.push_back(ReadPagePointer(r, ROOT_HEADER + ROOT_LINK * i + 4));
			}
			sink.Children(pages, level == 0);
		}
		uint64_t previous = 0;
		for (size_t i = 0; i < links; i++) {
			const size_t link = ROOT_HEADER + ROOT_LINK * i;
			const uint64_t cumulative = r.U32(link);
			// Checked here again, not trusted from ParseOffRowPointer: the walk is bounded by what it reads
			// itself, whoever built the pointer (review of PR 3 S1).
			if (cumulative <= previous || cumulative > pointer.length) {
				throw FormatError("backup: " + what + "'s in-row LOB root has links that do not ascend to its " +
								  std::to_string(pointer.length) + " bytes");
			}
			Expect named = child;
			named.last = i + 1 == links;
			reader.Child(ReadPagePointer(r, link + 4), r.U16(link + 10), previous, cumulative - previous, 1, named);
			previous = cumulative;
		}
		if (previous != pointer.length) {
			throw FormatError("backup: " + what + "'s in-row LOB root has links that do not ascend to its " +
							  std::to_string(pointer.length) + " bytes");
		}
		value.length = pointer.length;
		break;
	}
	}
	return value;
}

namespace {

//! Thrown by LeafPages once it holds `limit` leaves: the rest of the tree is not walked.
struct LeavesEnough {};

//! A map-only walk's leaves, their pages in the walk's order; a node's children that are nodes of links read ahead
//! (`read`, when given) before the walk reads the first: a level's pages a round, not one after another. At most
//! `limit` leaves (LeavesEnough). With `positions`, each leaf's place among the nodes in the walk's order: an
//! assembling walk reads a page for each node, in that order, so its n-th read is the node at n.
class LeafPages : public LobSink {
public:
	LeafPages(const LobLeavesRead &read, size_t limit, bool positions)
		: read_(read), limit_(limit), positions_(positions) {}
	std::vector<PagePointer> pages;
	std::vector<uint32_t> at;
	//! The root record's length (a root pointer's value): what the value is when the walk stops at `limit`.
	uint64_t root_length = 0;
	bool WantsChildren() const override {
		return static_cast<bool>(read_);
	}
	void Children(const std::vector<PagePointer> &children, bool leaves) override {
		if (!leaves && children.size() > 1 && read_) {
			read_(children);
		}
	}
	void Data(const uint8_t *data, size_t size) override {
		(void)data;
		(void)size;
	}
	void Node(const LobNode &node) override {
		if (node.depth == 0) {
			root_length = node.length;
		}
		if (node.fragment_type == FRAGMENT_DATA) {
			pages.push_back(node.page);
			if (positions_) {
				at.push_back(static_cast<uint32_t>(nodes_));  // nodes_ <= MAX_NODES (Reader::Count)
			}
			if (pages.size() >= limit_) {
				throw LeavesEnough();
			}
		}
		nodes_++;
	}

private:
	const LobLeavesRead &read_;
	const size_t limit_;
	const bool positions_;
	size_t nodes_ = 0;
};

//! LeafPages' walk: its value, the root's length where it stopped at its limit (WalkLob's errors as WalkLob's).
LobValue MapWith(LeafPages &map, const LobPageFetch &fetch, const OffRowPointer &pointer, const LobUnits &units,
				 uint64_t max_bytes, const std::string &what) {
	try {
		return WalkLob(fetch, pointer, units, LobWalk::MapOnly, max_bytes, what, map);
	} catch (LeavesEnough &) {
		LobValue value;
		value.length = pointer.form == OffRowForm::RootPointer ? map.root_length : pointer.length;
		return value;
	}
}

//! Where an assembling walk is among its value's leaves (LeavesReadAhead): the leaves' pages and their places among
//! the walk's reads (LeafPages' `at`), the walk's reads so far, the next leaf, and the end of what is read ahead.
struct LeavesAheadState {
	std::vector<PagePointer> leaves;
	std::vector<uint32_t> at;
	size_t reads = 0;
	size_t next = 0;
	size_t read_to = 0;
};

}  // namespace

LobValue MapLeaves(const LobPageFetch &fetch, const OffRowPointer &pointer, const LobUnits &units, uint64_t max_bytes,
				   const std::string &what, const LobLeavesRead &read, std::vector<PagePointer> &leaves,
				   size_t max_leaves) {
	LeafPages map(read, max_leaves, false);
	const LobValue value = MapWith(map, fetch, pointer, units, max_bytes, what);
	leaves = std::move(map.pages);
	return value;
}

void ReadValuesLeavesAhead(const std::vector<std::string> &pointers, const LobPageFetch &fetch, const LobUnits &units,
						   uint64_t max_bytes, const LobLeavesAhead &ahead) {
	if (!ahead.read || ahead.window_pages == 0 || pointers.size() < 2) {
		return;
	}
	// The candidates, on the calling thread: a value whose pointer says it is of min_bytes or more (the review: a job a
	// pointer cost a task for every small value). Not one behind a root pointer, its length its root's: on 300,000 text
	// values of 36-288 bytes every root read once more made the scan 1.2-2.5x slower (the review of #744, measured); a
	// large one's walk reads its leaves ahead (LeavesReadAhead), text and image being of the past.
	struct Mapped {
		OffRowPointer pointer;
		std::vector<PagePointer> leaves;
	};
	std::vector<Mapped> mapped;
	for (const auto &bytes : pointers) {
		try {
			Mapped m;
			m.pointer =
				ParseOffRowPointer(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), "a value read ahead");
			if (m.pointer.form != OffRowForm::RootPointer && m.pointer.form != OffRowForm::File &&
				m.pointer.length >= ahead.min_bytes) {
				mapped.push_back(std::move(m));
			}
		} catch (...) {
			// Left to its walk, which meets what is wrong with it and says it.
		}
	}
	if (mapped.size() < 2) {
		return;	 // one value: its walk reads its own ahead (LeavesReadAhead)
	}
	// Mapped side by side, in `ahead.runs` runs at most (LeavesAheadFor's), each run's values one after another. The
	// window takes the leaves in the values' order, `window_pages` at most: a run stops at that many of its own values'
	// (its later values' lie past them), a value's map with it (the review of #744: a page of values of many leaves
	// held every one's whole list, unreserved). So a page's lists hold `runs` windows' leaves at most.
	const size_t runs = std::min<size_t>(std::max<size_t>(1, ahead.runs), mapped.size());
	std::vector<std::function<void()>> jobs;
	for (size_t r = 0; r < runs; r++) {
		const size_t from = mapped.size() * r / runs;
		const size_t to = mapped.size() * (r + 1) / runs;
		jobs.push_back([&, from, to]() {
			size_t kept = 0;
			for (size_t i = from; i < to && kept < ahead.window_pages; i++) {
				try {
					MapLeaves(fetch, mapped[i].pointer, units, max_bytes, "a value read ahead", ahead.read,
							  mapped[i].leaves, ahead.window_pages - kept);
					kept += mapped[i].leaves.size();
				} catch (...) {
					// No leaves (MapLeaves gives none on an error): left to its walk, which meets what failed and says
					// it.
				}
			}
		});
	}
	RunSideBySide(jobs);
	std::vector<PagePointer> window;
	for (const auto &m : mapped) {
		for (size_t i = 0; i < m.leaves.size() && window.size() < ahead.window_pages; i++) {
			window.push_back(m.leaves[i]);
		}
	}
	if (window.size() >= 2) {
		ahead.read(window);
	}
}

LobPageFetch LeavesReadAhead(const LobPageFetch &fetch, const OffRowPointer &pointer, uint64_t length,
							 const LobUnits &units, uint64_t max_bytes, const std::string &what,
							 const LobLeavesAhead &ahead) {
	if (!ahead.read || ahead.window_pages == 0 || length < ahead.min_bytes || pointer.form == OffRowForm::File) {
		return fetch;
	}
	LeafPages map(ahead.read, std::numeric_limits<size_t>::max(), true);
	try {
		MapWith(map, fetch, pointer, units, max_bytes, what);
	} catch (...) {
		// Whatever the map met, the walk meets in its own order (a pending leaf before a later page's I/O error is NULL
		// under fuzzy := 'warn', as it was) and says as it did.
		return fetch;
	}
	if (map.pages.size() < 2) {
		return fetch;
	}
	auto state = std::make_shared<LeavesAheadState>();
	state->leaves = std::move(map.pages);
	state->at = std::move(map.at);
	const LobLeavesRead read = ahead.read;
	const size_t window = ahead.window_pages;
	return [fetch, read, window, state](const PagePointer &at, Page &out) {
		LeavesAheadState &s = *state;
		// The walk reads a page a node, in the map's order: its read at a leaf's place is that leaf (by place, not by
		// page: an internal node may share the next leaf's page -- the review of #744), and the first of a window not
		// yet read has it read before it.
		if (s.next < s.leaves.size() && s.at[s.next] == s.reads++) {
			if (s.next >= s.read_to) {
				s.read_to = std::min(s.leaves.size(), s.next + window);
				read(std::vector<PagePointer>(s.leaves.begin() + static_cast<std::ptrdiff_t>(s.next),
											  s.leaves.begin() + static_cast<std::ptrdiff_t>(s.read_to)));
			}
			s.next++;
		}
		fetch(at, out);
	};
}

namespace {

//! MapLobLeaves' sink: the leaves with their places, each one's parent the last node of links one level up (a node is
//! handed over before its children); a leaf ending where its parent ends is its last link (links ascend to it).
class LeafMap : public LobSink {
public:
	LeafMap(const LobLeavesRead &read, const OffRowPointer &pointer) : read_(read), pointer_(pointer) {}
	std::vector<LobLeaf> leaves;
	bool small = false;
	bool WantsChildren() const override {
		return static_cast<bool>(read_);
	}
	void Children(const std::vector<PagePointer> &children, bool leaves_named) override {
		if (!leaves_named && children.size() > 1 && read_) {
			read_(children);
		}
	}
	void Data(const uint8_t *data, size_t size) override {
		(void)data;
		(void)size;
	}
	void Node(const LobNode &node) override {
		if (node.fragment_type == FRAGMENT_SMALL_ROOT) {
			small = true;
		}
		if (node.fragment_type != FRAGMENT_DATA) {
			ends_.resize(static_cast<size_t>(node.depth) + 1, std::numeric_limits<uint64_t>::max());
			ends_[node.depth] = node.offset + node.length;
			return;
		}
		LobLeaf leaf;
		leaf.page = node.page;
		leaf.slot = node.slot;
		leaf.offset = node.offset;
		leaf.length = node.length;
		const uint64_t end = node.offset + node.length;
		if (node.depth >= 1 && node.depth - 1u < ends_.size()) {
			leaf.last = end == ends_[node.depth - 1u];
		} else {
			// Under the in-row pointer: an in-row root's last link ends at its length; a row-overflow pointer's one
			// leaf holds exactly what it claims.
			leaf.last = pointer_.form == OffRowForm::InRowRoot && end == pointer_.length;
		}
		leaves.push_back(leaf);
	}

private:
	const LobLeavesRead &read_;
	const OffRowPointer &pointer_;
	std::vector<uint64_t> ends_;  // by depth, the end of the last node of links handed over (max: none at that depth)
};

}  // namespace

std::vector<LobLeaf> MapLobLeaves(const LobPageFetch &fetch, const OffRowPointer &pointer, const LobUnits &units,
								  uint64_t max_bytes, const std::string &what, const LobLeavesRead &read, bool *small) {
	LeafMap map(read, pointer);
	WalkLob(fetch, pointer, units, LobWalk::MapOnly, max_bytes, what, map);
	if (small) {
		*small = map.small;
	}
	return std::move(map.leaves);
}

const uint8_t *ReadLobLeaf(const LobPageFetch &fetch, uint64_t unit, const LobLeaf &leaf, const std::string &what,
						   Page &page) {
	NoBytes none;
	Reader reader(fetch, LobWalk::Assemble, what, none);
	reader.unit = unit;
	const ByteReader body = reader.Fragment(leaf.page, leaf.slot, page);
	const uint16_t type = body.U16(12);
	reader.CheckType(leaf.page, leaf.slot, body, type, leaf.length, Expect{Expect::Leaf, 0, leaf.last});
	// As Reader::Leaf: at least what its parent claims, more only as its parent's last link.
	const size_t size = body.Size() - 14u;
	if (size < leaf.length || (size != leaf.length && !leaf.last)) {
		reader.Fail(leaf.page, leaf.slot,
					"holds " + std::to_string(size) + " bytes where its parent claims " + std::to_string(leaf.length));
	}
	return body.Bytes(14, static_cast<size_t>(leaf.length));
}

std::string ReadLobValue(const LobPageFetch &fetch, const std::string &pointer, uint64_t lob_unit,
						 const std::string &what, uint64_t max_bytes) {
	const OffRowPointer parsed =
		ParseOffRowPointer(reinterpret_cast<const uint8_t *>(pointer.data()), pointer.size(), what);
	if (parsed.form != OffRowForm::InRowRoot) {
		throw FormatError("backup: " + what + " is an off-row value " +
						  (parsed.form == OffRowForm::RowOverflow ? std::string("of kind 2 (a row-overflow pointer)")
																  : std::string("behind a 16-byte root pointer")) +
						  ", which the catalog reader does not read");
	}
	StringSink sink;
	sink.out.reserve(static_cast<size_t>(std::min<uint64_t>(parsed.length, max_bytes)));
	LobUnits units;
	units.lob = lob_unit;
	WalkLob(fetch, parsed, units, LobWalk::Assemble, max_bytes, what, sink);
	return std::move(sink.out);
}

std::string ReadLobValue(const PageStore &store, const std::string &pointer, uint64_t lob_unit, const std::string &what,
						 uint64_t max_bytes) {
	const std::string name = "a LOB fragment of " + what;
	return ReadLobValue([&](const PagePointer &at, Page &out) { store.ReadLive(at.file, at.page, out, name.c_str()); },
						pointer, lob_unit, what, max_bytes);
}

std::string LobFragmentRecord(const Page &page, uint16_t slot, uint64_t unit) {
	if (page.bytes.size() != PAGE_SIZE ||
		(page.header.type != static_cast<uint8_t>(PageType::TextMix) &&
		 page.header.type != static_cast<uint8_t>(PageType::TextTree)) ||
		page.header.AllocationUnit() != unit || slot >= page.header.slot_count ||
		static_cast<size_t>(page.header.slot_count) * 2 + PAGE_HEADER_SIZE > PAGE_SIZE) {
		return std::string();
	}
	const size_t slot_array = PAGE_SIZE - 2u * page.header.slot_count;
	const size_t slot_at = PAGE_SIZE - 2 - 2 * static_cast<size_t>(slot);
	const size_t offset = page.bytes[slot_at] | (page.bytes[slot_at + 1] << 8);
	if (offset < PAGE_HEADER_SIZE || offset + 4 > slot_array || ((page.bytes[offset] >> 1) & 7) != 4) {
		return std::string();
	}
	const size_t length = page.bytes[offset + 2] | (page.bytes[offset + 3] << 8);
	if (length < 14 || offset + length > slot_array) {
		return std::string();
	}
	return std::string(reinterpret_cast<const char *>(page.bytes.data()) + offset, length);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
