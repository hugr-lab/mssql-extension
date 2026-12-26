//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_function_common.hpp
//
// Spec 085: what the backup file functions share -- the path argument (one file, a glob, or a list of
// every family of a media set), the record form of a catalog's datetime values, converted the one
// way TYPE mssql converts them, and a column's refusal and DuckDB type (the catalog's functions and
// the scan's one answer). [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_fuzzy.hpp"
#include "backup/backup_indexes.hpp"
#include "backup/backup_lsn.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_sql_variant.hpp"
#include "backup/backup_type_forms.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! The paths of a function's first argument (VARCHAR or LIST(VARCHAR)); NULL, a NULL element or an
//! empty list is an InvalidInputException naming `function`.
vector<std::string> PathsOf(const Value &value, const char *function);

//! Task 24 (D12): the call's `diff :=` -- a differential backup to lay over the full (its paths as
//! PathsOf takes them); empty when not given or NULL.
vector<std::string> DiffPathsOf(const named_argument_map_t &named, const char *function);
//! The `diff` keyword parameter, on a function's signature.
void AddDiffParameter(TableFunction &function);

//! Spec 090 C2a (owner, 2026-12-18): a log version is read under recovery only -- its state is its path's recovered,
//! its pages as copied are its base's, another time's. An InvalidInputException naming `function` when `catalog`'s
//! version is one and `recovery` is off (a call's recovery := false over an ATTACH with recovery true).
void RequireRecoveryOfLogVersion(const OpenedCatalog &catalog, bool recovery, const std::string &function);

//! D11's `fuzzy` (task 27): `given` ('warn', 'error' or 'ignore', any case), or when empty the setting
//! mssql_backup_fuzzy. Anything else is an InvalidInputException naming `function`.
FuzzyMode FuzzyModeOf(ClientContext &context, const std::string &given, const char *function);
//! The `fuzzy :=` keyword parameter (VARCHAR), on a function's signature; its value as given, "" when absent.
void AddFuzzyParameter(TableFunction &function);
std::string FuzzyParameterOf(const named_argument_map_t &named, const char *function);
//! Spec 089 D4 (review of #816): `keys := MAP(INTEGER, INTEGER[])` on the change listings -- the key an importer
//! matches each table by, by the older state's object id (KeptKeys).
void AddKeptKeysParameter(TableFunction &function);
//! The call's `keys :=` into `keys`; false when not given or NULL. A NULL entry is no entry (the table's key is
//! then each state's D4 pick); a column id NULL or below 1 is an InvalidInputException naming `function`; one named
//! twice is kept once, in the order given.
bool KeptKeysOf(const named_argument_map_t &named, const char *function, KeptKeys &keys);
//! Spec 090: `recovery := BOOLEAN` on a function that reads a backup's catalog or rows.
void AddRecoveryParameter(TableFunction &function);
//! The call's `recovery :=`, else -- the call naming one attached backup -- its ATTACH's `recovery` (owner,
//! 2026-12-03: a catalog function over an attached name follows its ATTACH), else false.
bool RecoveryParameterOf(ClientContext &context, const named_argument_map_t &named,
						 const std::vector<std::string> &paths);
//! Spec 090 PR 2 (D10): `catalog` made the final catalog's -- the backup's restore-mode state read (once per opened
//! backup, through the statement's files: StatementRecovered over the copies' whole model), its base tables and model
//! put in place of the copies' -- and the state returned. A FormatError names why it could not be read.
std::shared_ptr<const RecoveredBackup> RecoverCatalog(ClientContext &context, OpenedCatalog &catalog,
													  const std::string &what);
