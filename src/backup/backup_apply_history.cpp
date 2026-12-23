//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_history.cpp
//
// Spec 089 PR 2d (D10): keep_history. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_history.hpp"

#include "backup/backup_apply_evolve.hpp"
#include "backup/backup_apply_registry.hpp"
#include "backup/backup_apply_sql.hpp"

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *OWN_IDS = "_mssql_op, _mssql_cause, _mssql_backup_set, _mssql_lsn, _mssql_time";

//! Whether a history's column of lake type `from` takes values of `to` without rewriting one: the same, or a type
//! DuckLake promotes to that holds every value.
bool Takes(const std::string &from, const std::string &to) {
	return from == to || (PromotesInPlace(from, to) && !MayRound(from, to));
}

const RegisteredColumn *ById(const std::vector<RegisteredColumn> &columns, int32_t id) {
	for (const auto &c : columns) {
		if (c.column_id == id) {
			return &c;
		}
	}
	return nullptr;
}

std::vector<RegisteredColumn> ColumnsOf(const SourceTable &table) {
	std::vector<RegisteredColumn> columns;
	for (const auto &c : table.columns) {
		columns.push_back(
			{c.column_id, c.duckdb_name, c.duckdb_type, c.lake_type, c.note, c.sql_type, c.lake_name, std::string()});
	}
	return columns;
}

//! `history`'s columns made those of `now`, the DDL added to `sql`; empty `alter`: a history not made yet.
void Evolve(TableHistory &history, const std::vector<RegisteredColumn> &now, const std::string &alter,
			std::vector<std::string> &sql) {
	std::set<std::string> wanted, held;
	for (const auto &c : HistoryOwnColumns()) {
		wanted.insert(c.first);
	}
	for (const auto &c : now) {
		wanted.insert(StringUtil::Lower(c.lake_name));
	}
	for (const auto *columns : {&history.columns, &history.kept}) {
		for (const auto &c : *columns) {
			held.insert(StringUtil::Lower(c.lake_name));
		}
	}
	std::vector<std::string> away, to_temporary, renames, types, adds;
	std::set<int32_t> stays;
	bool crossed = false;
	for (const auto &was : history.columns) {
		const auto *c = ById(now, was.column_id);
		if (!c || !Takes(was.lake_type, c->lake_type)) {
			history.kept.push_back(was);
			continue;
		}
		stays.insert(was.column_id);
		crossed = crossed || (!StringUtil::CIEquals(c->lake_name, was.lake_name) &&
							  held.count(StringUtil::Lower(c->lake_name)) > 0);
	}
	auto used = held;
	used.insert(wanted.begin(), wanted.end());
	for (auto &k : history.kept) {
		k.renamed_from.clear();
		if (!wanted.count(StringUtil::Lower(k.lake_name))) {
			continue;
		}
		k.renamed_from = k.lake_name;
		for (int i = 1; used.count(StringUtil::Lower(k.lake_name)); i++) {
			k.lake_name = k.duckdb_name + "__v" + std::to_string(i);
		}
		used.insert(StringUtil::Lower(k.lake_name));
		away.push_back(alter + "RENAME " + Id(k.renamed_from) + " TO " + Id(k.lake_name));
	}
	for (const auto &was : history.columns) {
		if (!stays.count(was.column_id)) {
			continue;
		}
		const auto &c = *ById(now, was.column_id);
		if (c.lake_name != was.lake_name) {
			if (crossed) {
				const auto temporary = "__mssql_apply_col_" + std::to_string(was.column_id);
				to_temporary.push_back(alter + "RENAME " + Id(was.lake_name) + " TO " + Id(temporary));
				renames.push_back(alter + "RENAME " + Id(temporary) + " TO " + Id(c.lake_name));
			} else {
				renames.push_back(alter + "RENAME " + Id(was.lake_name) + " TO " + Id(c.lake_name));
			}
		}
		if (c.lake_type != was.lake_type) {
			types.push_back(alter + "ALTER COLUMN " + Id(c.lake_name) + " TYPE " + c.lake_type);
		}
	}
	for (const auto &c : now) {
		if (!stays.count(c.column_id)) {
			adds.push_back(alter + "ADD COLUMN " + Id(c.lake_name) + " " + c.lake_type);
		}
	}
	history.columns = now;
	if (alter.empty()) {
		return;
	}
	for (auto *phase : {&away, &to_temporary, &renames, &types, &adds}) {
		for (auto &s : *phase) {
			sql.push_back(std::move(s));
		}
	}
}

}  // namespace

