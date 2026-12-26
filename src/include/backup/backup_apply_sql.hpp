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
//! The source's columns in their lake form, read from `qualifier`, each named as its lake column.
std::string LakeSelectList(const SourceTable &table, const std::string &qualifier);
//! The source's rows of the table at `version`, to read FROM, as `s`. One read as is (SourceTable::as_read) comes from
//! mssql_backup_scan: without recovery under the name its copy has when its pages are the copies. A key comes once --
//! two copies of a page split while the backup ran can both hold it, and in doubt a table not clustered on it can hold
//! an aborted transaction's row of it beside the committed one. The one of the lowest _mssql_rid stays, which
//! may be the aborted one: the first version that recovers the table puts it right. Compared by its bytes: two
//! spellings of a key equal under its collation alone stay two.
std::string SourceRowsAt(const std::string &source, const SourceTable &table, int64_t version);
//! The key's columns equal in `a` and `b`, each a relation with the lake's column names, or the source's.
enum class NamesOf { LAKE, SOURCE };
std::string KeyMatch(const std::vector<KeyColumn> &key, const std::string &a, const std::string &b,
					 NamesOf a_names = NamesOf::LAKE, NamesOf b_names = NamesOf::LAKE);
//! Whether any of the table's columns differs between `a` and `b`; "false" with none.
std::string ValuesDiffer(const SourceTable &table, const std::string &a, const std::string &b,
						 NamesOf names = NamesOf::LAKE);

//! An archive table's column: NULL in a live row, else the finish time of the backup whose step kept a delete (D3).
constexpr const char *DELETED_AT = "_mssql_deleted_at";
//! " AND `qualifier`._mssql_deleted_at IS NULL" in an archive mode: archived rows take no part in any match (D3).
std::string AndLive(const SourceTable &table, const std::string &qualifier);
//! The live rows of the lake table `name` (AS l) that meet `condition` removed as the table's mode has it: deleted, or
//! archived; `retain` archives the older ones and deletes the rest, but archives all when the rows went by a TRUNCATE,
//! a SWITCH OUT or a comparison (`judged` false).
std::vector<std::string> RemoveRowsSql(const std::string &name, const SourceTable &table, const std::string &condition,
									   bool judged);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
