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
//! Spec 090 C4 (D12): the allocation unit the boot page's records name (object 99, index 0; measured on 2022 and on the
//! chain fixture), and the allocation pages' records too (PFS, GAM, SGAM, the differential map, the file header). Pass
//! 1 plans it (PlanCatalogRecovery) for the boot page's row alone (IsBootPageRecord).
constexpr uint64_t BOOT_PAGE_UNIT = 99ull << 16;
//! Spec 090 C4 (D12's census): what the redo does with a record of a unit it recovers, by the record's operation and
//! context (and its page: the boot page's). `Redone`: applied to its page (D2's row operations on the rows' contexts,
//! D12's bulk operation page and page headers); `Pfs` / `Iam`: a PFS byte, an IAM page's bits, redone for every unit
//! (allocation); `BootPage`: the boot page's row, redone as a heap's (IsBootPageRecord, when pass 1 plans it);
//! `Refused`: an operation of unknown effect on the unit's rows, or a row operation in a context of unknown effect --
//! its unit unrecoverable, by name (§ Guards); `Ignored`: passed over, nothing recovery reads a table's rows from (a
//! transaction's, a checkpoint's, an index's interior, the allocation maps the liveness rule does not read, an IAM
//! page's rows rewritten whole: a unit's pages come from those the tail laid out and the PFS bytes; D12's census).
//! Redo's own choice (RecoveryRun::Redo), and test/backup/log_record_kinds.txt's for every kind the oracle lane meets.
enum class RecordKind : uint8_t { Redone, Pfs, Iam, BootPage, Refused, Ignored };
RecordKind RecordKindOf(const LogRecord &r);
//! "redone", "pfs", "iam", "boot page", "refused", "ignored": log_record_kinds.txt's words.
const char *RecordKindName(RecordKind kind);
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
	//! Spec 090 PR 4b: its records are CD records (a ROW-compressed rowset's data page, RecoveryUnit::cd): a ghost is
	//! told by the CD record type (bits 2-4), a record's length by 086's CD walk.
	bool cd = false;
	//! Spec 090 PR 4c (D8 as amended): a PAGE-compressed rowset's data page (RecoveryUnit::paged). Its records are held
	//! in ROW form; `ci`, when set, is its latest compression-information record (a copy's, a COMPRESSION_INFO's), and
	//! the page is rendered in PAGE form against it (header flag 0x80). A FORMAT_PAGE clears it.
	bool paged = false;
	std::string ci;
	//! A page with a CI rendered by the recovery's last check (RecoverRecords' end), which nothing changes after: the
	//! bytes Render hands again, so the heap path that renders the page once more does not encode its records twice
	//! (D8 as amended for 4c).
	std::vector<uint8_t> rendered;
	//! Under accelerated database recovery, the transactions the state is without (TailBounds::undone): a ghost whose
	//! version tag names one of them may be a row yet -- its delete undone as it is read --, and is kept where the page
	//! must be made to fit. Any other ghost is gone, a tag or none: a committed delete's the server has not cleaned
	//! yet, READ_COMMITTED_SNAPSHOT's.
	const UndoneTransactions *undone = nullptr;

	//! The page as `copy` holds it: each slot's record cut at its stored length (StoredRecordLength); a version ghost
	//! an empty slot, and a slot whose record does not read a FormatError. `cd`: a ROW-compressed rowset's data page;
	//! `paged`: a PAGE-compressed one's, whose records are put in ROW form against the copy's CI (a stub kept whole).
	static RecoveredPage FromCopy(const Page &copy, bool cd = false, bool paged = false);
	//! An empty page of `unit` as FORMAT_PAGE lays it out: `type` 1 data, 3 TEXT_MIX, 4 TEXT_TREE.
	static RecoveredPage Formatted(const PagePointer &id, uint64_t unit, uint8_t type, const Lsn &lsn);
	//! The 8 KB page (PAGE_SIZE bytes into `out`): the header with its slot count, free counts and LSN set, the
	//! records packed after it in slot order, the slot array at the end; its ghosts left out as freed slots when it
	//! does not fit with them. False when the records do not fit. A page with a CI: the CI at offset 96 and each record
	//! encoded against it (backup_cd_writer's PageEncoder; a stub and a version ghost written whole), false too when
	//! one does not encode -- `why`, when given, then says why (empty: the records do not fit).
	//! `size`: the bytes laid out, the slot array at their end (the change functions' wide pages: Page::bytes).
	bool Render(std::vector<uint8_t> &out, std::string *why = nullptr, size_t size = PAGE_SIZE) const;
	//! The bytes it holds (for the reservation).
	uint64_t MemoryBytes() const;

