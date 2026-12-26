//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_registry.cpp
//
// Spec 089 task 8: the applier's registry in the lake. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_registry.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/scalar/string_common.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

std::string Text(const Value &v) {
	return v.IsNull() ? std::string() : v.ToString();
}

int64_t BigintOr(const Value &v, int64_t otherwise) {
	return v.IsNull() ? otherwise : v.GetValue<int64_t>();
}

}  // namespace

std::string RegistryTable(const LakeTarget &lake, const std::string &table) {
	return lake.Schema(REGISTRY_SCHEMA) + "." + SQLIdentifier::ToString(table);
}

const std::vector<std::string> &SnapshotColumns() {
	static const std::vector<std::string> columns = {"backup_set_guid",
													 "backup_type",
													 "is_copy_only",
													 "database_name",
													 "family_guid",
													 "recovery_fork_id",
													 "differential_base_guid",
													 "first_lsn",
													 "last_lsn",
													 "checkpoint_lsn",
													 "database_backup_lsn",
													 "differential_base_lsn",
													 "backup_start_date",
													 "snapshot_time",
													 "full_files",
													 "diff_files",
													 "log_files",
													 "full_position",
													 "diff_position",
													 "log_positions",
													 "part_files"};
	return columns;
}

const std::vector<RegistryColumns> &RegistryLayout() {
	static const std::vector<RegistryColumns> layout = {
		{"imports",
		 {{"backup_set_guid", "UUID"},
		  {"backup_type", "VARCHAR"},
		  {"is_copy_only", "BOOLEAN"},
		  {"database_name", "VARCHAR"},
		  {"family_guid", "UUID"},
		  {"recovery_fork_id", "UUID"},
		  {"differential_base_guid", "UUID"},
		  {"first_lsn", "DECIMAL(25,0)"},
		  {"last_lsn", "DECIMAL(25,0)"},
		  {"checkpoint_lsn", "DECIMAL(25,0)"},
		  {"database_backup_lsn", "DECIMAL(25,0)"},
		  {"differential_base_lsn", "DECIMAL(25,0)"},
		  {"backup_start_date", "TIMESTAMP"},
		  {"backup_finish_date", "TIMESTAMP"},
		  {"full_files", "VARCHAR[]"},
		  {"diff_files", "VARCHAR[]"},
		  {"log_files", "VARCHAR[]"},
		  {"full_position", "INTEGER"},
		  {"diff_position", "INTEGER"},
		  {"log_positions", "INTEGER[]"},
		  // spec 101 E12: the backups that supply the data files the version's own leaves out; NULL: it
		  // leaves none out, or none supplies them
		  {"part_files", "VARCHAR[]"},
		  // snapshot (the step applied it) / skipped (a step passed over it) / loading (D11: its tables loaded a commit
		  // each, its step not committed yet)
		  {"role", "VARCHAR"},
		  // the step's P: the version the lake held before it
		  {"applied_from", "UUID"},
		  // how Q followed P: first / step / lost_base / history_break
		  {"transition", "VARCHAR"},
		  // other writers' snapshots the step accepted (foreign_writes := 'ignore', D13)
		  {"foreign_snapshots", "BIGINT[]"},
		  // the lake snapshot through which the step checked for foreign writes
		  {"checked_through", "BIGINT"},
		  // D2: the tables whose rows this version took as the backup copied them, and those it put right (as read
		  // until then), kept when `tables.as_read` is cleared and the snapshot has expired
		  {"tables_as_read", "STRUCT(table_name VARCHAR, reason VARCHAR)[]"},
		  {"tables_healed", "VARCHAR[]"}}},
		{"config", {{"key", "VARCHAR"}, {"value", "VARCHAR"}, {"commits", "BIGINT"}}},
		{"tables",
		 {{"object_id", "INTEGER"},
		  {"schema_name", "VARCHAR"},
		  {"table_name", "VARCHAR"},
		  // the lake table, made under the source's names
		  {"lake_schema", "VARCHAR"},
		  {"lake_table", "VARCHAR"},
		  // mirror / accumulate / retain (D10)
		  {"mode", "VARCHAR"},
		  {"keep_history", "BOOLEAN"},
		  // D4's key the rows are matched by; empty: keyless, by _mssql_rid
		  {"key_columns", "STRUCT(column_id INTEGER, \"name\" VARCHAR, duckdb_name VARCHAR)[]"},
		  // the version the table holds when it is not the head's (D8; D11's per_table load); NULL: the head's
		  {"applied_backup_set", "UUID"},
		  // live / dropped / inactive (gone at the source, kept in the lake: an archive mode)
		  {"status", "VARCHAR"},
		  {"as_read", "BOOLEAN"},
		  // D12's layout at creation, and why
		  {"sorting", "VARCHAR"},
		  {"partitioning", "VARCHAR"},
		  {"layout_reason", "VARCHAR"},
		  // why the table lags: unrecoverable at the step it skipped (D2)
		  {"reason", "VARCHAR"},
		  // retain's lake column and age (an INTERVAL's text)
		  {"retain_column", "VARCHAR"},
		  {"retain_older_than", "VARCHAR"},
		  // D10's history: its lake table (in lake_schema), and the first version logged without a gap up to now
		  {"history_table", "VARCHAR"},
		  {"history_since", "TIMESTAMP"}}},
		{"columns",
		 {{"object_id", "INTEGER"},
		  {"column_id", "INTEGER"},
		  {"name", "VARCHAR"},
		  {"duckdb_name", "VARCHAR"},
		  {"sql_type", "VARCHAR"},
		  {"max_length", "INTEGER"},
		  {"precision", "INTEGER"},
		  {"scale", "INTEGER"},
		  {"collation", "VARCHAR"},
		  {"code_page", "INTEGER"},
		  {"is_nullable", "BOOLEAN"},
		  {"is_identity", "BOOLEAN"},
		  {"is_computed", "BOOLEAN"},
		  {"duckdb_type", "VARCHAR"},
		  {"lake_type", "VARCHAR"},
		  // a geography's or geometry's CRS, which the lake's GEOMETRY does not keep (D6)
		  {"crs", "VARCHAR"},
		  // why the lake type is not the profile's: a json column kept as text (D6)
		  {"note", "VARCHAR"},
		  // the lake column that holds it, and whether the lake alone has it still (an archive mode: dropped at the
		  // source, or of another type there)
		  {"lake_name", "VARCHAR"},
		  {"kept", "BOOLEAN"}}},
		// a history's columns, those the table no longer has (or has in another type) `kept`
		{"history_columns",
		 {{"object_id", "INTEGER"},
		  {"column_id", "INTEGER"},
		  {"duckdb_name", "VARCHAR"},
		  {"lake_type", "VARCHAR"},
		  {"history_name", "VARCHAR"},
		  {"kept", "BOOLEAN"}}},
		// the source's views as of the head (an older version's: AT its snapshot), their T-SQL (PR 2c)
		{"views",
		 {{"object_id", "INTEGER"},
		  {"schema_name", "VARCHAR"},
		  {"view_name", "VARCHAR"},
		  {"definition", "VARCHAR"},
		  {"is_encrypted", "BOOLEAN"},
		  // why there is no definition
		  {"reason", "VARCHAR"}}}};
	return layout;
}

