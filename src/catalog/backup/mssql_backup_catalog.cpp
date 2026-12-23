//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// catalog/backup/mssql_backup_catalog.cpp
//
// Spec 085 task 23 (PR 4b, D1): the catalog of an attached backup, its schema and table entries, its
// transaction manager and TYPE mssql_backup's StorageExtension.
//===----------------------------------------------------------------------===//

#include "catalog/backup/mssql_backup_catalog.hpp"
#include "backup/backup_key_secret.hpp"
#include "duckdb/common/error_data.hpp"

#include "backup/backup_function_common.hpp"

#include "catalog/mssql_catalog_filter.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_macro_catalog_entry.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/storage/table_storage_info.hpp"

#include <set>

namespace duckdb {

using mssql::backup::AttachedBackup;
using mssql::backup::BackupHistory;
using mssql::backup::CatalogTable;

//===----------------------------------------------------------------------===//
// The catalog
//===----------------------------------------------------------------------===//

MSSQLBackupCatalog::MSSQLBackupCatalog(AttachedDatabase &db, std::string name,
									   std::shared_ptr<const BackupHistory> history, mssql::backup::BackupAt default_at,
									   mssql::backup::HistoryVersion default_state,
									   std::shared_ptr<const AttachedBackup> default_backup, Opener opener,
									   Reader reader, mssql::backup::TypeFormOptions form_options)
	: Catalog(db), name_(std::move(name)), opener_(std::move(opener)), reader_(std::move(reader)) {
	form_options_ = std::move(form_options);  // before the first state's tables are built, below
	// The file functions on the catalog's name as its own table functions (DuckLake's `db.snapshots()`),
	// parsed once for every schema of every version.
	std::string literal = "'";
	for (const char c : name_) {
		literal += c;
		if (c == '\'') {
			literal += c;
		}
	}
	literal += "'";
	// Each macro passes its keyword parameters, NULL by default, through to the function.
	struct Macro {
		const char *name;
		const char *function;
		std::vector<const char *> parameters;  // keyword, NULL by default
		std::vector<const char *> positional;  // before them, required
	};
	const std::vector<const char *> versioned{"version", "as_of"};
	const std::vector<Macro> MACROS = {
		{"snapshots", "mssql_backup_snapshots", {}},
		{"refresh", "mssql_backup_refresh", {}},
		{"info", "mssql_backup_info", versioned},
		{"schemas", "mssql_backup_schemas", versioned},
		{"tables", "mssql_backup_tables", versioned},
		{"views", "mssql_backup_views", versioned},
		{"columns", "mssql_backup_columns", versioned},
		{"indexes", "mssql_backup_indexes", versioned},
		{"transactions", "mssql_backup_transactions", versioned},
		{"transaction_records", "mssql_backup_transaction_records", versioned},
		// recovery: NULL takes the ATTACH's option (spec 089 D2). keys: the key each table is matched by (D4).
		// rid_moves: NULL is false (PR 1c).
		{"schema_changes", "mssql_backup_schema_changes", {"start_version", "end_version", "recovery", "keys"}},
		{"changed_tables", "mssql_backup_changed_tables", {"start_version", "end_version", "recovery", "keys"}},
		{"table_changes",
		 "mssql_backup_table_changes",
		 {"start_version", "end_version", "recovery", "rid_moves"},
		 {"schema_name", "table_name"}},
		{"table_insertions",
		 "mssql_backup_table_insertions",
		 {"start_version", "end_version", "recovery", "rid_moves"},
		 {"schema_name", "table_name"}},
		{"table_deletions",
		 "mssql_backup_table_deletions",
		 {"start_version", "end_version", "recovery", "rid_moves"},
		 {"schema_name", "table_name"}}};
	for (const auto &m : MACROS) {
		std::string sql = std::string("FROM ") + m.function + "(" + literal;
		for (const char *parameter : m.positional) {
			sql += std::string(", ") + parameter;
		}
		for (const char *parameter : m.parameters) {
			sql += std::string(", ") + parameter + " := " + parameter;
		}
		sql += ")";
		auto function = make_uniq<TableMacroFunction>(Parser::GetBuiltinParser().ParseSelectNode(sql));
		for (const char *parameter : m.positional) {
			function->parameters.push_back(make_uniq<ColumnRefExpression>(parameter));
		}
		for (const char *parameter : m.parameters) {
			function->parameters.push_back(make_uniq<ColumnRefExpression>(parameter));
			function->default_parameters.insert(Identifier(parameter), ConstantExpression::Null());
		}
		macros_.emplace_back(m.name, std::move(function));
	}
	auto versions = std::make_shared<Versions>();
	versions->history = std::move(history);
	versions->default_version = default_state.number;
	versions->default_state = std::move(default_state);
	const auto &chosen = versions->default_state;
	if (default_at.IsSet()) {
		pinned_ = Identity(*versions->history, chosen);
		if (chosen.IsPoint()) {
			pinned_history_ = versions->history;
			pinned_point_ = chosen;
		}
	}
	states_[StateKey(*versions->history, chosen)] = std::shared_ptr<State>(MakeState(std::move(default_backup)));
	versions_ = std::move(versions);
}

MSSQLBackupCatalog::~MSSQLBackupCatalog() = default;

void MSSQLBackupCatalog::Initialize(bool) {}

static std::string BackupKey(const std::string &set_guid, const std::vector<std::string> &paths,
							 const std::vector<uint64_t> &sizes, const std::vector<std::string> &tags) {
	std::string key = set_guid;
	for (size_t i = 0; i < paths.size(); i++) {
		key += '\x1f' + paths[i] + '\x1e' + std::to_string(sizes[i]) + '\x1e' + tags[i];
	}
	return key;
}

std::string MSSQLBackupCatalog::StateKey(const BackupHistory &history, const mssql::backup::HistoryVersion &version) {
	auto of = [&](size_t i) {
		const auto &b = history.backups[i];
		return BackupKey(b.set.backup_set_guid.ToString(), b.paths, b.sizes, b.version_tags);
	};
	std::string key = of(version.full) + (version.IsDifferential() ? '\x1d' + of(version.diff) : std::string());
	// Spec 090 C1: a log version's path, every step (a log version that ends where its differential base does is
	// another state's key).
	for (const auto log : version.logs) {
		key += '\x1e' + of(log);
	}
	if (version.IsPoint()) {
		key += "\x1cstop=" + version.stop.ToDecimal();	// spec 090 C5
	}
	return key;
}

std::string MSSQLBackupCatalog::StateKey(const AttachedBackup &backup) {
	auto of = [](const mssql::backup::OpenedBackup &opened) {
		const auto &headers = opened.Headers();
		std::vector<std::string> paths, tags;
		std::vector<uint64_t> sizes;
		// The families' files in sequence order, as the history lists them.
		for (const auto &family : headers.families) {
			const auto &key = headers.files[family->file];
			paths.push_back(key.path);
			sizes.push_back(key.size);
			tags.push_back(key.version);
		}
		return BackupKey(headers.Set().backup_set_guid.ToString(), paths, sizes, tags);
	};
	// Spec 090 C2a: a log version's chain, its log backups from the top down to the data version below them, keyed as
	// the history keys it (StateKey above): the data version, then each log backup in path order.
	std::vector<const mssql::backup::OpenedBackup *> logs;
	const mssql::backup::OpenedBackup *data = backup.backup.get();
	while (data->IsLogVersion()) {
		logs.push_back(data);
		data = data->Base().get();
	}
	std::string key = data->Base() ? of(*data->Base()) + '\x1d' + of(*data) : of(*data);
	for (auto it = logs.rbegin(); it != logs.rend(); ++it) {
		key += '\x1e' + of(**it);
	}
	const auto &last = backup.backup->Headers().Set();
	if (!last.whole_last_lsn.IsZero()) {
		key += "\x1cstop=" + last.last_lsn.ToDecimal();	 // spec 090 C5: read to a point in time
	}
	return key;
}

//! Spec 090 C2a: the latest full or differential version -- the default when the latest version, a log version's,
//! cannot be recovered (a TDE database's log, a log not read whole): the catalog is kept, that version refused by name
//! where it is read (review of C2a: the ATTACH itself failed).
static uint64_t LatestDataVersion(const BackupHistory &history) {
	for (auto v = history.versions.rbegin(); v != history.versions.rend(); ++v) {
		if (!v->IsLog()) {
			return v->number;
		}
	}
	return history.versions.back().number;	// none: BuildHistory refuses a history with no full
}

std::string MSSQLBackupCatalog::Identity(const BackupHistory &history, const mssql::backup::HistoryVersion &version) {
	if (version.IsLog()) {
		// The state at a log backup's end, whichever base a refresh finds for it (a differential put in between).
		return "log/" + history.Last(version).set.backup_set_guid.ToString();
	}
	std::string key = history.backups[version.full].set.backup_set_guid.ToString();
	if (version.IsDifferential()) {
		key += "/" + history.backups[version.diff].set.backup_set_guid.ToString();
	}
	return key;
}

std::shared_ptr<const MSSQLBackupCatalog::Versions> MSSQLBackupCatalog::CurrentVersions() const {
	std::lock_guard<std::mutex> guard(lock_);
	return versions_;
}

void MSSQLBackupQueryStates::QueryBegin(ClientContext &) {
	// A lookup outside a query (TableInfo, an appender, the relation API) leaves nothing for the next one.
	std::lock_guard<std::mutex> guard(lock);
	states.clear();
}

void MSSQLBackupQueryStates::QueryEnd(ClientContext &) {
	std::lock_guard<std::mutex> guard(lock);
	states.clear();
}

MSSQLBackupQueryStates &MSSQLBackupQueryStates::For(ClientContext &context) {
	return *context.registered_state->GetOrCreate<MSSQLBackupQueryStates>("mssql_backup_states");
}

std::string MSSQLBackupCatalog::Pin(ClientContext &context, const mssql::backup::BackupAt &at) {
	// PR 3b (review): a version opened now, at a call's bind, is opened as the call says, over the ATTACH's.
	mssql::backup::FileValidationScope validation(at.validate_cache);
	if (!at.key.empty()) {
		BackupAt(&context, at);
		return at.key;
	}
	// One read of the versions: the number resolved, its state held by the query (MSSQLBackupQueryStates)
	// and its key taken from the same versions -- a refresh between two reads could leave the key in none
	// of them (review of #580's merge).
	const auto versions = CurrentVersions();
	const auto chosen = Resolve(versions, &context, at);
	StateOf(&context, *versions, chosen, at.strict_layout);
	return StateKey(*versions->history, chosen);
}

std::shared_ptr<MSSQLBackupCatalog::State> MSSQLBackupCatalog::DefaultState() const {
	std::lock_guard<std::mutex> guard(lock_);
	return states_.at(StateKey(*versions_->history, versions_->default_state));
}

unique_ptr<MSSQLBackupCatalog::State> MSSQLBackupCatalog::MakeState(std::shared_ptr<const AttachedBackup> backup) {
	auto state = make_uniq<State>();
	state->backup = std::move(backup);
	const auto &model = *state->backup->model;
	for (const auto &s : model.schemas) {
		if (!state->backup->WantsSchema(s.name)) {
			continue;
		}
		CreateSchemaInfo info;
		info.SetSchema(Identifier(s.name));
		info.internal = false;
		state->schemas[s.name] = make_uniq<MSSQLBackupSchemaEntry>(*this, info, state->backup);
	}
	if (state->schemas.empty()) {
		// The filters kept no schema: an empty dbo, internal, so the catalog's own functions still answer
		// (`bk.tables()` lists nothing, `bk.snapshots()` the versions; owner, 2026-11-18).
		CreateSchemaInfo info;
		info.SetSchema(Identifier("dbo"));
		info.internal = true;
		state->schemas["dbo"] = make_uniq<MSSQLBackupSchemaEntry>(*this, info, state->backup);
	}
	for (const auto &t : model.tables) {
		auto schema = state->schemas.find(t.schema_name);
		if (schema != state->schemas.end()) {
			schema->second->AddTable(state->backup->DescribedAs(t));
		}
	}
	return state;
}

std::shared_ptr<MSSQLBackupCatalog::State> MSSQLBackupCatalog::StateOf(optional_ptr<ClientContext> context,
																	   const Versions &versions,
																	   const mssql::backup::HistoryVersion &entry,
																	   int8_t call_layout) {
	const auto &history = *versions.history;
	const std::string key = StateKey(history, entry);
	optional_ptr<MSSQLBackupQueryStates> query;
	if (context) {
		query = &MSSQLBackupQueryStates::For(*context);
		std::lock_guard<std::mutex> guard(query->lock);
		auto mine = query->states.find(this);
		if (mine != query->states.end()) {
			auto it = mine->second.find(key);
			if (it != mine->second.end()) {
				return it->second;
			}
		}
	}
	std::shared_ptr<State> found;
	{
		std::lock_guard<std::mutex> guard(lock_);
		auto it = states_.find(key);
		if (it != states_.end()) {
			found = it->second;
		}
	}
	if (!found) {
		if (!context) {
			throw InternalException("%s: version %llu of the backup is first read without a client context", name_,
									(unsigned long long)entry.number);
		}
		std::shared_ptr<State> state(MakeState(opener_(*context, history, entry, call_layout)));
		std::lock_guard<std::mutex> guard(lock_);
		// Spec 090 C5: a point that went from points_ meanwhile (another connection's, a refresh) is the query's alone.
		bool listed = !entry.IsPoint();
		for (const auto &p : points_) {
			listed = listed || p.key == key;
		}
		if (listed) {
			auto &slot = states_[key];
			if (!slot) {
				slot = std::move(state);
			}
			found = slot;
		} else {
			found = std::move(state);
		}
	}
	// The query keeps what it read, once (by key), to its end: a refresh meanwhile drops the state from the
	// catalog only.
	if (query) {
		std::lock_guard<std::mutex> guard(query->lock);
		query->states[this].emplace(key, found);
	}
	return found;
}

mssql::backup::HistoryVersion MSSQLBackupCatalog::Resolve(const std::shared_ptr<const Versions> &versions,
														  optional_ptr<ClientContext> context,
														  const mssql::backup::BackupAt &at) {
	if (!at.IsSet()) {
		return versions->default_state;
	}
	const std::string what = "the backup attached as " + name_;
	const auto &history = *versions->history;
	if (!context) {
		return history.versions[mssql::backup::ResolveVersion(history, context, at, what) - 1];
	}
	// By the time it names in this session: a TIMESTAMPTZ is another in another time zone.
	std::string time;
	if (StringUtil::CIEquals(at.unit, "timestamp")) {
		const auto local = at.value.TryCastAs(*context, LogicalType::TIMESTAMP);
		if (local && !local->IsNull()) {
			time = local->ToString();
		}
	}
	{
		std::lock_guard<std::mutex> guard(lock_);
		if (points_of_ == versions && !time.empty()) {
			for (auto it = points_.begin(); it != points_.end(); ++it) {
				if (it->time == time) {
					Point read = std::move(*it);  // the one read last, now
					points_.erase(it);
					points_.push_back(std::move(read));
					return points_.back().state;
				}
			}
		}
	}
	mssql::backup::HistoryVersion chosen;
	// The search opens files too: as the call says, else as the ATTACH does.
	mssql::backup::FileValidationScope validation(at.validate_cache >= 0 ? at.validate_cache : validate_cache_);
	try {
		chosen = mssql::backup::ResolveState(*context, history, at, what, strict_layout_);
	} catch (mssql::backup::FormatError &e) {
		throw InvalidInputException("%s: %s", what, e.what());
	}
	if (chosen.IsPoint()) {
		std::lock_guard<std::mutex> guard(lock_);
		if (points_of_ == versions || (points_.empty() && versions_ == versions)) {
			points_of_ = versions;
			points_.push_back(Point{time, StateKey(history, chosen), chosen});
			DropOldPoints();
		}
	}
	return chosen;
}

void MSSQLBackupCatalog::DropOldPoints() {
	while (points_.size() > MAX_POINTS) {
		const std::string key = points_.front().key;
		points_.pop_front();
		bool kept = key == StateKey(*versions_->history, versions_->default_state);
		for (const auto &p : points_) {
			kept = kept || p.key == key;
		}
		if (!kept) {
			states_.erase(key);	 // a query that read it keeps it to its end (MSSQLBackupQueryStates)
		}
	}
}

std::shared_ptr<const AttachedBackup> MSSQLBackupCatalog::BackupAt(optional_ptr<ClientContext> context,
																   const mssql::backup::BackupAt &at) {
	mssql::backup::FileValidationScope validation(at.validate_cache);  // PR 3b (review): as Pin
	const auto versions = CurrentVersions();
	if (at.key.empty()) {
		return StateOf(context, *versions, Resolve(versions, context, at), at.strict_layout)->backup;
	}
	// Pinned at bind: the version of that key, wherever it is now among the versions -- one that can be read (a log
	// version has no state until chain mode reads it, and its key is its whole path).
	for (const auto &v : versions->history->versions) {
		if (versions->history->Readable(v) && StateKey(*versions->history, v) == at.key) {
			return StateOf(context, *versions, v, at.strict_layout)->backup;
		}
	}
	// Dropped by a refresh since: still read while the query or the catalog holds its state.
	if (context) {
		auto &query = MSSQLBackupQueryStates::For(*context);
		std::lock_guard<std::mutex> guard(query.lock);
		auto mine = query.states.find(this);
		if (mine != query.states.end()) {
			auto it = mine->second.find(at.key);
			if (it != mine->second.end()) {
				return it->second->backup;
			}
		}
	}
	{
		std::lock_guard<std::mutex> guard(lock_);
		auto it = states_.find(at.key);
		if (it != states_.end()) {
			return it->second->backup;
		}
	}
	// Spec 090 C5: a point in time whose state went for newer ones (a prepared statement run again): opened anew.
	if (context && StringUtil::CIEquals(at.unit, "timestamp")) {
		mssql::backup::HistoryVersion again;
		bool found = false;
		try {
			again = Resolve(versions, context, at);
			found = StateKey(*versions->history, again) == at.key;
		} catch (BinderException &) {
			// No version finished by it any more: named below.
		}
		if (found) {
			return StateOf(context, *versions, again, at.strict_layout)->backup;
		}
	}
	throw InvalidInputException(
		"%s: the version this query was bound to is no longer among the backups' files "
		"(a refresh dropped it): run the query again",
		name_);
}

std::pair<uint64_t, uint64_t> MSSQLBackupCatalog::Refresh(ClientContext &context) {
	if (!reader_) {
		throw InvalidInputException(
			"mssql_backup_refresh: %s was attached without history: ATTACH it with "
			"(TYPE mssql_backup, history true) to take new backups in",
			name_);
	}
	std::lock_guard<std::mutex> one_at_a_time(refresh_lock_);
	const auto before = CurrentVersions();
	auto refreshed = std::make_shared<Versions>();
	refreshed->history = reader_(context, *before->history);
	const auto &versions = refreshed->history->versions;
	refreshed->default_version = refreshed->history->Latest().number;
	refreshed->default_state = refreshed->history->Latest();
	if (!pinned_.empty()) {
		// The version snapshot_version / snapshot_time chose, by its backups, wherever it is now.
		bool found = false;
		if (!pinned_time_.IsNull()) {
			// Spec 090 C5: a snapshot_time the ATTACH's files did not reach: a log backup since may (a WARNING if not).
			mssql::backup::BackupAt at;
			at.unit = "timestamp";
			at.value = pinned_time_;
			mssql::backup::FileValidationScope validation(validate_cache_);
			try {
				refreshed->default_state = mssql::backup::ResolveState(
					context, *refreshed->history, at, "mssql_backup_refresh: " + name_, strict_layout_);
				refreshed->default_version = refreshed->default_state.number;
				found = true;
			} catch (mssql::backup::FormatError &e) {
				throw InvalidInputException("mssql_backup_refresh: %s: %s", name_, e.what());
			} catch (BinderException &) {
				// No version finished by it any more: the latest, named below.
			}
		} else if (pinned_history_) {
			// Spec 090 C5: the point snapshot_time chose, by its backups and the record it stops at.
			mssql::backup::HistoryVersion point;
			if (mssql::backup::CarryPoint(*pinned_history_, pinned_point_, *refreshed->history, point)) {
				refreshed->default_version = point.number;
				refreshed->default_state = std::move(point);
				found = true;
			}
		} else {
			for (const auto &v : versions) {
				if (Identity(*refreshed->history, v) == pinned_) {
					refreshed->default_version = v.number;
					refreshed->default_state = v;
					found = true;
				}
			}
		}
		if (!found) {
			DUCKDB_LOG_WARNING(context,
							   "mssql_backup_refresh: the version %s's snapshot_version / snapshot_time chose is no "
							   "longer among its files: the latest is read without AT",
							   name_);
		}
	}
	// The default version's entries now, so a lookup without AT never opens a backup under the swap -- put in
	// the catalog's states with the versions it publishes: StateOf may answer from the refreshing query's own
	// states without touching the catalog's (a version it read, dropped by another refresh, back since).
	std::shared_ptr<State> default_state;
	try {
		default_state = StateOf(&context, *refreshed, refreshed->default_state);
	} catch (InvalidInputException &e) {
		const auto &latest = refreshed->default_state;
		if (!latest.IsLog() || !pinned_.empty()) {
			throw;
		}
		// Spec 090 C2a: the latest, a log version, cannot be recovered: the latest full or differential instead.
		DUCKDB_LOG_WARNING(
			context,
			"mssql_backup_refresh: %s's latest version, at the end of a log backup, is not read (%s): the "
			"latest full or differential version is read without AT",
			name_, ErrorData(e).RawMessage());
		refreshed->default_version = LatestDataVersion(*refreshed->history);
		refreshed->default_state = versions[refreshed->default_version - 1];
		default_state = StateOf(&context, *refreshed, refreshed->default_state);
	}
	const std::string default_key = StateKey(*refreshed->history, refreshed->default_state);
	{
		// The states of versions the history no longer has go (a rolling archive's oldest files gone); a query
		// that read one keeps it to its end.
		std::set<std::string> kept;
		for (const auto &v : versions) {
			if (refreshed->history->Readable(v)) {	// a log version is read under recovery only
				kept.insert(StateKey(*refreshed->history, v));
			}
		}
		kept.insert(default_key);
		std::lock_guard<std::mutex> guard(lock_);
		points_.clear();  // of the history before: found again in the new one
		points_of_ = nullptr;
		auto &slot = states_[default_key];
		if (!slot) {
			slot = default_state;
		}
		versions_ = refreshed;
		for (auto it = states_.begin(); it != states_.end();) {
			it = kept.count(it->first) ? std::next(it) : states_.erase(it);
		}
	}
	// Every query from the next one reads the new versions, in a transaction or not.
	return {before->history->versions.size(), versions.size()};
}

optional<Identifier> MSSQLBackupCatalog::GetDefaultSchema() const {
	// dbo, as SQL Server resolves a one-part name; the first schema the filter kept when it hid dbo.
	const auto state = DefaultState();
	const auto &schemas = state->schemas;
	if (schemas.empty() || schemas.count("dbo")) {
		return Identifier("dbo");
	}
	return Identifier(schemas.begin()->first);
}

//! The entry of `name` in `entries`: the one spelled so, else the one name that differs only in case
//! (SQL Server's names are case-insensitive under its default collations). None when two do.
template <class T>
static T *FindByName(const std::map<std::string, unique_ptr<T>> &entries, const std::string &name) {
	auto exact = entries.find(name);
	if (exact != entries.end()) {
		return exact->second.get();
	}
	T *found = nullptr;
	for (const auto &e : entries) {
		if (StringUtil::CIEquals(e.first, name)) {
			if (found) {
				return nullptr;
			}
			found = e.second.get();
		}
	}
	return found;
}

optional_ptr<SchemaCatalogEntry> MSSQLBackupCatalog::LookupSchema(CatalogTransaction transaction,
																  const EntryLookupInfo &lookup,
																  OnEntryNotFound if_not_found) {
	// AT (task 24b) reaches the schema's lookup with the entry's: the version's schemas answer.
	const auto at = lookup.GetAtClause();
	// A version this catalog does not have is an error, never a miss, as DuckLake's: DuckDB asks a
	// catalog named explicitly and one of the search path alike, and the error names what versions exist
	// (a search path's catalog ahead of the one meant has the AT read against it too).
	const auto versions = CurrentVersions();
	mssql::backup::BackupAt chosen;
	if (at) {
		chosen.unit = at->Unit().GetIdentifierName();
		chosen.value = at->GetValue();
	}
	// The entry returned lives on in the query's states to its end.
	const auto state = StateOf(transaction.context, *versions, Resolve(versions, transaction.context, chosen));
	auto found = FindByName(state->schemas, lookup.GetEntryName());
	if (!found && if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
		throw CatalogException("Schema '%s' not found in the backup attached as %s", lookup.GetEntryName(), name_);
	}
	return found;
}

void MSSQLBackupCatalog::ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) {
	const auto versions = CurrentVersions();
	const auto state = StateOf(&context, *versions, versions->default_state);
	for (auto &s : state->schemas) {
		callback(*s.second);
	}
}

