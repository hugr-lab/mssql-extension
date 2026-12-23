//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_changes_function.hpp
//
// Spec 085 task 24c (PR 4c-3, DQ-47): the changes between two states of a backup history --
// mssql_backup_schema_changes. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_indexes.hpp"
#include "backup/backup_log_truncates.hpp"
#include "backup/backup_opened.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "mssql_reserved_bytes.hpp"

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

void RegisterBackupChangesFunctions(ExtensionLoader &loader);
//! Spec 089 PR 1a: mssql_backup_changed_tables (backup_changed_tables_function.cpp).
void RegisterBackupChangedTablesFunction(ExtensionLoader &loader);

//! Spec 089 D2: the pages a step from the older state to the newer one wrote past the older state's W, by allocation
//! unit (SysAllocUnit::auid), when the pair knows them -- spec 090 C3: read from the history's log backups between the
//! two (FindStepWritten), for a step to or from a log version or across fulls. Between two data versions of one full
//! the change functions read the differential's own pages and the newer state's page LSNs instead. The set holds every
//! page whose content differs between the two recovered states: a page a transaction open at the older state wrote
//! (undone there) and the newer state keeps committed is in it -- its records lie at or past W -- even when the newer
//! state's redo writes it no more (review of #811). A minimally logged operation's pages, which no record writes, are
//! taken from its log backup's data (PR 6).
struct WrittenPages {
	std::unordered_map<uint64_t, std::vector<PagePointer>> by_unit;
	//! Spec 090 C3: the same pages by key ((file << 32) | page), whatever their unit -- a page a REBUILD freed and
	//! another unit took is the table's either way.
	std::unordered_set<uint64_t> pages;
	//! `by_unit` names every unit the step wrote a page of. False when a page a minimally logged operation may have
	//! written in the step was written again past the newer state's end, before the log backup carried it: its header
	//! names the unit it has then (PR 6). `pages` holds it either way.
	bool units_known = true;
	//! #826 (d): the pages a FORMAT_PAGE in the range laid out, by key, whatever their context (an IAM page's too):
	//! taken into use in the step -- a reload that took back the first page a TRUNCATE freed lays it out again.
	std::unordered_set<uint64_t> formatted;
	//! Held for the call: the lists' bytes, from DuckDB's pool.
	std::unique_ptr<ReservedBytes> memory;
};

//! Spec 090 C3 speed-ups (with #826): what the step from the older state to the newer one did to one table, told
//! without reading a page of it -- from the step's written pages (WrittenPages) and the two states' catalogs.
struct StepTouch {
	//! The step's written pages are known (TwoStates::written: a step read from log backups, under recovery).
	bool known = false;
	//! The table's units, in either state and of every type, the step wrote a page of (WrittenPages::by_unit), by auid.
	std::vector<uint64_t> written_units;
	//! Its units whose catalog row (SysAllocUnit: type, owner, first, root and first IAM page) differs between the
	//! states, or that one state has and the other does not -- a REBUILD, a TRUNCATE that freed or replaced its pages,
	//! a SWITCH --, by auid.
	std::vector<uint64_t> changed_units;
	//! Its description differs (SameDescription: base units, columns), or its partitions' rowsets, a columnstore's
	//! rowgroups or delete bitmaps do.
	bool described_otherwise = false;
	//! Both states' catalogs say how a table is stored as RESTORE does (StorageRowsExact): else a unit's row is the
	//! copy's, and a TRUNCATE that freed its pages (IAM, PFS and GAM records, a HOBT_DDL of no unit, sysallocunits'
	//! own rows) shows in neither the written pages nor the rows compared.
	bool catalogs_exact = false;

	//! Both states hold its rows alike: the step known, no page of it written, nothing of it changed in the catalogs.
	//! Exact as RESTORE gives the two states, given what `known` rests on: the written pages are every page the
	//! records in [the older state's recovered W, the newer state's LastLSN) write (FindStepWritten) -- so a
	//! transaction open at the older state, undone there and committed in the step, or open at the newer state and
	//! undone there, wrote its pages inside that range. A row then changes only by a write of a page of its units, or
	//! by a page freed or replaced, which the catalog shows (a TRUNCATE's freed IAM chain or new first page, a
	//! deferred drop's new unit; one whose reload takes the freed page back writes it).
	bool Untouched() const {
		return known && catalogs_exact && written_units.empty() && changed_units.empty() && !described_otherwise;
	}
};

//! Spec 089 PR 1b: a state's indexes (ReadIndexCatalog) through its catalog's files, a failure naming the state
//! (`which`: "the older state's"): without them no key change could be told, so the call fails rather than miss one.
IndexCatalog ReadStateIndexes(const OpenedCatalog &catalog, const PageStore &store, const BootstrapTables &tables,
							  const char *which);

