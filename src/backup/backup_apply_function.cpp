//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_function.cpp
//
// Spec 089 PR 2 (task 8): mssql_backup_apply, mssql_backup_apply_plan, mssql_backup_lake_snapshot. A step runs on the
// side connection (ApplySession) in a transaction of its own and commits one lake snapshot: the registry's rows for
// the versions it applies and passes over, its head row, the commit's message and extra_info. The tables come with
// tasks 9-12. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply.hpp"

#include "backup/backup_apply_registry.hpp"
#include "backup/backup_apply_session.hpp"
#include "backup/backup_apply_steps.hpp"
#include "catalog/backup/mssql_backup_catalog.hpp"
#include "mssql_function_docs.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/transaction/transaction_context.hpp"

#include <chrono>
#include <stdexcept>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr const char *APPLY = "mssql_backup_apply";
constexpr const char *APPLY_PLAN = "mssql_backup_apply_plan";
constexpr const char *LAKE_SNAPSHOT = "mssql_backup_lake_snapshot";

//! The source an apply reads: a backup attached as a catalog. Its name as attached (a name is found whatever its
//! case; the statements and the system functions' filters take the attached one).
std::string RequireSource(ClientContext &context, const char *function, const std::string &name) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		throw InvalidInputException(
			"%s: %s is not a backup attached as a catalog (ATTACH … (TYPE mssql_backup, "
			"history true))",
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
	return db->GetName().GetIdentifierName();
}

std::string StringArgument(const Value &value, const char *function, const char *what) {
	if (value.IsNull()) {
		throw InvalidInputException("%s: the %s is NULL", function, what);
	}
	return value.ToString();
}

//! A JSON string literal.
std::string JsonString(const std::string &text) {
	std::string out = "\"";
	for (const unsigned char c : text) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			if (c < 0x20) {
				char buffer[8];
				snprintf(buffer, sizeof(buffer), "\\u%04x", c);
				out += buffer;
			} else {
				out += static_cast<char>(c);
			}
		}
	}
	return out + "\"";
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

std::string ExtraInfoPrefix(const std::string &backup_set) {
	return "{\"backup_set_guid\":" + JsonString(backup_set);
}

//! The step's commit: its author, a message naming the version, and files-as-base's JSON in extra_info -- Q's
//! mssql_backup_snapshots values (`row`, SnapshotColumns()' order, backup_set_guid first: mssql_backup_lake_snapshot
//! finds a version's commit by that prefix), P and how Q follows it.
std::string CommitMessageSql(const std::string &lake, const SourceVersion &q, const std::vector<Value> &row,
							 const PlannedStep &step) {
	const auto &columns = SnapshotColumns();
	std::string extra = "{";
	for (size_t i = 0; i < columns.size(); i++) {
		extra += (i ? "," : "") + JsonString(columns[i]) + ":" + JsonValue(row[i]);
	}
	extra += ",\"applied_from\":" + (step.p_backup_set.empty() ? std::string("null") : JsonString(step.p_backup_set));
	extra += ",\"transition\":" + JsonString(StepTransitionName(step.transition)) + "}";
	const auto message =
		StringUtil::Format("%s version %lld, backup set %s", q.kind, static_cast<long long>(q.number), q.backup_set);
	return "CALL ducklake_set_commit_message(" + SQLString::ToString(lake) + ", " + SQLString::ToString(APPLY_AUTHOR) +
		   ", " + SQLString::ToString(message) + ", extra_info => " + SQLString::ToString(extra) + ")";
}

//! Another writer's change to the registry (D13): a row written, or its columns changed.
struct ForeignWrite {
	int64_t snapshot = -1;	// -1: seen in the table's columns, not in a snapshot's rows
	std::string author;
	std::string table;
	std::string kind;  // rows / columns
};

