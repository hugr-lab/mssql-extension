//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_fuzzy.hpp
//
// Spec 085 D11, task 27 (PR 5): the fuzzy status of a data backup from its log tail. A backup holds each
// page as it was when it copied it, dirty reads included (E3§2); the tail (FirstLSN to LastLSN) says where
// that differs from a RESTORE, per allocation unit, by E3's flag (v), the one that held at table level on
// every run (precision 1.00, recall 1.00 over 54 table-runs):
//   (iii) a transaction open at LastLSN has a row operation on the unit: its changes may show (dirty);
//   (iv)  a committed transaction's row operation in the tail is newer than its page's copy, or the page
//         has no copy: the change is missing (stale).
// Not "page LSN > CheckpointLSN": a page copied before it changed keeps its old LSN (recall 0.42).
// A rollback's changes are judged with their compensations, each by the record it undoes (its undo-next LSN is that
// record's previous one): the copies hold both or neither, or the transaction shows -- a finished rollback's as stale,
// one under way at LastLSN as dirty. The pairs are matched over the unit, not page by page: a split between a change
// and its undo puts them on two pages. A rollback left to the version store (accelerated database recovery) logs no
// compensation: stale on a page copied between its records there. A transaction whose BEGIN is not in the tail counts
// as committed: in a data backup's tail (FirstLSN covers the oldest open one's BEGIN) that is the
// system's work. A record of no transaction (id 0) is no row change of the flags. LastLSN is exclusive:
// the next record after the backup's (HEADERONLY). The rules are ShowingOf's, the one place both the
// tables' status and mssql_backup_transactions' effects ask (ChangeShows, one change's, for the IAM pages').
// DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_aborted.hpp"
#include "backup/backup_log_map.hpp"
#include "backup/backup_log_tail.hpp"
#include "backup/backup_lsn.hpp"
#include "backup/backup_page.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

struct CatalogTable;

//! An estimate of how many distinct pages were added (HyperLogLog, 1,024 registers: about 3 % off), exact up to
//! 64 of them; a kilobyte at most.
class PageSketch {
public:
	void Add(uint64_t page);
	//! Spec 090 C2a (review of #814): `other`'s pages taken in too, as if each had been added here -- a union, so a
	//! log version's files estimate a page they all change once.
	void Merge(const PageSketch &other);
	uint64_t Estimate() const;
	size_t MemoryBytes() const {
		return exact_.capacity() * sizeof(uint64_t) + registers_.capacity();
	}

private:
	void AddHash(uint64_t hash);
	std::vector<uint64_t> exact_;	  // the pages' hashes while there are few
	std::vector<uint8_t> registers_;  // then the sketch's
};

//! What the tail of one data backup says (stage 5): read once, before any page is.
struct FuzzySummary {
	//! The set's FirstLSN, LastLSN and CheckpointLSN; records past LastLSN are not the backup's.
	Lsn first, last, checkpoint;
	uint64_t records = 0;
	//! Transactions begun in the tail and not ended by LastLSN.
	uint32_t open_transactions = 0;
	//! Committed transactions (and the system's, no BEGIN) with a row operation after CheckpointLSN, or extents set
	//! after it having changed rows (Transaction::after_checkpoint): changes the pages may not hold.
	uint32_t committed_after_checkpoint = 0;
	//! Rolled-back ones so changed after CheckpointLSN: a page copied between a change and its
	//! compensation holds what was undone (the tables' status says which).
	uint32_t rolled_back_after_checkpoint = 0;

