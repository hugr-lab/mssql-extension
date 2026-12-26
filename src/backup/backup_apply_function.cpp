//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_function.cpp
//
// Spec 089 PR 2 (task 8): mssql_backup_apply, mssql_backup_apply_plan, mssql_backup_lake_snapshot. A step runs on the
// side connection (ApplySession) in a transaction of its own and commits one lake snapshot: the tables' changes (PR
// 2b, mirror: backup_apply_tables), the registry's rows for the versions it applies and passes over, its head row,
// the commit's message and extra_info; a table the lake lacks is loaded first, a commit of its own (D11). [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply.hpp"

#include "backup/backup_apply_cleanup.hpp"
#include "backup/backup_apply_evolve.hpp"
#include "backup/backup_apply_history.hpp"
#include "backup/backup_apply_layout.hpp"
#include "backup/backup_apply_registry.hpp"
#include "backup/backup_apply_session.hpp"
#include "backup/backup_apply_sql.hpp"
#include "backup/backup_apply_steps.hpp"
#include "catalog/backup/mssql_backup_catalog.hpp"
#include "mssql_function_docs.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/transaction/transaction_context.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *APPLY = "mssql_backup_apply";
constexpr const char *APPLY_PLAN = "mssql_backup_apply_plan";
constexpr const char *LAKE_SNAPSHOT = "mssql_backup_lake_snapshot";
constexpr const char *IMPORT_STATUS = "mssql_backup_import_status";
constexpr const char *CLEANUP = "mssql_backup_cleanup_old_files";
constexpr const char *COMPARE = "mssql_backup_compare";
//! The `transition` of schema_only's row, which applies no version.
constexpr const char *SCHEMA_ONLY = "schema_only";
//! The one of repair's row, which applies none either.
constexpr const char *REPAIR = "repair";

//! The source an apply reads: a backup attached as a catalog. Its name as attached (a name is found whatever its
//! case; the statements and the system functions' filters take the attached one).
std::string RequireSource(ClientContext &context, const char *function, const std::string &name) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		throw InvalidInputException(
			"%s: %s is not a backup attached as a catalog (ATTACH … (TYPE mssql_backup, "
			"history true, recovery true))",
			function, name);
	}
	// No dirt in the lake (spec 089 R§4): its tables are read as RESTORE gives them.
	if (!db->GetCatalog().Cast<MSSQLBackupCatalog>().Recovery()) {
		throw InvalidInputException(
			"%s: %s is attached without recovery; the applier reads the source as RESTORE gives it (ATTACH … "
			"(TYPE mssql_backup, history true, recovery true))",
			function, name);
	}
	return db->GetName().GetIdentifierName();
}

//! The lake an apply writes: an attached DuckLake (D9: the one target with a profile), writable; its name as attached.
std::string RequireLake(ClientContext &context, const char *function, const std::string &name, bool writes) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db) {
		throw InvalidInputException("%s: no database %s is attached (ATTACH 'ducklake:…' AS %s)", function, name, name);
	}
	const auto type = db->GetCatalog().GetCatalogType();
	if (type != "ducklake") {
		throw InvalidInputException(
			"%s: %s is a %s catalog; the target must be a DuckLake (ATTACH 'ducklake:…'): "
			"no other target has a profile yet (spec 089 D9)",
			function, name, type.empty() ? "DuckDB" : type);
	}
	if (writes && db->IsReadOnly()) {
		throw InvalidInputException("%s: the DuckLake %s is attached read-only", function, name);
	}
	// The format's first version with schemas within schemas.
	if (!db->GetCatalog().SupportsNestedSchemas()) {
		throw InvalidInputException(
			"%s: the DuckLake %s is of a format before 1.1, which the import needs: attach it with AUTOMATIC_MIGRATION "
			"true, which upgrades it for good, or import into a new one",
			function, name);
	}
	return db->GetName().GetIdentifierName();
}

std::string StringArgument(const Value &value, const char *function, const char *what) {
	if (value.IsNull()) {
		throw InvalidInputException("%s: the %s is NULL", function, what);
	}
	return value.ToString();
}

//! A value of mssql_backup_snapshots as JSON: NULL null, a boolean as one, a list an array of its values' text, any
//! other its text (an LSN is a 25-digit number, past what a JSON number keeps).
std::string JsonValue(const Value &value) {
	if (value.IsNull()) {
		return "null";
	}
	if (value.type().id() == LogicalTypeId::BOOLEAN) {
		return value.GetValue<bool>() ? "true" : "false";
	}
	if (value.type().id() == LogicalTypeId::LIST) {
		std::string out = "[";
		const auto &children = ListValue::GetChildren(value);
		for (idx_t i = 0; i < children.size(); i++) {
			out += (i ? "," : "") + JsonValue(children[i]);
		}
		return out + "]";
	}
	return JsonString(value.ToString());
}

//! What a step's extra_info goes on with after LakeTarget::ExtraInfoStart.
std::string StepInfo(const std::string &backup_set) {
	return "\"backup_set_guid\":" + JsonString(backup_set);
}

//! The step's commit: its author, a message naming the version, and files-as-base's JSON in extra_info -- Q's
//! mssql_backup_snapshots values (`row`, SnapshotColumns()' order, backup_set_guid first: mssql_backup_lake_snapshot
//! finds a version's commit by that prefix), P and how Q follows it, the tables read as the backup copied them.
std::string CommitMessageSql(const LakeTarget &lake, const SourceVersion &q, const std::vector<Value> &row,
							 const PlannedStep &step, const StepReadings &readings) {
	const auto &columns = SnapshotColumns();
	std::string extra = lake.ExtraInfoStart();
	for (size_t i = 0; i < columns.size(); i++) {
		extra += (i ? "," : "") + JsonString(columns[i]) + ":" + JsonValue(row[i]);
	}
	extra += ",\"applied_from\":" + (step.p_backup_set.empty() ? std::string("null") : JsonString(step.p_backup_set));
	extra += ",\"transition\":" + JsonString(StepTransitionName(step.transition));
	// Only of a step that has them.
	if (!readings.as_read.empty()) {
		std::string tables;
		for (const auto &t : readings.as_read) {
			tables += (tables.empty() ? "" : ",") + std::string("{\"table_name\":") + JsonString(t.first) +
					  ",\"reason\":" + JsonString(t.second) + "}";
		}
		extra += ",\"tables_as_read\":[" + tables + "]";
	}
	if (!readings.healed.empty()) {
		std::string tables;
		for (const auto &t : readings.healed) {
			tables += (tables.empty() ? "" : ",") + JsonString(t);
		}
		extra += ",\"tables_healed\":[" + tables + "]";
	}
	extra += "}";
	const auto message =
		StringUtil::Format("%s version %lld, backup set %s", q.kind, static_cast<long long>(q.number), q.backup_set);
	return "CALL ducklake_set_commit_message(" + lake.Literal() + ", " + SQLString::ToString(APPLY_AUTHOR) + ", " +
		   SQLString::ToString(message) + ", extra_info => " + SQLString::ToString(extra) + ")";
}

//! Another writer's change to the registry (D13): a row written, or its columns changed.
struct ForeignWrite {
	int64_t snapshot = -1;	// -1: seen in the table's columns, not in a snapshot's rows
	std::string author;
	std::string table;
	std::string kind;  // rows / columns
	//! The imported table written, 0: the registry; its history, not the table itself.
	int32_t object_id = 0;
	bool history = false;
	//! repair puts it back.
	bool repairable = false;
};

//! The writes in the lake snapshots after `from` up to `through` (the step transaction's newest), and the registry's
//! columns as they are now. `from` is the snapshot the last step checked through, not the applier's last commit: a
//! write that committed while that step ran is below its commit and above its check. Snapshots expired since (a
//! CHECKPOINT's expiry) are gone from the log: the range starts at the oldest one left, and what they wrote is not
//! seen.
std::vector<ForeignWrite> RegistryForeignWrites(ApplySession &session, const LakeTarget &lake, int64_t from,
												int64_t through) {
	std::vector<ForeignWrite> writes;
	const auto lake_literal = lake.Literal();
	const auto author = SQLString::ToString(APPLY_AUTHOR);
	const auto schema = SQLString::ToString(lake.SchemaPath(REGISTRY_SCHEMA));
	const auto label = "the registry's " + lake.SchemaLabel(REGISTRY_SCHEMA) + ".";
	const auto range =
		" WHERE snapshot_id > " + std::to_string(from) + " AND snapshot_id <= " + std::to_string(through);
	const auto first = session.Query("SELECT min(snapshot_id) FROM ducklake_snapshots(" + lake_literal + ")" + range);
	const bool any = first.size() == 1 && !first[0][0].IsNull();
	if (any) {
		// The registry's schema or a table of it made by another writer: dropped and made again, or another table
		// renamed into it -- its rows and columns may look as the applier left them.
		const auto entry = LakeTarget::Folded("entry");
		const auto own = LakeTarget::Folded(schema);
		const auto made = session.Query(
			"SELECT snapshot_id, author, entry FROM (SELECT snapshot_id, author, unnest(list_concat(coalesce("
			"changes['schemas_created'], []), coalesce(changes['tables_created'], []))) AS entry FROM "
			"ducklake_snapshots(" +
			lake_literal + ")" + range + " AND author IS DISTINCT FROM " + author + ") WHERE " + entry + " = " + own +
			" OR starts_with(" + entry + ", " + own + " || '.') ORDER BY 1");
		for (size_t i = 0; i < made.size(); i++) {
			ForeignWrite w;
			w.snapshot = made[i][0].GetValue<int64_t>();
			w.author = made[i][1].IsNull() ? std::string() : made[i][1].ToString();
			w.table = "the registry's " + made[i][2].ToString();
			w.kind = "created";
			writes.push_back(std::move(w));
		}
	}
	for (const auto &table : RegistryLayout()) {
		if (any) {
			// The rows ducklake_table_changes lists: a flush or a compaction lists the table and changes no row.
			const auto rows =
				session.Query("SELECT DISTINCT c.snapshot_id, s.author FROM ducklake_table_changes(" + lake_literal +
							  ", " + schema + ", " + SQLString::ToString(table.table) + ", " + first[0][0].ToString() +
							  ", " + std::to_string(through) + ") c JOIN ducklake_snapshots(" + lake_literal +
							  ") s USING (snapshot_id) WHERE s.author IS DISTINCT FROM " + author + " ORDER BY 1");
			for (size_t i = 0; i < rows.size(); i++) {
				ForeignWrite w;
				w.snapshot = rows[i][0].GetValue<int64_t>();
				w.author = rows[i][1].IsNull() ? std::string() : rows[i][1].ToString();
				w.table = label + table.table;
				w.kind = "rows";
				writes.push_back(std::move(w));
			}
		}
		// Its columns: names, types, nullability (the applier's are all nullable). A partition, sort or comment
		// change keeps them; a column added, dropped, retyped or made NOT NULL does not.
		const auto described = session.Query("SELECT column_name, column_type, \"null\" FROM (DESCRIBE " +
											 RegistryTable(lake, table.table) + ")");
		bool same = described.size() == table.columns.size();
		for (size_t i = 0; same && i < described.size(); i++) {
			same = described[i][0].ToString() == table.columns[i].first &&
				   StringUtil::Replace(described[i][1].ToString(), " ", "") ==
					   StringUtil::Replace(table.columns[i].second, " ", "") &&
				   described[i][2].ToString() == "YES";
		}
		if (!same) {
			ForeignWrite w;
			w.table = "the registry's table " + lake.SchemaLabel(REGISTRY_SCHEMA) + "." + table.table;
			w.kind = "columns";
			writes.push_back(std::move(w));
		}
	}
	return writes;
}

typedef std::vector<std::pair<std::string, std::string>> LakeColumns;  // name, type

//! A table's lake columns as the applier made them: the lake types (`columns`), `_mssql_rid` for a keyless table, an
//! archive's column.
LakeColumns MadeColumns(ApplySession &session, const LakeTarget &lake, const RegisteredTable &t) {
	LakeColumns columns;
	for (const auto &row : session.Query("SELECT lake_name, lake_type FROM " + RegistryTable(lake, "columns") +
										 " WHERE object_id = " + std::to_string(t.object_id) +
										 " AND lake_type IS NOT NULL ORDER BY column_id")) {
		columns.emplace_back(row[0].ToString(), row[1].ToString());
	}
	if (t.key.empty()) {
		columns.emplace_back("_mssql_rid", "BLOB");
	}
	if (t.mode.Archives()) {
		columns.emplace_back(DELETED_AT, "TIMESTAMP");
	}
	return columns;
}

//! How a lake table's columns differ from those the applier made, all nullable; empty when they do not. A partition,
//! sort or comment change, or a rename of the table, keeps them.
std::string ColumnsDiffer(ApplySession &session, const LakeTarget &lake, const std::string &lake_schema,
						  const std::string &lake_table, const LakeColumns &columns) {
	const auto described = session.Query("SELECT column_name, column_type, \"null\" FROM (DESCRIBE " +
										 LakeTableName(lake, lake_schema, lake_table) + ")");
	// In any order: a column added in place comes last in the lake (D5).
	std::map<std::string, std::pair<std::string, bool>> held;
	for (const auto &row : described) {
		held[row[0].ToString()] = {row[1].ToString(), row[2].ToString() == "YES"};
	}
	vector<std::string> differ;
	for (const auto &c : columns) {
		auto found = held.find(c.first);
		if (found == held.end()) {
			differ.push_back(c.first + " is gone");
			continue;
		}
		if (StringUtil::Replace(found->second.first, " ", "") != StringUtil::Replace(c.second, " ", "")) {
			differ.push_back(c.first + " is " + found->second.first + ", not " + c.second);
		} else if (!found->second.second) {
			differ.push_back(c.first + " is NOT NULL");
		}
		held.erase(found);
	}
	for (const auto &c : held) {
		differ.push_back(c.first + " is not the import's");
	}
	return StringUtil::Join(differ, ", ");
}

bool ColumnsAsMade(ApplySession &session, const LakeTarget &lake, const std::string &lake_schema,
				   const std::string &lake_table, const LakeColumns &columns) {
	return ColumnsDiffer(session, lake, lake_schema, lake_table, columns).empty();
}

//! Whether repair has a version to put the table back to: not one read as the backup copied it, never loaded, or gone
//! at the source.
bool CanBeRepaired(const RegisteredTable &t) {
	return t.status == "live" && !t.as_read;
}

//! D13 over the imported tables: another author's snapshots in (`from`, `through`] that wrote rows of a table the
//! registry follows, made a table under its name, or changed its columns from those the applier made (names, lake
//! types, nullability); a table gone from the lake is refused whatever the policy (the step would fail on it). Only the
//! tables those snapshots touch are read: their changes name tables by id, mapped to names through
//! ducklake_table_info (a name of another schema costs a check, never a miss). `gone_refused` false (repair): a
//! table or history gone is passed over -- every later step looks for it again, whatever was checked.
std::vector<ForeignWrite> ImportedForeignWrites(ApplySession &session, const LakeTarget &lake,
												const std::vector<RegisteredTable> &registered, int64_t from,
												int64_t through, bool gone_refused = true) {
	std::vector<ForeignWrite> writes;
	const auto lake_literal = lake.Literal();
	const auto present = session.LakeNames(lake, false);
	auto is_there = [&](const RegisteredTable &t, const std::string &lake_table) {
		return present.count({t.lake_schema, lake_table}) > 0;
	};
	for (const auto &t : registered) {
		if (!gone_refused) {
			break;
		}
		if (t.InLake() && !is_there(t, t.lake_table)) {
			const auto way = CanBeRepaired(t) ? StringUtil::Format(", or have it made again: repair := ['%s.%s']",
																   t.schema_name, t.table_name)
											  : std::string();
			throw InvalidInputException(
				"%s: the lake table %s.%s, which the registry follows (source table %s.%s), is gone: dropped or "
				"renamed "
				"by another writer (spec 089 D13); put it back%s",
				APPLY, lake.SchemaLabel(t.lake_schema), t.lake_table, t.schema_name, t.table_name, way);
		}
		if (t.InLake() && t.history.Exists() && !present.count({t.lake_schema, t.history.lake_table})) {
			throw InvalidInputException(
				"%s: the history %s.%s of table %s.%s is gone: dropped or renamed by another writer (spec 089 D13); "
				"put "
				"it back",
				APPLY, lake.SchemaLabel(t.lake_schema), t.history.lake_table, t.schema_name, t.table_name);
		}
	}
	// No imported table is older than the applier's first commit (a table's load): what other writers did before it
	// is the lake's own history, not a write to a table the registry follows.
	const auto own = session.Query("SELECT min(snapshot_id) FROM ducklake_snapshots(" + lake_literal + ") WHERE " +
								   lake.IsOwnCommit());
	if (own[0][0].IsNull()) {
		return writes;
	}
	from = std::max(from, own[0][0].GetValue<int64_t>() - 1);
	const auto range = " WHERE snapshot_id > " + std::to_string(from) +
					   " AND snapshot_id <= " + std::to_string(through) + " AND author IS DISTINCT FROM " +
					   SQLString::ToString(APPLY_AUTHOR);
	const auto foreign = session.Query(
		"SELECT min(snapshot_id), list(DISTINCT e) FILTER (WHERE e IS NOT NULL) FROM (SELECT snapshot_id, "
		"unnest(list_concat(coalesce(changes['tables_inserted_into'], []), coalesce(changes['tables_deleted_from'], "
		"[]), coalesce(changes['inlined_insert'], []), coalesce(changes['inlined_delete'], []), "
		"coalesce(changes['tables_altered'], []))) AS e FROM ducklake_snapshots(" +
		lake_literal + ")" + range + " UNION ALL SELECT snapshot_id, NULL FROM ducklake_snapshots(" + lake_literal +
		")" + range + ")");
	if (foreign.size() != 1 || foreign[0][0].IsNull()) {
		return writes;
	}
	const auto first = foreign[0][0].GetValue<int64_t>();
	std::set<std::string> touched_ids;
	if (!foreign[0][1].IsNull()) {
		for (const auto &e : ListValue::GetChildren(foreign[0][1])) {
			touched_ids.insert(e.ToString());
		}
	}
	// Tables another writer made, by the name the snapshot log gives them (quoted where DuckDB quotes a name).
	std::map<std::string, std::pair<int64_t, std::string>> created;
	for (const auto &row : session.Query("SELECT snapshot_id, author, entry FROM (SELECT snapshot_id, author, "
										 "unnest(coalesce(changes['tables_created'], [])) AS entry FROM "
										 "ducklake_snapshots(" +
										 lake_literal + ")" + range + ") ORDER BY snapshot_id")) {
		created.emplace(
			StringUtil::Lower(row[2].ToString()),
			std::make_pair(row[0].GetValue<int64_t>(), row[1].IsNull() ? std::string() : row[1].ToString()));
	}
	std::set<std::string> touched_names;
	if (!touched_ids.empty()) {
		for (const auto &row :
			 session.Query("SELECT table_id::VARCHAR, table_name FROM ducklake_table_info(" + lake_literal + ")")) {
			if (touched_ids.count(row[0].ToString())) {
				touched_names.insert(row[1].ToString());
			}
		}
	}
	auto check = [&](const RegisteredTable &t, const std::string &lake_table, bool history) {
		const auto &lake_schema = t.lake_schema;
		auto add = [&](ForeignWrite w) {
			w.object_id = t.object_id;
			w.history = history;
			// Columns it may have lost are no reason to make a table anew that keeps rows no backup has.
			w.repairable = !history && CanBeRepaired(t) && !(w.kind == "columns" && t.mode.Archives());
			writes.push_back(std::move(w));
		};
		const auto name = lake.SchemaLabel(lake_schema) + "." + lake_table;
		const auto label = "the lake table " + name;
		auto made =
			created.find(StringUtil::Lower(lake.SchemaPath(lake_schema) + "." + SQLIdentifier::ToString(lake_table)));
		if (made == created.end()) {
			made = created.find(StringUtil::Lower(name));
		}
		if (made != created.end()) {
			ForeignWrite w;
			w.snapshot = made->second.first;
			w.author = made->second.second;
			w.table = label;
			w.kind = "created";
			add(std::move(w));
		}
		if (!touched_names.count(lake_table)) {
			return;
		}
		const auto rows = session.Query("SELECT DISTINCT c.snapshot_id, s.author FROM ducklake_table_changes(" +
										lake_literal + ", " + SQLString::ToString(lake.SchemaPath(lake_schema)) + ", " +
										SQLString::ToString(lake_table) + ", " + std::to_string(first) + ", " +
										std::to_string(through) + ") c JOIN ducklake_snapshots(" + lake_literal +
										") s USING (snapshot_id) WHERE s.author IS DISTINCT FROM " +
										SQLString::ToString(APPLY_AUTHOR) + " ORDER BY 1");
		for (const auto &row : rows) {
			ForeignWrite w;
			w.snapshot = row[0].GetValue<int64_t>();
			w.author = row[1].IsNull() ? std::string() : row[1].ToString();
			w.table = label;
			w.kind = "rows";
			add(std::move(w));
		}
		if (!ColumnsAsMade(session, lake, lake_schema, lake_table,
						   history ? HistoryLayout(t.history) : MadeColumns(session, lake, t))) {
			ForeignWrite w;
			w.table = label;
			w.kind = "columns";
			add(std::move(w));
		}
	};
	for (const auto &t : registered) {
		if (!t.InLake()) {
			continue;
		}
		if (is_there(t, t.lake_table)) {
			check(t, t.lake_table, false);
		}
		if (t.history.keep && t.history.Exists() && is_there(t, t.history.lake_table)) {
			check(t, t.history.lake_table, true);
		}
	}
	return writes;
}

enum class ForeignPolicy { REFUSE, IGNORE };

struct ApplyBindData : public TableFunctionData {
	//! The function called, which the errors of the checks others share name.
	const char *function = APPLY;
	std::string source;
	LakeTarget lake;
	StepOptions options;
	bool refresh = true;
	int64_t conflict_retries = 3;
	ForeignPolicy foreign = ForeignPolicy::REFUSE;
	//! mssql_backup_apply_plan, or dry_run := true: the statements, nothing run.
	bool plan_only = false;
	//! `tables` / `schemas`: the registry's scope, fixed at its first step (given: compared with it later).
	TableScope scope;
	bool scope_given = false;
	//! `initial_load := 'atomic'`: a table the lake lacks loads in its step's transaction, not in a commit of its own
	//! before it ('per_table', the default, D11).
	bool atomic_load = false;
	//! `schema_only := true`: the lake's tables made as the next step would make them, and nothing loaded.
	bool schema_only = false;
	//! `unrecoverable := 'strict'`: an unrecoverable table refuses the step; 'skip' (the default) lets it lag (D2, D8).
	bool strict_unrecoverable = false;
	//! 'as_read': such a table is applied from the backup's copies as they are, and compared when it recovers.
	bool as_read = false;
	//! D12's overrides at a table's creation, by `schema.table` (lower case): `SET SORTED BY` / `SET PARTITIONED BY`
	//! text.
	std::map<std::string, std::string> sorting;
	std::map<std::string, std::string> partitioning;
	//! `json_type`: a json column's lake type, 'variant' (the DuckLake profile's: Parquet prunes rowgroups by its
	//! statistics) or 'varchar' (its text; a target holding no VARIANT has only it). Recorded in `config` (json_type):
	//! a later call that does not give it keeps it, one that gives another makes the tables with json columns again.
	std::string json_type = "variant";
	bool json_type_given = false;
	//! D10's modes, by `schema.table` (lower case).
	std::map<std::string, ModeRequest> modes;
	//! `keep_history`: the tables (`schema.table`, lower case) whose row changes are logged, D10; given, it replaces
	//! the list recorded in `config`.
	std::set<std::string> histories;
	bool histories_given = false;
	//! `repair`: the tables (`schema.table` or patterns, lower case) put back to the version they hold; no version is
	//! applied.
	std::set<std::string> repair;

	bool SupportStatementCache() const override {
		return false;
	}
};

void ParseStep(const Value &value, StepOptions &options) {
	if (value.IsNull()) {
		return;
	}
	if (value.type().id() == LogicalTypeId::VARCHAR) {
		auto text = StringUtil::Lower(value.ToString());
		StringUtil::Trim(text);
		if (text == "each") {
			options.cadence = StepCadence::EACH;
			return;
		}
		if (text == "latest") {
			options.cadence = StepCadence::LATEST;
			return;
		}
	}
	const auto interval = value.DefaultTryCastAs(LogicalType::INTERVAL);
	if (!interval) {
		throw InvalidInputException("%s: step is 'each', 'latest' or an INTERVAL, not '%s'", APPLY, value.ToString());
	}
	int64_t micros = 0;
	if (!Interval::TryGetMicro(interval->GetValue<interval_t>(), micros) || micros <= 0) {
		throw InvalidInputException("%s: step's interval must be positive, not %s", APPLY, value.ToString());
	}
	options.cadence = StepCadence::INTERVAL;
	options.interval_micros = micros;
}

void ParseUntil(const Value &value, StepOptions &options) {
	if (value.IsNull()) {
		return;
	}
	const auto id = value.type().id();
	if (id == LogicalTypeId::TIMESTAMP_TZ) {
		throw InvalidInputException(
			"%s: until is a backup set or a TIMESTAMP (a backup's finish time has no zone), "
			"not a TIMESTAMP WITH TIME ZONE",
			APPLY);
	}
	if (id == LogicalTypeId::UUID || id == LogicalTypeId::VARCHAR) {
		const auto uuid = value.DefaultTryCastAs(LogicalType::UUID, nullptr, true);
		if (uuid) {
			options.until_backup_set = uuid->ToString();
			return;
		}
	}
	const auto time = value.DefaultTryCastAs(LogicalType::TIMESTAMP, nullptr, true);
	if (!time) {
		throw InvalidInputException("%s: until is a backup set (a UUID) or a TIMESTAMP, not '%s'", APPLY,
									value.ToString());
	}
	options.has_until_time = true;
	options.until_micros = Timestamp::GetEpochMicroSeconds(time->GetValue<timestamp_t>());
}

const vector<std::pair<std::string, LogicalType>> &ApplyColumns() {
	static const vector<std::pair<std::string, LogicalType>> columns = {
		{"version", LogicalType::BIGINT},
		{"backup_set_guid", LogicalType::UUID},
		{"backup_type", LogicalType::VARCHAR},
		{"backup_finish_date", LogicalType::TIMESTAMP},
		{"transition", LogicalType::VARCHAR},
		{"applied_from", LogicalType::UUID},
		{"versions_skipped", LogicalType::BIGINT},
		{"snapshot_id", LogicalType::BIGINT},
		{"tables_changed", LogicalType::BIGINT},
		{"rows_inserted", LogicalType::BIGINT},
		{"rows_updated", LogicalType::BIGINT},
		{"rows_deleted", LogicalType::BIGINT},
		{"tables_skipped", LogicalType::LIST(LogicalType::STRUCT(
							   {{"table_name", LogicalType::VARCHAR}, {"reason", LogicalType::VARCHAR}}))},
		{"tables_as_read", LogicalType::LIST(LogicalType::STRUCT(
							   {{"table_name", LogicalType::VARCHAR}, {"reason", LogicalType::VARCHAR}}))},
		{"tables_healed", LogicalType::LIST(LogicalType::VARCHAR)},
		{"tables_repaired", LogicalType::LIST(LogicalType::STRUCT({{"table_name", LogicalType::VARCHAR},
																   {"rows_added", LogicalType::BIGINT},
																   {"rows_updated", LogicalType::BIGINT},
																   {"rows_deleted", LogicalType::BIGINT}}))},
		{"foreign_snapshots", LogicalType::LIST(LogicalType::BIGINT)},
		{"retries", LogicalType::INTEGER},
		{"duration", LogicalType::INTERVAL}};
	return columns;
}

const vector<std::pair<std::string, LogicalType>> &PlanColumns() {
	static const vector<std::pair<std::string, LogicalType>> columns = {
		{"step", LogicalType::INTEGER},			{"version", LogicalType::BIGINT},
		{"backup_set_guid", LogicalType::UUID}, {"backup_type", LogicalType::VARCHAR},
		{"transition", LogicalType::VARCHAR},	{"applied_from", LogicalType::UUID},
		{"commit_index", LogicalType::INTEGER}, {"statement_index", LogicalType::INTEGER},
		{"statement", LogicalType::VARCHAR}};
	return columns;
}

const LogicalType &RepairedType() {
	return ListType::GetChildType(ApplyColumns()[15].second);
}

//! `tables` / `schemas`: a pattern or a list of them.
std::vector<std::string> Patterns(const Value &value, const char *function, const char *what) {
	std::vector<std::string> patterns;
	if (value.type().id() == LogicalTypeId::LIST) {
		for (const auto &p : ListValue::GetChildren(value)) {
			if (p.IsNull()) {
				throw InvalidInputException("%s: a pattern of %s is NULL", function, what);
			}
			patterns.push_back(p.ToString());
		}
	} else {
		patterns.push_back(value.ToString());
	}
	return patterns;
}

//! `parent_schema`: one name of a schema at the lake's root; empty when it is not given.
std::string ParentSchema(const Value &value, const char *function) {
	if (value.IsNull()) {
		return std::string();
	}
	const auto name = value.ToString();
	if (name.empty()) {
		throw InvalidInputException("%s: parent_schema is empty: leave it out to import at the lake's root", function);
	}
	if (StringUtil::CIEquals(name, REGISTRY_SCHEMA)) {
		throw InvalidInputException("%s: parent_schema is %s, the name of an import's own registry", function, name);
	}
	return name;
}

std::string ParentSchemaOf(const TableFunctionBindInput &input, const char *function) {
	const auto given = input.named_parameters.find("parent_schema");
	return given == input.named_parameters.end() ? std::string() : ParentSchema(given->second, function);
}

