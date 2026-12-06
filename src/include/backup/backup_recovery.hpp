//===----------------------------------------------------------------------===//
//                         mssql extension
//
// backup/backup_recovery.hpp
//
// Spec 090 restore mode: a backup's own log tail redone over its page copies, then the transactions open at its
// LastLSN undone (D1), so the pages are what RESTORE ... WITH RECOVERY gives. E6's prototype (wal.py) ported: the
// page-state model (D8), redo of the seven row operations and the PFS byte on user tables' base rowsets (D2), undo
// of heap and LOB pages physically and of clustered pages by key (§ Rules). DuckDB-free: the opened backup runs it
// and reserves what it holds (D17).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_log_map.hpp"
#include "backup/backup_log_tail.hpp"
#include "backup/backup_lsn.hpp"
#include "backup/backup_page.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

constexpr size_t RECOVERED_HEADER_BYTES = 96;
//! The most slots a page's slot array holds (two bytes each after the header): a record naming a slot past it is
//! refused, so a damaged tail cannot make a page of 65,536 slots.
constexpr size_t RECOVERED_MAX_SLOTS = (8192 - 96) / 2;

//! Spec 090 D8: a page under recovery -- its 96-byte header and its slots' records, an empty string an empty slot
//! (no record is empty). Records need not fit the page while recovery runs (a split's insert lands before its
//! delete); the page rendered at the end must.
struct RecoveredPage {
	PagePointer id;
	std::array<uint8_t, RECOVERED_HEADER_BYTES> header{};
	std::vector<std::string> slots;
	Lsn lsn;
	uint64_t allocation_unit = 0;
	//! Laid out by a FORMAT_PAGE of the tail (not a copy's page).
	bool formatted = false;

	//! The page as `copy` holds it: each slot's record cut at its stored length (StoredRecordLength); a freed slot
	//! or one whose record cannot be read an empty slot.
	static RecoveredPage FromCopy(const Page &copy);
	//! An empty page of `unit` as FORMAT_PAGE lays it out: `type` 1 data, 3 TEXT_MIX, 4 TEXT_TREE.
	static RecoveredPage Formatted(const PagePointer &id, uint64_t unit, uint8_t type, const Lsn &lsn);
	//! The 8 KB page (PAGE_SIZE bytes into `out`): the header with its slot count, free counts and LSN set, the
	//! records packed after it in slot order, the slot array at the end. False when the records do not fit.
	bool Render(std::vector<uint8_t> &out) const;
	//! The bytes it holds (for the reservation).
	uint64_t MemoryBytes() const;
};

//! The length of the record at `offset` of the 8 KB page `page` (`slot_count` slots), as stored: 9 for a forwarding
//! stub, a blob fragment's own u16 at +2, a FixedVar record's end (its version tag included); 0 when it cannot be
//! read.
uint16_t StoredRecordLength(const uint8_t *page, uint16_t slot_count, uint16_t offset);

//! What recovery knows of an allocation unit of a user table's base rowset (spec 090 D2): its kind and, clustered,
//! its key as undo matches it.
struct RecoveryUnit {
	enum class Kind : uint8_t { Heap, Clustered, Lob };
	Kind kind = Kind::Heap;
	//! The clustering key's columns as byte ranges of a record (offset, length), in key order: undo finds a row by
	//! them. Empty when the key has a column of no fixed offset (a variable-length or uniquifier column): undo by
	//! key is then not done, and an open transaction that changed the unit's rows makes it unrecoverable.
	std::vector<std::pair<uint16_t, uint16_t>> key;
	//! False when a key column is nullable: the key still tells redo a row re-inserted over its own ghost at the same
	//! slot, but undo does not look rows up by it (a NULL's bytes are a value's too; review of #724).
	bool undo_by_key = true;
	//! Each key column's kind for ordering a row re-inserted where its ghost is gone: 's' a signed little-endian
	//! integer, 'u' an unsigned one, 'b' bytes compared as they are, '?' not ordered (the re-insert refused).
	std::string key_order;
	//! For errors and the unrecoverable reasons: schema.table.
	std::string table;
	//! Its table's object id and its rowset's id: what a catalog row the tail changes names it by (DefiningUnit).
	int32_t object_id = 0;
	uint64_t rowset_id = 0;
};

