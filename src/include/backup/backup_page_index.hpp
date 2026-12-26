//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_page_index.hpp
//
// Spec 085 task 7a, D4 / D4a: where each page's latest copy lies in the data stream. A data pass
// (one MSDA block's MQDA stream) is a run of 8 KB units after a 2-byte lead-in, in groups of 8:
// one group per extent, its page k at position k (E12). Units that are not pages -- a zero unit
// (an unallocated page of a copied extent) or a pad (m_type 101) -- hold nothing.
//
// A pass's map takes one of two forms (D4a's resident tier):
//  - ranked: groups in ascending (file, extent) order with empty groups only at the end (every
//    full backup's first pass on one media family, E12): per file a bitmap of the extents the pass
//    carries and a rank directory; an extent's group is its rank. About 21 MB per pass for 10 TB.
//  - runs: (file, first extent, count, first group) where the order breaks (a second pass, a
//    stripe, a differential).
// The later pass wins (D4). DuckDB-free (D15); the reads come through a RandomAccess.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_bytes.hpp"
#include "backup/backup_container.hpp"
#include "backup/backup_crypto.hpp"
#include "backup/backup_lsn.hpp"
#include "backup/backup_mtf.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr uint32_t PAGE_SIZE = 8192;
static constexpr uint32_t PAGES_PER_EXTENT = 8;

//! Extent `extent` of file `file`.
struct ExtentId {
	uint16_t file = 0;
	uint32_t extent = 0;

	bool operator<(const ExtentId &o) const {
		return file != o.file ? file < o.file : extent < o.extent;
	}
	bool operator==(const ExtentId &o) const {
		return file == o.file && extent == o.extent;
	}
};

//! `count` extents from `first` of one file, held by groups `first_group` .. + count.
struct ExtentRun {
	ExtentId first;
	uint32_t count = 0;
	uint64_t first_group = 0;
};

//! A set of extents of one file as a bitmap with a rank directory: Rank(e) is how many extents of
//! the set lie below e, in O(1) (a count per 512 extents, then a popcount within).
class ExtentBitmap {
public:
	void Add(uint32_t extent);
	bool Contains(uint32_t extent) const;
	//! Extents of the set below `extent`. Valid after Seal().
	uint64_t Rank(uint32_t extent) const;
	//! The extent of rank `rank` (0-based) in the set, or false past its count. Valid after Seal().
	bool Select(uint64_t rank, uint32_t &extent) const;
	//! Builds the rank directory; no Add after it.
	void Seal();
	uint64_t Count() const {
		return count_;
	}
	size_t MemoryBytes() const {
		return words_.capacity() * sizeof(uint64_t) + directory_.capacity() * sizeof(uint64_t);
	}

private:
	std::vector<uint64_t> words_;
	std::vector<uint64_t> directory_;  // set bits before each 8-word block
	uint64_t count_ = 0;
	bool sealed_ = false;

public:
	//! The bytes the bitmap needs to hold `extent` (its words and their directory share).
	static size_t BytesFor(uint32_t extent) {
		const size_t words = static_cast<size_t>(extent) / 64 + 1;
		return words * sizeof(uint64_t) + (words / 8 + 2) * sizeof(uint64_t);
	}
	size_t Words() const {
		return words_.size();
	}
	//! Every extent of the set, ascending.
	template <class F>
	void ForEach(F f) const {
		for (size_t w = 0; w < words_.size(); w++) {
			uint64_t bits = words_[w];
			while (bits) {
				unsigned b = 0;
				while (!((bits >> b) & 1)) {
					b++;  // portable; the conversion to runs is the only caller
				}
				f(static_cast<uint32_t>(w * 64 + b));
				bits &= bits - 1;
			}
		}
	}
};

//! One data pass and where its extents lie.
//! Spec 090 C2b (review of #814): a page a pass mapped by its headers carries, as its header names it -- what a log
//! backup's data section (BULK_LOGGED's extents) tells of its pages without reading them again: its type, its
//! allocation unit, its LSN (m_lsn).
struct CarriedPage {
	uint32_t page = 0;
	uint16_t file = 0;
	uint8_t type = 0;
	bool unformatted = false;  // caught while it was formatted: its id alone, no type, unit or LSN
	uint64_t unit = 0;
	Lsn lsn;
};

class PassMap {
public:
	//! The group holding `extent`, or false when the pass does not carry it.
	bool Find(const ExtentId &extent, uint64_t &group) const;
	//! Each extent the pass carries, in order.
	void ForEachExtent(const std::function<void(const ExtentId &)> &fn) const;
	bool Ranked() const {
		return ranked_;
	}
	uint64_t GroupCount() const {
		return groups_;
	}
	uint64_t ExtentCount() const {
		return extents_;
	}
	size_t MemoryBytes() const;
	//! Where the pass's units start in the stream (after its lead-in).
	uint64_t units_offset = 0;
	//! The pass's position among the data set's passes (0 = pass 1).
	uint32_t number = 0;
	//! The media family (stripe) whose stream holds it.
	uint32_t family = 0;
	//! Its pages as their headers name them, in pass order (zero units and pads left out): kept only when its scan
	//! was asked to (PassHeaderScan::KeepPages; a log backup's data section).
	std::vector<CarriedPage> pages;

private:
	friend PassMap BuildPassMap(const RandomAccess &, uint64_t, uint64_t, uint32_t, bool);
	friend bool BuildRankedPassMap(const RandomAccess &, uint64_t, uint64_t, PassMap &, uint64_t *, bool, uint64_t,
								   uint64_t);
	friend bool CheckDifferentialRanks(const RandomAccess &, const PassMap &, const std::vector<const PassMap *> &,
									   uint64_t *);
	friend class PassMapBuilder;
	friend class RankedPassBuilder;
	friend class PassHeaderScan;