unique_ptr<FunctionData> BindApply(ClientContext &context, TableFunctionBindInput &input,
								   vector<LogicalType> &return_types, vector<Identifier> &names, bool plan_function) {
	const char *function = plan_function ? APPLY_PLAN : APPLY;
	auto data = make_uniq<ApplyBindData>();
	data->source = StringArgument(input.inputs[0], function, "source");
	data->lake.catalog = StringArgument(input.inputs[1], function, "target");
	data->plan_only = plan_function;
	// What repair, which changes no choice made before and applies no version, takes no part of.
	std::string not_with_repair;
	for (const auto &kv : input.named_parameters) {
		const auto name = kv.first.GetIdentifierName();
		if (name == REPAIR && kv.second.IsNull()) {
			// Not passed over, as another option's NULL is: the call would apply versions. Not given, it is false.
			throw InvalidInputException("%s: repair is NULL: name the tables (schema.table, or a pattern)", function);
		}
		if (!kv.second.IsNull() && name != REPAIR && name != "refresh" && name != "conflict_retries" &&
			name != "foreign_writes" && name != "parent_schema" && name != "dry_run" &&
			!(name == "schema_only" && !kv.second.GetValue<bool>())) {
			not_with_repair = name;
		}
		if (name == "step") {
			ParseStep(kv.second, data->options);
		} else if (name == "until") {
			ParseUntil(kv.second, data->options);
		} else if (name == "refresh") {
			data->refresh = kv.second.IsNull() || kv.second.GetValue<bool>();
		} else if (name == "conflict_retries") {
			if (!kv.second.IsNull()) {
				data->conflict_retries = kv.second.GetValue<int64_t>();
				if (data->conflict_retries < 0) {
					throw InvalidInputException("%s: conflict_retries cannot be negative", function);
				}
			}
		} else if (name == "foreign_writes") {
			if (!kv.second.IsNull()) {
				const auto policy = StringUtil::Lower(kv.second.ToString());
				if (policy == "refuse") {
					data->foreign = ForeignPolicy::REFUSE;
				} else if (policy == "ignore") {
					data->foreign = ForeignPolicy::IGNORE;
				} else {
					throw InvalidInputException("%s: foreign_writes is 'refuse' or 'ignore', not '%s'", function,
												kv.second.ToString());
				}
			}
		} else if (name == "parent_schema") {
			data->lake.parent = ParentSchema(kv.second, function);
		} else if (name == "dry_run") {
			data->plan_only = data->plan_only || (!kv.second.IsNull() && kv.second.GetValue<bool>());
		} else if (name == "tables" || name == "schemas") {
			if (!kv.second.IsNull()) {
				auto &patterns = name == "tables" ? data->scope.tables : data->scope.schemas;
				patterns = Patterns(kv.second, function, name.c_str());
				data->scope_given = true;
			}
		} else if (name == "initial_load") {
			const auto load = kv.second.IsNull() ? std::string("per_table") : StringUtil::Lower(kv.second.ToString());
			if (load != "per_table" && load != "atomic") {
				throw InvalidInputException("%s: initial_load is 'per_table' or 'atomic', not '%s'", function,
											kv.second.ToString());
			}
			data->atomic_load = load == "atomic";
		} else if (name == "schema_only") {
			data->schema_only = !kv.second.IsNull() && kv.second.GetValue<bool>();
		} else if (name == "unrecoverable") {
			const auto policy = kv.second.IsNull() ? std::string("skip") : StringUtil::Lower(kv.second.ToString());
			if (policy != "skip" && policy != "as_read" && policy != "strict") {
				throw InvalidInputException("%s: unrecoverable is 'skip', 'as_read' or 'strict', not '%s'", function,
											kv.second.ToString());
			}
			data->as_read = policy == "as_read";
			data->strict_unrecoverable = policy == "strict";
		} else if (name == "json_type") {
			if (!kv.second.IsNull()) {
				data->json_type = StringUtil::Lower(kv.second.ToString());
				if (data->json_type != "variant" && data->json_type != "varchar") {
					throw InvalidInputException("%s: json_type is 'variant' or 'varchar', not '%s'", function,
												kv.second.ToString());
				}
				data->json_type_given = true;
			}
		} else if (name == "modes" && !kv.second.IsNull()) {
			for (const auto &entry : MapValue::GetChildren(kv.second)) {
				const auto &pair = StructValue::GetChildren(entry);
				const auto mode = pair[1].IsNull() ? std::string() : StringUtil::Lower(pair[1].ToString());
				if (mode != "mirror" && mode != "accumulate" && mode != "retain") {
					throw InvalidInputException(
						"%s: the mode of table %s is 'mirror', 'accumulate' or 'retain', not '%s'", function,
						pair[0].ToString(), pair[1].ToString());
				}
				auto &request = data->modes[StringUtil::Lower(pair[0].ToString())];
				if (!request.mode.empty() && request.mode != mode) {
					throw InvalidInputException("%s: table %s is given two modes, '%s' and '%s'", function,
												pair[0].ToString(), request.mode, mode);
				}
				request.mode = mode;
			}
		} else if (name == "keep_history" && !kv.second.IsNull()) {
			for (const auto &table : Patterns(kv.second, function, "keep_history")) {
				data->histories.insert(StringUtil::Lower(table));
			}
			data->histories_given = true;
		} else if (name == REPAIR && kv.second.type().id() != LogicalTypeId::BOOLEAN) {
			for (const auto &table : Patterns(kv.second, function, REPAIR)) {
				data->repair.insert(StringUtil::Lower(table));
			}
			if (data->repair.empty()) {
				throw InvalidInputException("%s: repair names no table (schema.table, or a pattern)", function);
			}
		} else if (name == REPAIR && kv.second.GetValue<bool>()) {
			throw InvalidInputException("%s: repair takes the tables' names or patterns: '*' for all", function);
		} else if (name == "retain" && !kv.second.IsNull()) {
			for (const auto &entry : MapValue::GetChildren(kv.second)) {
				const auto &pair = StructValue::GetChildren(entry);
				const auto rule = pair[1].IsNull() ? vector<Value>() : StructValue::GetChildren(pair[1]);
				if (rule.empty() || rule[0].IsNull() || rule[0].ToString().empty() || rule[1].IsNull()) {
					throw InvalidInputException(
						"%s: retain maps a table (schema.table) to {'column': a date column, 'older_than': an "
						"INTERVAL}; "
						"%s has not both",
						function, pair[0].ToString());
				}
				auto &request = data->modes[StringUtil::Lower(pair[0].ToString())];
				if (!request.mode.empty() && request.mode != "retain") {
					throw InvalidInputException("%s: table %s is given two modes, '%s' and 'retain'", function,
												pair[0].ToString(), request.mode);
				}
				if (rule[1].GetValue<interval_t>() < interval_t{0, 0, 0}) {
					throw InvalidInputException("%s: retain's older_than of table %s is negative (%s)", function,
												pair[0].ToString(), rule[1].ToString());
				}
				request.mode = "retain";
				request.column = rule[0].ToString();
				request.older_than = rule[1].ToString();
			}
		} else if (name == "sorting" || name == "partitioning") {
			auto &layout = name == "sorting" ? data->sorting : data->partitioning;
			if (!kv.second.IsNull()) {
				for (const auto &entry : MapValue::GetChildren(kv.second)) {
					const auto &pair = StructValue::GetChildren(entry);
					if (pair[0].IsNull() || pair[1].IsNull()) {
						throw InvalidInputException("%s: %s maps a table (schema.table) to its text; neither is NULL",
													function, name);
					}
					layout[StringUtil::Lower(pair[0].ToString())] = pair[1].ToString();
				}
			}
		}
	}
	if (!data->repair.empty() && !not_with_repair.empty()) {
		throw InvalidInputException(
			"%s: repair puts tables back to the version they hold and applies none: %s is not given with it", function,
			not_with_repair);
	}
	// D13: one CALL commits a snapshot a version, each in a transaction of its own; inside the caller's transaction
	// it could neither commit them nor be rolled back with it.
	if (!plan_function && !data->plan_only && !context.transaction.IsAutoCommit()) {
		throw InvalidInputException(
			"%s: runs outside a transaction (it commits one lake snapshot a version): end "
			"the transaction first",
			function);
	}
	data->source = RequireSource(context, function, data->source);
	data->lake.catalog = RequireLake(context, function, data->lake.catalog, !data->plan_only);
	for (const auto &column : data->plan_only ? PlanColumns() : ApplyColumns()) {
		names.emplace_back(column.first);
		return_types.push_back(column.second);
	}
	return std::move(data);
}

unique_ptr<FunctionData> ApplyBind(ClientContext &context, TableFunctionBindInput &input,
								   vector<LogicalType> &return_types, vector<Identifier> &names) {
	return BindApply(context, input, return_types, names, false);
}

unique_ptr<FunctionData> ApplyPlanBind(ClientContext &context, TableFunctionBindInput &input,
									   vector<LogicalType> &return_types, vector<Identifier> &names) {
	return BindApply(context, input, return_types, names, true);
}

struct ApplyState : public GlobalTableFunctionState {
	unique_ptr<ApplySession> session;
	bool initialized = false;
	bool done = false;
	std::vector<SourceVersion> versions;
	//! Each version's mssql_backup_snapshots values (SnapshotColumns()), read once: a step's registry rows and its
	//! commit's extra_info are made from them, not from the function bound again (every version's row each bind).
	std::vector<std::vector<Value>> version_rows;
	RegistryState registry;
	//! The other imports of the lake were named, before the first step.
	bool warned_of_imports = false;
	//! The call's modes were checked against the tables there are.
	bool modes_checked = false;
	//! The mode of each table name, the call's over the registry's (RulesOf).
	std::map<std::string, ModeRequest> rules;
	//! keep_history's table names: the call's, else the registry's.
	std::set<std::string> histories;
	//! The call gave an empty list: no table keeps one, under any name.
	bool histories_off = false;
	//! The lake's tables and views the registry does not follow (schema and name, lower case).
	std::set<std::pair<std::string, std::string>> foreign_names;
	int64_t applied = 0;
	//! The plan's rows (plan_only), returned a chunk at a time.
	vector<vector<Value>> rows;
	idx_t next_row = 0;
};

unique_ptr<GlobalTableFunctionState> ApplyInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ApplyState>();
}

std::vector<PlannedStep> Plan(const ApplyState &state, const StepOptions &options) {
	try {
		return PlanSteps(state.versions, state.registry.head, options);
	} catch (std::invalid_argument &e) {
		throw InvalidInputException("%s: %s", APPLY, e.what());
	}
}

//! A registry with a table gone, or none in a lake the applier wrote (dropped, renamed): refused, not made again --
//! every version would be applied from the first.
void RequireUsableRegistry(ApplySession &session, const ApplyBindData &bind, const RegistryState &registry,
						   bool &warned) {
	if (registry.complete && registry.version >= REGISTRY_VERSION) {
		return;
	}
	if (registry.complete) {
		throw InvalidInputException(
			"%s: the lake's registry (schema %s) is of layout %lld, made by an earlier build; this one reads layout "
			"%lld: apply into another lake",
			bind.function, bind.lake.SchemaLabel(REGISTRY_SCHEMA), static_cast<long long>(registry.version),
			static_cast<long long>(REGISTRY_VERSION));
	}
	if (registry.exists) {
		throw InvalidInputException(
			"%s: the lake's registry (schema %s) lacks a table of imports, config, tables, columns, history_columns, "
			"views: it was "
			"dropped or renamed (or made by a build before spec 089 PR 2c); put it back, or apply into another lake",
			bind.function, bind.lake.SchemaLabel(REGISTRY_SCHEMA));
	}
	if (HasApplierSnapshots(session, bind.lake)) {
		throw InvalidInputException(
			"%s: the lake holds snapshots mssql_backup_apply committed, but no registry (schema %s): it was dropped or "
			"renamed. The applier does not make it again over a lake it applied (every version would be applied from "
			"the first); put it back, or apply into another lake",
			bind.function, bind.lake.SchemaLabel(REGISTRY_SCHEMA));
	}
	if (warned) {
		return;	 // a step tried again
	}
	warned = true;
	// A call that forgets its import's parent, or gives one the import was not made with, makes a second import,
	// unseen.
	const auto imports = session.Query(
		"SELECT string_agg(DISTINCT p, ', ' ORDER BY p) FILTER (p <> ''), count(*) FILTER (p = '') FROM (SELECT " +
		LakeTarget::ParentOfCommit("coalesce(commit_extra_info, '')") + " AS p FROM ducklake_snapshots(" +
		bind.lake.Literal() + ") WHERE author = " + SQLString::ToString(APPLY_AUTHOR) + ")");
	if (bind.lake.parent.empty() && !imports[0][0].IsNull()) {
		session.Warn(StringUtil::Format(
			"%s: the lake holds imports under a parent_schema (%s); this call, which gives none, starts another "
			"at the lake's root",
			bind.function, imports[0][0].ToString()));
	}
	if (!bind.lake.parent.empty() && imports[0][1].GetValue<int64_t>() > 0) {
		session.Warn(StringUtil::Format(
			"%s: the lake holds an import at its root; this call, which gives parent_schema := '%s', starts another "
			"under that schema",
			bind.function, bind.lake.parent));
	}
}

//! A registry follows one database: a version of another (a lake fed from two sources) is refused.
void RequireSameSource(const ApplyBindData &bind, const RegistryState &registry, const SourceVersion &q) {
	if (!registry.source_family.empty() && q.family != registry.source_family) {
		throw InvalidInputException(
			"%s: the lake's registry follows the backups of database %s (family GUID %s); version %lld of the "
			"source is of database %s (family GUID %s)",
			bind.function, registry.source_database, registry.source_family, static_cast<long long>(q.number),
			q.database_name, q.family);
	}
}

//! Nothing to apply: a source holding no version of the registry's database is refused -- another database's backups
//! all older than the head plan no step, and would read as a lake up to date. Not its newest version: a history keeps
//! a database recreated under its name (another family GUID), which a step refuses only once it is planned.
void RequireSourceOfRegistry(const ApplyBindData &bind, const RegistryState &registry, const ApplyState &state) {
	if (registry.source_family.empty() || state.versions.empty()) {
		return;
	}
	for (const auto &v : state.versions) {
		if (v.family == registry.source_family) {
			return;
		}
	}
	RequireSameSource(bind, registry, state.versions.back());
}

void Initialize(ClientContext &context, const ApplyBindData &bind, ApplyState &state) {
	if (!state.session) {
		state.session = make_uniq<ApplySession>(context);
	}
	if (bind.refresh && !bind.plan_only) {
		state.session->Query("CALL mssql_backup_refresh(" + SQLString::ToString(bind.source) + ")");
	}
	state.versions = ReadVersions(*state.session, bind.source, state.version_rows);
	state.initialized = true;
}

//! A statement of a step, and the counts query the applier runs right after it (a table's change set, D3), which the
//! plan does not list.
struct PlannedStatement {
	std::string sql;
	std::string count_sql;
};

//! A table made and loaded in a commit of its own before its step (D11's per_table).
struct TableLoad {
	std::string table;
	std::vector<std::string> sql;
	//! Said once it committed: the step after it may not.
	std::vector<std::string> warnings;
	//! The lake table schema_only made that this fills, quoted; empty: the load makes its own.
	std::string into_empty;
};

//! What a step does to the tables (PR 2b, mirror): the loads committed before it, then its own statements.
struct StepWork {
	std::vector<TableLoad> loads;
	std::vector<PlannedStatement> statements;
	std::vector<std::pair<std::string, std::string>> skipped;
	//! The tables whose rows at Q are the copy's (D2), and those Q put right: kept with the version for good.
	StepReadings readings;
	//! The rules a load's commit leaves out, and the step's: one that makes a table keep less is recorded with the step
	//! that follows it, so that a call cut short before it, or whose table lags, gives it as new again.
	std::set<std::string> rules_not_loaded;
	std::set<std::string> rules_not_applied;
	//! The names taken off keep_history that the step's commit keeps on it: their table lags.
	std::set<std::string> histories_not_applied;
	//! What a table's mode does not keep (D3), said once the step committed.
	std::vector<std::string> warnings;
	int64_t tables_changed = 0;
	//! A table loaded ahead of the step holds Q: the step's commit makes it follow the head again.
	bool resets_loaded = false;
	//! A load is into a table schema_only made, which another writer may have changed since.
	bool loads_into_empty = false;
	//! Such tables the step's own statements fill, quoted: looked at again in the step's transaction.
	std::vector<std::string> filled_in_step;
	//! The registry's tables once the step committed: the next step of a plan starts from them.
	std::vector<RegisteredTable> after;
	//! The source's views at Q, the registry's `views` once the step committed.
	std::vector<SourceView> views;
};

//! A table's rule: the entry of the modes' map, whether this call gives it, and whether it is news: not the one the
//! registry has recorded, which a call may repeat (a scheduled one does) whatever became of retain's column since.
struct RuleOfTable {
	const ModeRequest *entry = nullptr;
	bool given = false;
	bool news = false;
	//! The table's name it is for, lower case, and its key in the map: that name, or a pattern.
	std::string name;
	std::string key;
	bool by_pattern = false;
	//! Whether it makes the table keep less than it did.
	bool keeps_less = false;
	//! The table is one loaded ahead of the step with no row kept yet: its row may hold what a call cut short gave and
	//! did not record, so the entry is followed as for a table made now.
	bool anew = false;
	//! The entries that would keep less of the table than the mode it has, not followed and not said by an earlier
	//! step.
	struct Unfollowed {
		const ModeRequest *entry;
		//! The name, with the pattern it is given by.
		std::string name;
		//! It is of the name the table had before the step, not of its name now.
		bool former;
	};
	std::vector<Unfollowed> unfollowed;
	//! A pattern this call newly gives that would keep more of the table than the entry recorded before for the name it
	//! has, which is closer to it and goes before, or another retain rule than that: the pattern's key and entry, and
	//! that entry's key.
	std::string passed_over;
	const ModeRequest *passed = nullptr;
	std::string closer;
};

//! A table the registry follows, at a step to Q: its source table there, the version it moves from, and what stops it.
struct TableMove {
	//! Its `tables` row; a table made anew under its name at the source is carried on under the new object id.
	RegisteredTable registered;
	int32_t registry_id = 0;
	SourceTable *at_q = nullptr;
	bool made_anew = false;
	bool lagging = false;
	//! It holds Q already, loaded ahead of the step (D11).
	bool holds_q = false;
	size_t own = 0;
	//! Its P is Q's on one chain and recovery fork: the feed says what changed (D3); else D7 compares.
	bool same_chain = false;
	const ChangedTable *changed = nullptr;
	//! Why it stays at its version, empty: it moves.
	std::string stays;
	bool unrecoverable = false;
	//! The rule its mode comes from (none: its registry row), by its name at Q or the one it had.
	RuleOfTable rule;
	//! Its mode after the step (its retain column not settled yet), and whether the call changes it.
	TableMode mode;
	bool mode_changed = false;
	//! D10's history: kept after the step, and its lake name then (empty: it has none).
	bool keep_history = false;
	std::string history_table;
	//! Its lake table stays in its schema whatever the source's is: it keeps rows, or a history lies beside it.
	bool KeepsPlace() const {
		return mode.Archives() || keep_history || registered.history.Exists();
	}
	//! The lake name it has after the step.
	std::string lake_schema;
	std::string lake_table;
};

std::string QualifiedName(const std::string &schema, const std::string &table) {
	return schema + "." + table;
}

bool HasEvent(const ChangedTable *changed, const char *event) {
	if (!changed) {
		return false;
	}
	for (const auto &e : changed->events) {
		if (e == event) {
			return true;
		}
	}
	return false;
}

//! The lake columns a registered table was made with differ from the source's at Q -- by column id too: a column
//! dropped and added again under its name is another column, its values the new one's (review of #851) --, or it
//! changed between keyed and keyless (`_mssql_rid` comes or goes).
bool ShapeChanged(const RegisteredTable &registered, const SourceTable &table) {
	if (registered.key.empty() != table.key.empty() || registered.columns.size() != table.columns.size()) {
		return true;
	}
	for (size_t i = 0; i < table.columns.size(); i++) {
		if (registered.columns[i].column_id != table.columns[i].column_id ||
			registered.columns[i].duckdb_name != table.columns[i].duckdb_name ||
			registered.columns[i].duckdb_type != table.columns[i].duckdb_type ||
			registered.columns[i].lake_type != table.columns[i].lake_type) {
			return true;
		}
	}
	return false;
}

//! Every column's description at Q, the lake's and those it leaves out, in column order (ColumnDescription).
std::vector<std::string> DescribedAt(const SourceTable &table) {
	std::vector<const SourceColumn *> all;
	for (const auto &c : table.columns) {
		all.push_back(&c);
	}
	for (const auto &c : table.omitted) {
		all.push_back(&c);
	}
	std::sort(all.begin(), all.end(),
			  [](const SourceColumn *a, const SourceColumn *b) { return a->column_id < b->column_id; });
	std::vector<std::string> described;
	for (const auto *c : all) {
		described.push_back(ColumnDescription(*c));
	}
	return described;
}

RegisteredTable RegisteredFrom(const SourceTable &table) {
	RegisteredTable r;
	r.object_id = table.object_id;
	r.schema_name = table.schema_name;
	r.table_name = table.table_name;
	r.lake_schema = table.LakeSchema();
	r.lake_table = table.LakeTable();
	r.key = table.key;
	for (const auto &c : table.columns) {
		r.columns.push_back({c.column_id, c.duckdb_name, c.duckdb_type, c.lake_type, c.note, c.sql_type, c.lake_name});
	}
	r.kept = table.kept;
	for (auto &k : r.kept) {
		k.renamed_from.clear();
	}
	r.mode = table.mode;
	r.planned = true;
	r.described = DescribedAt(table);
	for (const auto &c : table.omitted) {
		r.omitted.insert(c.column_id);
	}
	r.sorting = table.sorting;
	r.partitioning = table.partitioning;
	r.layout_reason = table.layout_reason;
	r.lake_options = table.lake_options;
	r.history = table.history;
	r.as_read = table.as_read;
	return r;
}

//! A layout given by an earlier call, for the table as it is at Q (review of #851): the text names columns, and a table
//! is made again when they changed. Each is followed by its column id (a rename), else taken by its name; false when
//! one is gone or of another type (LayoutHolds), and the layout with it -- replayed, it would fail this step and every
//! later one. `text` is left as it was given unless a column was renamed.
bool LayoutAtQ(const RegisteredTable &registered, const SourceTable &table, bool sorting, std::string &text) {
	if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
		return true;  // given empty: no sort, no partitions, whatever the columns
	}
	bool there = true;
	bool renamed = false;
	std::function<void(ParsedExpression &)> follow = [&](ParsedExpression &expr) {
		if (expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			ParsedExpressionIterator::EnumerateChildren(expr, follow);
			return;
		}
		auto &names = expr.Cast<ColumnRefExpression>().ColumnNamesMutable();
		const auto name = names.back().GetIdentifierName();
		if (table.key.empty() && StringUtil::CIEquals(name, "_mssql_rid")) {
			return;	 // a keyless table's own column in the lake (CreateAndLoadSql), none of the source's
		}
		for (const auto &k : table.kept) {
			if (StringUtil::CIEquals(k.renamed_from, name)) {
				names.back() = Identifier(k.lake_name);
				renamed = true;
				return;
			}
			if (StringUtil::CIEquals(k.lake_name, name)) {
				return;	 // the lake's still
			}
		}
		if (table.mode.Archives() && StringUtil::CIEquals(name, DELETED_AT)) {
			return;
		}
		for (const auto &was : registered.kept) {
			if (StringUtil::CIEquals(was.lake_name, name)) {
				there = false;	// the lake alone had it, and mirrors again: a source column of the name is another
				return;
			}
		}
		const SourceColumn *now = nullptr;
		for (const auto &was : registered.columns) {
			if (StringUtil::CIEquals(was.lake_name, name)) {
				for (const auto &c : table.columns) {
					now = c.column_id == was.column_id ? &c : now;
				}
			}
		}
		for (const auto &c : table.columns) {
			now = !now && StringUtil::CIEquals(c.lake_name, name) ? &c : now;
		}
		for (const auto &was : registered.columns) {
			// Of a type the layout may not be for (year(d), d an integer now): gone, as far as the layout goes.
			if (now && StringUtil::CIEquals(was.lake_name, name) && !LayoutHolds(was.lake_type, now->lake_type)) {
				now = nullptr;
			}
		}
		if (!now) {
			there = false;
		} else if (!StringUtil::CIEquals(now->lake_name, name)) {
			names.back() = Identifier(now->lake_name);
			renamed = true;
		}
	};
	std::string followed;
	auto add = [&](const std::string &item) { followed += (followed.empty() ? "" : ", ") + item; };
	auto parser = Parser::GetBuiltinParser();
	if (sorting) {
		for (auto &order : parser.ParseOrderList(text)) {
			follow(*order.expression);
			add(order.ToString());
		}
	} else {
		for (auto &expr : parser.ParseExpressionList(text)) {
			follow(*expr);
			add(expr->ToString());
		}
	}
	if (there && renamed) {
		text = followed;
	}
	return there;
}

//! Whether a table's layout_reason says its sort (else its partitions) was given: by a call, or in the lake.
bool LayoutGiven(const std::string &reason, bool sorting) {
	return reason.find(sorting ? "sorting given" : "partitioning given") != std::string::npos;
}

//! D12's layout of a table made, or made again: the call's `sorting` / `partitioning` for it, else what a call gave it
//! before (`registered`'s) while its columns are there (LayoutAtQ), else the proposal (ReadSourceTables: the clustered
//! key's sort; ProposePartitions, after this). Its reason composed of these parts, so a later remake reads what was
//! given whatever the calls in between gave.
void SettleLayout(const ApplyBindData &bind, const RegisteredTable *registered, SourceTable &table,
				  bool overrides = true) {
	const auto name = StringUtil::Lower(QualifiedName(table.schema_name, table.table_name));
	// An empty table's layout is set in the lake, for the load to come: it goes before the load's own call.
	const bool lake_first = registered && (registered->IsEmpty() || registered->was_empty);
	std::string lost;
	auto settle = [&](const decltype(bind.sorting) &by_call, bool sorting, std::string &text) {
		const auto call = by_call.find(name);
		const bool called = overrides && call != by_call.end();
		const bool held = registered && LayoutGiven(registered->layout_reason, sorting);
		if (held && (lake_first || !called)) {
			auto at_q = sorting ? registered->sorting : registered->partitioning;
			if (LayoutAtQ(*registered, table, sorting, at_q)) {
				text = at_q;
				return true;
			}
			lost += (sorting ? "; the sort given before (" + registered->sorting + ") names"
							 : "; the partitions given before (" + registered->partitioning + ") name") +
					" a column no longer there, or of another type";
		}
		if (called) {
			text = call->second;
		}
		return called;
	};
	const bool sort_given = settle(bind.sorting, true, table.sorting);
	const bool partitioning_given = settle(bind.partitioning, false, table.partitioning);
	std::string reason = sort_given ? "sorting given" : table.sorting.empty() ? "" : PROPOSED_SORT;
	if (partitioning_given) {
		reason += std::string(reason.empty() ? "" : "; ") + "partitioning given";
	}
	table.layout_reason = reason.empty() && !lost.empty() ? lost.substr(2) : reason + lost;
}

std::vector<std::string> TableLoadStatements(const ApplyBindData &bind, int64_t version, const SourceTable &table,
											 const std::string &backup_set,
											 const std::vector<std::string> &history = std::vector<std::string>()) {
	auto sql = CreateAndLoadSql(bind.lake, bind.source, version, table);
	sql.insert(sql.end(), history.begin(), history.end());
	for (auto &s : RegisterTableSql(bind.lake, table, backup_set, table.LakeSchema(), table.LakeTable())) {
		sql.push_back(std::move(s));
	}
	return sql;
}

//! DuckLake's target_file_size for a table of `schema` made now, as DuckLake reads it (GetTargetFileSize): the setting,
//! else the lake's option, else its default.
idx_t TargetFileSize(ApplySession &session, const LakeTarget &lake, const std::string &schema) {
	constexpr idx_t DUCKLAKE_DEFAULT = 1ULL << 29;
	// Not current_setting: with extension autoloading off it refuses a setting that has no value.
	const auto rows = session.Query(
		"SELECT coalesce((SELECT nullif(nullif(value, ''), 'NULL') FROM duckdb_settings() WHERE name = "
		"'ducklake_target_file_size'), (SELECT value FROM "
		"ducklake_options(" +
		lake.Literal() + ") WHERE option_name = 'target_file_size' AND (scope = 'GLOBAL' OR (scope = 'SCHEMA' " +
		"AND " + LakeTarget::Folded("scope_entry") + " = " +
		LakeTarget::Folded(SQLString::ToString(lake.SchemaPath(schema))) +
		")) ORDER BY scope = 'SCHEMA' DESC LIMIT 1))");
	if (rows[0][0].IsNull()) {
		return DUCKLAKE_DEFAULT;
	}
	// The lake keeps its option in bytes, with no unit; the setting is what the user wrote ('128MB').
	const auto text = rows[0][0].ToString();
	const auto bytes = Value(text).DefaultTryCastAs(LogicalType::UBIGINT);
	return bytes ? bytes->GetValue<idx_t>() : DBConfig::ParseMemoryLimitOrMaximum(text);
}

//! D12's partitions for a table made at `version` that no call gave any: the finest of its partition function's
//! transforms whose values hold, on average, a quarter of DuckLake's target_file_size or more -- a file a value, so a
//! finer one would leave the lake small files; none when even the coarsest does not. The size is the rows' as they are
//! read, on a sample (Parquet's is smaller), the number of values counted: the first and last partitions are open, and
//! may hold any number.
void ProposePartitions(ApplySession &session, const ApplyBindData &bind, int64_t version, SourceTable &table) {
	if (!table.partitioned || table.layout_reason.find("partitioning given") != std::string::npos) {
		return;
	}
	auto reason = [&](const std::string &text) {
		table.layout_reason += (table.layout_reason.empty() ? "" : "; ") + text;
	};
	const SourceColumn *column = nullptr;
	for (const auto &c : table.columns) {
		column = c.column_id == table.partition_column_id ? &c : column;
	}
	if (!column || table.partition_transforms.empty()) {
		reason(table.partitions_unread.empty() ? "not partitioned: no DuckLake transform fits its partition function"
											   : "not partitioned: its partition function's boundaries are not read (" +
													 table.partitions_unread + ")");
		return;
	}
	const auto from = " FROM " + SourceRowsAt(bind.source, table, version);
	// The columns of a fixed width added up here, the others a list's sum: a term a column would pass the parser's
	// expression depth on a table of a thousand.
	int64_t fixed = 0;
	std::string varying;
	for (const auto &c : table.columns) {
		const auto name = "s." + SQLIdentifier::ToString(c.duckdb_name);
		std::string length;
		if (c.sql_type == "json") {
			auto text = c;
			text.lake_type = "VARCHAR";
			length = "strlen(" + LakeValueExpression(text, "s") + ")";
		} else if (c.duckdb_type == "BLOB") {
			length = "octet_length(" + name + ")";
		} else if (c.max_length <= 0 || c.duckdb_type == "VARCHAR" || c.lake_type == "VARIANT" ||
				   StringUtil::StartsWith(c.duckdb_type, "GEOMETRY")) {
			length = "strlen(CAST(" + name + " AS VARCHAR))";
		} else {
			fixed += c.max_length;
			continue;
		}
		varying += (varying.empty() ? "" : ", ") + length;
	}
	const auto sampled =
		session.Query("SELECT avg(w) FROM (SELECT " + std::to_string(fixed) +
					  (varying.empty() ? std::string() : " + coalesce(list_sum([" + varying + "]), 0)") + " AS w" +
					  from + " LIMIT 10000)");
	const double row_bytes = sampled[0][0].IsNull() ? 0 : sampled[0][0].GetValue<double>();
	const double enough = static_cast<double>(TargetFileSize(session, bind.lake, table.LakeSchema())) / 4;
	const std::string small =
		"not partitioned: by its partition function its files would be under a quarter of target_file_size";
	if (row_bytes <= 0 || (table.row_count >= 0 && row_bytes * static_cast<double>(table.row_count) < enough)) {
		reason(small);
		return;
	}
	const auto name = SQLIdentifier::ToString(column->duckdb_name);
	std::string counts = "count(*)";
	for (const auto &transform : table.partition_transforms) {
		// The instant, whatever the session's TimeZone, as DuckLake's epoch_* takes it.
		counts += ", count(DISTINCT " +
				  (transform.empty() ? name
									 : "date_diff('" + transform.substr(6) +
										   "', DATE '1970-01-01', make_timestamp(epoch_us(" + name + ")))") +
				  ")";
	}
	const auto held = session.Query("SELECT " + counts + from);
	const double total = row_bytes * static_cast<double>(held[0][0].GetValue<int64_t>());
	for (size_t i = 0; i < table.partition_transforms.size(); i++) {
		const auto values = held[0][i + 1].GetValue<int64_t>();
		if (values > 0 && total / static_cast<double>(values) >= enough) {
			const auto &transform = table.partition_transforms[i];
			const auto held_in = SQLIdentifier::ToString(column->lake_name);
			table.partitioning = transform.empty() ? held_in : transform + "(" + held_in + ")";
			reason("partitioned as its partition function (spec 089 D12)");
			return;
		}
	}
	reason(small);
}

//! A json column the registry keeps as text (its note says why) stays text whatever json_type now says: the decision of
//! its table's creation, so a table is not made again every step.
void KeepJsonDecisions(const RegisteredTable &registered, SourceTable &table) {
	for (auto &c : table.columns) {
		if (c.sql_type != "json") {
			continue;
		}
		for (const auto &was : registered.columns) {
			if (was.column_id == c.column_id && was.lake_type == "VARCHAR" && !was.note.empty()) {
				c.lake_type = was.lake_type;
				c.note = was.note;
			}
		}
	}
}

//! Whether a json column's reason for its lake type differs from the registry's (a probe decided it since).
bool JsonNotesDiffer(const RegisteredTable &registered, const SourceTable &table) {
	for (const auto &c : table.columns) {
		for (const auto &was : registered.columns) {
			if (was.column_id == c.column_id && was.note != c.note) {
				return true;
			}
		}
	}
	return false;
}

//! At a table's creation (D11, or made again), a json column that would be a VARIANT whose documents hold more than
//! MAX_VARIANT_KEYS distinct keys at `version` is a VARCHAR, with the reason (owner, 2026-12-21): DuckDB 2.0.1's
//! Parquet writer shreds every distinct key of a VARIANT into a column of its own (measured: 1000 rows of 10 keys each
//! their own, 3.7 GB), which DuckLake gives no way to turn off. One pass over the column's documents. `holds`: the lake
//! table that stays, whose VARIANT columns were probed when they were made.
void ProbeJsonColumns(ApplySession &session, const ApplyBindData &bind, int64_t version, SourceTable &table,
					  const RegisteredTable *holds = nullptr) {
	for (auto &c : table.columns) {
		if (c.sql_type != "json" || c.lake_type != "VARIANT" || !c.note.empty()) {
			continue;
		}
		bool made = false;
		for (const auto &was : holds ? holds->columns : std::vector<RegisteredTable::Column>()) {
			made = made || (was.column_id == c.column_id && was.lake_type == "VARIANT");
		}
		if (made) {
			continue;
		}
		const auto keys = session.Query(DistinctJsonKeysSql(bind.source, version, table, c));
		if (!keys[0][0].IsNull() && keys[0][0].GetValue<int64_t>() > MAX_VARIANT_KEYS) {
			c.lake_type = "VARCHAR";
			c.note = "its documents held more than " + std::to_string(MAX_VARIANT_KEYS) +
					 " distinct keys when the table was made: kept as text (a VARIANT shreds a Parquet column a key)";
		}
	}
}