private:
	bool RenderSlots(std::vector<uint8_t> &out, bool without_ghosts, const std::vector<std::string> &records,
					 size_t size) const;
};

//! The length of the record at `offset` of the 8 KB page `page` (`slot_count` slots), as stored: 9 for a forwarding
//! stub, a blob fragment's own u16 at +2, a FixedVar record's end (its version tag included); `cd`, a CD record's end
//! by 086's walk (spec 090 PR 4b); 0 when it cannot be read, a version ghost among them.
uint16_t StoredRecordLength(const uint8_t *page, uint16_t slot_count, uint16_t offset, bool cd = false);
//! A record (`cd`: a CD one) without its version tag and what the tag keeps in the row (accelerated database recovery);
//! one with no tag as it is. A FormatError naming `what` when it does not read.
std::string RecordWithoutVersion(const std::string &record, bool cd, const char *what);

//! One column of a clustered unit's key, as undo reads it from a record and from a modify's key element (spec 090
//! PR 4a, E27).
struct RecoveryKeyColumn {
	//! > 0 its offset in a record's fixed part; -n the record's n-th variable column (a uniquifier, a variable-length
	//! type). A key element -- an index record of the key's columns -- holds the fixed ones in key order, then the
	//! variable ones in key order. A CD unit's (RecoveryUnit::cd): 1 a fixed type, -1 a variable one -- what a key's
	//! form takes of it --, the column found by `index`.
	int16_t offset = 0;
	//! A CD unit's: the column's index in RecoveryUnit::layout.
	uint16_t index = 0;
	//! Its bytes when fixed (a bit column's byte: 1); 0 for a variable one.
	uint16_t length = 0;
	//! Its null bit (1-based, in a record's null bitmap); 0 for a NOT NULL column.
	uint16_t null_bit = 0;
	//! A bit column: its bit in the byte at `offset` (0-based). A key element packs the key's bit columns into one
	//! byte where the first falls, in key order (E27; its other bits are not cleared).
	bool bit_column = false;
	uint8_t bit_position = 0;
	//! sysrscols status 0x8: the index orders it descending (a NULL then last).
	bool descending = false;
	//! A non-unique clustered index's uniquifier: left out of a record, or an empty variable column, when 0; four
	//! bytes in a key element.
	bool uniquifier = false;
	//! How undo orders it for a row re-inserted where its ghost is gone (E27, the server's order of the stored bytes):
	//! 's' a signed little-endian integer (smallint, int, bigint, money, smallmoney); 'u' an unsigned one (tinyint,
	//! bit, date, time, the uniquifier); 'b' bytes as they are (binary, timestamp); 'p' bytes, the shorter value
	//! padded with zero bytes (varbinary); 'h' bytes, a prefix first (hierarchyid and the CLR types); 'g' a
	//! uniqueidentifier's byte groups; 'd' decimal / numeric; 'v' one in the vardecimal format; 'f' float / real; 't'
	//! datetime; 'm' smalldatetime; '2' datetime2; 'o' datetimeoffset, by its UTC instant; '?' not ordered -- a string
	//! type, whose collation's order undo does not reproduce, or sql_variant: the re-insert refused by name.
	char order = '?';
};