//! Spec 090's rule for a table `t` of the final catalog `stage` holds, with its own recovery `own` (RecoveredTableOf;
//! null when recovery plans none of its units): it is recovered when every base unit is (D7: one recovery could not
//! make exact makes it unrecoverable) or is guarded with no record in the tail (KeepsFromRecovery: exact as copied,
//! spec 090 PR 4); a unit recovery does not cover -- a guarded unit the tail changed, an internal table's -- leaves
//! it read as copied, D11's status deciding; a table the final catalog lists no base unit of is unrecoverable (#813).
//! The scan's BindCoverage and the change listing's (spec 089 D2) rule.
struct RecoveryCoverage {
	std::string unrecoverable;	// why a base unit is not exact (D7): the first one's
	std::string not_recovered;	// why recovery does not cover it: a guarded unit's, or an internal table
	bool Covered() const {
		return unrecoverable.empty() && not_recovered.empty();
	}
};
RecoveryCoverage CoverageOf(const RecoveredBackup &stage, const RecoveredTable *own, const CatalogTable &t);
//! Whether `a` and `b` describe a table alike for its scan: the same base units (a set) and columns (id, name, type,
//! length, precision, scale, collation, computed, sparse) -- the copy's and the final catalog's of a table the tail
//! changed no catalog row of.
bool SameDescription(const CatalogTable &a, const CatalogTable &b);
//! The scan's rule for a table `final_table` one recovery does not cover (`coverage` not Covered(), nothing
//! unrecoverable yet; review of PR 2): read as copied, it is what RESTORE gives only when the copy describes it as the
//! final catalog does. So it is unrecoverable when the tail changed its description (an ALTER, a REBUILD, a TRUNCATE
//! that gave it new units) or made it (`copied` null: the copy's model has no table of its object id). The scan and
//! the change listing's statuses (review of #811).
void JudgeAsCopied(RecoveryCoverage &coverage, const CatalogTable *copied, const CatalogTable &final_table);
//! The table `id` of `model`, an indexed view's included; null when it has none.
const CatalogTable *FindByObject(const CatalogModel &model, int32_t id);
//! A state's copy as the backup holds it, for JudgeAsCopied: a table of it found by object id (a table renamed in the
//! tail is found so) -- first in the copy's model the statement built already (`searched_first`: for its scope, or
//! an ATTACH's, filtered by name), then in its whole model, built from the copy's bootstrap tables (the catalog's
//! before RecoverCatalog turns them to the final ones) through its pages the first time a table is not found there
//! (as the scan's BindCoverage searches), or given built (an ATTACH's). Not built when the model searched first holds
//! every table of the copy (`every_table`: its scope wants them all, CatalogScope::EveryTable -- an unfiltered
//! listing's; review of #840): a table not in it the copy does not have. Built once, under its lock: not
//! std::call_once, whose flag a throwing callable can leave stuck on some targets (backup_pass_search.cpp's
//! PrimeTail; review of #811). Read through the statement's files bound to the thread.
class CopiedModel {
public:
	CopiedModel() = default;
	explicit CopiedModel(std::shared_ptr<const CatalogModel> whole) : built_(true), model_(std::move(whole)) {}
	CopiedModel(const CopiedModel &) = delete;
	CopiedModel &operator=(const CopiedModel &) = delete;
	//! The copy's store and tables, and the model searched first (may be null; `every_table`: it holds every table of
	//! the copy), before the first Find.
	void Set(const PageStore *store, const BootstrapTables *tables,
			 std::shared_ptr<const CatalogModel> searched_first = nullptr, bool every_table = false) {
		store_ = store;
		tables_ = tables;
		searched_first_ = std::move(searched_first);
		every_table_ = searched_first_ && every_table;
	}
	//! The copy's table of object `id`, null when the copy has none (made in the tail).
	const CatalogTable *Find(int32_t id);
	//! The whole model. A build that failed fails each later ask the same way (FormatError), not built again; a file
	//! changed under the statement ends it (FileChangedError).
	std::shared_ptr<const CatalogModel> Get();

private:
	const PageStore *store_ = nullptr;
	const BootstrapTables *tables_ = nullptr;
	std::shared_ptr<const CatalogModel> searched_first_;
	bool every_table_ = false;
	std::mutex lock_;
	bool built_ = false;
	std::shared_ptr<const CatalogModel> model_;
	std::string error_;
};
//! Spec 090's verdict on `t`, a table of the final catalog `stage` holds, with its own recovery `own` (null when
//! recovery plans none of its units) -- the listings' rule (#813): CoverageOf, then, for a table one recovery does not
//! cover with nothing unrecoverable yet, unrecoverable in a log version (`log_version`: its pages as copied are its
//! base's, another time's; the scan refuses it, spec 090 C2a), else JudgeAsCopied against `copy`'s table of its id.
//! mssql_backup_tables' fuzzy_status and the ATTACH (RecoveryStatus), mssql_backup_changed_tables' status. The scan's
//! BindCoverage takes the same steps and binds a table read as copied to the copy's description.
RecoveryCoverage JudgeRecovery(const RecoveredBackup &stage, const RecoveredTable *own, const CatalogTable &t,
							   bool log_version, CopiedModel &copy);
