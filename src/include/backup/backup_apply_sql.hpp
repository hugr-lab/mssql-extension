//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_sql.hpp
//
// Spec 089: the pieces of SQL the applier's statements share (backup_apply_tables.cpp defines them). [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

#include "backup/backup_apply_tables.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

//! An identifier, quoted where it needs it.
std::string Id(const std::string &name);
//! `q`.`column`, or the bare column with no qualifier.
std::string Column(const std::string &qualifier, const std::string &name);
//! The columns a table's lake form has: its own, in the lake's types, and `_mssql_rid` when it is keyless (D4 (c)).
std::vector<std::string> LakeColumnNames(const SourceTable &table);
std::string JoinIds(const std::vector<std::string> &names, const std::string &qualifier = std::string());
//! The source's columns in their lake form, read from `qualifier`, each named as its column.
std::string LakeSelectList(const SourceTable &table, const std::string &qualifier);
std::string SourceTableName(const std::string &source, const SourceTable &table);
std::string KeyMatch(const std::vector<KeyColumn> &key, const std::string &a, const std::string &b);
//! Whether any of the table's columns differs between `a` and `b`; "false" with none.
std::string ValuesDiffer(const SourceTable &table, const std::string &a, const std::string &b);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