//! A unit of a catalog base table whose rows say how a user table is stored (spec 090's guard "DDL in the tail": a
//! TRUNCATE, an index rebuild or an ALTER changes them, and redo of the catalog is not built). Which id its clustered
//! key leads with, and the bytes of its rows that a tail of plain DML may still change (counters, a modify date).
struct DefiningUnit {
	//! AllocationUnit: sysallocunits' auid; Rowset: sysrowsets' rowsetid, sysrscols' rsid; Object: sysschobjs' and
	//! syscolpars' id; ObjectIndex: sysidxstats' and sysiscols' id and index id (an index id above 1 names a
	//! nonclustered index or statistics, which the reader does not read).
	enum class Id : uint8_t { AllocationUnit, Rowset, Object, ObjectIndex };
	Id id = Id::Object;
	std::string table;
	//! A MODIFY_ROW whose bytes lie in [ignored_from, ignored_to) of the record changes nothing the reader reads.
	uint16_t ignored_from = 0;
	uint16_t ignored_to = 0;
	//! A row the tail inserts whose key names no unit of the plan (a rowset or a unit made in the tail) names its
	//! table by its owner (review of #724: a partition function's SPLIT, measured on 2025, inserts a sysrowsets and a
	//! sysallocunits row and changes no row of an existing id): the owner's offset in the row, 0 for none --
	//! sysrowsets' idmajor (an object id, idminor the index id after it), sysallocunits' ownerid (a rowset id).
	uint16_t owner_at = 0;
	Id owner = Id::Object;
};

//! What restore mode recovers of a backup's catalog model (spec 090 D2), and what it guards.
struct RecoveryPlan {
	//! Every base-rowset unit -- in-row, LOB, row-overflow -- of the user tables and indexed views a rowstore holds
	//! uncompressed, a clustered one's key read from its partition's layout.
	std::map<uint64_t, RecoveryUnit> units;
	//! The catalog base tables' units whose rows a DDL changes, by auid.
	std::map<uint64_t, DefiningUnit> defining;
	//! The units of the other tables, each with why its table is not recovered (D7's guards: ROW / PAGE compression,
	//! a clustered columnstore, a layout the reader cannot decode).
	std::map<uint64_t, std::string> guarded;
	//! The IAM pages' bits redone and undone too (SET_BITS in LCX_IAM, any unit's): pass 1, the catalog's (PR 2).
	bool allocation = false;
};

//! Spec 090 D11 step 1.4: one change recovery made to a page, as replaying it makes it again: the record at `lsn`
//! redone over the page, or an undo of it resolved onto this page and slot (a row a split moved is undone where it
//! lies, not where its record logged it).
struct PageStep {
	enum class Kind : uint8_t {
		//! The record redone (RedoRowRecord).
		Redo,
		//! A heap's or a LOB page's record undone from its images (UndoRowRecord).
		UndoPhysical,
		//! The row in `slot` removed: a clustered unit's inserted row (no record read).
		UndoErase,
		//! `slot` given the record's before image: a clustered unit's deleted row, over its ghost.
		UndoSet,
		//! The record's before image inserted at `slot`: a clustered unit's deleted row whose ghost is gone.
		UndoInsert,
		//! The record's change of the row in `slot` reverted: a clustered unit's MODIFY_ROW or MODIFY_COLUMNS.
		UndoModify
	};
	Lsn lsn;
	uint16_t slot = 0;
	Kind kind = Kind::Redo;
};

//! Spec 090 D11 step 1.4: a recovered page kept as navigation -- what it is made from and the changes over it, in the
//! order recovery made them --, never as its bytes: a scan makes it again (ReplayPage).
struct PageRecipe {
	PagePointer id;
	uint64_t unit = 0;
	//! Made from its copy; else laid out in the tail (an empty page of `unit` until its first step, a FORMAT_PAGE).
	bool from_copy = false;
	std::vector<PageStep> steps;

	uint64_t MemoryBytes() const {
		return sizeof(*this) + 32 + steps.capacity() * sizeof(PageStep);
	}
};

