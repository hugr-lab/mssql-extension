//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_lob.hpp
//
// Spec 085: a value stored off row, read from its tree of fragment records (spec 085 § Rules, LOBs;
// E21). A complex variable column holds one of three forms: 16 bytes is always the root pointer, and
// at 24 bytes the first byte tells row-overflow (2) from an in-row root of one link (4):
//   - 24 bytes of kind 2, row-overflow: the value's length at +12 and the RID of one DATA fragment at
//     +16, on the rowset's ROW_OVERFLOW_DATA unit;
//   - 12 + 12n bytes of kind 4, an in-row root: byte 2 its level, then n 12-byte links (u32
//     cumulative size, u32 page, u16 file, u16 slot), on the LOB_DATA unit. Kind 5 is the sparse
//     vector's tag (E24), refused as a value;
//   - 48 bytes of kind 3 (a u32), a FILESTREAM column's value (spec 101 E8): the LSN that names its file at +36 (u32,
//     u32, u16). No page holds it: LobUnits::files does;
//   - 16 bytes, a pointer to a root record (u64 blob id, u32 page, u16 file, u16 slot), on the LOB_DATA
//     unit: text / ntext / image with text in row off, and MAX columns written under `large value types
//     out of row`.
// Fragment records (record type 4) sit on text pages (types 3 and 4): DATA (3) holds bytes from 14 to
// the record's length; SMALL_ROOT (0) a u16 size at 14 and its bytes from 20; INTERNAL (2) 16-byte links
// from 20 (u64 cumulative size) and LARGE_ROOT (5) 12-byte links from 24, their count a u16 at 16 and
// their level a u16 at 18 (0: the links name DATA fragments); NULL (8), a root only: a text / image
// value updated to NULL keeps its pointer and its null bit clear (E21; ntext presumably alike).
// Every node's bytes must equal what its parent claims (a child may never claim more than its parent),
// but for the DATA fragment of a node's last link, which may hold more: its first claimed bytes are the
// value's (a truncating .WRITE leaves the last leaf's tail stale; never for row-overflow),
// a node's level agree with its children, every fragment be referenced once, every page name the
// form's unit, and the value stay within the caller's bound. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_page.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! Hands page `at` over into `out` (its bytes and header): PageStore::ReadLive's, or a test's.
typedef std::function<void(const PagePointer &at, Page &out)> LobPageFetch;

class FileStreams;	// backup_filestream.hpp
struct FileStreamName;

//! The in-row form of an off-row value (E21).
enum class OffRowForm : uint8_t {
	RowOverflow = 1,  // 24 bytes, kind 2
	InRowRoot = 2,	  // 12 + 12n bytes, kind 4
	RootPointer = 3,  // 16 bytes
	File = 4,		  // 48 bytes, kind 3: a FILESTREAM column's value, a file of its container (spec 101 E8)
};

//! A complex variable column's bytes, classified. `bytes` points into the record, which must stay
//! valid, and unchanged, while the value is walked.
struct OffRowPointer {
	OffRowForm form = OffRowForm::InRowRoot;
	const uint8_t *bytes = nullptr;
	uint16_t size = 0;
	//! The value's length where the pointer says it (row-overflow, an in-row root's last link); a root
	//! pointer's is its root record's, a file's the container's.
	uint64_t length = 0;
};

//! The form of a complex column's `size` bytes; a FormatError naming `what` for any other shape.
OffRowPointer ParseOffRowPointer(const uint8_t *bytes, size_t size, const std::string &what);

//! The name of the file a pointer of OffRowForm::File names.
FileStreamName FileNameOf(const OffRowPointer &pointer);

//! The rowset's units a pointer may name: LOB_DATA for an in-row root and a root pointer,
//! ROW_OVERFLOW_DATA for row-overflow (E21: strict). 0 = the rowset has none.
struct LobUnits {
	uint64_t lob = 0;
	uint64_t row_overflow = 0;
	//! A delta store's: its clustered columnstore's LOB_DATA unit, where a (max) / json value too long for its row
	//! lies as a blob container (RecordStager::UseValuePrefix). No tree of the rowset's own is there.
	uint64_t columnstore = 0;
	//! The files a FILESTREAM column's values are (OffRowForm::File): the state's, or none.
	const FileStreams *files = nullptr;
};

