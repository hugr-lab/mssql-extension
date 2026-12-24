//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_session.cpp
//
// Spec 089 D13 (task 8): the applier's side connection. [DuckDB]
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_session.hpp"

#include "backup/backup_apply_steps.hpp"
#include "backup/backup_in_memory_rows.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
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

ApplySession::ApplySession(ClientContext &caller)
	: caller_(caller), connection_(Connection::CreateInternal(caller)), apart_(Connection::CreateInternal(caller)) {
	CopySessionExtensionSettings(caller_, *connection_.context);
	CopySessionExtensionSettings(caller_, *apart_.context);
	// A global SET of these would change what the applier reads: its listings' order, its errors' text. Set in this
	// connection's session, as DuckLake sets them on its own: a SET statement of default_order (GLOBAL_DEFAULT) would
	// change every connection's, and lock_configuration refuses one.
	for (auto *connection : {&connection_, &apart_}) {
		Settings::Set<DefaultOrderSetting>(*connection->context, SetScope::SESSION, Value("ASC"));
		Settings::Set<ErrorsAsJSONSetting>(*connection->context, SetScope::SESSION, Value::BOOLEAN(false));
		MarkReadsForACopy(*connection->context);
	}
}

ApplyRows ApplySession::Query(const std::string &sql) {
	return Run(connection_, sql);
}

ApplyRows ApplySession::QueryApart(const std::string &sql) {
	return Run(apart_, sql);
}

std::vector<std::string> ApplySession::LakeMetadataSchemas(const LakeTarget &lake) {
	std::vector<std::string> found;
	auto &context = *apart_.context;
	context.RunFunctionInTransaction([&]() {
		auto &manager = DatabaseManager::Get(context);
		auto own = manager.GetDatabase(context, Identifier(lake.catalog));
		if (!own) {
			return;
		}
		const auto path = own->GetCatalog().InMemory() ? std::string() : own->GetCatalog().GetDBPath();
		const Identifier hidden("__ducklake_metadata_" + lake.catalog);
		for (auto &database : manager.GetDatabases(context)) {
			auto &catalog = database->GetCatalog();
			if (database.get() == own.get() || database->IsSystem() || database->IsTemporary() ||
				!(database->GetName() == hidden ||
				  (!path.empty() && !catalog.InMemory() && catalog.GetDBPath() == path))) {
				continue;
			}
			for (auto &schema : catalog.GetSchemas(context)) {
				const auto name = schema.get().name;
				if (catalog.GetEntry(context, CatalogType::TABLE_ENTRY, name, Identifier("ducklake_partition_info"),
									 OnEntryNotFound::RETURN_NULL)) {
					found.push_back(SQLIdentifier::ToString(database->GetName().GetIdentifierName()) + "." +
									SQLIdentifier::ToString(name.GetIdentifierName()));
				}
			}
		}
	});
	return found;
}

std::set<std::pair<std::string, std::string>> ApplySession::LakeNames(const LakeTarget &lake, bool views,
																	  const std::string &only) {
	std::set<std::pair<std::string, std::string>> names;
	auto &context = *connection_.context;
	context.RunFunctionInTransaction([&]() {
		for (auto &entry : Catalog::GetCatalog(context, Identifier(lake.catalog)).GetSchemas(context)) {
			auto &schema = entry.get();
			auto parent = schema.GetParentSchema();
			const bool under_it = lake.parent.empty()
									  ? !parent
									  : parent && !parent->GetParentSchema() && parent->name == Identifier(lake.parent);
			if (!under_it || (!only.empty() && schema.name != Identifier(only))) {
				continue;
			}
			for (const auto type : {CatalogType::TABLE_ENTRY, CatalogType::VIEW_ENTRY}) {
				schema.Scan(context, type, [&](CatalogEntry &found) {
					if (found.type == CatalogType::TABLE_ENTRY || (views && found.type == CatalogType::VIEW_ENTRY)) {
						names.emplace(schema.name.GetIdentifierName(), found.name.GetIdentifierName());
					}
				});
			}
		}
	});
	return names;
}

std::vector<std::string> ApplySession::ImportParents(const std::string &catalog, const std::string &registry_schema) {
	std::vector<std::string> parents;
	auto &context = *connection_.context;
	context.RunFunctionInTransaction([&]() {
		for (auto &entry : Catalog::GetCatalog(context, Identifier(catalog)).GetSchemas(context)) {
			auto &schema = entry.get();
			if (schema.name != Identifier(registry_schema)) {
				continue;
			}
			auto parent = schema.GetParentSchema();
			if (!parent) {
				parents.push_back(std::string());
			} else if (!parent->GetParentSchema()) {
				parents.push_back(parent->name.GetIdentifierName());
			}
		}
	});
	return parents;
}

ApplyRows ApplySession::Run(Connection &connection, const std::string &sql) {
	if (caller_.IsInterrupted()) {
		throw InterruptException();
	}
	auto result = connection.Query(sql);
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
