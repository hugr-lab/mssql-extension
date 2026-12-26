//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_history.hpp
//
// Spec 089 PR 2d (D10): keep_history -- every row change of a table appended to `<table>__history` beside its lake
// table: the history's own columns, which only grow, and the INSERTs that log a step's changes before the step's
// statements make them. A removed row's values are the lake's own, so the history and the live rows tell the same
// ones. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_apply_tables.hpp"

#include <set>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

struct TableEvolution;

//! A history's own columns, before the table's: name, type.
const std::vector<std::pair<std::string, std::string>> &HistoryOwnColumns();
bool IsHistoryOwnColumn(const std::string &name);

//! `<lake table>__history`, the name a history has beside `lake_table` where nothing else holds it.
std::string HistoryNameOf(const std::string &lake_table);

//! What a step's rows are logged into, and with: the INSERTs of one history. The rows removed are read from the lake
//! table as `l`, in the columns that hold the step's P there; the rows added from a relation of the source's.
class HistoryLog {
public:
	HistoryLog(std::string name, std::string stamp) : name_(std::move(name)), stamp_(std::move(stamp)) {}

	//! `op` rows with the values of `l` in `from`; `cause`: a SQL expression.
	std::string Removed(const std::string &op, const std::string &cause, const std::string &from) const;
	//! `op` rows with `select`, the values of `table`'s columns at Q in their order.
	std::string Added(const std::string &op, const std::string &cause, const SourceTable &table,
					  const std::string &select, const std::string &from) const;

	//! History column, and its value as an expression over `l`.
	std::vector<std::pair<std::string, std::string>> before;
	//! The cause of what a comparison (D7) finds, a SQL expression: 'as_read' where Q's rows are the backup's copy
	//! (D2), 'as_read_healed' where the lake's were; the source's changes of the step are among them.
	std::string compared = "'reload'";
	//! A comparison logs the second rows of a key it deletes: an earlier build may have loaded them, reading in
	//! doubt, not another writer.
	bool second_rows = false;

private:
	std::string name_;
	std::string stamp_;
};

//! The backup set, LastLSN and finish time a step's rows are logged with, as the SELECT list has them.
std::string HistoryStamp(const std::string &backup_set, const std::string &last_lsn, const std::string &finish_time);

//! The history of `registered` brought to `table`'s columns at Q: made when it has none (`table.history.lake_table` its
//! name), else its columns renamed, promoted and added in place. None is dropped and no value rewritten: a column the
//! source dropped or gave another type stays, as `<name>__v1`, `__v2` ... where the table's own takes the name, so the
//! columns the table has are named in the history as in the table. Fills `table.history`'s columns; the DDL is on
//! `name`, quoted. `log`, if given, learns where the lake holds P's values during the step (`evolution`).
std::vector<std::string> EvolveHistorySql(const std::string &name, const RegisteredTable &registered,
										  const TableEvolution *evolution, SourceTable &table, HistoryLog *log);

//! The columns DESCRIBE gives of a history, in any order: name, type.
std::vector<std::pair<std::string, std::string>> HistoryLayout(const TableHistory &history);

//! D3's classification of a change set, as RowChangesSql applies it, logged: run once the change set is read and before
//! the lake table is touched. An update whose values are all equal, and a move, are not logged.
std::vector<std::string> LogRowChangesSql(const std::string &name, const SourceTable &table, const HistoryLog &log);

//! The registry's rows of a history, its `tables` columns aside (RegisterTableSql writes them).
std::vector<std::string> RegisterHistorySql(const LakeTarget &lake, int32_t object_id, const TableHistory &history);
//! The registry forgets the history of `object_id`: another table took it over, or its lake table went with its load.
std::vector<std::string> ForgetHistorySql(const LakeTarget &lake, int32_t object_id);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
