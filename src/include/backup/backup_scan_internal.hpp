//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_scan_internal.hpp
//
// Spec 085: what mssql_backup_scan (backup_scan_function.cpp) and mssql_backup_table_changes
// (backup_table_changes_function.cpp) share -- a table bound for reading, a partition's cursor, a row's
// _mssql_rid. Internal to those two files. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_cd_record.hpp"
#include "backup/backup_cd_writer.hpp"
#include "backup/backup_lob.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_record_stager.hpp"
#include "backup/backup_scan_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/expression.hpp"

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
class ExtensionLoader;
namespace mssql {
namespace backup {

//! Spec 088 task 7c: a filter of the query on one of the table's columns, read for the rowgroup elimination (not taken:
//! it stays in the plan, DuckDB applies it to every row).
struct RowgroupFilter {
	int32_t column_id = 0;		  // the catalog column it reads
	unique_ptr<Expression> expr;  // as the optimizer gave it: the column a column reference
};

struct ScanBindData : public TableFunctionData {
	//! The function the call named, for what it says: mssql_backup_scan, or mssql_backup_catalog (schema sys).
	std::string function = "mssql_backup_scan";
	vector<std::string> paths;
	vector<std::string> diff;  // task 24: a differential over the full on `paths`
	BackupAt at;			   // task 24b: a version of the history of `paths`
	std::string schema;
	std::string table;
	std::shared_ptr<OpenedCatalog> catalog;
	const CatalogTable *entry = nullptr;  // in catalog->Model()
	std::vector<int32_t> column_ids;	  // the scan's columns: catalog column ids, in output order
	vector<LogicalType> types;
	vector<std::string> names;		   // of column_ids
	std::vector<UnreadColumn> unread;  // UNREAD_COLUMN_START + i
	//! `max_threads` as the call gave it; 0 = not given (DuckDB's `threads`). Clamped at init.
	idx_t max_threads = 0;
	//! `max_memory` in bytes as the call gave it; 0 = not given (DuckDB's `memory_limit`). Clamped at
	//! init; half of it is the budget of the scan's reservations (D17).
	idx_t max_memory = 0;
	//! D11's `fuzzy` as the call (or the attached catalog) gave it; "" = the setting mssql_backup_fuzzy.
	std::string fuzzy;
	//! Spec 090 restore mode (`recovery := true`): the table read as RESTORE ... WITH RECOVERY leaves it.
	bool recovery = false;
	//! Spec 090 PR 2: the recovered state, read at bind under `recovery` (OpenedBackup::Recovered), whose final catalog
	//! the table was bound against (`catalog`'s tables and model are its) when recovery covers it.
	mutable std::shared_ptr<const RecoveredBackup> stage;
	//! Under `recovery`, decided at bind: why the table is unrecoverable (D7), or why recovery does not cover it (a
	//! guard, an internal table); either way it was bound against the copy's catalog, read as copied. Both empty: the
	//! table is recovered.
	std::string unrecoverable;
	std::string not_recovered;
	//! Spec 090 D11: the table's own recovery, made at bind (null for a catalog table, pass 1's, or one recovery plans
	//! none of the units of).
	mutable std::shared_ptr<const RecoveredTable> table_recovery;
	//! Set at init when `recovery` holds and the table is recovered: its pages are read through its recovery's store
	//! (a catalog table's, the stage's). False otherwise, or for a table recovery could not make exact (D7).
	mutable bool recovered = false;
	//! The pages the scan reads: the recovered state's when recovered, else the backup's copies.
	const PageStore &Store() const {
		return !recovered ? *catalog->pages->store : table_recovery ? *table_recovery->store : *stage->store;
	}
	//! Spec 093 T8: `geometry_as` and (T8c) `datetime2_7_as` as the call (or the attached catalog, or for
	//! the latter the setting, read at bind) gave them; "" = the default.
	TypeFormOptions form_options;
	TypeForms Forms() const {
		return TypeFormsOf(form_options, function);
	}
	//! An attached backup's table entry the scan reads (task 23), for the binder, and that backup, read
	//! through its catalog, never found again by name; none for a file's (and for a plan deserialized,
	//! which resolves `paths` and checks the columns).
	optional_ptr<TableCatalogEntry> table_entry;
	std::shared_ptr<const AttachedBackup> attached;

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<ScanBindData>();
		copy->function = function;
		copy->paths = paths;
		copy->diff = diff;
		copy->at = at;
		copy->schema = schema;
		copy->table = table;
		copy->max_threads = max_threads;
		copy->max_memory = max_memory;
		copy->fuzzy = fuzzy;
		copy->recovery = recovery;
		copy->recovered = recovered;
		copy->stage = stage;
		copy->table_recovery = table_recovery;
		copy->unrecoverable = unrecoverable;
		copy->not_recovered = not_recovered;
		copy->form_options = form_options;
		copy->catalog = catalog;
		copy->entry = entry;
		copy->column_ids = column_ids;
		copy->types = types;
		copy->names = names;
		copy->unread = unread;
		copy->table_entry = table_entry;
		copy->attached = attached;
		for (const auto &f : rowgroup_filters) {
			RowgroupFilter c;
			c.column_id = f.column_id;
			c.expr = f.expr->Copy();
			copy->rowgroup_filters.push_back(std::move(c));
		}
		return std::move(copy);
	}
	bool Equals(const FunctionData &other_p) const override {
		const auto &other = other_p.Cast<ScanBindData>();
		if (rowgroup_filters.size() != other.rowgroup_filters.size()) {
			return false;  // under other filters a scan reads other rowgroups
		}
		// The same filters in any order (the review of #763): PushdownComplexFilter keeps each once, so the sizes
		// equal and every one of this scan's in the other's is the same set.
		for (const auto &f : rowgroup_filters) {
			bool found = false;
			for (const auto &o : other.rowgroup_filters) {
				found = found || (f.column_id == o.column_id && f.expr->Equals(*o.expr));
			}
			if (!found) {
				return false;
			}
		}
		return paths == other.paths && diff == other.diff && at.Same(other.at) && schema == other.schema &&
			   table == other.table && max_threads == other.max_threads && max_memory == other.max_memory &&
			   fuzzy == other.fuzzy && recovery == other.recovery && Forms() == other.Forms();
	}
	//! Spec 088 task 7c: the query's filters on the table's columns (PushdownComplexFilter), by which Init rules out a
	//! clustered columnstore's compressed rowgroups. Not serialized: a plan deserialized reads every rowgroup, its
	//! filters still above it. DuckDB's common-subplan optimizer matches plans by their serialized bytes, so two scans
	//! under other filters match; it shares no plan of one operator, and a larger one holding this scan holds the
	//! LogicalFilter right above it, which keeps these filters (none is taken): the two differ. Equals compares them.
	std::vector<RowgroupFilter> rowgroup_filters;
	//! Every EXECUTE binds again: the file is read at bind.
	bool SupportStatementCache() const override {
		return false;
	}
};

// One partition's place in the scan: its layout, in-row unit, IAM-listed pages, and the rid's parts. Spec 088: or a
// clustered columnstore's delta store, a rowstore read the same way (D4), its rows' _mssql_rid D3's 0x03 form.
struct PartitionCursor {
	const CatalogPartition *partition = nullptr;
	const RowsetLayout *layout = nullptr;  // the partition's (CatalogTable::Layout), or the delta store's
	const SysAllocUnit *unit = nullptr;
	LobUnits off_row;  // its LOB_DATA and ROW_OVERFLOW_DATA units, 0 where it has none
	//! Those units (spec 097 D8: a unit of the scan is sized by its work, the values stored off row included): their
	//! pages counted by the scan alone, when it cuts the partition (OffRowPages), not by every BuildPartition.
	std::vector<const SysAllocUnit *> off_row_units;
	//! In page order, each once; an attached backup's kept list (task 23), else this scan's.
	std::shared_ptr<const std::vector<PagePointer>> pages;
	std::vector<size_t> key;  // layout indexes of the clustered key, in ordkey order
	bool has_uniquifier = false;
	size_t uniquifier = 0;
	//! Spec 088 D3: a delta store's rows -- _mssql_rid 0x03 ‖ u64 columnstore rowset ‖ u32 rowgroup ‖ its hidden key
	//! (the layout column `hidden_key`, rscolid 0), and its (max) / json values' prefix (RecordStager::UseValuePrefix).
	bool delta_store = false;
	uint64_t columnstore_rowset = 0;
	int32_t rowgroup = 0;
	size_t hidden_key = 0;
};

//! What a chunk's reservation is held to (D17) when a vector of the table's widest declared rows would
//! need more: its chunks close on the bytes actually staged (RecordStager::LimitBytes), so a
//! varchar(8000) holding a few bytes still fills a vector, and the reservation stays this size.
constexpr uint64_t CHUNK_RESERVATION_BYTES = 8ull << 20;

//! Partition `p`'s cursor: its in-row unit, the pages its IAM chain lists (in page order, each once), and
//! the parts of its rows' _mssql_rid.
PartitionCursor BuildPartition(const ScanBindData &data, const CatalogPartition &p);
//! Spec 097 D8: how many pages a unit of a partition takes -- its catalog `rows`, its in-row `pages`, the pages its
//! values stored off row lie on (`off_row_pages`), the scan's `threads`. A pure function (review of #711: tested).
size_t UnitPagesOf(int64_t rows, size_t pages, uint64_t off_row_pages, idx_t threads);

//! The pages the IAM chain of `unit` lists, in page order, each once (an attached backup's kept list, else this
//! scan's).
std::shared_ptr<const std::vector<PagePointer>> ListUnitPages(const ScanBindData &data, const SysAllocUnit &unit);

//! Spec 088: the cursor of rowgroup `g`'s delta store (OPEN / CLOSED) of clustered columnstore partition `p`, whose
//! rowsets are `columnstore`: its in-row unit, pages, the layout the catalog model checked, D3's _mssql_rid parts, and
//! the columnstore's own LOB unit, where its rows' longer (max) values lie.
PartitionCursor BuildDeltaCursor(const ScanBindData &data, const CatalogPartition &p, const CatalogRowgroup &g,
								 const columnstore::ColumnstorePartition &columnstore);

//! A row's _mssql_rid (D8).
std::string RowId(const ScanBindData &data, const PartitionCursor &cursor, const RowRecord &row, const RowLocation &at);
//! Spec 088 D3: a compressed tuple's _mssql_rid, 0x02 ‖ u64 columnstore rowset ‖ u32 rowgroup ‖ u32 tuple.
std::string CompressedRowId(uint64_t columnstore, int32_t rowgroup, uint32_t tuple);

//! mssql_backup_table_changes / _insertions / _deletions, on `paths` (a path or a list of them).
void RegisterBackupTableChangesFunctions(ExtensionLoader &loader, const vector<LogicalType> &paths);

//! Spec 093 T8: the WARNINGs a statement's stagers' type notes call for (RecordStager::TypeNotes), each said
//! once a column and kind a statement -- a curve under GEOMETRY, bytes that are not MS-SSCLRT, a hierarchyid's
//! or a sql_variant's (those values NULL, their rows read: owner, 2026-11-20), a sql_variant string read as its
//! bytes (T8b) -- whichever task met it first.
class TypeWarnings {
public:
	void Say(ClientContext &context, const char *function, const std::vector<RecordStager::TypeNote> &notes);

private:
	std::mutex lock_;
	std::set<std::string> said_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
