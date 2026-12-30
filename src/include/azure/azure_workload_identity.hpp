//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_workload_identity.hpp
//
// Spec 096 § D5: an AKS pod's workload identity. The platform projects a token
// of the pod's service account into a file; Azure AD exchanges it for a token of
// the identity the account is federated with. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include "azure/azure_token_source.hpp"

#include <map>
#include <string>

namespace duckdb {
namespace mssql {
namespace azure {

//! A projected token is a JWT of a few kilobytes, and its path comes from the environment.
constexpr size_t FEDERATED_TOKEN_MAX_BYTES = 16 * 1024;

//! Whether the platform gave this process a federated token: AZURE_FEDERATED_TOKEN_FILE is set.
bool HasFederatedToken(const Environment &environment);

//! The exchange's request: a POST of `params` to https://<host><path>.
struct FederatedTokenRequest {
	std::string host;  //! login.microsoftonline.com, the one AZURE_AUTHORITY_HOST may name; the tests' 127.0.0.1:port
	std::string path;
	std::map<std::string, std::string> params;
};

//! Builds it from AZURE_FEDERATED_TOKEN_FILE, AZURE_CLIENT_ID, AZURE_TENANT_ID and AZURE_AUTHORITY_HOST, reading the
//! file now: Kubernetes replaces it before its token expires. `tenant_id`, when not empty, wins over the variable.
//! False with `error`, which never holds the token.
bool BuildFederatedTokenRequest(const Environment &environment, const std::string &tenant_id,
								FederatedTokenRequest &request, std::string &error);

//! What to look at for a refusal of Azure AD's, "" for one that says it itself (M6).
std::string FederatedRefusalHint(const Environment &environment, const std::string &refusal);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