std::vector<std::string> RegistryDdl(const LakeTarget &lake) {
	std::vector<std::string> ddl;
	if (!lake.parent.empty()) {
		ddl.push_back("CREATE SCHEMA IF NOT EXISTS " + LakeTarget(lake.catalog).Schema(lake.parent));
	}
	ddl.push_back("CREATE SCHEMA IF NOT EXISTS " + lake.Schema(REGISTRY_SCHEMA));
	for (const auto &table : RegistryLayout()) {
		std::string sql = "CREATE TABLE IF NOT EXISTS " + RegistryTable(lake, table.table) + " (";
		for (size_t i = 0; i < table.columns.size(); i++) {
			sql += (i ? ", " : "") + SQLIdentifier::ToString(table.columns[i].first) + " " + table.columns[i].second;
		}
		ddl.push_back(sql + ")");
	}
	return ddl;
}

std::string ModeRequest::Text() const {
	return mode + (column.empty() ? std::string() : " older than " + older_than + " by " + column);
}

bool ModeRequest::IsSame(const ModeRequest &other) const {
	return StringUtil::CIEquals(Text(), other.Text());
}

ModeRequest ModeRequest::FromText(const std::string &text) {
	ModeRequest request;
	static const std::string OLDER = " older than ", BY = " by ";
	const auto older = text.find(OLDER);
	const auto by = older == std::string::npos ? older : text.find(BY, older);	// an INTERVAL's text has no "by"
	request.mode = text.substr(0, older);
	if (by != std::string::npos) {
		request.older_than = text.substr(older + OLDER.size(), by - older - OLDER.size());
		request.column = text.substr(by + BY.size());
	}
	return request;
}

