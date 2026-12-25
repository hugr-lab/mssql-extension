//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_page.hpp
//
// Spec 085 PR 2b, task 11b: one 8 KB page of a backup -- its 96-byte header (spec 085 § Rules: the
// next-page pointer u32 page @16 / u16 file @20, the slot count @22, the page's own id @32 / @36) and
// the allocation unit it names -- and the PageStore that hands out a LIVE page's latest copy with
// that header checked: it names itself, and a live page is never a zero unit. Every reader of
// records (catalog, rows, IAM chains) takes its pages here, so a page the backup carries but the
// database does not use (E2 R3) never reaches one. DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_allocation.hpp"
#include "backup/backup_bytes.hpp"
#include "backup/backup_lsn.hpp"
#include "backup/backup_page_index.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr size_t PAGE_HEADER_SIZE = 96;

//! m_type values the reader names (others are refused by the reader that expects one of these).
enum class PageType : uint8_t {
	Data = 1,
	Index = 2,
	TextMix = 3,
	TextTree = 4,
	Gam = 8,
	Sgam = 9,
	Iam = 10,
	Pfs = 11,
	Boot = 13,
	FileHeader = 15,
	DiffMap = 16,
	BulkMap = 17,
};

//! A 6-byte page pointer: u32 page, u16 file. (0, 0) is none.
struct PagePointer {
	uint32_t page = 0;
	uint16_t file = 0;

	bool IsNull() const {
		return page == 0 && file == 0;
	}
	bool operator==(const PagePointer &o) const {
		return page == o.page && file == o.file;
	}
	std::string ToString() const;
};

//! The 6-byte pointer at `offset` of `reader`.
PagePointer ReadPagePointer(const ByteReader &reader, size_t offset);

struct PageHeader {
	uint8_t version = 0;
	uint8_t type = 0;
	uint8_t type_flags = 0;
	uint8_t level = 0;
	uint16_t flags = 0;
	uint16_t index_id = 0;	// m_indexId: the allocation unit's high part
	PagePointer prev;
	uint16_t fixed_length = 0;	// pminlen
	PagePointer next;
	uint16_t slot_count = 0;
	uint32_t object_id = 0;	 // m_objId: the allocation unit's low part
	uint16_t free_count = 0;
	uint16_t free_data = 0;
	PagePointer page_id;
	Lsn lsn;  // m_lsn @40: the last log record that changed the page
	uint16_t ghost_count = 0;

	//! The allocation unit the header names: m_indexId << 48 | m_objId << 16.
	uint64_t AllocationUnit() const {
		return (static_cast<uint64_t>(index_id) << 48) | (static_cast<uint64_t>(object_id) << 16);
	}
};

//! The header of the 8 KB page at `page` (PAGE_SIZE bytes).
PageHeader ReadPageHeader(const uint8_t *page);

class PageStore;
class UndoneTransactions;

//! A live page's latest copy, with its header.
struct Page {
	//! PAGE_SIZE; more only of a page the change functions put in its state's rows (PutInState), whose earlier versions
	//! no longer fit 8 KB: laid out as a page is, the slot array at its end.
	std::vector<uint8_t> bytes;
	PageHeader header;
	//! The store it was read from, when that store's state undoes transactions whose rows are still on its pages
	//! (PageStore::UseUndone): what its records are resolved by (backup_versions.hpp's PageVersions). Null otherwise.
	const PageStore *versions = nullptr;
	//! The first places of rows moved within their heap whose record here does not name it: PutInState's, of a moved
	//! row whose delete was undone, rebuilt from a version of before the move.
	struct MovedRow {
		uint16_t slot = 0;
		PagePointer home;
		uint16_t home_slot = 0;
	};
	std::vector<MovedRow> moved;
	//! Where the row of `slot` was first, into `at` and `at_slot`, when `moved` holds it.
	void FirstPlace(uint16_t slot, PagePointer &at, uint16_t &at_slot) const {
		for (const auto &m : moved) {
			if (m.slot == slot) {
				at = m.home;
				at_slot = m.home_slot;
				return;
			}
		}
	}
};