	//! A page's row operations by one transaction: the LSNs of its oldest and its newest. Not kept by the
	//! summary (spec 090 D11, 2026-12-08: a pair per page and transaction, 698 MB of a 2 GB tail and a 2.1 GB
	//! build); ShowingOf makes it for an IAM page's, a table's other pages judged record by record.
	struct Change {
		uint64_t transaction = 0;
		Lsn oldest;
		Lsn newest;
		//! Its transaction was rolled back (in `finished` only).
		bool rolled_back = false;
		//! A change of an IAM page: extents freed (review of #619).
		bool iam = false;
		//! Extents it freed on an IAM page holding rows its transaction did not put there (`foreign_page`) were
		//! set again by the same transaction after (review of #619): a TRUNCATE whose rollback gives them back --
		//! and, freeing its IAM page, gives that back too.
		bool regained = false;
		//! Its page holds rows its transaction did not put there: one the database had before the tail (not
		//! formatted in it), or one of a unit another transaction committed rows on in the tail (review of #619).
		bool foreign_page = false;
	};
	struct Unit {
		//! The IAM pages its row changes free extents on (SET_BITS in an IAM context), (file << 32) | page: judged
		//! by their changes whole (ShowingOf), with the ones `set_iam_pages` names; the unit's other pages record by
		//! record.
		std::unordered_set<uint64_t> iam_pages;
		//! How many pages its row changes touch, estimated (the recovery's choice of path).
		PageSketch pages;
		//! Its row changes, counted: no unit has more changed pages, which bounds the estimate (ChangedPages).
		uint64_t row_changes = 0;
	};
	//! By allocation unit (PageHeader::AllocationUnit's form): the units a row change of the tail names.
	std::unordered_map<uint64_t, Unit> units;
	//! Accelerated database recovery: the tail turned it on (a change of the boot page's byte: BOOT_ADR_AT), so a base
	//! whose boot page has never had it is under it from here on.
	bool row_versions = false;
	//! Whether it is on at the tail's end, by the last change of that byte: -1 when the tail changes it nowhere.
	int8_t versions_on = -1;
	//! Its records that change pages and no row a reader sees, by allocation unit: the version store's rows, rows put
	//! back, rows cleaned of their versions. Kept apart from `units`, whose changes make a table's status; what
	//! recovery chooses its path by takes both (RecoveryInput::ChangedPages).
	struct VersionChanges {
		PageSketch pages;
		uint64_t changes = 0;
	};
	std::unordered_map<uint64_t, VersionChanges> version_units;
	size_t version_bytes = 0;  // their measure, kept as they grow
	//! By allocation unit: the IAM pages extents are set on. Kept apart from `units` (review of #748: an allocation
	//! made a unit of its own, whose records a status then read to learn nothing); an IAM page all the same, judged
	//! whole with the unit's (IsIamPage).
	std::unordered_map<uint64_t, std::unordered_set<uint64_t>> set_iam_pages;
	//! Whether `page` of `unit` is an IAM page of the tail's: extents freed or set on it.
	bool IsIamPage(uint64_t unit, uint64_t page) const;
	//! The pages `unit`'s row changes touch, estimated (within a few percent) and never more than its row changes
	//! (review of #748: the sketch's hash can be inverted, and crafted page ids made an estimate of 1e14 pages,
	//! ShowingOf's passes with it); 0 for a unit the tail does not change.
	uint64_t ChangedPages(uint64_t unit) const;
	//! The pages a FORMAT_PAGE of the tail lays out, (file << 32) | page: taken into use while the backup ran
	//! (one with no copy of its own in a one-pass backup is Pending: ZeroCopyError).
	std::unordered_set<uint64_t> formatted;