void MSSQLBackupCatalog::RefuseWrite() const {
	throw PermissionException("%s is a backup attached read-only (TYPE mssql_backup): nothing is written to it", name_);
}

optional_ptr<CatalogEntry> MSSQLBackupCatalog::CreateSchema(CatalogTransaction, CreateSchemaInfo &) {
	RefuseWrite();
}
void MSSQLBackupCatalog::DropSchema(ClientContext &, DropInfo &) {
	RefuseWrite();
}
PhysicalOperator &MSSQLBackupCatalog::PlanCreateTableAs(ClientContext &, PhysicalPlanGenerator &, LogicalCreateTable &,
														PhysicalOperator &) {
	RefuseWrite();
}
PhysicalOperator &MSSQLBackupCatalog::PlanInsert(ClientContext &, PhysicalPlanGenerator &, LogicalInsert &,
												 optional_ptr<PhysicalOperator>) {
	RefuseWrite();
}
PhysicalOperator &MSSQLBackupCatalog::PlanDelete(ClientContext &, PhysicalPlanGenerator &, LogicalDelete &,
												 PhysicalOperator &) {
	RefuseWrite();
}
PhysicalOperator &MSSQLBackupCatalog::PlanUpdate(ClientContext &, PhysicalPlanGenerator &, LogicalUpdate &,
												 PhysicalOperator &) {
	RefuseWrite();
}