	bool ranked_ = false;
	uint64_t groups_ = 0;
	uint64_t extents_ = 0;
	// Ranked form: per file (by file id) its bitmap and the group of its first extent.
	std::vector<uint16_t> files_;
	std::vector<ExtentBitmap> bitmaps_;
	std::vector<uint64_t> file_first_group_;
	// Runs form.
	std::vector<ExtentRun> runs_;
};

//! Maps a pass from its page headers: BuildPassMap's signature. The DuckDB layer gives one that
//! reads a family file as parallel ranges (backup_open_pass, D3a).
class PassMap;
using PassMapper = std::function<PassMap(const RandomAccess &, uint64_t, uint64_t, uint32_t)>;

//! What one 8-unit group's headers name: an extent, or nothing (zero units and pads only).
struct GroupHeader {
	bool found = false;
	ExtentId extent;
};

class PassMapBuilder;

//! A pass mapped from its page headers in pieces, so the DuckDB layer can fetch the pieces as
//! parallel ranges (D3a) and parse them on any thread: ScanGroups is a pure function over the
//! bytes of whole groups; Add takes its results strictly in group order (the map is built in
//! order); Feed is both. Finish checks every group was fed. The rules are BuildPassMap's.
class PassHeaderScan {
public:
	//! The pass whose MQDA data is `length` bytes at `offset` of a stream of `stream_size` bytes
	//! named `name`; the bounds and the unit arithmetic are checked here.
	PassHeaderScan(std::string name, uint64_t stream_size, uint64_t offset, uint64_t length, uint32_t number);
	~PassHeaderScan();
	PassHeaderScan(const PassHeaderScan &) = delete;
	PassHeaderScan &operator=(const PassHeaderScan &) = delete;

	uint64_t GroupCount() const {
		return map_.groups_;
	}
	//! Where group `group` starts in the stream.
	uint64_t GroupOffset(uint64_t group) const;
	//! The groups whose bytes (`groups` × 64 KB) start at stream offset `at`; `name` for errors. `pages`, when given,
	//! gets each page's header (CarriedPage), in order.
	static void ScanGroups(const std::string &name, uint64_t at, const uint8_t *bytes, uint64_t groups,
						   std::vector<GroupHeader> &out, std::vector<CarriedPage> *pages = nullptr);
	//! The map keeps its pages' headers (PassMap::pages): spec 090 C2b, a log backup's data section.
	void KeepPages() {
		keep_pages_ = true;
	}
	//! Groups `first_group` … in order; anything else is a FormatError.
	void Add(uint64_t first_group, const std::vector<GroupHeader> &groups);
	void Feed(uint64_t first_group, const uint8_t *bytes, uint64_t groups);
	PassMap Finish();

private:
	std::string name_;
	uint64_t offset_ = 0;
	PassMap map_;
	std::unique_ptr<PassMapBuilder> builder_;
	uint64_t next_group_ = 0;
	std::vector<GroupHeader> scratch_;
	bool keep_pages_ = false;
};

//! The pass whose MQDA data is `length` bytes at `offset` of `stream`, mapped from its pages'
//! headers: each group's extent from its first page (every page of a group must name that extent
//! at its own position, else a FormatError). Ranked when the order allows, runs otherwise.
//! `keep_pages`: the map keeps its pages' headers (PassMap::pages).
PassMap BuildPassMap(const RandomAccess &stream, uint64_t offset, uint64_t length, uint32_t number,
					 bool keep_pages = false);

//! Pass 1 of a full backup on one media family, mapped from its allocation pages alone (E12): the
//! pass is one group per extent of (GAM-allocated extents, plus the extents of the allocation pages
//! below the data's end: the recorded Size or the last allocated extent's, whichever is later),
//! ascending by (file, extent), then pad groups; past the recorded Size the next interval is taken
//! when its GAM is the pass's next group. Reads each file's
//! group 0 (file header, GAM), the group of every later GAM, and a few groups more to check the
//! rule, not every group. False when anything read disagrees with the rule, or a read fails: the
//! caller then maps the pass by its headers (BuildPassMap). `groups_read`, when given, counts the
//! groups it read. One difference from the header scan, harmless: a GAM-allocated extent whose
//! pages are all unallocated is a group of zero units, which this path counts as carried (Locate
//! then returns zero units, which hold no row) and the header scan as empty (a differential's too: a
//! page there is live only where the overlaid PFS says so, and then its unit is a page). `differential`:
//! the pass is a differential's first, which carries the extents its DCM marks (each interval's page 6,
//! in the same group as its GAM) that are allocated or hold an allocation page (DQ-41 revisited); an
//! interval whose first extent it does not carry changed in nothing and carries nothing; each file's
//! last extent is checked where its rank puts it.
//! `warm_bytes` / `block_bytes`: a full's GAM warm-up ahead of the chain (spec 097 task 10, item 4) brings at most
//! `warm_bytes` into the file layer's cache at once, each read a block of `block_bytes` (else a group); 0: no cap.
bool BuildRankedPassMap(const RandomAccess &stream, uint64_t offset, uint64_t length, PassMap &map,
						uint64_t *groups_read = nullptr, bool differential = false, uint64_t warm_bytes = 0,
						uint64_t block_bytes = 0);