	//! A transaction the tail holds a record of.
	enum class State : uint8_t {
		Open,		 // begun in the tail, not ended by LastLSN
		Committed,	 // COMMIT_XACT
		RolledBack,	 // ABORT_XACT
		NoBegin,	 // records, but no BEGIN in the log read: the system's work in a data backup's tail (FirstLSN
					 // covers every open transaction's BEGIN); in a log backup, also one begun in an earlier log
	};
	struct Transaction {
		State state = State::NoBegin;
		Lsn begin;		   // its BEGIN_XACT, zero when none
		Lsn end;		   // its COMMIT / ABORT, zero when none
		std::string name;  // the BEGIN_XACT's (fn_dblog's Transaction Name)
		uint32_t records = 0;
		uint32_t row_operations = 0;  // changes of rows a reader sees (backup_fuzzy's IsRowChange)
		// A row operation after CheckpointLSN, or extents set after it by the transaction once it changed rows (a
		// rolled-back TRUNCATE's compensation; review of #748: any row of its, not one on the same page).
		bool after_checkpoint = false;
		//! It logged a compensation record: its rollback, whole or in part, is undone on the pages.
		bool compensated = false;
	};
	//! By transaction id; the id 0 (records of no transaction) is not one.
	std::unordered_map<uint64_t, Transaction> transactions;
	//! (transaction, unit): the units a ShrinkD system transaction unlinks emptied index pages of (a page's key deleted
	//! from the page above). An extent it frees of one held no row (measured on 2019: a table equal to the RESTORE read
	//! stale by 29 of them), whichever of the two records comes first. The deletes that emptied the page are records of
	//! their own.
	std::set<std::pair<uint64_t, uint64_t>> unlinked;
	//! The transactions the tail says were aborted with their rows left on the pages (accelerated database recovery).
	AbortedTransactions aborted;

	//! D11's database level: no open transaction, no finished row operation after CheckpointLSN (a
	//! rolled-back one too: whether a copy holds what it undid is per page, the tables' status).
	bool Consistent() const {
		return open_transactions == 0 && committed_after_checkpoint == 0 && rolled_back_after_checkpoint == 0;
	}
	//! What it holds, for the opened-file cache's estimate.
	size_t MemoryBytes() const;
	//! MemoryBytes's part outside the units (the summarizer keeps theirs as they grow), and each unit's measure.
	static size_t FixedBytes(const FuzzySummary &summary);
	static constexpr size_t UNIT_BYTES = 96;
	static constexpr size_t IAM_PAGE_BYTES = 32;
};

//! Whether the tail lays `page` out (a FORMAT_PAGE before LastLSN): taken into use while the backup ran.
bool FormattedInTail(const FuzzySummary &tail, uint16_t file, uint32_t page);

//! The summary of the records `tail` gives, for a backup set with those LSNs. `poll`, when given, is
//! called every SUMMARY_POLL_RECORDS records with what the summary holds so far, in bytes (an estimate,
//! as MemoryBytes): a log backup's whole log is read here, and its caller reserves that memory as it
//! grows and ends the read by throwing from it (an interrupt, a reservation refused).
constexpr uint64_t SUMMARY_POLL_RECORDS = 4096;
//! Spec 090 D11: `map`, when given, is the tail's log map, built by the same pass.
FuzzySummary SummarizeLogTail(const LogTailReader &tail, const Lsn &first, const Lsn &last, const Lsn &checkpoint,
							  const std::function<void(uint64_t bytes)> &poll = std::function<void(uint64_t)>(),
							  LogMap *map = nullptr);
//! The same over records already read (the tests, the fuzz harness).
FuzzySummary SummarizeLogRecords(const std::vector<LogRecord> &records, const Lsn &first, const Lsn &last,
								 const Lsn &checkpoint);

//! "open", "committed", "rolled back" or "no begin".
const char *TransactionStateName(FuzzySummary::State state);
//! fn_dblog's spelling of a transaction id: "hhhh:hhhhhhhh".
std::string TransactionIdText(uint64_t transaction);

//! D11's rule for one transaction's changes on one page (`c`, from `open` or `finished`), its copy's
//! `state` and, when Present, `copy_lsn`: whether the copy differs from a RESTORE by them -- an open
//! one's change it holds (dirty), a committed one's it lacks, a rolled-back one's it holds undone after
//! it (stale).
bool ChangeShows(bool open, const FuzzySummary::Change &c, PageState state, const Lsn &copy_lsn, const Lsn &checkpoint);