bool IsNamePattern(const std::string &key) {
	return key.find_first_of("*?[") != std::string::npos;
}

bool MatchesName(const std::string &key, const std::string &name) {
	return key == name || (IsNamePattern(key) && Glob(name.data(), name.size(), key.data(), key.size()));
}

int Strength(const std::string &mode) {
	return mode == "accumulate" ? 2 : mode == "retain" ? 1 : 0;
}

std::map<std::string, ModeRequest>::const_iterator RuleFor(const std::map<std::string, ModeRequest> &rules,
														   const std::string &name) {
	auto found = rules.find(name);
	if (found != rules.end()) {
		return found;
	}
	auto rank = [](const std::pair<const std::string, ModeRequest> &rule) {
		int64_t literal = 0;
		for (size_t i = 0; i < rule.first.size(); i++) {
			const auto c = rule.first[i];
			if (c == '\\') {
				i++;  // an escaped character is a literal one, a wildcard's too
				literal++;
			} else if (c == '[') {
				// A class is a wildcard, whatever it lists; a ']' right after its '[' or '[!' is of the list.
				const size_t first = i + (i + 1 < rule.first.size() && rule.first[i + 1] == '!' ? 2 : 1);
				const auto end = rule.first.find(']', first + 1);
				i = end == std::string::npos ? rule.first.size() : end;
			} else if (c != '*' && c != '?') {
				literal++;
			}
		}
		return std::make_pair(literal, Strength(rule.second.mode));
	};
	for (auto it = rules.begin(); it != rules.end(); ++it) {
		if (MatchesName(it->first, name) && (found == rules.end() || rank(*found) < rank(*it))) {
			found = it;
		}
	}
	return found;
}

bool IsListed(const std::set<std::string> &keys, const std::string &name) {
	return keys.count(name) > 0 ||
		   std::any_of(keys.begin(), keys.end(), [&](const std::string &key) { return MatchesName(key, name); });
}

std::vector<std::string> ModeRulesSql(const LakeTarget &lake, const std::map<std::string, ModeRequest> &recorded,
									  const std::map<std::string, ModeRequest> &rules) {
	std::vector<std::string> sql;
	for (const auto &rule : rules) {
		auto was = recorded.find(rule.first);
		if (was != recorded.end() && was->second.IsSame(rule.second)) {
			continue;
		}
		const auto key = SQLString::ToString(MODE_KEY + rule.first);
		const auto value = SQLString::ToString(rule.second.Text());
		sql.push_back(was == recorded.end() ? "INSERT INTO " + RegistryTable(lake, "config") +
												  " (key, value, commits) VALUES (" + key + ", " + value + ", NULL)"
											: "UPDATE " + RegistryTable(lake, "config") + " SET value = " + value +
												  " WHERE key = " + key);
	}
	return sql;
}

std::vector<std::string> HistoryNamesSql(const LakeTarget &lake, const RegistryState &registry,
										 const std::set<std::string> &names, const std::set<std::string> &left_on) {
	std::vector<std::string> sql;
	const auto config = RegistryTable(lake, "config");
	for (const auto &name : names) {
		const auto key = SQLString::ToString(HISTORY_KEY + name);
		const auto value = SQLString::ToString(left_on.count(name) ? HISTORY_LEFT_ON : "true");
		if (!registry.histories.count(name)) {
			sql.push_back("INSERT INTO " + config + " (key, value, commits) VALUES (" + key + ", " + value + ", NULL)");
		} else if (registry.histories_left_on.count(name) != left_on.count(name)) {
			sql.push_back("UPDATE " + config + " SET value = " + value + " WHERE key = " + key);
		}
	}
	for (const auto &name : registry.histories) {
		if (!names.count(name)) {
			sql.push_back("DELETE FROM " + config + " WHERE key = " + SQLString::ToString(HISTORY_KEY + name));
		}
	}
	return sql;
}