DatabaseSize MSSQLBackupCatalog::GetDatabaseSize(ClientContext &) {
	// The default version's files: its full's, and its differential's.
	DatabaseSize size;
	const auto state = DefaultState();
	for (auto backup = state->backup->backup.get(); backup; backup = backup->Base().get()) {
		for (const auto &file : backup->Headers().files) {
			size.bytes += file.size;
		}
	}
	return size;
}

string MSSQLBackupCatalog::GetDBPath() {
	const auto state = DefaultState();
	return state->backup->backup->Headers().files.front().path;
}

//===----------------------------------------------------------------------===//
// Schema entries
//===----------------------------------------------------------------------===//

MSSQLBackupSchemaEntry::MSSQLBackupSchemaEntry(MSSQLBackupCatalog &catalog, CreateSchemaInfo &info,
											   std::shared_ptr<const AttachedBackup> backup)
	: SchemaCatalogEntry(catalog, info), backup_(std::move(backup)) {
	for (const auto &m : catalog.Macros()) {
		CreateMacroInfo macro(CatalogType::TABLE_MACRO_ENTRY);
		macro.SetQualifiedName(QualifiedName({Identifier(name)}, Identifier(m.first)));
		macro.temporary = true;
		macro.internal = true;
		macro.macros.push_back(m.second->Copy());
		functions_[m.first] = make_uniq_base<CatalogEntry, TableMacroCatalogEntry>(catalog, *this, macro);
	}
}