//! The json columns' lake type: the call's json_type, else the one the registry records (`config`), else the target
//! profile's.
std::string JsonTypeOf(const ApplyBindData &bind, const RegistryState &registry) {
	return bind.json_type_given || registry.json_type.empty() ? bind.json_type : registry.json_type;
}

//! A table dropped at the source and one made under its name in the same step (a script that builds a table anew and
//! renames it over the old) is one table of the lake: `registered` told by the new one's object id, its columns and key
//! by their names.
RegisteredTable CarriedOn(const RegisteredTable &registered, const SourceTable &table) {
	auto r = registered;
	r.object_id = table.object_id;
	auto id_of = [&](const std::string &name, int32_t none) {
		for (const auto &c : table.columns) {
			if (StringUtil::CIEquals(c.duckdb_name, name)) {
				return c.column_id;
			}
		}
		return none;
	};
	std::map<int32_t, int32_t> now;
	for (size_t i = 0; i < r.columns.size(); i++) {
		auto &c = r.columns[i];
		c.column_id = now[c.column_id] = id_of(c.duckdb_name, -1 - static_cast<int32_t>(i));
	}
	// A history not kept meanwhile may have columns the table no longer had.
	for (size_t i = 0; i < r.history.columns.size(); i++) {
		auto &c = r.history.columns[i];
		auto found = now.find(c.column_id);
		c.column_id = found != now.end() ? found->second : id_of(c.duckdb_name, -100001 - static_cast<int32_t>(i));
	}
	for (auto &k : r.key) {
		k.column_id = id_of(k.duckdb_name, 0);
	}
	return r;
}

//! Whether two keys are on the same columns, whatever their order.
bool SameKey(const std::vector<KeyColumn> &a, const std::vector<KeyColumn> &b) {
	std::set<int32_t> one, other;
	for (const auto &k : a) {
		one.insert(k.column_id);
	}
	for (const auto &k : b) {
		other.insert(k.column_id);
	}
	return one == other;
}

//! Whether a layout names a column the evolution drops, which DuckLake refuses while the table is laid out by it.
bool NamesDropped(const std::string &layout, bool sorting, const std::vector<std::string> &dropped) {
	if (dropped.empty()) {
		return false;
	}
	const auto named = LayoutColumns(layout, sorting);
	for (const auto &d : dropped) {
		if (named.count(StringUtil::Lower(d))) {
			return true;
		}
	}
	return false;
}

//! Whether the call gives an empty table a sort (else partitions) where the lake holds only the proposed one.
bool CallSetsLayout(const ApplyBindData &bind, const RegisteredTable &registered, const std::string &name,
					bool sorting) {
	const auto &by_call = sorting ? bind.sorting : bind.partitioning;
	const auto call = by_call.find(StringUtil::Lower(name));
	return registered.IsEmpty() && call != by_call.end() && !LayoutGiven(registered.layout_reason, sorting) &&
		   !SameLayout(call->second, sorting ? registered.sorting : registered.partitioning, sorting);
}

//! The registry's record of a table's layout.
std::string LayoutSql(const LakeTarget &lake, int32_t object_id, const std::string &sorting,
					  const std::string &partitioning, const std::string &reason) {
	auto nullable = [](const std::string &text) { return text.empty() ? "NULL" : SQLString::ToString(text); };
	return "UPDATE " + RegistryTable(lake, "tables") + " SET sorting = " + nullable(sorting) +
		   ", partitioning = " + nullable(partitioning) + ", layout_reason = " + nullable(reason) +
		   " WHERE object_id = " + std::to_string(object_id);
}

//! Said of a call's sorting / partitioning that an empty table does not take: `table`, settled, keeps the lake's.
void WarnLayoutLeft(const ApplyBindData &bind, const RegisteredTable &registered, const SourceTable &table,
					std::vector<std::string> &warnings) {
	const auto name = QualifiedName(table.schema_name, table.table_name);
	for (const bool sorting : {true, false}) {
		const auto &by_call = sorting ? bind.sorting : bind.partitioning;
		const auto call = by_call.find(StringUtil::Lower(name));
		const auto &kept = sorting ? table.sorting : table.partitioning;
		if (!(registered.IsEmpty() || registered.was_empty) || call == by_call.end() ||
			!LayoutGiven(registered.layout_reason, sorting) || SameLayout(call->second, kept, sorting)) {
			continue;
		}
		warnings.push_back(StringUtil::Format(
			"%s: the empty lake table of %s keeps the %s set before (%s), not this call's (%s): ALTER TABLE changes it",
			APPLY, name, sorting ? "sort" : "partitions", kept.empty() ? "none" : kept, call->second));
	}
}

//! The layout a table evolved in place has after it (D12): what it has, following its renamed columns, untouched in the
//! lake; one naming a column dropped is reset, and set as a table made at Q would have it -- a given one while its
//! columns are there in their types, else the proposal.
void EvolveLayout(ApplySession &session, const ApplyBindData &bind, int64_t version, const RegisteredTable &registered,
				  const TableEvolution &evolution, SourceTable &table, bool &reset_sorting, bool &reset_partitioning) {
	auto sorting_at_q = registered.sorting;
	auto partitioning_at_q = registered.partitioning;
	reset_sorting =
		NamesDropped(registered.sorting, true, evolution.dropped) || !LayoutAtQ(registered, table, true, sorting_at_q);
	reset_partitioning = NamesDropped(registered.partitioning, false, evolution.dropped) ||
						 !LayoutAtQ(registered, table, false, partitioning_at_q);
	const auto name = QualifiedName(table.schema_name, table.table_name);
	reset_sorting = reset_sorting || CallSetsLayout(bind, registered, name, true);
	reset_partitioning = reset_partitioning || CallSetsLayout(bind, registered, name, false);
	auto anew = table;
	if (reset_sorting || reset_partitioning) {
		SettleLayout(bind, &registered, anew, registered.IsEmpty());
	}
	if (reset_partitioning) {
		ProposePartitions(session, bind, version, anew);
	} else if (reset_sorting) {
		// The partitions stay, and why with them (the call's own "partitioning given" is SettleLayout's).
		for (const auto *part : {"partitioned as ", "not partitioned: "}) {
			const auto at = registered.layout_reason.find(part);
			if (at != std::string::npos) {
				anew.layout_reason += (anew.layout_reason.empty() ? "" : "; ") + registered.layout_reason.substr(at);
				break;
			}
		}
	}
	table.sorting = reset_sorting ? anew.sorting : sorting_at_q;
	table.partitioning = reset_partitioning ? anew.partitioning : partitioning_at_q;
	table.layout_reason = reset_sorting || reset_partitioning ? anew.layout_reason : registered.layout_reason;
}

//! The number of a lake table named beside another that holds its name (`<name>__v2`, `__v3`, ...), 0: not named so.
int LakeNameVersion(const std::string &lake_table, const std::string &table_name) {
	const auto prefix = StringUtil::Lower(table_name) + "__v";
	const auto lower = StringUtil::Lower(lake_table);
	if (!StringUtil::StartsWith(lower, prefix) || lower.size() == prefix.size() || lower.size() > prefix.size() + 9 ||
		lower.find_first_not_of("0123456789", prefix.size()) != std::string::npos) {
		return 0;
	}
	return std::stoi(lower.substr(prefix.size()));
}

//! Whether a table the registry follows holds its lake name for good, so that another takes `<name>__v2`: it keeps
//! rows and is gone at the source or moved to another schema there, or is itself named so. One that lags (D8) gives the
//! name up when it moves, and one of the same name in another case never does.
bool HoldsLakeName(const RegisteredTable &r) {
	return r.applied_backup_set.empty() && (r.status == "inactive" ||
											((r.mode.Archives() || r.history.keep || r.history.Exists()) &&
											 !StringUtil::CIEquals(r.schema_name, r.lake_schema)) ||
											LakeNameVersion(r.lake_table, r.table_name) > 0);
}

using LakeName = std::pair<std::string, std::string>;

//! The lake names the tables have after a step: the source's at Q. One an archive table holds for good (HoldsLakeName)
//! makes the other's `<name>__v2`, from `free_name`, as does a history's (`histories`); one held by a table that stays
//! at its version (D8) leaves the other under the name it has. Either takes its own name in the step that finds it
//! free.
void SettleLakeNames(std::vector<TableMove> &moves, const std::set<LakeName> &histories,
					 const std::function<std::string(const std::string &, const std::string &)> &free_name) {
	auto lower = [](const std::string &schema, const std::string &table) {
		return LakeName(StringUtil::Lower(schema), StringUtil::Lower(table));
	};
	enum class Takes : uint8_t { OWN, KEEPS, VERSION };
	std::vector<Takes> takes(moves.size(), Takes::OWN);
	auto versioned = [&](const TableMove &m) {
		return StringUtil::CIEquals(m.at_q->schema_name, m.registered.lake_schema) &&
			   LakeNameVersion(m.registered.lake_table, m.at_q->table_name) > 0;
	};
	for (size_t i = 0; i < moves.size(); i++) {
		const auto &m = moves[i];
		if (!m.at_q || (m.KeepsPlace() && !StringUtil::CIEquals(m.at_q->schema_name, m.registered.lake_schema)) ||
			!m.stays.empty() || m.holds_q ||
			lower(m.at_q->schema_name, m.at_q->table_name) ==
				lower(m.registered.lake_schema, m.registered.lake_table)) {
			takes[i] = Takes::KEEPS;
		}
	}
	for (bool settled = false; !settled;) {
		settled = true;
		// The names held, and whether for good.
		std::map<LakeName, bool> held;
		for (const auto &name : histories) {
			held[name] = true;
		}
		for (size_t i = 0; i < moves.size(); i++) {
			const auto &m = moves[i];
			const auto name = lower(m.registered.lake_schema, m.registered.lake_table);
			if (takes[i] == Takes::KEEPS && (m.at_q || m.mode.Archives())) {
				held[name] = !m.at_q || (m.stays.empty() && !m.holds_q && m.KeepsPlace() &&
										 !StringUtil::CIEquals(m.at_q->schema_name, m.registered.lake_schema));
			} else if (takes[i] == Takes::VERSION && versioned(m)) {
				held[name] = true;
			}
		}
		for (size_t i = 0; i < moves.size(); i++) {
			if (takes[i] != Takes::OWN) {
				continue;
			}
			const auto name = lower(moves[i].at_q->schema_name, moves[i].at_q->table_name);
			auto holder = held.find(name);
			if (holder == held.end()) {
				held[name] = false;
				continue;
			}
			takes[i] = holder->second ? Takes::VERSION : Takes::KEEPS;
			settled = false;
		}
	}
	for (size_t i = 0; i < moves.size(); i++) {
		auto &m = moves[i];
		m.lake_schema = m.registered.lake_schema;
		m.lake_table = m.registered.lake_table;
		if (!m.at_q || !m.stays.empty() || m.holds_q) {
			continue;
		}
		const bool same_name = lower(m.at_q->schema_name, m.at_q->table_name) == lower(m.lake_schema, m.lake_table);
		if (takes[i] == Takes::OWN || same_name) {
			m.lake_schema = same_name ? m.lake_schema : m.at_q->schema_name;
			m.lake_table = m.at_q->table_name;
		} else if (takes[i] == Takes::VERSION && !versioned(m)) {
			m.lake_schema = m.at_q->schema_name;
			m.lake_table = free_name(m.at_q->schema_name, m.at_q->table_name);
		}
	}
}

//! The modes' map a step follows: the registry's, a call's entries over it. `retain` with no rule keeps the name's.
std::map<std::string, ModeRequest> RulesOf(const ApplyBindData &bind, const RegistryState &registry) {
	auto rules = registry.rules;
	for (const auto &m : bind.modes) {
		auto &rule = rules[m.first];
		if (m.second.mode != "retain" || !m.second.column.empty() || rule.mode != "retain") {
			rule = m.second;
		}
		if (IsNamePattern(m.first) && rule.mode == "retain" && rule.column.empty()) {
			// With tables that retain already it would do, and refuse a later step for the first table made since.
			throw InvalidInputException(
				"%s: the pattern %s is given the mode 'retain' with no rule: retain := MAP {'%s': {'column': a date "
				"column, 'older_than': an INTERVAL}} (spec 089 D10)",
				APPLY, m.first, m.first);
		}
	}
	return rules;
}

//! keep_history's names a step follows: the call's list, else the registry's, less those only left on for a table that
//! lags: a list took them off, and the version that moves the table turns its history off.
std::set<std::string> HistoriesOf(const ApplyBindData &bind, const RegistryState &registry) {
	if (bind.histories_given) {
		return bind.histories;
	}
	auto names = registry.histories;
	for (const auto &name : registry.histories_left_on) {
		names.erase(name);
	}
	return names;
}

//! Whether a table named `name` at Q logs its changes after the step, `row` its registry's (null: the lake has none of
//! it). As a mode (RuleOf): one listed does, by its name at Q or the one it had, and one that does goes on under any
//! name, until a call takes the name it has off the list, or gives an empty one.
bool KeepsHistory(const ApplyState &state, const std::string &name, const RegisteredTable *row, std::string *off) {
	const auto at_q = StringUtil::Lower(name);
	const bool listed_now = IsListed(state.histories, at_q);
	if (listed_now || !row) {
		return listed_now;
	}
	const auto before = StringUtil::Lower(QualifiedName(row->schema_name, row->table_name));
	const bool listed = IsListed(state.histories, before), recorded = IsListed(state.registry.histories, before);
	if (row->history.keep && recorded && !listed && off) {
		*off = before;
	}
	return listed || (row->history.keep && !recorded && !state.histories_off);
}

//! The registry's column retain judges a table by, or null: gone from the source it is among those the lake keeps.
const RegisteredColumn *RetainedColumn(const RegisteredTable *row, bool kept_too) {
	if (!row || row->mode.mode != "retain" || row->mode.retain_column.empty()) {
		return nullptr;
	}
	for (const auto &c : row->columns) {
		if (c.lake_name == row->mode.retain_column) {
			return &c;
		}
	}
	for (const auto &c : row->kept) {
		if (kept_too && c.lake_name == row->mode.retain_column) {
			return &c;
		}
	}
	return nullptr;
}

//! Whether `entry` makes a table of the registry keep less than its row does: mirror < retain < accumulate, and another
//! retain rule than the row's counts as less. `columns`: the table's at Q, where a column renamed, or dropped and added
//! again, is the rule's still.
template <class COLUMN>
bool KeepsLess(const ModeRequest &entry, bool news, const RegisteredTable &row, const std::vector<COLUMN> &columns) {
	if (entry.mode != row.mode.mode || entry.mode != "retain" || entry.column.empty()) {
		return Strength(entry.mode) < Strength(row.mode.mode);
	}
	if (entry.older_than != row.mode.older_than) {
		return true;
	}
	const auto *was = RetainedColumn(&row, false);
	const COLUMN *named = nullptr;
	bool was_there = false;
	for (const auto &c : columns) {
		named = StringUtil::CIEquals(c.duckdb_name, entry.column) ? &c : named;
		was_there = was_there || (was && c.column_id == was->column_id);
	}
	if (!named) {
		return news && !(was && StringUtil::CIEquals(was->duckdb_name, entry.column));	// mistyped: refused after
	}
	return was_there && named->column_id != was->column_id;
}

//! The rule of a table named `name` at Q, `row` its registry's (null: the lake has none of it): of the entries of its
//! name at Q and of the name the registry has it under -- the lake's, renamed in this step -- the one that keeps more;
//! of two alike, the one this call gives before one only recorded, then the name at Q's. A table never keeps less than
//! before unless a call newly says so for the name it already has: else the mode its row holds stays, as with no entry.
template <class COLUMN>
RuleOfTable RuleOf(const ApplyBindData &bind, const ApplyState &state, const std::string &name,
				   const RegisteredTable *row, const std::vector<COLUMN> &columns, bool anew = false) {
	const auto at_q = StringUtil::Lower(name);
	const auto before = row ? StringUtil::Lower(QualifiedName(row->schema_name, row->table_name)) : at_q;
	auto rule_of = [&](const std::string &of) {
		RuleOfTable rule;
		auto found = RuleFor(state.rules, of);
		if (found != state.rules.end()) {
			auto recorded = state.registry.rules.find(found->first);
			rule.entry = &found->second;
			rule.name = of;
			rule.key = found->first;
			rule.by_pattern = found->first != of;
			rule.given = bind.modes.count(rule.key) > 0;
			rule.news =
				rule.given && (recorded == state.registry.rules.end() || !recorded->second.IsSame(found->second));
		}
		return rule;
	};
	auto rule = rule_of(at_q);
	std::string passed_over, closer;
	const ModeRequest *passed = nullptr;
	if (rule.entry && !rule.given) {
		for (const auto &m : bind.modes) {
			auto recorded = state.registry.rules.find(m.first);
			const bool news = recorded == state.registry.rules.end() || !recorded->second.IsSame(m.second);
			const bool other_rule =
				m.second.mode == "retain" && rule.entry->mode == "retain" && !m.second.IsSame(*rule.entry);
			if (news && MatchesName(m.first, at_q) &&
				(Strength(m.second.mode) > Strength(rule.entry->mode) || other_rule) &&
				(!passed || Strength(m.second.mode) > Strength(passed->mode))) {
				passed_over = m.first;
				passed = &m.second;
				closer = rule.key;
			}
		}
	}
	auto with_passed = [&](RuleOfTable of) {
		of.passed_over = passed_over;
		of.passed = passed;
		of.closer = closer;
		return of;
	};
	auto other = at_q == before ? RuleOfTable() : rule_of(before);
	if (other.entry && other.entry == rule.entry) {
		std::swap(rule, other);	 // one pattern of both names: given for the name it has already
		other = RuleOfTable();
	}
	if (other.entry) {
		// Of two retain rules the row's own keeps more than another.
		auto rank = [&](const RuleOfTable &of) {
			return std::make_tuple(Strength(of.entry->mode), !KeepsLess(*of.entry, of.news, *row, columns), of.given);
		};
		if (!rule.entry || rank(rule) < rank(other)) {
			std::swap(rule, other);
		}
	}
	if (!rule.entry || !row) {
		return with_passed(std::move(rule));
	}
	std::vector<RuleOfTable::Unfollowed> unfollowed;
	auto leave = [&](const RuleOfTable &of) {
		// The rule of the name it had was followed until now, unless this call newly gives it.
		if (of.name == at_q || of.news) {
			unfollowed.push_back(
				{of.entry, of.by_pattern ? of.name + " (by " + of.key + ")" : of.name, of.name != at_q});
		}
	};
	const auto kept = KeepsLess(*rule.entry, rule.news, *row, columns);
	rule.anew = anew;
	if (kept && !anew && !(rule.news && rule.name == before)) {
		if (rule.news || at_q != before) {
			leave(rule);
		}
		rule = RuleOfTable();
	} else {
		rule.keeps_less = kept;
	}
	if (other.entry &&
		(rule.entry ? other.entry->Text() != rule.entry->Text() : KeepsLess(*other.entry, other.news, *row, columns))) {
		leave(other);
	}
	rule.unfollowed = std::move(unfollowed);
	return with_passed(std::move(rule));
}

//! Said when a call newly gives a pattern that a closer entry recorded before keeps a table from: the pattern is
//! recorded with the call's commit, so no later one says it.
void WarnPassedOver(const RuleOfTable &rule, const std::string &name, const TableMode &mode,
					std::vector<std::string> &warnings) {
	if (rule.passed && (Strength(rule.passed->mode) > Strength(mode.mode) ||
						(rule.passed->mode == "retain" && mode.mode == "retain"))) {
		const auto text = rule.passed->Text();
		warnings.push_back(StringUtil::Format(
			"%s: table %s is in mode '%s': modes / retain has an entry for %s from an earlier call, closer to its name "
			"than the pattern %s given now with the mode '%s'; to have it for the table, give %s that mode (spec 089 "
			"D10)",
			APPLY, name, mode.mode, rule.closer, rule.passed_over, text, rule.closer));
	}
}

//! Said when the step gives a table a name whose entry it does not follow, or a call newly gives such an entry.
void WarnUnfollowed(const RuleOfTable &rule, const std::string &name, const TableMode &mode,
					std::vector<std::string> &warnings) {
	WarnPassedOver(rule, name, mode, warnings);
	for (const auto &u : rule.unfollowed) {
		const auto text = u.entry->Text();
		warnings.push_back(
			u.former ? StringUtil::Format(
						   "%s: table %s is in mode '%s': the mode '%s' given to the name it had before, %s, would "
						   "keep less of it; to follow it, give %s the mode '%s' in the next call that applies "
						   "a version (spec 089 D10)",
						   APPLY, name, mode.mode, text, u.name, name, u.entry->mode)
					 : StringUtil::Format(
						   "%s: table %s stays in mode '%s': the mode '%s' given to the name %s would keep less "
						   "of it, and it did not have that name when the mode was given; to follow it, give "
						   "%s the mode '%s' in a call that applies a version, then '%s' in the next (spec "
						   "089 D10)",
						   APPLY, name, mode.mode, text, u.name, name, mode.mode, u.entry->mode));
	}
}

//! A table's mode under `rule` (none: `was`); retain's column stays `was`'s until SettleRetain.
TableMode ModeAfter(const RuleOfTable &rule, const std::string &name, const TableMode &was) {
	if (!rule.entry) {
		return was;
	}
	TableMode mode;
	mode.mode = rule.entry->mode;
	if (mode.mode != "retain") {
		return mode;
	}
	if (rule.entry->column.empty() && was.mode != "retain" && rule.given) {
		throw InvalidInputException(
			"%s: table %s is given the mode 'retain' with no rule: retain := MAP {'%s': {'column': a date column, "
			"'older_than': an INTERVAL}} (spec 089 D10)",
			APPLY, name, name);
	}
	mode.retain_column = was.retain_column;
	mode.older_than = rule.entry->column.empty() ? was.older_than : rule.entry->older_than;
	return mode;
}

//! retain's column among `columns`, the table's at Q. A rule of the row's own: the column with the id the row recorded
//! (a rename), else the one of its name (dropped and added again). A call's new rule: the one it names, at Q or before
//! a rename in this step. Null: the table has none.
template <class COLUMN>
const COLUMN *RetainColumnAt(const RuleOfTable &rule, const RegisteredTable *row, const std::vector<COLUMN> &columns) {
	const auto *last = RetainedColumn(row, true);
	const auto *was = RetainedColumn(row, false);
	const std::string given = rule.entry ? rule.entry->column : std::string();
	const bool news = rule.news && !given.empty();
	auto by_id = [&]() -> const COLUMN * {
		for (const auto &c : columns) {
			if (was && c.column_id == was->column_id) {
				return &c;
			}
		}
		return nullptr;
	};
	auto by_name = [&](const std::string &name) -> const COLUMN * {
		for (const auto &c : columns) {
			if (!name.empty() && StringUtil::CIEquals(c.duckdb_name, name)) {
				return &c;
			}
		}
		return nullptr;
	};
	if (news) {
		const auto *named = by_name(given);
		return named || !was || !StringUtil::CIEquals(was->duckdb_name, given) ? named : by_id();
	}
	if (rule.anew && !given.empty()) {
		return by_name(given);	// the row's own may be of a rule never recorded
	}
	const auto *found = by_id();
	found = found ? found : by_name(given);
	return found || !last ? found : by_name(last->duckdb_name);
}

//! Whether a call's new retain rule names a column the table has not as a date, where its row records another, which
//! must judge its deletes no more (SettleRetain): with none it keeps every row.
template <class COLUMN>
bool LosesRetainColumn(const RuleOfTable &rule, const RegisteredTable &row, const TableMode &after,
					   const std::vector<COLUMN> &columns) {
	if (after.mode != "retain" || !(rule.news || rule.anew) || rule.entry->column.empty() ||
		row.mode.retain_column.empty()) {
		return false;
	}
	const auto *column = RetainColumnAt(rule, &row, columns);
	const auto *was = RetainedColumn(&row, true);
	return !(column && HoldsDates(column->lake_type)) && !(column && was && column->column_id == was->column_id);
}

//! Whether `after`, a registered table's mode under `rule`, is not what its row holds: another mode, age or column.
template <class COLUMN>
bool ModeChanges(const RuleOfTable &rule, const RegisteredTable &row, const TableMode &after,
				 const std::vector<COLUMN> &columns) {
	if (after.mode != row.mode.mode || after.older_than != row.mode.older_than) {
		return true;
	}
	const auto *column = after.mode == "retain" ? RetainColumnAt(rule, &row, columns) : nullptr;
	const auto *was = RetainedColumn(&row, false);
	return (column && HoldsDates(column->lake_type) && (!was || was->column_id != column->column_id)) ||
		   LosesRetainColumn(rule, row, after, columns);
}

std::string NoRetainColumn(const std::string &name, const std::string &column, const std::string &type) {
	return "retain judges table " + name + " by column " + column +
		   (type.empty() ? ", which it has not" : ", which is " + type + ", not a date or a time stamp");
}

//! retain's lake column at Q (RetainColumnAt), and the registry's column that holds the values the step's deleted rows
//! had. With none, a call's new rule is refused, and a recorded one keeps every deleted row, as `accumulate` does,
//! which `warnings` says once: it never fails a step.
void SettleRetain(const RuleOfTable &rule, const RegisteredTable *row, SourceTable &table,
				  std::vector<std::string> &warnings) {
	if (table.mode.mode != "retain") {
		return;
	}
	const auto *column = RetainColumnAt(rule, row, table.columns);
	const auto *was = RetainedColumn(row, false);
	if (column && HoldsDates(column->lake_type)) {
		table.mode.retain_column = column->lake_name;
		if (row) {
			// A column added in the step is NULL in the rows it deletes: they are judged by the one before it.
			for (const auto &c : row->columns) {
				table.judged_id = c.column_id == column->column_id ? c.column_id : table.judged_id;
			}
			if (table.judged_id == SourceTable::NOT_JUDGED && was && HoldsDates(was->lake_type)) {
				table.judged_id = was->column_id;
			}
			table.keeps_all = table.judged_id == SourceTable::NOT_JUDGED;
		}
		return;
	}
	const auto *last = RetainedColumn(row, true);
	const auto named = rule.entry && !rule.entry->column.empty() ? rule.entry->column
					   : last									 ? last->duckdb_name
																 : std::string("(none)");
	const auto message = NoRetainColumn(QualifiedName(table.schema_name, table.table_name),
										column ? column->duckdb_name : named, column ? column->sql_type : "");
	// A pattern's table that has no such column keeps every row; one named is refused, as mistyped.
	if (rule.news && !rule.by_pattern && !(table.as_copied && !column)) {
		throw InvalidInputException("%s: %s", APPLY, message);
	}
	table.keeps_all = true;
	if (column) {
		table.mode.retain_column = column->lake_name;
	} else if ((rule.news || rule.anew) && !rule.entry->column.empty()) {
		// The column of the rule before it is not this one's: with it, the next step would judge by it.
		table.mode.retain_column.clear();
	}
	for (const auto &k : table.kept) {
		if (!column && !table.mode.retain_column.empty() && k.renamed_from == table.mode.retain_column) {
			table.mode.retain_column = k.lake_name;
			break;
		}
	}
	if (!row || row->mode.mode != "retain" || (was && HoldsDates(was->lake_type))) {
		warnings.push_back(std::string(APPLY) + ": " + message +
						   ": every row deleted is kept, as in the mode 'accumulate', until it has one or retain := "
						   "names another (spec 089 D10)");
	}
}

//! What a table given a mode that keeps rows, or a history, does not keep: D3's limit, or with a history the rows no
//! version applied holds (asked for only where a step passes versions over).
std::string ModeWarning(const std::string &name, const TableMode &mode, bool each, bool history) {
	if (history) {
		return StringUtil::Format(
			"%s: table %s in mode '%s', its changes logged in its history: a row the source made and deleted between "
			"two versions applied is in neither; step := 'each' applies every version (spec 089 D10)",
			APPLY, name, mode.mode);
	}
	return StringUtil::Format(
		"%s: table %s in mode '%s': a row deleted and replaced by another of its key (in a table with no key, in its "
		"heap slot) between two versions applied reads as an update, and is overwritten, not kept; keep_history := "
		"['%s'] keeps it in the table's history%s (spec 089 D3, D10)",
		APPLY, name, mode.mode, name, each ? "" : ", and step := 'each' applies every version");
}

//! The key of `sorting` / `partitioning` that is a pattern and no name of `named`: they take names alone, a layout
//! being of one table's columns, and would pass it over without a word. Null when there is none.
template <class NAMED>
const std::string *LayoutPattern(const ApplyBindData &bind, const NAMED &named) {
	for (const auto *layouts : {&bind.sorting, &bind.partitioning}) {
		for (const auto &layout : *layouts) {
			if (IsNamePattern(layout.first) && !named.count(layout.first)) {
				return &layout.first;
			}
		}
	}
	return nullptr;
}

void RefuseLayoutPattern(const std::string &key) {
	throw InvalidInputException(
		"%s: sorting / partitioning take names of tables (schema.table), not patterns, and no table is named %s: give "
		"each table its own",
		APPLY, key);
}