//! The two states a change function compares (DQ-47): the full and the full with `diff_paths`, or
//! versions `start_value` / `end_value` of the history of `paths` (an attached backup's or the files';
//! a number, or a time; no start: the end's full alone; no end: the default version).
struct TwoStates {
	std::shared_ptr<OpenedCatalog> old_catalog, new_catalog;  // `same`: new_catalog only with open_same
	Value start = Value(LogicalType::BIGINT), end = Value(LogicalType::BIGINT);	 // NULL for diff :=
	bool same = false;															 // one state: no change
	bool history_break = false;	 // the database restored or recreated between them
	//! Spec 089 D2: what the older state holds as of -- a page of the newer state whose LSN lies below this holds what
	//! the older state does. The copies as read: the start of the older state's last backup's tail
	//! (BackupSetHeader::TailStart). Under recovery the caller puts in its recovered version's W
	//! (RecoveredBackup::watermark).
	Lsn old_watermark;
	bool same_full = false;	 // the newer state a differential over the older state's full
	//! Every object's models where an ATTACH's filters narrow the states' (OpenBackupCatalog gives the
	//! attached backup's own): what a rowset's owner is found in, so a switch in from a table the filters
	//! leave out is still a reload. None without filters.
	std::shared_ptr<const CatalogModel> old_whole, new_whole;
	//! The pages the step wrote, when the pair knows them (WrittenPages, FindStepWritten); none between two data
	//! versions of one full.
	std::shared_ptr<const WrittenPages> written;
	//! Spec 089 PR 1c (review of #823): the backups whose logs the TRUNCATEs between the states are read from
	//! (ReadLoggedTruncates) -- a history's of the newer state's database and recovery fork whose LSNs reach the older
	//! state's LastLSN and begin before the newer state's (the older state's own backup, whose tail holds the BEGIN of
	//! a transaction open at its end -- an older log version's path, logged_to_watermark --; the log backups between
	//! them and the one holding the newer state's end; the later data backups' tails), or diff :='s --, in the order
	//! their LastLSNs come; and the strict_layout they are opened under, the one the states' backups were (an attached
	//! backup's, else the call's).
	struct LoggedSet {
		std::vector<std::string> paths;
		uint32_t position = 1;
		Lsn last;
	};
	std::vector<LoggedSet> logged_sets;
	int8_t logged_layout = -1;
	//! Spec 090 C3's speed-ups, PR 3b: how the states' files are validated -- the call's validate_external_file_cache
	//! :=, else an attached backup's ATTACH option, else -1 (the setting); the step's logs and the TRUNCATEs' sets are
	//! opened under it too (FindStepWritten, ReadLoggedTruncates), so their opens meet the ones kept for the statement.
	int8_t validate_cache = -1;
	//! Spec 090 C3 (review): the older state is a log version, whose transactions open at its end may have begun in
	//! an earlier backup of its path: logged_sets hold its path's backups too (its base and log backups), and
	//! ReadLoggedTruncates reads those reaching its W (old_watermark, which the caller sets to the recovered state's
	//! before it).
	bool logged_to_watermark = false;

	//! Spec 090 C3: the step reads them from the history's log backups (FindStepWritten) -- a log version at either
	//! bound, or two states over different fulls (owner, 2026-12-20: a folder of several fulls), on one recovery
	//! fork, under recovery. The log backups of the newer state's fork in log order, and the newer state's LastLSN;
	//! opened under logged_layout, as the TRUNCATEs' logs are.
	bool by_logs = false;
	struct StepLog {
		std::vector<std::string> paths;
		uint32_t position = 1;
		Lsn first, last;
		Guid set_guid;		// checked when it is opened: the backup the history read
		bool bulk = false;	// HasBulkLoggedData: its data section holds pages no record of its log writes
	};
	std::vector<StepLog> step_logs;
	Lsn new_last;
};

//! Spec 090 C3: the pages the records of the log backups covering [watermark, the newer state's LastLSN) write, by
//! unit -- when `states.by_logs` and the history's log backups cover that range with no hole; null otherwise (every
//! page of the newer state then compared past the watermark, as between two fulls before). `watermark`: the older
//! state's W (RecoveredBackup::watermark). C3's speed-ups (PR 2): kept in the instance's object cache by the step
//! (CachedStepWritten), so a call per table of one pair reads the step's logs once; and the same pass reads each log's
//! TRUNCATEs into ReadLoggedTruncates' cache. A log backup of a BULK_LOGGED window gives the pages its minimally logged
//! operations wrote by its data section (PR 6). Read at a function's init, not its bind (a DESCRIBE reads no log).
std::shared_ptr<const WrittenPages> StepWritten(ClientContext &context, const TwoStates &states, const Lsn &watermark);
//! `states.written` = StepWritten, when not set yet.
void FindStepWritten(ClientContext &context, TwoStates &states, const Lsn &watermark);