//! A differential's pass 1 ranked from its DCM (`first`, BuildRankedPassMap's), checked where the database
//! changed while the backup ran. Its ranks come from each interval's GAM and DCM as pass 1 copied them; the
//! backup copies them again at its end (`later`: the family's later passes, in order, mapped by their
//! headers), and copies again the extents written meanwhile. An extent pass 1 may have caught changing --
//! one whose GAM or DCM bit differs between the two copies, or one a later pass carries that holds no
//! allocation page -- is checked where its rank puts it (with the extent of its PFS page, and in file 1 the boot
//! page's), and so is the next extent the map holds after it,
//! so an extent the map wrongly holds or lacks there moves a rank that is read. Elsewhere the two copies
//! agree and the sampled checks hold as for a quiet backup. False when a check fails or when the checks
//! would read more than reading the pass through (the caller maps it by its headers). `groups_read`, when
//! given, counts the groups it read.
bool CheckDifferentialRanks(const RandomAccess &stream, const PassMap &first, const std::vector<const PassMap *> &later,
							uint64_t *groups_read = nullptr);

//! SQL Server's page checksum (PAGE_VERIFY CHECKSUM, m_flagBits 0x0200, stored at +60) of an 8 KB page: per
//! 512-byte sector the XOR of its 32-bit little-endian words (the checksum's own word taken as 0), rotated left
//! by 15 minus the sector's number, the sectors XORed together. Checked on the committed samples' pages
//! (514 of 514). DuckDB-free.
uint32_t PageChecksum(const uint8_t *page);

//! A TDE page whose plaintext does not verify after its decryption: its checksum (when its header says it has
//! one) is not the decrypted page's -- a page under another DEK (neither of the two of a backup taken while the key was
//! regenerated), or a damaged or crafted one (review of #670). Its rows are not read: PageStore makes it an
//! UnreadablePageError, which the readers pass over as they do a Pending page.
class PageVerifyError : public FormatError {
public:
	PageVerifyError(const std::string &message, uint16_t file_, uint32_t page_)
		: FormatError(message), file(file_), page(page_) {}
	uint16_t file;
	uint32_t page;
};

//! The eight units of an extent as one read of its copy gave them (PageIndex::ReadExtent): page `first + k` at
//! `units` + k × 8 KB, decrypted as ReadPage decrypts it; `failed[k]` why unit k's decryption failed, said for that
//! page alone when it is read -- `unreadable[k]` when it did not verify (a PageVerifyError), else a FormatError.
struct ExtentCopy {
	uint16_t file = 0;
	uint32_t first = 0;
	bool copied = false;  // a pass carries the extent
	std::vector<uint8_t> units;
	std::string failed[8];
	bool unreadable[8] = {};
	//! The copy came from the chain's next block, with no search (ReadNextBlock): for the tests and counters.
	bool by_next_block = false;
	//! Where its copy was a searched container pass's block (spec 097 D8): the index and pass that read it, and the
	//! chain's next block, which a reader of the next extent tries before a search. NO_NEXT otherwise.
	static constexpr uint64_t NO_NEXT = ~uint64_t(0);
	uint64_t index = 0;
	size_t pass = 0;
	uint64_t next_block = NO_NEXT;
};

//! Spec 097 task 4 part 2: where PageIndex::PrefetchExtent read last, as an ExtentCopy keeps it for ReadExtent: the
//! index and pass whose block it read, the extent, and the chain's next block after it (NO_NEXT: none).
struct PrefetchCursor {
	uint64_t index = 0;
	size_t pass = 0;
	uint16_t file = 0;
	uint32_t first = 0;
	uint64_t next_block = ExtentCopy::NO_NEXT;
	uint64_t extents_read = 0;	// through it so far: an extent found nowhere, or not asked of the index, is none
};

//! Where a page's latest copy lies.
struct PageLocation {
	static constexpr uint64_t NO_BLOCK = ~uint64_t(0);
	uint32_t family = 0;  // the media family (stripe) whose stream holds the copy
	uint32_t pass = 0;
	uint64_t offset = 0;  // in that family's stream (a container's: its data set), when block is NO_BLOCK
	//! Under trust_layout, a container's pass found by resync: the physical offset of the block
	//! whose decoded group holds the page (unit page % 8); offset is then NO_BLOCK too, so a read
	//! at it fails rather than reading the data set's start (ReadPage handles both).
	uint64_t block = NO_BLOCK;
};

class ContainerStream;
class PassSearch;
struct SeekEntry;

//! A container family's file and chain, for the search under trust_layout (DQ-41).
struct ContainerFamily {
	const RandomAccess *file = nullptr;
	const ContainerStream *stream = nullptr;  // the family's data set
	const std::vector<SeekEntry> *seek = nullptr;
	uint64_t chain_end = 0;
	std::function<void(const uint8_t *, size_t, uint8_t *, size_t)> decoder;
	//! Spec 097 D8: a block's first bytes only (ContainerPassMedium's search); empty: the whole block is decoded.
	std::function<void(const uint8_t *, size_t, uint8_t *, size_t)> prefix_decoder;
	//! Spec 087: an encrypted container's content keys (its blocks decrypted before they are decoded).
	ContainerKeys keys;
};

//! One media family's data: its stream (a family file, or a container's data set) and its walk;
//! `container` when the stream is a container's data set.
struct FamilyStream {
	const RandomAccess *stream = nullptr;
	const MtfLayout *layout = nullptr;
	const ContainerFamily *container = nullptr;
};

//! The extents a searched differential's pass 1 carries, across its families (DQ-41 revisited; a striped one's, and a
//! compressed one's of one family): per data file
//! the extents its DCM pages mark that are allocated or hold an allocation page (AddInterval's rule), built
//! from those pages wherever the families' searches find them. A family's search answers where an extent
//! lies; this set, whether it is there at all.
class DcmSet {
public:
	bool Contains(const ExtentId &extent) const;
	uint64_t Count() const;
	//! Whether `b` is the set's next extent after `a`, both in it.
	bool Follows(const ExtentId &a, const ExtentId &b) const;
	size_t MemoryBytes() const;
	//! The set is given up: a sample kept (PassSearch::Keep: a search's, a sweep's, the tail's) names an extent it
	//! lacks, or a pass that has it was mapped by its headers. The next search of any of its passes maps them (FindIn).
	void Refute() const {
		refuted_.store(true, std::memory_order_release);
	}
	bool Refuted() const {
		return refuted_.load(std::memory_order_acquire);
	}

private:
	//! The extents given put in where the set lacks them, taken out where it holds them; false for a file it has not.
	bool Toggle(const std::map<uint16_t, std::set<uint32_t>> &extents);