//! What the backup holds of a page.
enum class PageState : uint8_t {
	NotLive,  // the database does not use it (E2 R3)
	Present,  // live, its latest copy read and checked
	//! Live, and its latest copy is a zero unit in a backup with a later pass (one that ran under
	//! changes; in a one-pass backup such a copy is refused, not Pending): the page became live while the backup ran,
	//! and its content is in the backup's log tail only (RESTORE writes the whole frame and redoes it from the log).
	//! Measured on the load fixture's full, a page of its pass 2; BusinessCentral.DbReader's PROVENANCE ("MQDA region
	//! 2") alike. Readable once spec 090 replays the tail.
	Pending,
};

class PageStore;

//! A Pending page met by a reader that needs it: a FormatError a caller can tell apart, to name the objects whose
//! rows the page may hold rather than fail the whole call (spec 085 D13).
class PendingPageError : public FormatError {
public:
	PendingPageError(const std::string &message, const PageStore *store_) : FormatError(message), store(store_) {}
	//! The page store that met the page (PageStore::Read; a rethrow passes it on): a reader of two backups' pages --
	//! the change listing's two states, whose page numbers are alike -- tells by it which backup the page is of (review
	//! of #607).
	const PageStore *store;
};

//! A TDE page that does not verify after its decryption (PageVerifyError, rethrown by PageStore with the store):
//! passed over as a Pending page is -- its rows (or a value stored off row on it, NULL) not read, said with one
//! WARNING a scan under 'warn' and 'ignore' alike (it is no fuzziness), the read refused under 'error' -- so the
//! rest of the table is read (owner, 2026-11-28: read the utmost a backup holds; review of
//! #670). The readers word it by its own message.
class UnreadablePageError : public PendingPageError {
public:
	UnreadablePageError(const std::string &message, const PageStore *store_) : PendingPageError(message, store_) {}
};

//! A FILESTREAM value whose file is not read (spec 101 E8): the backups do not carry it whole, or it is longer than a
//! value holds. It lies on no page, so nothing but this value is in doubt.
class UnreadableFileError : public UnreadablePageError {
public:
	explicit UnreadableFileError(const std::string &message) : UnreadablePageError(message, nullptr) {}
};

//! A page of a data file the backup leaves out (spec 101 E11: a partial, file or filegroup backup). No page the backup
//! holds is in doubt: a value stored off row there is alone not read, as an UnreadableFileError's.
class LeftOutPageError : public UnreadablePageError {
public:
	LeftOutPageError(const std::string &message, const PageStore *store_) : UnreadablePageError(message, store_) {}
};

//! A value stored off row met on a Pending page by a stager that does not read it as NULL (fuzzy :=
//! 'error'): told apart from a Pending page met elsewhere (an IAM page), whose refusal is worded otherwise.
class PendingValueError : public PendingPageError {
public:
	PendingValueError(const std::string &message, const PageStore *store_, bool file_ = false)
		: PendingPageError(message, store_), file(file_) {}
	bool file;	// an UnreadableFileError's or a LeftOutPageError's: no page is in doubt
};

//! A live page with no copy of its own in a backup of one data pass: SQL Server 2017 under writes copies
//! the data once, no later pass copies what changed (measured in the oracle lane), and a page taken into
//! use while it ran is copied as a zero unit, caught being formatted (7 bytes set, its own id among them,
//! the rest zeros, measured; one naming another page is a misplaced copy, refused), or -- in an extent
//! taken into use past the data the pass copies -- found as a pad unit, or not found at all. Pending when
//! the backup's log tail formats the page (FormattedInTail), which only a reader holding the tail can
//! tell -- the scan asks it; else a locator's or a short backup's fault, refused.
class ZeroCopyError : public FormatError {
public:
	ZeroCopyError(const std::string &message, const PagePointer &page_, const PageStore *store_)
		: FormatError(message), page(page_), store(store_) {}
	PagePointer page;
	//! The page store whose copy it is: the backup whose log tail is to be asked (review of #607).
	const PageStore *store;
};

//! Spec 090 D11 step 1.5b: recovered pages kept elsewhere than in RecoveredPages::pages -- a recovered table's, in
//! DuckDB's buffer-managed memory (SpilledPages) --, read through this.
class PageSource {
public:
	virtual ~PageSource() {}
	//! Page `key`'s bytes (PAGE_SIZE) into `out`; false, `out` untouched, when the source has no such page.
	virtual bool PageBytes(uint64_t key, std::vector<uint8_t> &out) const = 0;
	//! Whether the source has page `key`, nothing read.
	virtual bool HoldsPage(uint64_t key) const = 0;
};