//! A fragment of a value's tree, as the walk reaches it.
struct LobNode {
	PagePointer page;
	uint16_t slot = 0;
	uint64_t offset = 0;  // the first byte of the value it covers
	uint64_t length = 0;  // the bytes it covers
	uint8_t depth = 0;	  // 0 a root pointer's root record; 1 and below, the nodes under a root
	//! 0 SMALL_ROOT, 2 INTERNAL, 3 DATA, 5 LARGE_ROOT, 8 NULL. A leaf a map-only walk does not read is 3,
	//! as its parent's level says it is: its type, unit and length are its parent's claims, unverified
	//! until it is read.
	uint8_t fragment_type = 0;
};

//! Where a walk puts what it finds. The walk hands bytes and nodes over as it reaches them, before
//! it has checked what follows: when it throws, what the sink holds of the value is partial and to
//! be discarded.
class LobSink {
public:
	virtual ~LobSink() = default;
	//! The value's bytes, in order (assembling walks only).
	virtual void Data(const uint8_t *data, size_t size) = 0;
	//! Every node, depth first in link order, before its children.
	virtual void Node(const LobNode &node) {
		(void)node;
	}
	//! Whether the walk tells it a node's children (Children): none by default, the walk then lists none.
	virtual bool WantsChildren() const {
		return false;
	}
	//! The pages a node's links name, in order, before the walk reads the first of them (spec 097 task 10, 1): its
	//! children are `leaves` (which a map-only walk does not read) or nodes of links.
	virtual void Children(const std::vector<PagePointer> &pages, bool leaves) {
		(void)pages;
		(void)leaves;
	}
};

enum class LobWalk : uint8_t {
	Assemble,  // every node read, the bytes handed to the sink
	MapOnly,   // the leaves are not read: their place and length come from their parent's link
};

struct LobValue {
	bool is_null = false;  // a NULL root (type 8)
	uint64_t length = 0;
};

//! Walks the value behind `pointer` over pages fetched through `fetch`, at most `max_bytes` long. A
//! FormatError naming `what` past the bound, for a child claiming more bytes than its parent (checked
//! before it is read), a level its children contradict, a fragment referenced twice, a slot past the
//! page's slot array, a page of another unit than the form's, a NULL fragment below a root, or a node
//! whose bytes are not the ones its parent claims (a leaf's only when it is read).
//! A FILESTREAM value (OffRowForm::File) has no nodes: its bytes, or its length alone, from `units.files`; a file the
//! backup does not carry whole, or one longer than `max_bytes`, is an UnreadableFileError (its value alone unread).
LobValue WalkLob(const LobPageFetch &fetch, const OffRowPointer &pointer, const LobUnits &units, LobWalk mode,
				 uint64_t max_bytes, const std::string &what, LobSink &sink);

//! Spec 097 task 10 (1): reads a stretch of a value's leaves ahead of its walk. Told their pages in the walk's order,
//! it returns once what they lie in is read, side by side, through what keeps the reads for the walk. It throws
//! nothing: a read that fails is the walk's to meet again.
typedef std::function<void(const std::vector<PagePointer> &pages)> LobLeavesRead;

//! When and how far a walk reads its value's leaves ahead: a value of `min_bytes` or more, `window_pages` leaves at a
//! time; a page's values mapped in `runs` runs at most (ReadValuesLeavesAhead). `read` null: never.
struct LobLeavesAhead {
	LobLeavesRead read;
	uint64_t min_bytes = 0;
	size_t window_pages = 0;
	size_t runs = 16;
};

//! `fetch` for one assembling walk of the value behind `pointer` (`length` bytes), whose leaves `ahead` reads before
//! the walk reaches them, a window at a time. The value is mapped first (LobWalk::MapOnly: its root and internal pages
//! read, which the walk then reads again through what keeps them) and its leaves' pages kept in the walk's order: a
//! window is read when the walk reaches its first leaf. `fetch` itself for a value under `ahead.min_bytes`, with no
//! `ahead.read`, or whose map fails, whatever the error (a pending page's, an I/O error, an interrupt): the walk then
//! meets it, or meets first what it met before, and says it as it did.
LobPageFetch LeavesReadAhead(const LobPageFetch &fetch, const OffRowPointer &pointer, uint64_t length,
							 const LobUnits &units, uint64_t max_bytes, const std::string &what,
							 const LobLeavesAhead &ahead);