//! Whether the summary counts `r` as a row change (a row operation, an image of a page, extents freed) and as
//! extents set on an IAM page: its rules, for the tests and ShowingOf.
bool IsTailRowChange(const LogRecord &r);
bool IsTailIamSet(const LogRecord &r);

//! Records handed to `each` in log order: a unit's (through the tail's log map) or the whole tail's.
typedef std::function<void(const std::function<void(const LogRecord &)> &each)> RecordStream;
//! A page's copy as the backup holds it, (file << 32) | page: its state, and its LSN into `lsn` when Present.
typedef std::function<PageState(uint64_t page, Lsn &lsn)> CopyLookup;

//! A PageStore's copies (Fetch; a page whose copy does not read Pending), for ShowingOf.
CopyLookup CopiesOf(const PageStore &pages);

//! The transactions whose changes show on a unit -- open ones (dirty) and finished ones (stale) -- and, when
//! asked for, every transaction with a row change on it.
struct UnitShowing {
	std::unordered_set<uint64_t> dirty;
	std::unordered_set<uint64_t> stale;
	std::unordered_set<uint64_t> touched;
};
//! Spec 090 D11 (2026-12-08): D11's rules over the records `records` gives -- of `units`, or of
//! every unit when null -- judged record by record against their pages' copies, no change kept per page and
//! transaction: a committed transaction shows on a page when one of its records there is newer than the copy
//! (or, the page not live, newer than CheckpointLSN; or the page Pending), an open one when one is no newer than
//! the copy (or the page Pending) and no compensation of it is in a copy too, a rolled-back one when the copies hold
//! a change without its compensation, or the reverse; an IAM
//! page's changes (extents freed and set again, a page another transaction's rows are on) made whole as the
//! summary once kept them, judged once every page has said its rows. Each page's copy is looked up once a pass;
//! past `page_budget` pages (estimated, 0: no bound) the records are read again in passes, each over a share of
//! the pages, a pass's page states let go before the next. `touched` fills UnitShowing::touched. `hold`, when
//! given, is told what the judgement holds, in bytes, as it grows (every SHOWING_POLL_RECORDS records and at each
//! pass's end): its caller reserves that (D17) and ends the judgement by throwing from it.
constexpr uint64_t SHOWING_POLL_RECORDS = 4096;
std::unordered_map<uint64_t, UnitShowing> ShowingOf(
	const FuzzySummary &summary, const std::unordered_set<uint64_t> *units, const RecordStream &records,
	const CopyLookup &copies, uint64_t page_budget = 0, bool touched = false,
	const std::function<void(uint64_t bytes)> &hold = std::function<void(uint64_t)>());

//! A unit's records for ShowingOf: those of `units` handed to `each` in log order (through the tail's log map).
typedef std::function<void(const std::vector<uint64_t> &units, const std::function<void(const LogRecord &)> &each)>
	UnitRecords;

//! A table's status: over its base rowsets' allocation units (in-row, row-overflow, LOB).
struct TableFuzziness {
	bool stale = false;
	bool dirty = false;
	//! The open transactions whose changes the table's page copies hold, and the finished ones with a change
	//! newer than the copy of its page.
	uint32_t open_transactions = 0;
	uint32_t stale_transactions = 0;

	//! "consistent", "stale", "dirty" or "stale+dirty" (D11).
	const char *Status() const;
	bool Consistent() const {
		return !stale && !dirty;
	}
};

