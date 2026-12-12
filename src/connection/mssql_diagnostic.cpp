#include "connection/mssql_diagnostic.hpp"
#include "catalog/mssql_catalog.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "mssql_function_docs.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// mssql_pool_stats table function
//===----------------------------------------------------------------------===//

TableFunctionSet MSSQLPoolStatsFunction::GetFunctionSet() {
	TableFunctionSet set("mssql_pool_stats");

	// Overload 1: no arguments (all pools)
	TableFunction no_args("mssql_pool_stats", {}, Execute, Bind, InitGlobal);
	set.AddFunction(no_args);

	// Overload 2: positional VARCHAR argument: mssql_pool_stats('db')
	TableFunction with_arg("mssql_pool_stats", {LogicalType::VARCHAR}, Execute, Bind, InitGlobal);
	set.AddFunction(with_arg);

	return set;
}

unique_ptr<FunctionData> MSSQLPoolStatsFunction::Bind(ClientContext &context, TableFunctionBindInput &input,
													  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind_data = make_uniq<MSSQLPoolStatsBindData>();

	// Check for positional argument
	if (!input.inputs.empty() && !input.inputs[0].IsNull()) {
		bind_data->context_name = input.inputs[0].GetValue<string>();
		bind_data->all_pools = false;
	} else {
		bind_data->context_name = "";
		bind_data->all_pools = true;
	}

	// Define output columns - db first, then stats
	names.emplace_back("db");
	return_types.emplace_back(LogicalType::VARCHAR);

	names.emplace_back("total_connections");
	return_types.emplace_back(LogicalType::BIGINT);

	names.emplace_back("idle_connections");
	return_types.emplace_back(LogicalType::BIGINT);

	names.emplace_back("active_connections");
	return_types.emplace_back(LogicalType::BIGINT);

	names.emplace_back("connections_created");
	return_types.emplace_back(LogicalType::BIGINT);

	names.emplace_back("connections_closed");
	return_types.emplace_back(LogicalType::BIGINT);

	names.emplace_back("acquire_count");
	return_types.emplace_back(LogicalType::BIGINT);

	names.emplace_back("acquire_timeout_count");
	return_types.emplace_back(LogicalType::BIGINT);

	names.emplace_back("pinned_count");
	return_types.emplace_back(LogicalType::BIGINT);
	// Issue #302: the two numbers that were missing when the reporter stared at
	// "1 idle, 0 closed" for two hours -- how many times the pool tried to
	// create a connection and could not, and what the last attempt said.
	names.emplace_back("creation_failures");
	return_types.emplace_back(LogicalType::BIGINT);
	names.emplace_back("last_create_error");
	return_types.emplace_back(LogicalType::VARCHAR);
	// How old that error is. A pool at its limit recovers by reuse and never
	// reaches the creation-success path that clears the error, so without the
	// age a reader cannot tell a live failure from one the pool has outlived.
	// NULL when there is no recorded error.
	names.emplace_back("last_create_error_age_ms");
	return_types.emplace_back(LogicalType::BIGINT);
	// Spec 098 D5: what the pool's most recent login negotiated -- the answer to "is this catalog's traffic
	// TLS 1.3, and on a post-quantum key exchange". NULL under Encrypt=false and before the first login.
	names.emplace_back("tls_version");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("tls_cipher");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("tls_key_exchange");
	return_types.emplace_back(LogicalType::VARCHAR);

	return std::move(bind_data);
}

unique_ptr<GlobalTableFunctionState> MSSQLPoolStatsFunction::InitGlobal(ClientContext &context,
																		TableFunctionInitInput &input) {
	// Spec 047 T019: enumerate via DuckDB catalog list instead of the
	// (deleted) MssqlPoolManager singleton. Per-catalog pool ownership means
	// the authoritative list of MSSQL pools IS the list of attached MSSQL
	// catalogs in this DuckDB instance.
	auto gstate = make_uniq<MssqlPoolStatsGlobalState>();
	auto &bind_data = input.bind_data->Cast<MSSQLPoolStatsBindData>();

	if (bind_data.all_pools) {
		auto &db_manager = DatabaseManager::Get(context);
		auto attached_dbs = db_manager.GetDatabases(context);
		for (auto &db : attached_dbs) {
			if (!db) {
				continue;
			}
			auto &catalog = db->GetCatalog();
			if (catalog.GetCatalogType() == "mssql") {
				gstate->pool_names.push_back(db->GetName().GetIdentifierName());
			}
		}
	} else {
		// Single catalog lookup
		try {
			auto &catalog = Catalog::GetCatalog(context, Identifier(bind_data.context_name));
			if (catalog.GetCatalogType() == "mssql") {
				gstate->pool_names.push_back(bind_data.context_name);
			}
		} catch (...) {
			// Not attached / not an MSSQL catalog — empty result
		}
	}

	return std::move(gstate);
}