//! Spec 090 restore mode: the pages recovery rebuilt (8 KB each) and the allocation its PFS bytes changed, by page
//! (file << 32 | page). A page store given them answers from them before the copies (D8: rebuilt pages are page
//! sources like any other).
struct RecoveredPages {
	std::unordered_map<uint64_t, std::vector<uint8_t>> pages;
	std::unordered_map<uint64_t, bool> allocated;
	//! The unit each page the tail laid out or recovery changed belongs to at LastLSN (RecoveredState::owner).
	std::unordered_map<uint64_t, uint64_t> owner;
	//! The pages the tail laid out for no rows (RecoveredState::rowless).
	std::unordered_set<uint64_t> rowless;
	//! The pages the tail laid out for each recovered unit's rows, by allocation unit (RecoveredState::formatted).
	std::unordered_map<uint64_t, std::vector<PagePointer>> formatted;
	//! The IAM pages the tail laid out and recovery could not make (RecoveredState::laid_out_iam): Pending, their
	//! copies another page's.
	std::unordered_set<uint64_t> laid_out;
	//! The LSN of each page's last FORMAT_PAGE in the tail (RecoveredState::laid_out_at): a copy older than it is an
	//! earlier use's page, Pending where no state is recovered (CheckCopy).
	std::unordered_map<uint64_t, Lsn> laid_out_at;
	//! The units of the catalog tables pass 1 could not recover (a unit failed, or a guarded one whose rows the tail
	//! changed; spec 090 PR 2, review): where the DDL guard covers the table, read as copied (`as_copied`: a page laid
	//! out after its copy passed over, as the copy's catalog is read); any other refused where the final catalog
	//! reads it (`unrecovered`, unit -> why), every unit of its table, rather than mixed into it.
	std::unordered_set<uint64_t> as_copied;
	std::map<uint64_t, std::string> unrecovered;
	//! Spec 090 D11: one table's pages lie over the catalog's (`base`, kept alive by its owner): a page and a unit's
	//! laid-out pages are looked up here first, then there; the allocation, the layouts and the catalog's verdicts are
	//! the base's (Meta).
	const RecoveredPages *base = nullptr;
	//! Step 1.5b: a table's pages in DuckDB's buffer-managed memory (`pages` empty), asked after `pages`.
	std::shared_ptr<const PageSource> source;

	static uint64_t Key(uint16_t file, uint32_t page) {
		return (static_cast<uint64_t>(file) << 32) | page;
	}
	//! The allocation, the layouts and the catalog's verdicts: the base's when there is one.
	const RecoveredPages &Meta() const {
		return base ? *base : *this;
	}
	//! Page `key`'s recovered bytes into `out`, here (kept, or in the source) or in the base; false, `out` untouched,
	//! when none holds it.
	bool PageBytes(uint64_t key, std::vector<uint8_t> &out) const {
		if (BaseHasIt(key)) {
			return base->PageBytes(key, out);
		}
		auto p = pages.find(key);
		if (p != pages.end()) {
			out = p->second;
			return true;
		}
		if (source && source->PageBytes(key, out)) {
			return true;
		}
		return base && base->PageBytes(key, out);
	}
	//! Whether page `key` is the base's although the table's redo may hold it too: a page of the table's rows, freed in
	//! the tail and laid out again for no rows -- as its IAM page, by SHRINKFILE (measured on 2017), or as an index's
	//! interior page. The table's state of it is of the earlier use, its rows elsewhere by now, whether the base holds
	//! a state of the later one or not (review of the follow-up of #894): with none, its copy is read, Pending when
	//! older than the layout, and a page of no rows is passed over.
	bool BaseHasIt(uint64_t key) const {
		return base && base->rowless.count(key);
	}
	//! Whether page `key` is recovered here (kept, or in the source) or in the base: PageBytes with no copy made
	//! (review of #811: a page compared by membership alone).
	bool Holds(uint64_t key) const {
		if (BaseHasIt(key)) {
			return base->Holds(key);
		}
		return pages.count(key) || (source && source->HoldsPage(key)) || (base && base->Holds(key));
	}
	//! Whether recovery rewrote page `key`: it holds a state of it, or laid it out for no rows and holds none.
	bool Rewrote(uint64_t key) const {
		return BaseHasIt(key) || Holds(key);
	}
	//! The pages the tail laid out for unit `unit`, here or in the base; null when none.
	const std::vector<PagePointer> *Formatted(uint64_t unit) const {
		auto f = formatted.find(unit);
		if (f != formatted.end()) {
			return &f->second;
		}
		return base ? base->Formatted(unit) : nullptr;
	}
};