//! The writes in the lake snapshots after `from` up to `through` (the step transaction's newest), and the registry's
//! columns as they are now. `from` is the snapshot the last step checked through, not the applier's last commit: a
//! write that committed while that step ran is below its commit and above its check. Snapshots expired since (a
//! CHECKPOINT's expiry) are gone from the log: the range starts at the oldest one left, and what they wrote is not
//! seen.
std::vector<ForeignWrite> RegistryForeignWrites(ApplySession &session, const std::string &lake, int64_t from,
												int64_t through) {
	std::vector<ForeignWrite> writes;
	const auto lake_literal = SQLString::ToString(lake);
	const auto author = SQLString::ToString(APPLY_AUTHOR);
	const auto range =
		" WHERE snapshot_id > " + std::to_string(from) + " AND snapshot_id <= " + std::to_string(through);
	const auto first = session.Query("SELECT min(snapshot_id) FROM ducklake_snapshots(" + lake_literal + ")" + range);
	const bool any = first.size() == 1 && !first[0][0].IsNull();
	if (any) {
		// The registry's schema or a table of it made by another writer: dropped and made again, or another table
		// renamed into it -- its rows and columns may look as the applier left them.
		const auto made = session.Query(
			"SELECT snapshot_id, author, entry FROM (SELECT snapshot_id, author, unnest(list_concat(coalesce("
			"changes['schemas_created'], []), coalesce(changes['tables_created'], []))) AS entry FROM "
			"ducklake_snapshots(" +
			lake_literal + ")" + range + " AND author IS DISTINCT FROM " + author +
			") WHERE entry = " + SQLString::ToString(REGISTRY_SCHEMA) + " OR starts_with(entry, " +
			SQLString::ToString(std::string(REGISTRY_SCHEMA) + ".") + ") ORDER BY 1");
		for (size_t i = 0; i < made.size(); i++) {
			ForeignWrite w;
			w.snapshot = made[i][0].GetValue<int64_t>();
			w.author = made[i][1].IsNull() ? std::string() : made[i][1].ToString();
			w.table = made[i][2].ToString();
			w.kind = "created";
			writes.push_back(std::move(w));
		}
	}
	for (const auto &table : RegistryLayout()) {
		if (any) {
			// The rows ducklake_table_changes lists: a flush or a compaction lists the table and changes no row.
			const auto rows = session.Query(
				"SELECT DISTINCT c.snapshot_id, s.author FROM ducklake_table_changes(" + lake_literal + ", " +
				SQLString::ToString(REGISTRY_SCHEMA) + ", " + SQLString::ToString(table.table) + ", " +
				first[0][0].ToString() + ", " + std::to_string(through) + ") c JOIN ducklake_snapshots(" +
				lake_literal + ") s USING (snapshot_id) WHERE s.author IS DISTINCT FROM " + author + " ORDER BY 1");
			for (size_t i = 0; i < rows.size(); i++) {
				ForeignWrite w;
				w.snapshot = rows[i][0].GetValue<int64_t>();
				w.author = rows[i][1].IsNull() ? std::string() : rows[i][1].ToString();
				w.table = std::string(REGISTRY_SCHEMA) + "." + table.table;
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
				   StringUtil::Replace(described[i][1].ToString(), " ", "") == table.columns[i].second &&
				   described[i][2].ToString() == "YES";
		}
		if (!same) {
			ForeignWrite w;
			w.table = std::string(REGISTRY_SCHEMA) + "." + table.table;
			w.kind = "columns";
			writes.push_back(std::move(w));
		}
	}
	return writes;
}

enum class ForeignPolicy { REFUSE, IGNORE };

struct ApplyBindData : public TableFunctionData {
	std::string source;
	std::string lake;
	StepOptions options;
	bool refresh = true;
	int64_t conflict_retries = 3;
	ForeignPolicy foreign = ForeignPolicy::REFUSE;
	//! mssql_backup_apply_plan, or dry_run := true: the statements, nothing run.
	bool plan_only = false;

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
		{"foreign_snapshots", LogicalType::LIST(LogicalType::BIGINT)},
		{"retries", LogicalType::INTEGER},
		{"duration", LogicalType::INTERVAL}};
	return columns;
}

const vector<std::pair<std::string, LogicalType>> &PlanColumns() {
	static const vector<std::pair<std::string, LogicalType>> columns = {{"step", LogicalType::INTEGER},
																		{"version", LogicalType::BIGINT},
																		{"backup_set_guid", LogicalType::UUID},
																		{"backup_type", LogicalType::VARCHAR},
																		{"transition", LogicalType::VARCHAR},
																		{"applied_from", LogicalType::UUID},
																		{"statement_index", LogicalType::INTEGER},
																		{"statement", LogicalType::VARCHAR}};
	return columns;
}