	friend class SearchedDcmBuilder;
	std::vector<uint16_t> files_;
	std::vector<ExtentBitmap> bitmaps_;
	mutable std::atomic<bool> refuted_{false};
};

//! How BuildPageIndex maps a full backup's pass 1 and every other pass (D4a, DQ-41).
struct PageIndexOptions {
	//! A full backup: its pass 1 is ranked (one plain family, E12) or searched (a striped set, a
	//! container, a rank that failed), never read whole. Otherwise every pass is header-scanned.
	bool full_backup = false;
	//! A container's pass 1 searched by resync from any offset (DQ-41's trust_layout), not through
	//! its chain walked from known blocks.
	bool trust_layout = false;
	//! The header scans' mapper (the DuckDB layer's reads them as parallel ranges); BuildPassMap
	//! when empty. Kept by the index for a searched pass that gives up (FallBack, task 16c), so it
	//! must live as long as the index -- as the families' streams must.
	PassMapper mapper;
	//! The backup's data files (SFIN), by id (a differential's: what a striped one's DCM set is built over).
	std::vector<uint16_t> data_files;
	//! Spec 087: an uncompressed TDE backup's pages are encrypted past their 96-byte header (E4), its GAM / DCM
	//! bitmaps included, so its passes are never ranked from them (searched, or mapped by their headers; review
	//! of 087: the ranks read ciphertext as bitmaps and relied on their checks to reject it). `page_key`, its
	//! DEK when known before the build (its data files' SFIN, D10), is the index's from the start.
	bool encrypted_pages = false;
	std::shared_ptr<const ContentKey> page_key;
	//! Spec 097 (owner, 2026-12-01): every page ReadPage takes from a container's data set (a compressed or
	//! encrypted backup's) is checked against its checksum when its header says it has one, a mismatch the backup's
	//! error, named (no fallback). Set under strict_layout, the importer's mode; a plain family's pages are not.
	bool verify_checksums = false;
	//! Spec 097 task 5: the samples each pass's search keeps at most (PassSearch::SetMaxSamples); 0: its default.
	size_t search_samples = 0;
	//! Spec 097 task 6: a remote file's cache block, by which a searched container pass counts what its reads touched
	//! (PassSearch::SetRegionBytes); 0: none counted.
	uint64_t region_bytes = 0;
	//! Spec 097 task 10 (item 4): the bytes a ranked pass's GAM warm-up may bring into the file layer's cache ahead of
	//! its chain at once, each read a cache block (`region_bytes`, else a group): its window of intervals. 0: no cap.
	uint64_t warm_bytes = 0;
	//! Spec 090 C2a: every pass mapped by its headers -- a log backup's data section (BULK_LOGGED: the extents its
	//! bulk operations changed and their GAM intervals' allocation pages, measured on bulk_logged), whose extents are
	//! its bulk-changed map's (ML_MAP), which neither a full's ranks nor a differential's DCM describe.
	bool by_headers = false;
};

//! One pass of the index: mapped (ranked or by headers) or searched.
struct IndexedPass {
	IndexedPass();
	IndexedPass(IndexedPass &&);
	IndexedPass &operator=(IndexedPass &&);
	~IndexedPass();

	uint32_t number = 0;
	uint32_t family = 0;
	uint64_t data_offset = 0;  // its MQDA stream, for a header scan when a search gives up
	uint64_t data_length = 0;
	uint64_t units_offset = 0;
	uint64_t groups = 0;
	PassMap map;  // when not searched, or once its search gave up (fell_back)
	std::unique_ptr<PassSearch> search;
	bool by_block = false;	// the search's positions are a container's block offsets
	//! A full's pass 1 of one family: it carries every allocated extent of its files (E12), so the extents of a table
	//! are as many of its groups (PageIndex::SweepWanted, spec 097 task 10 item 5).
	bool carries_all = false;
	//! A differential's pass 1 ranked from its GAM and DCM pages, not mapped by its headers (DQ-41
	//! revisited), checked where the database changed while the backup ran (CheckDifferentialRanks).
	bool from_dcm = false;
	//! A differential's pass 1, searched: the extents its families carry together (SearchedDcmBuilder),
	//! shared by the families' passes. An extent the set lacks is in none of them, asked of no search.
	std::shared_ptr<const DcmSet> dcm;
	//! The search gave the pass up and `map` (its header scan) answers now. Set once, after the map
	//! is built; the search stays alive for the readers still in it.
	std::atomic<bool> fell_back{false};
	bool Searched() const {
		return search != nullptr && !fell_back.load(std::memory_order_acquire);
	}
};

//! Spec 101 E12 / E15: the DEKs a supplier's pages are read under where the supplier knows none of its own: `key` for
//! those it carries, `base`'s for those of its full when it is a differential (null: `key` for them too).
struct PageKeys {
	std::shared_ptr<const ContentKey> key;
	std::shared_ptr<const PageKeys> base;
	//! Why its own DEK, one its log names, is not known (no secret has its certificate); empty when it names none.
	std::string missing;
	//! The other DEKs its log names, whose secrets there are.
	std::vector<std::shared_ptr<const ContentKey>> known;
	//! PageIndex::SetParts': the flag of `key`'s pages (byte 5), told by the file's allocation pages; 0: not told. A
	//! page of the other flag is under another DEK, the server having been re-encrypting the database, its DEK changed,
	//! as the file was copied: `other`; that one null, the one of `known` its checksum tells, no page without one.
	uint8_t flag = 0;
	std::shared_ptr<const ContentKey> other;
	//! The allocation pages are encrypted and none of `known` opens them: `key` is proven for no page, each is read as
	//! one of the other flag.
	bool closed = false;
};