//! What recovering a backup's own tail produced (restore mode).
struct RecoveredState {
	//! The pages redo or undo changed, by PageKey.
	std::unordered_map<uint64_t, RecoveredPage> pages;
	//! Spec 090 D11 step 1.4 (RecoveryContext::recipes): how each of `pages` is made again, by PageKey.
	std::unordered_map<uint64_t, PageRecipe> recipes;
	//! The PFS allocation bit (0x40) of each page whose PFS byte the tail changed, by PageKey.
	std::unordered_map<uint64_t, bool> allocated;
	//! The pages FORMAT_PAGE laid out in the tail for a recovered unit's rows, by allocation unit, whether the copy
	//! already holds them or not: they need not be on the unit's IAM chain as read (it stops at an IAM page the tail
	//! laid out, laid_out_iam).
	std::unordered_map<uint64_t, std::vector<PagePointer>> formatted;
	//! The unit each page FORMAT_PAGE laid out in the tail belongs to at LastLSN (the last one's), any unit's: a page
	//! a unit's IAM chain as copied lists that the tail gave to another is not that unit's any more.
	std::unordered_map<uint64_t, uint64_t> owner;
	//! The LSN of each such page's last FORMAT_PAGE (RecoveredPages::laid_out_at).
	std::unordered_map<uint64_t, Lsn> laid_out_at;
	//! The pages whose last FORMAT_PAGE laid them out for no rows -- an index's interior or nonclustered leaf page, an
	//! IAM page --, by PageKey: a recovered table's scan passes over such a page it has no state of (review of #724).
	std::unordered_set<uint64_t> rowless;
	//! The IAM pages the tail laid out after their copies, by PageKey (pass 1): a FORMAT_PAGE of an IAM page carries
	//! no image (the server lays it out from nothing, measured on 2025), so its copy, when there is one, is the page
	//! of an earlier use -- never redone over; the IAM chain stops before it, its unit's pages there laid out in the
	//! tail too.
	std::unordered_set<uint64_t> laid_out_iam;
	//! The guarded units (RecoveryPlan::guarded) whose rows the tail changed: a catalog table pass 1 does not recover
	//! is exact as copied only without them (review of PR 2: 2017's syscsrowgroups is compressed).
	std::unordered_set<uint64_t> changed_guarded;
	//! The units recovery could not make exact, each with why: their tables are `unrecoverable` (D7).
	std::map<uint64_t, std::string> unrecoverable;
	uint64_t redone = 0;
	uint64_t undone = 0;
	size_t open_transactions = 0;

	static uint64_t PageKey(uint16_t file, uint32_t page) {
		return (static_cast<uint64_t>(file) << 32) | page;
	}
	uint64_t MemoryBytes() const;
};

//! The units of the catalog base tables whose rows say how a table is stored (RecoveryPlan::defining): the DDL
//! guard's, PlanRecovery's. A catalog unit pass 1 cannot recover is read as copied only when it is one of them.
std::map<uint64_t, DefiningUnit> PlanDefining(const CatalogModel &model);
//! The plan of restore mode's rows for the backup whose catalog `model` is (the final catalog's: each table recovered
//! alone from it, spec 090 D11).
RecoveryPlan PlanRecovery(const CatalogModel &model);
//! Pass 1 of restore mode (spec 090 PR 2, D10): the catalog -- every system base table `model` (the copy's) holds,
//! keyed as a user table is -- and the IAM pages' bits, so the final catalog can be read over what it recovers.
RecoveryPlan PlanCatalogRecovery(const CatalogModel &model);

//! Redo of one row record of a tail over the page under recovery `page` of `unit` (spec 090 D2), as RecoverTail
//! applies it: a FORMAT_PAGE (the page laid out empty, or from the image it carries), INSERT_ROWS, DELETE_ROWS,
//! MODIFY_ROW, MODIFY_COLUMNS, DELETE_SPLIT, EXPUNGE_ROWS. A FormatError when it cannot be applied. The record's page,
//! unit and LSN are not checked here (RecoverTail's part). For tests and fuzz_backup_recovery.
void RedoRowRecord(RecoveredPage &page, const LogRecord &r, const RecoveryUnit &unit);
//! Undo of one row record of a heap's or a LOB unit's page from its logged images (spec 090 § Rules: physical), as
//! RecoverTail undoes an open transaction's. A FormatError when it cannot be applied.
void UndoRowRecord(RecoveredPage &page, const LogRecord &r);

//! The backup's LSNs its tail is read between (its BackupSetHeader's): FirstLSN, LastLSN, CheckpointLSN.
struct TailBounds {
	Lsn first;
	Lsn last;
	Lsn checkpoint;
};