//! A name in `modes` / `retain` that is no table's, or a pattern no table's name matches, is refused: mistyped, its
//! table would mirror the deletes. So is a pattern's new `retain` rule by a column no table it matches has as a date:
//! every one would keep all its rows. And so is a name's, by a column its table has as a date neither in the lake nor
//! at a version read here, before any commit records the rule: it were no news to the step that moves or loads the
//! table (SettleRetain), if this one skips it or the source has it only later. The tables are the registry's and those
//! of the versions the call goes over: the first and the last, then, for a key none of them fits, the ones between.
//! `held`: with no step, the version whose tables `schema_only` makes, for it records the keys all the same.
void RequireModeTables(ApplySession &session, const ApplyBindData &bind, ApplyState &state,
					   const std::vector<PlannedStep> &steps, const TableScope &scope,
					   const std::vector<RegisteredTable> &registered, const SourceVersion *held = nullptr) {
	const bool names_none =
		bind.modes.empty() && bind.histories.empty() && !LayoutPattern(bind, std::set<std::string>());
	if (state.modes_checked || names_none || (steps.empty() && !held)) {
		return;
	}
	// Each table's name, and its columns that hold dates at a version the call applies: one the source has dropped, or
	// a version passed over had, judges nothing.
	std::map<std::string, std::set<std::string>> tables;
	// The tables that had each name, and every column one has in the lake or had at a version read, whatever its name
	// then: a rule by name follows its table through a rename (RuleOf).
	std::map<std::string, std::set<int32_t>> named;
	std::map<int32_t, std::map<std::string, std::string>> types;
	auto add = [&](int32_t object_id, const std::string &column, const std::string &type) {
		auto &was = types[object_id].emplace(column, type).first->second;
		was = type.empty() ? type : was;
	};
	for (const auto &r : registered) {
		const auto name = StringUtil::Lower(QualifiedName(r.schema_name, r.table_name));
		tables[name];
		named[name].insert(r.object_id);
		for (const auto &c : r.columns) {
			add(r.object_id, StringUtil::Lower(c.duckdb_name), HoldsDates(c.lake_type) ? std::string() : c.sql_type);
		}
	}
	using NamedTable = std::pair<const std::string, std::set<std::string>>;
	// Of the tables of a name, the type of a column: null where none has it, empty where one has it as a date.
	auto type_of = [&](const std::string &name, const std::string &column) {
		const std::string *type = nullptr;
		auto ids = named.find(name);
		if (ids == named.end()) {
			return type;
		}
		for (const auto id : ids->second) {
			auto found = types[id].find(column);
			if (found != types[id].end() && (!type || found->second.empty())) {
				type = &found->second;
			}
		}
		return type;
	};
	auto known = [&](const std::string &key) {
		// A key recorded was some table's when it was given; it is no name a pattern may match.
		return tables.count(key) > 0 || state.registry.rules.count(key) > 0 ||
			   state.registry.histories.count(key) > 0 ||
			   std::any_of(tables.begin(), tables.end(),
						   [&](const NamedTable &table) { return MatchesName(key, table.first); });
	};
	const auto rules = RulesOf(bind, state.registry);
	// `all_read`: no version is left where a table of the name may be.
	auto undated = [&](bool all_read) -> const std::string * {
		for (const auto &m : bind.modes) {
			const auto &rule = rules.at(m.first);
			auto recorded = state.registry.rules.find(m.first);
			if (rule.mode != "retain" || rule.column.empty() ||
				(recorded != state.registry.rules.end() && recorded->second.IsSame(rule))) {
				continue;
			}
			const auto column = StringUtil::Lower(rule.column);
			if (!IsNamePattern(m.first)) {
				// A name no table has any more was some table's when it was given: it judges none.
				const auto *type = type_of(m.first, column);
				if ((all_read && !named.count(m.first)) || (type && type->empty())) {
					continue;
				}
				return &m.first;
			}
			if (std::none_of(tables.begin(), tables.end(), [&](const NamedTable &table) {
					return MatchesName(m.first, table.first) && table.second.count(column) > 0;
				})) {
				return &m.first;
			}
		}
		return nullptr;
	};
	auto check = [&]() -> const std::string * {
		for (const auto &m : bind.modes) {
			if (!known(m.first)) {
				return &m.first;
			}
		}
		for (const auto &h : bind.histories) {
			if (!known(h)) {
				return &h;
			}
		}
		return LayoutPattern(bind, tables);
	};
	// The versions, and whether the call applies each.
	std::vector<std::pair<int64_t, bool>> versions;
	if (steps.empty()) {
		versions.emplace_back(held->number, true);
	} else {
		versions = {{state.versions[steps.front().q].number, true}, {state.versions[steps.back().q].number, true}};
	}
	for (const auto &step : steps) {
		for (const auto v : step.skipped) {
			versions.emplace_back(state.versions[v].number, false);
		}
		versions.emplace_back(state.versions[step.q].number, true);
	}
	std::set<int64_t> read;
	for (const auto &v : versions) {
		if ((check() || (v.second && undated(false))) && read.insert(v.first).second) {
			for (const auto &there : SourceColumnTypes(session, bind.source, v.first, scope)) {
				auto &dates = tables[there.name];
				named[there.name].insert(there.object_id);
				for (const auto &c : there.types) {
					add(there.object_id, c.first, c.second);
					if (v.second && c.second.empty()) {
						dates.insert(c.first);
					}
				}
			}
		}
	}
	const auto *unknown = check();
	if (unknown && unknown == LayoutPattern(bind, tables)) {
		RefuseLayoutPattern(*unknown);
	}
	if (unknown) {
		throw InvalidInputException(
			"%s: modes / retain / keep_history name %s, no user table of the source in the registry's scope "
			"(schema.table, or a pattern of such names)",
			APPLY, *unknown);
	}
	const auto *no_dates = undated(true);
	if (no_dates && !IsNamePattern(*no_dates)) {
		const auto &column = rules.at(*no_dates).column;
		const auto *type = type_of(*no_dates, StringUtil::Lower(column));
		throw InvalidInputException("%s: %s", APPLY, NoRetainColumn(*no_dates, column, type ? *type : std::string()));
	}
	if (no_dates) {
		throw InvalidInputException(
			"%s: retain judges the tables of the pattern %s by column %s, and none of them has a date or a time stamp "
			"of that name at a version applied: every row deleted would be kept",
			APPLY, *no_dates, rules.at(*no_dates).column);
	}
	state.modes_checked = true;
}

//! Nothing to apply, yet the call gives a table of the lake another mode or rule than it has: refused, as json_type is.
//! `schema_only` applies none either, and gives them to the empty tables itself (PlanSchema).
void RequireModesApplied(ApplySession &session, const ApplyBindData &bind, ApplyState &state) {
	const std::string why = bind.schema_only ? "schema_only applies none" : "the lake holds the newest";
	const bool layout_pattern = LayoutPattern(bind, std::set<std::string>()) != nullptr;
	if ((bind.modes.empty() && !bind.histories_given && !layout_pattern) || state.applied > 0 ||
		!state.registry.complete) {
		return;
	}
	const auto registered = ReadRegisteredTables(session, bind.lake, false);
	if (layout_pattern && !bind.schema_only) {
		std::set<std::string> named;
		for (const auto &r : registered) {
			named.insert(StringUtil::Lower(QualifiedName(r.schema_name, r.table_name)));
		}
		const auto *pattern = LayoutPattern(bind, named);
		if (pattern) {
			RefuseLayoutPattern(*pattern);
		}
	}
	if (bind.modes.empty() && !bind.histories_given) {
		return;
	}
	state.rules = RulesOf(bind, state.registry);
	state.histories = HistoriesOf(bind, state.registry);
	state.histories_off = bind.histories_given && bind.histories.empty();
	for (const auto &r : registered) {
		const auto name = QualifiedName(r.schema_name, r.table_name);
		if (!r.InLake() || (bind.schema_only && r.IsEmpty())) {
			continue;
		}
		const auto lower = StringUtil::Lower(name);
		if (bind.histories_given && KeepsHistory(state, name, &r, nullptr) != r.history.keep &&
			(r.status == "live" || r.history.keep) &&
			// One that lags follows the list recorded for it with the version that moves it, and one a step could not
			// turn off is in the registry's as left on (LeftOnRecorded): the same call again changes nothing.
			(r.applied_backup_set.empty() ||
			 (IsListed(state.histories, lower) != IsListed(state.registry.histories, lower) &&
			  !state.registry.histories_left_on.count(lower)))) {
			throw InvalidInputException(
				"%s: keep_history takes effect at a version applied, and %s (table %s %s): give it with the next "
				"version",
				APPLY, why, name, r.history.keep ? "keeps a history" : "keeps none");
		}
		if (bind.histories_given && !bind.schema_only && state.registry.histories_left_on.count(lower) &&
			IsListed(state.histories, lower)) {
			// Not recorded here, it would be off again with the version that moves the table.
			throw InvalidInputException(
				"%s: keep_history takes effect at a version applied, and %s (table %s keeps its history only until it "
				"moves, a list before took it off): give it with the next version",
				APPLY, why, name);
		}
		const auto rule = RuleOf(bind, state, name, &r, r.columns);
		if (!rule.given) {
			continue;
		}
		const auto after = ModeAfter(rule, name, r.mode);
		if (after.mode == "retain" && rule.news && !rule.by_pattern) {
			const auto *column = RetainColumnAt(rule, &r, r.columns);
			if (!column || !HoldsDates(column->lake_type)) {
				throw InvalidInputException("%s: %s", APPLY,
											NoRetainColumn(name, column ? column->duckdb_name : rule.entry->column,
														   column ? column->sql_type : ""));
			}
		}
		if (!ModeChanges(rule, r, after, r.columns)) {
			continue;
		}
		// One that lags takes the mode recorded for it with the version that moves it, but no pattern's that keeps
		// less of it.
		auto recorded = RuleFor(state.registry.rules, lower);
		if (!r.applied_backup_set.empty() && recorded != state.registry.rules.end() &&
			recorded->second.IsSame(*rule.entry) &&
			(recorded->first == lower || !KeepsLess(recorded->second, false, r, r.columns))) {
			continue;
		}
		throw InvalidInputException(
			"%s: the mode given to %s takes effect at a version applied, and %s (its mode is '%s'): give it with the "
			"next "
			"version",
			APPLY, name, why, r.mode.mode);
	}
	if (bind.schema_only) {
		return;	 // it records what the call gives
	}
	// A key that changes no table now is for later: a pattern for the tables made then, a name to go before a pattern
	// given then. Not recorded here, it would be lost without a word.
	auto refuse = [&](const std::string &key) {
		throw InvalidInputException(
			"%s: the %s %s in modes / retain / keep_history is recorded with a version applied, and %s: give it "
			"with the next version",
			APPLY, IsNamePattern(key) ? "pattern" : "name", key, why);
	};
	for (const auto &m : bind.modes) {
		auto recorded = state.registry.rules.find(m.first);
		if (recorded == state.registry.rules.end() || !recorded->second.IsSame(state.rules[m.first])) {
			refuse(m.first);
		}
	}
	if (bind.histories_given) {
		for (const auto *keys : {&state.histories, &state.registry.histories}) {
			for (const auto &key : *keys) {
				if (state.histories.count(key) != state.registry.histories.count(key) &&
					!state.registry.histories_left_on.count(key)) {
					if (!state.histories.count(key)) {
						throw InvalidInputException(
							"%s: %s is taken off keep_history with a version applied, and %s: give the list with the "
							"next version",
							APPLY, key, why);
					}
					refuse(key);
				}
			}
		}
	}
}

//! Whether a registered table of an archive mode holds rows the source deleted.
bool HoldsArchive(ApplySession &session, const LakeTarget &lake, const RegisteredTable &r) {
	if (!r.mode.Archives()) {
		return false;
	}
	const auto rows = session.Query("SELECT count(*) FROM " + LakeTableName(lake, r.lake_schema, r.lake_table) +
									" WHERE " + DELETED_AT + " IS NOT NULL");
	return rows[0][0].GetValue<int64_t>() > 0;
}

//! retain by a datetime2(7): what the reader reads as NULL has no date.
void WarnOfNanoseconds(const std::string &name, const SourceTable &table, std::vector<std::string> &warnings) {
	for (const auto &c : table.columns) {
		if (table.mode.mode == "retain" && c.lake_name == table.mode.retain_column && c.lake_type == "TIMESTAMP_NS") {
			warnings.push_back(StringUtil::Format(
				"%s: table %s is retained by %s, a datetime2(7) read as TIMESTAMP_NS: a value outside 1677-2262 "
				"is NULL there, so has no age, and the row's delete is applied; attach the source with "
				"datetime2_7_as 'timestamp' to keep such rows",
				APPLY, name, c.duckdb_name));
		}
	}
}

//! A computed column that is not persisted is not in the lake, a backup holding no value of it: said when the table is
//! made there, or the column added.
void WarnOfNotStored(const std::string &name, const SourceTable &table, const RegisteredTable *row,
					 std::vector<std::string> &warnings) {
	std::string columns;
	for (const auto &c : table.not_stored) {
		if (!row || !row->omitted.count(c.first)) {
			columns += (columns.empty() ? "" : ", ") + c.second;
		}
	}
	if (!columns.empty()) {
		warnings.push_back(StringUtil::Format(
			"%s: table %s has no column %s in the lake: computed and not persisted, a backup holds no value of it; "
			"PERSISTED at the source, or computed in a view over the lake table, it is there",
			APPLY, name, columns));
	}
}

//! Whether the source had table `t` under its name at `version`.
bool HadTable(ApplySession &session, const std::string &source, int64_t version, const SourceTable &t) {
	const auto rows = session.Query("SELECT count(*) FROM mssql_backup_tables(" + SQLString::ToString(source) +
									", version := " + std::to_string(version) +
									", recovery := true) WHERE object_id = " + std::to_string(t.object_id) +
									" AND schema_name = " + SQLString::ToString(t.schema_name) +
									" AND table_name = " + SQLString::ToString(t.table_name));
	return rows[0][0].GetValue<int64_t>() > 0;
}

std::string SetModeSql(const LakeTarget &lake, int32_t object_id, const TableMode &mode) {
	auto nullable = [](const std::string &text) { return text.empty() ? "NULL" : SQLString::ToString(text); };
	return "UPDATE " + RegistryTable(lake, "tables") + " SET mode = " + SQLString::ToString(mode.mode) +
		   ", retain_column = " + nullable(mode.retain_column) + ", retain_older_than = " + nullable(mode.older_than) +
		   " WHERE object_id = " + std::to_string(object_id);
}

//! A table gone at the source given another archive mode (`m.mode`): recorded with it, and the archive's column added
//! to one that mirrored, so later calls keep it. `gone`: the registry's table after the step.
std::vector<std::string> KeepGoneSql(const LakeTarget &lake, const TableMove &m, RegisteredTable &gone) {
	std::vector<std::string> sql;
	const auto name = QualifiedName(gone.schema_name, gone.table_name);
	const auto alter = "ALTER TABLE " + LakeTableName(lake, gone.lake_schema, gone.lake_table) + " ";
	if (!gone.mode.Archives()) {
		std::set<std::string> used;
		for (const auto &c : gone.columns) {
			used.insert(StringUtil::Lower(c.lake_name));
		}
		for (auto &c : gone.columns) {
			if (!StringUtil::CIEquals(c.lake_name, DELETED_AT)) {
				continue;
			}
			// The source's own column of the name.
			const auto was = c.lake_name;
			for (int i = 2; used.count(StringUtil::Lower(c.lake_name)); i++) {
				c.lake_name = was + "__v" + std::to_string(i);
			}
			sql.push_back(alter + "RENAME " + SQLIdentifier::ToString(was) + " TO " +
						  SQLIdentifier::ToString(c.lake_name));
			sql.push_back("UPDATE " + RegistryTable(lake, "columns") + " SET lake_name = " +
						  SQLString::ToString(c.lake_name) + " WHERE object_id = " + std::to_string(gone.object_id) +
						  " AND lake_name = " + SQLString::ToString(was));
		}
		sql.push_back(alter + "ADD COLUMN " + DELETED_AT + " TIMESTAMP");
		gone.planned = true;
	}
	auto mode = m.mode;
	if (mode.mode == "retain") {
		const auto *column = RetainColumnAt(m.rule, &m.registered, gone.columns);
		column = column ? column : RetainColumnAt(m.rule, &m.registered, gone.kept);
		const bool dated = column && HoldsDates(column->lake_type);
		if (!dated && m.rule.news && !m.rule.by_pattern) {
			throw InvalidInputException("%s: %s", APPLY,
										NoRetainColumn(name, column ? column->duckdb_name : m.rule.entry->column,
													   column ? column->sql_type : ""));
		}
		if (dated) {
			mode.retain_column = column->lake_name;
		} else if (m.rule.news && !m.rule.entry->column.empty()) {
			mode.retain_column.clear();	 // the rule before it named it
		}
	}
	gone.mode = mode;
	sql.push_back(SetModeSql(lake, gone.object_id, mode));
	return sql;
}

//! The names in the lake of tables and views the applier did not make, lower case.
std::set<LakeName> ForeignNames(ApplySession &session, const LakeTarget &lake,
								const std::vector<RegisteredTable> &registered) {
	std::set<LakeName> names;
	for (const auto &name : session.LakeNames(lake, true)) {
		names.emplace(StringUtil::Lower(name.first), StringUtil::Lower(name.second));
	}
	for (const auto &r : registered) {
		const auto schema = StringUtil::Lower(r.lake_schema);
		if (r.InLake()) {
			names.erase({schema, StringUtil::Lower(r.lake_table)});
		}
		if (r.history.Exists()) {
			names.erase({schema, StringUtil::Lower(r.history.lake_table)});
		}
	}
	return names;
}

//! A lake table is made or renamed under a name another writer's table or view has: refused by name.
void RequireNameFree(const ApplyState &state, const LakeTarget &lake, const std::string &source_name,
					 const std::string &schema, const std::string &table) {
	if (state.foreign_names.count({StringUtil::Lower(schema), StringUtil::Lower(table)})) {
		throw InvalidInputException(
			"%s: the lake has a table or view %s that the applier did not make, under the name table %s needs: drop or "
			"rename it. To set up partitions, sort or options before the rows are loaded, let schema_only := true make "
			"the empty tables, then ALTER those",
			APPLY, QualifiedName(lake.SchemaLabel(schema), table), source_name);
	}
}

//! Whether a table schema_only made has rows all the same: another writer's.
bool HoldsRows(ApplySession &session, const std::string &lake_table) {
	return session.Query("SELECT 1 FROM " + lake_table + " LIMIT 1").size() > 0;
}

bool HoldsRows(ApplySession &session, const LakeTarget &lake, const RegisteredTable &r) {
	return HoldsRows(session, LakeTableName(lake, r.lake_schema, r.lake_table));
}

void SetMode(SourceTable &t, const TableMode &mode, const std::string &archived_at) {
	t.mode = mode;
	t.archived_at = archived_at;
	for (const auto &c : t.columns) {
		if (mode.Archives() && t.unreadable.empty() && StringUtil::CIEquals(c.duckdb_name, DELETED_AT)) {
			t.unreadable = "its column " + c.duckdb_name + " is named as the one mode '" + mode.mode +
						   "' marks kept rows in: not applied";
		}
	}
}

void SetHistory(SourceTable &t, bool keep, const TableHistory &was) {
	t.history = was;
	t.history.keep = keep;
	for (const auto &c : t.columns) {
		if (keep && t.unreadable.empty() && IsHistoryOwnColumn(c.duckdb_name)) {
			t.unreadable = "its column " + c.duckdb_name + " is named as one of its history's own: not applied";
		}
	}
}