class PageStore {
public:
	//! Pages located by `index`, alive as `allocation` says; both are kept by reference. With `recovered` (kept by
	//! reference too), a page it rebuilt is read from it and a page whose PFS byte it changed is live as it says.
	PageStore(const PageIndex &index, const AllocationMap &allocation, const RecoveredPages *recovered = nullptr);
	//! A file of filegroup `filegroup_id` the backup leaves out, else null.
	const AllocationMap::LeftOutFile *LeftOutOfFilegroup(uint32_t filegroup_id) const {
		return allocation_.LeftOutOfFilegroup(filegroup_id);
	}
	//! The FILESTREAM containers the backup leaves out.
	const std::vector<AllocationMap::LeftOutFile> &ContainersLeftOut() const {
		return allocation_.ContainersLeftOut();
	}
	//! Data file `file` when the backup leaves it out, else null (AllocationMap::LeftOut).
	const AllocationMap::LeftOutFile *LeftOut(uint16_t file) const {
		return allocation_.LeftOut(file);
	}
	//! Where its pages are located (spec 097 task 6: a reader of many tables asks whether to sweep it).
	const PageIndex &Index() const {
		return index_;
	}
	PageStore(PageIndex &&, const AllocationMap &) = delete;
	PageStore(const PageIndex &, AllocationMap &&) = delete;

	//! Page `page` of file `file` when it is live (E2 R3; an allocation page always is): its latest
	//! copy, its header read and checked -- version 1, not a pad, and the page's own id. False
	//! when the page is not live. A live page whose copy the backup lacks, is a pad or no page, a Pending one
	//! (a zero unit in its place beside a later pass; a PendingPageError), or a header naming another page is
	//! a FormatError naming the page: a ZeroCopyError when the copy is none of the page's own in a backup of
	//! one data pass (its class comment).
	bool Read(uint16_t file, uint32_t page, Page &out) const;
	//! Read, with a Pending page (live, its copy a zero unit) answered as such instead of refused. `out` is
	//! written only for Present and Pending: a page that is not live leaves it as it was.
	PageState Fetch(uint16_t file, uint32_t page, Page &out) const;
	//! Spec 090: Fetch whatever the page's allocation as copied -- the copy of a page the tail frees and its open or
	//! rolled-back transaction gives back (an open TRUNCATE's IAM page), which recovery redoes and undoes over. A page
	//! the backup carries no copy of its own of is as Fetch answers it.
	PageState FetchAsCopied(uint16_t file, uint32_t page, Page &out) const;
	//! Fetch for recovery's redo (spec 101 E16). An extent a log backup carries was changed by an operation that logged
	//! no page of it, and of a file's PFS pages the log backup carries the first alone: past 8,088 pages the older PFS
	//! copy says nothing of the extent's pages. Such a page is given as copied; whether it is in use at the end the
	//! log's PFS records tell recovery. One whose PFS page is in no backup (AllocationMap::HoldsPfsOf) is Pending, not
	//! "not live": a page the log changes and says nothing more of is then one recovery lacks, never one passed over.
	PageState FetchForRedo(uint16_t file, uint32_t page, Page &out) const;
	//! Read, with a page that is not live a FormatError too, naming `what` (the reader that needed it).
	void ReadLive(uint16_t file, uint32_t page, Page &out, const char *what) const;
	//! Spec 097 D8: the extent holding page `page` of `file`, read once (PageIndex::ReadExtent) into `out` when the
	//! page is live; false, nothing read and `out` as it was, when it is not (it answers NotLive). Over a recovered
	//! store an extent whose live pages are all recovered is not read: `out` names it and holds no copy.
	bool LoadExtent(uint16_t file, uint32_t page, ExtentCopy &out) const;
	//! Spec 097 task 4 part 2: what LoadExtent would read for page `page`, read ahead of it through the file layer and
	//! not decoded (PageIndex::PrefetchExtent), when the page is live; false, nothing read, when it is not. Its reads
	//! are direct (DirectReads): no read-ahead window of the calling thread's is filled. An extent LoadExtent does not
	//! read (all its live pages recovered) is not read ahead either: true.
	bool PrefetchExtent(uint16_t file, uint32_t page, PrefetchCursor &cursor) const;
	//! Fetch and Read of page `page` of the extent `extent` holds (LoadExtent): the same checks, the same answers,
	//! with no read.
	PageState FetchIn(const ExtentCopy &extent, uint32_t page, Page &out) const;
	bool ReadIn(const ExtentCopy &extent, uint32_t page, Page &out) const;
	//! The most pages the backup carries (PageIndex::PageCapacity).
	uint64_t PageCapacity() const {
		return index_.PageCapacity();
	}

