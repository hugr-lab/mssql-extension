//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply.hpp
//
// Spec 089 PR 2 (task 8): mssql_backup_apply -- a backup history applied to an attached DuckLake, one lake snapshot
// per source version -- with mssql_backup_apply_plan (the statements the next steps would run) and
// mssql_backup_lake_snapshot (the lake snapshot that holds a time's state). [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

namespace duckdb {
class ExtensionLoader;

namespace mssql {
namespace backup {

void RegisterBackupApplyFunctions(ExtensionLoader &loader);
//! mssql_backup_lake_variant (backup_apply_variant.cpp), which the applier's statements call.
void RegisterBackupLakeVariantFunction(ExtensionLoader &loader);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
