//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_secret_reader.cpp
//
// Implementation of Azure secret reading from DuckDB's SecretManager
//===----------------------------------------------------------------------===//

#include "azure/azure_secret_reader.hpp"
#include "azure/azure_managed_identity.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

namespace duckdb {
namespace mssql {
namespace azure {

AzureSecretInfo ReadAzureSecret(ClientContext &context, const std::string &secret_name) {
	return ReadAzureSecret(*context.db, secret_name);
}

AzureSecretInfo ReadAzureSecret(DatabaseInstance &db, const std::string &secret_name) {
	if (secret_name.empty()) {
		throw InvalidInputException("Error: Secret name required");
	}

	// Per-DatabaseInstance forms of what the ClientContext ones resolve to; the
	// pool factory that refreshes a token has a DatabaseInstance and nothing else.
	auto &secret_manager = SecretManager::Get(db);
	auto transaction = CatalogTransaction::GetSystemTransaction(db);

	// Try to lookup the secret by name
	auto secret_entry = secret_manager.GetSecretByName(transaction, secret_name);
	if (!secret_entry) {
		throw InvalidInputException("Error: Azure secret '%s' not found", secret_name);
	}

	auto &secret = secret_entry->secret;

	// Check if it's an Azure secret
	if (secret->GetType() != "azure") {
		throw InvalidInputException("Error: Secret '%s' is not an Azure secret (type: %s)", secret_name,
									secret->GetType());
	}

	// Use static_cast - we've already verified it's an Azure secret which is always KeyValueSecret
	// This avoids dynamic_cast RTTI warnings when crossing extension boundaries on macOS
	auto &kv_secret = static_cast<const KeyValueSecret &>(*secret);

	AzureSecretInfo info;
	info.secret_name = secret_name;

	// Read provider from secret metadata (built-in field)
	info.provider = kv_secret.GetProvider().GetIdentifierName();
	if (info.provider.empty()) {
		throw InvalidInputException("Azure secret '%s' missing 'provider' field", secret_name);
	}

	// Read optional fields based on provider
	auto tenant_val = kv_secret.TryGetValue("tenant_id");
	if (!tenant_val.IsNull()) {
		info.tenant_id = tenant_val.ToString();
	}

	auto client_id_val = kv_secret.TryGetValue("client_id");
	if (!client_id_val.IsNull()) {
		info.client_id = client_id_val.ToString();
	}

	auto client_secret_val = kv_secret.TryGetValue("client_secret");
	if (!client_secret_val.IsNull()) {
		info.client_secret = client_secret_val.ToString();
	}

	auto chain_val = kv_secret.TryGetValue("chain");
	if (!chain_val.IsNull()) {
		info.chain = chain_val.ToString();
	}

	// Read access_token for access_token provider (Issue #57)
	auto access_token_val = kv_secret.TryGetValue("access_token");
	if (!access_token_val.IsNull()) {
		info.access_token = access_token_val.ToString();
	}

	// Validate required fields per provider
	if (info.provider == "service_principal") {
		if (info.tenant_id.empty() || info.client_id.empty() || info.client_secret.empty()) {
			throw InvalidInputException("Service principal requires tenant_id, client_id, client_secret");
		}
	} else if (info.provider == "access_token") {
		if (info.access_token.empty()) {
			throw InvalidInputException("access_token provider requires ACCESS_TOKEN parameter");
		}
	} else if (info.provider == "managed_identity") {
		// duckdb-azure takes any of them at CREATE SECRET, two at once and empty ones too (spec 096, M1).
		std::vector<std::pair<std::string, std::string>> given;
		for (const char *key : {"client_id", "object_id", "resource_id"}) {
			const auto id = kv_secret.TryGetValue(key);
			if (!id.IsNull()) {
				given.emplace_back(key, id.ToString());
			}
		}
		std::string error;
		if (!ChooseIdentityId(given, info.identity_key, info.identity_value, error)) {
			throw InvalidInputException("Azure secret '%s' (managed_identity): %s", secret_name, error);
		}
	} else if (info.provider == "credential_chain") {
		// CREATE SECRET checks no CHAIN (spec 096, M1): refused here, so at ATTACH, under lazy_validation too.
		std::vector<std::string> steps;
		std::string error;
		if (!ParseChain(info.chain, steps, error)) {
			throw InvalidInputException("Azure secret '%s' (credential_chain): %s", secret_name, error);
		}
	}
	if (info.provider == "managed_identity" || info.provider == "credential_chain") {
		info.identity_hosts = MSSQLSettingString(DBConfig::GetConfig(db), "mssql_azure_identity_hosts");
	}

	return info;
}

bool ValidateAzureSecretExists(ClientContext &context, const std::string &secret_name) {
	if (secret_name.empty()) {
		return false;
	}

	try {
		auto &secret_manager = SecretManager::Get(context);
		auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
		auto secret_entry = secret_manager.GetSecretByName(transaction, secret_name);
		return secret_entry && secret_entry->secret->GetType() == "azure";
	} catch (...) {
		return false;
	}
}

std::string GetAzureSecretType(ClientContext &context, const std::string &secret_name) {
	if (secret_name.empty()) {
		return "";
	}

	try {
		auto &secret_manager = SecretManager::Get(context);
		auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
		auto secret_entry = secret_manager.GetSecretByName(transaction, secret_name);
		if (secret_entry) {
			return secret_entry->secret->GetType().GetIdentifierName();
		}
	} catch (...) {
		// Ignore errors
	}
	return "";
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