//! Restore mode's word for a table of the final catalog `t` in `stage` (JudgeRecovery; `copy` the copy's model):
//! "recovered" when every base unit is, "unrecoverable" when one is not exact (D7) or it is read as copied and the
//! tail described it anew (or in a log version), "" when recovery does not cover it and it reads as copied (a guarded
//! or an internal table: its D11 status says). Spec 090 D11: `t` recovered alone to say it (RecoveredTableOf),
//! through the statement's files bound to the thread.
std::string RecoveryStatus(ClientContext &context, const OpenedForStatement &opened,
						   const std::shared_ptr<const RecoveredBackup> &stage, const CatalogTable &t,
						   CopiedModel &copy);
//! Whether `t`'s RecoveryStatus is a status (recovered / unrecoverable) whatever its own recovery finds: the stage
//! gave one of its base units up, or covers every one (planned, none guarded), or it has none (CoverageOf). Else (""
//! unless its own recovery gives a unit up, or the copy describes it otherwise, #813) only the recovery says (review of
//! #743).
bool RecoveryStatusIsSet(const RecoveredBackup &stage, const CatalogTable &t);
//! Spec 090 (row counts): a table's rows as RESTORE ... WITH RECOVERY counts them (sys.partitions; a clustered
//! columnstore's live rows), into `rows`: each in-row rowset's count as the log last set it (the final catalog's
//! rcrows, `t.row_count`), the rows a LOP_HOBT_DELTA logged after that, and the rows the table's records inserted and
//! deleted after it, undone ones taken back -- `t` recovered alone to count them (RecoveredTableOf). A clustered
//! columnstore's: its rowgroups' count, the rows its OPEN / CLOSED delta stores gained since, less those its delete
//! bitmaps did; a bitmap that may have replaced rowgroups' tuples too (CatalogRowgroup::Replaced) read recovered
//! (LiveDeletedRows), `exact` false when it cannot be. Under
//! accelerated database recovery the counts are the server's own, aborted transactions' rows among them: CountVersioned
//! goes first. False when recovery does not cover the table (its status not "recovered"), or when its count is not
//! known: the catalog's count then stands. A sum below 0, a rowstore's too, is no count: `exact` false. A FormatError
//! when a page the table's recovery needs cannot be read (LiveDeletedRowsUnderRecovery too): the listing gives no count
//! then, and a WARNING.
bool RecoveredRowCount(ClientContext &context, const OpenedForStatement &opened,
					   const std::shared_ptr<const RecoveredBackup> &stage, const CatalogTable &t, int64_t &rows,
					   bool &exact);
//! The tuples of clustered columnstore `t`'s live compressed rowgroups in the delete bitmaps of its partitions with
//! replaced rowgroups (CatalogTable::row_count_exact), counted from the bitmaps' records in `store`, into `deleted`.
//! Without recovery approximate for a backup taken under writes, as every count then (DeleteBitmap::ForEach). False
//! when a page of one cannot be read; a file that changed is thrown (FileChangedError). A tuple past its rowgroup's
//! rows is not counted: it deletes nothing (RowgroupReader).
bool LiveDeletedRows(const PageStore &store, const BootstrapTables &tables, const CatalogTable &t, int64_t &deleted);
//! LiveDeletedRows under recovery where RecoveredRowCount gives no count and the catalog's stands (the review of #922):
//! `t`'s own recovered pages where recovery covers it, else its pages as the backup copied them, read over `stage`:
//! approximate then for a backup taken under writes, as without recovery.
//! False too for a table of a log version that recovery does not cover: its copy is its base's, of another time.
bool LiveDeletedRowsUnderRecovery(ClientContext &context, const OpenedForStatement &opened,
								  const std::shared_ptr<const RecoveredBackup> &stage, const CatalogTable &t,
								  int64_t &deleted);