RegistryState ReadRegistry(ApplySession &session, const LakeTarget &lake) {
	RegistryState state;
	const auto held = session.LakeNames(lake, false, REGISTRY_SCHEMA);
	state.complete = true;
	for (const auto &table : RegistryLayout()) {
		const bool there = held.count({REGISTRY_SCHEMA, table.table}) > 0;
		state.exists = state.exists || (there && table.table == "config");
		state.complete = state.complete && there;
	}
	if (!state.complete) {
		return state;
	}
	const auto config = session.Query(
		"SELECT key, value, commits, TRY_CAST(value AS VARCHAR[]) FROM " + RegistryTable(lake, "config") +
		" WHERE key IN ('head', 'source_family', 'source_database', 'tables', 'schemas', 'json_type', "
		"'registry_version') OR starts_with(key, " +
		SQLString::ToString(MODE_KEY) + ") OR starts_with(key, " + SQLString::ToString(HISTORY_KEY) + ")");
	for (size_t i = 0; i < config.size(); i++) {
		const auto key = Text(config[i][0]);
		if (key == "tables" || key == "schemas") {
			auto &patterns = key == "tables" ? state.scope.tables : state.scope.schemas;
			if (!config[i][3].IsNull()) {
				for (const auto &p : ListValue::GetChildren(config[i][3])) {
					patterns.push_back(Text(p));
				}
			}
			state.scope_set = true;
		} else if (key == "head") {
			state.head.applied = !config[i][1].IsNull();
			state.head.backup_set = Text(config[i][1]);
			state.commits = BigintOr(config[i][2], 0);
			state.head_row = true;
		} else if (key == "registry_version") {
			state.version = std::strtoll(Text(config[i][1]).c_str(), nullptr, 10);
		} else if (StringUtil::StartsWith(key, MODE_KEY)) {
			state.rules[key.substr(std::string(MODE_KEY).size())] = ModeRequest::FromText(Text(config[i][1]));
		} else if (StringUtil::StartsWith(key, HISTORY_KEY)) {
			const auto name = key.substr(std::string(HISTORY_KEY).size());
			state.histories.insert(name);
			if (Text(config[i][1]) == HISTORY_LEFT_ON) {
				state.histories_left_on.insert(name);
			}
		} else if (key == "json_type") {
			state.json_type = Text(config[i][1]);
		} else if (key == "source_family") {
			state.source_family = Text(config[i][1]);
		} else if (key == "source_database") {
			state.source_database = Text(config[i][1]);
		}
	}
	const auto head = SQLString::ToString(state.head.backup_set);
	const auto imports = session.Query(
		"SELECT max(checked_through), max(epoch_us(backup_finish_date)) FILTER (WHERE backup_set_guid::VARCHAR = " +
		head + "), max(recovery_fork_id::VARCHAR) FILTER (WHERE backup_set_guid::VARCHAR = " + head +
		"), max(last_lsn::VARCHAR) FILTER (WHERE backup_set_guid::VARCHAR = " + head + ") FROM " +
		RegistryTable(lake, "imports") + " WHERE role = 'snapshot'");
	if (imports.size() == 1) {
		state.checked_through = BigintOr(imports[0][0], -1);
		if (state.head.applied) {
			state.head.finish_micros = BigintOr(imports[0][1], 0);
			state.head.recovery_fork = Text(imports[0][2]);
			state.head.last_lsn = Text(imports[0][3]);
		}
	}
	return state;
}

int64_t LatestSnapshot(ApplySession &session, const LakeTarget &lake) {
	const auto rows = session.Query("SELECT max(snapshot_id) FROM ducklake_snapshots(" + lake.Literal() + ")");
	return BigintOr(rows[0][0], -1);
}

bool HasApplierSnapshots(ApplySession &session, const LakeTarget &lake) {
	const auto rows =
		session.Query("SELECT count(*) FROM ducklake_snapshots(" + lake.Literal() + ") WHERE " + lake.IsOwnCommit());
	return rows[0][0].GetValue<int64_t>() > 0;
}

std::vector<SourceVersion> ReadVersions(ApplySession &session, const std::string &source,
										std::vector<std::vector<Value>> &rows) {
	std::string columns;
	for (const auto &column : SnapshotColumns()) {
		columns += ", " + SQLIdentifier::ToString(column);
	}
	const auto read = session.Query("SELECT snapshot_id, history_break" + columns + " FROM mssql_backup_snapshots(" +
									SQLString::ToString(source) + ") ORDER BY snapshot_id ASC");
	const auto &names = SnapshotColumns();
	auto at = [&](const std::vector<Value> &row, const char *name) -> const Value & {
		for (size_t c = 0; c < names.size(); c++) {
			if (names[c] == name) {
				return row[c + 2];
			}
		}
		throw InternalException("mssql_backup_apply: no snapshot column %s", name);
	};
	std::vector<SourceVersion> versions;
	rows.clear();
	for (size_t i = 0; i < read.size(); i++) {
		const auto &row = read[i];
		SourceVersion v;
		v.number = row[0].GetValue<int64_t>();
		v.history_break = !row[1].IsNull() && row[1].GetValue<bool>();
		v.backup_set = Text(at(row, "backup_set_guid"));
		v.kind = Text(at(row, "backup_type"));
		const auto &finish = at(row, "snapshot_time");
		v.finish_micros = finish.IsNull() ? 0 : Timestamp::GetEpochMicroSeconds(finish.GetValue<timestamp_t>());
		v.recovery_fork = Text(at(row, "recovery_fork_id"));
		v.last_lsn = Text(at(row, "last_lsn"));
		v.family = Text(at(row, "family_guid"));
		v.database_name = Text(at(row, "database_name"));
		versions.push_back(std::move(v));
		rows.emplace_back(row.begin() + 2, row.end());
	}
	return versions;
}