MSSQLBackupCatalog &MSSQLBackupSchemaEntry::BackupCatalog() const {
	return catalog.Cast<MSSQLBackupCatalog>();
}

void MSSQLBackupSchemaEntry::AddTable(const CatalogTable &table) {
	auto columns = mssql::backup::ScanColumnsOf(
		table, mssql::backup::TypeFormsOf(BackupCatalog().FormOptions(), "ATTACH " + BackupCatalog().GetName()));
	CreateTableInfo info;
	info.SetTableName(Identifier(table.name));
	for (size_t i = 0; i < columns.names.size(); i++) {
		info.columns.AddColumn(ColumnDefinition(Identifier(columns.names[i]), columns.types[i]));
	}
	tables_[table.name] = make_uniq<MSSQLBackupTableEntry>(catalog, *this, info, table, std::move(columns));
}

optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::LookupEntry(CatalogTransaction, const EntryLookupInfo &lookup) {
	if (lookup.GetCatalogType() == CatalogType::TABLE_FUNCTION_ENTRY) {
		auto found = functions_.find(StringUtil::Lower(lookup.GetEntryName()));
		return found == functions_.end() ? nullptr : found->second.get();
	}
	if (lookup.GetCatalogType() != CatalogType::TABLE_ENTRY) {
		return nullptr;
	}
	return FindByName(tables_, lookup.GetEntryName());
}