//! Accelerated database recovery: what a table's count in the catalog is worth while the backup names aborted
//! transactions (PageStore::Undone), whose rows it may count, or not (measured: 59,302 of a clustered table's 62,300
//! stored rows, 60,000 live).
enum class VersionedCount : uint8_t {
	Catalog,  // no aborted transaction's row is in the table: its count, and the log's changes to it, as the server's
	Counted,  // a clustered columnstore's rows as the scan reads them: `rows`
	Unknown,  // a page of the table may hold such a row, or one the count needs cannot be read: only a scan can tell
};
//! That of `t`, under `stage` as recovered, else (null) as `store` and `tables` have the backup's copy. A columnstore's
//! delta stores and delete bitmaps are read (its compressed rowgroups' rows are in their catalog rows, resolved as
//! those are); of any other table the pages recovery holds and those the PFS bytes mark, 64 of the marked at most (past
//! them Unknown). Catalog is the server's count, which its version cleaner can leave wrong for a heap (spec 090).
VersionedCount CountVersioned(ClientContext &context, const OpenedForStatement &opened,
							  const std::shared_ptr<const RecoveredBackup> &stage, const PageStore &store,
							  const BootstrapTables &tables, const CatalogTable &t, int64_t &rows);
//! The status, in the backup whose log tail is `tail` and pages `pages`, of the table whose rows are in
//! `units` (BaseUnitsOf the table: a user table's or a system one's, all described by the model), acted
//! on as `mode` says: one that is not consistent gets one WARNING in duckdb_logs (warn) or is refused by
//! name (error). `name` ("dbo.t") is what it is called there, `function` the caller; `memo`, when given,
//! keeps the units' answers (the backup's FuzzinessMemo, whose tail and pages these are). Returns the status.
//! `not_recovered`: why a scan asked for restore mode reads the table as copied (spec 090: a guarded table, a system
//! table), said in place of the advice to ask for it. `records` gives the units' records (OpenedBackup::UnitRecordsOf).
TableFuzziness CheckFuzzyUnits(ClientContext &context, const FuzzySummary &tail, const PageStore &pages,
							   const std::vector<uint64_t> &units, const std::string &name, FuzzyMode mode,
							   const char *function, const UnitRecords &records, FuzzinessMemo *memo = nullptr,
							   const std::string &not_recovered = std::string());
//! Accelerated database recovery: under fuzzy := 'error', refused by name when rows of aborted transactions may be
//! read: in the copy, or -- `recovered` -- in the recovered state alone (OpenedCatalog::recovered_unresolved), which
//! may resolve a row the copy does not. Under 'warn' the open, or RecoverCatalog, said so.
void RequireResolved(const OpenedCatalog &catalog, const std::string &given, FuzzyMode mode, const char *function,
					 bool recovered);
//! A table's status under recovery, `status`, once rows of aborted transactions may be read (`unresolved`, why; empty
//! when not): "unknown" in the place of "recovered", any other as it is -- "unrecoverable" and "not_recovered" say
//! more.
std::string StatusUnderDoubt(const std::string &status, const std::string &unresolved);
//! CheckFuzzyUnits with the tail of `catalog`'s backup read for the statement (stage 5), through its files:
//! what every function that reads a table's pages does before it reads them. A tail that cannot be read
//! leaves the status unknown: refused under 'error', said under 'warn' (naming `given`, the table as the
//! call named it). A file that changed under the statement is an error whatever the mode (review of #755), as
//! in CheckFuzzyUnits.
void CheckStatementFuzzy(ClientContext &context, const OpenedCatalog &catalog, const std::vector<uint64_t> &units,
						 const std::string &name, const std::string &given, FuzzyMode mode, const char *function,
						 const std::string &not_recovered = std::string());
