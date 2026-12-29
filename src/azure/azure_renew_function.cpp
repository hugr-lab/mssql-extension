//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// azure_renew_function.cpp
//
// Spec 096 § D0c: mssql_azure_renew_token(context) renews an attached catalog's
// Azure AD token on request -- an interactive catalog whose token expired is
// signed in again from the prompt and keeps its pool and its metadata cache.
//===----------------------------------------------------------------------===//

#include "azure/azure_renew_function.hpp"
#include "azure/azure_catalog_token.hpp"
#include "catalog/mssql_catalog.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "mssql_function_docs.hpp"

namespace duckdb {
namespace mssql {
namespace azure {

static constexpr const char *FN = "mssql_azure_renew_token";

static LogicalType RenewResultType() {
	child_list_t<LogicalType> fields;
	fields.emplace_back("step", LogicalType::VARCHAR);
	fields.emplace_back("oid", LogicalType::VARCHAR);
	fields.emplace_back("tenant", LogicalType::VARCHAR);
	fields.emplace_back("expires_at", LogicalType::TIMESTAMP_TZ);
	return LogicalType::STRUCT(std::move(fields));
}

//! The running statement's renewals. Each EXECUTE of a prepared statement is a query of its own.
class RenewalsOfQuery : public ClientContextState {
public:
	void QueryEnd() override {
		renewals.Clear();
	}

	StatementRenewals renewals;
};

//! The catalog named `name`, which must be an attached MSSQL catalog that logs
//! in with an azure secret; refused by name otherwise.
static MSSQLCatalog &AzureCatalog(ClientContext &context, const string &name) {
	if (name.empty()) {
		// DuckDB would take the session's default catalog
		throw InvalidInputException("%s: catalog name is required (got empty string)", FN);
	}
	Catalog *raw = nullptr;
	try {
		raw = &Catalog::GetCatalog(context, Identifier(name));
	} catch (const std::exception &) {
		throw InvalidInputException("%s: '%s' is not an attached catalog", FN, name);
	}
	if (raw->GetCatalogType() != "mssql") {
		throw InvalidInputException("%s: catalog '%s' is not an MSSQL catalog (type: %s)", FN, name,
									raw->GetCatalogType());
	}
	auto &catalog = raw->Cast<MSSQLCatalog>();
	if (!catalog.GetCatalogToken()) {
		throw InvalidInputException(
			"%s: catalog '%s' does not log in with an azure secret (SQL authentication, a token handed to ATTACH, "
			"or integrated authentication has no token to renew)",
			FN, name);
	}
	return catalog;
}

static void RenewFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	MSSQLRequireExternalAccess(context, FN, "requests a token from Azure AD");
	auto &renewals = context.registered_state->GetOrCreate<RenewalsOfQuery>("mssql_azure_renewals")->renewals;

	auto &input = args.data[0];
	UnifiedVectorFormat format;
	input.ToUnifiedFormat(format);
	auto names = UnifiedVectorFormat::GetData<string_t>(format);
	auto &children = StructVector::GetEntries(result);
	auto step_data = FlatVector::GetDataMutable<string_t>(children[0]);
	auto oid_data = FlatVector::GetDataMutable<string_t>(children[1]);
	auto tid_data = FlatVector::GetDataMutable<string_t>(children[2]);
	auto exp_data = FlatVector::GetDataMutable<timestamp_tz_t>(children[3]);
	auto &oid_validity = FlatVector::ValidityMutable(children[1]);
	auto &tid_validity = FlatVector::ValidityMutable(children[2]);

	for (idx_t row = 0; row < args.size(); row++) {
		const auto index = format.sel->get_index(row);
		if (!format.validity.RowIsValid(index)) {
			// the struct and its fields: a field left valid holds an uninitialised string
			FlatVector::SetNull(result, row, true);
			continue;
		}
		const string name = names[index].GetString();
		auto &catalog = AzureCatalog(context, name);
		auto token = catalog.GetCatalogToken();

		AcquireRequest request;
		request.budget = TokenBudget(static_cast<int>(MSSQLSettingInt(context, "mssql_connection_timeout")));
		request.interrupted = [&context]() { return context.IsInterrupted(); };
		request.allow_interactive = true;
		auto renewed = renewals.Renew(token, request);
		if (!renewed.success) {
			if (context.IsInterrupted()) {
				throw InterruptException();
			}
			throw InvalidInputException("%s: catalog '%s': %s", FN, name, renewed.error);
		}

		// What the catalog holds now, which its next logins use; never the token.
		auto held = token->HeldNow();
		step_data[row] = StringVector::AddString(children[0], held.step);
		if (held.jwt && !held.oid.empty()) {
			oid_data[row] = StringVector::AddString(children[1], held.oid);
		} else {
			oid_validity.SetInvalid(row);
		}
		if (held.jwt && !held.tid.empty()) {
			tid_data[row] = StringVector::AddString(children[2], held.tid);
		} else {
			tid_validity.SetInvalid(row);
		}
		const auto micros =
			std::chrono::duration_cast<std::chrono::microseconds>(held.expires_at.time_since_epoch()).count();
		exp_data[row] = timestamp_tz_t(Timestamp::FromEpochMicroSeconds(micros));
	}
	if (args.AllConstant()) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

void RegisterAzureRenewFunction(ExtensionLoader &loader) {
	ScalarFunction func(FN, {LogicalType::VARCHAR}, RenewResultType(), RenewFunction);
	// VOLATILE: a constant argument must not be folded and renewed at plan time.
	func.SetVolatile();
	func.SetFallible();
	RegisterDocumentedFunction(
		loader, {func},
		{{"context"},
		 "Renews the Azure AD token of the attached MSSQL catalog named context, now, from its azure secret: an "
		 "interactive (device code) catalog whose token expired signs in again and keeps its connections and its "
		 "cache. Bound to the catalog's first token: the same step and the same principal. Returns the step, the "
		 "token's oid and tenant (NULL for a token that is not a JWT) and when the held token expires -- never the "
		 "token. Throws the acquisition's error; refused for a catalog that does not log in with an azure secret, "
		 "one that has not logged in yet, a renewal already running, and without external access. One statement "
		 "renews a catalog once. A managed identity's endpoint hands back the token it holds until it expires.",
		 {"mssql_azure_renew_token('db')"},
		 {"authentication"}});
}

}  // namespace azure
}  // namespace mssql
}  // namespace duckdb