//! Restore mode (spec 090 D1): every record of the tail before `bounds.last` that changes a row of a unit of
//! `plan.units` redone over the page copies `store` holds (one at most as new as the copy is passed over), then the
//! row operations of the transactions open at LastLSN undone newest first, those a compensation record already undid
//! passed over (ARIES). A record that cannot be applied makes its unit unrecoverable, with why, and so does a row of
//! `plan.defining` the tail changes that names the unit's table (DDL in the tail); recovery of the others goes on. A
//! tail not read whole -- with no record at its CheckpointLSN, or ending short of the record LastLSN follows, as
//! SummarizeLogTail refuses it -- is a FormatError. `grow` is called with the bytes the state holds as it grows (the
//! caller reserves them, and may throw to end it).
RecoveredState RecoverTail(const PageStore &store, LogTailCursor &cursor, const TailBounds &bounds,
						   const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow);

//! The records of a tail one at a time, false after the last (a LogTailCursor's Next; a test's own).
typedef std::function<bool(LogRecord &record)> LogRecordSource;
//! A page's copy as a PageStore's Fetch gives it -- or, `whatever_allocated`, its FetchAsCopied (pass 1's IAM pages: an
//! IAM page a TRUNCATE frees is given back by its rollback) -- (a test's own): a FormatError is taken as a page with no
//! copy.
typedef std::function<PageState(uint16_t file, uint32_t page, Page &out, bool whatever_allocated)> PageFetch;
//! RecoverTail over any source of records and pages: what it runs, and what the unit tests and
//! fuzz_backup_recovery drive with built records and pages (review of #724: Run, the undo, the guards).
//! Spec 090 D11: what recovery takes from a tail's log map when the records come through it (MapRecordCursor) rather
//! than as the whole tail in log order: the transactions' outcomes (no BEGIN or COMMIT among the records read), each
//! page's last layout (every unit's), and the tail's wholeness, checked by the map's own pass.
struct RecoveryContext {
	const LogMap *map = nullptr;
	//! The PFS bits pass 1 recovered, by page, whole and after its undo: what a table's recovery -- which reads only
	//! its own units' PFS records -- takes a page's allocation at LastLSN from first.
	const std::unordered_map<uint64_t, bool> *allocated = nullptr;
	//! Step 1.4: each page's recipe kept beside its state (RecoveredState::recipes), for a scan to make it again. Not
	//! for pass 1, whose IAM pages are kept as they are.
	bool recipes = false;
};
RecoveredState RecoverRecords(const LogRecordSource &next, const PageFetch &fetch, const TailBounds &bounds,
							  const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow,
							  const RecoveryContext *context = nullptr);

//! The record at an LSN of the tail read again into `out` (a LogBlockCache's RecordAt), its bytes valid while `hold`
//! is kept. A FormatError when the tail has no record there.
typedef std::function<void(const Lsn &lsn, LogRecord &out, std::shared_ptr<const void> &hold)> RecordAtLsn;
//! Spec 090 D11 step 1.4: the page `recipe` names made again -- its copy (through `fetch`, as recovery read it) or an
//! empty page of its unit, then each step in order, the records read again through `record_at` -- and rendered into
//! `out` (PAGE_SIZE bytes): what recovery's own state of it rendered. `units` is the plan's (a page laid out again
//! in the tail for another unit of the same table redoes that unit's records). A FormatError when the copy is not
//! there, a record is not, or a step does not apply.
void ReplayPage(const PageRecipe &recipe, const PageFetch &fetch, const RecordAtLsn &record_at,
				const std::map<uint64_t, RecoveryUnit> &units, std::vector<uint8_t> &out);

//! Spec 090 D11 step 1.4: a recovered table's pages as their recipes, each made again when a scan reads it (ReplayPage)
//! -- its copy through `fetch`, its records through `blocks` --, the source of the table's RecoveredPages. Safe for
//! concurrent reads.
class RecipePages : public PageSource {
public:
	RecipePages(std::unordered_map<uint64_t, PageRecipe> recipes, std::map<uint64_t, RecoveryUnit> units,
				PageFetch fetch, std::shared_ptr<const LogBlockCache> blocks);
	bool PageBytes(uint64_t key, std::vector<uint8_t> &out) const override;
	size_t Count() const {
		return recipes_.size();
	}
	//! What it holds: the recipes, the units; the block cache's capacity is its owner's to count.
	uint64_t MemoryBytes() const;

private:
	std::unordered_map<uint64_t, PageRecipe> recipes_;
	std::map<uint64_t, RecoveryUnit> units_;
	PageFetch fetch_;
	std::shared_ptr<const LogBlockCache> blocks_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