//! A zero copy beside one data pass (2017): a PendingPageError when the backup's tail formats the page
//! (taken into use while the backup ran), else the FormatError it is, saying why. In-row and off-row
//! pages alike.
[[noreturn]] void ThrowPendingOrFormat(ClientContext &context, const OpenedForStatement &opened,
									   const ZeroCopyError &e);

//! A datetime as a record stores it (u32 ticks of 1/300 s, then i32 days since 1900-01-01) as TYPE
//! mssql reads one off the wire (days, then ticks: DateTimeEncoding::ConvertDatetime). NULL TIMESTAMP
//! unless 8 bytes.
Value RecordDatetimeValue(const std::string &record_form);
//! A smalldatetime as a record stores it (u16 minutes, then u16 days) through ConvertSmallDatetime.
//! NULL TIMESTAMP unless 4 bytes.
Value RecordSmallDatetimeValue(const std::string &record_form);

//! A uniqueidentifier's 16 bytes in SQL Server's order (the first three groups little-endian) as a
//! UUID; a FormatError naming `what` unless 16 bytes.
Value GuidValue(const std::string &bytes, const std::string &what);

//! The value a catalog's sql_variant holds (a partition boundary, an added column's default), typed as
//! TYPE mssql reads its base type (D6: datetime2 by its scale TIMESTAMP_S / _MS / TIMESTAMP / _NS,
//! datetimeoffset TIMESTAMP_TZ at the UTC instant, decimal exact, money DECIMAL(19, 4), a char /
//! varchar through its collation's code page). A FormatError naming `what` for a value its type's
//! size does not fit, one outside its type's range (a time past midnight, a date past 9999-12-31, an
//! offset outside +-14:00), a time(7) / datetimeoffset(7) with a 100 ns digit (not cut to the
//! microsecond), a code page with no table or a base type this does not read.
Value SqlVariantValue(const SqlVariant &variant, const std::string &what);

//! An LSN in RESTORE HEADERONLY's numeric form (vlf, then block in 10 digits, then slot in 5), a
//! DECIMAL(25, 0): mssql_backup_info's LSNs and the scan's _mssql_page_lsn.
Value LsnValue(const Lsn &lsn);

//! How the scan reads column `c` (owner, 2026-11-11: no refusal by type). A type the reader converts
//! takes the DuckDB type TYPE mssql reads it as with native types off (D6: MapSQLServerTypeToDuckDB on
//! the system type underneath an alias; the CLR system types, sql_variant and vector by the TDS path's
//! kernels, spec 093 T8); a type whose conversion is still to come -- xml, a user CLR type, json, a type
//! the reader does not know, a text whose collation is newer than the code-page tables, a vector declared
//! as no vector is -- is its stored bytes as
//! they are, a BLOB (`raw`), until its decoder (086, together with the TDS path's). What is not a
//! type gap is not readable: a computed column that is not persisted (no stored value) and a column
//! set (computed from the sparse columns, which are read from the row's sparse vector: 086 PR 3). One answer for
//! mssql_backup_tables' `columns` and the scan (RecordStager).
struct ColumnReading {
	LogicalType type = LogicalType::BLOB;
	bool readable = true;
	bool raw = false;
	//! Not readable among the table's columns, but by its name: a graph table's internal column (backup_graph), which
	//! the server's SELECT * leaves out -- a virtual column of the scan.
	bool by_name = false;
	//! Why the column is raw or not readable; empty for a converted one.
	std::string note;
};
//! `forms`: how a column of a kernel's type is read (TypeForms; the call's, else the attached catalog's).
ColumnReading ReadingOf(const CatalogColumn &c, const TypeForms &forms);

//! Column `c` of table `t` at a glance (mssql_backup_columns, task 16d; owner, 2026-11-11), from
//! ReadingOf: `not_stored` (a computed column not persisted, a column set), `stored_bytes` (a type whose conversion is
//! still to come, read as its stored bytes) or `converted` -- in row or off row alike since PR 3 (`off_row_pending` is
//! gone); `reason` says why (empty when converted), and that the table is not read when mssql_backup_tables says so.
struct ColumnState {
	const char *state = "converted";
	std::string reason;
};
ColumnState StateOf(const CatalogTable &t, const CatalogColumn &c, const TypeForms &forms);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