void MSSQLBackupSchemaEntry::Scan(ClientContext &, CatalogType type,
								  const std::function<void(CatalogEntry &)> &callback) {
	Scan(type, callback);
}

void MSSQLBackupSchemaEntry::Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) {
	if (type != CatalogType::TABLE_ENTRY) {
		return;
	}
	for (auto &t : tables_) {
		callback(*t.second);
	}
}

optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateTable(CatalogTransaction, BoundCreateTableInfo &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateFunction(CatalogTransaction, CreateFunctionInfo &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateIndex(CatalogTransaction, CreateIndexInfo &,
															   TableCatalogEntry &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateView(CatalogTransaction, CreateViewInfo &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateSequence(CatalogTransaction, CreateSequenceInfo &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateTableFunction(CatalogTransaction, CreateTableFunctionInfo &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateCopyFunction(CatalogTransaction, CreateCopyFunctionInfo &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreatePragmaFunction(CatalogTransaction,
																		CreatePragmaFunctionInfo &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateCollation(CatalogTransaction, CreateCollationInfo &) {
	BackupCatalog().RefuseWrite();
}
optional_ptr<CatalogEntry> MSSQLBackupSchemaEntry::CreateType(CatalogTransaction, CreateTypeInfo &) {
	BackupCatalog().RefuseWrite();
}
void MSSQLBackupSchemaEntry::Alter(CatalogTransaction, AlterInfo &) {
	BackupCatalog().RefuseWrite();
}
void MSSQLBackupSchemaEntry::DropEntry(ClientContext &, DropInfo &) {
	BackupCatalog().RefuseWrite();
}

//===----------------------------------------------------------------------===//
// Table entries
//===----------------------------------------------------------------------===//

MSSQLBackupTableEntry::MSSQLBackupTableEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info,
											 const CatalogTable &table, mssql::backup::ScanColumns columns)
	: TableCatalogEntry(catalog, schema, info),
	  columns_(info.columns.Copy()),
	  unread_(std::move(columns.unread)),
	  schema_name_(table.schema_name),
	  table_name_(table.name),
	  row_count_(table.row_count_known ? table.row_count : -1) {}

unique_ptr<BaseStatistics> MSSQLBackupTableEntry::GetStatistics(ClientContext &, column_t) {
	return nullptr;
}

TableFunction MSSQLBackupTableEntry::GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) {
	const auto &backup = schema.Cast<MSSQLBackupSchemaEntry>().Backup();
	// The version by its key: a plan run or deserialized after a refresh reads this one.
	return mssql::backup::AttachedScanFunction(
		context, *this, backup, MSSQLBackupCatalog::StateKey(*backup), schema_name_, table_name_,
		ParentCatalog().Cast<MSSQLBackupCatalog>().Fuzzy(), ParentCatalog().Cast<MSSQLBackupCatalog>().Recovery(),
		ParentCatalog().Cast<MSSQLBackupCatalog>().FormOptions(), bind_data);
}

TableStorageInfo MSSQLBackupTableEntry::GetStorageInfo(ClientContext &) {
	TableStorageInfo info;
	if (row_count_ >= 0) {
		info.cardinality = static_cast<idx_t>(row_count_);
	}
	return info;
}

virtual_column_map_t MSSQLBackupTableEntry::GetVirtualColumns() const {
	return mssql::backup::ScanVirtualColumns(unread_);
}

//===----------------------------------------------------------------------===//
// Transactions
//===----------------------------------------------------------------------===//

// Keyed by the transaction, not its context: a context destroyed with a transaction open leaves no key
// behind.
Transaction &MSSQLBackupTransactionManager::StartTransaction(ClientContext &context) {
	auto transaction = make_uniq<MSSQLBackupTransaction>(*this, context);
	auto &result = *transaction;
	std::lock_guard<std::mutex> guard(lock_);
	transactions_[result] = std::move(transaction);
	return result;
}

ErrorData MSSQLBackupTransactionManager::CommitTransaction(ClientContext &, Transaction &transaction) {
	std::lock_guard<std::mutex> guard(lock_);
	transactions_.erase(transaction);
	return ErrorData();
}

void MSSQLBackupTransactionManager::RollbackTransaction(Transaction &transaction) {
	std::lock_guard<std::mutex> guard(lock_);
	transactions_.erase(transaction);
}

//===----------------------------------------------------------------------===//
// ATTACH … (TYPE mssql_backup)
//===----------------------------------------------------------------------===//

//! The attached backup catalogs of this DuckDB instance are found through its DatabaseManager, outside
//! any transaction (a file function's open may run in none); what is found is held by the caller's
//! shared_ptr, so a DETACH meanwhile leaves the statement its backup.
std::shared_ptr<const AttachedBackup> mssql::backup::FindAttachedBackup(ClientContext &context, const std::string &name,
																		const BackupAt &at) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db) {
		return nullptr;
	}
	auto &catalog = db->GetCatalog();
	if (catalog.GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		return nullptr;
	}
	return catalog.Cast<MSSQLBackupCatalog>().BackupAt(context, at);
}

mssql::backup::TypeFormOptions mssql::backup::AttachedTypeFormOptions(ClientContext &context, const std::string &name) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		return TypeFormOptions();
	}
	return db->GetCatalog().Cast<MSSQLBackupCatalog>().FormOptions();
}

bool mssql::backup::AttachedRecovery(ClientContext &context, const std::string &name) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		return false;
	}
	return db->GetCatalog().Cast<MSSQLBackupCatalog>().Recovery();
}

std::string mssql::backup::AttachedFuzzy(ClientContext &context, const std::string &name) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		return std::string();
	}
	return db->GetCatalog().Cast<MSSQLBackupCatalog>().Fuzzy();
}

int8_t mssql::backup::AttachedValidateCache(ClientContext &context, const std::string &name) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		return -1;
	}
	return db->GetCatalog().Cast<MSSQLBackupCatalog>().ValidateCache();
}

bool mssql::backup::AttachedLayout(ClientContext &context, const std::string &name, bool &strict, bool &given) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		return false;
	}
	const auto &catalog = db->GetCatalog().Cast<MSSQLBackupCatalog>();
	strict = catalog.StrictLayout();
	given = catalog.LayoutGiven();
	return true;
}