	//! Spec 090: the recovered pages this store reads first (null for a backup's copies as they are).
	const RecoveredPages *Recovered() const {
		return recovered_;
	}
	//! Spec 090 C2a: this store reads a log version's copies -- its base's pages, the data sections of its path's log
	//! backups over them (a BULK_LOGGED window's extents) -- and its allocation as they are: set by OpenBackupPages
	//! before the store is shared. Those sections can carry allocation pages (PFS, GAM: extent 0) newer than a data
	//! page's copy, so a live page whose copy is a zero unit, a pad or none is one a log backup of the path laid out,
	//! which only recovery holds: Pending here, never a ZeroCopyError. So the base of one some of whose files are of
	//! other times (spec 101 E15). Over recovered pages (a recovered store, made
	//! without it) such a page is checked as any other.
	void MarkLogVersionCopy() {
		log_version_copy_ = true;
	}
	bool LogVersionCopy() const {
		return log_version_copy_ && !recovered_;
	}

	//! Accelerated database recovery: the transactions whose rows are on the pages and not the database's
	//! (backup_versions.hpp), kept by reference; none when `undone` is null or empty. Set before the store is shared.
	void UseUndone(const UndoneTransactions *undone);
	//! The database keeps row versions (UseUndone was given a list, an empty one too): a row an aborted transaction
	//! moved may lie in another form than before, whether or not that transaction is still named.
	bool RowVersions() const {
		return row_versions_;
	}
	void NoteRowVersions() {
		row_versions_ = true;
	}
	const UndoneTransactions *Undone() const {
		return undone_;
	}
	//! Whether page `file`:`page` as copied may hold row versions (AllocationMap::HoldsVersions): not to be asked of a
	//! page recovery rebuilt, whose own records say.
	bool CopyHoldsVersions(uint16_t file, uint32_t page) const {
		return allocation_.HoldsVersions(file, page);
	}
	//! A row read as its page has it because its version was not found, or every row so because the aborted
	//! transactions are not known: the first reason is kept, for the reader to say. Thread-safe.
	void NoteUnresolved(const std::string &why) const;
	std::string Unresolved() const;

private:
	//! Whether the backup has a data pass after the first (one that ran under changes, 2019 and later).
	bool HasLaterPass() const;
	//! A live page `want` the backup has no copy of, or a pad for: a ZeroCopyError in a backup of one data
	//! pass (the tail decides), else a FormatError -- a later pass copies such a page.
	[[noreturn]] void ThrowUncopied(const PagePointer &want, const std::string &message) const;
	//! A version-0 copy of live page `want` that is Pending: the backup has a pass after the first,
	//! and the copy is all zeros or names `want`.
	bool IsPendingCopy(const PagePointer &want, const Page &copy) const;
	//! Fetch's checks of live page `want`'s copy (`copied`: whether the backup carries one), its bytes in `out`.
	PageState CheckCopy(const PagePointer &want, bool copied, Page &out) const;

	//! Live as the recovered PFS bytes say, else as the allocation map does.
	bool IsLive(uint16_t file, uint32_t page) const;
	//! Whether every live page of the extent at `first` is among the recovered pages (over a recovered store).
	bool AllRecovered(uint16_t file, uint32_t first) const;
	//! The recovered page `file`:`page` into `out` (its header read); false when recovery did not rebuild it.
	bool FromRecovered(uint16_t file, uint32_t page, Page &out) const;

	//! A pending page's error: the log version's path, or the backup's tail.
	[[noreturn]] void ThrowPending(const PagePointer &p) const;

	const PageIndex &index_;
	//! A LeftOutPageError when `file` is a data file the backup leaves out (AllocationMap::LeaveOut).
	void CheckLeftOut(uint16_t file, uint32_t page) const;

	const AllocationMap &allocation_;
	const RecoveredPages *recovered_;
	bool log_version_copy_ = false;
	const UndoneTransactions *undone_ = nullptr;
	bool row_versions_ = false;
	mutable std::mutex unresolved_lock_;
	mutable std::string unresolved_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
