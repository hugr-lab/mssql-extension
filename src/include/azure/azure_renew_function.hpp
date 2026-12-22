//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_renew_function.hpp
//
// Spec 096 § D0c: mssql_azure_renew_token(context) -> STRUCT(step, oid, tenant,
// expires_at). Renews an attached catalog's Azure AD token on request.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {
namespace mssql {
namespace azure {

void RegisterAzureRenewFunction(ExtensionLoader &loader);

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
