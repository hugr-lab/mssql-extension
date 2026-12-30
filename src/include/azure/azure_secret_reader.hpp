//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_secret_reader.hpp
//
// Read Azure secrets from DuckDB's SecretManager
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include "duckdb.hpp"

namespace duckdb {
namespace mssql {
namespace azure {

//===----------------------------------------------------------------------===//
// AzureSecretInfo - Parsed information from a DuckDB Azure secret
//===----------------------------------------------------------------------===//
struct AzureSecretInfo {
	std::string secret_name;
	std::string provider;		// service_principal, credential_chain, managed_identity, access_token
	std::string tenant_id;		// Required for service_principal, optional for others
	std::string client_id;		// Required for service_principal
	std::string client_secret;	// Required for service_principal only
	std::string chain;			// For credential_chain, as written; ParseChain reads it
	std::string access_token;	// For access_token provider: pre-provided JWT token (Issue #57)
	//! For managed_identity: how the secret names the identity -- "client_id", "object_id"
	//! or "resource_id", or "" when it names none -- and that id (spec 096 § D3)
	std::string identity_key;
	std::string identity_value;
	//! Not the secret's: mssql_azure_identity_hosts as the secret was read, for managed_identity and a
	//! chain's step of that name.
	//! Empty, no host is allowed: a reader that forgets it sends the header nowhere.
	std::string identity_hosts;
};

//===----------------------------------------------------------------------===//
// ReadAzureSecret - Read and parse an Azure secret from SecretManager
//
// Parameters:
//   context     - DuckDB client context
//   secret_name - Name of the Azure secret to read
//
// Returns:
//   AzureSecretInfo with parsed secret fields
//
// Throws:
//   InvalidInputException if secret not found, wrong type, or Azure extension not loaded
//===----------------------------------------------------------------------===//
AzureSecretInfo ReadAzureSecret(ClientContext &context, const std::string &secret_name);

//! The same read from a DatabaseInstance, for callers that have no ClientContext:
//! a connection-pool factory runs on whatever thread asks the pool, for as long
//! as the catalog lives, after the ATTACH context is gone (issue #302, spec 073).
//! The secret store and the system transaction are both per-DatabaseInstance,
//! so nothing here needs the context beyond what it forwards.
AzureSecretInfo ReadAzureSecret(DatabaseInstance &db, const std::string &secret_name);

//===----------------------------------------------------------------------===//
// ValidateAzureSecretExists - Check if an Azure secret exists (lightweight)
//
// Parameters:
//   context     - DuckDB client context
//   secret_name - Name of the Azure secret to check
//
// Returns:
//   true if secret exists and is TYPE azure, false otherwise
//===----------------------------------------------------------------------===//
bool ValidateAzureSecretExists(ClientContext &context, const std::string &secret_name);

//===----------------------------------------------------------------------===//
// GetAzureSecretType - Get the type of a secret (for error messages)
//
// Parameters:
//   context     - DuckDB client context
//   secret_name - Name of the secret to check
//
// Returns:
//   Secret type as string, or empty string if not found
//===----------------------------------------------------------------------===//
std::string GetAzureSecretType(ClientContext &context, const std::string &secret_name);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