//! The status of the table whose base rowsets are `units`, each page a transaction changed looked up in
//! `pages`: stale when a finished transaction's newest row operation on a page is newer than its copy (a
//! page the backup holds as not live: only when the operation is after CheckpointLSN, the page taken into
//! use after the image; a Pending or unreadable page: always); dirty when an open transaction's oldest row
//! operation on a page is no newer than its copy (the copy holds what a RESTORE undoes; a page the image
//! does not have holds none of it). Measured on the load fixture: by the transaction alone, a table whose
//! open transaction wrote only after the copies read dirty while equal to the RESTORE.
TableFuzziness FuzzinessOf(const FuzzySummary &summary, const std::vector<uint64_t> &units, const PageStore &pages,
						   const UnitRecords &records, uint64_t page_budget = 0,
						   const std::function<void(uint64_t bytes)> &hold = std::function<void(uint64_t)>());

//! FuzzinessOf's answers kept per allocation unit, for one summary over one PageStore -- an OpenedBackup's
//! tail and its own pages, for its life -- so a table's page copies are read once, not at every statement
//! and for every listing (review of #591: on a backup taken under load, tens of thousands of reads, a range
//! request each over s3://). Thread-safe; two statements asking at once may both compute a unit, the
//! same answer.
class FuzzinessMemo {
public:
	//! The units not kept yet are worked out together: one read of their records (a block they share read once).
	TableFuzziness Of(const FuzzySummary &summary, const std::vector<uint64_t> &units, const PageStore &pages,
					  const UnitRecords &records, uint64_t page_budget = 0,
					  const std::function<void(uint64_t bytes)> &hold = std::function<void(uint64_t)>());
	//! Of's work for many tables' units ahead of their rows, together (review of #748: a listing worked out one
	//! table's units at a time, so a tail block holding records of twenty tables was read twenty times).
	void Prefetch(const FuzzySummary &summary, const std::vector<uint64_t> &units, const PageStore &pages,
				  const UnitRecords &records, uint64_t page_budget = 0,
				  const std::function<void(uint64_t bytes)> &hold = std::function<void(uint64_t)>());
	//! What it holds, for the opened-file cache's estimate.
	size_t MemoryBytes() const;

private:
	//! A unit's transactions whose changes show: open ones (dirty) and finished ones (stale).
	struct UnitShows {
		std::vector<uint64_t> dirty;
		std::vector<uint64_t> stale;
	};
	//! The units of `units` the summary changes and nothing keeps yet, worked out and kept; `kept`, when given,
	//! takes the ones already kept.
	void Compute(const FuzzySummary &summary, const std::vector<uint64_t> &units, const PageStore &pages,
				 const UnitRecords &records, uint64_t page_budget, const std::function<void(uint64_t bytes)> &hold,
				 std::vector<std::shared_ptr<const UnitShows>> *kept);

	mutable std::mutex lock_;
	std::unordered_map<uint64_t, std::shared_ptr<const UnitShows>> units_;
	size_t transactions_ = 0;  // over every unit kept
};

//! A table's base rowsets' allocation units (index 0, a heap, or 1, its clustered index: in-row,
//! row-overflow and LOB): what its scan reads, what its status is over. A clustered columnstore's: its columnstore
//! rowsets, delta stores and delete bitmaps, not the mapping index beside its B-tree indexes (spec 089 PR 1d); every
//! unit of one its catalog does not describe. Spec 101 E11: a partition whose rows the backup leaves out is no part of
//! what is read of a table with others, so of none of it but `with_left_out` -- whether the log changed them.
std::vector<uint64_t> BaseUnitsOf(const CatalogTable &table, bool with_left_out = false);
//! FuzzinessOf over `table`'s BaseUnitsOf.
TableFuzziness FuzzinessOf(const FuzzySummary &summary, const CatalogTable &table, const PageStore &pages,
						   const UnitRecords &records, uint64_t page_budget = 0,
						   const std::function<void(uint64_t bytes)> &hold = std::function<void(uint64_t)>());

//! D11's `fuzzy` parameter.
enum class FuzzyMode : uint8_t { Warn, Error, Ignore };

//! 'warn', 'error' or 'ignore' (any case); false for anything else.
bool ParseFuzzyMode(const std::string &text, FuzzyMode &mode);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