unique_ptr<FunctionData> BindApply(ClientContext &context, TableFunctionBindInput &input,
								   vector<LogicalType> &return_types, vector<Identifier> &names, bool plan_function) {
	const char *function = plan_function ? APPLY_PLAN : APPLY;
	auto data = make_uniq<ApplyBindData>();
	data->source = StringArgument(input.inputs[0], function, "source");
	data->lake = StringArgument(input.inputs[1], function, "target");
	data->plan_only = plan_function;
	for (const auto &kv : input.named_parameters) {
		const auto name = kv.first.GetIdentifierName();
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
		} else if (name == "dry_run") {
			data->plan_only = data->plan_only || (!kv.second.IsNull() && kv.second.GetValue<bool>());
		}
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
	data->lake = RequireLake(context, function, data->lake, !data->plan_only);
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

//! A step's statements, in order: the registry when it is not there yet, the versions it passes over and the one it
//! applies, the head row, the commit's message.
std::vector<std::string> StepStatements(const ApplyBindData &bind, const ApplyState &state, bool registry,
										bool head_row, const PlannedStep &step,
										const std::vector<int64_t> &foreign_snapshots, int64_t checked_through) {
	std::vector<std::string> statements;
	const auto &q = state.versions[step.q];
	if (!registry) {
		statements = RegistryDdl(bind.lake);
		statements.push_back(ConfigStartSql(bind.lake, q));
	}
	if (!step.skipped.empty()) {
		std::vector<const std::vector<Value> *> rows;
		for (const auto i : step.skipped) {
			rows.push_back(&state.version_rows[i]);
		}
		statements.push_back(InsertImportsSql(bind.lake, rows, "skipped", "", "", {}, -1));
	}
	statements.push_back(InsertImportsSql(bind.lake, {&state.version_rows[step.q]}, "snapshot", step.p_backup_set,
										  StepTransitionName(step.transition), foreign_snapshots, checked_through));
	statements.push_back(HeadSql(bind.lake, q.backup_set, !head_row));
	statements.push_back(CommitMessageSql(bind.lake, q, state.version_rows[step.q], step));
	return statements;
}

//! A registry with a table gone, or none in a lake the applier wrote (dropped, renamed): refused, not made again --
//! every version would be applied from the first.
void RequireUsableRegistry(ApplySession &session, const ApplyBindData &bind, const RegistryState &registry) {
	if (registry.complete) {
		return;
	}
	if (registry.exists) {
		throw InvalidInputException(
			"%s: the lake's registry (schema %s) lacks a table of imports, config: it was "
			"dropped or renamed; put it back, or apply into another lake",
			APPLY, REGISTRY_SCHEMA);
	}
	if (HasApplierSnapshots(session, bind.lake)) {
		throw InvalidInputException(
			"%s: the lake holds snapshots mssql_backup_apply committed, but no registry (schema %s): it was dropped or "
			"renamed. The applier does not make it again over a lake it applied (every version would be applied from "
			"the first); put it back, or apply into another lake",
			APPLY, REGISTRY_SCHEMA);
	}
}

//! A registry follows one database: a version of another (a lake fed from two sources) is refused.
void RequireSameSource(const RegistryState &registry, const SourceVersion &q) {
	if (!registry.source_family.empty() && q.family != registry.source_family) {
		throw InvalidInputException(
			"%s: the lake's registry follows the backups of database %s (family GUID %s); version %lld of the "
			"source is of database %s (family GUID %s)",
			APPLY, registry.source_database, registry.source_family, static_cast<long long>(q.number), q.database_name,
			q.family);
	}
}

//! Nothing to apply: a source holding no version of the registry's database is refused -- another database's backups
//! all older than the head plan no step, and would read as a lake up to date. Not its newest version: a history keeps
//! a database recreated under its name (another family GUID), which a step refuses only once it is planned.
void RequireSourceOfRegistry(const RegistryState &registry, const ApplyState &state) {
	if (registry.source_family.empty() || state.versions.empty()) {
		return;
	}
	for (const auto &v : state.versions) {
		if (v.family == registry.source_family) {
			return;
		}
	}
	RequireSameSource(registry, state.versions.back());
}

void Initialize(ClientContext &context, const ApplyBindData &bind, ApplyState &state) {
	state.session = make_uniq<ApplySession>(context);
	if (bind.refresh && !bind.plan_only) {
		state.session->Query("CALL mssql_backup_refresh(" + SQLString::ToString(bind.source) + ")");
	}
	state.versions = ReadVersions(*state.session, bind.source, state.version_rows);
	state.initialized = true;
}

void PlanExecute(ApplyState &state, const ApplyBindData &bind) {
	state.registry = ReadRegistry(*state.session, bind.lake);
	RequireUsableRegistry(*state.session, bind, state.registry);
	auto steps = Plan(state, bind.options);
	if (steps.empty()) {
		RequireSourceOfRegistry(state.registry, state);
	}
	bool registry = state.registry.complete;
	bool head_row = state.registry.head.applied;
	int32_t number = 0;
	for (const auto &step : steps) {
		const auto &q = state.versions[step.q];
		RequireSameSource(state.registry, q);
		const auto statements = StepStatements(bind, state, registry, head_row, step, {}, -1);
		int32_t index = 0;
		for (const auto &sql : statements) {
			vector<Value> row;
			row.push_back(Value::INTEGER(number + 1));
			row.push_back(Value::BIGINT(q.number));
			row.push_back(Value::UUID(q.backup_set));
			row.push_back(Value(q.kind));
			row.push_back(Value(StepTransitionName(step.transition)));
			row.push_back(step.p_backup_set.empty() ? Value(LogicalType::UUID) : Value::UUID(step.p_backup_set));
			row.push_back(Value::INTEGER(++index));
			row.push_back(Value(sql));
			state.rows.push_back(std::move(row));
		}
		registry = true;
		head_row = true;
		number++;
	}
}

//! Applies the next step, retrying a DuckLake conflict (D13): the registry read again, and the steps planned again
//! from its head -- another applier may have applied this step, or more. A conflict after which the head moved is
//! that progress and spends no retry; conflict_retries bounds the others (a compaction, a flush, an ALTER).
bool ApplyNextStep(const ApplyBindData &bind, ApplyState &state, vector<Value> &row) {
	auto &session = *state.session;
	const auto started = std::chrono::steady_clock::now();
	int32_t retries = 0;
	int64_t spent = 0;
	PlannedStep step;
	std::vector<int64_t> accepted;
	while (true) {
		try {
			// The registry read in the step's own transaction, the lake snapshot it sees: read before BEGIN, another
			// applier's commit in between would go unseen and its step be applied again. Read inside, that commit
			// and this step's both UPDATE the head row: DuckLake refuses the second at COMMIT.
			session.Begin();
			state.registry = ReadRegistry(session, bind.lake);
			RequireUsableRegistry(session, bind, state.registry);
			const auto steps = Plan(state, bind.options);
			if (steps.empty()) {
				RequireSourceOfRegistry(state.registry, state);
				session.Rollback();
				return false;
			}
			step = steps.front();
			const auto &q = state.versions[step.q];
			RequireSameSource(state.registry, q);
			const auto through = LatestSnapshot(session, bind.lake);
			accepted.clear();
			if (state.registry.complete) {
				for (const auto &w :
					 RegistryForeignWrites(session, bind.lake, state.registry.checked_through, through)) {
					if (bind.foreign == ForeignPolicy::REFUSE) {
						if (w.kind == "columns") {
							throw InvalidInputException(
								"%s: the columns of the registry's table %s are not those the applier made: another "
								"writer altered it (spec 089 D13); foreign_writes := 'ignore' accepts it",
								APPLY, w.table);
						}
						throw InvalidInputException(
							"%s: snapshot %lld of the lake (author %s) %s the registry's %s: a foreign write (spec 089 "
							"D13); foreign_writes := 'ignore' accepts it",
							APPLY, static_cast<long long>(w.snapshot), w.author.empty() ? "none" : w.author,
							w.kind == "created" ? "made" : "wrote rows of", w.table);
					}
					if (w.snapshot >= 0) {
						accepted.push_back(w.snapshot);
					}
				}
			}
			for (const auto &sql : StepStatements(bind, state, state.registry.complete, state.registry.head.applied,
												  step, accepted, through)) {
				session.Query(sql);
			}
			session.Commit();
			break;
		} catch (std::exception &e) {
			ErrorData error(e);
			session.Rollback();
			if (!ApplySession::IsConflict(error)) {
				error.Throw();
			}
			// Another applier's commit moved the head: its progress, retried at no cost. Else a retry spent.
			const auto before = state.registry.head.backup_set;
			const auto moved = ReadRegistry(session, bind.lake).head.backup_set != before;
			if (!moved) {
				if (spent >= bind.conflict_retries) {
					error.Throw();
				}
				spent++;
			}
			retries++;
		}
	}
	// Committed: what follows reports the step, and an error here is no reason to apply it again.
	const auto &q = state.versions[step.q];
	const auto made =
		session.Query("SELECT max(snapshot_id) FROM ducklake_snapshots(" + SQLString::ToString(bind.lake) +
					  ") WHERE author = " + SQLString::ToString(APPLY_AUTHOR) + " AND starts_with(commit_extra_info, " +
					  SQLString::ToString(ExtraInfoPrefix(q.backup_set)) + ")");
	const auto elapsed =
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
	vector<Value> foreign;
	for (const auto s : accepted) {
		foreign.push_back(Value::BIGINT(s));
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
		   Value::BIGINT(0),
		   Value::BIGINT(0),
		   Value::BIGINT(0),
		   Value::BIGINT(0),
		   Value::LIST(ListType::GetChildType(ApplyColumns()[12].second), vector<Value>()),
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
			applied = ApplyNextStep(bind, state, row);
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
	std::string lake;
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
	data->lake = StringArgument(input.inputs[0], LAKE_SNAPSHOT, "lake");
	if (input.inputs[1].IsNull()) {
		throw InvalidInputException("%s: the time is NULL", LAKE_SNAPSHOT);
	}
	data->at = input.inputs[1].GetValue<timestamp_t>();
	data->lake = RequireLake(context, LAKE_SNAPSHOT, data->lake, false);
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
									bind.lake, REGISTRY_SCHEMA);
	}
	// The newest version applied by then, then its commit: a commit expired since gives NULL, not an older version's.
	const auto rows = session.Query(
		"SELECT max(s.snapshot_id), v.backup_set_guid, v.backup_type, v.backup_finish_date FROM (SELECT "
		"backup_set_guid, backup_type, backup_finish_date FROM " +
		RegistryTable(bind.lake, "imports") +
		" WHERE role = 'snapshot' AND backup_finish_date <= " + SQLString::ToString(Timestamp::ToString(bind.at)) +
		"::TIMESTAMP ORDER BY backup_finish_date DESC, last_lsn DESC LIMIT 1) v LEFT JOIN ducklake_snapshots(" +
		SQLString::ToString(bind.lake) + ") s ON s.author = " + SQLString::ToString(APPLY_AUTHOR) +
		" AND starts_with(s.commit_extra_info, '{\"backup_set_guid\":\"' || v.backup_set_guid::VARCHAR || '\"') "
		"GROUP BY ALL");
	if (rows.size() == 0) {
		output.SetChildCardinality(0);
		return;
	}
	for (idx_t c = 0; c < rows[0].size(); c++) {
		output.data[c].SetValue(0, rows[0][c]);
	}
	output.SetChildCardinality(1);
}

