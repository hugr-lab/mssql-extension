//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_session.cpp
//
// Spec 089 D13 (task 8): the applier's side connection. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_session.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/query_result.hpp"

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
	// A global SET of these would change what the applier reads: the versions' order, its errors' text (DuckLake sets
	// both on its own connections).
	Query("SET default_order = 'ASC'");
	Query("SET errors_as_json = false");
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

bool ApplySession::InTransaction() {
	return connection_.HasActiveTransaction();
}

bool ApplySession::IsConflict(const ErrorData &error) {
	return error.RawMessage().find("Transaction conflict") != std::string::npos;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
