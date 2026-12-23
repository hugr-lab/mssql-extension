//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_session.cpp
//
// Spec 089 D13 (task 8): the applier's side connection. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_session.hpp"

#include "backup/backup_apply_steps.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/main/settings.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

//! The extension settings `from`'s session set, set in `to`'s session: a Connection starts from the global values
//! (DuckLakeUtil::CopyExtensionSettings does the same for DuckLake's own connections).
void CopySessionExtensionSettings(ClientContext &from, ClientContext &to) {
	auto &config = DBConfig::GetConfig(from);
	for (auto &entry : config.GetExtensionSettings()) {
		const auto &option = entry.second;
		if (!option.setting_index.IsValid()) {
			continue;
		}
		const auto index = option.setting_index.GetIndex();
		if (!from.config.user_settings.IsSet(index)) {
			continue;
		}
		Value value;
		from.TryGetCurrentUserSetting(index, value);
		to.config.user_settings.SetUserSetting(index, std::move(value));
	}
}

}  // namespace

ApplySession::ApplySession(ClientContext &caller) : caller_(caller), connection_(Connection::CreateInternal(caller)) {
	CopySessionExtensionSettings(caller_, *connection_.context);
	// A global SET of these would change what the applier reads: its listings' order, its errors' text. Set in this
	// connection's session, as DuckLake sets them on its own: a SET statement of default_order (GLOBAL_DEFAULT) would
	// change every connection's, and lock_configuration refuses one.
	Settings::Set<DefaultOrderSetting>(*connection_.context, SetScope::SESSION, Value("ASC"));
	Settings::Set<ErrorsAsJSONSetting>(*connection_.context, SetScope::SESSION, Value::BOOLEAN(false));
}

ApplyRows ApplySession::Query(const std::string &sql) {
	if (caller_.IsInterrupted()) {
		throw InterruptException();
	}
	auto result = connection_.Query(sql);
	if (result->HasError()) {
		result->GetErrorObject().Throw();
	}
	ApplyRows rows;
	while (true) {
		auto chunk = result->Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		for (idx_t r = 0; r < chunk->size(); r++) {
			std::vector<Value> row;
			row.reserve(chunk->ColumnCount());
			for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
				row.push_back(chunk->GetValue(c, r));
			}
			rows.rows.push_back(std::move(row));
		}
	}
	if (result->HasError()) {
		result->GetErrorObject().Throw();
	}
	return rows;
}

void ApplySession::Begin() {
	Query("BEGIN TRANSACTION");
}

void ApplySession::Commit() {
	Query("COMMIT");
}

void ApplySession::Rollback() {
	// Not through Query, which an interrupted caller stops first. Under an interrupt or a deadline the side
	// connection's ROLLBACK is interrupted too (its base context is the caller's): the transaction then ends with the
	// session, which the applier drops on any error (its context rolls it back).
	if (connection_.HasActiveTransaction()) {
		connection_.Query("ROLLBACK");
	}
}

void ApplySession::Warn(const std::string &message) {
	DUCKDB_LOG_WARNING(caller_, "%s", message);
}

bool ApplySession::InTransaction() {
	return connection_.HasActiveTransaction();
}

bool ApplySession::IsConflict(const ErrorData &error) {
	return IsLakeConflict(error.RawMessage());
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