class PageIndex {
public:
	PageIndex();
	PageIndex(PageIndex &&);
	PageIndex &operator=(PageIndex &&);
	~PageIndex();

	//! The latest copy of page `page` of file `file`: the last pass that carries its extent (D4:
	//! the later pass wins; within one pass an extent is in exactly one family, E12, and a pass
	//! carrying it in two families is a FormatError). False when no pass of any family carries it.
	//! A searched pass reads the file (DQ-41); one whose order breaks is mapped by its headers then.
	//! A searched pass's "absent" rests on its order, which a search sees only where it looks: with
	//! `expected` (the page is live, or an allocation page: a full's pass 1 carries every one, E12),
	//! an answer of absent maps every searched pass by its headers and asks again, so a break the
	//! search did not see cannot hide a page. Not where the backup's own GAM says the page's extent is free
	//! (FreeAsCopied): pass 1 copied what that GAM marks, so a page taken into use after it -- in the tail, or in a
	//! log backup after the full -- is absent as it should be (spec 090 C3: one such page read a whole full again).
	//! With a base (SetBase), a page this index's passes do not carry is located in the base: `location` is then the
	//! base's, for its answer only (ReadPage reads through the index that holds the copy).
	bool Locate(uint16_t file, uint32_t page, PageLocation &location, bool expected = false) const;
	//! Locate over this index's own passes only, never its base's: whether this backup carries the page.
	bool LocateOwn(uint16_t file, uint32_t page, PageLocation &location, bool expected = false) const;
	//! Whether a log backup of a log version's path (this index's, or one below it) carries the page among the extents
	//! of its data section (PageIndexOptions::by_headers). `last`: the lowest one asked, null for all of them.
	bool InLogExtents(uint16_t file, uint32_t page, const PageIndex *last = nullptr) const;
	//! The 8 KB at `page`'s location into `out`: false when no pass carries it (`expected` as for
	//! Locate). Its header is the caller's to check (a ranked pass may locate a zero unit, E12).
	//! `given`: the DEKs of the version this backup supplies the page to (spec 101 E12), used where the backup knows
	//! none of its own and never kept: the index is shared by versions whose secrets, and keys, are each its own.
	bool ReadPage(uint16_t file, uint32_t page, std::vector<uint8_t> &out, bool expected = false,
				  const PageKeys *given = nullptr) const;
	//! Spec 097 D8: the extent holding `page`, its eight units from one read of its copy (a family file's 64 KB, a
	//! container block's group decoded once, a strict stream's 64 KB) into `out`; false when no pass carries it
	//! (`expected` as for Locate). Each unit is the bytes ReadPage gives its page (one group per extent in every
	//! pass, E12), checked by the caller (PageStore).
	bool ReadExtent(uint16_t file, uint32_t page, ExtentCopy &out, bool expected = false,
					const PageKeys *given = nullptr) const;
	//! Spec 097 task 4 part 2 (the scan's read-ahead): the bytes ReadExtent reads for the extent holding `page`, read
	//! through the file layer and not decoded, so that a ReadExtent of it reads them from the file layer's cache.
	//! Located as ReadExtent locates it: the chain's block after `cursor`'s when that is sure to be its latest copy and
	//! its first page's header does not name another extent, else the search (its probes and windows kept as samples,
	//! so ReadExtent finds it with no read). A family file's 64 KB; a searched container pass's block; nothing for
	//! extents read through a container's data set (strict_layout, a pass mapped by its headers: the stream's walk
	//! decodes). Never `expected`: an extent not found is ReadExtent's to look for. A FormatError is the caller's to
	//! drop -- ReadExtent meets it again and says it.
	void PrefetchExtent(uint16_t file, uint32_t page, PrefetchCursor &cursor) const;
	//! Spec 087 (TDE): the database's DEK; ReadPage then decrypts this backup's own pages (not the base's,
	//! which has its own): AES-CBC over bytes [96:8192], IV = u32 page id || u16 file id || 10 zero bytes (E4),
	//! every page but the boot page (13) and the file header (15), which TDE leaves in clear, and a zero unit.
	void SetPageKey(std::shared_ptr<const ContentKey> key) {
		page_key_ = std::move(key);
	}
	//! Spec 101 E7: the DEK before the one SetPageKey gave, for the pages the server had not re-encrypted yet when the
	//! backup was taken (after ALTER DATABASE ENCRYPTION KEY REGENERATE): those of the other flag (FindKeyFlag), or,
	//! where the flags are not told apart, those whose checksum only it gives. Null: such a page is refused. `named`:
	//! the backup itself names it; one only likely (a log backup's base's) is used on pages with a checksum, which
	//! tells; once there is an earlier DEK, a page neither its flag nor a checksum tells the DEK of is refused.
	void SetEarlierPageKey(std::shared_ptr<const ContentKey> key, bool named) {
		earlier_key_ = std::move(key);
		earlier_named_ = named;
	}
	//! For a log backup over `base`, after FindKeyFlag: the base's DEK when it is another than this backup's, as
	//! one only likely; else the base's earlier one, as sure as the base is of it, and the base's flag where this
	//! backup told none.
	void TakeEarlierPageKeyOf(const PageIndex &base);
	const std::shared_ptr<const ContentKey> &PageKey() const {
		return page_key_;
	}
	const std::shared_ptr<const ContentKey> &EarlierPageKey() const {
		return earlier_key_;
	}
	bool Encrypted() const {
		return page_key_ != nullptr;
	}
	//! The flag of the pages under SetPageKey's DEK, told by the first GAM, SGAM, DCM and BCM pages: the flag of one
	//! whose checksum, or whose bytes known beforehand, it decrypts to, or the other one when none does. Not told for a
	//! backup carrying none of the four. A page with the other flag is under an earlier DEK (a backup taken while the
	//! server re-encrypts): decrypted with it (SetEarlierPageKey), refused without, no checksum needed. Called once the
	//! pages are placed, before any other is read.
	void FindKeyFlag();

