#include "copy/copy_function.hpp"
#include "catalog/mssql_column_names.hpp"
#include "codec/clr/spatial_codec.hpp"
#include "codec/clr/spatial_validate.hpp"
#include "connection/mssql_login_retry.hpp"
#include "connection/mssql_settings.hpp"

#include <mutex>

#include "catalog/mssql_catalog.hpp"
#include "codec/target_string_type.hpp"
#include "connection/mssql_connection_provider.hpp"
#include "copy/bcp_config.hpp"
#include "copy/bcp_writer.hpp"
#include "copy/target_resolver.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "mssql_counters.hpp"
#include "query/mssql_simple_query.hpp"
#include "tds/tds_connection.hpp"
#include "tds/tds_types.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

namespace duckdb {

//===----------------------------------------------------------------------===//
// Debug Logging
//===----------------------------------------------------------------------===//

static int GetCopyDebugLevel() {
	const char *env = std::getenv("MSSQL_DEBUG");
	if (!env) {
		return 0;
	}
	return std::atoi(env);
}

static void CopyDebugLog(int level, const char *format, ...) {
	if (GetCopyDebugLevel() < level) {
		return;
	}
	va_list args;
	va_start(args, format);
	fprintf(stderr, "[MSSQL COPY] ");
	vfprintf(stderr, format, args);
	fprintf(stderr, "\n");
	fflush(stderr);	 // Ensure output is flushed before potential crash
	va_end(args);
}

// High-resolution timer for performance analysis
using Clock = std::chrono::high_resolution_clock;
using CopyTimePoint = std::chrono::time_point<Clock>;

// Nanoseconds, deliberately. Spec 055 D0 found the read path accumulating
// per-chunk intervals through duration_cast<microseconds>, which truncated every
// short interval to zero and made the phase it measured report approximately
// nothing. Accumulate ns; divide at print time.
static uint64_t ElapsedNs(CopyTimePoint start) {
	auto end = Clock::now();
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
}

//===----------------------------------------------------------------------===//
// MSSQL Copy Function Registration
//===----------------------------------------------------------------------===//

// Declare supported COPY options for 'bcp' format
static void BCPListCopyOptions(ClientContext &context, CopyOptionsInput &input) {
	auto &copy_options = input.options;
	// CREATE_TABLE: Create destination table if it doesn't exist (default: true)
	copy_options["create_table"] = CopyOption(LogicalType::BOOLEAN, CopyOptionMode::WRITE_ONLY);
	// OVERWRITE: Drop and recreate table if it exists (default: false)
	copy_options["replace"] = CopyOption(LogicalType::BOOLEAN, CopyOptionMode::WRITE_ONLY);
	// FLUSH_ROWS: Number of rows before flushing to SQL Server (default: 100000)
	copy_options["flush_rows"] = CopyOption(LogicalType::BIGINT, CopyOptionMode::WRITE_ONLY);
	// TABLOCK: Use table-level lock for better performance (default: false, from mssql_copy_tablock)
	copy_options["tablock"] = CopyOption(LogicalType::BOOLEAN, CopyOptionMode::WRITE_ONLY);
	// STRING_LENGTH: length for unannotated VARCHAR columns this COPY creates
	// (default: 0 = MAX, from mssql_default_string_length). Spec 060 D8.
	copy_options["string_length"] = CopyOption(LogicalType::BIGINT, CopyOptionMode::WRITE_ONLY);
	// TABLE_KIND: HEAP (default) or COLUMNSTORE for a table this COPY creates,
	// over mssql_default_table_kind. Spec 060 D8.
	copy_options["table_kind"] = CopyOption(LogicalType::VARCHAR, CopyOptionMode::WRITE_ONLY);
	// TRUNCATE: empty an existing target before loading, keeping its definition
	// (default: false). Spec 060 D7.
	copy_options["truncate"] = CopyOption(LogicalType::BOOLEAN, CopyOptionMode::WRITE_ONLY);
	// SPATIAL_VALIDATE: the spatial extension's ST_IsValid decides a geometry / geography value's valid flag
	// too, over the ATTACH option and mssql_spatial_validate. Spec 093 T6.
	copy_options["spatial_validate"] = CopyOption(LogicalType::BOOLEAN, CopyOptionMode::WRITE_ONLY);
}

void RegisterMSSQLCopyFunctions(ExtensionLoader &loader) {
	CopyFunction bcp_copy("bcp");

	// Set up the copy options callback
	bcp_copy.copy_options = BCPListCopyOptions;

	// Set up the copy-to callbacks
	bcp_copy.copy_to_bind = mssql::BCPCopyBind;
	bcp_copy.copy_to_initialize_global = mssql::BCPCopyInitGlobal;
	bcp_copy.copy_to_initialize_local = mssql::BCPCopyInitLocal;
	bcp_copy.copy_to_sink = mssql::BCPCopySink;
	bcp_copy.copy_to_combine = mssql::BCPCopyCombine;
	bcp_copy.copy_to_finalize = mssql::BCPCopyFinalize;
	bcp_copy.execution_mode = mssql::BCPCopyExecutionMode;

	// Extension info
	bcp_copy.extension = "mssql";

	loader.RegisterFunction(bcp_copy);

	CopyDebugLog(1, "Registered 'bcp' COPY function");
}

//===----------------------------------------------------------------------===//
// MSSQLCopyGlobalState destructor - last-resort connection release (issue #191)
//===----------------------------------------------------------------------===//

MSSQLCopyGlobalState::~MSSQLCopyGlobalState() {
	// `connection` is non-null only if BCPCopyInitGlobal threw before handing it
	// to `shared` (its own error helper resets it on the paths it owns). After
	// that hand-over the session holds the connection and releases it itself on
	// every path — Finish, Abandon, or its own destructor when the sink threw
	// and copy_to_finalize was never called (see the contract note on the
	// declaration).
	//
	// Shared mid-BCP release protocol (see ReleaseBcpConnectionOnError contract) — worker-thread
	// safe per issue #178 / PR #179.
	mssql::ReleaseBcpConnectionOnError(connection, pool_handle, transaction_pinned, reset_on_release);
}

namespace mssql {

//===----------------------------------------------------------------------===//
// BCPCopyBind - Parse target URL and options
//===----------------------------------------------------------------------===//

// Verify catalog exists and is an MSSQL catalog
static void RequireMSSQLCatalog(ClientContext &context, const string &catalog_name) {
	try {
		auto &catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
		if (catalog.GetCatalogType() != "mssql") {
			throw InvalidInputException(
				"MSSQL COPY: Catalog '%s' is not an MSSQL catalog (type: %s). "
				"The 'bcp' format can only be used with attached MSSQL databases.",
				catalog_name, catalog.GetCatalogType());
		}
	} catch (CatalogException &e) {
		throw InvalidInputException(
			"MSSQL COPY: Catalog '%s' not found. "
			"Use ATTACH '<connection_string>' AS %s (TYPE mssql) first.",
			catalog_name, catalog_name);
	}
}

// Catalog syntax: catalog.schema.table or catalog.table or catalog..#temp
static BCPCopyTarget ResolveCatalogSyntaxTarget(ClientContext &context, const string &target_path) {
	vector<string> parts = StringUtil::Split(target_path, '.');

	if (parts.size() < 2 || parts.size() > 3) {
		throw InvalidInputException(
			"MSSQL COPY: Invalid target format. Use either:\n"
			"  - URL syntax: 'mssql://<catalog>/<schema>/<table>'\n"
			"  - Catalog syntax: <catalog>.<schema>.<table> or <catalog>.<table>\n"
			"  - Temp table: <catalog>..#temp_table (empty schema)\n"
			"Got: %s",
			target_path);
	}

	string catalog_name = parts[0];
	string schema_name;
	string table_name;
	bool allow_empty_schema = false;

	if (parts.size() == 2) {
		// catalog.table - no schema: ResolveCatalog gives it the catalog's
		// default schema (`dbo` unless ATTACH set one, issue #322)
		table_name = parts[1];
	} else {
		// catalog.schema.table or catalog..#temp (empty schema)
		schema_name = parts[1];
		table_name = parts[2];
		// If schema is empty, this is the catalog..#temp syntax
		allow_empty_schema = schema_name.empty();
	}

	RequireMSSQLCatalog(context, catalog_name);

	// Use ResolveCatalog to create the target
	auto target = TargetResolver::ResolveCatalog(context, catalog_name, schema_name, table_name, allow_empty_schema);

	CopyDebugLog(1, "BCPCopyBind: resolved catalog syntax: catalog='%s', schema='%s', table='%s', empty_schema=%d",
				 catalog_name.c_str(), schema_name.c_str(), table_name.c_str(), allow_empty_schema ? 1 : 0);
	return target;
}

// Spec 060 D8: per-statement override of mssql_default_string_length.
static int32_t StringLengthOption(const Value &value) {
	const int64_t raw = BigIntValue::Get(value);
	if (raw < 0) {
		throw InvalidInputException("MSSQL COPY: string_length must be >= 0 (0 = MAX), got %lld", (long long)raw);
	}
	return raw == 0 ? 0 : static_cast<int32_t>(std::min<int64_t>(raw, INT32_MAX));
}

// One COPY option over the settings' defaults, by its lowercased name.
static void ApplyCopyOption(BCPCopyConfig &config, const string &loption, const vector<Value> &values) {
	if (loption == "create_table") {
		config.create_table = BooleanValue::Get(values[0]);
		CopyDebugLog(2, "BCPCopyBind: set create_table=%d", config.create_table ? 1 : 0);
	} else if (loption == "replace") {
		config.overwrite = BooleanValue::Get(values[0]);
		CopyDebugLog(2, "BCPCopyBind: set replace=%d", config.overwrite ? 1 : 0);
	} else if (loption == "flush_rows") {
		config.flush_rows = static_cast<idx_t>(BigIntValue::Get(values[0]));
	} else if (loption == "tablock") {
		// A per-statement `tablock` option is by definition explicit, so it
		// resolves to ON/OFF and never to AUTO — this is the one place the old
		// `tablock_explicit` flag was set correctly.
		config.tablock_choice = BooleanValue::Get(values[0]) ? MSSQLTablockChoice::ON : MSSQLTablockChoice::OFF;
	} else if (loption == "truncate") {
		config.truncate = BooleanValue::Get(values[0]);
	} else if (loption == "spatial_validate") {
		config.spatial_validate = BooleanValue::Get(values[0]) ? 1 : 0;
	} else if (loption == "table_kind") {
		config.table_options.ApplyOption("table_kind", values[0].ToString());
	} else if (loption == "string_length") {
		config.default_string_length = StringLengthOption(values[0]);
	}
	// Ignore unknown options (may be standard COPY options)
}

unique_ptr<FunctionData> BCPCopyBind(ClientContext &context, CopyFunctionBindInput &input,
									 const vector<Identifier> &names, const vector<LogicalType> &sql_types) {
	auto bind_data = make_uniq<MSSQLCopyBindData>();

	// Store source schema info
	bind_data->source_types = sql_types;
	bind_data->source_names.reserve(names.size());
	for (auto &n : names) {
		bind_data->source_names.push_back(n.GetIdentifierName());
	}
	// Spec 093 T6: a geometry column's CRS that names no SRID is refused here, before anything is sent (a table
	// COPY creates included).
	for (idx_t i = 0; i < sql_types.size(); i++) {
		if (sql_types[i].id() == LogicalTypeId::GEOMETRY) {
			mssql::codec::spatial::ColumnSridOf(sql_types[i], 0, bind_data->source_names[i]);
		}
	}

	// Get the file path (which is actually our target URL or catalog path for MSSQL)
	const string &target_path = input.info.file_path;

	CopyDebugLog(1, "BCPCopyBind: target='%s', columns=%llu", target_path.c_str(), (unsigned long long)names.size());

	// Parse the target - supports two syntaxes:
	// 1. URL syntax: mssql://<catalog>/<schema>/<table>
	// 2. Catalog syntax: <catalog>.<schema>.<table> or <catalog>.<table>
	if (StringUtil::StartsWith(target_path, "mssql://")) {
		// URL syntax
		bind_data->target = TargetResolver::ResolveURL(context, target_path);
	} else {
		bind_data->target = ResolveCatalogSyntaxTarget(context, target_path);
	}

	bind_data->catalog_name = bind_data->target.catalog_name;

	// Load config from settings FIRST as defaults
	bind_data->config = LoadBCPCopyConfig(context);

	// Then let COPY options override
	CopyDebugLog(2, "BCPCopyBind: parsing %llu options", (unsigned long long)input.info.options.size());
	for (auto &option : input.info.options) {
		auto loption = StringUtil::Lower(option.first.GetIdentifierName());
		CopyDebugLog(2, "BCPCopyBind: option '%s' (lower: '%s')", option.first.c_str(), loption.c_str());

		ApplyCopyOption(bind_data->config, loption, option.second);
	}

	// Fabric Data Warehouse has no nvarchar type at all, so the setting cannot be
	// honoured there and nvarchar(max) — the default everywhere else — is refused
	// by the server. Verified against a live warehouse.
	{
		auto &target_catalog =
			Catalog::GetCatalog(context, Identifier(bind_data->target.catalog_name)).Cast<MSSQLCatalog>();
		if (target_catalog.RequiresSingleByteText()) {
			bind_data->config.text_type_varchar = true;
		}
	}

	// Spec 060: stamp the session's default target type onto every unannotated
	// VARCHAR here, once, so table creation, the INSERT BULK declaration and the
	// encoder's length guard all read one annotation. A column that already
	// states its own type — from a cast or carried from an attached source by the
	// catalog — is left alone. The collation is filled in later by
	// ValidateTarget, which is where a connection exists to ask the server.
	//
	// On Fabric the column has to be what a warehouse can hold (spec 092). An existing
	// table's own columns are read from the server instead, so a COPY into one is unaffected.
	auto &copy_target_catalog =
		Catalog::GetCatalog(context, Identifier(bind_data->target.catalog_name)).Cast<MSSQLCatalog>();
	for (auto &type : bind_data->source_types) {
		type = copy_target_catalog.CreatedColumnType(type);
		type = mssql::codec::ApplyDefaultStringType(type, !bind_data->config.text_type_varchar,
													bind_data->config.default_string_length, string());
	}

	CopyDebugLog(1, "BCPCopyBind: config flush_rows=%llu, create_table=%d, overwrite=%d, tablock=%d",
				 (unsigned long long)bind_data->config.flush_rows, bind_data->config.create_table ? 1 : 0,
				 bind_data->config.overwrite ? 1 : 0, bind_data->config.tablock ? 1 : 0);

	return std::move(bind_data);
}

//===----------------------------------------------------------------------===//
// BCPCopyInitGlobal - Acquire connection, send INSERT BULK, start BCP
//===----------------------------------------------------------------------===//

// Release the connection when the init fails before the shared session has it
static void ReleaseConnectionOnInitError(ClientContext &context, MSSQLCatalog &mssql_catalog,
										 MSSQLCopyGlobalState &gstate) {
	if (gstate.connection) {
		CopyDebugLog(2, "BCPCopyInitGlobal: releasing connection due to error");
		// Ensure connection is in Idle state before releasing
		if (gstate.connection->GetState() == tds::ConnectionState::Executing) {
			gstate.connection->TransitionState(tds::ConnectionState::Executing, tds::ConnectionState::Idle);
		}
		bool in_transaction = ConnectionProvider::IsInTransaction(context, mssql_catalog);
		if (in_transaction) {
			ConnectionProvider::ReleaseConnection(context, mssql_catalog, gstate.connection);
		} else {
			mssql_catalog.GetConnectionPool().Release(gstate.connection);
		}
		gstate.connection.reset();
	}
}

// Check connection is in Idle state
static void RequireIdleConnection(tds::TdsConnection &connection) {
	if (connection.GetState() != tds::ConnectionState::Idle) {
		auto state = connection.GetState();
		string state_str = tds::ConnectionStateToString(state);

		// Provide specific error messages based on connection state
		if (state == tds::ConnectionState::Executing) {
			throw InvalidInputException(
				"MSSQL COPY: Connection is busy executing another query. "
				"This can happen if you're reading from an MSSQL table (via mssql_scan) "
				"and writing to the same MSSQL database within a transaction. "
				"Either: (1) Read data into a local table first, then COPY to MSSQL, or "
				"(2) Use separate transactions for reading and writing. "
				"Connection state: %s",
				state_str);
		} else {
			throw InvalidInputException(
				"MSSQL COPY: Connection is not ready for BCP operation (state: %s). "
				"The connection may be in an error state or performing another operation.",
				state_str);
		}
	}
}

// Point invalidation: invalidate schema's table list if table was created/dropped
// This ensures the new table schema is visible for subsequent queries
static void InvalidateTargetSchema(ClientContext &context, MSSQLCatalog &mssql_catalog,
								   const MSSQLCopyBindData &bdata) {
	if (!bdata.target.IsTempTable() && (bdata.config.create_table || bdata.config.overwrite)) {
		mssql_catalog.InvalidateSchemaTableSet(bdata.target.schema_name);
		mssql_catalog.NoteTransactionChange(context, bdata.target.schema_name);
		CopyDebugLog(2, "BCPCopyInitGlobal: schema '%s' table list invalidated after table creation/modification",
					 bdata.target.schema_name.c_str());
	}
}

// Spec 093 T2: a VARIANT column the load creates writes its string values under the database's
// collation. The catalog's is empty when it never read it (catalog false) or its query failed;
// then this COPY's own connection is asked, once, and only when a VARIANT is loaded. Empty again
// (the read failed too) gives Latin1_General_100_BIN2_UTF8 (codec::variant::StringCollationBytes).
static string VariantCollation(MSSQLCatalog &mssql_catalog, tds::TdsConnection &connection,
							   const vector<LogicalType> &source_types) {
	const auto &known = mssql_catalog.GetDatabaseCollation();
	bool has_variant = false;
	for (const auto &type : source_types) {
		has_variant = has_variant || type.id() == LogicalTypeId::VARIANT;
	}
	if (!known.empty() || !has_variant) {
		return known;
	}
	return MSSQLSimpleQuery::ExecuteScalar(connection,
										   "SELECT CONVERT(sysname, DATABASEPROPERTYEX(DB_NAME(), 'Collation'))");
}

// Columns whose pair bind admitted for the all-NULL case only —
// TYPED sources; see BCPCopyConfig::null_only_columns. Mark the
// target metadata so PrepareColumnStates verifies the mask per
// chunk and routes them through the NullOnly path. A bare
// `NULL AS col` is a different case, decided by DropUnloadedColumns from its
// SQLNULL source type.
// By the target's DuckDB names, as the source names them (issue #572).
static void MarkNullOnlyColumns(vector<BCPColumnMetadata> &columns, const vector<string> &null_only_columns) {
	std::vector<std::string> server_names;
	for (const auto &col : columns) {
		server_names.push_back(col.name);
	}
	const auto duckdb_names = mssql::DuckDBColumnNames(server_names);
	for (const auto &nn : null_only_columns) {
		for (idx_t c = 0; c < columns.size(); c++) {
			if (StringUtil::Lower(duckdb_names[c]) == nn) {
				columns[c].null_only_source = true;
			}
		}
	}
}

// Issue #125: Drop target columns that have no matching source column (by name).
// These are columns the server fills itself — IDENTITY, DEFAULT-valued, or
// computed columns the source intentionally omits. INSERT BULK only needs the
// columns actually being loaded; SQL Server auto-generates the rest. Previously
// every target column was declared, so an unmapped IDENTITY column had NULL
// streamed into it and the load failed ("Cannot insert the value NULL into
// column ..." / "Incorrect syntax near the keyword 'with'").
// `dropped_null_only` counts the columns dropped for a constant NULL source.
static void DropUnloadedColumns(vector<BCPColumnMetadata> &columns, vector<int32_t> &column_mapping,
								const vector<LogicalType> &source_types, idx_t &dropped_null_only) {
	vector<BCPColumnMetadata> mapped_columns;
	vector<int32_t> mapped_mapping;
	mapped_columns.reserve(columns.size());
	mapped_mapping.reserve(column_mapping.size());
	for (idx_t i = 0; i < columns.size(); i++) {
		// column_mapping[i] is the source-column index feeding target column i,
		// or -1 when no source column matches it by name. Keep only the mapped
		// (>= 0) target columns; the -1 entries are server-generated (IDENTITY,
		// DEFAULT, computed) and must be left out of INSERT BULK entirely.
		if (column_mapping[i] >= 0) {
			// Issue #353 review: a column the wire cannot carry, fed by a source
			// that is a CONSTANT NULL — `NULL AS g`, which is how one says "leave
			// this column alone" and which loaded before #353 (by accident: the
			// sys.types join hid the column entirely).
			//
			// It cannot be declared and sent as NULLs: the type mapping gives it
			// the VARCHAR fallback and an nvarchar column against a geometry
			// target makes the server refuse the whole INSERT BULK. So it is
			// dropped from the load exactly like an unmatched column and the
			// server fills it.
			//
			// The test is the SOURCE TYPE, not `null_only_source`. Bind marks
			// null_only_source for any pair it cannot type-check, which includes
			// a fully typed source that merely happens to start with NULLs — and
			// dropping THAT would turn a refusal at init into a refusal on
			// whichever chunk first carries a value, by which point earlier
			// batches have committed. A partial write is the wrong answer to a
			// silent-data-loss issue. DuckDB types a bare NULL as SQLNULL and
			// keeps it that way to here (measured), and a SQLNULL column has no
			// other value it could hold, so this drop cannot lose anything.
			const auto &col = columns[i];
			const idx_t src = static_cast<idx_t>(column_mapping[i]);
			if (col.bulk_unsupported && src < source_types.size() && source_types[src].id() == LogicalTypeId::SQLNULL) {
				dropped_null_only++;
				CopyDebugLog(1,
							 "BCPCopyInitGlobal: omitting target column '%s' (%s) from INSERT BULK "
							 "(constant NULL source; the wire cannot carry this type)",
							 col.name.c_str(), col.server_type_name.c_str());
				continue;
			}
			mapped_columns.push_back(columns[i]);
			mapped_mapping.push_back(column_mapping[i]);
		} else {
			CopyDebugLog(1,
						 "BCPCopyInitGlobal: omitting target column '%s' from INSERT BULK "
						 "(no matching source column; server-generated, e.g. IDENTITY/DEFAULT)",
						 columns[i].name.c_str());
		}
	}
	columns = std::move(mapped_columns);
	column_mapping = std::move(mapped_mapping);
}

// Check if we need to use column mapping (i.e., not a 1:1 positional match)
// Mapping is needed if: column counts differ, or any mapping != position
static bool NeedsColumnMapping(idx_t source_count, idx_t target_count, const vector<int32_t> &column_mapping) {
	bool need_column_mapping = (source_count != target_count);
	if (!need_column_mapping) {
		for (idx_t i = 0; i < column_mapping.size(); i++) {
			if (column_mapping[i] != static_cast<int32_t>(i)) {
				need_column_mapping = true;
				break;
			}
		}
	}
	return need_column_mapping;
}

// The load's columns from the target table's own: its metadata (the read ValidateTarget made, else
// one read here), the null-only marks, the source-to-target mapping, and the columns no source
// feeds dropped. Whatever this throws, ResolveLoadColumns takes for "no metadata yet".
static void UseTargetColumns(tds::TdsConnection &connection, const MSSQLCopyBindData &bdata,
							 MSSQLCopyGlobalState &gstate, vector<BCPColumnMetadata> &existing_columns,
							 idx_t &dropped_null_only) {
	gstate.columns = !existing_columns.empty()
						 ? std::move(existing_columns)
						 : TargetResolver::GetExistingTableColumnMetadata(connection, bdata.target);
	CopyDebugLog(1, "BCPCopyInitGlobal: using target table column metadata (%llu columns)",
				 (unsigned long long)gstate.columns.size());

	MarkNullOnlyColumns(gstate.columns, bdata.config.null_only_columns);

	// Build column mapping from source to target
	gstate.column_mapping = TargetResolver::BuildColumnMapping(bdata.source_names, gstate.columns);

	DropUnloadedColumns(gstate.columns, gstate.column_mapping, bdata.source_types, dropped_null_only);

	if (NeedsColumnMapping(bdata.source_names.size(), gstate.columns.size(), gstate.column_mapping)) {
		CopyDebugLog(1, "BCPCopyInitGlobal: using column mapping (source: %llu cols, target: %llu cols)",
					 (unsigned long long)bdata.source_names.size(), (unsigned long long)gstate.columns.size());
	}
}

// Generate column metadata for BCP
// For existing tables (not created or replaced), we MUST use the target table's column types
// for COLMETADATA. The BCP protocol requires COLMETADATA to match the target table exactly.
// For newly created tables, we use source types since the table was created from them.
//
// "Nothing left to load" has to be raised OUTSIDE the try below, because
// that block ends in a bare `catch (...)` meant for "the table was just
// created and has no metadata yet" — a throw inside it silently becomes a
// fallback to source-derived metadata, which is how a geometry column came
// to be declared varbinary(max) and the server answered "Invalid column
// type from bcp client" instead of our message. Two ways to get here now,
// and they are different user errors, so they carry different text.
// So this answers whether the target's metadata was used, and counts the constant-NULL drops,
// for RefuseNothingToLoad.
static bool ResolveLoadColumns(MSSQLCatalog &mssql_catalog, const MSSQLCopyBindData &bdata,
							   MSSQLCopyGlobalState &gstate, vector<BCPColumnMetadata> &existing_columns,
							   idx_t &dropped_null_only) {
	bool need_target_metadata = !bdata.config.overwrite;
	bool target_metadata_used = false;
	if (need_target_metadata) {
		// Try to get target column metadata - this will work for existing tables
		try {
			UseTargetColumns(*gstate.connection, bdata, gstate, existing_columns, dropped_null_only);
			target_metadata_used = true;
		} catch (...) {
			// If we can't get target metadata (e.g., table was just created), use source types
			gstate.columns = TargetResolver::GenerateColumnMetadata(
				bdata.source_types, bdata.source_names, bdata.config.wire_varchar_collation,
				bdata.config.text_type_varchar,
				VariantCollation(mssql_catalog, *gstate.connection, bdata.source_types));
			CopyDebugLog(1, "BCPCopyInitGlobal: using source column metadata (%llu columns)",
						 (unsigned long long)gstate.columns.size());
		}
	} else {
		// Table was replaced or created, use source types
		gstate.columns = TargetResolver::GenerateColumnMetadata(
			bdata.source_types, bdata.source_names, bdata.config.wire_varchar_collation, bdata.config.text_type_varchar,
			VariantCollation(mssql_catalog, *gstate.connection, bdata.source_types));
		CopyDebugLog(1, "BCPCopyInitGlobal: using source column metadata (table created/replaced)");
	}
	return target_metadata_used;
}

// Issue #353: a target column whose type the bulk wire cannot carry, still
// present after the unmatched-column drop above — which means a source
// column feeds it by name.
//
// This runs OUTSIDE ResolveLoadColumns' try on purpose. That block ends in a bare
// `catch (...)` meant for "the table was just created and has no metadata
// yet", and it swallows everything: a refusal thrown inside it silently
// became a fallback to source-derived metadata, which declared a geometry
// column as varbinary(max) and let the server answer "Invalid column type
// from bcp client" instead. Measured while writing this.
//
// Until #353 such a column never got here at all: the metadata query's
// INNER JOIN to sys.types dropped every CLR UDT, so the source column was
// ignored and its values were lost with no error. A column NO source feeds
// is still left out of the load, exactly as before, and so is one fed by a
// constant NULL.
//
// This is the ONLY place such a column is refused, and it runs before a
// single row is encoded — so a COPY that is going to fail for this reason
// writes nothing at all, rather than committing the batches that happened
// to precede the first non-NULL value.
static void RefuseUnsupportedColumns(const vector<BCPColumnMetadata> &columns, const BCPCopyTarget &target) {
	for (const auto &col : columns) {
		if (!col.bulk_unsupported) {
			continue;
		}
		throw InvalidInputException(
			"MSSQL COPY: column '%s' of table '%s' has type %s, which the bulk-load wire cannot "
			"carry — its wire form is SQL Server's own, not the bytes a DuckDB value holds. "
			"Use INSERT for this table, or leave the column out of the source. A literal, "
			"uncast `NULL AS %s` is also accepted — the column is then dropped from the load "
			"exactly like an omitted one and the SERVER fills it: with NULL, with its DEFAULT, "
			"or with a generated value for a rowversion, and a NOT NULL column without a "
			"default fails there — but a TYPED null is not: `CAST(NULL AS VARCHAR) AS %s`, or "
			"an all-NULL column read from a table or a file, carries a type and lands here "
			"with everything else.",
			col.name, target.GetFullyQualifiedName(), col.server_type_name, col.name, col.name);
	}
}

// Nothing left to load. Deliberately outside the try, per the note above:
// inside it, both of these became a silent fallback to source-derived
// metadata. They are different mistakes and say so.
static void RefuseNothingToLoad(bool target_metadata_used, const vector<BCPColumnMetadata> &columns,
								idx_t dropped_null_only, const BCPCopyTarget &target) {
	if (target_metadata_used && columns.empty()) {
		if (dropped_null_only > 0) {
			throw InvalidInputException(
				"MSSQL COPY: every source column that matches target table '%s' feeds a column the "
				"bulk-load wire cannot carry and was given a constant NULL, so there is nothing to "
				"load. Drop those columns from the source, or give the statement a column the target "
				"can take.",
				target.GetFullyQualifiedName());
		}
		throw InvalidInputException(
			"MSSQL COPY: no source columns match target table '%s' by name; "
			"nothing to load. Ensure source column names match the target's columns.",
			target.GetFullyQualifiedName());
	}
}

// TABLOCK by the target's shape (spec 057 step 1, replacing issue #45's
// "new tables" rule). ValidateTarget set target_shape — from
// sys.indexes for an existing table, from what we just created otherwise.
static void ResolveTablock(BCPCopyConfig &config) {
	config.tablock = MSSQLResolveTablock(config.tablock_choice, config.target_shape);
	CopyDebugLog(1, "BCPCopyInitGlobal: TABLOCK=%d (choice=%d, target_shape=%d, new_table=%d)", config.tablock ? 1 : 0,
				 (int)config.tablock_choice, (int)config.target_shape, config.is_new_table ? 1 : 0);
}

// How many bulk-load sessions this COPY may open, and on whose connection
// (spec 057 step 7; resolved by one shared function since spec 063 D1,
// because COPY derived this inline and CTAS derived it again, differently).
//
// COPY answers JoinsTransaction: it may be loading into a table that
// existed before the statement, whose rows nothing else can undo, so
// inside a transaction the transaction has to own the load — and a second
// writer would sit outside it and not roll back with the rest. A
// correctness question, not a tuning one.
static idx_t ParallelWriterLimit(ClientContext &context, MSSQLCatalog &mssql_catalog, const BCPCopyTarget &target,
								 bool transaction_pinned) {
	const int64_t configured = MSSQLSettingInt(context, "mssql_copy_parallel_writers");
	const auto policy =
		MSSQLResolveLoadPolicy(target.is_temp_table, transaction_pinned, MSSQLLoadTransactionRole::JoinsTransaction,
							   configured, static_cast<uint64_t>(context.db->NumberOfThreads()),
							   static_cast<uint64_t>(mssql_catalog.GetConnectionLimit()));
	return static_cast<idx_t>(policy.max_writers);
}

// The connection is the session's from here: the last step of init, so
// every throw before it still goes through ReleaseConnectionOnInitError and
// every release after this point is the session's.
static void HandConnectionToSession(ClientContext &context, MSSQLCatalog &mssql_catalog, MSSQLCopyBindData &bdata,
									MSSQLCopyGlobalState &gstate, bool defer_connection) {
	BulkLoadSessionParams params;
	AccountBulkLoadMemory(params, context);	 // spec 099 D7
	params.pool_handle = gstate.pool_handle;
	params.insert_bulk_sql = &gstate.insert_bulk_sql;
	params.target = &bdata.target;
	params.columns = &gstate.columns;
	params.column_mapping = &gstate.column_mapping;
	params.flush_rows = bdata.config.flush_rows;
	params.collect_timings = mssql::CountersEnabled();
	params.reset_on_release = gstate.reset_on_release;
	if (defer_connection) {
		gstate.deferred_params = params;
		gstate.shared.DeferAdoption(gstate.deferred_params);
		ConnectionProvider::ReleaseConnection(context, mssql_catalog, std::move(gstate.connection));
	} else {
		gstate.shared.Adopt(std::move(gstate.connection), params, gstate.transaction_pinned);
	}
	gstate.connection.reset();
}

// Everything the init does on its connection, in order: the target checked or created, the load's
// columns, TABLOCK, the INSERT BULK text, the writer limit, and the connection handed to the shared
// session. A throw leaves the connection in `gstate` for the caller to release.
static void PrepareLoad(ClientContext &context, MSSQLCatalog &mssql_catalog, MSSQLCopyBindData &bdata,
						MSSQLCopyGlobalState &gstate, bool defer_connection) {
	RequireIdleConnection(*gstate.connection);

	// Check if we're in a DuckDB transaction - warn about potential issues
	bool in_transaction = ConnectionProvider::IsInTransaction(context, mssql_catalog);
	if (in_transaction) {
		CopyDebugLog(1,
					 "BCPCopyInitGlobal: Running COPY within a transaction. "
					 "If COPY fails mid-stream, partial data may be committed. "
					 "For atomic bulk loads, ensure the COPY completes successfully before COMMIT.");
	}

	// Validate target and optionally create table
	// The target's columns when it existed: read once, there, and the COLMETADATA built from that read
	// (review of #574: a second read could see a column another session added, and move a name).
	vector<BCPColumnMetadata> existing_columns;
	try {
		TargetResolver::ValidateTarget(context, *gstate.connection, bdata.target, bdata.config, bdata.source_types,
									   bdata.source_names, &existing_columns);
	} catch (...) {
		// It may have dropped or created the table before it failed (a clustered index refused).
		try {
			InvalidateTargetSchema(context, mssql_catalog, bdata);
		} catch (...) {	 // the server's error is the one to report
		}
		throw;
	}

	InvalidateTargetSchema(context, mssql_catalog, bdata);

	idx_t dropped_null_only = 0;
	const bool target_metadata_used =
		ResolveLoadColumns(mssql_catalog, bdata, gstate, existing_columns, dropped_null_only);

	RefuseUnsupportedColumns(gstate.columns, bdata.target);
	RefuseNothingToLoad(target_metadata_used, gstate.columns, dropped_null_only, bdata.target);
	// Spec 093 T6: a spatial column's SRID is its source column's CRS (D6 § Write) -- whichever way the load columns
	// came (an existing table's, a table this COPY created, the source's own) -- and spatial_validate's validator
	// (bound now: a missing spatial extension refuses the COPY before INSERT BULK).
	shared_ptr<mssql::codec::spatial::SpatialValidator> validator;
	for (auto &col : gstate.columns) {
		if (col.IsSpatial()) {
			for (idx_t i = 0; i < bdata.source_names.size(); i++) {
				if (StringUtil::CIEquals(bdata.source_names[i], col.name)) {
					col.srid = mssql::codec::spatial::ColumnSridOf(bdata.source_types[i], col.srid, col.name);
					break;
				}
			}
			if (!validator) {
				validator = mssql::codec::spatial::ValidatorFor(context, mssql_catalog.SpatialValidateOption(),
																bdata.config.spatial_validate);
			}
			col.validator = validator;
		}
	}

	ResolveTablock(bdata.config);

	// Build and execute INSERT BULK statement — one builder for every consumer
	// (spec 063 D4), which is what stops CTAS silently omitting ROWS_PER_BATCH.
	const string insert_bulk =
		BuildInsertBulkSql(bdata.target, gstate.columns, bdata.config.tablock, bdata.config.flush_rows);
	CopyDebugLog(2, "BCPCopyInitGlobal: INSERT BULK SQL: %s", insert_bulk.c_str());

	// Cache the INSERT BULK SQL for re-execution on batch flush
	gstate.insert_bulk_sql = insert_bulk;

	// INSERT BULK is NOT sent here. DuckDB creates the sink state before it
	// initialises the source (an open job scheduled from RequestFileState),
	// and inside a transaction the source scan drains on this same pinned
	// connection; a stream opened here would be the collision W3 exists to
	// remove. The shared session opens its stream on the first chunk.

	gstate.parallel_writer_limit = ParallelWriterLimit(context, mssql_catalog, bdata.target, gstate.transaction_pinned);
	CopyDebugLog(1, "BCPCopyInitGlobal: parallel_writer_limit=%llu (pinned=%d, session_temp=%d)",
				 (unsigned long long)gstate.parallel_writer_limit, gstate.transaction_pinned ? 1 : 0,
				 bdata.target.is_temp_table ? 1 : 0);

	HandConnectionToSession(context, mssql_catalog, bdata, gstate, defer_connection);

	CopyDebugLog(1, "BCPCopyInitGlobal: ready; the BCP stream opens on the first chunk (spec 075 W3)");
}

unique_ptr<GlobalFunctionData> BCPCopyInitGlobal(ClientContext &context, FunctionData &bind_data,
												 const string &file_path) {
	auto &bdata = bind_data.Cast<MSSQLCopyBindData>();
	auto gstate = make_uniq<MSSQLCopyGlobalState>();

	CopyDebugLog(1, "BCPCopyInitGlobal: starting for %s", bdata.target.GetFullyQualifiedName().c_str());

	// Get the MSSQLCatalog
	auto &catalog = Catalog::GetCatalog(context, Identifier(bdata.catalog_name));
	auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();

	// Check write access
	mssql_catalog.CheckWriteAccess("COPY TO");

	// Capture the destructor's release targets here, on the client thread — it must not touch a
	// ClientContext itself (issue #178 / PR #179). Covers the sink-throw path, where neither
	// ReleaseConnectionOnInitError nor BCPCopyFinalize runs (issue #191).
	gstate->pool_handle = mssql_catalog.GetConnectionPoolHandle();
	gstate->transaction_pinned = !context.transaction.IsAutoCommit();
	gstate->reset_on_release = ConnectionProvider::ShouldResetOnRelease(context);
	// A pool of ONE connection in autocommit (review of #382): the source scan of
	// this catalog and this sink take turns at the only connection. The init
	// uses it for the target checks and the DDL and gives it back; the bulk load
	// takes it on its first chunk, after the source has been materialised.
	// Not for a temp target: a `#` / `##` table lives in the session that created
	// it, and a connection given back to the pool is reset before its next use
	// (mssql_reset_connection), which would drop the table the init just created
	// before the load reached it. A temp target keeps the connection from init to
	// the end of the load, as on any pool; outliving the statement is what a
	// transaction is for.
	const bool defer_connection =
		!gstate->transaction_pinned && mssql_catalog.GetConnectionLimit() <= 1 && !bdata.target.IsTempTable();

	// Spec 075 W3: inside a transaction the source scans of this catalog drain
	// under the connection's materialize lock (MaterializeMutexFor), and DuckDB
	// initialises this sink on another thread while they do. Wait for them here rather than find the
	// pinned connection mid-stream; held for the rest of the init, because the
	// CREATE TABLE below goes down the same connection. Taken BEFORE the
	// connection: on a pool of one, a scan draining under the mutex holds the
	// connection this init would otherwise wait for until the acquire timeout.
	std::unique_lock<std::mutex> materialize_lock;
	if (gstate->transaction_pinned || defer_connection) {
		materialize_lock = std::unique_lock<std::mutex>(mssql_catalog.MaterializeMutexFor(context));
	}

	// Acquire a connection from the pool
	// For BCP, we need an exclusive connection that will remain in Executing state
	CopyDebugLog(2, "BCPCopyInitGlobal: acquiring connection from pool");
	gstate->connection = ConnectionProvider::GetConnection(context, mssql_catalog);
	if (!gstate->connection) {
		throw IOException("MSSQL COPY: Failed to acquire connection from pool");
	}
	gstate->transaction_pinned = ConnectionProvider::IsInTransaction(context, mssql_catalog);
	CopyDebugLog(2, "BCPCopyInitGlobal: connection acquired");

	try {
		PrepareLoad(context, mssql_catalog, bdata, *gstate, defer_connection);
	} catch (...) {
		// Release connection on any error during initialization
		ReleaseConnectionOnInitError(context, mssql_catalog, *gstate);
		throw;
	}

	return std::move(gstate);
}

//===----------------------------------------------------------------------===//
// BCPCopyInitLocal - Create per-thread buffer
//===----------------------------------------------------------------------===//

unique_ptr<LocalFunctionData> BCPCopyInitLocal(ExecutionContext &context, FunctionData &bind_data) {
	// No local buffering needed - we write directly to BCPWriter
	// This reduces memory usage significantly
	return make_uniq<MSSQLCopyLocalState>();
}

//===----------------------------------------------------------------------===//
// BCPCopySink - Accumulate rows and flush batches
//===----------------------------------------------------------------------===//

void BCPCopySink(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
				 LocalFunctionData &lstate, DataChunk &input) {
	const bool counters = mssql::CountersEnabled();
	auto start_sink = counters ? Clock::now() : CopyTimePoint{};
	auto &bdata = bind_data.Cast<MSSQLCopyBindData>();
	auto &gdata = gstate.Cast<MSSQLCopyGlobalState>();

	if (input.size() == 0) {
		return;
	}

	// Check for interrupt (Ctrl+C) - allows user to cancel long-running COPY
	if (context.client.IsInterrupted()) {
		CopyDebugLog(1, "BCPCopySink: INTERRUPT detected at start");
		throw InterruptException();
	}

	// Check for errors
	if (gdata.has_error.load(std::memory_order_acquire)) {
		std::lock_guard<std::mutex> error_lock(gdata.error_mutex);
		throw IOException("MSSQL COPY: Previous error occurred: %s", gdata.error_message);
	}

	CopyDebugLog(2, "BCPCopySink: encoding %llu rows...", (unsigned long long)input.size());

	auto &ldata = lstate.Cast<MSSQLCopyLocalState>();
	if (!ldata.init_attempted) {
		ldata.init_attempted = true;
		auto &catalog = Catalog::GetCatalog(context.client, Identifier(bdata.catalog_name));
		auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();
		// The POOL, never ConnectionProvider: inside a transaction the provider
		// returns the PINNED connection, and two writers on one connection
		// interleave their ROW tokens into a single bulk load. The policy already
		// caps a pinned load at one writer, but this is what makes it structural.
		ldata.pool = &mssql_catalog.GetConnectionPool();
		ldata.pool_handle = mssql_catalog.GetConnectionPoolHandle();
		// Spec 070 W2: whether this thread may keep asking for its own writer on
		// later chunks. Below the limit of two there is only ever the shared
		// writer, so never ask.
		ldata.may_claim = gdata.parallel_writer_limit > 1;
	}

	// Spec 070 W2: try (or re-try) to claim an own writer while the volume gate
	// permits it. A thread that shares the writer keeps this alive so a large
	// load reaches the full writer count even though every thread arrived early;
	// a small load never opens the gate and stays on one writer, keeping its
	// batches compressible.
	if (ldata.may_claim && !ldata.session.IsOwned()) {
		BulkLoadSessionParams params;
		AccountBulkLoadMemory(params, context.client, false);  // spec 099 D7; said once, at the first claim
		params.pool = ldata.pool;
		params.pool_handle = ldata.pool_handle;
		params.insert_bulk_sql = &gdata.insert_bulk_sql;
		params.target = &bdata.target;
		params.columns = &gdata.columns;
		params.column_mapping = &gdata.column_mapping;
		params.flush_rows = bdata.config.flush_rows;
		params.collect_timings = counters;
		params.reset_on_release = gdata.reset_on_release;
		// W2 warm-up only for a columnstore target — a heap load has no
		// compression to protect and fans out immediately.
		params.warmup_gate = bdata.config.target_shape == MSSQLIndexKind::CLUSTERED_COLUMNSTORE;
		switch (
			ldata.session.TryStart(params, gdata.parallel_writers_used, gdata.parallel_writer_limit, gdata.rows_sent)) {
		case BulkLoadSession::Claim::Started:
			CopyDebugLog(1, "BCPCopySink: parallel writer started (used=%llu/%llu, rows so far=%llu)",
						 (unsigned long long)gdata.parallel_writers_used.load(),
						 (unsigned long long)gdata.parallel_writer_limit, (unsigned long long)gdata.rows_sent.load());
			break;
		case BulkLoadSession::Claim::GateClosed:
			// The warm-up gate is not open yet — keep may_claim and ask again on a
			// later chunk, once the shared writer has sunk its first batch.
			break;
		case BulkLoadSession::Claim::Busy:
			// No connection free right now; TryAcquire never waits, so asking
			// again on a later chunk is cheap.
			break;
		case BulkLoadSession::Claim::Unavailable:
			// Cap reached or the server refused the load — no later chunk
			// changes that. Stop asking.
			ldata.may_claim = false;
			break;
		}
	}

	try {
		// A thread with its own session writes without touching the shared writer
		// at all — no mutex, no shared accumulator. Threads that did not get one
		// share the global writer exactly as before.
		if (ldata.session.IsOwned()) {
			const auto written = ldata.session.Write(input);
			gdata.rows_sent.fetch_add(written.rows_written);
			if (written.flushed) {
				gdata.rows_confirmed.fetch_add(written.rows_confirmed);
				gdata.batches_flushed.fetch_add(1);
			}
			if (counters) {
				gdata.counter_sink_calls.fetch_add(1, std::memory_order_relaxed);
				gdata.counter_sink_ns.fetch_add(ElapsedNs(start_sink), std::memory_order_relaxed);
				gdata.counter_encode_ns.fetch_add(written.encode_ns, std::memory_order_relaxed);
				gdata.counter_flush_ns.fetch_add(written.flush_ns, std::memory_order_relaxed);
			}
			if (context.client.IsInterrupted()) {
				throw InterruptException();
			}
			return;
		}

		// SHARED session: every thread that did not get its own appends to this
		// one, so the append and the batch flush must be under the SAME lock.
		//
		// They were not, and it silently lost rows the moment the sink became
		// parallel: WriteRows takes BCPWriter's own internal mutex while the flush
		// took gdata.write_mutex, so a flush could send and clear the accumulator
		// while another thread was still appending to it. Measured at 205376 rows
		// arriving out of 1000000 — no error anywhere, on either side. The
		// session does both inside one call now, and the lock is around the call.
		std::unique_lock<std::mutex> shared_lock(gdata.write_mutex);
		// Asked again under the lock, as INSERT does: a thread that waited while the holder failed must not write
		// after the part of a row the failure left in the shared buffer.
		if (gdata.has_error.load(std::memory_order_acquire)) {
			std::lock_guard<std::mutex> error_lock(gdata.error_mutex);
			throw IOException("MSSQL COPY: Previous error occurred: %s", gdata.error_message);
		}
		if (gdata.shared.IsDeferred()) {
			mssql::LoginContextScope login_scope(&context.client);	// issue #481
			gdata.shared.AdoptDeferred();
		}
		const auto written = gdata.shared.Write(input);
		gdata.rows_sent.fetch_add(written.rows_written);
		if (written.flushed) {
			gdata.rows_confirmed.fetch_add(written.rows_confirmed);
			gdata.batches_flushed.fetch_add(1);
			CopyDebugLog(1, "BCPCopySink: batch %llu confirmed %llu rows in %.2f ms (total confirmed: %llu)",
						 (unsigned long long)gdata.batches_flushed.load(), (unsigned long long)written.rows_confirmed,
						 written.flush_ns / 1e6, (unsigned long long)gdata.rows_confirmed.load());
		}

		// Check for interrupt after the write
		if (context.client.IsInterrupted()) {
			CopyDebugLog(1, "BCPCopySink: INTERRUPT detected after encoding");
			throw InterruptException();
		}

		// Accumulate, do NOT log. This was a CopyDebugLog(1, "DONE ...") per chunk,
		// and CopyDebugLog fflush'es: ~245 fprintf+fflush inside the timed path on
		// a 500k-row load, inflating the client CPU it reported ~4x. The summary is
		// printed once in BCPCopyFinalize instead.
		if (counters) {
			gdata.counter_sink_calls.fetch_add(1, std::memory_order_relaxed);
			gdata.counter_sink_ns.fetch_add(ElapsedNs(start_sink), std::memory_order_relaxed);
			gdata.counter_encode_ns.fetch_add(written.encode_ns, std::memory_order_relaxed);
			gdata.counter_flush_ns.fetch_add(written.flush_ns, std::memory_order_relaxed);
		}
	} catch (std::exception &e) {
		// Record the error for finalize to handle cleanup
		CopyDebugLog(1, "BCPCopySink: ERROR - %s", e.what());
		{
			// First failure wins: with N writers, one broken load fails them all,
			// and the first message is the one that explains it.
			std::lock_guard<std::mutex> error_lock(gdata.error_mutex);
			if (gdata.error_message.empty()) {
				gdata.error_message = ErrorData(e).RawMessage();
			}
		}
		gdata.has_error.store(true, std::memory_order_release);
		throw;
	}
}

//===----------------------------------------------------------------------===//
// BCPCopyCombine - Flush remaining local buffer
//===----------------------------------------------------------------------===//

void BCPCopyCombine(ExecutionContext &context, FunctionData &bind_data, GlobalFunctionData &gstate,
					LocalFunctionData &lstate) {
	// The shared writer has no local buffering to flush — rows go straight into
	// it in BCPCopySink. A thread that got its OWN bulk-load session closes it
	// here: DONE, the server's confirmation, connection back to the pool.
	auto &bdata = bind_data.Cast<MSSQLCopyBindData>();
	auto &gdata = gstate.Cast<MSSQLCopyGlobalState>();
	auto &ldata = lstate.Cast<MSSQLCopyLocalState>();
	if (!ldata.session.IsOwned()) {
		return;
	}
	try {
		const idx_t batches = ldata.session.BatchesFlushed();
		const idx_t confirmed = ldata.session.Finish();
		gdata.rows_confirmed.fetch_add(confirmed);
		// The final batch, which Finish() closed with DONE rather than FlushBatch.
		if (ldata.session.BatchesFlushed() > batches) {
			gdata.batches_flushed.fetch_add(1);
		}
	} catch (std::exception &e) {
		// Recorded AND rethrown, which the two halves need for different reasons:
		// the record is what makes first-failure-wins work across N writers, and
		// the rethrow is what actually fails the statement — Combine is the last
		// place this thread can. The connection is released by the local state's
		// destructor on either path (the #191 contract).
		CopyDebugLog(1, "BCPCopyCombine: parallel writer failed to finish - %s", e.what());
		{
			// First failure wins: with N writers, one broken load fails them all,
			// and the first message is the one that explains it.
			std::lock_guard<std::mutex> error_lock(gdata.error_mutex);
			if (gdata.error_message.empty()) {
				gdata.error_message = ErrorData(e).RawMessage();
			}
		}
		gdata.has_error.store(true, std::memory_order_release);
		throw;
	}
}

//===----------------------------------------------------------------------===//
// PrintWriteCounters — the write path's close summary (spec 057 step 0b)
//
// The read path's peer is MSSQLResultStream::PrintDebugCounters. Printed once,
// from the finalize the statement already runs, so nothing is logged from inside
// a timed phase.
//
// What the split does and does not cover, stated because the numbers get quoted:
//
//   encode  BCPRowEncoder + accumulator append. This is the client CPU the
//           columnar work (step 3) attacks.
//   flush   a mid-statement batch boundary, END TO END: packet build, framing,
//           send AND the server's confirmation. It is NOT server time alone —
//           separating those needs a timer inside BCPWriter::FlushBatch, which
//           step 4 adds when it has a reason to. Do not quote it as "waiting for
//           the server".
//   other   everything else in the sink; expected to be ~0, and a useful tripwire
//           if it ever is not.
//
// The FINAL batch is confirmed in BCPCopyFinalize, after the sink has run for the
// last time, so it is NOT in `flush` — with the default flush_rows that is one
// whole batch sitting outside this summary.
//===----------------------------------------------------------------------===//

// After the shared session's Finish or Abandon, which snapshot them from the
// writer before it goes.
static void SnapshotWriterCounters(MSSQLCopyGlobalState &gdata) {
	gdata.counter_build_send_ns = gdata.shared.BuildSendNs();
	gdata.counter_server_wait_ns = gdata.shared.ServerWaitNs();
	gdata.counter_send_calls = gdata.shared.SendCalls();
}

static void PrintWriteCounters(MSSQLCopyGlobalState &gdata, idx_t rows) {
	if (!mssql::CountersEnabled()) {
		return;
	}
	if (mssql::CountersConfoundedByLogging()) {
		fprintf(stderr,
				"[MSSQL COUNTERS] NOTE: MSSQL_DEBUG is set, and its logging runs inside the phases timed "
				"below — these numbers include it. For timings use MSSQL_COUNTERS=1 with MSSQL_DEBUG unset.\n");
	}

	const uint64_t build_send_ns = gdata.counter_build_send_ns;
	const uint64_t server_wait_ns = gdata.counter_server_wait_ns;
	const idx_t send_calls = gdata.counter_send_calls;
	const uint64_t sink_ns = gdata.counter_sink_ns.load();
	const uint64_t encode_ns = gdata.counter_encode_ns.load();
	const uint64_t flush_ns = gdata.counter_flush_ns.load();
	const uint64_t other_ns = sink_ns > encode_ns + flush_ns ? sink_ns - encode_ns - flush_ns : 0;
	const idx_t chunks = gdata.counter_sink_calls.load();
	const idx_t cols = gdata.columns.size();

	// The phase totals below are SUMMED ACROSS THREADS, not wall clock: with
	// N writers they can exceed the elapsed time of the statement, and a
	// rise from 1 to N threads does NOT mean it got slower. Said in the
	// output too, because these numbers get quoted.
	fprintf(stderr, "[MSSQL COUNTERS]   (phase totals are summed across threads, not wall clock)\n");
	fprintf(stderr,
			"[MSSQL COUNTERS] copy close: rows=%llu cols=%llu chunks=%llu batches=%llu writers=%llu/%llu | "
			"sink=%lluus (encode=%lluus flush=%lluus other=%lluus)\n",
			(unsigned long long)rows, (unsigned long long)cols, (unsigned long long)chunks,
			(unsigned long long)gdata.batches_flushed.load(), (unsigned long long)gdata.parallel_writers_used.load(),
			(unsigned long long)gdata.parallel_writer_limit, (unsigned long long)(sink_ns / 1000),
			(unsigned long long)(encode_ns / 1000), (unsigned long long)(flush_ns / 1000),
			(unsigned long long)(other_ns / 1000));

	// The decomposition of `flush`, counted in the primitives so the FINAL batch —
	// which BCPCopyFinalize sends through WriteDone + Finalize rather than through
	// FlushBatch — is included. Without this split, build+send and the server's
	// confirmation are one number and steps 3 and 4 cannot be ranked against each
	// other (spec 057, step 1 gate).
	fprintf(stderr, "[MSSQL COUNTERS]   wire: build_send=%lluus over %llu sends | server_wait=%lluus\n",
			(unsigned long long)(build_send_ns / 1000), (unsigned long long)send_calls,
			(unsigned long long)(server_wait_ns / 1000));

	if (rows > 0) {
		const double r = static_cast<double>(rows);
		fprintf(stderr, "[MSSQL COUNTERS]   ns/row: sink=%.1f encode=%.1f flush=%.1f other=%.1f\n", sink_ns / r,
				encode_ns / r, flush_ns / r, other_ns / r);
		fprintf(stderr, "[MSSQL COUNTERS]   ns/row: build_send=%.1f server_wait=%.1f\n", build_send_ns / r,
				server_wait_ns / r);
		if (cols > 0) {
			const double v = r * static_cast<double>(cols);
			fprintf(stderr, "[MSSQL COUNTERS]   ns/value: sink=%.2f encode=%.2f other=%.2f\n", sink_ns / v,
					encode_ns / v, other_ns / v);
		}
	}
	// Encode-path attribution (spec 064). The three shapes are picked PER CHUNK
	// and nothing used to report which, so "did this table reach the fast path?"
	// could not be answered from outside the process.
	{
		auto &pc = mssql::GetEncodePathCounters();
		const uint64_t st = pc.chunks_strided.load(std::memory_order_relaxed);
		const uint64_t cu = pc.chunks_cursor.load(std::memory_order_relaxed);
		const uint64_t rm = pc.chunks_row_major.load(std::memory_order_relaxed);
		if (st + cu + rm > 0) {
			fprintf(stderr, "[MSSQL COUNTERS]   encode path (chunks): strided=%llu cursor=%llu row_major=%llu\n",
					(unsigned long long)st, (unsigned long long)cu, (unsigned long long)rm);
			if (rm > 0) {
				fprintf(stderr,
						"[MSSQL COUNTERS]   row-major cause: unsupported_pair=%llu string_plan=%llu "
						"(last: column %llu, arm %llu)\n",
						(unsigned long long)pc.fallback_unsupported_pair.load(std::memory_order_relaxed),
						(unsigned long long)pc.fallback_string_plan.load(std::memory_order_relaxed),
						(unsigned long long)pc.last_fallback_column.load(std::memory_order_relaxed),
						(unsigned long long)pc.last_fallback_arm.load(std::memory_order_relaxed));
			}
		}
	}
}

//===----------------------------------------------------------------------===//
// BCPCopyFinalize - Send DONE token, read response
//===----------------------------------------------------------------------===//

void BCPCopyFinalize(ClientContext &context, FunctionData &bind_data, GlobalFunctionData &gstate) {
	auto &bdata = bind_data.Cast<MSSQLCopyBindData>();
	auto &gdata = gstate.Cast<MSSQLCopyGlobalState>();

	// Check for interrupt before starting heavy finalize
	if (context.IsInterrupted()) {
		throw InterruptException();
	}

	CopyDebugLog(1, "BCPCopyFinalize: completing BCP stream");

	// Get catalog early for potential cleanup
	auto &catalog = Catalog::GetCatalog(context, Identifier(bdata.catalog_name));
	auto &mssql_catalog = catalog.Cast<MSSQLCatalog>();
	bool in_transaction = ConnectionProvider::IsInTransaction(context, mssql_catalog);

	// Helper lambda for cleanup on error: the stream is dead, so the connection
	// is closed rather than returned (the server rolls the load back and drops
	// its locks); a pinned connection is closed and left to its transaction.
	auto cleanup_on_error = [&](const string &error_msg) {
		CopyDebugLog(1, "BCPCopyFinalize: ERROR - %s", error_msg.c_str());
		gdata.shared.Abandon();
		SnapshotWriterCounters(gdata);
	};

	if (gdata.has_error.load(std::memory_order_acquire)) {
		std::unique_lock<std::mutex> error_lock(gdata.error_mutex);
		string error_msg = gdata.error_message;
		error_lock.unlock();
		cleanup_on_error(error_msg);

		if (in_transaction) {
			throw IOException(
				"MSSQL COPY: Error during copy: %s. "
				"You are in a transaction - use ROLLBACK to discard any partial changes, "
				"or COMMIT if you want to keep any rows that were successfully inserted before the error.",
				error_msg);
		} else {
			throw IOException("MSSQL COPY: Error during copy: %s", error_msg);
		}
	}

	idx_t total_rows = gdata.rows_sent.load();
	idx_t rows_in_final_batch = gdata.shared.RowsInBatch();
	idx_t previously_confirmed = gdata.rows_confirmed.load();

	CopyDebugLog(1, "BCPCopyFinalize: total_rows=%llu, previously_confirmed=%llu, rows_in_final_batch=%llu",
				 (unsigned long long)total_rows, (unsigned long long)previously_confirmed,
				 (unsigned long long)rows_in_final_batch);

	try {
		// The final DONE, the server's confirmation, and the connection back to
		// whoever owns it. Sent even for zero rows when the stream is open; a
		// stream that never opened -- an empty source, or every thread on a
		// session of its own -- sends nothing and the connection never left Idle.
		if (!gdata.shared.IsOpen()) {
			CopyDebugLog(1, "BCPCopyFinalize: no BCP stream was opened on the shared writer");
		} else if (rows_in_final_batch > 0) {
			CopyDebugLog(1, "BCPCopyFinalize: sending final batch: %llu rows", (unsigned long long)rows_in_final_batch);
		} else {
			CopyDebugLog(1, "BCPCopyFinalize: sending empty DONE to close BCP stream");
		}

		// Finish releases the connection the error way and rethrows on failure.
		const idx_t final_batch_confirmed = gdata.shared.Finish();
		SnapshotWriterCounters(gdata);
		gdata.rows_confirmed.fetch_add(final_batch_confirmed);

		CopyDebugLog(1, "BCPCopyFinalize: final batch confirmed %llu rows", (unsigned long long)final_batch_confirmed);

		idx_t total_confirmed = gdata.rows_confirmed.load();
		idx_t batches = gdata.batches_flushed.load() + (rows_in_final_batch > 0 ? 1 : 0);

		CopyDebugLog(1, "BCPCopyFinalize: server confirmed %llu total rows in %llu batches (sent: %llu)",
					 (unsigned long long)total_confirmed, (unsigned long long)batches, (unsigned long long)total_rows);

		// Verify row counts match (warning only, server is authoritative)
		if (total_confirmed != total_rows) {
			CopyDebugLog(1, "WARNING: Row count mismatch - sent %llu, confirmed %llu", (unsigned long long)total_rows,
						 (unsigned long long)total_confirmed);
		}

	} catch (std::exception &e) {
		string error_msg = ErrorData(e).RawMessage();
		// Finish already released the connection; this only records the counters.
		SnapshotWriterCounters(gdata);
		if (ErrorData(e).Type() == ExceptionType::INTERRUPT) {
			throw;
		}

		if (in_transaction) {
			throw IOException(
				"MSSQL COPY: Failed to finalize BCP stream: %s. "
				"Some rows may have been inserted before the failure. "
				"Use ROLLBACK to discard partial changes.",
				error_msg);
		} else {
			throw IOException("MSSQL COPY: Failed to finalize BCP stream: %s", error_msg);
		}
	}

	// The connection went back with Finish: pinned stays pinned so subsequent
	// operations (queries, COPY, DML) use the same transaction context; a pool
	// connection is released with the reset flag.
	if (in_transaction) {
		if (bdata.target.IsTempTable()) {
			CopyDebugLog(1, "BCPCopyFinalize: temp table '%s' - connection stays pinned to transaction",
						 bdata.target.table_name.c_str());
		} else {
			CopyDebugLog(1, "BCPCopyFinalize: connection stays pinned to transaction");
		}
	} else if (bdata.target.IsTempTable()) {
		CopyDebugLog(1,
					 "WARNING: COPY to temp table '%s' in auto-commit mode. "
					 "Temp table will be dropped when connection is released. "
					 "Use BEGIN TRANSACTION to keep the temp table accessible.",
					 bdata.target.table_name.c_str());
	}

	idx_t final_confirmed = gdata.rows_confirmed.load();
	CopyDebugLog(1, "BCPCopyFinalize: COPY completed successfully, %llu rows transferred",
				 (unsigned long long)final_confirmed);

	PrintWriteCounters(gdata, final_confirmed);
}

//===----------------------------------------------------------------------===//
// BCPCopyExecutionMode - Determine execution mode
//===----------------------------------------------------------------------===//

CopyFunctionExecutionMode BCPCopyExecutionMode(bool preserve_insertion_order, bool supports_batch_index) {
	// Parallel (spec 057 step 7). This only tells DuckDB it MAY call the sink from
	// several threads; whether those threads actually load in parallel is decided
	// per thread in BCPCopySink, which is where the global state — and therefore
	// the writer limit and the transaction pin — is reachable. A thread that does
	// not get its own session shares the global writer under its mutex, exactly as
	// before, so this is safe even when the limit is 1.
	//
	// `preserve_insertion_order` is not honoured and cannot be: the rows land in a
	// SQL Server heap or index, whose order is the server's to choose. It means
	// something for COPY TO a file and nothing for a table.
	return CopyFunctionExecutionMode::PARALLEL_COPY_TO_FILE;
}

}  // namespace mssql
}  // namespace duckdb
