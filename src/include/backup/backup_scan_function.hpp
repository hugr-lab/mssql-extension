//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_scan_function.hpp
//
// Spec 085 PR 2d, task 16: mssql_backup_scan(path, schema, table) -- a user table's rows read from a
// full backup with no SQL Server, typed as TYPE mssql reads them (D6), with the virtual _mssql_page,
// _mssql_rid and _mssql_page_lsn (D8). Task 23: the same scan behind an attached backup's table
// entries. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_catalog_model.hpp"
#include "backup/backup_opened.hpp"
#include "backup/backup_type_forms.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/table_column.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! A column the scan does not read: its name, the type it would have, why. One of a `column_id` is read when it is
//! named, and in no SELECT * (a graph table's internal column: ColumnReading::by_name).
struct UnreadColumn {
	std::string name;
	LogicalType type;
	std::string reason;
	int32_t column_id = 0;
};

//! A table's columns as the scan reads them: the readable ones (catalog column ids, types, names, in
//! the table's order) and the unread ones, virtual columns of the scan whose naming refuses the query.
struct ScanColumns {
	std::vector<int32_t> column_ids;
	vector<LogicalType> types;
	vector<std::string> names;
	std::vector<UnreadColumn> unread;
};
ScanColumns ScanColumnsOf(const CatalogTable &table, const TypeForms &forms);
//! The scan's virtual columns: the unread ones, then D8's (_mssql_page, _mssql_rid, _mssql_page_lsn,
//! _mssql_lob) -- what a table entry of an attached backup reports, so the binder's column ids are the
//! scan's.
virtual_column_map_t ScanVirtualColumns(const std::vector<UnreadColumn> &unread);

//! mssql_backup_scan bound on `schema`.`table` of `attached` (task 23): what the catalog's table entry
//! `entry` hands DuckDB. `key`: its version's key in the catalog (task 24b: its backups and files), what a
//! plan deserialized finds it by, whatever a refresh renumbers meanwhile.
TableFunction AttachedScanFunction(ClientContext &context, TableCatalogEntry &entry,
								   std::shared_ptr<const AttachedBackup> attached, const std::string &key,
								   const std::string &schema, const std::string &table, const std::string &fuzzy,
								   bool recovery, const TypeFormOptions &form_options,
								   unique_ptr<FunctionData> &bind_data);

void RegisterBackupScanFunction(ExtensionLoader &loader);

//! Spec 097 task 10 (5, A), for tests: the scan's automatic sweep asked at a task's first unit, not at its second (the
//! committed samples' tables are a unit or two). False by default.
void SetScanSweepAtFirstUnit(bool first);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