	size_t PassCount() const {
		return passes_.size();
	}
	//! The most pages the backup can carry: its passes' data, 8 KB a page. An allocation unit cannot
	//! list more (its extents are allocated, so live, so in pass 1 of a full). A differential's with
	//! its base's.
	uint64_t PageCapacity() const {
		uint64_t pages = base_ ? base_->PageCapacity() : 0;
		for (const auto &part : parts_) {
			pages += part.second.index->PageCapacity();
		}
		std::set<const PageIndex *> counted;
		for (const auto &file : file_bases_) {
			if (counted.insert(file.second.index).second) {
				pages += file.second.index->PageCapacity();
			}
		}
		for (const auto &p : passes_) {
			pages += p.data_length / 8192;
		}
		return pages;
	}
	//! Task 24 (D12): a differential's index over its full's. A page its own passes do not carry is
	//! the base's latest copy (Locate, ReadPage); its own passes are header-scanned, or its pass 1 ranked
	//! from its GAM and DCM pages when its later passes show the database did not change during the backup
	//! (DQ-41 revisited), so their "absent" is sure. `base` must outlive this index.
	void SetBase(const PageIndex *base) {
		base_ = base;
	}
	const PageIndex *Base() const {
		return base_;
	}
	//! Whether a live page may differ from SetBase's: one its own passes carry (LocateOwn), or any of a file with a
	//! base of its own, taken since.
	bool MayDifferFromBase(uint16_t file, uint32_t page) const {
		PageLocation location;
		return file_bases_.count(file) || LocateOwn(file, page, location);
	}
	//! Spec 101 E12: a data file this backup leaves out, whose pages another backup supplies: every page of it is read
	//! through that one's index (its own keys and passes), none through this one's or its base's. `changed`: the base
	//! has the file otherwise (carries it, or leaves it out read-only since another LSN), so its pages are this state's
	//! own (LocateOwn), candidates of a change; else the file is as the base has it. The part must outlive this index.
	struct Part {
		const PageIndex *index = nullptr;
		bool changed = false;
		std::shared_ptr<const PageKeys> keys;  // those its own log names (E15); one it has not is SetParts' `key`
		std::shared_ptr<const PageKeys> own = nullptr;	// SetParts': `keys` as given
	};
	//! Spec 101 E13: the bases of a differential's files that are not SetBase's: a file or filegroup backup taken since
	//! it, not copy-only. Must outlive this index. Before SetParts, which gives them its key.
	void SetFileBases(std::map<uint16_t, Part> bases) {
		file_bases_ = std::move(bases);
	}
	//! `key`: the database's DEK, null for none, for the pages of a part (or a file's base) that knows none of its own:
	//! a backup without the primary file carries no boot page, which alone names it in a compressed backup of encrypted
	//! pages (2017), and its log may name none. Which of the two a page is under its flag says, once the file's
	//! allocation pages tell the flag of one: a backup taken while the server re-encrypted the database, its DEK
	//! changed, has pages of both. Where none
	//! of the version's DEKs opens them, only a page whose checksum holds under one is read; the others are refused,
	//! PageKeys::missing said when its log names a DEK no secret opens. A supplier with the primary file goes by its
	//! own boot page.
	void SetParts(std::map<uint16_t, Part> parts, std::shared_ptr<const ContentKey> key);
	//! Whether file `file`, a part's or one with a base of its own, is read under the keys SetParts would give it now
	//! that its supplier's log gives `own`.
	bool ReadsUnder(uint16_t file, const std::shared_ptr<const PageKeys> &own) const {
		const Part *part = FindPart(file);
		auto base = file_bases_.find(file);
		if (!part && base != file_bases_.end()) {
			part = &base->second;
		}
		return !part || SameKeys(own.get(), part->own.get(), *part->keys);
	}
	//! The index that supplies file `file`, or null: this backup's own passes, over its base's.
	const PageIndex *PartOf(uint16_t file) const {
		const Part *part = FindPart(file);
		return part ? part->index : nullptr;
	}
	//! Whether this index or one under it reads a file through another backup's.
	bool HasParts() const {
		return !parts_.empty() || !file_bases_.empty() || (base_ && base_->HasParts());
	}
	//! PartOf, down the bases a page not carried is read from.
	bool Supplied(uint16_t file) const {
		return PartOf(file) || file_bases_.count(file) || (base_ && base_->Supplied(file));
	}
	//! This index's own passes (not its base's). Its `map` is the pass's only while it is not
	//! Searched(): a search that gives up replaces it.
	const IndexedPass &Pass(size_t i) const {
		return passes_[i];
	}
	const FamilyStream &Family(size_t f) const {
		return families_[f];
	}
	size_t FamilyCount() const {
		return families_.size();
	}
	size_t MemoryBytes() const;
	//! The groups ReadPage decoded so far, the base's among them (for the tests: an extent's pages, one decode).
	uint64_t PageGroupsDecoded() const;
	//! Spec 097 task 6 (*Many tables*): the searched passes of a container that a sweep may read (PassSearch::Sweep):
	//! this index's and its base's (a differential's full), not swept and not given up.
	std::vector<const IndexedPass *> SweepablePasses() const;
	//! Spec 097 task 6: whether `pass` (one of SweepablePasses) is wanted swept: half of its cache blocks hold what its
	//! reads have touched and the groups of extents `wanted` (PassSearch::CoveredShare) -- read whole as parallel
	//! ranges, it then costs at most twice what its readers want, and spares their probes --, and its groups fit the
	//! samples' cap, so a sweep places every one. May read the pass's tail (CoveredShare). A pass that carries every
	//! allocated extent (`carries_all`) is wanted too where `wanted` (allocated extents, each once) are half its groups
	//! (spec 097 task 10, item 5).
	static bool SweepWanted(const IndexedPass &pass, const std::vector<ExtentId> &wanted);
	//! Spec 097 task 6: the cache blocks the groups of `wanted` lie in that no read of a sweepable pass has touched
	//! (PassSearch::RegionsUnread): what reading them one after another costs in rounds of fetches. May read a pass's
	//! tail.
	uint64_t RegionsUnread(const std::vector<ExtentId> &wanted) const;

private:
	friend PageIndex BuildPageIndex(const std::vector<FamilyStream> &, const PageIndexOptions &);
	friend class SearchedDcmBuilder;
	//! Pass `i`'s position of `extent` when it carries it: a group index, or under trust_layout a
	//! container block's offset (`by_block`). A search that gives up maps the pass by its headers.
	bool FindIn(size_t i, const ExtentId &extent, uint64_t &position, bool &by_block) const;
	//! Pass `i` mapped by its headers, its search given up (under fallback_lock_ inside).
	void FallBack(size_t i) const;
	bool LocateOnce(uint16_t file, uint32_t page, PageLocation &location) const;
	//! LocateOnce in an index over a base: an extent its searched differential should carry (IndexedPass::dcm) and is
	//! not found maps the pass by its headers when the page is `expected`, not left to the base's older copy.
	bool LocateOverlaid(uint16_t file, uint32_t page, PageLocation &location, bool expected) const;
	//! ReadExtent's first try (spec 097 D8): extent `first` of `file` from the chain's block after the one `out` last
	//! read, when that is sure to be its latest copy and its group names it.
	bool ReadNextBlock(uint16_t file, uint32_t first, ExtentCopy &out) const;
	//! Whether the block after the one last read in pass `p` (its index in passes_) may be `extent`'s latest copy with
	//! no search: the index's one family, a searched container pass, no later pass carrying the extent (a later pass
	//! mapped by its headers answers at once; a searched one would search, so false).
	bool NextBlockMayHold(size_t p, const ExtentId &extent) const;
	//! PrefetchExtent's first try, as ReadNextBlock is ReadExtent's.
	bool PrefetchNextBlock(uint16_t file, uint32_t first, PrefetchCursor &cursor) const;
	//! The group of the block a resync located `at` (extent `first` of `file`) into `units` (`next` its chain's next
	//! block), its pass's index in `pass_index`; false when its whole decode refuses it or its pages contradict it --
	//! the pass then mapped by its headers (FallBack), so locating the extent again reads it from the map.
	bool DecodeLocatedGroup(const PageLocation &at, uint16_t file, uint32_t first, std::vector<uint8_t> &units,
							uint64_t *next, size_t &pass_index) const;
	//! Whether `location` is a block of a pass mapped by its headers since: a thread's last location of an extent
	//! (LocateOnce) is then stale.
	bool BlockOfFallenPass(const PageLocation &location) const;
	//! Whether the set of a searched differential has been given up (DcmSet::Refute).
	bool SetRefuted() const;
	//! ReadExtent's decryption of `out`'s units (TDE), each unit's failure kept for its page; with `verify`, each unit
	//! first checked against its checksum as ReadPage checks a page read through a container under strict_layout
	//! (review of #699: the scan reads through ReadExtent).
	void DecryptUnits(ExtentCopy &out, bool verify, uint32_t family, const PageKeys *given) const;

