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
#include "connection/mssql_settings.hpp"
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
#include "duckdb/transaction/meta_transaction.hpp"

#include <functional>
#include <set>
#include <unordered_set>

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
	std::shared_ptr<State> state(MakeState(std::move(default_backup)));
	if (!state->schemas.empty() && !state->schemas.count("dbo")) {
		default_schema_ = state->schemas.begin()->first;
	}
	states_[StateKey(*versions->history, chosen)] = std::move(state);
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

static std::string PartFiles(const std::vector<uint32_t> &files) {
	std::string text = "files=";
	for (uint32_t file : files) {
		text += std::to_string(file) + ",";
	}
	return text;
}

std::string MSSQLBackupCatalog::StateKey(const BackupHistory &history, const mssql::backup::HistoryVersion &version) {
	auto key_of = [](const mssql::backup::HistoryBackup &b) {
		return BackupKey(b.set.backup_set_guid.ToString(), b.paths, b.sizes, b.version_tags);
	};
	auto of = [&](size_t i) { return key_of(history.backups[i]); };
	std::string key = of(version.full) + (version.IsDifferential() ? '\x1d' + of(version.diff) : std::string());
	for (const auto &part : version.parts) {
		// Spec 101 E12: the backups that supply its files, and which.
		key += '\x1c' + key_of(*part.full) + (part.diff ? '\x1d' + key_of(*part.diff) : std::string());
		key += PartFiles(part.files);
	}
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
	for (const auto &part : data->Parts()) {
		const auto &supplier = *part.backup;
		key += '\x1c' + (supplier.Base() ? of(*supplier.Base()) + '\x1d' + of(supplier) : of(supplier));
		key += PartFiles(part.files);
	}
	for (auto it = logs.rbegin(); it != logs.rend(); ++it) {
		key += '\x1e' + of(**it);
	}
	const auto &last = backup.backup->Headers().Set();
	if (!last.whole_last_lsn.IsZero()) {
		key += "\x1cstop=" + last.last_lsn.ToDecimal();	 // spec 090 C5: read to a point in time
	}
	return key;
}

