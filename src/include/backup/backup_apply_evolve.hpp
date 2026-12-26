//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_evolve.hpp
//
// Spec 089 PR 2c: a lake table brought to its source table's shape in place (D5's DDL), and its rows compared with the
// source's where no feed says what changed (D7). The statements only: the applier runs them in its step. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include "backup/backup_apply_tables.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

//! What brings a lake table from the columns the registry records to the source's at Q.
struct TableEvolution {
	//! D5's DDL, on the lake table under the name it has in the step; empty: the columns are those it has.
	std::vector<std::string> ddl;
	//! What follows the layout's own ALTERs: a remade key column's values cast from the old one, then the columns
	//! dropped. DuckLake sets no sort or partitions on a table whose rows the transaction wrote inlined.
	std::vector<std::string> last;
	//! In an archive mode, what follows the step's row work: a column of another type is made beside the old one, which
	//! holds the rows' values until then -- any row may be archived in the step, and `retain` judges by them --; then
	//! the archived rows' values are cast into it and the old one is dropped. A table that keeps a history drops its
	//! columns here too: the rows the step removes are logged with them.
	std::vector<std::string> after;
	//! SourceTable::judged_id's: the lake column holding its values during the step, and its type.
	std::string judged_column;
	std::string judged_type;
	//! The columns (ids) whose values the change set of a step does not give -- added, dropped and added again, of
	//! another type: a row the source did not touch is not listed, so they are read from Q (FillSql).
	std::set<int32_t> filled;
	//! Those of `filled` that hold a value before the fill: a type DuckLake promoted, a key column cast.
	std::set<int32_t> converted;
	//! Those of `filled` made in the step, a key column cast among them: P's values, if it had any, are in `during`'s.
	std::set<int32_t> made;
	//! The names of the lake columns dropped (one made again in another type among them), as the registry has them.
	std::vector<std::string> dropped;
	//! The lake column that holds each of P's columns (ids) until the step's rows are done, and its type.
	std::map<int32_t, std::pair<std::string, std::string>> during;
	//! Keyless before and after: the lake's rows hold rids.
	bool kept_rid = false;
};

//! Whether DuckLake changes a column's type in place (its TypePromotionIsAllowed: DuckDB's widest type of the two is
//! the new one), and the old rows read back as the server converts them: a change into TIMESTAMPTZ is cast in the
//! reader's TimeZone (T7), and one into TIMESTAMP_NS fails every read of a table holding a date outside 1677-2262
//! (a sentinel's 9999-12-31), so neither is one.
bool PromotesInPlace(const std::string &from, const std::string &to);

//! Whether a type DuckLake promotes to holds not every value of `from`: a REAL or a DOUBLE an integer's or a decimal's.
bool MayRound(const std::string &from, const std::string &to);

//! Whether a layout given for a column of type `from` holds for it in type `to`: the same, one it promotes to, or a
//! date made a timestamp of any kind (DuckLake's transforms of a date are there for each).
bool LayoutHolds(const std::string &from, const std::string &to);

//! The lake columns of `table`'s (SourceColumn::lake_name) and the ones the lake keeps (`kept`), from what the registry
//! records of lake table `name`. In `mirror`, the source's names, none kept. In an archive mode the lake's columns only
//! grow (DQ-49): one dropped at the source is kept, and so is one changed to a type its values do not convert to
//! and back -- every row's, as any may be archived in the step --; a column whose name one kept has is `<name>__v2`,
//! `__v3` ..., and so is one kept under the name of the archive's own column. A table an earlier step of the plan makes
//! or alters (`registered.planned`) is not read: its values are taken to convert.
void AssignLakeNames(ApplySession &session, const std::string &name, const RegisteredTable &registered,
					 SourceTable &table);

//! D5's DDL for `registered`'s lake table (`name`, quoted) to hold `table`'s columns, matched by column id: renames
//! (through temporary names when one takes another's), the types DuckLake promotes, the columns added, the ones dropped
//! last; a change DuckLake refuses is a new column (a key column's values cast into it, for D7 to match by). The sort
//! and the partitions named in `reset_sorting` / `reset_partitioning` are reset first, `table`'s set after.
TableEvolution EvolveTable(const std::string &name, const RegisteredTable &registered, const SourceTable &table);

//! The DDL of `evolution` with the layout's: DuckLake refuses to drop a column its table is sorted or partitioned by.
std::vector<std::string> EvolutionSql(const std::string &name, const TableEvolution &evolution,
									  const SourceTable &table, bool reset_sorting, bool reset_partitioning);

//! The columns a `SET SORTED BY` / `SET PARTITIONED BY` text names, in lower case.
std::set<std::string> LayoutColumns(const std::string &text, bool sorting);

//! After a step's change set: the values of `evolution.filled` in the rows it did not list, read from `version`.
std::vector<std::string> FillSql(const LakeTarget &lake, const std::string &source, int64_t version,
								 const SourceTable &table, const RegisteredTable &registered,
								 const TableEvolution &evolution);

//! D7: the lake table's rows made the source's at `version` with no change set between them, writing only what
//! differs. By the key when it is the one the lake's rows were matched by (`kept_key`); else each row of the lake is
//! paired with one of the source holding the same values, then those left over by the key where one lake row holds it,
//! or by the rid of a table keyless before and after; a pair
//! found is only a proposal -- its values are compared and set. `log`: the table's history, given the changes first,
//! cause HistoryLog::compared; a value of a column added in the step is none, one of a column of another type is told
//! by the older value, compared in both types. By the key, a second live row of one is deleted first, unlogged (another
//! writer made it) unless HistoryLog::second_rows. `same_version`: the lake holds `version` already (repair), so a live
//! row the source lacks is another writer's too, and is deleted in every mode.
std::vector<std::string> CompareSql(const LakeTarget &lake, const std::string &source, int64_t version,
									const SourceTable &table, const RegisteredTable &registered,
									const TableEvolution &evolution, bool kept_key, const HistoryLog *log = nullptr,
									bool same_version = false);

//! mssql_backup_compare's side of CompareSql at the version the lake holds: the count of the live rows of lake table
//! `name` that are a key's after its first, which a repair deletes before all else.
std::string CountSecondRowsSql(const std::string &name, const SourceTable &table);
//! `count`: the source's rows, how many of them a repair takes a live row of the lake for, and how many of those it
//! would update, in one row; `before` and `after` around it (empty: nothing). `second_rows`: the table has such rows,
//! left out.
struct MatchedRows {
	std::string before;
	std::string count;
	std::string after;
};
MatchedRows MatchedRowsSql(const LakeTarget &lake, const std::string &source, int64_t version, const SourceTable &table,
						   const RegisteredTable &registered, bool second_rows);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