	//! The groups ReadPage decoded last, by their blocks (up to 4 MiB, made as they are read): the pages of an extent
	//! read one at a time -- a recovery's copies, a change listing's, a value's fragments -- decode its block once.
	//! Spec 090 C3: before it each page did, 94 % of a table_changes over a table with a row changed on every page.
	//! Units as stored, a TDE page decrypted in its reader's copy. Shared pointers: a reader copies its unit out after
	//! the lock is released, while another may take the slot.
	struct RecentGroups {
		static constexpr size_t SLOTS = 64;
		struct Group {
			uint32_t family = 0;
			uint64_t block = 0;
			//! The extent whose pages the group was seen to hold when decoded (GroupContradicts): a hit for
			//! another one is none (review of #879: a resync may place two extents at one block).
			uint16_t file = 0;
			uint32_t first = 0;
			std::shared_ptr<const std::vector<uint8_t>> units;
		};
		std::shared_ptr<const std::vector<uint8_t>> Find(uint32_t family, uint64_t block, uint16_t file,
														 uint32_t first) const;
		void Keep(uint32_t family, uint64_t block, uint16_t file, uint32_t first,
				  std::shared_ptr<const std::vector<uint8_t>> units);
		mutable std::mutex lock;
		std::vector<Group> groups;
		size_t next = 0;
		uint64_t decoded = 0;  // groups ReadPage decoded so far
	};

	//! Whether this backup's own GAM (its last copy in its passes, no base's) marks the extent of page `file`:`page`
	//! free: an extent pass 1 did not copy, or one freed since, which a search finds where the pass's order holds.
	//! False for an extent of an allocation page, which is copied whatever the GAM says, and where the GAM is not found
	//! or does not read.
	bool FreeAsCopied(uint16_t file, uint32_t page) const;
	//! FreeAsCopied's GAM bitmaps, by (file << 32) | interval, each read once (empty: not read as one).
	struct CopiedGams {
		std::mutex lock;
		std::unordered_map<uint64_t, std::vector<uint8_t>> bits;
	};
	std::unique_ptr<CopiedGams> gams_;