void AddApplyParameters(TableFunction &function, bool apply) {
	function.GetSignature().AddKeywordOnly("step", LogicalType::ANY, Value());
	function.GetSignature().AddKeywordOnly("until", LogicalType::ANY, Value());
	function.GetSignature().AddKeywordOnly("conflict_retries", LogicalType::BIGINT, Value(LogicalType::BIGINT));
	function.GetSignature().AddKeywordOnly("foreign_writes", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	if (apply) {
		function.GetSignature().AddKeywordOnly("refresh", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
		function.GetSignature().AddKeywordOnly("dry_run", LogicalType::BOOLEAN, Value(LogicalType::BOOLEAN));
	}
}

}  // namespace

void RegisterBackupApplyFunctions(ExtensionLoader &loader) {
	{
		TableFunctionSet set(APPLY);
		TableFunction f(APPLY, {LogicalType::VARCHAR, LogicalType::VARCHAR}, ApplyExecute, ApplyBind, ApplyInit);
		AddApplyParameters(f, true);
		set.AddFunction(std::move(f));
		mssql::RegisterDocumentedFunction(
			loader, std::move(set),
			{{},
			 "Applies a backup history attached with ATTACH … (TYPE mssql_backup, history true) to an attached "
			 "DuckLake, one lake snapshot per source version applied, each step in a transaction of its own on a "
			 "side connection (spec 089). The versions after the lake's registry head (schema __mssql_backup), by "
			 "step := 'each' (default), 'latest' or an INTERVAL, up to until := a backup set or a TIMESTAMP; a "
			 "DuckLake transaction conflict is retried (conflict_retries, default 3), another writer's change to the "
			 "registry refused (foreign_writes := 'refuse' | 'ignore'). Returns a row per version applied. Refused "
			 "inside a transaction. This release writes the registry and the steps; the tables come with spec 089's "
			 "later tasks.",
			 {"SELECT * FROM mssql_backup_apply('bk', 'lake')",
			  "SELECT * FROM mssql_backup_apply('bk', 'lake', step := 'latest')"},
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
		TableFunctionSet set(LAKE_SNAPSHOT);
		set.AddFunction(TableFunction(LAKE_SNAPSHOT, {LogicalType::VARCHAR, LogicalType::TIMESTAMP},
									  LakeSnapshotExecute, LakeSnapshotBind, LakeSnapshotInit));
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