const std::vector<std::pair<std::string, std::string>> &HistoryOwnColumns() {
	static const std::vector<std::pair<std::string, std::string>> columns = {{"_mssql_op", "VARCHAR"},
																			 {"_mssql_cause", "VARCHAR"},
																			 {"_mssql_backup_set", "UUID"},
																			 {"_mssql_lsn", "DECIMAL(25,0)"},
																			 {"_mssql_time", "TIMESTAMP"}};
	return columns;
}

bool IsHistoryOwnColumn(const std::string &name) {
	for (const auto &c : HistoryOwnColumns()) {
		if (StringUtil::CIEquals(c.first, name)) {
			return true;
		}
	}
	return false;
}

std::string HistoryNameOf(const std::string &lake_table) {
	return lake_table + "__history";
}

std::string HistoryStamp(const std::string &backup_set, const std::string &last_lsn, const std::string &finish_time) {
	return SQLString::ToString(backup_set) + "::UUID, " +
		   (last_lsn.empty() ? std::string("NULL") : last_lsn + "::DECIMAL(25,0)") + ", " + finish_time;
}

std::string HistoryLog::Removed(const std::string &op, const std::string &cause, const std::string &from) const {
	std::string names, values;
	for (const auto &c : before) {
		names += ", " + Id(c.first);
		values += ", " + c.second;
	}
	return "INSERT INTO " + name_ + " (" + OWN_IDS + names + ") SELECT " + SQLString::ToString(op) + ", " + cause +
		   ", " + stamp_ + values + " FROM " + from;
}

std::string HistoryLog::Added(const std::string &op, const std::string &cause, const SourceTable &table,
							  const std::string &select, const std::string &from) const {
	std::string names;
	for (const auto &c : table.columns) {
		names += ", " + Id(c.lake_name);
	}
	return "INSERT INTO " + name_ + " (" + OWN_IDS + names + ") SELECT " + SQLString::ToString(op) + ", " + cause +
		   ", " + stamp_ + (select.empty() ? "" : ", ") + select + " FROM " + from;
}

std::vector<std::string> EvolveHistorySql(const std::string &name, const RegisteredTable &registered,
										  const TableEvolution *evolution, SourceTable &table, HistoryLog *log) {
	std::vector<std::string> sql;
	const bool made = registered.history.lake_table.empty();
	const auto alter = made ? std::string() : "ALTER TABLE " + name + " ";
	auto &history = table.history;
	history.columns = registered.history.columns;
	history.kept = registered.history.kept;
	if (made) {
		history.columns = registered.columns;  // P's, whose rows the step may remove
		history.kept.clear();
	} else if (!registered.history.keep) {
		// Turned on again: what the table became meanwhile, then the step's own changes.
		Evolve(history, registered.columns, alter, sql);
	}
	const auto at_p = history.columns;
	const auto kept_at_p = history.kept.size();
	Evolve(history, ColumnsOf(table), alter, sql);
	if (made) {
		std::string create = "CREATE TABLE " + name + " (";
		for (const auto &c : HistoryLayout(history)) {
			create += (create.back() == '(' ? "" : ", ") + Id(c.first) + " " + c.second;
		}
		sql.push_back(create + ")");
	}
	if (log && evolution) {
		for (const auto &p : registered.columns) {
			auto held = evolution->during.find(p.column_id);
			if (held == evolution->during.end() || !ById(at_p, p.column_id)) {
				continue;
			}
			const RegisteredColumn *target = nullptr;
			for (size_t i = kept_at_p; i < history.kept.size(); i++) {
				target = history.kept[i].column_id == p.column_id ? &history.kept[i] : target;
			}
			target = target ? target : ById(history.columns, p.column_id);
			const auto value = Column("l", held->second.first);
			// Promoted in the lake table, the history's column not: exact there and back (AssignLakeNames).
			log->before.emplace_back(target->lake_name, held->second.second == target->lake_type
															? value
															: "CAST(" + value + " AS " + target->lake_type + ")");
		}
	}
	for (auto &k : history.kept) {
		k.renamed_from.clear();
	}
	return sql;
}