//! Spec 090 C3 speed-ups: whether `stage`'s final catalog says how its tables are stored as RESTORE does -- pass 1
//! made every catalog unit exact and kept no unit of the base tables that define a table's storage back (none in
//! RecoveredBackup::unrecoverable, none left in its RecoveryPlan::defining): else such a row is the copy's.
bool StorageRowsExact(const RecoveredBackup &stage);
//! Spec 090 C3 speed-ups: StepTouch of the table `old_t` is in the older state and `new_t` in the newer (one object);
//! `written` the step's written pages (StepWritten; null: not known), `old_stage` / `new_stage` the states' recoveries
//! (null: not recovered, nothing untouched).
StepTouch TouchOf(const WrittenPages *written, const RecoveredBackup *old_stage, const RecoveredBackup *new_stage,
				  const CatalogTable &old_t, const CatalogTable &new_t);

//! Accelerated database recovery: whether a transaction open at the end of `catalog`'s backup changed rows, and its log
//! tail the ones of `table` (the summary's transactions do not name their units). Its end -- a commit, or a rollback
//! that leaves its versions -- writes no page, so a differential over that full need not hold the pages it changed:
//! each page of the table is then compared, not only the differential's.
//! True when the tail does not read.
bool ChangedByOpen(ClientContext &context, const OpenedCatalog &catalog, const CatalogTable &table);
//! `open_same`: when the bounds are one state, open it (table_changes names its columns by it);
//! schema_changes, which returns no rows then, opens nothing.
//! `recovery`: the call's (its recovery :=, else an attached backup's ATTACH option): a log version named by its number
//! is read under it only (spec 090 C2a), a bound as any other there (C3).
//! `strict_layout`: the call's strict_layout := (spec 097 D2; -1 not given). `position` / `diff_position`: the call's
//! (spec 101 D1 / D3), the backup sets of `paths` and `diff_paths`; a history's versions carry their own.
TwoStates OpenTwoStates(ClientContext &context, const std::vector<std::string> &paths,
						const std::vector<std::string> &diff_paths, const Value &start_value, const Value &end_value,
						const char *function, bool open_same, bool recovery, int8_t strict_layout = -1,
						uint32_t position = 1, uint32_t diff_position = 1, bool position_given = false,
						bool diff_position_given = false, int8_t validate_cache = -1,
						const std::string &fuzzy = std::string());
//! Spec 089 PR 1c (review of #823): the TRUNCATEs committed between the two states that `states.logged_sets` hold
//! (LoggedTruncates), each backup's log streamed once (its records, a cursor's blocks and what the scan holds reserved
//! with DuckDB) and its result kept beside its entry in the opened-file cache -- an unreadable log's too (a TDE log,
//! one not whole: none, with a WARNING). None across a history break, nor for one state. At init, not at bind (second
//! review of #823: a DESCRIBE reads no log).
std::shared_ptr<const LoggedTruncates> ReadLoggedTruncates(ClientContext &context, const TwoStates &states,
														   const char *function,
														   const std::string &asking = std::string());

//! #826 (d): whether the step between the two states needs its logs' TRUNCATEs for `old_t` / `new_t` (one object):
//! AsksLoggedTruncates, under recovery with both catalogs exact (StorageRowsExact) only -- else always, the copies
//! compared as they are among them (a TRUNCATE in the newer backup's own tail after its page was copied hides from its
//! copy). A page (the first, its first IAM page) is taken as laid out in the step when a FORMAT_PAGE of the step's
//! records did (`written`, FindStepWritten: WrittenPages::formatted), else when the newer recovered state's copy of it
//! (`new_store`) carries an LSN at or past the older state's W, is Pending with its last FORMAT_PAGE there
//! (RecoveredPages::laid_out_at) or none known, or cannot be read -- a read each, within
//! `page_reads_left` (past it, the logs are read).
static constexpr int64_t MAX_TRUNCATE_PAGE_READS = 256;
bool TableNeedsLoggedTruncates(const TwoStates &states, const WrittenPages *written, const RecoveredBackup *old_stage,
							   const RecoveredBackup *new_stage, const PageStore &new_store, const CatalogTable &old_t,
							   const CatalogTable &new_t, int64_t &page_reads_left);
//! None, said in the log (DEBUG): no rowset of the step could hide a TRUNCATE, so its logs are not read.
std::shared_ptr<const LoggedTruncates> NoLoggedTruncates(ClientContext &context, const char *function);
//! The same over every table the two models hold (CompareCatalogs' kept tables; an indexed view's rows it asks nothing
//! of);
//! `asking` the first table that needs them (`schema.name`), for the log.
bool StepNeedsLoggedTruncates(const TwoStates &states, const WrittenPages *written, const RecoveredBackup *old_stage,
							  const RecoveredBackup *new_stage, const PageStore &new_store,
							  const CatalogModel &old_model, const CatalogModel &new_model, std::string &asking);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