//! One pool's row. New columns go at the END: positions are what the binder's names line up with.
static void WritePoolStatsRow(DataChunk &output, idx_t row, const string &pool_name, tds::ConnectionPool &pool) {
	auto stats = pool.GetStats();
	output.data[0].SetValue(row, Value(pool_name));	 // db
	output.data[1].SetValue(row, Value::BIGINT(static_cast<int64_t>(stats.total_connections)));
	output.data[2].SetValue(row, Value::BIGINT(static_cast<int64_t>(stats.idle_connections)));
	output.data[3].SetValue(row, Value::BIGINT(static_cast<int64_t>(stats.active_connections)));
	output.data[4].SetValue(row, Value::BIGINT(static_cast<int64_t>(stats.connections_created)));
	output.data[5].SetValue(row, Value::BIGINT(static_cast<int64_t>(stats.connections_closed)));
	output.data[6].SetValue(row, Value::BIGINT(static_cast<int64_t>(stats.acquire_count)));
	output.data[7].SetValue(row, Value::BIGINT(static_cast<int64_t>(stats.acquire_timeout_count)));
	output.data[8].SetValue(row, Value::BIGINT(stats.pinned_count));
	output.data[9].SetValue(row, Value::BIGINT(static_cast<int64_t>(stats.creation_failures)));
	output.data[10].SetValue(row, Value(pool.GetLastCreateError()));
	const int64_t age_ms = pool.GetLastCreateErrorAgeMs();
	output.data[11].SetValue(row, age_ms < 0 ? Value(LogicalType::BIGINT) : Value::BIGINT(age_ms));
	// Spec 098 D5: what the pool's last successful login negotiated; NULL without TLS or before a login.
	tds::TlsSessionInfo tls;
	const bool encrypted = pool.GetLastLoginTls(tls) && tls.encrypted;
	const Value none(LogicalType::VARCHAR);
	output.data[12].SetValue(row, encrypted ? Value(tls.version) : none);
	output.data[13].SetValue(row, encrypted ? Value(tls.cipher) : none);
	output.data[14].SetValue(row, encrypted ? Value(tls.key_exchange) : none);
}

void MSSQLPoolStatsFunction::Execute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &gstate = input.global_state->Cast<MssqlPoolStatsGlobalState>();

	if (gstate.current_index >= gstate.pool_names.size()) {
		output.SetChildCardinality(0);
		return;
	}

	idx_t count = 0;
	idx_t max_count = STANDARD_VECTOR_SIZE;

	while (gstate.current_index < gstate.pool_names.size() && count < max_count) {
		const auto &pool_name = gstate.pool_names[gstate.current_index];
		try {
			auto &catalog = Catalog::GetCatalog(context, Identifier(pool_name));
			auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();
			WritePoolStatsRow(output, count, pool_name, mssql_catalog.GetConnectionPool());
			count++;
		} catch (...) {
			// Catalog detached between InitGlobal and Execute — skip silently.
		}
		gstate.current_index++;
	}

	output.SetChildCardinality(count);
}

//===----------------------------------------------------------------------===//
// Registration
//===----------------------------------------------------------------------===//

void RegisterMSSQLDiagnosticFunctions(ExtensionLoader &loader) {
	// mssql_pool_stats([context_name] VARCHAR) -> TABLE
	mssql::RegisterDocumentedFunction(
		loader, MSSQLPoolStatsFunction::GetFunctionSet(),
		{{},
		 "Returns connection pool statistics -- total, idle, active and pinned connections, acquire counts and "
		 "timeouts, creation failures and the last creation error, and what the pool's last successful login "
		 "negotiated with TLS (tls_version, tls_cipher, tls_key_exchange) -- for every attached SQL Server "
		 "database, or for the one named.",
		 {"SELECT * FROM mssql_pool_stats()", "SELECT * FROM mssql_pool_stats('db')"},
		 {"diagnostics"}});
}

}  // namespace duckdb