void mssql::backup::PinAttachedVersion(ClientContext &context, const std::string &name, BackupAt &at) {
	auto db = DatabaseManager::Get(context).GetDatabase(Identifier(name));
	if (!db || db->GetCatalog().GetCatalogType() != MSSQLBackupCatalog::TYPE) {
		return;
	}
	at.key = db->GetCatalog().Cast<MSSQLBackupCatalog>().Pin(context, at);
}

std::string mssql::backup::AttachedStateKey(const BackupHistory &history, uint64_t number) {
	return MSSQLBackupCatalog::StateKey(history, history.versions[number - 1]);
}

namespace {

//! What an ATTACH … (TYPE mssql_backup) was given.
struct BackupAttachOptions {
	// schema_filter / table_filter keep what they match; schema_exclude / table_exclude drop what they
	// match. All regexes as TYPE mssql's: case-insensitive, a partial match.
	std::shared_ptr<MSSQLCatalogFilter> filter = std::make_shared<MSSQLCatalogFilter>();
	std::shared_ptr<MSSQLCatalogFilter> exclude = std::make_shared<MSSQLCatalogFilter>();
	std::vector<std::string> diff;
	std::string fuzzy;							  // D11 (task 27): "" = the setting
	mssql::backup::TypeFormOptions form_options;  // spec 093 T8 / T8c: "" = the default
	bool history_mode = false;
	mssql::backup::BackupAt default_at;
	int8_t strict_layout = -1;	 // spec 097 D2: -1 = the setting mssql_backup_strict_layout, read at ATTACH
	bool recovery = false;		 // spec 090: its tables read in restore mode
	int8_t sweep = -1;			 // spec 097 task 6: -1 = the setting mssql_backup_sweep, read at ATTACH
	int8_t validate_cache = -1;	 // spec 090 C3's speed-ups, PR 3b: -1 = the setting, read at every open
	uint32_t position = 1;		 // spec 101 D1: which backup set of the files
	uint32_t diff_position = 1;	 // spec 101 D3: which backup set of the differential's files
	bool position_given = false, diff_position_given = false;
};

typedef std::function<bool(const std::string &)> WantsSchema;
typedef std::function<bool(const std::string &, const std::string &)> WantsObject;

//! DuckLake's: the version read without AT.
void TakeDefaultVersion(const string &name, const std::string &key, const Value &value, BackupAttachOptions &o) {
	if (o.default_at.IsSet()) {
		throw InvalidInputException(
			"ATTACH %s (TYPE mssql_backup): snapshot_version and snapshot_time name "
			"the default version twice: give one",
			name);
	}
	if (!value.IsNull()) {
		o.default_at.unit = key == "snapshot_version" ? "version" : "timestamp";
		o.default_at.value = value;
	}
}

//! D11 (task 27): what the tables' scans do with one that is not consistent.
void TakeFuzzy(const string &name, const Value &value, BackupAttachOptions &o) {
	if (value.IsNull()) {
		return;
	}
	o.fuzzy = value.ToString();
	mssql::backup::FuzzyMode mode;
	if (!mssql::backup::ParseFuzzyMode(o.fuzzy, mode)) {
		throw InvalidInputException("ATTACH %s (TYPE mssql_backup): fuzzy '%s' is not 'warn', 'error' or 'ignore'",
									name, o.fuzzy);
	}
}

//! Task 24 (D12): a differential laid over the attached full.
void TakeDiff(const Value &value, BackupAttachOptions &o) {
	if (value.IsNull()) {
		return;
	}
	for (auto &path : mssql::backup::PathsOf(value, "ATTACH (TYPE mssql_backup) diff")) {
		o.diff.push_back(path);
	}
}

bool IsFilterOption(const std::string &key) {
	return key == "schema_filter" || key == "table_filter" || key == "schema_exclude" || key == "table_exclude";
}

void TakeFilter(const string &name, const std::string &key, const Value &value, BackupAttachOptions &o) {
	const std::string pattern = value.IsNull() ? std::string() : value.ToString();
	const std::string invalid = MSSQLCatalogFilter::ValidatePattern(pattern);
	if (!invalid.empty()) {
		throw InvalidInputException("ATTACH %s (TYPE mssql_backup): %s: %s", name, key, invalid);
	}
	if (key == "schema_filter") {
		o.filter->SetSchemaFilter(pattern);
	} else if (key == "table_filter") {
		o.filter->SetTableFilter(pattern);
	} else if (key == "schema_exclude") {
		o.exclude->SetSchemaFilter(pattern);
	} else {
		o.exclude->SetTableFilter(pattern);
	}
}

//! A boolean option: a BOOLEAN, or a string (DuckLake's METADATA_PARAMETERS sends one, issue #325) or any other value
//! DuckDB's cast reads as one; else refused naming the option (DuckDB's own cast error names none, review of #724).
bool BooleanOption(const string &name, const std::string &key, const Value &value) {
	const auto result = value.DefaultTryCastAs(LogicalType::BOOLEAN);
	if (!result) {
		throw InvalidInputException(
			"ATTACH %s (TYPE mssql_backup): %s expects a boolean (true/false, yes/no, 1/0), got '%s'", name, key,
			value.ToString());
	}
	return BooleanValue::Get(*result);
}

//! One option taken: false for one that is not an attached backup's.
bool TakeOption(const string &name, const std::string &key, const Value &value, BackupAttachOptions &o) {
	if (key == "history") {
		// Task 24b (DQ-48): every backup the path names, as one catalog's versions.
		o.history_mode = !value.IsNull() && BooleanOption(name, key, value);
	} else if (key == "snapshot_version" || key == "snapshot_time") {
		TakeDefaultVersion(name, key, value, o);
	} else if (key == "fuzzy") {
		TakeFuzzy(name, value, o);
	} else if (key == "recovery") {
		// Spec 090: the tables read as RESTORE ... WITH RECOVERY gives them.
		if (!value.IsNull()) {
			o.recovery = BooleanOption(name, key, value);
		}
	} else if (key == "geometry_as") {
		// Spec 093 T8: TYPE mssql's option, checked now.
		o.form_options.geometry_as =
			value.IsNull() ? std::string()
						   : mssql::backup::GeometryAsGiven(
								 value.ToString(), ("ATTACH " + name + " (TYPE mssql_backup): geometry_as").c_str());
	} else if (key == "json_as") {
		// Spec 086 PR 6: 'json' (the default) or 'variant', checked now.
		o.form_options.json_as =
			value.IsNull() ? std::string()
						   : mssql::backup::JsonAsGiven(value.ToString(),
														("ATTACH " + name + " (TYPE mssql_backup): json_as").c_str());
	} else if (key == "datetime2_7_as") {
		// Spec 093 T8c: TYPE mssql's option, checked now; unset, the setting at ATTACH (below).
		o.form_options.datetime2_7_as =
			value.IsNull() ? std::string()
						   : mssql::backup::Datetime2AsGiven(
								 value.ToString(), ("ATTACH " + name + " (TYPE mssql_backup): datetime2_7_as").c_str());
	} else if (key == "strict_layout") {
		// Spec 097 D2: DQ-41's walk for this catalog's containers, not resync.
		o.strict_layout = value.IsNull() ? -1 : (BooleanOption(name, key, value) ? 1 : 0);
	} else if (key == "sweep") {
		// Spec 097 task 6: the backup's searched passes read whole when it is opened.
		o.sweep = value.IsNull() ? -1 : (BooleanOption(name, key, value) ? 1 : 0);
	} else if (key == "validate_external_file_cache") {
		// Spec 090 C3's speed-ups, PR 3b: DuckDB's per-file option for every file of the catalog, over the setting.
		o.validate_cache = value.IsNull() ? -1 : (BooleanOption(name, key, value) ? 1 : 0);
	} else if (key == "diff") {
		TakeDiff(value, o);
	} else if (key == "position" || key == "diff_position") {
		// Spec 101 D1 / D3: RESTORE's FILE = n, from 1; NULL the first.
		uint32_t n = 1;
		if (!value.IsNull()) {
			const int64_t given = value.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
			if (given < 1 || given > 65535) {
				throw InvalidInputException(
					"ATTACH %s (TYPE mssql_backup): %s %lld: backup sets are numbered from 1 (RESTORE's FILE = n)",
					name, key, (long long)given);
			}
			n = static_cast<uint32_t>(given);
		}
		(key == "position" ? o.position : o.diff_position) = n;
		(key == "position" ? o.position_given : o.diff_position_given) = !value.IsNull();
	} else if (IsFilterOption(key)) {
		TakeFilter(name, key, value, o);
	} else {
		return false;
	}
	return true;
}

BackupAttachOptions ReadAttachOptions(const string &name, AttachOptions &options) {
	BackupAttachOptions o;
	for (auto it = options.options.begin(); it != options.options.end();) {
		if (TakeOption(name, StringUtil::Lower(it->first), it->second, o)) {
			it = options.options.erase(it);
		} else {
			++it;
		}
	}
	// DuckDB hands a storage extension the options it does not know itself: a misspelt one is refused,
	// not ignored.
	for (const auto &option : options.options) {
		throw InvalidInputException(
			"ATTACH %s (TYPE mssql_backup): '%s' is not an option of an attached backup "
			"(schema_filter, table_filter, schema_exclude, table_exclude, diff, history, snapshot_version, "
			"snapshot_time, fuzzy, recovery, geometry_as, datetime2_7_as, json_as, strict_layout, sweep, position, "
			"diff_position)",
			name, option.first);
	}
	return o;
}

//! What the filters keep: nothing set when there is none.
void FiltersOf(const BackupAttachOptions &o, WantsSchema &wants_schema, WantsObject &wants_object) {
	const auto filter = o.filter;
	const auto exclude = o.exclude;
	if (!filter->HasFilters() && !exclude->HasFilters()) {
		return;
	}
	// A name is kept when it matches the filter (or there is none) and not the exclusion; the table
	// filter and exclusion judge views too.
	auto keeps_schema = [filter, exclude](const std::string &schema) {
		return filter->MatchesSchema(schema) && !(exclude->HasSchemaFilter() && exclude->MatchesSchema(schema));
	};
	wants_schema = keeps_schema;
	wants_object = [filter, exclude, keeps_schema](const std::string &schema, const std::string &object) {
		return keeps_schema(schema) && filter->MatchesTable(object) &&
			   !(exclude->HasTableFilter() && exclude->MatchesTable(object));
	};
}

//! The backup attached (a full, or a full and its differential) is a history of its own: the full, and
//! the full with the differential.
std::shared_ptr<BackupHistory> HistoryOfAttached(const AttachedBackup &attached) {
	std::vector<mssql::backup::HistoryFamily> families;
	for (auto backup = attached.backup.get(); backup; backup = backup->Base().get()) {
		const auto &headers = backup->Headers();
		for (const auto &family : headers.families) {
			const auto &key = headers.files[family->file];
			mssql::backup::HistoryFamily f;
			f.path = key.path;
			f.position = headers.position;
			f.size = key.size;
			f.version_tag = key.version;
			f.set = family->set;
			families.push_back(std::move(f));
		}
	}
	return std::make_shared<BackupHistory>(mssql::backup::BuildHistory(std::move(families)));
}

std::shared_ptr<BackupHistory> ReadAttachHistory(ClientContext &context, const string &name, const string &path,
												 bool recovery, int8_t validate_cache) {
	mssql::backup::FileValidationScope validation(validate_cache);
	auto history = std::make_shared<BackupHistory>(mssql::backup::ReadBackupHistory(context, {path}));
	history->logs_readable = recovery;	// spec 090 C2a: log versions read under recovery only
	mssql::backup::LogHistorySkipped(context, "ATTACH " + name + " (TYPE mssql_backup)", *history);
	return history;
}

MSSQLBackupCatalog::Opener OpenerOf(const std::string &catalog_name, const WantsSchema &wants_schema,
									const WantsObject &wants_object, bool strict_layout, bool layout_given,
									bool recovery, bool sweep, int8_t validate_cache) {
	return [catalog_name, wants_schema, wants_object, strict_layout, layout_given, recovery, sweep, validate_cache](
			   ClientContext &c, const BackupHistory &versions, const mssql::backup::HistoryVersion &version,
			   int8_t call_layout) {
		// Spec 097 D2 (review of PR 1): a version opened after the setting turned strict is refused before a page is
		// read, as its tables' scans are, unless the call that opens it said strict_layout := false; a call asking
		// for the other layout likewise. By the values the ATTACH resolved, not through the catalog: an ATTACH OR
		// REPLACE runs this beside the old one.
		mssql::backup::BackupAt call;
		call.strict_layout = call_layout;
		mssql::backup::RequireLayout(c, catalog_name, strict_layout, layout_given, call);
		const auto &full = versions.backups[version.full].paths;
		const std::vector<std::string> over =
			version.IsDifferential() ? versions.backups[version.diff].paths : std::vector<std::string>();
		// Spec 090 C2a: a log version's log backups, in path order, each over the version before it.
		const mssql::backup::LogSteps logs = mssql::backup::LogStepsOf(versions, version);
		try {
			auto opened = mssql::backup::OpenAttachedBackup(
				c, catalog_name, full, wants_schema, wants_object, over, strict_layout, layout_given, recovery, sweep,
				versions.backups[version.full].position,
				version.IsDifferential() ? versions.backups[version.diff].position : 1, logs, validate_cache);
			// The files as the history read them (PR 4b's promise, from the ATTACH or the refresh, not
			// from the version's open).
			mssql::backup::CheckVersionFiles(*opened->backup, versions, version, catalog_name, true);
			return std::shared_ptr<const AttachedBackup>(std::move(opened));
		} catch (mssql::backup::FormatError &e) {
			throw InvalidInputException("%s (TYPE mssql_backup), version %llu: %s", catalog_name,
										(unsigned long long)version.number, e.what());
		}
	};
}

//! mssql_backup_refresh's reader of a history's glob.
MSSQLBackupCatalog::Reader ReaderOf(const std::string &catalog_name, const std::string &path, bool recovery,
									int8_t validate_cache) {
	const std::vector<std::string> paths{path};
	return [paths, catalog_name, recovery, validate_cache](ClientContext &c, const BackupHistory &previous) {
		mssql::backup::FileValidationScope validation(validate_cache);
		try {
			auto read = std::make_shared<BackupHistory>(mssql::backup::ReadBackupHistory(c, paths, &previous));
			read->logs_readable = recovery;
			mssql::backup::LogHistorySkipped(c, catalog_name + " (TYPE mssql_backup)", *read);
			return std::shared_ptr<const BackupHistory>(std::move(read));
		} catch (mssql::backup::FormatError &e) {
			throw InvalidInputException("mssql_backup_refresh: %s: %s", catalog_name, e.what());
		} catch (mssql::backup::MissingBackupKey &e) {
			throw mssql::backup::MissingBackupKey("mssql_backup_refresh: " + catalog_name + ": " +
												  ErrorData(e).RawMessage());
		}
	};
}

}  // namespace