//! The versions to try in turn when version `below`, the latest, does not read: the next few below it; the one whose
//! key is `was` (the default until now, open already; empty: none); then the fulls and differentials, newest first. Not
//! every log version: each past a log that does not read would be recovered up to it.
static std::vector<uint64_t> VersionsBelow(const BackupHistory &history, uint64_t below, const std::string &was) {
	std::vector<uint64_t> order;
	std::set<uint64_t> listed;
	auto add = [&](uint64_t n) {
		if (listed.insert(n).second) {
			order.push_back(n);
		}
	};
	constexpr size_t NEXT = 4;
	for (uint64_t n = below - 1; n > 0 && order.size() < NEXT; n--) {
		if (history.Readable(history.versions[n - 1])) {
			add(n);
		}
	}
	for (const auto &v : history.versions) {
		if (!was.empty() && history.Readable(v) && MSSQLBackupCatalog::StateKey(history, v) == was) {
			add(v.number);
		}
	}
	for (uint64_t n = below - 1; n > 0; n--) {
		if (!history.versions[n - 1].IsLog()) {
			add(n);
		}
	}
	return order;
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

optional_ptr<MSSQLBackupTransaction> MSSQLBackupCatalog::TransactionOf(optional_ptr<ClientContext> context) {
	if (!context || !context->transaction.HasActiveTransaction()) {
		return nullptr;
	}
	auto &meta = MetaTransaction::Get(*context);
	auto &db = GetAttached();
	if (auto mine = meta.TryGetTransaction(db)) {
		return &mine->Cast<MSSQLBackupTransaction>();
	}
	const auto named = meta.GetReferencedDatabase(db.GetName());
	if (named && named.get() != &db) {
		return nullptr;	 // DuckDB lets a transaction use one database of a name
	}
	return &meta.GetTransaction(db).Cast<MSSQLBackupTransaction>();
}

std::shared_ptr<const MSSQLBackupCatalog::Versions> MSSQLBackupCatalog::VersionsOf(
	optional_ptr<ClientContext> context) {
	auto transaction = TransactionOf(context);
	if (!transaction) {
		return CurrentVersions();
	}
	std::lock_guard<std::recursive_mutex> guard(transaction->lock);
	if (!transaction->versions) {
		transaction->versions = CurrentVersions();	// what the check itself looks up, if anything
		CheckIfDue(*context);
		transaction->versions = CurrentVersions();
	}
	return transaction->versions;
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
	const auto versions = VersionsOf(context);
	const auto chosen = Resolve(versions, &context, at);
	StateOf(&context, *versions, chosen, at.strict_layout);
	return StateKey(*versions->history, chosen);
}

void MSSQLBackupCatalog::DropIdle(ClientContext &context, int64_t ttl) {
	std::vector<std::shared_ptr<State>> dropped;  // let go outside the lock
	{
		std::lock_guard<std::mutex> guard(lock_);
		const auto now = std::chrono::steady_clock::now();
		const std::string kept = StateKey(*versions_->history, versions_->default_state);
		for (auto it = states_.begin(); it != states_.end();) {
			// One held by a query or a transaction stays: another would only build it again beside it.
			const auto unread = std::chrono::duration_cast<std::chrono::seconds>(now - it->second->touched).count();
			const bool idle = it->first != kept && it->second.use_count() == 1 && unread >= ttl;
			if (idle) {
				dropped.push_back(std::move(it->second));
			}
			it = idle ? states_.erase(it) : std::next(it);
		}
	}
	if (!dropped.empty()) {
		DUCKDB_LOG_INFO(context, "%s: the catalogs of %llu versions not read for %lld seconds let go", name_,
						(unsigned long long)dropped.size(), (long long)ttl);
	}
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
	auto transaction = TransactionOf(context);
	if (transaction) {
		std::lock_guard<std::recursive_mutex> guard(transaction->lock);
		auto it = transaction->states.find(key);
		if (it != transaction->states.end()) {
			found = it->second;
		}
	}
	if (!found) {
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
		// Spec 090 C5: a point that went from points_ meanwhile (another connection's, a refresh) is the query's alone;
		// C6: a version the catalog has no more, its transaction's.
		bool listed = versions_.get() == &versions && !entry.IsPoint();
		if (!listed && !entry.IsPoint()) {
			for (const auto &v : versions_->history->versions) {
				listed = listed || (versions_->history->Readable(v) && StateKey(*versions_->history, v) == key);
			}
		}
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
	{
		std::lock_guard<std::mutex> guard(lock_);
		found->touched = std::chrono::steady_clock::now();
	}
	// The query keeps what it read, once (by key), to its end, and its transaction to its own: a refresh meanwhile
	// drops the state from the catalog only.
	if (transaction && (!entry.IsPoint() || key == StateKey(history, versions.default_state))) {
		std::lock_guard<std::recursive_mutex> guard(transaction->lock);
		transaction->states.emplace(key, found);
	}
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
		if (history.logs_readable && StringUtil::CIEquals(at.unit, "timestamp")) {
			// Its log is searched for the time, which takes a context: refused, not read as another state (review of
			// #901).
			throw InvalidInputException("%s: a point in time is read within a query only", what);
		}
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
	const auto versions = VersionsOf(context);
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
	// Dropped by a refresh since: still read while the query, its transaction or the catalog holds its state.
	if (auto transaction = TransactionOf(context)) {
		std::lock_guard<std::recursive_mutex> guard(transaction->lock);
		auto it = transaction->states.find(at.key);
		if (it != transaction->states.end()) {
			return it->second->backup;
		}
	}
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
			it->second->touched = std::chrono::steady_clock::now();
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
	std::pair<uint64_t, uint64_t> counts;
	{
		// The transaction has versions before the lock is taken: a lookup of this catalog under it never checks.
		VersionsOf(context);
		std::lock_guard<std::mutex> one_at_a_time(refresh_lock_);
		counts = ReadAgain(context, false);
	}
	if (auto transaction = TransactionOf(context)) {
		std::lock_guard<std::recursive_mutex> guard(transaction->lock);
		transaction->versions = CurrentVersions();	// its own act: its next statement reads it
	}
	return counts;
}

//! Whether two histories read the same sets from the same files.
static bool SameFiles(const BackupHistory &a, const BackupHistory &b) {
	return a.families.size() == b.families.size() &&
		   std::equal(a.families.begin(), a.families.end(), b.families.begin(),
					  [](const mssql::backup::HistoryFamily &x, const mssql::backup::HistoryFamily &y) {
						  return x.path == y.path && x.position == y.position && x.size == y.size &&
								 x.version_tag == y.version_tag &&
								 x.set.backup_set_guid.bytes == y.set.backup_set_guid.bytes;
					  });
}

//! The versions of `before` that `after` holds under other numbers, a run of one shift at a time ("2-30 are now 1-29"),
//! the first few runs; empty when none moved.
static std::string MovedNumbers(const BackupHistory &before, const BackupHistory &after) {
	std::map<std::string, uint64_t> now;
	for (const auto &v : after.versions) {
		now.emplace(MSSQLBackupCatalog::Identity(after, v), v.number);
	}
	struct Run {
		uint64_t from, to, count;
	};
	std::vector<Run> runs;
	for (const auto &v : before.versions) {
		auto it = now.find(MSSQLBackupCatalog::Identity(before, v));
		if (it == now.end() || it->second == v.number) {
			continue;
		}
		if (!runs.empty() && runs.back().from + runs.back().count == v.number &&
			runs.back().to + runs.back().count == it->second) {
			runs.back().count++;
		} else {
			runs.push_back({v.number, it->second, 1});
		}
	}
	auto range = [](uint64_t first, uint64_t count) {
		return std::to_string(first) + (count > 1 ? "-" + std::to_string(first + count - 1) : std::string());
	};
	constexpr size_t NAMED = 3;
	std::string text;
	for (size_t i = 0; i < runs.size() && i < NAMED; i++) {
		text += (i ? ", " : "") + range(runs[i].from, runs[i].count) + (runs[i].count > 1 ? " are now " : " is now ") +
				range(runs[i].to, runs[i].count);
	}
	return text + (runs.size() > NAMED ? ", and others" : "");
}

bool MSSQLBackupCatalog::CheckDue(int64_t ttl) const {
	std::lock_guard<std::mutex> guard(lock_);
	// In seconds: a TTL of any size compares (as nanoseconds one past 292 years overflows).
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - checked_).count() >= ttl;
}

void MSSQLBackupCatalog::CheckIfDue(ClientContext &context) {
	if (!reader_) {
		return;
	}
	const int64_t ttl = cache_ttl_ >= 0 ? cache_ttl_ : MSSQLSettingInt(context, "mssql_backup_cache_ttl");
	if (ttl <= 0 || !CheckDue(ttl)) {
		return;
	}
	// Someone is reading the files already: the versions before are read meanwhile.
	std::unique_lock<std::mutex> one_at_a_time(refresh_lock_, std::try_to_lock);
	if (!one_at_a_time.owns_lock() || !CheckDue(ttl)) {
		return;
	}
	try {
		ReadAgain(context, true);
		DropIdle(context, ttl);	 // not while the files are out of reach: nothing could be built again
	} catch (std::exception &e) {
		const ErrorData error(e);
		if (error.Type() == ExceptionType::INTERRUPT || error.Type() == ExceptionType::INTERNAL ||
			error.Type() == ExceptionType::FATAL) {
			throw;
		}
		if (error.RawMessage() != failed_check_) {
			failed_check_ = error.RawMessage();
			DUCKDB_LOG_WARNING(
				context,
				"%s (TYPE mssql_backup): its files could not be checked for new backups, so its versions "
				"stay as they were read before: %s",
				name_, failed_check_);
		}
		std::lock_guard<std::mutex> guard(lock_);
		checked_ = std::chrono::steady_clock::now();  // tried again once the TTL has passed
	}
}

std::shared_ptr<MSSQLBackupCatalog::State> MSSQLBackupCatalog::NewestReadable(ClientContext &context,
																			  Versions &refreshed,
																			  const Versions &before) {
	const auto &history = *refreshed.history;
	for (const uint64_t n :
		 VersionsBelow(history, refreshed.default_version, StateKey(*before.history, before.default_state))) {
		try {
			auto state = StateOf(&context, refreshed, history.versions[n - 1]);
			refreshed.default_version = n;
			refreshed.default_state = history.versions[n - 1];
			return state;
		} catch (InvalidInputException &) {
			// Not this one either.
		}
	}
	return nullptr;
}

std::pair<uint64_t, uint64_t> MSSQLBackupCatalog::ReadAgain(ClientContext &context, bool automatic) {
	const std::string act = automatic ? "the check for new backups" : "mssql_backup_refresh";
	const auto before = CurrentVersions();
	auto refreshed = std::make_shared<Versions>();
	refreshed->history = reader_(context, last_read_ ? *last_read_ : *before->history, automatic);
	// The latest version did not read last time: tried again though no file changed -- a key's secret may be back, a
	// store reached --, at fewer and fewer checks, as a damaged log is recovered up to its damage each time.
	const bool again = unread_checks_ > 0 && --unread_checks_ == 0;
	const bool unchanged = SameFiles(*refreshed->history, *before->history);
	// The files of the last read, none of whose versions was: not opened again at every check either.
	const bool failed = !unchanged && unread_checks_ > 0 && last_read_ && SameFiles(*refreshed->history, *last_read_);
	if (automatic && !again && (unchanged || failed)) {
		last_read_ = refreshed->history;
		if (unchanged) {
			failed_check_.clear();
		}
		DUCKDB_LOG_INFO(context, "%s: %s: %s", act, name_,
						unchanged ? "nothing changed" : "its files are those that did not read, tried again later");
		std::lock_guard<std::mutex> guard(lock_);
		checked_ = std::chrono::steady_clock::now();
		return {before->history->versions.size(), before->history->versions.size()};
	}
	// Kept also when what follows fails: its sightings, and what it named as left out, are the next check's.
	last_read_ = refreshed->history;
	// An interrupt, or a store that fails for now, says nothing of the files: tried again at the next check.
	unread_checks_ = 1;
	const auto &versions = refreshed->history->versions;
	refreshed->default_version = refreshed->history->Latest().number;
	refreshed->default_state = refreshed->history->Latest();
	bool chosen = false;   // the default is what snapshot_version / snapshot_time chose
	bool reached = true;   // but a snapshot_time the files do not reach, whose state is the latest so far
	bool settled = false;  // the files now reach snapshot_time: its state is kept by its backups from here on
	if (!pinned_.empty()) {
		// The version snapshot_version / snapshot_time chose, by its backups, wherever it is now.
		bool found = false;
		if (!pinned_time_.IsNull()) {
			// Spec 090 C5: a snapshot_time the ATTACH's files did not reach: a log backup since may (a WARNING if not).
			mssql::backup::BackupAt at;
			at.unit = "timestamp";
			at.value = pinned_time_;
			mssql::backup::FileValidationScope validation(validate_cache_);
			bool inexact = false;
			try {
				refreshed->default_state = mssql::backup::ResolveState(context, *refreshed->history, at,
																	   act + ": " + name_, strict_layout_, &inexact);
				settled = !inexact;
				reached = settled;
				refreshed->default_version = refreshed->default_state.number;
				found = true;
			} catch (mssql::backup::FormatError &e) {
				throw InvalidInputException("%s: %s: %s", act, name_, e.what());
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
		if (!found && !(automatic && pinned_lost_)) {
			DUCKDB_LOG_WARNING(context,
							   "%s: the version %s's snapshot_version / snapshot_time chose is no "
							   "longer among its files: the latest is read without AT",
							   act, name_);
		}
		pinned_lost_ = !found;
		chosen = found && reached;
	}
	// The default version's entries now, so a lookup without AT never opens a backup under the swap -- put in
	// the catalog's states with the versions it publishes: StateOf may answer from the refreshing query's own
	// states without touching the catalog's (a version it read, dropped by another refresh, back since).
	std::shared_ptr<State> default_state;
	int64_t next_try = 0;  // checks until the latest is tried again; none when it reads
	try {
		default_state = StateOf(&context, *refreshed, refreshed->default_state);
	} catch (InvalidInputException &e) {
		constexpr int64_t MAX_GAP = 16;
		const bool keyless = dynamic_cast<mssql::backup::MissingBackupKey *>(&e) != nullptr;  // told at its open
		unread_gap_ = keyless || !again ? 1 : std::min(unread_gap_ * 2, MAX_GAP);
		if (chosen) {
			throw;
		}
		// The latest does not read -- a log that cannot be recovered (spec 090 C2a), a damaged backup --: the newest
		// version that does, so that one bad file neither hides the others nor takes the default back past them.
		const uint64_t latest = refreshed->default_version;
		default_state = NewestReadable(context, *refreshed, *before);
		if (!default_state) {
			unread_checks_ = unread_gap_;
			DUCKDB_LOG_INFO(context,
							"%s: %s: none of its versions is read: its files as they are now are tried again %s", act,
							name_,
							unread_checks_ > 1 ? "in " + std::to_string(unread_checks_) + " checks"
											   : std::string("at the next check"));
			throw;
		}
		const std::string message = StringUtil::Format(
			"%s: the latest version, %llu, is not read (%s): version %llu, the newest found that is, is read without "
			"AT",
			name_, latest, ErrorData(e).RawMessage(), refreshed->default_version);
		if (!automatic || message != unread_latest_) {
			DUCKDB_LOG_WARNING(context, "%s: %s", act, message);
		}
		unread_latest_ = message;
		next_try = unread_gap_;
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
		checked_ = std::chrono::steady_clock::now();
		for (auto it = states_.begin(); it != states_.end();) {
			it = kept.count(it->first) ? std::next(it) : states_.erase(it);
		}
	}
	unread_checks_ = next_try;
	failed_check_.clear();
	if (automatic) {
		DUCKDB_LOG_INFO(context, "%s: %s has %llu versions now, %llu before", act, name_,
						(unsigned long long)versions.size(), (unsigned long long)before->history->versions.size());
		const std::string moved = MovedNumbers(*before->history, *refreshed->history);
		if (!moved.empty()) {
			DUCKDB_LOG_WARNING(
				context,
				"%s: %s's files changed, and versions it kept have other numbers: %s. A number is a "
				"version's place among the files there now: AT (TIMESTAMP => ...) does not depend on it, "
				"and snapshots() lists each version's backup_set_guid",
				act, name_, moved);
		}
	}
	if (settled) {
		pinned_time_ = Value();
		pinned_ = Identity(*refreshed->history, refreshed->default_state);
		pinned_history_ = refreshed->default_state.IsPoint() ? refreshed->history : nullptr;
		pinned_point_ = refreshed->default_state;
	}
	// Every transaction from the next one reads the new versions.
	return {before->history->versions.size(), versions.size()};
}

optional<Identifier> MSSQLBackupCatalog::GetDefaultSchema() const {
	return Identifier(default_schema_);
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
	const auto versions = VersionsOf(transaction.context);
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
	const auto versions = VersionsOf(context);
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

DatabaseSize MSSQLBackupCatalog::GetDatabaseSize(ClientContext &context) {
	// The default version's files: its full's, and its differential's, and those of the backups that supply files to
	// it.
	DatabaseSize size;
	const auto versions = VersionsOf(context);
	const auto state = StateOf(&context, *versions, versions->default_state);
	// By path: with the cache off a full that is one part and another's base is opened twice.
	std::unordered_set<std::string> counted;
	std::function<void(const mssql::backup::OpenedBackup *)> add = [&](const mssql::backup::OpenedBackup *backup) {
		for (; backup; backup = backup->Base().get()) {
			for (const auto &file : backup->Headers().files) {
				if (counted.insert(file.path).second) {
					size.bytes += file.size;
				}
			}
			for (const auto &part : backup->Parts()) {
				add(part.backup.get());
			}
		}
	};
	add(state->backup->backup.get());
	return size;
}

string MSSQLBackupCatalog::GetDBPath() {
	const auto versions = CurrentVersions();
	return versions->history->Last(versions->default_state).paths.front();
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
	int64_t cache_ttl = -1;		 // spec 090 C6: -1 = the setting mssql_backup_cache_ttl, read at every transaction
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

//! A number of seconds, 0 or more (a string too, as BooleanOption's).
int64_t SecondsOption(const string &name, const std::string &key, const Value &value) {
	const auto result = value.DefaultTryCastAs(LogicalType::BIGINT);
	if (!result || BigIntValue::Get(*result) < 0) {
		throw InvalidInputException(
			"ATTACH %s (TYPE mssql_backup): %s expects a number of seconds, 0 or more, got '%s'", name, key,
			value.ToString());
	}
	return BigIntValue::Get(*result);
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
	} else if (key == "cache_ttl") {
		// Spec 090 C6: how long the history is read before its files are looked at again; 0 never.
		o.cache_ttl = value.IsNull() ? -1 : SecondsOption(name, key, value);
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
			"snapshot_time, cache_ttl, fuzzy, recovery, geometry_as, datetime2_7_as, json_as, strict_layout, sweep, "
			"validate_external_file_cache, position, diff_position)",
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
				version.IsDifferential() ? versions.backups[version.diff].position : 1, logs, validate_cache,
				mssql::backup::PartsOf(version));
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

//! The reader of a history's glob for mssql_backup_refresh and the automatic checks.
MSSQLBackupCatalog::Reader ReaderOf(const std::string &catalog_name, const std::string &path, bool recovery,
									int8_t validate_cache) {
	const std::vector<std::string> paths{path};
	return [paths, catalog_name, recovery, validate_cache](ClientContext &c, const BackupHistory &previous,
														   bool automatic) {
		mssql::backup::FileValidationScope validation(validate_cache);
		const std::string act = automatic ? "the check for new backups" : "mssql_backup_refresh";
		try {
			auto read =
				std::make_shared<BackupHistory>(mssql::backup::ReadBackupHistory(c, paths, &previous, automatic));
			read->logs_readable = recovery;
			mssql::backup::LogHistorySkipped(c, catalog_name + " (TYPE mssql_backup)", *read,
											 automatic ? &previous : nullptr);
			return std::shared_ptr<const BackupHistory>(std::move(read));
		} catch (mssql::backup::FormatError &e) {
			throw InvalidInputException("%s: %s: %s", act, catalog_name, e.what());
		} catch (mssql::backup::MissingBackupKey &e) {
			throw mssql::backup::MissingBackupKey(act + ": " + catalog_name + ": " + ErrorData(e).RawMessage());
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
	if (!o.history_mode && o.cache_ttl >= 0) {
		throw InvalidInputException(
			"ATTACH %s (TYPE mssql_backup): cache_ttl goes with history: a backup attached without it is one version, "
			"its files never looked for again",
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
		bool unread = false;  // the latest version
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
				if (!o.history_mode || o.default_at.IsSet()) {
					throw;
				}
				// Spec 090 C2a, C6: the latest cannot be read (a log not read whole, a damaged backup): the ATTACH is
				// kept with the newest version found that can as its default, as a check keeps it, and the latest is
				// refused by name where it is read.
				const uint64_t latest = chosen.number;
				attached = nullptr;
				for (const uint64_t n : VersionsBelow(*history, latest, std::string())) {
					try {
						attached = opener(context, *history, history->versions[n - 1], o.strict_layout);
						chosen = history->versions[n - 1];
						break;
					} catch (InvalidInputException &) {
						// Not this one either.
					}
				}
				if (!attached) {
					throw;
				}
				DUCKDB_LOG_WARNING(context,
								   "ATTACH %s (TYPE mssql_backup): the latest version, %llu, is not read (%s): version "
								   "%llu, the newest found that is, is the default",
								   name, (unsigned long long)latest, ErrorData(e).RawMessage(),
								   (unsigned long long)chosen.number);
				unread = true;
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
		catalog->SetCacheTtl(o.cache_ttl);
		if (unread) {
			catalog->RetryLatest();
		}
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