std::vector<std::pair<std::string, std::string>> HistoryLayout(const TableHistory &history) {
	auto layout = HistoryOwnColumns();
	for (const auto *columns : {&history.columns, &history.kept}) {
		for (const auto &c : *columns) {
			layout.emplace_back(c.lake_name, c.lake_type);
		}
	}
	return layout;
}

std::vector<std::string> LogRowChangesSql(const std::string &name, const SourceTable &table, const HistoryLog &log) {
	const auto changes = Id(CHANGES_TABLE);
	const auto lake = name + " AS l JOIN " + changes + " AS r ON ";
	const auto live = AndLive(table, "l");
	const auto differ = ValuesDiffer(table, "a", "r", NamesOf::SOURCE);
	if (table.key.empty()) {
		const auto pair = changes +
						  " AS a ON a.change_type = 'update_postimage' AND r._mssql_rid = coalesce(a._mssql_old_rid, "
						  "a._mssql_rid) AND " +
						  differ;
		return {log.Removed("delete", "r._mssql_cause",
							lake + "l._mssql_rid = r._mssql_rid WHERE r.change_type = 'delete'" + live),
				log.Removed("update_preimage", "NULL",
							lake + "l._mssql_rid = r._mssql_rid JOIN " + pair +
								" WHERE r.change_type = 'update_preimage'" + live),
				log.Added("update_postimage", "NULL", table, LakeSelectList(table, "a"),
						  changes + " AS r JOIN " + pair + " WHERE r.change_type = 'update_preimage'"),
				log.Added("insert", "NULL", table, LakeSelectList(table, "a"),
						  changes + " AS a WHERE a.change_type = 'insert'")};
	}
	const auto lake_key = KeyMatch(table.key, "l", "r", NamesOf::LAKE, NamesOf::SOURCE);
	const auto key = KeyMatch(table.key, "a", "r", NamesOf::SOURCE, NamesOf::SOURCE);
	const auto removed = " r." + std::string(REMOVED_ROWS) + " AND r._mssql_cause IS NULL";
	const auto added = " a." + std::string(ADDED_ROWS);
	const auto pair = changes + " AS a ON " + key + " AND" + added + " AND " + differ;
	return {log.Removed("delete", "r._mssql_cause",
						lake + lake_key + " WHERE r." + REMOVED_ROWS +
							" AND (r._mssql_cause IS NOT NULL OR NOT EXISTS (SELECT 1 FROM " + changes + " AS a WHERE" +
							added + " AND " + key + "))" + live),
			log.Removed("update_preimage", "NULL", lake + lake_key + " JOIN " + pair + " WHERE" + removed + live),
			log.Added("update_postimage", "NULL", table, LakeSelectList(table, "a"),
					  changes + " AS r JOIN " + pair + " WHERE" + removed),
			log.Added("insert", "NULL", table, LakeSelectList(table, "a"),
					  changes + " AS a WHERE" + added + " AND NOT EXISTS (SELECT 1 FROM " + changes + " AS r WHERE" +
						  removed + " AND " + key + ")")};
}

std::vector<std::string> RegisterHistorySql(const std::string &lake, int32_t object_id, const TableHistory &history) {
	const auto id = std::to_string(object_id);
	std::vector<std::string> sql = {"DELETE FROM " + RegistryTable(lake, "history_columns") +
									" WHERE object_id = " + id};
	std::string rows;
	for (const auto *columns : {&history.columns, &history.kept}) {
		for (const auto &c : *columns) {
			rows += std::string(rows.empty() ? "(" : ", (") + id + ", " + std::to_string(c.column_id) + ", " +
					SQLString::ToString(c.duckdb_name) + ", " + SQLString::ToString(c.lake_type) + ", " +
					SQLString::ToString(c.lake_name) + ", " + (columns == &history.kept ? "true)" : "false)");
		}
	}
	if (!rows.empty()) {
		sql.push_back("INSERT INTO " + RegistryTable(lake, "history_columns") +
					  " (object_id, column_id, duckdb_name, lake_type, history_name, kept) VALUES " + rows);
	}
	return sql;
}

std::vector<std::string> ForgetHistorySql(const std::string &lake, int32_t object_id) {
	const auto where = " WHERE object_id = " + std::to_string(object_id);
	return {"UPDATE " + RegistryTable(lake, "tables") + " SET history_table = NULL, history_since = NULL" + where,
			"DELETE FROM " + RegistryTable(lake, "history_columns") + where};
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