//! The tables' part of a step from the head P to Q, by mode (D10). Each registered table moves from its own version
//! (D8): the head's, or the one it lags at; a table the source no longer has is dropped; one the lake lacks is loaded
//! (D11), in the step's transaction when the source made it in the step or under 'atomic', else in a commit of its own
//! first. A table's columns are brought to Q's in place (D5, PR 2c), then its rows: by the feed's change set (D3), or
//! compared with Q's where none holds (D7: a reload, another key, a break, a lost P). Only a table moved to another
//! schema is made again: DuckLake has no ALTER for it. An unrecoverable table is skipped (it lags, D8), applied as read
//! (`unrecoverable := 'as_read'`, D2: compared with Q on every step until one recovers it) or refuses the step
//! ('strict').
StepWork PlanStepWork(ApplySession &session, const ApplyBindData &bind, ApplyState &state, const PlannedStep &step,
					  const TableScope &scope, const std::string &json_type,
					  const std::vector<RegisteredTable> &registered, const std::vector<SourceView> &views) {
	StepWork work;
	const auto &q = state.versions[step.q];
	auto source_tables =
		ReadSourceTables(session, bind.source, q.number, scope, json_type == "variant", bind.as_read, q.kind == "log");
	std::map<int32_t, SourceTable *> by_id;
	for (auto &t : source_tables) {
		by_id[t.object_id] = &t;
	}
	// Archived rows are marked with the finish time of Q's backup (D3).
	const auto archived_at =
		SQLString::ToString(Timestamp::ToString(Timestamp::FromEpochMicroSeconds(q.finish_micros))) + "::TIMESTAMP";
	const bool each = bind.options.cadence == StepCadence::EACH;
	const auto finished = Timestamp::ToString(Timestamp::FromEpochMicroSeconds(q.finish_micros));
	const auto stamp = HistoryStamp(q.backup_set, q.last_lsn, archived_at);
	auto live_history = [&](TableHistory &history, bool logged_before) {
		history.since = logged_before && !history.since.empty() ? history.since : finished;
	};
	// Said when a table is given an archive mode, or a history whose steps pass versions over.
	auto warn_of_mode = [&](const std::string &name, const SourceTable &t, bool new_mode, bool new_history,
							std::vector<std::string> &warnings) {
		if (t.history.keep ? !each && (new_mode || new_history) : new_mode) {
			warnings.push_back(ModeWarning(name, t.mode, each, t.history.keep));
		}
	};
	std::map<std::string, size_t> version_of;
	for (size_t i = 0; i < state.versions.size(); i++) {
		version_of[state.versions[i].backup_set] = i;
	}
	const bool follows = step.transition == StepTransition::STEP;
	// Each table's P: the head's, or its own. The feed is asked once a P (D8: grouped by P).
	std::map<size_t, std::map<int32_t, ChangedTable>> changed_by_p;
	auto changed_from = [&](size_t p) -> const std::map<int32_t, ChangedTable> & {
		auto found = changed_by_p.find(p);
		if (found == changed_by_p.end()) {
			found =
				changed_by_p
					.emplace(p, ReadChangedTables(session, bind.source, state.versions[p].number, q.number, registered))
					.first;
		}
		return found->second;
	};
	const std::map<int32_t, ChangedTable> empty;
	const auto &head_changes = step.has_p && follows ? changed_from(step.p) : empty;
	auto skip = [&](const std::string &name, const std::string &reason, bool unrecoverable) {
		if (unrecoverable && bind.strict_unrecoverable) {
			throw InvalidInputException(
				"%s: table %s is unrecoverable at version %lld (%s); unrecoverable := 'skip' "
				"lets it lag until a version recovers it, 'as_read' takes it as the backup copied it "
				"(spec 089 D2, D8)",
				APPLY, name, static_cast<long long>(q.number), reason);
		}
		work.skipped.emplace_back(name, reason);
	};
	for (auto &t : source_tables) {
		// The listing names the state alone; the changes of the step say why.
		auto why = t.unrecoverable || t.as_read ? head_changes.find(t.object_id) : head_changes.end();
		if (why != head_changes.end() && why->second.unrecoverable && !why->second.reason.empty() &&
			StringUtil::StartsWith(t.reason, "unrecoverable")) {
			t.reason = why->second.reason + t.reason.substr(std::string("unrecoverable").size());
		}
	}
	auto note_as_read = [&](const SourceTable &t) {
		if (t.as_read) {
			work.readings.as_read.emplace_back(QualifiedName(t.schema_name, t.table_name), t.reason);
		}
	};
	auto warn_as_read = [&](const SourceTable &t, std::vector<std::string> &warnings) {
		note_as_read(t);
		if (t.as_read) {
			warnings.push_back(StringUtil::Format(
				"%s: table %s is applied as read at version %lld, not as RESTORE gives it (%s): changes of "
				"transactions that did not commit may show, others may be missing; the first version that recovers it "
				"puts it right (unrecoverable := 'as_read')",
				APPLY, QualifiedName(t.schema_name, t.table_name), static_cast<long long>(q.number), t.reason));
		}
	};
	auto lower_name = [](const std::string &schema, const std::string &table) {
		return std::make_pair(StringUtil::Lower(schema), StringUtil::Lower(table));
	};
	// The source's tables the registry does not follow under their object ids, by name.
	std::map<std::pair<std::string, std::string>, SourceTable *> unfollowed;
	std::set<std::pair<std::string, std::string>> exact_at_q;
	for (auto &t : source_tables) {
		unfollowed[{t.schema_name, t.table_name}] = &t;
		exact_at_q.insert({t.schema_name, t.table_name});
	}
	for (const auto &r : registered) {
		auto found = by_id.find(r.object_id);
		if (r.InLake() && found != by_id.end()) {
			unfollowed.erase({found->second->schema_name, found->second->table_name});
		}
	}
	// A table built anew and followed on its own meanwhile (t_new), renamed at the source over one an archive mode
	// keeps (t): the lake has one table of it (DQ-49), t's, carried on and compared with Q; t_new's, a mirror, goes.
	// One that keeps rows of its own stays, and both do.
	// The name in another case is the table's too, where no table at Q has it exactly and that one came by it in the
	// step: two tables of a case-sensitive source stay two.
	auto same_table = [&](const RegisteredTable &r, const SourceTable &t) {
		return lower_name(r.schema_name, r.table_name) == lower_name(t.schema_name, t.table_name) &&
			   ((r.schema_name == t.schema_name && r.table_name == t.table_name) ||
				!exact_at_q.count({r.schema_name, r.table_name}));
	};
	auto mode_of = [&](const RegisteredTable &r) {
		const auto name = QualifiedName(r.schema_name, r.table_name);
		return ModeAfter(RuleOf(bind, state, name, &r, r.columns), name, r.mode);
	};
	// Whether it keeps rows, or their history, past the source's: such a table is carried on under its name.
	auto keeps_of = [&](const RegisteredTable &r) {
		return mode_of(r).Archives() || r.history.Exists() ||
			   KeepsHistory(state, QualifiedName(r.schema_name, r.table_name), &r, nullptr);
	};
	// Of the tables under one name that all lost their object (a rebuild renamed over it, twice), the one that followed
	// the source last: live, else the last one named beside the others.
	auto newest = [&](const RegisteredTable &r) {
		auto rank = [](const RegisteredTable &t) {
			return std::make_tuple(t.status == "live", LakeNameVersion(t.lake_table, t.table_name), t.object_id);
		};
		for (const auto &other : registered) {
			if (other.InLake() && !by_id.count(other.object_id) &&
				lower_name(other.schema_name, other.table_name) == lower_name(r.schema_name, r.table_name) &&
				((other.schema_name == r.schema_name && other.table_name == r.table_name) ||
				 !exact_at_q.count({r.schema_name, r.table_name})) &&
				rank(r) < rank(other)) {
				return false;
			}
		}
		return true;
	};
	auto anew_of = [&](const RegisteredTable &r) {
		if (!newest(r)) {
			return unfollowed.end();
		}
		auto anew = unfollowed.find({r.schema_name, r.table_name});
		if (anew != unfollowed.end() || !keeps_of(r)) {
			return anew;
		}
		for (anew = unfollowed.begin(); anew != unfollowed.end(); ++anew) {
			const auto &t = *anew->second;
			bool its_own = false;
			for (const auto &other : registered) {
				its_own = its_own ||
						  (other.InLake() && other.schema_name == t.schema_name && other.table_name == t.table_name);
			}
			if (same_table(r, t) && !its_own && step.has_p &&
				!HadTable(session, bind.source, state.versions[step.p].number, t)) {
				break;
			}
		}
		return anew;
	};
	std::set<int32_t> absorbed;
	std::map<int32_t, std::string> both_stay;
	for (const auto &r : registered) {
		if (!r.InLake() || by_id.count(r.object_id) || !newest(r) || !keeps_of(r) || anew_of(r) != unfollowed.end()) {
			continue;
		}
		const auto name = QualifiedName(r.schema_name, r.table_name);
		for (const auto &other : registered) {
			auto found = by_id.find(other.object_id);
			if (!other.InLake() || found == by_id.end() || !same_table(r, *found->second) ||
				found->second->unrecoverable || !found->second->unreadable.empty()) {
				continue;
			}
			const bool exact = found->second->schema_name == r.schema_name && found->second->table_name == r.table_name;
			if (!exact && lower_name(other.schema_name, other.table_name) == lower_name(r.schema_name, r.table_name)) {
				continue;  // named so before: another table
			}
			const auto at_q = QualifiedName(found->second->schema_name, found->second->table_name);
			const auto rule = RuleOf(bind, state, at_q, &other, found->second->columns);
			if (other.history.Exists() || (other.mode.Archives() && ModeAfter(rule, at_q, other.mode).Archives())) {
				// Said in the step that gives it the name.
				if (other.schema_name != r.schema_name || other.table_name != r.table_name) {
					both_stay.emplace(other.object_id, name);
				}
				continue;
			}
			bool named_as_archive = false;
			for (const auto &c : found->second->columns) {
				named_as_archive =
					named_as_archive || (mode_of(r).Archives() && StringUtil::CIEquals(c.duckdb_name, DELETED_AT));
			}
			if (named_as_archive) {
				continue;  // no archive table can be made of it: both stay
			}
			if (rule.keeps_less) {
				work.rules_not_loaded.insert(rule.key);
			}
			absorbed.insert(other.object_id);
			unfollowed[{r.schema_name, r.table_name}] = found->second;
		}
	}
	// What each table followed does in the step.
	std::vector<TableMove> moves;
	// The lake tables dropped before the step's other statements: one absorbed, one loaded ahead of the step.
	std::vector<RegisteredTable> given_up;
	std::vector<RegisteredTable> remade;
	for (const auto &r : registered) {
		if (!r.InLake()) {
			work.after.push_back(r);
			continue;
		}
		if (absorbed.count(r.object_id)) {
			given_up.push_back(r);
			continue;
		}
		TableMove m;
		m.registered = r;
		m.registry_id = r.object_id;
		auto found = by_id.find(r.object_id);
		auto anew = found != by_id.end() ? unfollowed.end() : anew_of(r);
		if (found != by_id.end()) {
			m.at_q = found->second;
		} else if (anew != unfollowed.end()) {
			m.at_q = anew->second;
			m.made_anew = true;
			unfollowed.erase(anew);
			m.registered = CarriedOn(r, *m.at_q);
		}
		// Loaded ahead of a version before the one it holds (D11, a step cut short): it has rows of the source's
		// future.
		auto loaded = r.applied_backup_set.empty() ? version_of.end() : version_of.find(r.applied_backup_set);
		const bool ahead_of_q = loaded != version_of.end() && loaded->second >= step.q;
		const auto name_at_q = m.at_q ? QualifiedName(m.at_q->schema_name, m.at_q->table_name)
									  : QualifiedName(r.schema_name, r.table_name);
		m.rule = m.at_q ? RuleOf(bind, state, name_at_q, &m.registered, m.at_q->columns,
								 ahead_of_q && !HoldsArchive(session, bind.lake, r))
						: RuleOf(bind, state, name_at_q, &r, r.columns);
		if (m.rule.keeps_less) {
			work.rules_not_loaded.insert(m.rule.key);
		}
		m.mode = ModeAfter(m.rule, name_at_q, r.mode);
		m.mode_changed = m.at_q ? ModeChanges(m.rule, m.registered, m.mode, m.at_q->columns)
								: ModeChanges(m.rule, m.registered, m.mode, m.registered.columns);
		std::string off;
		// One gone at the source is given a history when it is back: nothing of it is left to log.
		m.keep_history = KeepsHistory(state, name_at_q, &r, &off) && (m.at_q || r.history.keep);
		if (!m.at_q && ahead_of_q && (m.mode.Archives() || m.keep_history) && !HoldsArchive(session, bind.lake, r)) {
			given_up.push_back(r);	// not made at the source yet
			continue;
		}
		if (!m.at_q) {
			moves.push_back(std::move(m));
			continue;
		}
		SetMode(*m.at_q, m.mode, archived_at);
		SetHistory(*m.at_q, m.keep_history, m.registered.history);
		if (r.IsEmpty() && !m.at_q->unrecoverable && m.at_q->unreadable.empty() &&
			(r.mode.Archives() || m.mode.Archives() || r.history.Exists())) {
			// Made empty for a source that changed since: an archive mode or a history would keep what no row of it had
			// (a column gone, the name before). It is made again as at Q, with the layout and the options it has.
			auto as_made = *m.at_q;
			KeepJsonDecisions(m.registered, as_made);
			if ((m.made_anew || ShapeChanged(m.registered, as_made) || r.schema_name != as_made.schema_name ||
				 r.table_name != as_made.table_name) &&
				(r.planned || !HoldsRows(session, bind.lake, r))) {
				given_up.push_back(r);
				if (m.made_anew) {
					remade.push_back(m.registered);
				}
				continue;
			}
		}
		// The version the table holds: the head's, or its own (D8).
		m.own = step.has_p ? step.p : 0;
		bool own_known = step.has_p;
		m.lagging = !r.applied_backup_set.empty();
		bool ahead = false;
		if (m.lagging) {
			auto v = version_of.find(r.applied_backup_set);
			own_known = v != version_of.end();
			m.own = own_known ? v->second : 0;
			auto as_loaded = *m.at_q;
			KeepJsonDecisions(m.registered, as_loaded);
			// Loaded ahead of this step (D11): it holds Q; the step's commit makes it follow the head. Loaded ahead of
			// a later version (a step cut short before), or of this one in another shape (a json_type given since):
			// made Q's, as the snapshot says.
			m.holds_q = own_known && m.own == step.q && !m.made_anew && !m.mode_changed &&
						r.as_read == m.at_q->as_read && m.keep_history == r.history.keep &&
						!ShapeChanged(m.registered, as_loaded);
			ahead = own_known && m.own >= step.q;
			if (ahead && !m.holds_q && (m.mode.Archives() || m.keep_history) &&
				(m.own > step.q || m.made_anew || ShapeChanged(m.registered, as_loaded)) && !m.at_q->unrecoverable &&
				m.at_q->unreadable.empty() && !HoldsArchive(session, bind.lake, r)) {
				// Compared with Q, the rows only its later version has would be archived, and its columns kept, though
				// the source never deleted them. It has no archive of its own: loaded again, at Q.
				given_up.push_back(r);
				if (m.made_anew) {
					// Another object has the name at Q: it is loaded with the mode and the layout of the one ahead.
					remade.push_back(m.registered);
				}
				continue;
			}
		}
		// A table gone at the source and back: no change set tells its rows. Nor of one read as it is, at P or at Q
		// (D2): a page split between two copies holds a row twice, and a change set that takes one away would take
		// both.
		m.same_chain = own_known && !ahead && !m.made_anew && r.status == "live" && (m.lagging || follows) &&
					   !r.as_read && !m.at_q->as_read;
		if (m.same_chain && m.lagging) {
			for (size_t v = m.own + 1; v <= step.q; v++) {
				if (state.versions[v].history_break) {
					m.same_chain = false;
				}
			}
			m.same_chain = m.same_chain && state.versions[m.own].recovery_fork == q.recovery_fork;
		}
		if (m.same_chain) {
			const auto &changes = m.lagging ? changed_from(m.own) : head_changes;
			auto c = changes.find(r.object_id);
			m.changed = c == changes.end() ? nullptr : &c->second;
			if (m.changed && m.changed->unrecoverable && !m.at_q->unrecoverable) {
				// Unrecoverable at P alone: only Q is judged, and its rows compared (review of #802).
				m.same_chain = false;
				m.changed = nullptr;
			}
		}
		if (!m.holds_q) {
			const auto &at_q = *m.at_q;
			m.unrecoverable = at_q.unreadable.empty() && at_q.unrecoverable;
			if (!at_q.unreadable.empty()) {
				m.stays = at_q.unreadable;
			} else if (m.unrecoverable) {
				m.stays = at_q.reason.empty() ? "unrecoverable" : at_q.reason;
			}
			if (!m.stays.empty() && !off.empty()) {
				work.histories_not_applied.insert(off);
			}
		}
		moves.push_back(std::move(m));
	}
	// A name for a lake table beside the one that holds its own: free in the lake, the registry and the source at Q.
	std::set<LakeName> names_taken;
	auto read_names = [&]() {
		if (names_taken.empty()) {
			for (const auto &name : session.LakeNames(bind.lake, true)) {
				names_taken.insert(lower_name(name.first, name.second));
			}
			for (const auto &r : registered) {
				if (r.InLake()) {
					names_taken.insert(lower_name(r.lake_schema, r.lake_table));
				}
				if (r.history.Exists()) {
					names_taken.insert(lower_name(r.lake_schema, r.history.lake_table));
				}
			}
			for (const auto &t : source_tables) {
				names_taken.insert(lower_name(t.schema_name, t.table_name));
			}
		}
	};
	auto free_name = [&](const std::string &schema, const std::string &table) {
		read_names();
		for (int i = 2;; i++) {
			const auto name = table + "__v" + std::to_string(i);
			if (names_taken.insert(lower_name(schema, name)).second) {
				return name;
			}
		}
	};
	std::set<LakeName> histories;
	for (const auto &r : registered) {
		if (r.history.Exists()) {
			histories.insert(lower_name(r.lake_schema, r.history.lake_table));
		}
	}
	SettleLakeNames(moves, histories, free_name);
	// The histories' names follow their tables': those given up first, then taken.
	auto history_name = [&](const std::string &schema, const std::string &lake_table) {
		read_names();
		const auto name = HistoryNameOf(lake_table);
		return names_taken.insert(lower_name(schema, name)).second ? name : free_name(schema, name);
	};
	std::set<LakeName> names_freed;
	for (const auto &r : given_up) {
		if (r.history.Exists()) {
			read_names();
			names_freed.insert(lower_name(r.lake_schema, r.history.lake_table));
		}
	}
	std::vector<TableMove *> named_anew;
	for (auto &m : moves) {
		const auto &history = m.registered.history;
		m.history_table = history.lake_table;
		if (!m.at_q || !m.stays.empty() || m.holds_q || (!m.keep_history && !history.Exists())) {
			continue;
		}
		const auto name = HistoryNameOf(m.lake_table);
		if (!history.Exists()) {
			named_anew.push_back(&m);
		} else if (!StringUtil::CIEquals(history.lake_table, name) && !LakeNameVersion(history.lake_table, name)) {
			named_anew.insert(named_anew.begin(), &m);
			read_names();
			names_freed.insert(lower_name(m.registered.lake_schema, history.lake_table));
		}
	}
	for (const auto &name : names_freed) {
		names_taken.erase(name);
	}
	for (auto *m : named_anew) {
		m->history_table = history_name(m->lake_schema, m->lake_table);
	}
	for (const auto &m : moves) {
		auto stays = both_stay.find(m.registry_id);
		if (stays != both_stay.end()) {
			work.skipped.emplace_back(
				stays->second,
				"it is now the table the lake holds as " + QualifiedName(m.lake_schema, m.lake_table) +
					(m.registered.mode.Archives()
						 ? ", which keeps deleted rows of its own (mode '" + m.registered.mode.mode +
							   "'): both lake tables stay, the newer one following the source"
						 : std::string(", which has a history of its own: both histories stay, the newer "
									   "one following the source")));
		}
	}
	// The step's statements in phases, so no name is taken before it is freed: the tables dropped (at the source, or to
	// be made again), every rename through a temporary name (a swap), the final names, then each table's columns and
	// rows, the tables made in the step last (D5's order).
	std::vector<PlannedStatement> drops, to_temporary, renames, body;
	// A history dropped by hand is forgotten before another takes its name.
	std::vector<std::string> forget;
	for (const auto &r : registered) {
		if (r.history.lost) {
			for (auto &s : ForgetHistorySql(bind.lake, r.object_id)) {
				drops.push_back({s, ""});
				forget.push_back(std::move(s));
			}
		}
	}
	std::set<int32_t> followed;
	// A table that goes takes the layout the lake gave it along: the registry's, for the source's table back again.
	auto keep_layout = [&](const RegisteredTable &r) {
		if (LayoutGiven(r.layout_reason, true) || LayoutGiven(r.layout_reason, false)) {
			body.push_back({LayoutSql(bind.lake, r.object_id, r.sorting, r.partitioning, r.layout_reason), ""});
		}
	};
	for (const auto &r : given_up) {
		drops.push_back({"DROP TABLE " + LakeTableName(bind.lake, r.lake_schema, r.lake_table), ""});
		names_freed.insert(lower_name(r.lake_schema, r.lake_table));
		if (absorbed.count(r.object_id)) {
			for (const auto *t : {"tables", "columns", "history_columns"}) {
				body.push_back(
					{"DELETE FROM " + RegistryTable(bind.lake, t) + " WHERE object_id = " + std::to_string(r.object_id),
					 ""});
			}
			continue;
		}
		body.push_back({SetTableStateSql(bind.lake, r.object_id, "", "dropped"), ""});
		keep_layout(r);
		auto gone = r;
		gone.was_empty = r.IsEmpty();
		gone.status = "dropped";
		gone.applied_backup_set.clear();
		if (r.history.Exists()) {
			// Made with the load: nothing is logged in it yet.
			drops.push_back({"DROP TABLE " + LakeTableName(bind.lake, r.lake_schema, r.history.lake_table), ""});
			for (auto &s : ForgetHistorySql(bind.lake, r.object_id)) {
				body.push_back({std::move(s), ""});
			}
			gone.history = TableHistory();
			gone.history.keep = r.history.keep;
		}
		if (!by_id.count(r.object_id)) {
			// Not at the source at Q: its mode and history are its name's at a later version, and it may be made under
			// another first.
			gone.mode = TableMode();
			gone.history.keep = false;
			body.push_back({SetModeSql(bind.lake, r.object_id, gone.mode), ""});
			body.push_back({"UPDATE " + RegistryTable(bind.lake, "tables") +
								" SET keep_history = false WHERE object_id = " + std::to_string(r.object_id),
							""});
		}
		work.after.push_back(std::move(gone));
	}
	for (auto &r : remade) {
		r.was_empty = r.IsEmpty();
		r.status = "dropped";
		r.applied_backup_set.clear();
		const bool keep = r.history.keep;
		r.history = TableHistory();
		r.history.keep = keep;
	}
	// The lagging tables last, by the P they move from: a P's recovered state is held only while its tables run (D8).
	std::vector<const TableMove *> ordered;
	for (const auto &m : moves) {
		ordered.push_back(&m);
	}
	std::stable_sort(ordered.begin(), ordered.end(), [](const TableMove *a, const TableMove *b) {
		const auto p_of = [](const TableMove &m) {
			return m.lagging && m.same_chain && m.stays.empty() ? std::make_pair(true, m.own)
																: std::make_pair(false, size_t(0));
		};
		return p_of(*a) < p_of(*b);
	});
	auto warn_of_layout = [&](const std::string &name, const char *what, const std::string &was,
							  const std::string &now) {
		work.warnings.push_back(StringUtil::Format(
			"%s: the lake table of %s was %s by %s, as it was given: version %lld drops a column it names, or makes "
			"it another type; it is %s now",
			APPLY, name, what, was, static_cast<long long>(q.number),
			now.empty() ? "not " + std::string(what) : std::string(what) + " by " + now));
	};
	auto warn_of_lost = [&](const std::string &name, const RegisteredTable &r, const SourceTable &table) {
		if (table.layout_reason.find("the sort given before (") != std::string::npos) {
			warn_of_layout(name, "sorted", r.sorting, table.sorting);
		}
		if (table.layout_reason.find("the partitions given before (") != std::string::npos) {
			warn_of_layout(name, "partitioned", r.partitioning, table.partitioning);
		}
	};
	for (const auto *move : ordered) {
		const auto &m = *move;
		const auto &r = m.registered;
		const auto lake_name = LakeTableName(bind.lake, r.lake_schema, r.lake_table);
		const auto name = QualifiedName(r.schema_name, r.table_name);
		auto gone_history = r.history;
		if (!m.at_q) {
			gone_history.keep = m.keep_history;
			if (gone_history.keep != r.history.keep) {
				body.push_back({"UPDATE " + RegistryTable(bind.lake, "tables") +
									" SET keep_history = " + (m.keep_history ? "true" : "false") +
									" WHERE object_id = " + std::to_string(r.object_id),
								""});
			} else if (r.history.keep && r.history.Exists() && r.status == "live") {
				// Every row it has goes, before the table does.
				HistoryLog log(LakeTableName(bind.lake, r.lake_schema, r.history.lake_table), stamp);
				for (const auto &c : r.columns) {
					for (const auto &h : r.history.columns) {
						if (h.column_id == c.column_id) {
							const auto value = Column("l", c.lake_name);
							log.before.emplace_back(h.lake_name, h.lake_type == c.lake_type
																	 ? value
																	 : "CAST(" + value + " AS " + h.lake_type + ")");
						}
					}
				}
				drops.push_back({log.Removed("delete", "'drop'",
											 lake_name + " AS l" +
												 (r.mode.Archives() ? std::string(" WHERE l.") + DELETED_AT + " IS NULL"
																	: std::string())),
								 ""});
			}
		}
		if (!m.at_q && m.mode.Archives() && !r.IsEmpty()) {
			// Gone at the source: an archive mode keeps its lake table, every row of it deleted by the step.
			auto gone = r;
			gone.history = gone_history;
			if (r.status == "live") {
				body.push_back({SetTableStateSql(bind.lake, r.object_id, "", "inactive"), ""});
				gone.status = "inactive";
				gone.as_read = false;
				gone.applied_backup_set.clear();
				work.tables_changed++;
			}
			if (m.mode_changed) {
				for (auto &s : KeepGoneSql(bind.lake, m, gone)) {
					body.push_back({std::move(s), ""});
				}
				if (!r.mode.Archives() && !(each && gone.history.keep)) {
					work.warnings.push_back(ModeWarning(name, gone.mode, each, gone.history.keep));
				}
			}
			if (r.status == "live") {
				// Whatever their age, as a TRUNCATE's: back under its name, it is compared with no row of them.
				body.push_back({"UPDATE " + lake_name + " SET " + DELETED_AT + " = " + archived_at + " WHERE " +
									DELETED_AT + " IS NULL",
								""});
			}
			work.after.push_back(std::move(gone));
			continue;
		}
		if (!m.at_q) {
			// Dropped at the source, or out of the scope: `mirror` drops it (older snapshots keep it, D5).
			drops.push_back({"DROP TABLE " + lake_name, ""});
			body.push_back({SetTableStateSql(bind.lake, r.object_id, "", "dropped"), ""});
			keep_layout(r);
			names_freed.insert(lower_name(r.lake_schema, r.lake_table));
			if (r.IsEmpty() && r.history.Exists()) {
				// Made with it by schema_only: nothing is logged in it.
				drops.push_back({"DROP TABLE " + LakeTableName(bind.lake, r.lake_schema, r.history.lake_table), ""});
				names_freed.insert(lower_name(r.lake_schema, r.history.lake_table));
				read_names();
				names_taken.erase(lower_name(r.lake_schema, r.history.lake_table));
				for (auto &s : ForgetHistorySql(bind.lake, r.object_id)) {
					body.push_back({std::move(s), ""});
				}
				gone_history = TableHistory();
				gone_history.keep = m.keep_history;
			}
			auto gone = r;
			gone.history = gone_history;
			gone.status = "dropped";
			gone.as_read = false;
			if (r.mode.Archives()) {
				gone.mode = TableMode();
				body.push_back({SetModeSql(bind.lake, r.object_id, gone.mode), ""});
			}
			work.after.push_back(std::move(gone));
			work.tables_changed++;
			continue;
		}
		followed.insert(m.at_q->object_id);
		if (m.holds_q) {
			WarnPassedOver(m.rule, name, m.mode, work.warnings);
			work.resets_loaded = true;
			note_as_read(*m.at_q);
			auto loaded = r;
			loaded.applied_backup_set.clear();
			work.after.push_back(std::move(loaded));
			continue;
		}
		if (!m.stays.empty()) {
			skip(name, m.stays, m.unrecoverable);
			WarnPassedOver(m.rule, name, m.mode, work.warnings);
			if (r.as_read && m.lagging && m.own == step.q) {
				// Loaded ahead of this step as the backup copied it, by a call under 'as_read': Q's copy is what the
				// lake holds.
				work.readings.as_read.emplace_back(QualifiedName(m.at_q->schema_name, m.at_q->table_name), m.stays);
			}
			// It keeps the version it holds: its own, or the step's P (a lost one too: the next step then cannot find
			// it and compares its rows). As the registry has it, whatever took its name at the source.
			RegisteredTable lags;
			for (const auto &was : registered) {
				if (was.object_id == m.registry_id) {
					lags = was;
				}
			}
			if (lags.applied_backup_set.empty() && !lags.IsEmpty()) {
				lags.applied_backup_set = step.p_backup_set;
			}
			auto has_dates = [&](const std::string &name) {
				bool dates = false;
				for (const auto &c : m.registered.columns) {
					dates = dates || (StringUtil::CIEquals(c.duckdb_name, name) && HoldsDates(c.lake_type));
				}
				for (const auto &c : m.at_q->columns) {
					dates = dates || (StringUtil::CIEquals(c.duckdb_name, name) && HoldsDates(c.lake_type));
				}
				return dates;
			};
			if (m.rule.by_pattern && LosesRetainColumn(m.rule, m.registered, m.mode, m.at_q->columns) &&
				(m.at_q->unreadable.empty() || LosesRetainColumn(m.rule, m.registered, m.mode, m.registered.columns))) {
				// The pattern is recorded now, no news to the step that moves the table: the column it judged by goes
				// from its row here, else that step would purge by it.
				lags.mode = m.mode;
				lags.mode.retain_column.clear();
				body.push_back({SetModeSql(bind.lake, m.registry_id, lags.mode), ""});
				work.skipped.back().second += "; it has no date column " + m.rule.entry->column +
											  " for retain: every row deleted is kept with the version that moves it";
			} else if (m.rule.anew && m.rule.entry && m.mode_changed && m.mode.Archives() && r.mode.Archives()) {
				// Its row may hold what a call cut short gave: the rule followed is written now, no news to the step
				// that moves the table. By the columns the lake has; with none of them every row is kept.
				lags.mode = m.mode;
				if (m.mode.mode == "retain") {
					const auto *column = RetainColumnAt(m.rule, &m.registered, m.registered.columns);
					lags.mode.retain_column =
						column && HoldsDates(column->lake_type) ? column->lake_name : std::string();
					if (!m.rule.entry->column.empty() && !has_dates(m.rule.entry->column)) {
						work.skipped.back().second += "; it has no date column " + m.rule.entry->column +
													  " for retain: every row deleted is kept with the version that "
													  "moves it";
					}
				}
				body.push_back({SetModeSql(bind.lake, m.registry_id, lags.mode), ""});
			} else if (m.rule.keeps_less) {
				// A pattern is recorded all the same: other tables, and those made later, go by it.
				if (!m.rule.by_pattern) {
					work.rules_not_applied.insert(m.rule.key);
				}
				work.skipped.back().second += "; the mode '" + m.mode.mode + "' needs a call that gives it" +
											  (m.rule.by_pattern ? " to the table by its name" : "") +
											  " with the version that moves it";
			} else if (m.mode_changed) {
				work.skipped.back().second +=
					"; it takes the mode '" + m.mode.mode + "' with the version that moves it";
			}
			body.push_back(
				{"UPDATE " + RegistryTable(bind.lake, "tables") + " SET applied_backup_set = " +
					 (lags.applied_backup_set.empty() ? std::string("NULL")
													  : SQLString::ToString(lags.applied_backup_set) + "::UUID") +
					 ", reason = " + SQLString::ToString(m.stays) +
					 " WHERE object_id = " + std::to_string(m.registry_id),
				 ""});
			work.after.push_back(std::move(lags));
			continue;
		}
		WarnUnfollowed(m.rule, QualifiedName(m.at_q->schema_name, m.at_q->table_name), m.mode, work.warnings);
		warn_as_read(*m.at_q, work.warnings);
		if (r.as_read && !m.at_q->as_read) {
			work.readings.healed.push_back(QualifiedName(m.at_q->schema_name, m.at_q->table_name));
		}
		auto table = *m.at_q;
		KeepJsonDecisions(r, table);
		table.lake_options = r.lake_options;
		table.history.lake_table = m.history_table;
		warn_of_mode(QualifiedName(m.at_q->schema_name, m.at_q->table_name), table,
					 m.mode.Archives() && m.mode.mode != r.mode.mode, !r.history.keep, work.warnings);
		// D4's kept key: the registry's while the feed names no key change against it (a key added beside it, or one
		// ranked first at Q, changes nothing), its columns named as Q names them (a key column renamed is the same
		// column); with no feed between the two, Q's pick.
		const bool key_changed = HasEvent(m.changed, "table_key_changed");
		if (m.same_chain && !key_changed) {
			std::vector<KeyColumn> kept;
			for (const auto &k : r.key) {
				for (const auto &c : table.columns) {
					if (c.column_id == k.column_id) {
						kept.push_back({k.column_id, c.name, c.duckdb_name, c.lake_name});
					}
				}
			}
			if (kept.size() == r.key.size()) {
				table.key = std::move(kept);
			}
		}
		// The registry's rows of a table made anew under the name go with its old object id.
		if (m.made_anew) {
			for (const auto *t : {"tables", "columns", "history_columns"}) {
				body.push_back({"DELETE FROM " + RegistryTable(bind.lake, t) +
									" WHERE object_id = " + std::to_string(m.registry_id),
								""});
			}
			for (auto it = work.after.begin(); it != work.after.end();) {
				it = it->object_id == table.object_id ? work.after.erase(it) : it + 1;
			}
		}
		if (!StringUtil::CIEquals(m.lake_schema, r.lake_schema)) {
			// Moved to another schema, for which DuckLake has no ALTER: made again from Q, with the layout it was
			// given. Written whole, so its json columns are probed as at a table's making.
			ProbeJsonColumns(session, bind, q.number, table);
			SettleLayout(bind, &r, table);
			ProposePartitions(session, bind, q.number, table);
			warn_of_lost(name, r, table);
			WarnLayoutLeft(bind, r, table, work.warnings);
			table.lake_table = m.lake_table;
			RequireNameFree(state, bind.lake, name, table.schema_name, table.lake_table);
			WarnOfNotStored(name, table, &r, work.warnings);
			drops.push_back({"DROP TABLE " + lake_name, ""});
			names_freed.insert(lower_name(r.lake_schema, r.lake_table));
			for (auto &s : TableLoadStatements(bind, q.number, table, "")) {
				body.push_back({std::move(s), ""});
			}
			work.after.push_back(RegisteredFrom(table));
			work.tables_changed++;
			continue;
		}
		if (r.IsEmpty()) {
			ProbeJsonColumns(session, bind, q.number, table);
		} else if (ShapeChanged(r, table)) {
			// A json column that would turn a VARIANT (added, or json_type given since) is probed first: one whose
			// documents hold too many keys is text. The next step of a plan starts from what was decided.
			ProbeJsonColumns(session, bind, q.number, table, &r);
		}
		const auto name_after = LakeTableName(bind.lake, r.lake_schema, m.lake_table);
		AssignLakeNames(session, lake_name, r, table);
		SettleRetain(m.rule, &r, table, work.warnings);
		WarnOfNotStored(name, table, &r, work.warnings);
		if (m.mode_changed) {
			WarnOfNanoseconds(name, table, work.warnings);
		}
		const auto evolution = EvolveTable(name_after, r, table);
		table.judged_column = evolution.judged_column;
		table.judged_type = evolution.judged_type;
		bool reset_sorting = false;
		bool reset_partitioning = false;
		EvolveLayout(session, bind, q.number, r, evolution, table, reset_sorting, reset_partitioning);
		if (reset_sorting && LayoutGiven(r.layout_reason, true)) {
			warn_of_layout(name, "sorted", r.sorting, table.sorting);
		}
		if (reset_partitioning && LayoutGiven(r.layout_reason, false)) {
			warn_of_layout(name, "partitioned", r.partitioning, table.partitioning);
		}
		WarnLayoutLeft(bind, r, table, work.warnings);
		auto next = RegisteredFrom(table);
		next.lake_schema = r.lake_schema;
		next.lake_table = m.lake_table;
		const bool renamed = m.lake_table != r.lake_table;
		if (renamed) {
			RequireNameFree(state, bind.lake, name, r.lake_schema, m.lake_table);
		}
		if (r.history.Exists() && m.history_table != r.history.lake_table) {
			const auto temporary = "__mssql_apply_rename_history_" + std::to_string(m.registry_id);
			to_temporary.push_back({"ALTER TABLE " + LakeTableName(bind.lake, r.lake_schema, r.history.lake_table) +
										" RENAME TO " + SQLIdentifier::ToString(temporary),
									""});
			renames.push_back({"ALTER TABLE " + LakeTableName(bind.lake, r.lake_schema, temporary) + " RENAME TO " +
								   SQLIdentifier::ToString(m.history_table),
							   ""});
		}
		if (renamed) {
			// Renamed at the source: the lake table follows (D5), through a temporary name (a swap in one step).
			const auto temporary = "__mssql_apply_rename_" + std::to_string(m.registry_id);
			to_temporary.push_back(
				{"ALTER TABLE " + lake_name + " RENAME TO " + SQLIdentifier::ToString(temporary), ""});
			renames.push_back({"ALTER TABLE " + LakeTableName(bind.lake, r.lake_schema, temporary) + " RENAME TO " +
								   SQLIdentifier::ToString(m.lake_table),
							   ""});
			names_freed.insert(lower_name(r.lake_schema, r.lake_table));
		}
		std::vector<PlannedStatement> sql;
		for (auto &s : EvolutionSql(name_after, evolution, table, reset_sorting, reset_partitioning)) {
			sql.push_back({std::move(s), ""});
		}
		const auto history_name_after = LakeTableName(bind.lake, r.lake_schema, m.history_table);
		HistoryLog history_log(history_name_after, stamp);
		// A comparison finds the source's changes of the step and what the copy has otherwise, not told apart.
		// Loaded in doubt before a key was read once there, the lake may hold two rows of one, as the history does.
		history_log.second_rows = r.as_read;
		history_log.compared = m.at_q->as_read ? "'as_read'" : r.as_read ? "'as_read_healed'" : "'reload'";
		if (m.keep_history) {
			live_history(table.history, r.history.keep);
			if (m.lagging && m.own < step.q && r.history.keep) {
				work.warnings.push_back(StringUtil::Format(
					"%s: table %s was held at an earlier version than the lake's: its history has the changes since as "
					"one step's, a row made and deleted between in neither (spec 089 D8, D10)",
					APPLY, QualifiedName(table.schema_name, table.table_name)));
			}
			for (auto &s : EvolveHistorySql(history_name_after, r, &evolution, table, &history_log)) {
				sql.push_back({std::move(s), ""});
			}
		}
		next.history = table.history;
		// Made by schema_only: loaded as a table the lake lacks is, unless another writer put rows into it.
		if (r.IsEmpty() && (r.planned || !HoldsRows(session, bind.lake, r))) {
			sql.push_back({LoadSql(name_after, bind.source, q.number, table), ""});
			for (const auto &s : evolution.after) {
				sql.push_back({s, ""});
			}
			const bool in_step = bind.atomic_load || renamed || m.made_anew || m.history_table != r.history.lake_table;
			for (auto &s :
				 RegisterTableSql(bind.lake, table, in_step ? "" : q.backup_set, next.lake_schema, next.lake_table)) {
				sql.push_back({std::move(s), ""});
			}
			if (in_step) {
				for (auto &s : sql) {
					body.push_back(std::move(s));
				}
				work.tables_changed++;
				work.filled_in_step.push_back(LakeTableName(bind.lake, r.lake_schema, r.lake_table));
			} else {
				std::vector<std::string> load;
				for (auto &s : sql) {
					load.push_back(std::move(s.sql));
				}
				work.loads.push_back(
					{name, std::move(load), {}, LakeTableName(bind.lake, r.lake_schema, r.lake_table)});
				work.loads_into_empty = true;
				work.resets_loaded = true;
			}
			next.planned = true;
			work.after.push_back(std::move(next));
			continue;
		}
		const auto *log = m.keep_history ? &history_log : nullptr;
		const bool compared =
			!m.same_chain || key_changed || HasEvent(m.changed, "table_reload") || r.key.empty() != table.key.empty();
		if (compared) {
			// D7: no change set tells Q's rows from the lake's. By the key the lake's rows were matched by when it is
			// Q's too, on columns that kept their values.
			bool kept_key = !table.key.empty() && SameKey(r.key, table.key);
			for (const auto &k : table.key) {
				kept_key = kept_key && !evolution.filled.count(k.column_id);
			}
			for (auto &s : CompareSql(bind.lake, bind.source, q.number, table, next, evolution, kept_key, log)) {
				sql.push_back({std::move(s), ""});
			}
		} else {
			if (m.changed && m.changed->row_changes) {
				for (auto &s :
					 RowChangesSql(bind.lake, bind.source, state.versions[m.own].number, q.number, table, next, log)) {
					// The counts once the change set is read (its CREATE TEMP TABLE, RowChangesSql's first statement).
					const bool reads = StringUtil::StartsWith(s, "CREATE OR REPLACE TEMP TABLE");
					sql.push_back({std::move(s), reads ? RowCountsSql(table, next) : std::string()});
				}
			}
			for (auto &s : FillSql(bind.lake, bind.source, q.number, table, next, evolution)) {
				sql.push_back({std::move(s), ""});
			}
		}
		for (const auto &s : evolution.after) {
			sql.push_back({s, ""});
		}
		if (!sql.empty() || renamed) {
			work.tables_changed++;
		}
		const bool evolved = !evolution.ddl.empty() || !evolution.last.empty() || !evolution.after.empty();
		next.planned = r.planned || evolved || renamed;
		for (auto &s : sql) {
			body.push_back(std::move(s));
		}
		// The registry's rows again when what it records changed: names, the key, a column's description (a widened
		// varchar, its nullability or collation: D5, review of #851).
		if (renamed || evolved || key_changed || !(r.mode == table.mode) || r.kept.size() != table.kept.size() ||
			!m.same_chain || r.schema_name != table.schema_name || r.table_name != table.table_name ||
			r.described != next.described || !(r.history == table.history) || JsonNotesDiffer(r, table) ||
			r.key.size() != table.key.size() || [&] {
				for (size_t i = 0; i < r.key.size(); i++) {
					if (r.key[i].duckdb_name != table.key[i].duckdb_name) {
						return true;
					}
				}
				return false;
			}()) {
			for (auto &s : RegisterTableSql(bind.lake, table, "", next.lake_schema, next.lake_table)) {
				body.push_back({std::move(s), ""});
			}
		} else if (m.lagging) {
			body.push_back(
				{"UPDATE " + RegistryTable(bind.lake, "tables") +
					 " SET applied_backup_set = NULL, reason = NULL WHERE object_id = " + std::to_string(r.object_id),
				 ""});
		}
		work.after.push_back(std::move(next));
	}
	// The lake names the step leaves taken: a table that lags keeps its lake table whatever the source calls it now.
	std::map<LakeName, std::string> taken;
	std::set<LakeName> held_for_good;
	for (const auto &r : work.after) {
		if (r.InLake()) {
			const auto name = lower_name(r.lake_schema, r.lake_table);
			taken[name] = QualifiedName(r.schema_name, r.table_name);
			if (HoldsLakeName(r)) {
				held_for_good.insert(name);
			}
		}
		if (r.history.Exists()) {
			const auto name = lower_name(r.lake_schema, r.history.lake_table);
			taken[name] = "the history of " + QualifiedName(r.schema_name, r.table_name);
			held_for_good.insert(name);
		}
	}
	// The tables the lake lacks: loaded (D11). One the registry records as dropped is loaded again when the source has
	// it (a restore that brings it back, a rename out of the scope and in again: review of #851).
	std::vector<PlannedStatement> made;
	for (auto &t : source_tables) {
		if (followed.count(t.object_id)) {
			continue;
		}
		const auto name = QualifiedName(t.schema_name, t.table_name);
		// Its mode: what its name is given, or was; a table loaded ahead of the step and made again keeps its own.
		const RegisteredTable *was = nullptr;
		for (const auto *rows : {&work.after, &remade}) {
			for (const auto &a : *rows) {
				was = a.object_id == t.object_id ? &a : was;
			}
		}
		// One the registry has as dropped before the step is a new table.
		const RegisteredTable *before = nullptr;
		for (const auto &r : registered) {
			before = was && r.InLake() && r.object_id == t.object_id ? &r : before;
		}
		// Loaded ahead, it is here to be made again: no row of it is kept. Nor is one of a table `remade`.
		const auto loaded = before ? version_of.find(before->applied_backup_set) : version_of.end();
		bool anew = loaded != version_of.end() && loaded->second >= step.q;
		for (const auto &r : remade) {
			if (was && r.object_id == t.object_id) {
				before = &r;
				anew = true;
			}
		}
		const auto rule = RuleOf(bind, state, name, before, t.columns, anew);
		SetMode(t, ModeAfter(rule, name, was ? was->mode : TableMode()), archived_at);
		SetHistory(t, KeepsHistory(state, name, before, nullptr), TableHistory());
		SettleLayout(bind, nullptr, t);
		if (t.unrecoverable || !t.unreadable.empty()) {
			skip(name, t.unreadable.empty() ? t.reason : t.unreadable, t.unreadable.empty());
			continue;
		}
		auto holder = taken.find(lower_name(t.schema_name, t.table_name));
		if (holder != taken.end() && held_for_good.count(holder->first)) {
			t.lake_table = free_name(t.schema_name, t.table_name);
		} else if (holder != taken.end()) {
			// The lake table of that name is another source table's, which lags (D8): this one loads once it moves.
			work.skipped.emplace_back(name, "its lake name is held by the lake table of " + holder->second +
												", which the registry follows (it lags, or the source tells the two "
												"names apart by case): loaded once the name is free");
			continue;
		}
		if (rule.keeps_less) {
			work.rules_not_loaded.insert(rule.key);
		}
		std::vector<std::string> warnings;
		WarnUnfollowed(rule, name, t.mode, warnings);
		warn_as_read(t, warnings);
		SettleRetain(rule, was, t, warnings);
		WarnOfNotStored(name, t, was, warnings);
		if (t.mode.Archives()) {
			WarnOfNanoseconds(name, t, warnings);
		}
		warn_of_mode(name, t, t.mode.Archives(), t.history.keep, warnings);
		// A table dropped before, of this object or under this name, whose history goes on: the rows loaded are
		// inserts.
		RegisteredTable last;
		for (const auto &a : work.after) {
			if (!a.InLake() && a.history.Exists() && StringUtil::CIEquals(a.lake_schema, t.schema_name) &&
				(a.object_id == t.object_id ||
				 (t.history.keep && last.object_id != t.object_id &&
				  lower_name(a.schema_name, a.table_name) == lower_name(t.schema_name, t.table_name)))) {
				last = a;
			}
		}
		// A dropped row of the same object gives way to the table loaded again, which keeps the layout a call gave it.
		if (was) {
			SettleLayout(bind, was, t);
			KeepJsonDecisions(*was, t);
			warn_of_lost(name, *was, t);
			WarnLayoutLeft(bind, *was, t, warnings);
			t.lake_options = was->lake_options;
		}
		for (auto it = work.after.begin(); it != work.after.end(); ++it) {
			if (it->object_id == t.object_id) {
				work.after.erase(it);
				break;
			}
		}
		ProbeJsonColumns(session, bind, q.number, t);
		ProposePartitions(session, bind, q.number, t);
		std::vector<std::string> history_sql;
		const auto lake_table = t.lake_table.empty() ? t.table_name : t.lake_table;
		RequireNameFree(state, bind.lake, name, t.schema_name, lake_table);
		if (t.history.keep) {
			if (last.history.Exists() && last.object_id != t.object_id) {
				for (auto &s : ForgetHistorySql(bind.lake, last.object_id)) {
					history_sql.push_back(std::move(s));
				}
				for (auto &a : work.after) {
					if (a.object_id == last.object_id) {
						a.history = TableHistory();
						a.history.keep = last.history.keep;
					}
				}
				last = CarriedOn(last, t);
			}
			t.history.lake_table =
				last.history.Exists() ? last.history.lake_table : history_name(t.schema_name, lake_table);
			t.history.since = last.history.since;
			live_history(t.history, last.history.keep);
			const auto history_table = LakeTableName(bind.lake, t.schema_name, t.history.lake_table);
			if (!last.history.Exists()) {
				history_sql.insert(history_sql.end(), forget.begin(), forget.end());
			}
			for (auto &s : EvolveHistorySql(history_table, last, nullptr, t, nullptr)) {
				history_sql.push_back(std::move(s));
			}
			if (last.history.Exists()) {
				std::string loaded;
				for (const auto &column : t.columns) {
					loaded += (loaded.empty() ? "" : ", ") + Column("l", column.lake_name);
				}
				history_sql.push_back(HistoryLog(history_table, stamp)
										  .Added("insert", t.as_read ? "'as_read'" : "NULL", t, loaded,
												 LakeTableName(bind.lake, t.schema_name, lake_table) + " AS l"));
			}
		}
		if (!t.history.keep && last.history.Exists()) {
			t.history = last.history;  // its own, not kept any more: the registry still names it
			t.history.keep = false;
		}
		auto c = head_changes.find(t.object_id);
		const bool created_in_step = c != head_changes.end() && HasEvent(&c->second, "table_created");
		// A name another table gives up in this step is free only once the step's statements ran.
		bool name_freed = names_freed.count(lower_name(t.schema_name, t.table_name)) > 0 || last.history.Exists() ||
						  names_freed.count(lower_name(t.schema_name, t.history.lake_table)) > 0;
		for (const auto &r : given_up) {
			name_freed = name_freed || r.object_id == t.object_id;	// its registry rows go in the step
		}
		if (bind.atomic_load || created_in_step || name_freed) {
			for (auto &s : TableLoadStatements(bind, q.number, t, "", history_sql)) {
				made.push_back({std::move(s), ""});
			}
			work.warnings.insert(work.warnings.end(), warnings.begin(), warnings.end());
			work.tables_changed++;
		} else {
			work.loads.push_back(
				{name, TableLoadStatements(bind, q.number, t, q.backup_set, history_sql), std::move(warnings), ""});
			work.resets_loaded = true;
		}
		work.after.push_back(RegisteredFrom(t));
		taken[lower_name(t.schema_name, lake_table)] = name;
	}
	for (auto *phase : {&drops, &to_temporary, &renames, &body, &made}) {
		for (auto &s : *phase) {
			work.statements.push_back(std::move(s));
		}
	}
	work.views = ReadSourceViews(session, bind.source, q.number, scope);
	for (auto &s : ViewsSql(bind.lake, views, work.views)) {
		work.statements.push_back({std::move(s), ""});
	}
	return work;
}

