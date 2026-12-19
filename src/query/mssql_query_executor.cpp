#include "query/mssql_query_executor.hpp"
#include <chrono>
#include <cstdlib>
#include "catalog/mssql_catalog.hpp"
#include "connection/mssql_connection_provider.hpp"
#include "connection/mssql_settings.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "tds/tds_connection_pool.hpp"

// Debug logging controlled by MSSQL_DEBUG environment variable
static int GetExecutorDebugLevel() {
	static const int level = []() {
		const char *env = std::getenv("MSSQL_DEBUG");
		return env ? std::atoi(env) : 0;
	}();
	return level;
}

#define MSSQL_EXEC_DEBUG_LOG(level, fmt, ...)                         \
	do {                                                              \
		if (GetExecutorDebugLevel() >= level) {                       \
			fprintf(stderr, "[MSSQL EXEC] " fmt "\n", ##__VA_ARGS__); \
		}                                                             \
	} while (0)

namespace duckdb {

//===----------------------------------------------------------------------===//
// MSSQLQueryExecutor Implementation
//===----------------------------------------------------------------------===//

MSSQLQueryExecutor::MSSQLQueryExecutor(const std::string &context_name) : context_name_(context_name) {}

unique_ptr<MSSQLResultStream> MSSQLQueryExecutor::ExecuteOn(ClientContext &context,
															std::shared_ptr<tds::TdsConnection> connection,
															const tds::Request &request, bool transaction_pinned,
															bool release_to_pool) {
	ValidateContext(context);
	auto &catalog = Catalog::GetCatalog(context, Identifier(context_name_));
	auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();
	if (!connection) {
		throw InternalException("MSSQLQueryExecutor::ExecuteOn: no connection");
	}
	const int query_timeout = LoadQueryTimeout(context);
	const bool reset_on_release = ConnectionProvider::ShouldResetOnRelease(context);
	weak_ptr<tds::ConnectionPool> pool_handle;
	if (release_to_pool && !transaction_pinned) {
		pool_handle = mssql_catalog.GetConnectionPoolHandle();
	}
	auto result_stream = make_uniq<MSSQLResultStream>(std::move(connection), request, context_name_,
													  mssql_catalog.ClientTranscode(), mssql_catalog.GeometryAs(),
													  pool_handle, transaction_pinned, query_timeout, reset_on_release);
	result_stream->AccountMemory(BufferManager::GetBufferManager(context), mssql::OperatorBudget(context),
								 context.db->NumberOfThreads());  // spec 099
	mssql::LogInFlightBudget(context, "a stream's chunks close", result_stream->PayloadBudget());
	if (!result_stream->Initialize()) {
		throw IOException("Failed to initialize query result stream");
	}
	return result_stream;
}

void MSSQLQueryExecutor::ValidateContext(ClientContext &context) {
	// Spec 047: validate via DuckDB catalog lookup (per-catalog pool ownership).
	// Throws CatalogException when the alias is not attached; that maps to the
	// same user-facing "context not found" UX as the singleton lookup did.
	try {
		auto &catalog = Catalog::GetCatalog(context, Identifier(context_name_));
		if (catalog.GetCatalogType() != "mssql") {
			throw InvalidInputException("MSSQL context '%s' is attached as a non-MSSQL catalog type '%s'.",
										context_name_.c_str(), catalog.GetCatalogType());
		}
	} catch (const std::exception &e) {
		throw InvalidInputException("MSSQL context '%s' not found. Create it with ATTACH first.",
									context_name_.c_str());
	}
}

unique_ptr<MSSQLResultStream> MSSQLQueryExecutor::Execute(ClientContext &context, const tds::Request &request) {
	MSSQL_EXEC_DEBUG_LOG(1, "Execute: START context='%s'", context_name_.c_str());
	auto total_start = std::chrono::steady_clock::now();

	ValidateContext(context);

	// Get MSSQLCatalog for transaction-aware connection handling
	auto &catalog = Catalog::GetCatalog(context, Identifier(context_name_));
	auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();

	// Log pool stats before acquire
	auto &pool = mssql_catalog.GetConnectionPool();
	auto stats = pool.GetStats();
	MSSQL_EXEC_DEBUG_LOG(1, "Execute: pool stats - total=%d, active=%d, idle=%d", (int)stats.total_connections,
						 (int)stats.active_connections, (int)stats.idle_connections);

	// Use ConnectionProvider for transaction-aware connection acquisition
	auto acquire_start = std::chrono::steady_clock::now();
	MSSQL_EXEC_DEBUG_LOG(1, "Execute: acquiring connection (timeout=%dms)...", acquire_timeout_ms_);
	auto connection = ConnectionProvider::GetConnection(context, mssql_catalog, acquire_timeout_ms_);
	auto acquire_end = std::chrono::steady_clock::now();
	auto acquire_ms = std::chrono::duration_cast<std::chrono::milliseconds>(acquire_end - acquire_start).count();
	MSSQL_EXEC_DEBUG_LOG(1, "Execute: connection acquired in %ldms", (long)acquire_ms);

	if (!connection) {
		throw IOException("Failed to acquire connection from pool for context '%s'", context_name_.c_str());
	}

	// Load query timeout from settings (0 = no timeout)
	int query_timeout = LoadQueryTimeout(context);
	MSSQL_EXEC_DEBUG_LOG(1, "Execute: query_timeout=%ds", query_timeout);

	// Create result stream with the shared connection.
	// Issue #178 review: pinned-ness and the pool handle are resolved HERE, on
	// the client thread — the stream destructor may run on a worker thread and
	// must not touch the ClientContext (TSan: MetaTransaction::Get raced
	// TransactionContext::Commit).
	// By identity (review of #451): an autocommit statement may join between
	// GetConnection and here, and a pool connection labelled pinned is never
	// given back.
	const bool transaction_pinned = ConnectionProvider::IsPinnedConnection(context, mssql_catalog, connection);
	const bool reset_on_release = ConnectionProvider::ShouldResetOnRelease(context);
	auto result_stream = make_uniq<MSSQLResultStream>(
		std::move(connection), request, context_name_, mssql_catalog.ClientTranscode(), mssql_catalog.GeometryAs(),
		mssql_catalog.GetConnectionPoolHandle(), transaction_pinned, query_timeout, reset_on_release);
	result_stream->AccountMemory(BufferManager::GetBufferManager(context), mssql::OperatorBudget(context),
								 context.db->NumberOfThreads());  // spec 099
	mssql::LogInFlightBudget(context, "a stream's chunks close", result_stream->PayloadBudget());

	// Initialize the stream (sends query, waits for COLMETADATA)
	// If Initialize() throws, result_stream destructor will release connection back to pool
	auto init_start = std::chrono::steady_clock::now();
	MSSQL_EXEC_DEBUG_LOG(1, "Execute: initializing result stream...");
	if (!result_stream->Initialize()) {
		throw IOException("Failed to initialize query result stream");
	}
	auto init_end = std::chrono::steady_clock::now();
	auto init_ms = std::chrono::duration_cast<std::chrono::milliseconds>(init_end - init_start).count();
	MSSQL_EXEC_DEBUG_LOG(1, "Execute: result stream initialized in %ldms", (long)init_ms);

	auto total_end = std::chrono::steady_clock::now();
	auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(total_end - total_start).count();
	MSSQL_EXEC_DEBUG_LOG(1, "Execute: END (total %ldms)", (long)total_ms);

	return result_stream;
}

}  // namespace duckdb
