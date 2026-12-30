//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_token.cpp
//
// One Azure AD token acquisition with nothing kept, for mssql_azure_auth_test.
// A catalog's token is its CatalogToken's (spec 096 § D0b); the sources are
// in azure_token_source.cpp (§ D0).
//===----------------------------------------------------------------------===//

#include "azure/azure_token.hpp"
#include "azure/azure_secret_reader.hpp"
#include "azure/azure_token_source.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/logging/logger.hpp"

#include "azure/jwt_parser.hpp"

namespace duckdb {
namespace mssql {
namespace azure {

//===----------------------------------------------------------------------===//
// ExtractErrorMessage - Extract plain message from DuckDB JSON exception
//===----------------------------------------------------------------------===//
static std::string ExtractErrorMessage(const std::exception &e) {
	// what() of a DuckDB exception is its JSON envelope; ErrorData parses it and unescapes the message.
	return ErrorData(e).RawMessage();
}

//===----------------------------------------------------------------------===//
// AcquireToken - one acquisition, kept nowhere (spec 096 § D0b)
//===----------------------------------------------------------------------===//

TokenResult AcquireToken(ClientContext &context, const std::string &secret_name, const std::string &tenant_id_override,
						 std::chrono::milliseconds budget) {
	AcquireRequest request;
	request.budget = budget;
	request.interrupted = [&context]() { return context.IsInterrupted(); };
	request.allow_interactive = true;
	try {
		AzureSecretInfo info = ReadAzureSecret(context, secret_name);
		if (!tenant_id_override.empty()) {
			info.tenant_id = tenant_id_override;
		}
		const TokenLog log = [&context](const std::string &message) { DUCKDB_LOG_INFO(context, "%s", message); };
		// As an ATTACH of the secret would: no catalog, so no step it is bound to.
		TokenRun run = RunTokenSources(MakeTokenSources(info, SourceMode::Choosing, log), request, log);
		if (run.outcome.kind != TokenOutcomeKind::Token) {
			return TokenResult::Failure(run.outcome.reason);
		}
		TokenResult result = TokenResult::Success(run.outcome.access_token, run.outcome.expires_at);
		JwtClaims claims = ParseJwtClaims(result.access_token);
		if (claims.valid && claims.exp > 0) {
			result.expires_at = std::chrono::system_clock::from_time_t(static_cast<time_t>(claims.exp));
		}
		return result;
	} catch (const std::exception &e) {
		return TokenResult::Failure(ExtractErrorMessage(e));
	}
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