//! What recovery knows of an allocation unit of a user table's base rowset (spec 090 D2): its kind and, clustered,
//! its key as undo matches it.
struct RecoveryUnit {
	enum class Kind : uint8_t { Heap, Clustered, Lob };
	Kind kind = Kind::Heap;
	//! The clustering key's columns in key order, the uniquifier last: undo finds a row by them (RecoveryKeyOf), and
	//! redo tells a row re-inserted over its own ghost at the same slot. Empty when the unit is not clustered or its
	//! layout gives a key column no place: undo by key is then not done, and an open transaction that changed the
	//! unit's rows makes it unrecoverable.
	std::vector<RecoveryKeyColumn> key;
	//! Spec 090 PR 4b: its records are CD records -- a ROW-compressed rowset's in-row unit (its LOB and row-overflow
	//! units are not compressed) -- redone in their stored form, which is the ROW form (E26).
	bool cd = false;
	//! Spec 090 PR 4c: a PAGE-compressed rowset's in-row unit (`cd` too): its pages' records held in ROW form, a page
	//! with a CI rendered in PAGE form against it (RecoveredPage::paged).
	bool paged = false;
	//! A CD clustered unit's layout (its partition's: every column a CD index) and its modifies' key elements' (the
	//! key's columns in key order, CD indexes 0 to n - 1): a key's values are read through 086's CdRow, in the
	//! uncompressed form RecoveryKeyOf gives for any unit, so CompareRecoveryKeys holds as it is.
	std::shared_ptr<const RowsetLayout> layout;
	std::shared_ptr<const RowsetLayout> key_layout;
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
	//! uncompressed, ROW-compressed (PR 4b) or PAGE-compressed (PR 4c), a clustered one's key read from its partition's
	//! layout.
	std::map<uint64_t, RecoveryUnit> units;
	//! The catalog base tables' units whose rows a DDL changes, by auid.
	std::map<uint64_t, DefiningUnit> defining;
	//! The units of the other tables, each with why its table is not recovered (D7's guards: a clustered
	//! columnstore's delete bitmap of no layout its catalog describes, a clustered columnstore its catalog does not
	//! describe, a rowset of no role, a layout the reader cannot decode).
	std::map<uint64_t, std::string> guarded;
	//! Spec 090 PR 4: those guarded for their records alone (a clustered columnstore's delete bitmap of no layout),
	//! their table described as any other: exact as copied when the tail holds none of their records
	//! (KeepsFromRecovery). A unit guarded because its table cannot be described is never: the final catalog would not
	//! read it either.
	std::unordered_set<uint64_t> guarded_by_records;
	//! The IAM pages' bits redone and undone too (SET_BITS in LCX_IAM, any unit's): pass 1, the catalog's (PR 2).
	bool allocation = false;
	//! Spec 090 (row counts): pass 1's sysrowsets in-row unit, and its rows' rowsetid and rcrows offsets
	//! (BootstrapLayout): the row counts the log sets (RecoveredState::row_count_base). 0: none.
	uint64_t row_counts_unit = 0;
	uint16_t rowset_id_at = 0;
	uint16_t row_count_at = 0;
};