//! Spec 097 task 10 (1, step 2): the leaves of the value behind `pointer` mapped (LobWalk::MapOnly) through `fetch`, a
//! node's children of links read ahead through `read` (when given) before the map reads the first: its leaves' pages,
//! in the walk's order, into `leaves`, the first `max_leaves` of them (the map stops there). The value's length and
//! NULL-ness as WalkLob gives them, and WalkLob's errors; a map stopped at `max_leaves` gives the length its root
//! claims and meets no error past it.
LobValue MapLeaves(const LobPageFetch &fetch, const OffRowPointer &pointer, const LobUnits &units, uint64_t max_bytes,
				   const std::string &what, const LobLeavesRead &read, std::vector<PagePointer> &leaves,
				   size_t max_leaves = std::numeric_limits<size_t>::max());

//! Spec 097 task 10 (1, step 2): the values `pointers` name (each a complex column's bytes, ParseOffRowPointer's),
//! mapped side by side (RunSideBySide, each map through `fetch`, which may then run on several threads at once), and
//! the leaves of those of `ahead.min_bytes` or more read ahead together, one window in their order: a value's walk then
//! finds them read, and a value past the window has its own read ahead (LeavesReadAhead). Nothing without `ahead.read`
//! or with fewer than two values; a value whose map fails, or whose pointer says it is under `ahead.min_bytes`, is
//! left out, and so is a value behind a 16-byte root pointer (text, ntext, image; a MAX type stored out of row), whose
//! length only its root says: each root would be read for a page of mostly small values (the review of #744, measured),
//! and its walk reads a large one ahead by itself. Each run of the maps stops once its values have a window's leaves:
//! no value is mapped past what the window can take, and the maps hold at most `ahead.runs` windows' leaves.
void ReadValuesLeavesAhead(const std::vector<std::string> &pointers, const LobPageFetch &fetch, const LobUnits &units,
						   uint64_t max_bytes, const LobLeavesAhead &ahead);

//! Spec 088 task 7 (a segment read a window at a time): a leaf of a value's tree, as a map-only walk names it -- its
//! place, the bytes of the value it covers from `offset`, and whether it is its parent's last link (`last`: it may
//! hold more than it covers, a truncating .WRITE's stale tail; never a row-overflow value's).
struct LobLeaf {
	PagePointer page;
	uint16_t slot = 0;
	bool last = false;
	uint64_t offset = 0;
	uint64_t length = 0;
};

//! The leaves of the value behind `pointer`, in order, each with its place in the value: WalkLob's map-only walk
//! (its checks and errors; a node's children of links read ahead through `read`, when given), its leaves unread.
//! `small`, when given, takes a value whose root holds its bytes itself (a SMALL_ROOT: no leaves): whether it is one.
std::vector<LobLeaf> MapLobLeaves(const LobPageFetch &fetch, const OffRowPointer &pointer, const LobUnits &units,
								  uint64_t max_bytes, const std::string &what, const LobLeavesRead &read,
								  bool *small = nullptr);

//! `leaf`'s bytes -- the `length` it covers -- read through `fetch` into `page` and checked as an assembling walk
//! checks a leaf (a text page of `unit`, a slot in use, a DATA fragment holding at least what it covers, more only as
//! its parent's last). A pointer into `page`, valid while it is; a FormatError naming `what` otherwise.
const uint8_t *ReadLobLeaf(const LobPageFetch &fetch, uint64_t unit, const LobLeaf &leaf, const std::string &what,
						   Page &page);

//! The bytes of the LOB fragment record in slot `slot` of `page` (its length as its header says), or
//! none -- an empty string -- when that slot holds no fragment of `unit`:
//! another page type or unit, a slot past the slot array or freed, another record type, a length that
//! does not fit. What two states' versions of a value's node are compared by (spec 085, the LOB tail):
//! a node whose record is the same in both is the same node, its links the same.
std::string LobFragmentRecord(const Page &page, uint16_t slot, uint64_t unit);

//! The value whose in-row root is `pointer` (the catalog's own values: a view's definition past 8000
//! bytes), its fragments on pages of allocation unit `lob_unit`; at most `max_bytes`. Any other form
//! is refused by name.
std::string ReadLobValue(const LobPageFetch &fetch, const std::string &pointer, uint64_t lob_unit,
						 const std::string &what, uint64_t max_bytes);
//! ReadLobValue over `store`'s live pages.
std::string ReadLobValue(const PageStore &store, const std::string &pointer, uint64_t lob_unit, const std::string &what,
						 uint64_t max_bytes);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