//! The rules a commit leaves in the registry: the step's, but `left_out` as they were.
std::map<std::string, ModeRequest> RulesRecorded(const std::map<std::string, ModeRequest> &recorded,
												 const std::map<std::string, ModeRequest> &rules,
												 const std::set<std::string> &left_out) {
	auto after = rules;
	for (const auto &name : left_out) {
		auto was = recorded.find(name);
		after.erase(name);
		if (was != recorded.end()) {
			after.insert(*was);
		}
	}
	return after;
}

//! keep_history's names a commit leaves in the registry: the call's, and those of `left_on` recorded before, a table a
//! pattern no longer given had listed under its own name.
std::set<std::string> HistoriesRecorded(const std::set<std::string> &recorded, const std::set<std::string> &names,
										const std::set<std::string> &left_on) {
	auto after = names;
	for (const auto &name : left_on) {
		if (IsListed(recorded, name)) {
			after.insert(name);
		}
	}
	return after;
}

//! Those of `names`, keep_history's a commit leaves, that the call does not list as they are: left on for a table that
//! lags (`newly`, or recorded so before), until a step turns its history off or a call lists the name.
std::set<std::string> LeftOnRecorded(const ApplyBindData &bind, const RegistryState &registry,
									 const std::set<std::string> &names, const std::set<std::string> &newly) {
	std::set<std::string> left_on;
	for (const auto &name : names) {
		if (!bind.histories.count(name) && (newly.count(name) || registry.histories_left_on.count(name))) {
			left_on.insert(name);
		}
	}
	return left_on;
}

//! A table's load, committed on its own before its step (D11's per_table): the registry made first when the lake has
//! none (its head row naming no version yet), Q's `imports` row as `loading`, the head's count moved (D13: two
//! appliers loading at once conflict), a commit message naming the table.
std::vector<std::string> LoadCommitStatements(const ApplyBindData &bind, const ApplyState &state,
											  const RegistryState &registry, const PlannedStep &step,
											  const TableScope &scope, const StepWork &work, const TableLoad &load) {
	std::vector<std::string> statements;
	const auto &q = state.versions[step.q];
	if (!registry.complete) {
		statements = RegistryDdl(bind.lake);
		statements.push_back(ConfigStartSql(bind.lake, q, scope, JsonTypeOf(bind, registry)));
	}
	for (const auto &s : load.sql) {
		statements.push_back(s);
	}
	for (auto &s :
		 ModeRulesSql(bind.lake, registry.rules, RulesRecorded(registry.rules, state.rules, work.rules_not_loaded))) {
		statements.push_back(std::move(s));
	}
	// A name taken off the list goes with the step.
	const auto histories = HistoriesRecorded(registry.histories, state.histories, registry.histories);
	for (auto &s : HistoryNamesSql(bind.lake, registry, histories, LeftOnRecorded(bind, registry, histories, {}))) {
		statements.push_back(std::move(s));
	}
	statements.push_back(DropLoadingSql(bind.lake, q.backup_set));
	statements.push_back(
		InsertImportsSql(bind.lake, {&state.version_rows[step.q]}, "loading", step.p_backup_set, "", {}, -1, {}));
	statements.push_back(HeadSql(bind.lake, "", !registry.head_row));
	const auto message = StringUtil::Format("table %s loaded for %s version %lld, backup set %s", load.table, q.kind,
											static_cast<long long>(q.number), q.backup_set);
	statements.push_back("CALL ducklake_set_commit_message(" + bind.lake.Literal() + ", " +
						 SQLString::ToString(APPLY_AUTHOR) + ", " + SQLString::ToString(message) + ", extra_info => " +
						 SQLString::ToString(bind.lake.ExtraInfoStart() + "\"loading\":" + JsonString(q.backup_set) +
											 ",\"table\":" + JsonString(load.table) + "}") +
						 ")");
	return statements;
}

//! The json columns' lake type a call gives, recorded where the registry has another.
std::vector<std::string> JsonTypeSql(const ApplyBindData &bind, const RegistryState &registry) {
	const auto type = JsonTypeOf(bind, registry);
	if (!registry.complete || registry.json_type == type) {
		return {};
	}
	const auto value = SQLString::ToString(type);
	return {registry.json_type.empty() ? "INSERT INTO " + RegistryTable(bind.lake, "config") +
											 " (key, value, commits) VALUES ('json_type', " + value + ", NULL)"
									   : "UPDATE " + RegistryTable(bind.lake, "config") + " SET value = " + value +
											 " WHERE key = 'json_type'"};
}

//! A step's statements, in order: the registry when it is not there yet, the tables' (PR 2b), the versions it passes
//! over and the one it applies, the head row, the commit's message.
std::vector<PlannedStatement> StepStatements(const ApplyBindData &bind, const ApplyState &state,
											 const RegistryState &registry, const PlannedStep &step,
											 const TableScope &scope, const StepWork &work,
											 const std::vector<int64_t> &foreign_snapshots, int64_t checked_through) {
	std::vector<PlannedStatement> statements;
	const auto &q = state.versions[step.q];
	if (!registry.complete) {
		for (auto &s : RegistryDdl(bind.lake)) {
			statements.push_back({std::move(s), ""});
		}
		statements.push_back({ConfigStartSql(bind.lake, q, scope, JsonTypeOf(bind, registry)), ""});
	}
	for (const auto &s : work.statements) {
		statements.push_back(s);
	}
	if (work.resets_loaded) {
		statements.push_back({"UPDATE " + RegistryTable(bind.lake, "tables") +
								  " SET applied_backup_set = NULL WHERE applied_backup_set = " +
								  SQLString::ToString(q.backup_set) + "::UUID",
							  ""});
	}
	// The json columns' lake type the step applied, recorded for the calls after it (a change of it made the tables
	// with json columns again: their lake columns' types differ, ShapeChanged).
	for (auto &s : JsonTypeSql(bind, registry)) {
		statements.push_back({std::move(s), ""});
	}

	for (auto &s :
		 ModeRulesSql(bind.lake, registry.rules, RulesRecorded(registry.rules, state.rules, work.rules_not_applied))) {
		statements.push_back({std::move(s), ""});
	}
	const auto histories = HistoriesRecorded(registry.histories, state.histories, work.histories_not_applied);
	for (auto &s : HistoryNamesSql(bind.lake, registry, histories,
								   LeftOnRecorded(bind, registry, histories, work.histories_not_applied))) {
		statements.push_back({std::move(s), ""});
	}
	if (registry.complete) {
		// Q's loads are in; a version passed over keeps no `loading` row either (its loads went with a cut-short step).
		statements.push_back({DropLoadingSql(bind.lake, q.backup_set), ""});
		for (const auto i : step.skipped) {
			statements.push_back({DropLoadingSql(bind.lake, state.versions[i].backup_set), ""});
		}
	}
	if (!step.skipped.empty()) {
		std::vector<const std::vector<Value> *> rows;
		for (const auto i : step.skipped) {
			rows.push_back(&state.version_rows[i]);
		}
		statements.push_back({InsertImportsSql(bind.lake, rows, "skipped", "", "", {}, -1, {}), ""});
	}
	statements.push_back(
		{InsertImportsSql(bind.lake, {&state.version_rows[step.q]}, "snapshot", step.p_backup_set,
						  StepTransitionName(step.transition), foreign_snapshots, checked_through, work.readings),
		 ""});
	statements.push_back({HeadSql(bind.lake, q.backup_set, !registry.head_row), ""});
	statements.push_back({CommitMessageSql(bind.lake, q, state.version_rows[step.q], step, work.readings), ""});
	return statements;
}

//! The scope a call works in: the registry's, fixed at its first step; a call that gives another is refused.
TableScope ScopeOf(const ApplyBindData &bind, const RegistryState &registry) {
	if (!registry.scope_set) {
		return bind.scope;
	}
	if (bind.scope_given && !(bind.scope == registry.scope)) {
		throw InvalidInputException("%s: the lake's registry follows %s, fixed at its first step; this call gives %s",
									bind.function, registry.scope.Describe(), bind.scope.Describe());
	}
	return registry.scope;
}

//! Nothing to apply, yet the call gives the lake another json_type: refused, not passed over -- a step makes the tables
//! again under it, and the lake holds the newest version (review of #851).
void RequireJsonTypeApplied(const ApplyBindData &bind, const RegistryState &registry) {
	if (bind.json_type_given && !registry.json_type.empty() && registry.json_type != bind.json_type) {
		throw InvalidInputException(
			"%s: json_type := '%s' takes effect at a version applied, and the lake holds the newest (its json columns "
			"are %s): apply it with the next version",
			APPLY, bind.json_type, StringUtil::Upper(registry.json_type));
	}
}

//! `schema_only := true`: the tables of the scope the lake lacks, as the next step would make them -- the version it
//! applies, else the head's --, without their rows, and their registry rows, `empty`. The statements of one commit;
//! none when the lake has them all. Tables it has stay as they are: a step changes them before it loads them.
struct SchemaWork {
	const SourceVersion *q = nullptr;
	std::vector<std::string> statements;
	std::vector<std::pair<std::string, std::string>> skipped;
	std::vector<std::string> warnings;
	int64_t tables = 0;
};

SchemaWork PlanSchema(ApplySession &session, const ApplyBindData &bind, ApplyState &state) {
	SchemaWork work;
	const auto &registry = state.registry;
	const auto scope = ScopeOf(bind, registry);
	const auto steps = Plan(state, bind.options);
	RequireSourceOfRegistry(bind, registry, state);
	if (steps.empty()) {
		RequireJsonTypeApplied(bind, registry);
	}
	for (const auto &v : state.versions) {
		if (steps.empty() ? v.backup_set == registry.head.backup_set : &v == &state.versions[steps.front().q]) {
			work.q = &v;
		}
	}
	if (!work.q) {
		return work;
	}
	const auto &q = *work.q;
	RequireSameSource(bind, registry, q);
	const auto registered =
		registry.complete ? ReadRegisteredTables(session, bind.lake) : std::vector<RegisteredTable>();
	RequireModeTables(session, bind, state, steps, scope, registered, work.q);
	RequireModesApplied(session, bind, state);
	state.rules = RulesOf(bind, registry);
	state.histories = HistoriesOf(bind, registry);
	state.histories_off = bind.histories_given && bind.histories.empty();
	state.foreign_names = ForeignNames(session, bind.lake, registered);
	const auto json_type = JsonTypeOf(bind, registry);
	auto tables = ReadSourceTables(session, bind.source, q.number, scope, json_type == "variant", false, false);
	// An empty table the call gives another mode, history or layout is made again: it has no row to lose.
	std::map<int32_t, const RegisteredTable *> remade;
	std::vector<std::string> made;
	auto kept_on = registry.histories;
	for (const auto &key : registry.histories) {
		if (bind.histories_given && IsNamePattern(key)) {
			kept_on.erase(key);	 // the call's list alone says which patterns stay
		}
	}
	for (const auto &name : registry.histories) {
		if (bind.histories_given && IsListed(bind.histories, name)) {
			kept_on.erase(name);  // the call's list covers it, by a pattern too: recorded as the call gives it
		}
	}
	for (const auto &t : tables) {
		for (const auto &r : registered) {
			if (r.object_id != t.object_id || !r.IsEmpty() || !t.unreadable.empty() || t.unrecoverable) {
				continue;
			}
			const auto name = QualifiedName(t.schema_name, t.table_name);
			const auto rule = RuleOf(bind, state, name, &r, t.columns);
			const bool laid_out = CallSetsLayout(bind, r, name, true) || CallSetsLayout(bind, r, name, false);
			auto as_is = t;
			as_is.mode = r.mode;  // a layout may name _mssql_deleted_at
			KeepJsonDecisions(r, as_is);
			if (!ModeChanges(rule, r, ModeAfter(rule, name, r.mode), t.columns) &&
				KeepsHistory(state, name, &r, nullptr) == r.history.keep &&
				(!laid_out ||
				 (!ShapeChanged(r, as_is) && r.schema_name == t.schema_name && r.table_name == t.table_name))) {
				if (laid_out) {
					// A layout alone is set in place: the table keeps its id, its comment and its options.
					bool sorting = false, partitioning = false;
					EvolveLayout(session, bind, q.number, r, TableEvolution(), as_is, sorting, partitioning);
					for (auto &s : EvolutionSql(LakeTableName(bind.lake, r.lake_schema, r.lake_table), TableEvolution(),
												as_is, sorting, partitioning)) {
						made.push_back(std::move(s));
					}
					made.push_back(
						LayoutSql(bind.lake, r.object_id, as_is.sorting, as_is.partitioning, as_is.layout_reason));
					work.tables++;
				} else {
					SettleLayout(bind, &r, as_is);
				}
				WarnLayoutLeft(bind, r, as_is, work.warnings);
				continue;
			}
			if (HoldsRows(session, bind.lake, r)) {
				throw InvalidInputException(
					"%s: the mode, history or layout given to %s would make its empty lake table again, and another "
					"writer put rows into it: delete them first",
					APPLY, name);
			}
			remade[r.object_id] = &r;
			made.push_back("DROP TABLE " + LakeTableName(bind.lake, r.lake_schema, r.lake_table));
			if (r.history.Exists()) {
				made.push_back("DROP TABLE " + LakeTableName(bind.lake, r.lake_schema, r.history.lake_table));
			}
			for (const auto *rows : {"tables", "columns", "history_columns"}) {
				made.push_back("DELETE FROM " + RegistryTable(bind.lake, rows) +
							   " WHERE object_id = " + std::to_string(r.object_id));
			}
			kept_on.erase(StringUtil::Lower(name));
			kept_on.erase(StringUtil::Lower(QualifiedName(r.schema_name, r.table_name)));
		}
	}
	std::set<int32_t> followed;
	std::set<LakeName> taken = state.foreign_names;
	auto lower_name = [](const std::string &schema, const std::string &table) {
		return LakeName(StringUtil::Lower(schema), StringUtil::Lower(table));
	};
	std::set<LakeName> followed_names;
	for (const auto &r : registered) {
		if (remade.count(r.object_id)) {
			continue;
		}
		if (r.InLake()) {
			followed.insert(r.object_id);
			followed_names.insert(lower_name(r.lake_schema, r.lake_table));
		}
		if (r.history.Exists()) {
			followed_names.insert(lower_name(r.lake_schema, r.history.lake_table));
		}
	}
	taken.insert(followed_names.begin(), followed_names.end());
	for (const auto &t : tables) {
		taken.insert(lower_name(t.schema_name, t.table_name));
	}
	for (const auto &t : tables) {
		// The tables it leaves alone too: the call's patterns are recorded, news to no later step.
		const RegisteredTable *row = nullptr;
		for (const auto &r : registered) {
			row = r.InLake() && r.object_id == t.object_id ? &r : row;
		}
		const auto name = QualifiedName(t.schema_name, t.table_name);
		const auto rule = RuleOf(bind, state, name, row, t.columns);
		if (rule.passed) {
			WarnPassedOver(rule, name, ModeAfter(rule, name, row ? row->mode : TableMode()), work.warnings);
		}
	}
	for (auto &t : tables) {
		if (followed.count(t.object_id)) {
			continue;
		}
		const auto name = QualifiedName(t.schema_name, t.table_name);
		const auto again = remade.find(t.object_id);
		const auto *was = again == remade.end() ? nullptr : again->second;
		const auto rule = RuleOf(bind, state, name, was, t.columns);
		SetMode(t, ModeAfter(rule, name, was ? was->mode : TableMode()), "");
		SetHistory(t, KeepsHistory(state, name, was, nullptr), TableHistory());
		if (!t.unreadable.empty() || t.unrecoverable) {
			work.skipped.emplace_back(name, t.unreadable.empty() ? t.reason : t.unreadable);
			continue;
		}
		if (followed_names.count(lower_name(t.schema_name, t.table_name))) {
			work.skipped.emplace_back(name,
									  "its lake name is held by a lake table the registry follows: made by the "
									  "step that frees the name");
			continue;
		}
		RequireNameFree(state, bind.lake, name, t.schema_name, t.table_name);
		SettleLayout(bind, was, t);
		if (was) {
			WarnLayoutLeft(bind, *was, t, work.warnings);
			t.lake_options = was->lake_options;
		}
		SettleRetain(rule, was, t, work.warnings);
		WarnOfNotStored(name, t, was, work.warnings);
		if (t.mode.Archives()) {
			WarnOfNanoseconds(name, t, work.warnings);
		}
		const bool each = bind.options.cadence == StepCadence::EACH;
		if (t.mode.Archives() && !(each && t.history.keep)) {
			work.warnings.push_back(ModeWarning(name, t.mode, each, t.history.keep));
		}
		ProbeJsonColumns(session, bind, q.number, t);
		ProposePartitions(session, bind, q.number, t);
		followed_names.insert(lower_name(t.schema_name, t.table_name));
		for (auto &s : CreateSql(bind.lake, t)) {
			made.push_back(std::move(s));
		}
		if (t.history.keep) {
			auto history = HistoryNameOf(t.table_name);
			for (int i = 2; !taken.insert(lower_name(t.schema_name, history)).second; i++) {
				history = HistoryNameOf(t.table_name) + "__v" + std::to_string(i);
			}
			t.history.lake_table = history;
			for (auto &s : EvolveHistorySql(LakeTableName(bind.lake, t.schema_name, history), RegisteredTable(),
											nullptr, t, nullptr)) {
				made.push_back(std::move(s));
			}
		}
		for (auto &s : RegisterTableSql(bind.lake, t, "", t.schema_name, t.table_name)) {
			made.push_back(std::move(s));
		}
		made.push_back(SetTableStateSql(bind.lake, t.object_id, "", "empty"));
		work.tables++;
	}
	// What the call gives is kept for the calls after it, though it made no table.
	const auto histories = HistoriesRecorded(registry.histories, state.histories, kept_on);
	auto recorded = ModeRulesSql(bind.lake, registry.rules, state.rules);
	for (auto &s : HistoryNamesSql(bind.lake, registry, histories, LeftOnRecorded(bind, registry, histories, {}))) {
		recorded.push_back(std::move(s));
	}
	for (auto &s : JsonTypeSql(bind, registry)) {
		recorded.push_back(std::move(s));
	}
	if (made.empty() && (recorded.empty() || !registry.complete)) {
		return work;
	}
	if (!registry.complete) {
		work.statements = RegistryDdl(bind.lake);
		work.statements.push_back(ConfigStartSql(bind.lake, q, scope, json_type));
	}
	for (auto &s : made) {
		work.statements.push_back(std::move(s));
	}
	for (auto &s : recorded) {
		work.statements.push_back(std::move(s));
	}
	work.statements.push_back(HeadSql(bind.lake, "", !registry.head_row));
	work.statements.push_back(
		"CALL ducklake_set_commit_message(" + bind.lake.Literal() + ", " + SQLString::ToString(APPLY_AUTHOR) + ", " +
		SQLString::ToString(StringUtil::Format("%lld tables made empty as of %s version %lld, backup set %s",
											   static_cast<long long>(work.tables), q.kind,
											   static_cast<long long>(q.number), q.backup_set)) +
		", extra_info => " +
		SQLString::ToString(bind.lake.ExtraInfoStart() + "\"schema_only\":" + JsonString(q.backup_set) + "}") + ")");
	return work;
}

const SourceVersion *VersionOf(const ApplyState &state, const std::string &backup_set) {
	for (const auto &v : state.versions) {
		if (v.backup_set == backup_set) {
			return &v;
		}
	}
	return nullptr;
}

//! `repair := [...]`: tables another writer changed, put back to the version each holds (D13).
struct TableRepair {
	int32_t object_id = 0;
	std::string name;
	//! Quoted, and the filter of its live rows.
	std::string lake_name;
	std::string live;
	//! Made and loaded anew: it was gone, or its columns were not the applier's.
	bool gone = false;
	bool made_anew = false;
	std::vector<std::string> statements;
	//! Another writer wrote it since the last check, whatever its rows are now.
	bool written = false;
	int64_t added = 0;
	int64_t updated = 0;
	int64_t deleted = 0;

	bool Changed() const {
		return made_anew || added || updated || deleted;
	}
};

struct RepairWork {
	std::vector<TableRepair> tables;
	std::vector<std::pair<std::string, std::string>> skipped;
	std::vector<std::string> warnings;
	//! Other writers' snapshots of what is not repaired, accepted (foreign_writes := 'ignore').
	std::set<int64_t> accepted;
	int64_t through = -1;
};

//! `t`, the source's table at the version the lake table holds, with the names, types and key the registry records of
//! the lake's: compared as it is there. Why it cannot be, else empty: the reader gives other columns, or other types,
//! than it was loaded with.
std::string AsHeld(const RegisteredTable &r, SourceTable &t) {
	const std::string other_columns = "the source has other columns at the version it holds than the registry records";
	if (t.columns.size() != r.columns.size()) {
		return other_columns;
	}
	for (auto &c : t.columns) {
		const RegisteredColumn *was = nullptr;
		for (const auto &held : r.columns) {
			was = held.column_id == c.column_id ? &held : was;
		}
		if (!was) {
			return other_columns;
		}
		if (c.sql_type == "json") {
			c.lake_type = was->lake_type;  // the json_type of its load, or its probe's text
			c.note = was->note;
		}
		if (was->lake_type != c.lake_type) {
			return "the source gives its columns other types than it was loaded with: attach it with the options "
				   "(datetime2_7_as, geometry_as) of then";
		}
		c.lake_name = was->lake_name;
	}
	t.key.clear();
	for (const auto &k : r.key) {
		for (const auto &c : t.columns) {
			if (c.column_id == k.column_id) {
				t.key.push_back({k.column_id, c.name, c.duckdb_name, c.lake_name});
			}
		}
	}
	t.kept = r.kept;
	t.mode = r.mode;
	t.history = r.history;
	return t.key.size() == r.key.size() ? std::string() : other_columns;
}

//! The statements that make a lake table anew at the version it holds, under its name: a new table has the source's
//! columns alone, under their own names.
std::vector<std::string> MakeAnewSql(ApplySession &session, const ApplyBindData &bind, int64_t version,
									 const RegisteredTable &r, SourceTable t, bool gone) {
	std::string judged;
	for (auto &c : t.columns) {
		if (StringUtil::CIEquals(c.lake_name, r.mode.retain_column)) {
			judged = c.duckdb_name;
		}
		c.lake_name = c.duckdb_name;
	}
	t.mode.retain_column = judged;	// one the source dropped is not in the new table: every deleted row is kept
	t.kept.clear();
	// Where the lake has it: beside its history, though the source moved it to another schema since.
	t.lake_schema = r.lake_schema;
	t.lake_table = r.lake_table;
	SettleNames(t);
	SettleLayout(bind, &r, t);
	ProposePartitions(session, bind, version, t);
	t.lake_options = r.lake_options;
	std::vector<std::string> sql;
	if (!gone) {
		sql.push_back("DROP TABLE " + LakeTableName(bind.lake, r.lake_schema, r.lake_table));
	}
	for (auto &s : TableLoadStatements(bind, version, t, r.applied_backup_set)) {
		sql.push_back(std::move(s));
	}
	if (!r.applied_backup_set.empty()) {
		// It still lags: why, as the step that left it behind wrote.
		const auto where = " WHERE object_id = " + std::to_string(r.object_id);
		const auto reason = session.Query("SELECT reason FROM " + RegistryTable(bind.lake, "tables") + where);
		if (reason.size() && !reason[0][0].IsNull()) {
			sql.push_back("UPDATE " + RegistryTable(bind.lake, "tables") +
						  " SET reason = " + SQLString::ToString(reason[0][0].ToString()) + where);
		}
	}
	return sql;
}

//! The source's tables at each version read so far, by its backup set.
typedef std::map<std::string, std::vector<SourceTable>> TablesAt;

const std::vector<SourceTable> &ReadTablesAt(ApplySession &session, const ApplyBindData &bind, const ApplyState &state,
											 const SourceVersion &version, TablesAt &at) {
	auto tables = at.find(version.backup_set);
	if (tables == at.end()) {
		tables = at.emplace(version.backup_set,
							ReadSourceTables(session, bind.source, version.number, ScopeOf(bind, state.registry),
											 JsonTypeOf(bind, state.registry) == "variant", false, false))
					 .first;
	}
	return tables->second;
}

//! A table of the registry with the source's at the version it holds, to compare the two there.
struct HeldTable {
	//! The version it holds: its backup set (empty: none), and that version in the attached history.
	std::string backup_set;
	const SourceVersion *version = nullptr;
	//! It is not in the attached history.
	bool lost = false;
	//! Why the two cannot be compared, else empty, and `table` the source's as the lake holds it (AsHeld).
	std::string why;
	bool say = false;  // a table with no version is not news
	SourceTable table;
};

HeldTable ReadHeld(ApplySession &session, const ApplyBindData &bind, const ApplyState &state, const RegisteredTable &r,
				   TablesAt &at) {
	HeldTable held;
	if (!r.InLake() || r.status == "inactive") {
		held.why = "the source dropped it";
		return held;
	}
	if (r.IsEmpty()) {
		held.why = "no version is loaded into it yet";
		return held;
	}
	held.backup_set = r.applied_backup_set.empty() ? state.registry.head.backup_set : r.applied_backup_set;
	held.version = VersionOf(state, held.backup_set);
	held.say = true;
	if (r.as_read) {
		held.why =
			"its rows are the backup's copies, read as they are: the version that recovers it compares it as a whole";
		return held;
	}
	if (!held.version) {
		held.lost = true;
		held.why = "the version it holds is not in the history attached as " + bind.source;
		return held;
	}
	const SourceTable *found = nullptr;
	for (const auto &t : ReadTablesAt(session, bind, state, *held.version, at)) {
		found = t.object_id == r.object_id ? &t : found;
	}
	if (!found) {
		held.why = "the source has no such table at the version it holds";
	} else if (!found->unreadable.empty() || found->unrecoverable) {
		held.why = found->unreadable.empty() ? found->reason : found->unreadable;
	} else {
		held.table = *found;
		held.why = AsHeld(r, held.table);
	}
	return held;
}

