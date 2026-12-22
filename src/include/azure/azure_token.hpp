//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_token.hpp
//
// Azure AD token acquisition
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include "azure_secret_reader.hpp"
#include "azure_token_source.hpp"
#include "duckdb.hpp"
#include "duckdb/main/database.hpp"

namespace duckdb {

// Forward declaration — full type pulled in via duckdb.hpp for callers.
class DatabaseInstance;

namespace mssql {
namespace azure {

//===----------------------------------------------------------------------===//
// Constants
//===----------------------------------------------------------------------===//

// Token endpoint base URL
constexpr const char *AZURE_AD_BASE_URL = "login.microsoftonline.com";

// Resource scope for Azure SQL Database
// Note: The trailing slash is required - audience must be "https://database.windows.net/"
// Using "https://database.windows.net//.default" produces correct audience with trailing slash
constexpr const char *AZURE_SQL_SCOPE = "https://database.windows.net//.default";

// Token refresh margin (seconds before expiration to trigger refresh)
constexpr int64_t TOKEN_REFRESH_MARGIN_SECONDS = 300;  // 5 minutes

// Default token lifetime if not specified (seconds)
constexpr int64_t DEFAULT_TOKEN_LIFETIME_SECONDS = 3600;  // 1 hour

// Device code flow constants
constexpr int64_t DEVICE_CODE_DEFAULT_TIMEOUT_SECONDS = 900;  // 15 minutes (Azure AD default)
constexpr int64_t DEVICE_CODE_DEFAULT_INTERVAL_SECONDS = 5;	  // Default polling interval

// Device code grant type
constexpr const char *DEVICE_CODE_GRANT_TYPE = "urn:ietf:params:oauth:grant-type:device_code";

// Default client ID for interactive auth (Azure CLI public client - works in all tenants)
constexpr const char *AZURE_INTERACTIVE_CLIENT_ID = "04b07795-8ddb-461a-bbee-02f9e1bf7b46";

// Default tenant for interactive auth
constexpr const char *AZURE_DEFAULT_TENANT = "common";

//===----------------------------------------------------------------------===//
// TokenResult - Result of a token acquisition attempt
//===----------------------------------------------------------------------===//
struct TokenResult {
	bool success;
	std::string access_token;
	std::string error_message;
	std::chrono::system_clock::time_point expires_at;

	// Factory methods
	static TokenResult Success(const std::string &token, std::chrono::system_clock::time_point expiry) {
		return {true, token, "", expiry};
	}

	static TokenResult Failure(const std::string &error) {
		return {false, "", error, std::chrono::system_clock::time_point{}};
	}
};

//===----------------------------------------------------------------------===//
// AcquireToken - one acquisition, kept nowhere
//
// For mssql_azure_auth_test, which has no catalog: it runs the secret's list as
// ATTACH would and keeps nothing (spec 096 § D0b). A catalog's token is its
// CatalogToken's (azure_catalog_token.hpp).
//
// Parameters:
//   context          - DuckDB client context
//   secret_name      - Name of the Azure secret to use for authentication
//   tenant_id_override - Tenant ID override for interactive auth ("" for none)
//   budget           - The token's budget, TokenBudget(setting) (spec 096 § D1):
//                      mssql_attach_validation_timeout at ATTACH, else
//                      mssql_connection_timeout. The context's interrupt is
//                      asked between a chain's steps and the device code's polls.
//
// Returns:
//   TokenResult with access token on success, error message on failure
//===----------------------------------------------------------------------===//
TokenResult AcquireToken(ClientContext &context, const std::string &secret_name, const std::string &tenant_id_override,
						 std::chrono::milliseconds budget);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
