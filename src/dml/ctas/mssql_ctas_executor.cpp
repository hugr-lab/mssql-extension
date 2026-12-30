#include "dml/ctas/mssql_ctas_executor.hpp"
#include "catalog/mssql_catalog.hpp"
#include "catalog/mssql_ddl_translator.hpp"
#include "codec/clr/spatial_codec.hpp"
#include "codec/clr/spatial_validate.hpp"
#include "connection/mssql_connection_provider.hpp"
#include "connection/mssql_login_retry.hpp"
#include "copy/bcp_config.hpp"
#include "copy/bulk_load_session.hpp"
#include "copy/target_resolver.hpp"
#include "dml/insert/mssql_insert_executor.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "mssql_counters.hpp"
#include "query/mssql_simple_query.hpp"
#include "query/mssql_sql_params.hpp"
#include "tds/tds_connection.hpp"
#include "tds/tds_connection_pool.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace duckdb {
namespace mssql {

//===----------------------------------------------------------------------===//
// Debug Logging Helpers
//===----------------------------------------------------------------------===//

static int GetDebugLevel() {
	const char *env = std::getenv("MSSQL_DEBUG");
	if (!env) {
		env = std::getenv("MSSQL_DML_DEBUG");
	}
	if (!env) {
		return 0;
	}
	return std::atoi(env);
}

static void DebugLog(int level, const char *format, ...) {
	if (GetDebugLevel() < level) {
		return;
	}
	va_list args;
	va_start(args, format);
	fprintf(stderr, "[MSSQL CTAS] ");
	vfprintf(stderr, format, args);
	fprintf(stderr, "\n");
	va_end(args);
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::Initialize
//===----------------------------------------------------------------------===//

CTASExecutionState::~CTASExecutionState() {
	// No-op on paths that already released (FlushBCP success/error, AddChunkBCP
	// error). Fires only when the sink died without reaching those. Touch no
	// ClientContext here (issue #178): can run on a worker thread.
	ReleaseBCPConnectionOnError();

	// The only place a CTAS killed from OUTSIDE the sink can be cleaned up.
	//
	// AttemptCleanup used to hang off two catch blocks, in Sink and in Finalize,
	// and both of them require the sink itself to be the thing that failed. An
	// error raised anywhere else in the pipeline — a cast in the SELECT, a read
	// error on the source, a cancelled query — aborts the plan without either one
	// running, and mssql_ctas_drop_on_failure silently did nothing. That is the
	// commonest way for a CTAS to fail, since the source is usually the larger
	// half of the statement.
	//
	// The connection above is released first, so the DROP is not waiting on this
	// state's own bulk-load session.
	if (config.drop_on_failure && phase != CTASPhase::COMPLETE && phase != CTASPhase::SKIPPED) {
		AttemptCleanupNoContext();
	}
}

void CTASExecutionState::ReleaseBCPConnectionOnError() noexcept {
	// Shared mid-BCP release protocol (see ReleaseBcpConnectionOnError contract,
	// which BulkLoadSession::Abandon runs). Always a pool connection here — CTAS
	// never loads on the pinned one — so it is always returned rather than
	// dropped. A no-op when the session holds nothing.
	bcp_session.Abandon();
}

void CTASExecutionState::Initialize(MSSQLCatalog &catalog_ref, CTASTarget target_p, vector<CTASColumnDef> columns_p,
									CTASConfig config_p, bool reset_on_release_p) {
	catalog = &catalog_ref;
	pool_handle = catalog_ref.GetConnectionPoolHandle();
	reset_on_release = reset_on_release_p;
	target = std::move(target_p);
	columns = std::move(columns_p);
	config = std::move(config_p);
	phase = CTASPhase::PENDING;
	start_time = std::chrono::steady_clock::now();

	// Spec 093 T6: a geometry column's CRS that names no SRID is refused here, before the CREATE (the load takes
	// each column's SRID again, from the same type).
	for (const auto &column : columns) {
		if (column.duckdb_type.id() == LogicalTypeId::GEOMETRY) {
			codec::spatial::ColumnSridOf(column.duckdb_type, 0, column.name);
		}
	}

	// Generate DDL SQL
	ddl_sql = MSSQLDDLTranslator::TranslateCreateTableFromSchema(target.schema_name, target.table_name, columns);
	// Spec 060 D5/D9: DATA_COMPRESSION rides inside the CREATE; a clustered index
	// of either kind is its own statement and runs after it, BEFORE the load, so
	// a columnstore target takes compressed rowgroups directly instead of needing
	// a rebuild afterwards.
	{
		const string suffix = config.table_options.CreateTableSuffix();
		if (!suffix.empty()) {
			const auto terminator = ddl_sql.find_last_of(';');
			if (terminator == string::npos) {
				ddl_sql += suffix;
			} else {
				ddl_sql.insert(terminator, suffix);
			}
		}
	}
	post_ddl_sql = config.table_options.PostCreateStatement(target.schema_name, target.table_name);
	ddl_bytes = ddl_sql.size();

	DebugLog(1, "Initialized CTAS for %s (DDL: %llu bytes, %llu columns)", target.GetQualifiedName().c_str(),
			 (unsigned long long)ddl_bytes, (unsigned long long)columns.size());
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::ExecuteDDL
//===----------------------------------------------------------------------===//

void CTASExecutionState::ExecuteDDL(ClientContext &context) {
	phase = CTASPhase::DDL_EXECUTING;
	auto ddl_start = std::chrono::steady_clock::now();

	DebugLog(2, "Executing DDL: %s", ddl_sql.c_str());

	try {
		RunDDL(context, ddl_sql);
		if (!post_ddl_sql.empty()) {
			DebugLog(2, "Executing post-DDL: %s", post_ddl_sql.c_str());
			RunDDL(context, post_ddl_sql);
		}

		auto ddl_end = std::chrono::steady_clock::now();
		ddl_time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(ddl_end - ddl_start).count();

		DebugLog(1, "DDL completed in %lld ms", ddl_time_ms);

		// From here on there is a table on the server that this statement made,
		// and that mssql_ctas_drop_on_failure is entitled to remove.
		table_created = true;
		phase = CTASPhase::DDL_DONE;

		// Branch based on use_bcp setting (Spec 027)
		if (config.use_bcp) {
			// BCP mode: Initialize BCP writer and execute INSERT BULK
			DebugLog(1, "Using BCP mode for data transfer (use_bcp=true)");
			InitializeBCP(context);
			ExecuteBCPInsert(context);
			phase = CTASPhase::BCP_EXECUTING;
		} else {
			// Legacy INSERT mode
			DebugLog(1, "Using INSERT mode for data transfer (use_bcp=false)");

			// Initialize insert executor for the DML phase
			// Build MSSQLInsertTarget from our CTASColumnDef vector
			// Store in member variable so it remains valid for insert_executor's lifetime
			insert_target.catalog_name = target.catalog_name;
			insert_target.schema_name = target.schema_name;
			insert_target.table_name = target.table_name;
			insert_target.has_identity_column = false;
			insert_target.identity_column_index = 0;
			insert_target.columns.clear();
			insert_target.insert_column_indices.clear();
			// Spec 093 T6: spatial_validate's validator, bound with the first geometry column (none: null).
			shared_ptr<codec::spatial::SpatialValidator> spatial_validator;
			bool spatial_validator_bound = false;

			for (idx_t i = 0; i < columns.size(); i++) {
				MSSQLInsertColumn col;
				col.name = columns[i].name;
				col.duckdb_type = columns[i].duckdb_type;
				col.mssql_type = columns[i].mssql_type;
				if (columns[i].duckdb_type.id() == LogicalTypeId::GEOMETRY) {
					// Spec 093 T6: the statement path's literal in the SRID of the source's CRS, as the bulk wire's.
					col.srid = codec::spatial::ColumnSridOf(columns[i].duckdb_type, 0, columns[i].name);
					if (!spatial_validator_bound) {
						spatial_validator = codec::spatial::ValidatorFor(context, catalog->SpatialValidateOption());
						spatial_validator_bound = true;
					}
					col.validator = spatial_validator;
				}
				col.is_identity = false;
				col.is_nullable = columns[i].nullable;
				col.has_default = false;
				col.collation = "";
				col.precision = 0;
				col.scale = 0;
				// MAX rather than the default 0, as the value that cannot
				// truncate -- but max_length is UNREAD on this path at any
				// value, and the reason matters more than the field.
				//
				// mssql_type here is a full DECLARATION, not a type name:
				// MapLogicalTypeToCTAS returns "NVARCHAR(MAX)",
				// "VARCHAR(MAX) COLLATE ...", "nvarchar(30)". Every type test
				// BuildReadExpression uses compares the WHOLE lowercased string
				// against bare names (IsKnownSQLServerType: `lower_type ==
				// "varchar"`), so a parenthesised declaration matches none and
				// the function returns at the `!IsKnownSQLServerType` arm --
				// `CAST(ref AS NVARCHAR(MAX))` -- before NVarcharLength is ever
				// consulted. `NVARCHAR(0)` was never reachable from here
				// (roborev 1719 claimed it was; roborev 1836 corrected it).
				//
				// What a future reuser of this insert_target must fix FIRST is
				// not this field: because mssql_type carries a declaration,
				// EVERY column -- ints included -- would be cast to
				// NVARCHAR(MAX) by that same arm, and col.collation is "" below.
				// Those two, not max_length, are what make this target
				// unsuitable for a RETURNING path today.
				col.max_length = -1;
				insert_target.columns.push_back(std::move(col));
				insert_target.insert_column_indices.push_back(i);
			}

			// Build MSSQLInsertConfig from CTASConfig
			// Store in member variable so it remains valid for insert_executor's lifetime
			insert_config.batch_size = config.batch_size;
			insert_config.max_rows_per_statement = config.max_rows_per_statement;
			insert_config.max_sql_bytes = config.max_sql_bytes;

			insert_executor = make_uniq<MSSQLInsertExecutor>(context, insert_target, insert_config);

			phase = CTASPhase::INSERT_EXECUTING;
		}

	} catch (std::exception &e) {
		error_message = e.what();
		phase = CTASPhase::FAILED;
		throw;
	}
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::ExecuteDrop
//===----------------------------------------------------------------------===//

void CTASExecutionState::ExecuteDrop(ClientContext &context) {
	string drop_sql = MSSQLDDLTranslator::TranslateDropTable(target.schema_name, target.table_name);

	DebugLog(2, "Executing DROP for OR REPLACE: %s", drop_sql.c_str());

	try {
		RunDDL(context, drop_sql);
		DebugLog(1, "DROP TABLE completed for OR REPLACE");
	} catch (std::exception &e) {
		// DROP failed - rethrow with context
		throw InvalidInputException("CTAS OR REPLACE failed: could not drop existing table '%s': %s",
									target.GetQualifiedName(), ErrorData(e).RawMessage());
	}
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::TableExists
//===----------------------------------------------------------------------===//

// Spec 084 D3: the names travel as parameters of one sp_executesql RPC call, so
// one plan serves every name -- the INFORMATION_SCHEMA literal compiled anew
// (~10 ms) and cached an ad-hoc plan for each. `type IN ('U', 'V')` is what
// INFORMATION_SCHEMA.TABLES lists: tables and views. A row comes back only when
// the object exists, as before.
bool CTASExecutionState::TableExists(ClientContext &context) {
	const tds::Request check = mssql::BuildExecuteSqlRequest(
		"SELECT 1 WHERE EXISTS (SELECT 1 FROM sys.objects WHERE object_id = OBJECT_ID(QUOTENAME(@s) + N'.' + "
		"QUOTENAME(@t)) AND type IN ('U', 'V'))",
		"@s sysname, @t sysname", {{"s", target.schema_name}, {"t", target.table_name}});
	return ProbeExists(context, check, "table");
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::SchemaExists
//===----------------------------------------------------------------------===//

bool CTASExecutionState::SchemaExists(ClientContext &context) {
	const tds::Request check = mssql::BuildExecuteSqlRequest("SELECT 1 WHERE SCHEMA_ID(@s) IS NOT NULL", "@s sysname",
															 {{"s", target.schema_name}});
	return ProbeExists(context, check, "schema");
}

//===----------------------------------------------------------------------===//
// CTASExecutionState -- which connection (issue #380)
//===----------------------------------------------------------------------===//

void CTASExecutionState::ResolveConnectionMode(ClientContext &context, idx_t connection_limit) {
	// mssql_ctas_use_bcp = false (issue #451): the CTAS runs whole inside the
	// DuckDB transaction -- in autocommit the statement's own, which it joins
	// here -- as on a pool of one, rows as INSERT statements. With the bulk
	// load (the default) it commits as it loads, parallel writers and all.
	// config.use_bcp was read at planning, as the optimizer read it.
	const bool whole_in_transaction = !config.use_bcp;
	if (whole_in_transaction) {
		ConnectionProvider::JoinStatementTransaction(context, *catalog);
	}
	in_transaction = ConnectionProvider::IsInTransaction(context, *catalog);
	single_connection = in_transaction && (connection_limit <= 1 || whole_in_transaction);
	// A pool of one connection in autocommit keeps the bulk load (review of
	// #382, which found turning it off cost a local-source CTAS its 2-10x for
	// nothing): the session takes its connection on the FIRST chunk instead of
	// at init, when the source scan of this catalog -- if there is one -- has
	// been materialised and has given the connection back.
	defer_bcp_connection = !in_transaction && connection_limit <= 1;
	if (single_connection) {
		DebugLog(1, "Single-connection mode: checks, DDL and rows on the transaction's pinned connection");
		// A bulk load and the source scan cannot share the pinned connection;
		// statements can, once the optimizer has materialised that scan.
		config.use_bcp = false;
		// The CREATE is inside the transaction: ROLLBACK is the complete undo,
		// and a cleanup DROP would wait for a pool connection that is pinned.
		config.drop_on_failure = false;
	}
}

void CTASExecutionState::RunDDL(ClientContext &context, const string &sql) {
	// A pool connection, autocommitting: the table outlives a ROLLBACK, and
	// mssql_ctas_drop_on_failure is the undo (see ExecuteBCPInsert). In single-
	// connection mode the catalog runs it on the transaction's pinned connection
	// instead, as it does any catalog DDL there (issue #419).
	try {
		catalog->ExecuteDDL(context, sql, single_connection);
	} catch (...) {
		try {
			NoteTableChanged(context);	// the server may have run it: a connection lost before its answer
		} catch (...) {					// the server's error is the one to report
		}
		throw;
	}
	NoteTableChanged(context);
}

bool CTASExecutionState::ProbeExists(ClientContext &context, const tds::Request &sql, const char *what) {
	SimpleQueryResult result;
	if (in_transaction) {
		// The pinned connection sees what this transaction created or dropped,
		// and is not blocked by its schema locks (issue #380).
		auto conn = ConnectionProvider::GetConnection(context, *catalog);
		if (!conn) {
			throw IOException("Failed to get the transaction's connection to check %s existence", what);
		}
		try {
			result = MSSQLSimpleQuery::Execute(*conn, sql);
		} catch (...) {
			ConnectionProvider::ReleaseConnection(context, *catalog, conn);
			throw;
		}
		ConnectionProvider::ReleaseConnection(context, *catalog, conn);
	} else {
		auto &pool = catalog->GetConnectionPool();
		std::string why;
		mssql::LoginContextScope login_scope(&context);	 // issue #481
		auto conn = pool.Acquire(-1, &why);
		if (!conn) {
			throw IOException("Failed to acquire connection to check %s existence: %s", what, why);
		}
		try {
			result = MSSQLSimpleQuery::Execute(*conn, sql);
		} catch (...) {
			pool.Release(std::move(conn));
			throw;
		}
		pool.Release(std::move(conn));
	}
	// A failed check used to read as "does not exist" (no rows), and the CREATE
	// that followed failed with a less telling error.
	if (!result.success) {
		throw IOException("MSSQL CTAS: could not check %s existence: %s", what, result.DescribeError());
	}
	return result.HasRows();
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::FlushInserts
//===----------------------------------------------------------------------===//

void CTASExecutionState::FlushInserts(ClientContext &context) {
	// Branch based on mode (Spec 027)
	if (config.use_bcp && bcp_session.IsOwned()) {
		// BCP mode: flush remaining batch and finalize
		auto insert_start = std::chrono::steady_clock::now();

		try {
			FlushBCP(context);

			auto insert_end = std::chrono::steady_clock::now();
			insert_time_ms += std::chrono::duration_cast<std::chrono::milliseconds>(insert_end - insert_start).count();

			DebugLog(1, "BCP finalized: %llu rows in %lld ms", (unsigned long long)rows_inserted, insert_time_ms);

		} catch (std::exception &e) {
			error_message = e.what();
			throw;
		}
	} else if (insert_executor) {
		// Legacy INSERT mode
		auto insert_start = std::chrono::steady_clock::now();

		try {
			insert_executor->Finalize();
			// The executor's own total: Finalize sends the last batch, and its
			// rows used to be missing from the count CTAS reports.
			rows_inserted = insert_executor->GetTotalRowsInserted();

			auto insert_end = std::chrono::steady_clock::now();
			insert_time_ms += std::chrono::duration_cast<std::chrono::milliseconds>(insert_end - insert_start).count();

			DebugLog(1, "INSERT finalized: %llu rows in %lld ms", (unsigned long long)rows_inserted, insert_time_ms);

		} catch (std::exception &e) {
			error_message = e.what();
			throw;
		}
	}
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::AttemptCleanup
//===----------------------------------------------------------------------===//

void CTASExecutionState::AttemptCleanup(ClientContext &context) {
	// One implementation, and it is the context-free one: the DROP needs a
	// connection and a table name, never anything off the ClientContext. (It
	// is never reached on the pinned connection: single-connection mode sets
	// drop_on_failure = false, ROLLBACK being the undo.)
	AttemptCleanupNoContext();
	// Not in the context-free one: the destructor runs it, and the catalog may be gone by then.
	InvalidateCache();
}

void CTASExecutionState::AttemptCleanupNoContext() noexcept {
	if (!table_created || cleanup_attempted) {
		return;
	}
	cleanup_attempted = true;

	// The INSERT path's statement connection holds its server transaction, and
	// with it locks on the very table the DROP needs, until it is released; on
	// a pool of one it is also the only connection the DROP could take.
	// Releasing it rolls that transaction back.
	insert_executor.reset();

	auto pool = pool_handle.lock();
	if (!pool) {
		// The catalog is being torn down and took its pool with it. Nothing can
		// be sent, and a DETACH is not the moment to start reporting about it.
		return;
	}

	DebugLog(1, "Attempting cleanup DROP TABLE due to failure");

	// LOCK_TIMEOUT because this DROP is issued while the load that failed may
	// still be unwinding: the other writers hold bulk-load sessions against this
	// exact table, and their schema locks outlive the throw by however long
	// teardown takes. Without a bound the DROP waits on them indefinitely, which
	// on a failed statement means the process appears to hang. Five seconds is
	// long enough for an ordinary unwind and short enough not to look like one.
	const string drop_sql =
		"SET LOCK_TIMEOUT 5000; " + MSSQLDDLTranslator::TranslateDropTable(target.schema_name, target.table_name);

	std::shared_ptr<tds::TdsConnection> conn;
	try {
		std::string why;
		// A statement already failing: one login, no retry (issue #481).
		mssql::LoginRetryOffScope one_login;
		conn = pool->Acquire(-1, &why);
		if (!conn) {
			cleanup_error = "no connection available for cleanup DROP: " + why;
			return;
		}
		auto result = MSSQLSimpleQuery::ExecuteForCount(*conn, drop_sql);
		if (result.success) {
			DebugLog(1, "Cleanup DROP TABLE succeeded");
		} else {
			cleanup_error = result.error_message;
			DebugLog(1, "Cleanup DROP TABLE failed: %s", cleanup_error.c_str());
		}
	} catch (std::exception &e) {
		cleanup_error = e.what();
		DebugLog(1, "Cleanup DROP TABLE failed: %s", cleanup_error.c_str());
	} catch (...) {
		cleanup_error = "unknown error during cleanup DROP";
	}
	if (conn) {
		try {
			pool->Release(conn);
		} catch (...) {
			// The handle is dropped either way; a pool that cannot take it back
			// has bigger problems than this statement's cleanup.
		}
	}
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::InvalidateCache
//===----------------------------------------------------------------------===//

void CTASExecutionState::InvalidateCache() {
	if (catalog) {
		// T037 (Bug 0.2): Use point invalidation instead of full cache invalidation
		// Only invalidate the specific schema's table list, not the entire cache
		catalog->InvalidateSchemaTableSet(target.schema_name);
		DebugLog(2, "Catalog cache invalidated for schema '%s'", target.schema_name.c_str());
	}
}

void CTASExecutionState::NoteTableChanged(ClientContext &context) {
	InvalidateCache();
	if (catalog) {
		catalog->NoteTransactionChange(context, target.schema_name);
	}
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::LogMetrics
//===----------------------------------------------------------------------===//

void CTASExecutionState::LogMetrics() const {
	if (GetDebugLevel() < 1) {
		return;
	}

	auto now = std::chrono::steady_clock::now();
	auto total_time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time).count();

	fprintf(stderr, "[MSSQL CTAS] Metrics:\n");
	fprintf(stderr, "  Target: %s\n", target.GetQualifiedName().c_str());
	fprintf(stderr, "  OR REPLACE: %s\n", target.or_replace ? "yes" : "no");
	fprintf(stderr, "  IF NOT EXISTS: %s\n", target.if_not_exists ? "yes" : "no");
	fprintf(stderr, "  DDL bytes: %llu\n", (unsigned long long)ddl_bytes);
	fprintf(stderr, "  DDL time: %lld ms\n", (long long)ddl_time_ms);
	fprintf(stderr, "  Rows produced: %llu\n", (unsigned long long)rows_produced);
	fprintf(stderr, "  Rows inserted: %llu\n", (unsigned long long)rows_inserted);
	fprintf(stderr, "  INSERT time: %lld ms\n", (long long)insert_time_ms);
	fprintf(stderr, "  Total time: %lld ms\n", (long long)total_time_ms);
	fprintf(stderr, "  Phase: %s\n", GetPhaseName(phase).c_str());
	if (!error_message.empty()) {
		fprintf(stderr, "  Error: %s\n", error_message.c_str());
	}
	if (!cleanup_error.empty()) {
		fprintf(stderr, "  Cleanup error: %s\n", cleanup_error.c_str());
	}
}

//===----------------------------------------------------------------------===//
// CTASExecutionState::GetPhaseName
//===----------------------------------------------------------------------===//

string CTASExecutionState::GetPhaseName(CTASPhase phase) {
	switch (phase) {
	case CTASPhase::PENDING:
		return "PENDING";
	case CTASPhase::DDL_EXECUTING:
		return "DDL_EXECUTING";
	case CTASPhase::DDL_DONE:
		return "DDL_DONE";
	case CTASPhase::INSERT_EXECUTING:
		return "INSERT_EXECUTING";
	case CTASPhase::BCP_EXECUTING:
		return "BCP_EXECUTING";
	case CTASPhase::COMPLETE:
		return "COMPLETE";
	case CTASPhase::SKIPPED:
		return "SKIPPED";
	case CTASPhase::FAILED:
		return "FAILED";
	default:
		return "UNKNOWN";
	}
}

//===----------------------------------------------------------------------===//
// CTASObservability::Log
//===----------------------------------------------------------------------===//

void CTASObservability::Log(int level) const {
	if (GetDebugLevel() < level) {
		return;
	}

	fprintf(stderr, "[MSSQL CTAS] Observability:\n");
	fprintf(stderr, "  Target: %s\n", target_table.c_str());
	fprintf(stderr, "  OR REPLACE: %s\n", or_replace ? "yes" : "no");
	fprintf(stderr, "  DDL bytes: %llu\n", (unsigned long long)ddl_bytes);
	fprintf(stderr, "  DDL time: %lld ms\n", (long long)ddl_time_ms);
	fprintf(stderr, "  Rows produced: %llu\n", (unsigned long long)rows_produced);
	fprintf(stderr, "  Rows inserted: %llu\n", (unsigned long long)rows_inserted);
	fprintf(stderr, "  Batches: %llu\n", (unsigned long long)batches_executed);
	fprintf(stderr, "  INSERT time: %lld ms\n", (long long)insert_time_ms);
	fprintf(stderr, "  Success: %s\n", success ? "yes" : "no");
	if (!success) {
		fprintf(stderr, "  Failure phase: %s\n", failure_phase.c_str());
		fprintf(stderr, "  Error: %s\n", error_message.c_str());
	}
}

//===----------------------------------------------------------------------===//
// BCP Mode Implementation (Spec 027)
//===----------------------------------------------------------------------===//

void CTASExecutionState::InitializeBCP(ClientContext &context) {
	DebugLog(1, "Initializing BCP for CTAS: %s", target.GetQualifiedName().c_str());

	// Build BCPCopyTarget from CTASTarget
	bcp_target.catalog_name = target.catalog_name;
	bcp_target.schema_name = target.schema_name;
	bcp_target.table_name = target.table_name;
	bcp_target.DetectTempTable();

	// Convert CTASColumnDef to BCPColumnMetadata using TargetResolver
	vector<LogicalType> source_types;
	vector<string> source_names;
	for (const auto &col : columns) {
		source_types.push_back(col.duckdb_type);
		source_names.push_back(col.name);
	}

	// Use TargetResolver to generate proper BCP column metadata
	bcp_columns = TargetResolver::GenerateColumnMetadata(
		source_types, source_names, config.wire_varchar_collation, config.text_type == CTASTextType::VARCHAR,
		Catalog::GetCatalog(context, Identifier(target.catalog_name)).Cast<MSSQLCatalog>().GetDatabaseCollation());

	// Spec 093 T6: spatial_validate's validator for the geometry columns (bound now: nothing sent without it).
	shared_ptr<codec::spatial::SpatialValidator> validator;
	for (auto &col : bcp_columns) {
		if (col.IsSpatial()) {
			if (!validator) {
				validator = codec::spatial::ValidatorFor(context, catalog->SpatialValidateOption());
			}
			col.validator = validator;
		}
	}

	DebugLog(2, "BCP columns initialized: %llu columns", (unsigned long long)bcp_columns.size());
}

string CTASExecutionState::BuildInsertBulkSql() const {
	// The shared builder (spec 063 D4). CTAS used to have its own, which emitted
	// only `WITH (TABLOCK)` — so the server was told the batch size for a COPY and
	// left to guess it for a CTAS, for no reason anyone chose.
	return mssql::BuildInsertBulkSql(bcp_target, bcp_columns, config.bcp_tablock, config.bcp_flush_rows);
}

void CTASExecutionState::ExecuteBCPInsert(ClientContext &context) {
	DebugLog(1, "Executing INSERT BULK for BCP mode");

	// TABLOCK by the shape CTAS is creating (spec 057 step 1, replacing issue
	// #45's "new tables" rule). CTAS always creates its target, so the shape is
	// known without asking the server: heap unless table_options says otherwise.
	const MSSQLIndexKind shape =
		config.table_options.kind == MSSQLTableKind::COLUMNSTORE
			? MSSQLIndexKind::CLUSTERED_COLUMNSTORE
			: (config.table_options.kind == MSSQLTableKind::CLUSTERED ? MSSQLIndexKind::CLUSTERED
																	  : MSSQLIndexKind::HEAP);
	config.bcp_tablock = MSSQLResolveTablock(config.bcp_tablock_choice, shape);
	DebugLog(1, "TABLOCK=%d (choice=%d, shape=%d)", config.bcp_tablock ? 1 : 0, (int)config.bcp_tablock_choice,
			 (int)shape);

	// Straight from the pool, NOT through ConnectionProvider: CTAS never loads on
	// the connection an explicit transaction has pinned.
	//
	// It did, briefly, so that ROLLBACK would undo the rows. That bought less than
	// it cost. One connection cannot stream a result set and receive a bulk load
	// at the same time, so `BEGIN; CREATE TABLE t AS SELECT * FROM <same catalog>`
	// collided with itself and failed outright — and every CTAS in a transaction
	// was held to a single writer, because a second session would have been
	// outside the transaction anyway.
	//
	// What the pin bought was half a guarantee in any case: the CREATE TABLE is
	// DDL, sent on a pool connection, and autocommits. A rollback therefore left
	// an empty table behind rather than nothing at all.
	//
	// The undo for a table this statement CREATED is dropping it, which is
	// complete — it did not exist before the statement — and needs no shared
	// transaction. That is what mssql_ctas_drop_on_failure does.
	// Built once here, after the TABLOCK decision above: every batch boundary
	// and every parallel writer re-executes exactly this text.
	insert_bulk_sql = BuildInsertBulkSql();
	DebugLog(2, "INSERT BULK: %s", insert_bulk_sql.c_str());

	// The session adopts the connection; INSERT BULK and COLMETADATA go down it
	// on the first chunk, not here (the same deferral COPY runs — spec 075 W3).
	bcp_params.pool_handle = pool_handle;
	mssql::AccountBulkLoadMemory(bcp_params, context);	// spec 099 D7
	bcp_params.insert_bulk_sql = &insert_bulk_sql;
	bcp_params.target = &bcp_target;
	bcp_params.columns = &bcp_columns;
	bcp_params.flush_rows = config.bcp_flush_rows;
	bcp_params.collect_timings = mssql::CountersEnabled();
	bcp_params.reset_on_release = reset_on_release;
	if (defer_bcp_connection) {
		// A pool of one: the connection is taken on the first chunk (see
		// ResolveConnectionMode).
		bcp_session.DeferAdoption(bcp_params);
		DebugLog(1, "BCP session deferred: the connection is taken on the first chunk (pool of one)");
		return;
	}
	auto &pool = catalog->GetConnectionPool();
	std::string why;
	mssql::LoginContextScope login_scope(&context);	 // issue #481
	auto connection = pool.Acquire(-1, &why);
	if (!connection) {
		throw IOException("CTAS BCP: Failed to acquire connection from pool: " + why);
	}
	bcp_session.Adopt(std::move(connection), bcp_params, /*transaction_pinned=*/false);

	DebugLog(1, "BCP session ready, the stream opens on the first chunk");
}

void CTASExecutionState::AddChunkBCP(ClientContext &context, DataChunk &chunk) {
	if (bcp_session.IsDeferred()) {
		mssql::LoginContextScope login_scope(&context);	 // issue #481
		bcp_session.AdoptDeferred();
	}
	if (!bcp_session.IsOwned()) {
		throw InternalException("CTAS BCP: bulk-load session not initialized");
	}

	if (chunk.size() == 0) {
		return;
	}

	DebugLog(2, "AddChunkBCP: %llu rows (batch has %llu rows)", (unsigned long long)chunk.size(),
			 (unsigned long long)bcp_session.RowsInBatch());

	try {
		// Encode + send, and at the threshold the batch's DONE, the server's
		// confirmation and the next INSERT BULK — all inside the session.
		const auto written = bcp_session.Write(chunk);
		rows_produced += written.rows_written;
		rows_inserted += written.rows_confirmed;
		counter_encode_ns += written.encode_ns;
		counter_flush_ns += written.flush_ns;
		if (written.flushed) {
			DebugLog(1, "BCP batch flushed: %llu rows confirmed", (unsigned long long)written.rows_confirmed);
		}
	} catch (...) {
		// Row encode or batch flush failed mid-BCP-stream (e.g. the #177
		// DECIMAL(38,0) range guard). Close and return the connection before
		// the error propagates so the server rolls back the bulk load and
		// releases its locks.
		ReleaseBCPConnectionOnError();
		throw;
	}
}

void CTASExecutionState::FlushBCP(ClientContext &context) {
	if (!bcp_session.IsOwned()) {
		return;
	}

	DebugLog(1, "FlushBCP: finalizing with %llu rows in current batch", (unsigned long long)bcp_session.RowsInBatch());

	try {
		// The final DONE (sent even for zero rows when the stream is open), the
		// server's confirmation, and the connection back to the pool. Never the
		// pinned connection, so this is a real release and not the provider's
		// no-op. On failure the session releases the connection the error way —
		// closed, not reused — and rethrows.
		const idx_t confirmed = bcp_session.Finish();
		rows_inserted += confirmed;
		DebugLog(1, "BCP completed: %llu total rows transferred", (unsigned long long)rows_inserted);
	} catch (std::exception &) {
		ReleaseBCPConnectionOnError();
		throw;
	}
}

}  // namespace mssql
}  // namespace duckdb