//! The tables `repair` names, and what puts each back; refused when a foreign write would stay unseen behind it: the
//! repair moves the snapshot the lake was checked through, which is one for all its tables.
RepairWork PlanRepair(ApplySession &session, const ApplyBindData &bind, const ApplyState &state) {
	RepairWork work;
	const auto &registry = state.registry;
	if (!registry.complete || !registry.head.applied) {
		throw InvalidInputException("%s: the lake %s holds no version yet: there is nothing to repair", APPLY,
									bind.lake.catalog);
	}
	RequireSourceOfRegistry(bind, registry, state);
	const auto registered = ReadRegisteredTables(session, bind.lake);
	for (const auto &key : bind.repair) {
		bool found = false;
		for (const auto &r : registered) {
			found = found || MatchesName(key, StringUtil::Lower(QualifiedName(r.schema_name, r.table_name)));
		}
		if (!found) {
			throw InvalidInputException("%s: repair names %s, and the lake's import follows no such table", APPLY, key);
		}
	}
	// The version each table holds, and the source's tables there.
	TablesAt at;
	std::vector<std::pair<const RegisteredTable *, SourceTable>> named;
	std::set<int32_t> ids;
	std::map<int32_t, std::string> passed;
	// Tables given by name that cannot be: refused unless another of the name can (one dropped and made again).
	std::map<std::string, std::string> refused;
	std::set<std::string> repairable;
	for (const auto &r : registered) {
		const auto name = QualifiedName(r.schema_name, r.table_name);
		if (!IsListed(bind.repair, StringUtil::Lower(name))) {
			continue;
		}
		auto at_held = ReadHeld(session, bind, state, r, at);
		if (at_held.lost) {
			throw InvalidInputException(
				"%s: repair needs the version table %s holds (backup set %s), which is not in the history attached "
				"as %s: attach it with that version's files, or apply the next version with foreign_writes := "
				"'ignore', which compares the table as a whole",
				APPLY, name, at_held.backup_set, bind.source);
		}
		const auto &why = at_held.why;
		if (!why.empty()) {
			if (bind.repair.count(StringUtil::Lower(name))) {
				refused[name] = why;
			}
			passed[r.object_id] = why;
			if (at_held.say) {
				work.skipped.emplace_back(name, why);
			}
			continue;
		}
		repairable.insert(name);
		ids.insert(r.object_id);
		named.emplace_back(&r, std::move(at_held.table));
	}
	for (const auto &t : refused) {
		if (!repairable.count(t.first)) {
			throw InvalidInputException("%s: table %s cannot be repaired: %s", APPLY, t.first, t.second);
		}
	}
	// D13, of everything the repair does not put back.
	work.through = LatestSnapshot(session, bind.lake);
	auto writes = RegistryForeignWrites(session, bind.lake, registry.checked_through, work.through);
	for (auto &w :
		 ImportedForeignWrites(session, bind.lake, registered, registry.checked_through, work.through, false)) {
		writes.push_back(std::move(w));
	}
	std::set<int32_t> written;
	std::set<int32_t> replaced;	 // dropped and made again, or another table renamed into its place
	vector<std::string> others;
	for (const auto &w : writes) {
		if (ids.count(w.object_id) && !w.history) {
			written.insert(w.object_id);
			if (w.kind == "created") {
				replaced.insert(w.object_id);
			}
			continue;
		}
		auto label = w.table;
		const auto why = passed.find(w.object_id);
		if (w.history || !w.object_id) {
			label += " (repair does not put it back)";
		} else if (why != passed.end()) {
			label += " (not repaired: " + why->second + ")";
		}
		if (std::find(others.begin(), others.end(), label) == others.end()) {
			others.push_back(label);
		}
		if (w.snapshot >= 0) {
			work.accepted.insert(w.snapshot);
		}
	}
	if (!others.empty() && bind.foreign == ForeignPolicy::REFUSE) {
		throw InvalidInputException(
			"%s: other writers changed what this repair leaves as it is, and no later step would say so (spec 089 "
			"D13): %s; name the tables in repair, or foreign_writes := 'ignore' accepts it",
			APPLY, StringUtil::Join(others, ", "));
	}
	const auto present = session.LakeNames(bind.lake, false);
	const auto taken = session.LakeNames(bind.lake, true);
	for (auto &n : named) {
		const auto &r = *n.first;
		auto &t = n.second;
		const auto version =
			VersionOf(state, r.applied_backup_set.empty() ? registry.head.backup_set : r.applied_backup_set)->number;
		TableRepair repair;
		repair.object_id = r.object_id;
		repair.name = QualifiedName(r.schema_name, r.table_name);
		repair.lake_name = LakeTableName(bind.lake, r.lake_schema, r.lake_table);
		repair.live = " AS l WHERE true" + AndLive(t, "l");
		repair.written = written.count(r.object_id) > 0;
		repair.gone = !present.count({r.lake_schema, r.lake_table});
		const bool altered = !repair.gone && !ColumnsAsMade(session, bind.lake, r.lake_schema, r.lake_table,
															MadeColumns(session, bind.lake, r));
		if (altered && r.mode.Archives()) {
			throw InvalidInputException(
				"%s: table %s cannot be repaired: another writer changed the columns of its lake table, and one made "
				"anew would lose the rows its mode '%s' keeps, which no backup has: put its columns back first",
				APPLY, repair.name, r.mode.mode);
		}
		repair.made_anew = repair.gone || altered;
		for (const auto &other : taken) {
			// By DuckLake's comparison of names; one of the same name in another case is the table, renamed.
			if (repair.gone && StringUtil::CIEquals(other.first, r.lake_schema) &&
				StringUtil::CIEquals(other.second, r.lake_table)) {
				throw InvalidInputException(
					"%s: table %s cannot be made again: another writer's table or view holds its lake name, %s: rename "
					"or drop that first",
					APPLY, repair.name, QualifiedName(bind.lake.SchemaLabel(other.first), other.second));
			}
		}
		if (repair.made_anew) {
			if (repair.gone && r.mode.Archives()) {
				work.warnings.push_back(StringUtil::Format(
					"%s: the lake table of %s was gone and is made anew: the deleted rows its mode '%s' kept are in no "
					"backup, and gone with it",
					APPLY, repair.name, r.mode.mode));
			}
			repair.statements = MakeAnewSql(session, bind, version, r, t, repair.gone);
		} else {
			if (replaced.count(r.object_id) && r.mode.Archives()) {
				work.warnings.push_back(StringUtil::Format(
					"%s: another writer made the lake table of %s again, or renamed a table into its place: any "
					"deleted rows its mode '%s' kept that it no longer has are in no backup",
					APPLY, repair.name, r.mode.mode));
			}
			TableEvolution same;
			same.kept_rid = r.key.empty();
			repair.statements = CompareSql(bind.lake, bind.source, version, t, r, same, !r.key.empty(), nullptr, true);
		}
		work.tables.push_back(std::move(repair));
	}
	return work;
}

//! What ends a repair's commit: the snapshot the lake is checked through and the writes accepted, in the head's
//! `imports` row (a repair has none of its own), the head's count (D13), the commit's message.
std::vector<std::string> RepairCommitSql(const ApplyBindData &bind, const ApplyState &state, const RepairWork &work,
										 const std::vector<TableRepair> &repaired) {
	std::string accepted, names;
	for (const auto s : work.accepted) {
		accepted += (accepted.empty() ? "" : ", ") + std::to_string(s);
	}
	for (const auto &t : repaired) {
		names += (names.empty() ? "" : ",") + JsonString(t.name);
	}
	return {
		"UPDATE " + RegistryTable(bind.lake, "imports") + " SET checked_through = " + std::to_string(work.through) +
			(accepted.empty() ? std::string()
							  : ", foreign_snapshots = list_concat(foreign_snapshots, [" + accepted + "]::BIGINT[])") +
			" WHERE role = 'snapshot' AND backup_set_guid = " + SQLString::ToString(state.registry.head.backup_set) +
			"::UUID",
		HeadSql(bind.lake, "", false),
		"CALL ducklake_set_commit_message(" + bind.lake.Literal() + ", " + SQLString::ToString(APPLY_AUTHOR) + ", " +
			SQLString::ToString(StringUtil::Format("%lld tables repaired at the version they hold",
												   static_cast<long long>(repaired.size()))) +
			", extra_info => " + SQLString::ToString(bind.lake.ExtraInfoStart() + "\"repair\":[" + names + "]}") + ")"};
}

void PlanExecute(ApplyState &state, const ApplyBindData &bind) {
	auto &session = *state.session;
	if (!bind.repair.empty()) {
		state.registry = ReadRegistry(session, bind.lake);
		RequireUsableRegistry(session, bind, state.registry, state.warned_of_imports);
		const auto work = PlanRepair(session, bind, state);
		const auto *head = VersionOf(state, state.registry.head.backup_set);
		int32_t index = 0;
		auto emit = [&](const std::string &sql) {
			state.rows.push_back({Value::INTEGER(1), head ? Value::BIGINT(head->number) : Value(LogicalType::BIGINT),
								  Value::UUID(state.registry.head.backup_set),
								  head ? Value(head->kind) : Value(LogicalType::VARCHAR), Value(REPAIR),
								  Value(LogicalType::UUID), Value::INTEGER(1), Value::INTEGER(++index), Value(sql)});
		};
		for (const auto &t : work.tables) {
			for (const auto &sql : t.statements) {
				emit(sql);
			}
		}
		if (!work.tables.empty()) {
			for (const auto &sql : RepairCommitSql(bind, state, work, work.tables)) {
				emit(sql);
			}
		}
		return;
	}
	if (bind.schema_only) {
		state.registry = ReadRegistry(session, bind.lake);
		RequireUsableRegistry(session, bind, state.registry, state.warned_of_imports);
		const auto work = PlanSchema(session, bind, state);
		int32_t index = 0;
		for (const auto &sql : work.statements) {
			state.rows.push_back({Value::INTEGER(1), Value::BIGINT(work.q->number), Value::UUID(work.q->backup_set),
								  Value(work.q->kind), Value(SCHEMA_ONLY), Value(LogicalType::UUID), Value::INTEGER(1),
								  Value::INTEGER(++index), Value(sql)});
		}
		return;
	}
	state.registry = ReadRegistry(session, bind.lake);
	RequireUsableRegistry(session, bind, state.registry, state.warned_of_imports);
	const auto scope = ScopeOf(bind, state.registry);
	auto steps = Plan(state, bind.options);
	if (steps.empty()) {
		RequireSourceOfRegistry(bind, state.registry, state);
		RequireJsonTypeApplied(bind, state.registry);
		RequireModesApplied(session, bind, state);
	}
	// The plan runs nothing: what each step would leave (the registry made, the tables loaded) is carried to the next.
	auto registry = state.registry;
	auto registered = registry.complete ? ReadRegisteredTables(session, bind.lake) : std::vector<RegisteredTable>();
	auto views = registry.complete ? ReadRegisteredViews(session, bind.lake) : std::vector<SourceView>();
	RequireModeTables(session, bind, state, steps, scope, registered);
	state.foreign_names = ForeignNames(session, bind.lake, registered);
	int32_t number = 0;
	for (const auto &step : steps) {
		const auto &q = state.versions[step.q];
		RequireSameSource(bind, state.registry, q);
		state.registry.rules = registry.rules;	// what the commits before it record
		state.rules = RulesOf(bind, registry);
		state.registry.histories = registry.histories;
		state.registry.histories_left_on = registry.histories_left_on;
		state.histories = HistoriesOf(bind, registry);
		state.histories_off = bind.histories_given && bind.histories.empty();
		auto work = PlanStepWork(session, bind, state, step, scope, JsonTypeOf(bind, registry), registered, views);
		int32_t commit = 0;
		auto emit = [&](const std::vector<std::string> &statements) {
			commit++;
			int32_t index = 0;
			for (const auto &sql : statements) {
				vector<Value> row;
				row.push_back(Value::INTEGER(number + 1));
				row.push_back(Value::BIGINT(q.number));
				row.push_back(Value::UUID(q.backup_set));
				row.push_back(Value(q.kind));
				row.push_back(Value(StepTransitionName(step.transition)));
				row.push_back(step.p_backup_set.empty() ? Value(LogicalType::UUID) : Value::UUID(step.p_backup_set));
				row.push_back(Value::INTEGER(commit));
				row.push_back(Value::INTEGER(++index));
				row.push_back(Value(sql));
				state.rows.push_back(std::move(row));
			}
		};
		for (const auto &load : work.loads) {
			emit(LoadCommitStatements(bind, state, registry, step, scope, work, load));
			if (!registry.complete) {
				registry.json_type = JsonTypeOf(bind, registry);  // the first load's ConfigStartSql wrote it
			}
			registry.complete = true;
			registry.head_row = true;
			registry.rules = RulesRecorded(registry.rules, state.rules, work.rules_not_loaded);
			registry.histories = HistoriesRecorded(registry.histories, state.histories, registry.histories);
			registry.histories_left_on = LeftOnRecorded(bind, registry, registry.histories, {});
		}
		std::vector<std::string> own;
		for (const auto &s : StepStatements(bind, state, registry, step, scope, work, {}, -1)) {
			own.push_back(s.sql);
		}
		emit(own);
		registry.complete = true;
		registry.head_row = true;
		registry.json_type = JsonTypeOf(bind, registry);
		registry.rules = RulesRecorded(registry.rules, state.rules, work.rules_not_applied);
		registry.histories = HistoriesRecorded(registry.histories, state.histories, work.histories_not_applied);
		registry.histories_left_on = LeftOnRecorded(bind, registry, registry.histories, work.histories_not_applied);
		registered = std::move(work.after);
		views = std::move(work.views);
		number++;
	}
}

//! A refresh in another connection renumbers the versions (085 DQ-48: a number is a place among the files listed now):
//! a step that read the source by numbers checks before its COMMIT that they still name the versions it planned with.
struct VersionsRenumbered : public std::exception {
	const char *what() const noexcept override {
		return "the source's versions were renumbered";
	}
};

void RequireSameNumbers(ApplySession &session, const ApplyBindData &bind, const ApplyState &state) {
	std::map<int64_t, std::string> now;
	for (const auto &row : session.Query("SELECT snapshot_id, backup_set_guid::VARCHAR FROM mssql_backup_snapshots(" +
										 SQLString::ToString(bind.source) + ")")) {
		now[row[0].GetValue<int64_t>()] = row[1].ToString();
	}
	for (const auto &v : state.versions) {
		auto found = now.find(v.number);
		if (found == now.end() || found->second != v.backup_set) {
			throw VersionsRenumbered();
		}
	}
}

//! After a refusal of a foreign write to an imported table: the other way out.
std::string RepairHint(const ForeignWrite &w) {
	return w.repairable ? ", repair := [...] puts the table back" : "";
}

//! Applies the next step: its tables' loads first, a commit each (D11's per_table), then the step, retrying a
//! DuckLake conflict (D13): the registry read again, and the step planned again from its head -- another applier may
//! have applied this step, or more, or loaded its tables. A conflict after which the head's count moved is that
//! progress and spends no retry; conflict_retries bounds the others (a compaction, a flush, an ALTER). Between its own
//! commits the step keeps its plan while the head's count is the one its last commit left.
bool ApplyNextStep(const ApplyBindData &bind, ApplyState &state, vector<Value> &row) {
	auto &session = *state.session;
	const auto started = std::chrono::steady_clock::now();
	int32_t retries = 0;
	int64_t spent = 0;
	PlannedStep step;
	std::vector<int64_t> accepted;
	StepWork work;
	TableScope scope;
	bool planned = false;
	int64_t expected = -1;
	size_t next_load = 0;
	int64_t counts[3] = {0, 0, 0};
	int32_t renumbered = 0;
	// D13: another writer's changes since the last step, refused or taken; the newest snapshot they were looked for in.
	auto check_foreign = [&]() {
		const auto through = LatestSnapshot(session, bind.lake);
		accepted.clear();
		if (state.registry.complete) {
			auto writes = RegistryForeignWrites(session, bind.lake, state.registry.checked_through, through);
			for (auto &w : ImportedForeignWrites(session, bind.lake, ReadRegisteredTables(session, bind.lake, false),
												 state.registry.checked_through, through)) {
				writes.push_back(std::move(w));
			}
			for (const auto &w : writes) {
				if (bind.foreign == ForeignPolicy::REFUSE) {
					if (w.kind == "columns") {
						throw InvalidInputException(
							"%s: the columns of %s are not those the applier made: another "
							"writer altered it (spec 089 D13); foreign_writes := 'ignore' accepts it%s",
							APPLY, w.table, RepairHint(w));
					}
					throw InvalidInputException(
						"%s: snapshot %lld of the lake (author %s) %s %s: a foreign write (spec 089 "
						"D13); foreign_writes := 'ignore' accepts it%s",
						APPLY, static_cast<long long>(w.snapshot), w.author.empty() ? "none" : w.author,
						w.kind == "created" ? "made" : "wrote rows of", w.table, RepairHint(w));
				}
				if (w.snapshot >= 0) {
					accepted.push_back(w.snapshot);
				}
			}
		}
		return through;
	};
	while (true) {
		int64_t head = -1;	// the registry's count this attempt read, -1 before it did
		try {
			// The registry read in the step's own transaction, the lake snapshot it sees: read before BEGIN, another
			// applier's commit in between would go unseen and its step be applied again. Read inside, that commit
			// and this step's both UPDATE the head row: DuckLake refuses the second at COMMIT.
			session.Begin();
			state.registry = ReadRegistry(session, bind.lake);
			head = state.registry.commits;
			RequireUsableRegistry(session, bind, state.registry, state.warned_of_imports);
			state.rules = RulesOf(bind, state.registry);
			state.histories = HistoriesOf(bind, state.registry);
			state.histories_off = bind.histories_given && bind.histories.empty();
			if (!planned || state.registry.commits != expected) {
				scope = ScopeOf(bind, state.registry);
				const auto steps = Plan(state, bind.options);
				if (steps.empty()) {
					RequireSourceOfRegistry(bind, state.registry, state);
					RequireJsonTypeApplied(bind, state.registry);
					RequireModesApplied(session, bind, state);
					session.Rollback();
					return false;
				}
				step = steps.front();
				RequireSameSource(bind, state.registry, state.versions[step.q]);
				const auto registered =
					state.registry.complete ? ReadRegisteredTables(session, bind.lake) : std::vector<RegisteredTable>();
				RequireModeTables(session, bind, state, steps, scope, registered);
				state.foreign_names = ForeignNames(session, bind.lake, registered);
				const auto views =
					state.registry.complete ? ReadRegisteredViews(session, bind.lake) : std::vector<SourceView>();
				work = PlanStepWork(session, bind, state, step, scope, JsonTypeOf(bind, state.registry), registered,
									views);
				planned = true;
				next_load = 0;
			}
			if (next_load < work.loads.size()) {
				if (next_load == 0 && work.loads_into_empty) {
					check_foreign();  // before rows are committed beside another writer's
				}
				const auto &into = work.loads[next_load].into_empty;
				if (!into.empty() && HoldsRows(session, into)) {
					// Written since the step was planned: refused, or the step planned again over those rows.
					// One that commits between this load's Begin and its Commit is not seen here, nor by DuckLake, to
					// which two appends to a table are no conflict: its rows stay beside the load's, and the next
					// check_foreign says so.
					check_foreign();
					session.Rollback();
					planned = false;
					continue;
				}
				for (const auto &sql :
					 LoadCommitStatements(bind, state, state.registry, step, scope, work, work.loads[next_load])) {
					session.Query(sql);
				}
				RequireSameNumbers(session, bind, state);
				session.Commit();
				for (const auto &w : work.loads[next_load].warnings) {
					session.Warn(w);
				}
				expected = state.registry.commits + 1;
				next_load++;
				continue;
			}
			const auto through = check_foreign();
			bool written = false;
			for (const auto &table : work.filled_in_step) {
				written = written || HoldsRows(session, table);
			}
			if (written) {
				session.Rollback();
				planned = false;
				continue;
			}
			counts[0] = counts[1] = counts[2] = 0;
			for (const auto &s : StepStatements(bind, state, state.registry, step, scope, work, accepted, through)) {
				session.Query(s.sql);
				if (!s.count_sql.empty()) {
					const auto c = session.Query(s.count_sql);
					for (idx_t i = 0; i < 3; i++) {
						counts[i] += c[0][i].IsNull() ? 0 : c[0][i].GetValue<int64_t>();
					}
				}
			}
			RequireSameNumbers(session, bind, state);
			session.Commit();
			break;
		} catch (VersionsRenumbered &) {
			// Planned again over the versions read anew; bounded, as a refresh that never settles is no progress.
			session.Rollback();
			if (++renumbered > 10) {
				throw InvalidInputException(
					"%s: the source's versions were renumbered under every step (a refresh "
					"in another connection); try again",
					APPLY);
			}
			state.versions = ReadVersions(session, bind.source, state.version_rows);
			planned = false;
		} catch (std::exception &e) {
			ErrorData error(e);
			session.Rollback();
			bool json_variants = false;
			for (const auto &t : work.after) {
				for (const auto &c : t.columns) {
					json_variants = json_variants || (c.sql_type == "json" && c.lake_type == "VARIANT");
				}
			}
			if (error.Type() == ExceptionType::OUT_OF_MEMORY && json_variants) {
				// DuckDB's Parquet writer of a VARIANT shreds a column a distinct key (D6): name the way out.
				throw OutOfMemoryException(
					"%s; %s: a json column written as a VARIANT holds a Parquet column a distinct key -- json_type := "
					"'varchar' writes its documents as text",
					error.RawMessage(), APPLY);
			}
			if (!ApplySession::IsConflict(error)) {
				error.Throw();
			}
			// Another applier's commit moved the head's count: its progress, retried at no cost. Else a retry spent.
			// An attempt that could not read the registry, or a count that cannot be read now, tells no progress.
			bool moved = false;
			if (head >= 0) {
				try {
					moved = ReadRegistry(session, bind.lake).commits != head;
				} catch (std::exception &again) {
					if (!ApplySession::IsConflict(ErrorData(again))) {
						throw;
					}
				}
			}
			if (!moved) {
				if (spent >= bind.conflict_retries) {
					error.Throw();
				}
				spent++;
			}
			retries++;
			planned = false;
		}
	}
	state.applied++;
	for (const auto &w : work.warnings) {
		session.Warn(w);
	}
	// Committed: what follows reports the step, and an error here is no reason to apply it again.
	const auto &q = state.versions[step.q];
	const auto made =
		session.Query("SELECT max(snapshot_id) FROM ducklake_snapshots(" + bind.lake.Literal() + ") WHERE " +
					  bind.lake.IsOwnCommitWith(SQLString::ToString(StepInfo(q.backup_set))));
	const auto elapsed =
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
	vector<Value> foreign;
	for (const auto s : accepted) {
		foreign.push_back(Value::BIGINT(s));
	}
	const auto skipped_type = ListType::GetChildType(ApplyColumns()[12].second);
	vector<Value> skipped;
	for (const auto &s : work.skipped) {
		skipped.push_back(Value::STRUCT(skipped_type, {Value(s.first), Value(s.second)}));
	}
	vector<Value> as_read, healed;
	for (const auto &t : work.readings.as_read) {
		as_read.push_back(Value::STRUCT(skipped_type, {Value(t.first), Value(t.second)}));
	}
	for (const auto &t : work.readings.healed) {
		healed.push_back(Value(t));
	}
	row = {Value::BIGINT(q.number),
		   Value::UUID(q.backup_set),
		   Value(q.kind),
		   q.finish_micros ? Value::TIMESTAMP(Timestamp::FromEpochMicroSeconds(q.finish_micros))
						   : Value(LogicalType::TIMESTAMP),
		   Value(StepTransitionName(step.transition)),
		   step.p_backup_set.empty() ? Value(LogicalType::UUID) : Value::UUID(step.p_backup_set),
		   Value::BIGINT(static_cast<int64_t>(step.skipped.size())),
		   made.size() && !made[0][0].IsNull() ? made[0][0] : Value(LogicalType::BIGINT),
		   Value::BIGINT(work.tables_changed + static_cast<int64_t>(work.loads.size())),
		   Value::BIGINT(counts[0]),
		   Value::BIGINT(counts[1]),
		   Value::BIGINT(counts[2]),
		   Value::LIST(skipped_type, std::move(skipped)),
		   Value::LIST(skipped_type, std::move(as_read)),
		   Value::LIST(LogicalType::VARCHAR, std::move(healed)),
		   Value::LIST(RepairedType(), vector<Value>()),
		   Value::LIST(LogicalType::BIGINT, std::move(foreign)),
		   Value::INTEGER(retries),
		   Value::INTERVAL(Interval::FromMicro(elapsed))};
	return true;
}

//! `schema_only := true`: PlanSchema's commit, its row; false when the lake has every table and none was passed over.
bool ApplySchema(const ApplyBindData &bind, ApplyState &state, vector<Value> &row) {
	auto &session = *state.session;
	const auto started = std::chrono::steady_clock::now();
	SchemaWork work;
	int32_t retries = 0;
	for (int32_t renumbered = 0;;) {
		try {
			session.Begin();
			state.registry = ReadRegistry(session, bind.lake);
			RequireUsableRegistry(session, bind, state.registry, state.warned_of_imports);
			work = PlanSchema(session, bind, state);
			for (const auto &sql : work.statements) {
				session.Query(sql);
			}
			RequireSameNumbers(session, bind, state);
			if (work.statements.empty()) {
				session.Rollback();
			} else {
				session.Commit();
			}
			break;
		} catch (VersionsRenumbered &) {
			session.Rollback();
			if (++renumbered > 10) {
				throw InvalidInputException(
					"%s: the source's versions were renumbered while its tables were made (a refresh in another "
					"connection); try again",
					APPLY);
			}
			state.versions = ReadVersions(session, bind.source, state.version_rows);
		} catch (std::exception &e) {
			ErrorData error(e);
			session.Rollback();
			if (!ApplySession::IsConflict(error) || retries >= bind.conflict_retries) {
				error.Throw();
			}
			retries++;
		}
	}
	for (const auto &w : work.warnings) {
		session.Warn(w);
	}
	if (!work.q || (work.statements.empty() && work.skipped.empty())) {
		return false;
	}
	const auto &q = *work.q;
	Value snapshot(LogicalType::BIGINT);
	if (!work.statements.empty()) {
		snapshot = session.Query("SELECT max(snapshot_id) FROM ducklake_snapshots(" + bind.lake.Literal() + ") WHERE " +
								 bind.lake.IsOwnCommitWith("'\"schema_only\"'"))[0][0];
	}
	const auto elapsed =
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
	const auto skipped_type = ListType::GetChildType(ApplyColumns()[12].second);
	vector<Value> skipped;
	for (const auto &s : work.skipped) {
		skipped.push_back(Value::STRUCT(skipped_type, {Value(s.first), Value(s.second)}));
	}
	row = {Value::BIGINT(q.number),
		   Value::UUID(q.backup_set),
		   Value(q.kind),
		   q.finish_micros ? Value::TIMESTAMP(Timestamp::FromEpochMicroSeconds(q.finish_micros))
						   : Value(LogicalType::TIMESTAMP),
		   Value(SCHEMA_ONLY),
		   Value(LogicalType::UUID),
		   Value::BIGINT(0),
		   snapshot,
		   Value::BIGINT(work.tables),
		   Value::BIGINT(0),
		   Value::BIGINT(0),
		   Value::BIGINT(0),
		   Value::LIST(skipped_type, std::move(skipped)),
		   Value::LIST(skipped_type, vector<Value>()),
		   Value::LIST(LogicalType::VARCHAR, vector<Value>()),
		   Value::LIST(RepairedType(), vector<Value>()),
		   Value::LIST(LogicalType::BIGINT, vector<Value>()),
		   Value::INTEGER(retries),
		   Value::INTERVAL(Interval::FromMicro(elapsed))};
	return true;
}

//! `repair := [...]`: the tables put back in one commit, its row; false when nothing differed and nobody wrote.
bool ApplyRepair(const ApplyBindData &bind, ApplyState &state, vector<Value> &row) {
	auto &session = *state.session;
	const auto started = std::chrono::steady_clock::now();
	RepairWork work;
	std::vector<TableRepair> repaired;
	int32_t retries = 0;
	for (int32_t renumbered = 0;;) {
		try {
			session.Begin();
			state.registry = ReadRegistry(session, bind.lake);
			RequireUsableRegistry(session, bind, state.registry, state.warned_of_imports);
			work = PlanRepair(session, bind, state);
			repaired.clear();
			for (auto &t : work.tables) {
				auto live_rows = [&]() {
					return session.Query("SELECT count(*) FROM " + t.lake_name + t.live)[0][0].GetValue<int64_t>();
				};
				const auto before = t.gone ? 0 : live_rows();
				int64_t merged = 0;
				for (const auto &sql : t.statements) {
					const auto result = session.Query(sql);
					if (!t.made_anew && StringUtil::StartsWith(sql, "DELETE FROM ")) {
						t.deleted += result[0][0].GetValue<int64_t>();
					} else if (!t.made_anew && StringUtil::StartsWith(sql, "MERGE INTO ")) {
						merged += result[0][0].GetValue<int64_t>();
					}
				}
				const auto after = live_rows();
				if (t.made_anew) {
					t.deleted = before;
					t.added = after;
				} else {
					t.added = after - before + t.deleted;
					t.updated = merged - t.added;
				}
				if (t.Changed() || t.written) {
					// Written and put back by its writer: nothing differs, and the next step would refuse the write.
					repaired.push_back(t);
				}
			}
			RequireSameNumbers(session, bind, state);
			if (repaired.empty()) {
				session.Rollback();
				break;
			}
			for (const auto &sql : RepairCommitSql(bind, state, work, repaired)) {
				session.Query(sql);
			}
			session.Commit();
			break;
		} catch (VersionsRenumbered &) {
			session.Rollback();
			if (++renumbered > 10) {
				throw InvalidInputException(
					"%s: the source's versions were renumbered while its tables were compared (a refresh in another "
					"connection); try again",
					APPLY);
			}
			state.versions = ReadVersions(session, bind.source, state.version_rows);
		} catch (std::exception &e) {
			ErrorData error(e);
			session.Rollback();
			if (!ApplySession::IsConflict(error) || retries >= bind.conflict_retries) {
				error.Throw();
			}
			retries++;
		}
	}
	if (repaired.empty() && work.skipped.empty()) {
		return false;
	}
	Value snapshot(LogicalType::BIGINT);
	vector<Value> foreign;
	if (!repaired.empty()) {
		for (const auto &w : work.warnings) {
			session.Warn(w);
		}
		snapshot = session.Query("SELECT max(snapshot_id) FROM ducklake_snapshots(" + bind.lake.Literal() + ") WHERE " +
								 bind.lake.IsOwnCommitWith("'\"repair\"'"))[0][0];
		for (const auto s : work.accepted) {
			foreign.push_back(Value::BIGINT(s));
		}
	}
	int64_t changed = 0, added = 0, updated = 0, deleted = 0;
	vector<Value> tables;
	for (const auto &t : repaired) {
		changed += t.Changed() ? 1 : 0;
		added += t.added;
		updated += t.updated;
		deleted += t.deleted;
		tables.push_back(Value::STRUCT(RepairedType(), {Value(t.name), Value::BIGINT(t.added), Value::BIGINT(t.updated),
														Value::BIGINT(t.deleted)}));
	}
	const auto elapsed =
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
	const auto skipped_type = ListType::GetChildType(ApplyColumns()[12].second);
	vector<Value> skipped;
	for (const auto &s : work.skipped) {
		skipped.push_back(Value::STRUCT(skipped_type, {Value(s.first), Value(s.second)}));
	}
	const auto *q = VersionOf(state, state.registry.head.backup_set);
	row = {q ? Value::BIGINT(q->number) : Value(LogicalType::BIGINT),
		   Value::UUID(state.registry.head.backup_set),
		   q ? Value(q->kind) : Value(LogicalType::VARCHAR),
		   q && q->finish_micros ? Value::TIMESTAMP(Timestamp::FromEpochMicroSeconds(q->finish_micros))
								 : Value(LogicalType::TIMESTAMP),
		   Value(REPAIR),
		   Value(LogicalType::UUID),
		   Value::BIGINT(0),
		   snapshot,
		   Value::BIGINT(changed),
		   Value::BIGINT(added),
		   Value::BIGINT(updated),
		   Value::BIGINT(deleted),
		   Value::LIST(skipped_type, std::move(skipped)),
		   Value::LIST(skipped_type, vector<Value>()),
		   Value::LIST(LogicalType::VARCHAR, vector<Value>()),
		   Value::LIST(RepairedType(), std::move(tables)),
		   Value::LIST(LogicalType::BIGINT, std::move(foreign)),
		   Value::INTEGER(retries),
		   Value::INTERVAL(Interval::FromMicro(elapsed))};
	return true;
}

void ApplyExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	const auto &bind = input.bind_data->Cast<ApplyBindData>();
	auto &state = input.global_state->Cast<ApplyState>();
	if (!state.initialized) {
		try {
			if (bind.plan_only) {
				// One transaction: the source's version numbers stay what they were read as, though its folder be
				// checked meanwhile (spec 090 C6). Read only, it ends with the session.
				state.session = make_uniq<ApplySession>(context);
				state.session->Begin();
			}
			Initialize(context, bind, state);
			if (bind.plan_only) {
				PlanExecute(state, bind);
				state.session.reset();
			}
		} catch (...) {
			state.session.reset();
			throw;
		}
	}
	if (bind.plan_only) {
		idx_t count = 0;
		while (state.next_row < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
			const auto &row = state.rows[state.next_row++];
			for (idx_t c = 0; c < row.size(); c++) {
				output.data[c].SetValue(count, row[c]);
			}
			count++;
		}
		output.SetChildCardinality(count);
		return;
	}
	// A step a call: each row is a snapshot committed, whatever later steps do. The session goes when the steps end
	// or one fails: its context's base is the caller's, which holds this state until the query is cleaned up.
	vector<Value> row;
	bool applied = false;
	if (!state.done) {
		try {
			applied = !bind.repair.empty() ? ApplyRepair(bind, state, row)
					  : bind.schema_only   ? ApplySchema(bind, state, row)
										   : ApplyNextStep(bind, state, row);
			state.done = bind.schema_only || !bind.repair.empty();
		} catch (...) {
			state.done = true;
			state.session.reset();
			throw;
		}
	}
	if (!applied) {
		state.done = true;
		state.session.reset();
		output.SetChildCardinality(0);
		return;
	}
	for (idx_t c = 0; c < row.size(); c++) {
		output.data[c].SetValue(0, row[c]);
	}
	output.SetChildCardinality(1);
}

// mssql_backup_lake_snapshot(lake, t): the lake snapshot holding the newest version applied that finished by t.
struct LakeSnapshotBindData : public TableFunctionData {
	LakeTarget lake;
	timestamp_t at;

	bool SupportStatementCache() const override {
		return false;
	}
};

struct LakeSnapshotState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> LakeSnapshotBind(ClientContext &context, TableFunctionBindInput &input,
										  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto data = make_uniq<LakeSnapshotBindData>();
	data->lake.catalog = StringArgument(input.inputs[0], LAKE_SNAPSHOT, "lake");
	data->lake.parent = ParentSchemaOf(input, LAKE_SNAPSHOT);
	if (input.inputs[1].IsNull()) {
		throw InvalidInputException("%s: the time is NULL", LAKE_SNAPSHOT);
	}
	data->at = input.inputs[1].GetValue<timestamp_t>();
	data->lake.catalog = RequireLake(context, LAKE_SNAPSHOT, data->lake.catalog, false);
	names = {Identifier("snapshot_id"), Identifier("backup_set_guid"), Identifier("backup_type"),
			 Identifier("backup_finish_date")};
	return_types = {LogicalType::BIGINT, LogicalType::UUID, LogicalType::VARCHAR, LogicalType::TIMESTAMP};
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> LakeSnapshotInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<LakeSnapshotState>();
}

void LakeSnapshotExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LakeSnapshotState>();
	if (state.done) {
		output.SetChildCardinality(0);
		return;
	}
	state.done = true;
	const auto &bind = input.bind_data->Cast<LakeSnapshotBindData>();
	ApplySession session(context);
	if (!ReadRegistry(session, bind.lake).complete) {
		throw InvalidInputException("%s: %s holds no registry of mssql_backup_apply (schema %s)", LAKE_SNAPSHOT,
									bind.lake.catalog, bind.lake.SchemaLabel(REGISTRY_SCHEMA));
	}
	// The newest version applied by then, then its commit: a commit expired since gives NULL, not an older version's.
	const auto rows = session.Query(
		"SELECT max(s.snapshot_id), v.backup_set_guid, v.backup_type, v.backup_finish_date FROM (SELECT "
		"backup_set_guid, backup_type, backup_finish_date FROM " +
		RegistryTable(bind.lake, "imports") +
		" WHERE role = 'snapshot' AND backup_finish_date <= " + SQLString::ToString(Timestamp::ToString(bind.at)) +
		"::TIMESTAMP ORDER BY backup_finish_date DESC, last_lsn DESC LIMIT 1) v LEFT JOIN ducklake_snapshots(" +
		bind.lake.Literal() + ") s ON " +
		bind.lake.IsOwnCommitWith("'\"backup_set_guid\":\"' || v.backup_set_guid::VARCHAR || '\"'", "s.") +
		" GROUP BY ALL");
	if (rows.size() == 0) {
		output.SetChildCardinality(0);
		return;
	}
	for (idx_t c = 0; c < rows[0].size(); c++) {
		output.data[c].SetValue(0, rows[0][c]);
	}
	output.SetChildCardinality(1);
}

// mssql_backup_import_status(lake): a row per table the registry follows -- its lake table, mode, key, the version it
// holds, why it lags (PR 2b) and the oldest backup file still needed to go on from it (PR 3).
struct ImportStatusBindData : public TableFunctionData {
	LakeTarget lake;

	bool SupportStatementCache() const override {
		return false;
	}
};

struct ImportStatusState : public GlobalTableFunctionState {
	bool read = false;
	ApplyRows rows;
	idx_t next = 0;
};

unique_ptr<FunctionData> ImportStatusBind(ClientContext &context, TableFunctionBindInput &input,
										  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto data = make_uniq<ImportStatusBindData>();
	data->lake.parent = ParentSchemaOf(input, IMPORT_STATUS);
	data->lake.catalog =
		RequireLake(context, IMPORT_STATUS, StringArgument(input.inputs[0], IMPORT_STATUS, "lake"), false);
	const std::vector<std::pair<const char *, LogicalType>> columns = {
		{"object_id", LogicalType::INTEGER},
		{"schema_name", LogicalType::VARCHAR},
		{"table_name", LogicalType::VARCHAR},
		{"lake_schema", LogicalType::VARCHAR},
		{"lake_table", LogicalType::VARCHAR},
		{"status", LogicalType::VARCHAR},
		{"mode", LogicalType::VARCHAR},
		{"keep_history", LogicalType::BOOLEAN},
		{"key_columns", LogicalType::LIST(LogicalType::VARCHAR)},
		{"applied_backup_set", LogicalType::UUID},
		{"lagging", LogicalType::BOOLEAN},
		{"as_read", LogicalType::BOOLEAN},
		{"reason", LogicalType::VARCHAR},
		{"sorting", LogicalType::VARCHAR},
		{"partitioning", LogicalType::VARCHAR},
		{"retain_column", LogicalType::VARCHAR},
		{"retain_older_than", LogicalType::VARCHAR},
		{"history_table", LogicalType::VARCHAR},
		{"history_since", LogicalType::TIMESTAMP},
		{"oldest_file_needed", LogicalType::VARCHAR}};
	for (const auto &c : columns) {
		names.emplace_back(c.first);
		return_types.push_back(c.second);
	}
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> ImportStatusInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ImportStatusState>();
}

void ImportStatusExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ImportStatusState>();
	const auto &bind = input.bind_data->Cast<ImportStatusBindData>();
	if (!state.read) {
		state.read = true;
		ApplySession session(context);
		const auto registry = ReadRegistry(session, bind.lake);
		if (registry.complete) {
			ApplyBindData target;
			target.function = IMPORT_STATUS;
			target.lake = bind.lake;
			bool named = true;	// it starts no import
			RequireUsableRegistry(session, target, registry, named);
			// A table that moves with every step holds the head's version; one that lags (D8), its own.
			state.rows = session.Query(
				"SELECT t.object_id, t.schema_name, t.table_name, t.lake_schema, t.lake_table, t.status, t.mode, "
				"t.keep_history, list_transform(t.key_columns, lambda k: k.name), CASE WHEN t.status <> 'empty' THEN "
				"coalesce(t.applied_backup_set, TRY_CAST(h.value AS UUID)) END, t.applied_backup_set IS NOT NULL AND "
				"t.status = 'live', t.as_read, "
				"t.reason, t.sorting, t.partitioning, t.retain_column, t.retain_older_than, t.history_table, "
				"t.history_since, NULL::VARCHAR FROM " +
				RegistryTable(bind.lake, "tables") + " t LEFT JOIN " + RegistryTable(bind.lake, "config") +
				" h ON h.key = 'head' ORDER BY t.schema_name, t.table_name, t.object_id");
			// The sort and the partitions the lake has, whoever set them.
			std::map<int32_t, std::pair<std::string, std::string>> layouts;
			for (const auto &t : ReadRegisteredTables(session, bind.lake)) {
				layouts[t.object_id] = {t.sorting, t.partitioning};
			}
			// Not known of a later build's layout, whose other columns are read as before.
			unique_ptr<ImportedBackups> backups;
			if (registry.version == REGISTRY_VERSION) {
				backups = make_uniq<ImportedBackups>(session, bind.lake, IMPORT_STATUS);
			}
			auto text = [](const std::string &layout) { return layout.empty() ? Value() : Value(layout); };
			for (auto &row : state.rows.rows) {
				const auto &layout = layouts[row[0].GetValue<int32_t>()];
				row[13] = text(layout.first);
				row[14] = text(layout.second);
				if (backups && row[5].ToString() == "live" && !row[9].IsNull()) {
					row[19] = text(backups->OldestFileNeeded(row[9].ToString()));
				}
				row[3] = Value(bind.lake.SchemaPath(row[3].ToString()));  // as DuckLake's functions take it
			}
		} else if (!bind.lake.parent.empty()) {
			throw InvalidInputException("%s: %s holds no registry of mssql_backup_apply (schema %s)", IMPORT_STATUS,
										bind.lake.catalog, bind.lake.SchemaLabel(REGISTRY_SCHEMA));
		}
	}
	idx_t count = 0;
	while (state.next < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &row = state.rows[state.next++];
		for (idx_t c = 0; c < row.size(); c++) {
			output.data[c].SetValue(count, row[c]);
		}
		count++;
	}
	output.SetChildCardinality(count);
}

// mssql_backup_compare(source, lake [, tables :=, parent_schema :=]): how each lake table's rows differ from the
// backup's at the version it holds, as a repair would find them, and nothing written.
struct CompareState : public GlobalTableFunctionState {
	bool read = false;
	std::vector<std::vector<Value>> rows;
	idx_t next = 0;
};

unique_ptr<FunctionData> CompareBind(ClientContext &context, TableFunctionBindInput &input,
									 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto data = make_uniq<ApplyBindData>();
	data->function = COMPARE;
	data->refresh = false;
	data->lake.parent = ParentSchemaOf(input, COMPARE);
	data->source = RequireSource(context, COMPARE, StringArgument(input.inputs[0], COMPARE, "source"));
	data->lake.catalog = RequireLake(context, COMPARE, StringArgument(input.inputs[1], COMPARE, "lake"), false);
	const auto tables = input.named_parameters.find("tables");
	if (tables != input.named_parameters.end() && !tables->second.IsNull()) {
		for (const auto &table : Patterns(tables->second, COMPARE, "tables")) {
			data->repair.insert(StringUtil::Lower(table));
		}
		if (data->repair.empty()) {
			throw InvalidInputException("%s: tables names no table (schema.table, or a pattern)", COMPARE);
		}
	}
	const std::vector<std::pair<const char *, LogicalType>> columns = {
		{"object_id", LogicalType::INTEGER},	{"schema_name", LogicalType::VARCHAR},
		{"table_name", LogicalType::VARCHAR},	{"lake_schema", LogicalType::VARCHAR},
		{"lake_table", LogicalType::VARCHAR},	{"version", LogicalType::BIGINT},
		{"backup_set_guid", LogicalType::UUID}, {"status", LogicalType::VARCHAR},
		{"rows_missing", LogicalType::BIGINT},	{"rows_changed", LogicalType::BIGINT},
		{"rows_extra", LogicalType::BIGINT},	{"rows_in_backup", LogicalType::BIGINT},
		{"rows_in_lake", LogicalType::BIGINT},	{"reason", LogicalType::VARCHAR}};
	for (const auto &c : columns) {
		names.emplace_back(c.first);
		return_types.push_back(c.second);
	}
	return std::move(data);
}

//! A table's row: what is not set is NULL.
struct TableComparison {
	int32_t object_id = 0;
	std::string schema_name;
	std::string table_name;
	Value lake_schema = Value(LogicalType::VARCHAR);
	Value lake_table = Value(LogicalType::VARCHAR);
	Value version = Value(LogicalType::BIGINT);
	Value backup_set = Value(LogicalType::UUID);
	std::string status;
	Value missing = Value(LogicalType::BIGINT);
	Value changed = Value(LogicalType::BIGINT);
	Value extra = Value(LogicalType::BIGINT);
	Value in_backup = Value(LogicalType::BIGINT);
	Value in_lake = Value(LogicalType::BIGINT);
	std::string reason;

	std::vector<Value> Row() const {
		return {Value::INTEGER(object_id),
				Value(schema_name),
				Value(table_name),
				lake_schema,
				lake_table,
				version,
				backup_set,
				Value(status),
				missing,
				changed,
				extra,
				in_backup,
				in_lake,
				reason.empty() ? Value(LogicalType::VARCHAR) : Value(reason)};
	}
};

//! The counts of a table that is there with its columns, as ApplyRepair would have them of its statements.
void CompareRows(ApplySession &session, const ApplyBindData &bind, const RegisteredTable &r, const HeldTable &held,
				 TableComparison &out) {
	auto count = [&](const std::string &sql) { return session.Query(sql)[0][0].GetValue<int64_t>(); };
	const auto name = LakeTableName(bind.lake, r.lake_schema, r.lake_table);
	const auto in_lake = count("SELECT count(*) FROM " + name + " AS l WHERE true" + AndLive(held.table, "l"));
	const auto second = held.table.key.empty() ? 0 : count(CountSecondRowsSql(name, held.table));
	const auto sql = MatchedRowsSql(bind.lake, bind.source, held.version->number, held.table, r, second > 0);
	if (!sql.before.empty()) {
		session.Query(sql.before);
	}
	const auto counted = session.Query(sql.count);
	const auto in_backup = counted[0][0].GetValue<int64_t>();
	const auto matched = counted[0][1].GetValue<int64_t>();
	const auto changed = counted[0][2].GetValue<int64_t>();
	if (!sql.after.empty()) {
		session.Query(sql.after);
	}
	out.missing = Value::BIGINT(in_backup - matched);
	out.changed = Value::BIGINT(changed);
	out.extra = Value::BIGINT(in_lake - matched);
	out.in_backup = Value::BIGINT(in_backup);
	out.in_lake = Value::BIGINT(in_lake);
	out.status = in_backup == matched && in_lake == matched && !changed ? "equal" : "differs";
}

std::vector<TableComparison> CompareTables(ApplySession &session, const ApplyBindData &bind, ApplyState &state) {
	const auto &registry = state.registry;
	if (!registry.complete || !registry.head.applied) {
		throw InvalidInputException("%s: the lake %s holds no version yet: there is nothing to compare%s", COMPARE,
									bind.lake.catalog,
									bind.lake.parent.empty() ? "" : " under parent_schema " + bind.lake.parent);
	}
	RequireSourceOfRegistry(bind, registry, state);
	auto listed = [&](const std::string &name) {
		return bind.repair.empty() || IsListed(bind.repair, StringUtil::Lower(name));
	};
	std::set<std::string> met;	// names given that are a table's
	auto meet = [&](const std::string &name) {
		for (const auto &key : bind.repair) {
			if (MatchesName(key, StringUtil::Lower(name))) {
				met.insert(key);
			}
		}
	};
	const auto registered = ReadRegisteredTables(session, bind.lake, false);
	TablesAt at;
	std::vector<TableComparison> out;
	auto dropped = [](const RegisteredTable &r) { return !r.InLake() || r.status == "inactive"; };
	// What the source has at the head's version and the lake has not: passed over by every step so far.
	std::set<int32_t> followed;
	std::set<std::string> there;  // the names of the source's tables of now
	for (const auto &r : registered) {
		if (!dropped(r)) {
			followed.insert(r.object_id);
			there.insert(StringUtil::Lower(QualifiedName(r.schema_name, r.table_name)));
		}
	}
	std::set<int32_t> left_out;
	state.rules = RulesOf(bind, registry);
	state.histories = HistoriesOf(bind, registry);
	const auto *head = VersionOf(state, registry.head.backup_set);
	if (head) {
		for (const auto &at_head : ReadTablesAt(session, bind, state, *head, at)) {
			if (followed.count(at_head.object_id)) {
				continue;
			}
			left_out.insert(at_head.object_id);
			const auto name = QualifiedName(at_head.schema_name, at_head.table_name);
			there.insert(StringUtil::Lower(name));
			meet(name);
			if (!listed(name)) {
				continue;
			}
			auto t = at_head;
			// A name its mode or its history needs for itself keeps a table out too.
			SetMode(t, ModeAfter(RuleOf(bind, state, name, nullptr, t.columns), name, TableMode()), "");
			SetHistory(t, KeepsHistory(state, name, nullptr, nullptr), TableHistory());
			TableComparison c;
			c.object_id = t.object_id;
			c.schema_name = t.schema_name;
			c.table_name = t.table_name;
			c.version = Value::BIGINT(head->number);
			c.backup_set = Value::UUID(head->backup_set);
			c.status = "not_followed";
			c.reason = !t.unreadable.empty() ? t.unreadable
					   : !t.reason.empty()	 ? t.reason
											 : "the import has no lake table for it";
			out.push_back(std::move(c));
		}
	}
	const auto present = session.LakeNames(bind.lake, false);
	const auto taken = session.LakeNames(bind.lake, true);
	//! An error names the table it was met in: a lake's data file that is gone says only its path.
	auto named = [](const std::string &name, const std::function<void()> &read) {
		try {
			read();
		} catch (std::exception &e) {
			ErrorData error(e);
			if (error.Type() == ExceptionType::INTERRUPT || error.Type() == ExceptionType::INTERNAL ||
				error.Type() == ExceptionType::FATAL) {
				throw;
			}
			throw InvalidInputException("%s: table %s cannot be compared: %s (tables := [...] compares others)",
										COMPARE, name, error.RawMessage());
		}
	};
	for (const auto &r : registered) {
		const auto name = QualifiedName(r.schema_name, r.table_name);
		meet(name);
		// One the source dropped has no version to compare with, and stays in the registry: told of only by its name,
		// and only while no table of the source has that name again.
		if (!listed(name) || left_out.count(r.object_id) ||
			(dropped(r) && (!bind.repair.count(StringUtil::Lower(name)) || there.count(StringUtil::Lower(name))))) {
			continue;
		}
		TableComparison c;
		c.object_id = r.object_id;
		c.schema_name = r.schema_name;
		c.table_name = r.table_name;
		c.lake_schema = Value(bind.lake.SchemaPath(r.lake_schema));
		c.lake_table = Value(r.lake_table);
		const auto held = ReadHeld(session, bind, state, r, at);
		if (!held.backup_set.empty()) {
			c.backup_set = Value::UUID(held.backup_set);
		}
		if (held.version) {
			c.version = Value::BIGINT(held.version->number);
		}
		c.reason = held.why;
		if (dropped(r)) {
			c.status = "not_compared";
		} else if (!present.count({r.lake_schema, r.lake_table})) {
			c.status = "gone";
			if (held.why.empty()) {
				named(name, [&]() {
					c.missing = session.Query("SELECT count(*) FROM " +
											  SourceRowsAt(bind.source, held.table, held.version->number))[0][0];
				});
				c.in_backup = c.missing;
				c.changed = c.extra = c.in_lake = Value::BIGINT(0);
			}
			for (const auto &other : taken) {
				// By DuckLake's comparison of names, as a repair, which cannot make it again beside that one.
				if (StringUtil::CIEquals(other.first, r.lake_schema) &&
					StringUtil::CIEquals(other.second, r.lake_table)) {
					c.reason = "another table or view of the lake holds its name: " +
							   QualifiedName(bind.lake.SchemaLabel(other.first), other.second);
				}
			}
		} else {
			const auto differ =
				ColumnsDiffer(session, bind.lake, r.lake_schema, r.lake_table, MadeColumns(session, bind.lake, r));
			if (!differ.empty()) {
				c.status = "columns_differ";
				c.reason = differ;
			} else if (!held.why.empty()) {
				c.status = "not_compared";
			} else {
				named(name, [&]() { CompareRows(session, bind, r, held, c); });
			}
		}
		out.push_back(std::move(c));
	}
	for (const auto &key : bind.repair) {
		if (!met.count(key) && !head) {
			throw InvalidInputException(
				"%s: tables names %s, which the lake's import has no table of; whether the source "
				"has one is not known: the version the lake holds is not in the history "
				"attached as %s",
				COMPARE, key, bind.source);
		}
		if (!met.count(key)) {
			throw InvalidInputException(
				"%s: tables names %s, and neither the lake's import nor the source at its "
				"version has such a table",
				COMPARE, key);
		}
	}
	std::sort(out.begin(), out.end(), [](const TableComparison &a, const TableComparison &b) {
		return std::tie(a.schema_name, a.table_name, a.object_id) < std::tie(b.schema_name, b.table_name, b.object_id);
	});
	return out;
}

unique_ptr<GlobalTableFunctionState> CompareInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<CompareState>();
}

void CompareExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CompareState>();
	const auto &bind = input.bind_data->Cast<ApplyBindData>();
	if (!state.read) {
		state.read = true;
		ApplyState apply;
		Initialize(context, bind, apply);
		auto &session = *apply.session;
		for (int32_t renumbered = 0;;) {
			try {
				// One transaction, never committed: the tables as one state of the lake, and nothing of it kept.
				session.Begin();
				apply.registry = ReadRegistry(session, bind.lake);
				bool named = true;	// it starts no import
				RequireUsableRegistry(session, bind, apply.registry, named);
				std::vector<TableComparison> tables;
				try {
					tables = CompareTables(session, bind, apply);
				} catch (std::exception &e) {
					if (ErrorData(e).Type() == ExceptionType::INTERRUPT) {
						throw;
					}
					// A number that names no version any more, or another's: compared again, not an error of a table.
					session.Rollback();
					RequireSameNumbers(session, bind, apply);
					throw;
				}
				RequireSameNumbers(session, bind, apply);
				session.Rollback();
				for (const auto &t : tables) {
					state.rows.push_back(t.Row());
				}
				break;
			} catch (VersionsRenumbered &) {
				session.Rollback();
				if (++renumbered > 10) {
					throw InvalidInputException(
						"%s: the source's versions were renumbered while its tables were compared (a refresh in "
						"another connection); try again",
						COMPARE);
				}
				apply.versions = ReadVersions(session, bind.source, apply.version_rows);
			}
		}
	}
	idx_t count = 0;
	while (state.next < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &row = state.rows[state.next++];
		for (idx_t c = 0; c < row.size(); c++) {
			output.data[c].SetValue(count, row[c]);
		}
		count++;
	}
	output.SetChildCardinality(count);
}

// mssql_backup_cleanup_old_files(lake, older_than := | cleanup_all := true [, dry_run :=, parent_schema :=]): the
// backup files the import is done with, deleted and listed (PR 3; DuckLake's ducklake_cleanup_old_files is the model).
struct CleanupBindData : public TableFunctionData {
	LakeTarget lake;
	bool dry_run = false;
	bool cleanup_all = false;
	int64_t older_than = 0;	 // microseconds, the server's clock

	bool SupportStatementCache() const override {
		return false;
	}
};

struct CleanupState : public GlobalTableFunctionState {
	bool ran = false;
	std::vector<DoneFile> files;
	idx_t next = 0;
};

unique_ptr<FunctionData> CleanupBind(ClientContext &context, TableFunctionBindInput &input,
									 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto data = make_uniq<CleanupBindData>();
	data->lake.parent = ParentSchemaOf(input, CLEANUP);
	data->lake.catalog = RequireLake(context, CLEANUP, StringArgument(input.inputs[0], CLEANUP, "lake"), false);
	bool older_than = false;
	for (const auto &p : input.named_parameters) {
		if (p.second.IsNull()) {
			// A flag's NULL is not its default, false: dry_run := NULL would delete. One left out arrives as its
			// default, and the others' is NULL.
			if (p.first == "dry_run" || p.first == "cleanup_all") {
				throw InvalidInputException("%s: %s is NULL", CLEANUP, p.first.GetIdentifierName());
			}
			continue;
		}
		if (p.first == "dry_run") {
			data->dry_run = p.second.GetValue<bool>();
		} else if (p.first == "cleanup_all") {
			data->cleanup_all = p.second.GetValue<bool>();
		} else if (p.first == "older_than") {
			// In the session's time zone: what a backup records is its server's clock.
			const auto t = p.second.CastAs(context, LogicalType::TIMESTAMP).GetValue<timestamp_t>();
			if (t == timestamp_t::infinity() || t == timestamp_t::ninfinity()) {
				throw InvalidInputException("%s: older_than := %s is no point in time", CLEANUP, p.second.ToString());
			}
			data->older_than = Timestamp::GetEpochMicroSeconds(t);
			older_than = true;
		}
	}
	if (data->cleanup_all == older_than) {
		throw InvalidInputException(
			"%s: either older_than := a TIMESTAMP (files whose backups finished before it) or cleanup_all := true "
			"must be given%s",
			CLEANUP, older_than ? ", not both" : "");
	}
	if (!data->dry_run && !context.transaction.IsAutoCommit()) {
		throw InvalidInputException(
			"%s: runs outside a transaction (a ROLLBACK brings no file back): end the transaction first, or look with "
			"dry_run := true",
			CLEANUP);
	}
	names.emplace_back("path");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("backup_finish_date");
	return_types.push_back(LogicalType::TIMESTAMP);
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> CleanupInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<CleanupState>();
}

void CleanupExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CleanupState>();
	const auto &bind = input.bind_data->Cast<CleanupBindData>();
	if (!state.ran) {
		state.ran = true;
		ApplySession session(context);
		state.files = FilesDone(context, session, bind.lake, bind.cleanup_all ? nullptr : &bind.older_than, CLEANUP);
		if (!bind.dry_run && !state.files.empty()) {
			state.files = RemoveDone(context, session, state.files, CLEANUP);
		}
	}
	idx_t count = 0;
	while (state.next < state.files.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &file = state.files[state.next++];
		output.data[0].SetValue(count, Value(file.path));
		output.data[1].SetValue(count, Value::TIMESTAMP(timestamp_t(file.finish_micros)));
		count++;
	}
	output.SetChildCardinality(count);
}

void AddParentSchema(TableFunction &function) {
	function.GetSignature().AddKeywordOnly("parent_schema", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
}

void AddApplyParameters(TableFunction &function, bool apply) {
	AddParentSchema(function);
	function.GetSignature().AddKeywordOnly("step", LogicalType::ANY, Value());
	function.GetSignature().AddKeywordOnly("until", LogicalType::ANY, Value());
	function.GetSignature().AddKeywordOnly("tables", LogicalType::ANY, Value());
	function.GetSignature().AddKeywordOnly("schemas", LogicalType::ANY, Value());
	function.GetSignature().AddKeywordOnly("initial_load", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	function.GetSignature().AddKeywordOnly("schema_only", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
	function.GetSignature().AddKeywordOnly("unrecoverable", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	function.GetSignature().AddKeywordOnly("json_type", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	const auto layout = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
	function.GetSignature().AddKeywordOnly("sorting", layout, Value(layout));
	function.GetSignature().AddKeywordOnly("partitioning", layout, Value(layout));
	const auto rule = LogicalType::MAP(
		LogicalType::VARCHAR,
		LogicalType::STRUCT({{"column", LogicalType::VARCHAR}, {"older_than", LogicalType::INTERVAL}}));
	function.GetSignature().AddKeywordOnly("modes", layout, Value(layout));
	function.GetSignature().AddKeywordOnly("retain", rule, Value(rule));
	function.GetSignature().AddKeywordOnly("keep_history", LogicalType::ANY, Value());
	function.GetSignature().AddKeywordOnly("repair", LogicalType::ANY, Value::BOOLEAN(false));
	function.GetSignature().AddKeywordOnly("conflict_retries", LogicalType::BIGINT, Value(LogicalType::BIGINT));
	function.GetSignature().AddKeywordOnly("foreign_writes", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	if (apply) {
		function.GetSignature().AddKeywordOnly("refresh", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
		function.GetSignature().AddKeywordOnly("dry_run", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
	}
}

}  // namespace

void RegisterBackupApplyFunctions(ExtensionLoader &loader) {
	RegisterBackupLakeVariantFunction(loader);
	{
		TableFunctionSet set(APPLY);
		TableFunction f(APPLY, {LogicalType::VARCHAR, LogicalType::VARCHAR}, ApplyExecute, ApplyBind, ApplyInit);
		AddApplyParameters(f, true);
		set.AddFunction(std::move(f));
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "Applies a backup history attached with ATTACH … (TYPE mssql_backup, history true, recovery true) to an "
			 "attached DuckLake, one lake snapshot per source version applied, each step in a transaction of its own "
			 "on a side connection (spec 089). The source's user tables (tables := / schemas := patterns, fixed at "
			 "the first step) are mirrored: a table the lake lacks is made and loaded (initial_load := 'per_table', a "
			 "commit each, or 'atomic'; schema_only := true makes the tables and loads nothing, to set their "
			 "partitions, "
			 "sort and options first, which every step keeps), its rows then moved by key, or by rid in a keyless "
			 "table, a table dropped at "
			 "the source dropped. modes := MAP {'dbo.t': 'accumulate'} keeps every row the source deletes, marked in "
			 "_mssql_deleted_at, and retain := MAP {'dbo.t': {'column': 'created_at', 'older_than': INTERVAL 1 "
			 "YEAR}} those older than that; keep_history := ['dbo.t'] appends every row change of the table to "
			 "dbo.t__history; a table recovery does not cover lags (unrecoverable := 'skip'), is "
			 "applied as the backup copied it until a version recovers it ('as_read') or refuses the step ('strict'). "
			 "The versions after the lake's registry head (schema __mssql_backup), by step := 'each' "
			 "(default), 'latest' or an INTERVAL, up to until := a backup set or a TIMESTAMP; a DuckLake transaction "
			 "conflict, or inlined rows maintenance dropped under the step, is retried (conflict_retries, default 3), "
			 "another writer's change to the registry or an "
			 "imported table refused (foreign_writes := 'refuse' | 'ignore'); repair := ['dbo.t'] applies no version "
			 "and "
			 "puts such tables back to the version they hold. Returns a row per version applied. "
			 "Refused inside a transaction.",
			 {"SELECT * FROM mssql_backup_apply('bk', 'lake')",
			  "SELECT * FROM mssql_backup_apply('bk', 'lake', step := 'latest', tables := ['dbo.*'])",
			  "SELECT * FROM mssql_backup_apply('bk', 'lake', schema_only := true)",
			  "SELECT * FROM mssql_backup_apply('bk', 'lake', repair := ['dbo.orders'])"},
			 {"backup"}});
	}
	{
		TableFunctionSet set(APPLY_PLAN);
		TableFunction f(APPLY_PLAN, {LogicalType::VARCHAR, LogicalType::VARCHAR}, ApplyExecute, ApplyPlanBind,
						ApplyInit);
		AddApplyParameters(f, false);
		set.AddFunction(std::move(f));
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "The statements mssql_backup_apply would run for the next steps, step by step, without running them "
			 "(the source is not refreshed).",
			 {"SELECT * FROM mssql_backup_apply_plan('bk', 'lake')"},
			 {"backup"}});
	}
	{
		TableFunctionSet set(IMPORT_STATUS);
		TableFunction f(IMPORT_STATUS, {LogicalType::VARCHAR}, ImportStatusExecute, ImportStatusBind, ImportStatusInit);
		AddParentSchema(f);
		set.AddFunction(std::move(f));
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "A row per source table the registry of mssql_backup_apply follows in a DuckLake: its lake table, status "
			 "(live / dropped / inactive), mode, key, the backup set it holds (the head's, or its own when it lags "
			 "behind an "
			 "unrecoverable step), whether its rows are as read (unrecoverable := 'as_read') and why, and the oldest "
			 "backup file still needed to go on from there (spec 089 D2, D8).",
			 {"SELECT * FROM mssql_backup_import_status('lake')"},
			 {"backup"}});
	}
	{
		TableFunctionSet set(COMPARE);
		TableFunction f(COMPARE, {LogicalType::VARCHAR, LogicalType::VARCHAR}, CompareExecute, CompareBind,
						CompareInit);
		AddParentSchema(f);
		f.GetSignature().AddKeywordOnly("tables", LogicalType::ANY, Value());
		set.AddFunction(std::move(f));
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "Compares the tables mssql_backup_apply keeps in a DuckLake with the backup, each at the version it "
			 "holds, and writes nothing: a row per table, its status (equal / differs / gone / columns_differ / "
			 "not_compared / not_followed) and how many rows the lake lacks, holds with other values, or has beside "
			 "the backup's -- what repair would add, update and delete. tables := names or patterns (default all); "
			 "each table is read whole.",
			 {"SELECT * FROM mssql_backup_compare('bk', 'lake') WHERE status <> 'equal'",
			  "SELECT * FROM mssql_backup_compare('bk', 'lake', tables := ['dbo.orders', 'sales.*'])"},
			 {"backup"}});
	}
	{
		TableFunctionSet set(CLEANUP);
		TableFunction f(CLEANUP, {LogicalType::VARCHAR}, CleanupExecute, CleanupBind, CleanupInit);
		AddParentSchema(f);
		f.GetSignature().AddKeywordOnly("older_than", LogicalType::TIMESTAMP_TZ, Value(LogicalType::TIMESTAMP_TZ));
		f.GetSignature().AddKeywordOnly("cleanup_all", LogicalType::BOOLEAN, Value::BOOLEAN(false));
		f.GetSignature().AddKeywordOnly("dry_run", LogicalType::BOOLEAN, Value::BOOLEAN(false));
		set.AddFunction(std::move(f));
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "Deletes the backup files mssql_backup_apply is done with, and lists them (dry_run := true lists them "
			 "only): those it applied or passed over that no import of the lake needs to go on -- an import needs the "
			 "last full backup, not copy-only, before the version it holds, and everything after it. older_than := a "
			 "TIMESTAMP (by the backup's finish, the server's clock, compared in the session's time zone) or "
			 "cleanup_all := true, one of them. Whether "
			 "another lake or a RESTORE needs a file is the caller's to know.",
			 {"SELECT * FROM mssql_backup_cleanup_old_files('lake', older_than := now() - INTERVAL 30 DAY, dry_run := "
			  "true)",
			  "CALL mssql_backup_cleanup_old_files('lake', cleanup_all := true)"},
			 {"backup"}});
	}
	{
		TableFunctionSet set(LAKE_SNAPSHOT);
		TableFunction f(LAKE_SNAPSHOT, {LogicalType::VARCHAR, LogicalType::TIMESTAMP}, LakeSnapshotExecute,
						LakeSnapshotBind, LakeSnapshotInit);
		AddParentSchema(f);
		set.AddFunction(std::move(f));
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "The lake snapshot mssql_backup_apply made for the newest source version that finished by a time, for "
			 "AT (VERSION => …); no row when none had.",
			 {"SELECT snapshot_id FROM mssql_backup_lake_snapshot('lake', TIMESTAMP '2026-12-17 10:00')"},
			 {"backup"}});
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