static unique_ptr<Catalog> MSSQLBackupAttach(optional_ptr<StorageExtensionInfo>, ClientContext &context,
											 AttachedDatabase &db, const string &name, AttachInfo &info,
											 AttachOptions &options) {
	BackupAttachOptions o = ReadAttachOptions(name, options);
	if (o.form_options.datetime2_7_as.empty()) {
		// Spec 093 T8c: the setting as TYPE mssql reads it, once per catalog at ATTACH.
		o.form_options.datetime2_7_as = mssql::backup::Datetime2AsSetting(context);
	}
	// Always read-only (D1): DuckDB's own check refuses every write before the catalog sees it.
	db.SetReadOnlyDatabase();

	WantsSchema wants_schema;
	WantsObject wants_object;
	FiltersOf(o, wants_schema, wants_object);
	if (o.history_mode && !o.diff.empty()) {
		throw InvalidInputException(
			"ATTACH %s (TYPE mssql_backup): diff does not go beside history: the history "
			"lays each differential among its files over its own full",
			name);
	}
	if (o.diff.empty() && o.diff_position != 1) {
		throw InvalidInputException(
			"ATTACH %s (TYPE mssql_backup): diff_position names a backup set of the "
			"differential's files: it goes with diff",
			name);
	}
	if (o.history_mode && (o.position != 1 || o.diff_position != 1)) {
		throw InvalidInputException(
			"ATTACH %s (TYPE mssql_backup): position / diff_position do not go beside history: the history "
			"takes every backup set of every file as a backup of its own",
			name);
	}
	const std::string catalog_name = name;
	// Spec 097 D2: the option, else the setting at the ATTACH; every version and refresh of the catalog keeps it.
	mssql::backup::BackupAt layout;
	layout.strict_layout = o.strict_layout;
	const bool strict_layout = mssql::backup::StrictLayoutOf(context, layout);
	// Spec 097 task 6: the option, else the setting at the ATTACH, for every version the catalog opens.
	const bool sweep = o.sweep >= 0 ? o.sweep > 0 : mssql::backup::SweepSetting(context);
	try {
		std::shared_ptr<BackupHistory> history;
		std::shared_ptr<const AttachedBackup> attached;
		if (o.history_mode) {
			history = ReadAttachHistory(context, name, info.path, o.recovery, o.validate_cache);
		} else {
			attached = mssql::backup::OpenAttachedBackup(
				context, name, {info.path}, wants_schema, wants_object, o.diff, strict_layout, o.strict_layout >= 0,
				o.recovery, sweep, o.position, o.diff_position, mssql::backup::LogSteps(), o.validate_cache);
			// Spec 101 (the review of #815): a file of several sets attached with no position named says so.
			const std::string reader = "ATTACH " + name + " (TYPE mssql_backup)";
			const auto &full = attached->backup->Base() ? *attached->backup->Base() : *attached->backup;
			mssql::backup::WarnUnnamedBackupSet(context, full.Headers(), o.position_given, "position", reader);
			if (attached->backup->Base()) {
				mssql::backup::WarnUnnamedBackupSet(context, attached->backup->Headers(), o.diff_position_given,
													"diff_position", reader);
			}
			history = HistoryOfAttached(*attached);
		}
		MSSQLBackupCatalog::Opener opener = OpenerOf(catalog_name, wants_schema, wants_object, strict_layout,
													 o.strict_layout >= 0, o.recovery, sweep, o.validate_cache);
		mssql::backup::HistoryVersion chosen;
		bool inexact = false;
		{
			mssql::backup::FileValidationScope validation(o.validate_cache);
			chosen = mssql::backup::ResolveState(context, *history, o.default_at,
												 "ATTACH " + name + " (TYPE mssql_backup)", strict_layout, &inexact);
		}
		// The backup opened is the default version's only when their files say so (review of #579: under a
		// clock set back, the latest by finish need not be the backup attached).
		if (!attached || MSSQLBackupCatalog::StateKey(*attached) != MSSQLBackupCatalog::StateKey(*history, chosen)) {
			try {
				attached = opener(context, *history, chosen, o.strict_layout);
			} catch (InvalidInputException &e) {
				if (!chosen.IsLog() || o.default_at.IsSet()) {
					throw;
				}
				// Spec 090 C2a: the latest, a log version, cannot be recovered (a TDE database's log, a log not read
				// whole): the ATTACH is kept with the latest full or differential as its default, and that version is
				// refused by name where it is read (review of C2a).
				DUCKDB_LOG_WARNING(
					context,
					"ATTACH %s (TYPE mssql_backup): the latest version, at the end of a log backup, is not "
					"read (%s): the latest full or differential version is the default",
					name, ErrorData(e).RawMessage());
				chosen = history->versions[LatestDataVersion(*history) - 1];
				attached = opener(context, *history, chosen, o.strict_layout);
			}
		}
		MSSQLBackupCatalog::Reader reader;
		if (o.history_mode) {
			reader = ReaderOf(catalog_name, info.path, o.recovery, o.validate_cache);
		}
		auto catalog =
			make_uniq<MSSQLBackupCatalog>(db, catalog_name, std::move(history), o.default_at, std::move(chosen),
										  std::move(attached), std::move(opener), std::move(reader), o.form_options);
		catalog->SetFuzzy(o.fuzzy);
		catalog->SetRecovery(o.recovery);
		catalog->SetLayout(strict_layout, o.strict_layout >= 0);
		catalog->SetValidateCache(o.validate_cache);
		if (inexact) {
			catalog->SetPinnedTime(o.default_at.value.CastAs(context, LogicalType::TIMESTAMP));
		}
		return std::move(catalog);
	} catch (mssql::backup::FormatError &e) {
		throw InvalidInputException("ATTACH %s (TYPE mssql_backup): %s", name, e.what());
	} catch (mssql::backup::MissingBackupKey &e) {
		throw mssql::backup::MissingBackupKey("ATTACH " + name + " (TYPE mssql_backup): " + ErrorData(e).RawMessage());
	}
}

static unique_ptr<TransactionManager> MSSQLBackupTransactionManagerFor(optional_ptr<StorageExtensionInfo>,
																	   AttachedDatabase &db, Catalog &) {
	return make_uniq<MSSQLBackupTransactionManager>(db);
}

void RegisterMSSQLBackupStorageExtension(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	auto storage = make_shared_ptr<StorageExtension>();
	storage->attach = MSSQLBackupAttach;
	storage->create_transaction_manager = MSSQLBackupTransactionManagerFor;
	StorageExtension::Register(config, MSSQLBackupCatalog::TYPE, std::move(storage));
}

}  // namespace duckdb