//! What recovering a backup's own tail produced (restore mode).
struct RecoveredState {
	//! The pages redo or undo changed, by PageKey.
	std::unordered_map<uint64_t, RecoveredPage> pages;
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
	//! The IAM pages the tail laid out after their copies whose FORMAT_PAGE does not say what they map, by PageKey
	//! (pass 1): none measured. The copy, when there is one, is the page of an earlier use, never redone over: the IAM
	//! chain stops before such a page. Any other is made from its FORMAT_PAGE and is among the pages.
	std::unordered_set<uint64_t> laid_out_iam;
	//! The guarded units (RecoveryPlan::guarded) whose rows the tail changed: a catalog table pass 1 does not recover
	//! is exact as copied only without them (review of PR 2: 2017's syscsrowgroups is compressed).
	std::unordered_set<uint64_t> changed_guarded;
	//! The units recovery could not make exact, each with why: their tables are `unrecoverable` (D7).
	std::map<uint64_t, std::string> unrecoverable;
	//! Spec 090 (row counts, measured on 2019, 2022 and 2025): a rowset's count is what the log last set it to in its
	//! sysrowsets row (rcrows) -- a checkpoint's LOP_COUNT_DELTA writes the count it kept, a new rowset's row comes
	//! with one, a change of the row sets one --, then the rows inserted and deleted after it, as RESTORE counts them.
	//! Pass 1: by rowset, the LSN of the last record that set it (none in the stream: the copy's count stands, every
	//! row the stream changes after it), and the rows a LOP_HOBT_DELTA logs for it after that (a rebuild's, whose pages
	//! are logged as images), a transaction's open at LastLSN left out. The rows' pass: by in-row unit, the rows its
	//! records insert and delete after its rowset's LSN, those undone taken back, and what the version cleaner's
	//! records change (accelerated database recovery).
	std::unordered_map<uint64_t, Lsn> row_count_base;
	std::unordered_map<uint64_t, int64_t> rows_logged;
	std::unordered_map<uint64_t, int64_t> row_delta;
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
//! keyed as a user table is -- and the IAM pages' bits, so the final catalog can be read over what it recovers. Spec
//! 090 C4: and the boot page's row, a heap's of one slot (BOOT_PAGE_UNIT): an ALTER DATABASE changes the name, the
//! compatibility level, the collation the final catalog's boot page is checked by.
RecoveryPlan PlanCatalogRecovery(const CatalogModel &model);
//! The version store of accelerated database recovery (the internal tables sys.persistent_version_store and its
//! _long_term): recovered after pass 1 and before the final catalog is read, a row of any table, the catalog's too,
//! being resolved through its pages by address.
RecoveryPlan PlanVersionStore(const CatalogModel &model);

//! Redo of one row record of a tail over the page under recovery `page` of `unit` (spec 090 D2), as RecoverTail
//! applies it: a FORMAT_PAGE (the page laid out empty, or from the image it carries), INSERT_ROWS, DELETE_ROWS,
//! MODIFY_ROW, MODIFY_COLUMNS, DELETE_SPLIT, EXPUNGE_ROWS. A FormatError when it cannot be applied. The record's page,
//! unit and LSN are not checked here (RecoverTail's part). For tests and fuzz_backup_recovery.
void RedoRowRecord(RecoveredPage &page, const LogRecord &r, const RecoveryUnit &unit);
//! Undo of one row record of a heap's or a LOB unit's page from its logged images (spec 090 § Rules: physical), as
//! RecoverTail undoes an open transaction's. A FormatError when it cannot be applied.
void UndoRowRecord(RecoveredPage &page, const LogRecord &r);

//! A clustered unit's key as undo compares it (spec 090 PR 4a, E27): per key column, in key order, a NULL flag byte
//! (1 NULL) and -- not NULL -- the value: a fixed column's bytes (a bit column's bit as 0 or 1), a variable one's
//! length (u16) and bytes, a uniquifier's four bytes (0 when a record leaves it out). A row gives the same string
//! from its record (RecoveryKeyOf) and from a modify's key element (RecoveryIndexKey); a CD unit's values put in the
//! uncompressed form first (CdRow), its key element a CD record of the key (spec 090 PR 4b). Empty when the record or
//! the element does not hold the key (a damaged tail), or the unit has none.
std::string RecoveryKeyOf(const RecoveryUnit &unit, const std::string &record);
std::string RecoveryIndexKey(const RecoveryUnit &unit, const uint8_t *element, size_t size);
//! Two keys of `unit` (RecoveryKeyOf's) in the index's order: < 0, 0, > 0. A FormatError for a key column undo does
//! not order (RecoveryKeyColumn::order '?') when the columns before it are equal.
int CompareRecoveryKeys(const RecoveryUnit &unit, const std::string &a, const std::string &b);

//! The backup's LSNs its tail is read between (its BackupSetHeader's): FirstLSN, LastLSN, CheckpointLSN.
struct TailBounds {
	Lsn first;
	Lsn last;
	Lsn checkpoint;
	//! The database is under accelerated database recovery (BootPage::row_versions): a row that carries its versions is
	//! not undone here but resolved as it is read, without the transactions open at LastLSN (UndoneTransactions).
	bool row_versions = false;
	//! Those transactions, and the ones aborted before: null without `row_versions`.
	std::shared_ptr<const UndoneTransactions> undone;
	//! It is on at LastLSN: only then do the rows of the transactions open there carry their versions. It is turned on
	//! or off with no transaction open (the ALTER DATABASE takes the database alone), so with it off they are all
	//! undone as ever, whatever a row's bytes look like.
	bool versions_on = false;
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
//! Spec 090 D11 step 1.5b: where a table's recovery keeps what it does not hold on its heap (owner, 2026-12-06/07:
//! spill, in DuckDB's memory): the records redo needs, each in its page's bucket as the tail gives them, so the pages
//! are redone one at a time -- each over its copy with its own records, in LSN order -- never every page the tail
//! changed at once nor at random (a hot table's records touch its pages at random: measured, an LRU of page states
//! thrashed); and the pages it recovered, rendered. The opened backup's is DuckDB's buffer-managed memory
//! (RecoverySpill); a test's may be a map.
class PageSpill {
public:
	virtual ~PageSpill() {}
	//! How many buckets the records are spread over (by page).
	virtual size_t Buckets() const = 0;
	//! `size` bytes kept at the end of bucket `bucket`.
	virtual void Keep(size_t bucket, const uint8_t *bytes, size_t size) = 0;
	//! Bucket `bucket`'s bytes handed to `chunk` in the order kept, a piece at a time (an entry may run across two) --
	//! and let go: a bucket is read once, never whole on the heap.
	virtual void Read(size_t bucket, const std::function<void(const uint8_t *, size_t)> &chunk) = 0;
	//! A recovered page (PAGE_SIZE, rendered) handed for `key`; and one taken back (its unit failed after it was).
	virtual void Emit(uint64_t key, const std::vector<uint8_t> &page) = 0;
	virtual void Retract(uint64_t key) = 0;
	//! What it holds on the heap at most (its staging), counted with recovery's own.
	virtual uint64_t HeapBytes() const {
		return 0;
	}
};

//! Spec 090 D11: what recovery takes from a tail's log map when the records come through it (MapRecordCursor) rather
//! than as the whole tail in log order: the transactions' outcomes (no BEGIN or COMMIT among the records read), each
//! page's last layout (every unit's), and the tail's wholeness, checked by the map's own pass.
struct RecoveryContext {
	const LogMap *map = nullptr;
	//! The PFS bits pass 1 recovered, by page, whole and after its undo: what a table's recovery -- which reads only
	//! its own units' PFS records -- takes a page's allocation at LastLSN from first.
	const std::unordered_map<uint64_t, bool> *allocated = nullptr;
	//! Step 1.5b: the records redo needs kept there by page and the pages redone one at a time, the recovered pages
	//! handed there (the state's `pages` then empty). Not for pass 1 (its IAM pages stay on the heap).
	PageSpill *spill = nullptr;
	//! The rows' pass: pass 1's RecoveredState::row_count_base, the rows after which a unit's records count.
	const std::unordered_map<uint64_t, Lsn> *row_count_base = nullptr;
	//! Under a spill (spec 090 C3): called before a bucket's redo with the pages its records name, whose copies redo
	//! then reads one at a time -- to fetch them side by side. Null: never. It answers nothing and raises nothing.
	std::function<void(std::vector<PagePointer> &&pages)> read_ahead;
};
RecoveredState RecoverRecords(const LogRecordSource &next, const PageFetch &fetch, const TailBounds &bounds,
							  const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow,
							  const RecoveryContext *context = nullptr);

//! Where a redo stage's bytes go (RecoveryRun::Save), in order; and where they come back from (Load): exactly `size`
//! bytes into `out`, a FormatError past the end.
typedef std::function<void(const uint8_t *bytes, size_t size)> StageSink;
typedef std::function<void(uint8_t *out, size_t size)> StageSource;

//! Spec 090 C2b (D12): a recovery through a log map (D11), stopped after its records -- before what it does at
//! LastLSN: the checks, the undo of the transactions open there, the render. Between the two it is a log version's
//! redo stage: the version keeps it (Save: its pages under recovery, the PFS bits, the pages laid out, the open
//! transactions' held records, the state that runs on across files -- `tail_ci_`, the held moves), and the next
//! version on its path resumes from it (Load), reading only its own log backups. RecoverRecords is Redo, then Finish.
//! `fetch`, `plan`, `grow` and `map` are the caller's, held until Finish.
class RecoveryRun {
public:
	RecoveryRun(const PageFetch &fetch, const RecoveryPlan &plan, const std::function<void(uint64_t)> &grow,
				const LogMap &map);
	~RecoveryRun();
	RecoveryRun(const RecoveryRun &) = delete;
	RecoveryRun &operator=(const RecoveryRun &) = delete;

	//! The records `next` gives before `bounds.last` redone, as RecoverRecords redoes them.
	void Redo(const LogRecordSource &next, const TailBounds &bounds);
	//! The state as it stands, written to `sink` (a run that has not finished).
	void Save(const StageSink &sink) const;
	//! The state `source` gives (Save's, of an earlier version on the same path) taken as this run's, before its own
	//! records, as the run over the whole path has it there: each page's layout and the transactions' outcomes are
	//! this run's map's (the records an earlier undo would have needed of a transaction that ended since dropped, and
	//! with them the moves and kept CIs noted for its units alone). False, the run spent, when the stage is not this
	//! run's to resume from: another plan's, or one holding state of a page `carried` names (a log backup after it
	//! carries a copy of the page, D1, which the whole path's run redoes from) -- the caller then resumes from a stage
	//! further down, or reads the whole path in a new run. Only on a run that has redone nothing.
	bool Load(const StageSource &source, const std::function<bool(uint64_t key)> &carried);
	//! What is done at LastLSN, the state returned: the run is spent.
	RecoveredState Finish(const TailBounds &bounds);

	struct Impl;

private:
	std::unique_ptr<Impl> impl_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