	std::vector<FamilyStream> families_;
	std::unique_ptr<RecentGroups> recent_;	// as gams_: null in an index moved from, which nothing reads
	//! PageIndexOptions::mapper, for FallBack.
	PassMapper mapper_;
	//! This index among every one made, for the thread's last extent located (LocateOnce).
	uint64_t id_ = 0;
	mutable std::vector<IndexedPass> passes_;
	mutable std::unique_ptr<std::mutex> fallback_lock_;
	//! `page` decrypted in place when the database is TDE (SetPageKey) and the page says it is encrypted,
	//! its header then the server's for a page in clear (E4c). A PageVerifyError names (`file`:`id`), the page
	//! asked for, not the header's claim in the bytes that failed.
	//! First, encrypted or not, the bits TORN_PAGE_DETECTION replaced are put back.
	void DecryptPage(uint8_t *page, uint16_t file, uint32_t id, const PageKeys *given) const;
	//! PageIndexOptions::verify_checksums: `page` (`file`:`id` asked for, PAGE_SIZE bytes), read from family `family`,
	//! checked against its checksum when it is a page that says it has one (not a pad); a PageVerifyError naming it
	//! when it does not verify -- an unreadable page, passed over with a WARNING as a TDE page that does not decrypt
	//! is, refused under fuzzy := 'error' (owner, 2026-12-01; review of #699).
	void VerifyChecksum(const uint8_t *page, uint16_t file, uint32_t id, uint32_t family) const;
	std::shared_ptr<const ContentKey> page_key_;
	std::shared_ptr<const ContentKey> earlier_key_;
	bool earlier_named_ = false;
	uint8_t key_flag_ = 0;	// 0: not known, a page's checksum alone tells
	bool verify_checksums_ = false;
	bool log_extents_ = false;	// a log backup's data section (InLogExtents)
	const PageIndex *base_ = nullptr;
	std::map<uint16_t, Part> file_bases_;
	//! What a page of `file` this index's passes do not carry is read from; null for a full's.
	const PageIndex *BaseOf(uint16_t file) const {
		if (!file_bases_.empty()) {
			auto base = file_bases_.find(file);
			if (base != file_bases_.end()) {
				return base->second.index;
			}
		}
		return base_;
	}
	//! The DEKs such a page is read under where its backup knows none: a file base's own (E13), which may be a
	//! filegroup's backup with no boot page, as a part's; else, this backup a supplier itself, `given`'s for its full.
	const PageKeys *KeysForBase(uint16_t file, const PageKeys *given) const {
		if (!file_bases_.empty()) {
			auto base = file_bases_.find(file);
			if (base != file_bases_.end()) {
				return base->second.keys.get();
			}
		}
		return given && given->base ? given->base.get() : given;
	}
	//! `own`, and those below them, for the pages of `file` in `index`, with `key`, the version's (SetParts).
	//! `known`: the other DEKs the version's backups were opened with.
	static std::shared_ptr<const PageKeys> WithKey(const PageIndex &index, uint16_t file, const PageKeys *own,
												   const std::shared_ptr<const ContentKey> &key,
												   const std::vector<std::shared_ptr<const ContentKey>> &known);
	//! Whether SetParts gives `own` now what it made of `was`, `given`.
	bool SameKeys(const PageKeys *own, const PageKeys *was, const PageKeys &given) const;
	//! The page at `at` as the backup stores it, encrypted when it is. False when its pass is mapped by its headers
	//! now: to be located again.
	bool ReadStored(const PageLocation &at, uint16_t file, uint32_t page, std::vector<uint8_t> &out) const;
	const Part *FindPart(uint16_t file) const {
		if (parts_.empty()) {
			return nullptr;
		}
		auto part = parts_.find(file);
		return part == parts_.end() ? nullptr : &part->second;
	}
	std::map<uint16_t, Part> parts_;
	std::shared_ptr<const ContentKey> part_key_;  // SetParts' `key`
};

//! Spec 097 task 6: the DuckDB layer's automatic sweep of `index`'s sweepable passes that SweepWanted(`wanted`), where
//! it pays (warm-ups pay, the file is remote): true when it swept one. Set once at load. It raises nothing but an
//! interrupt, which its callers let through (WarmUnits: the second review of #736).
typedef bool (*PassSweeper)(const PageIndex &index, const std::vector<ExtentId> &wanted);
void SetPassSweeper(PassSweeper sweeper);
//! The sweeper set (none: nothing swept) asked for `index` and `wanted`: a reader about to fetch the groups of `wanted`
//! -- the open's catalog tables --, or, with none, a statement opening an index read before. True when it swept.
bool SweepWhenWanted(const PageIndex &index, const std::vector<ExtentId> &wanted);

//! Spec 090 C2b (review of #820): every page of every extent `index`'s passes carry -- the eight of each extent,
//! whatever its unit there holds (a page, a pad, a zero unit, a page caught while it was formatted) --, each once a
//! pass: what a log backup's data section stands in for, and a resumed run must not hold state of (D1).
void ForEachMappedPage(const PageIndex &index, const std::function<void(uint16_t file, uint32_t page)> &fn);

//! Every data pass of every family (each MSDA block's MQDA stream), ordered by pass number: a full
//! backup's pass 1 ranked or searched, as `options` and the families say; every other pass by its
//! headers.
PageIndex BuildPageIndex(const std::vector<FamilyStream> &families,
						 const PageIndexOptions &options = PageIndexOptions());
//! One family's index; `full_backup` as PageIndexOptions says.
PageIndex BuildPageIndex(const RandomAccess &stream, const MtfLayout &layout, bool full_backup = false);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