std::string InsertImportsSql(const LakeTarget &lake, const std::vector<const std::vector<Value> *> &rows,
							 const std::string &role, const std::string &applied_from, const std::string &transition,
							 const std::vector<int64_t> &foreign_snapshots, int64_t checked_through,
							 const StepReadings &readings) {
	std::string sql = "INSERT INTO " + RegistryTable(lake, "imports") + " (";
	for (const auto &column : SnapshotColumns()) {
		sql += SQLIdentifier::ToString(column == "snapshot_time" ? std::string("backup_finish_date") : column) + ", ";
	}
	sql +=
		"role, applied_from, transition, foreign_snapshots, checked_through, tables_as_read, tables_healed) "
		"VALUES ";
	std::string foreign = "[";
	for (size_t i = 0; i < foreign_snapshots.size(); i++) {
		foreign += (i ? ", " : "") + std::to_string(foreign_snapshots[i]);
	}
	foreign += "]::BIGINT[]";
	std::string as_read = "[", healed = "[";
	for (const auto &t : readings.as_read) {
		as_read += (as_read.size() > 1 ? ", " : "") + std::string("{'table_name': ") + SQLString::ToString(t.first) +
				   ", 'reason': " + SQLString::ToString(t.second) + "}";
	}
	for (const auto &t : readings.healed) {
		healed += (healed.size() > 1 ? ", " : "") + SQLString::ToString(t);
	}
	as_read += "]::STRUCT(table_name VARCHAR, reason VARCHAR)[]";
	healed += "]::VARCHAR[]";
	for (size_t r = 0; r < rows.size(); r++) {
		sql += r ? ", (" : "(";
		for (const auto &value : *rows[r]) {
			sql += value.ToSQLString() + ", ";
		}
		sql += SQLString::ToString(role) + ", ";
		sql += applied_from.empty() ? "NULL, " : SQLString::ToString(applied_from) + "::UUID, ";
		sql += transition.empty() ? "NULL, " : SQLString::ToString(transition) + ", ";
		sql += foreign + ", ";
		sql += checked_through < 0 ? "NULL, " : std::to_string(checked_through) + ", ";
		sql += as_read + ", " + healed + ")";
	}
	return sql;
}

std::string HeadSql(const LakeTarget &lake, const std::string &backup_set, bool first) {
	const auto value = backup_set.empty() ? std::string("NULL") : SQLString::ToString(backup_set);
	if (first) {
		return "INSERT INTO " + RegistryTable(lake, "config") + " (key, value, commits) VALUES ('head', " + value +
			   ", 1)";
	}
	return "UPDATE " + RegistryTable(lake, "config") + " SET " +
		   (backup_set.empty() ? std::string() : "value = " + value + ", ") +
		   "commits = commits + 1 WHERE key = 'head'";
}

std::string ConfigStartSql(const LakeTarget &lake, const SourceVersion &first, const TableScope &scope,
						   const std::string &json_type) {
	return "INSERT INTO " + RegistryTable(lake, "config") + " (key, value, commits) VALUES ('registry_version', '" +
		   std::to_string(REGISTRY_VERSION) + "', NULL), ('source_family', " + SQLString::ToString(first.family) +
		   ", NULL), ('source_database', " + SQLString::ToString(first.database_name) + ", NULL), ('tables', " +
		   SQLString::ToString(TableScope::ConfigText(scope.tables)) + ", NULL), ('schemas', " +
		   SQLString::ToString(TableScope::ConfigText(scope.schemas)) + ", NULL), ('json_type', " +
		   SQLString::ToString(json_type) + ", NULL)";
}

std::string DropLoadingSql(const LakeTarget &lake, const std::string &backup_set) {
	return "DELETE FROM " + RegistryTable(lake, "imports") +
		   " WHERE role = 'loading' AND backup_set_guid = " + SQLString::ToString(backup_set) + "::UUID";
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
