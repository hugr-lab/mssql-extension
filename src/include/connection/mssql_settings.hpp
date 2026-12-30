#pragma once

#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "tds/tds_types.hpp"

namespace duckdb {

// Pool configuration structure
// Loaded from DuckDB settings at runtime
struct MSSQLPoolConfig {
	size_t connection_limit = tds::DEFAULT_CONNECTION_LIMIT;
	bool connection_cache = tds::DEFAULT_CONNECTION_CACHE;
	int connection_timeout = tds::DEFAULT_CONNECTION_TIMEOUT;
	int idle_timeout = tds::DEFAULT_IDLE_TIMEOUT;
	size_t min_connections = tds::DEFAULT_MIN_CONNECTIONS;
	int acquire_timeout = tds::DEFAULT_ACQUIRE_TIMEOUT;
	int query_timeout = tds::DEFAULT_QUERY_TIMEOUT;		   // Query execution timeout in seconds (0 = infinite)
	int metadata_timeout = tds::DEFAULT_METADATA_TIMEOUT;  // Metadata query timeout in seconds (0 = infinite)
	// Test-only (issue #138): lowers the LOGIN7 / SSPI integrated-auth packet
	// fragmentation boundary so the multi-packet path can be exercised without
	// an AD-sized Kerberos PAC. 0 = production default (4096). Clamped at use.
	int64_t login7_max_packet = 0;
	// TDS frame size requested in LOGIN7, in bytes. The server answers with
	// min(requested, its own maximum) via the PACKETSIZE ENVCHANGE; it never
	// raises the value on its own, so whatever we ask for here is the ceiling
	// for every subsequent packet in both directions. 0 = tds::DEFAULT_TDS_PACKET_SIZE.
	int64_t tds_packet_size = 0;
	// Advertise the UTF8SUPPORT feature extension in LOGIN7 (issue #225). Asking is
	// safe on any server: one that does not support it omits the acknowledgement and
	// keeps sending UTF-16, so this is an opt-OUT for environments that want the
	// pre-#225 wire form back.
	bool utf8_support = true;
	//! Spec 093 D4: mssql_vector_support, read at ATTACH.
	bool vector_support = true;
	//! Spec 103: mssql_windows_roots_only, read at ATTACH.
	bool windows_roots_only = true;
};

//===----------------------------------------------------------------------===//
// Statistics Configuration
//===----------------------------------------------------------------------===//

// Default values for statistics settings
constexpr bool DEFAULT_STATISTICS_ENABLED = true;
constexpr int64_t DEFAULT_STATISTICS_LEVEL = 0;		   // 0 = row count only
constexpr bool DEFAULT_STATISTICS_USE_DBCC = false;	   // DBCC requires permissions
constexpr int64_t DEFAULT_STATISTICS_CACHE_TTL = 300;  // 5 minutes

// Statistics configuration structure
struct MSSQLStatisticsConfig {
	bool enabled = DEFAULT_STATISTICS_ENABLED;
	int64_t level = DEFAULT_STATISTICS_LEVEL;	  // 0=rowcount, 1=+histogram, 2=+NDV
	bool use_dbcc = DEFAULT_STATISTICS_USE_DBCC;  // Allow DBCC SHOW_STATISTICS
	int64_t cache_ttl_seconds = DEFAULT_STATISTICS_CACHE_TTL;
};

//===----------------------------------------------------------------------===//
// Registration and Loading
//===----------------------------------------------------------------------===//

// Register all MSSQL pool settings with DuckDB
void RegisterMSSQLSettings(ExtensionLoader &loader);
//! The same into a database's config: what a C++ test that runs the extension's code in a DuckDB without it
//! loaded calls, since a setting is read only as registered (MSSQLSettingValue).
void RegisterMSSQLSettings(DBConfig &config);

//! The value of the registered setting `name` as `context` reads it, in the setting's type and never NULL:
//! its registered default when it is not set or set to NULL (`SET x = NULL` works as `RESET x`; DuckDB stores the
//! NULL, and a value given at open is stored with no validation). Every read of an mssql_* setting goes
//! through these.
Value MSSQLSettingValue(ClientContext &context, const char *name);
bool MSSQLSettingBool(ClientContext &context, const char *name);
//! The value this session SET itself (SET / SET SESSION in this connection), not NULL: the first rung of the
//! session > ATTACH option > SET GLOBAL order (mssql_maxdop, mssql_remote_pushdown). False when it set none.
bool MSSQLSessionSetting(ClientContext &context, const char *name, Value &out);
//! The instance's value -- SET GLOBAL, else the registered default -- whatever the session set: that order's last rung.
Value MSSQLGlobalSetting(ClientContext &context, const char *name);
int64_t MSSQLSettingInt(ClientContext &context, const char *name);
string MSSQLSettingString(ClientContext &context, const char *name);
//! The same for the database's own (GLOBAL) value, where no ClientContext is at hand.
bool MSSQLSettingBool(const DBConfig &config, const char *name);
string MSSQLSettingString(const DBConfig &config, const char *name);

// Load current pool configuration from context settings
MSSQLPoolConfig LoadPoolConfig(ClientContext &context);

// Load catalog cache TTL setting (0 = manual refresh only)
int64_t LoadCatalogCacheTTL(ClientContext &context);
//! mssql_catalog_cache_limit as given; empty when unset.
string LoadCatalogCacheLimit(ClientContext &context);

// Load query timeout setting (0 = no timeout)
int LoadQueryTimeout(ClientContext &context);

// Load metadata query timeout setting (0 = no timeout)
int LoadMetadataTimeout(ClientContext &context);

//! TEST ONLY (issue #317): rows after which a metadata query should throw.
//! 0 = off.
int64_t LoadTestFailMetadataAfterRows(ClientContext &context);

//! TEST ONLY (issues #323, #344): tokens after which a DML response parser is
//! put into Error, as a desync would. 0 = off.
int64_t LoadTestFailParseAfterTokens(ClientContext &context);
//! Spec 080 D3: mssql_test_force_intersect_join_form (test only).
bool LoadTestForceIntersectJoinForm(ClientContext &context);
//! Spec 080 D5: mssql_dml_pushdown (default true).
bool LoadDmlPushdown(ClientContext &context);

//! Spec 076: pushed filter constants as sp_executesql parameters (default true).
bool LoadScanParameterizeFilters(ClientContext &context);
//! Spec 094 P0: mssql_join_filter_pushdown, a join's filters sent to the server (default true).
bool LoadJoinFilterPushdown(ClientContext &context);
//! Spec 094 P1: mssql_vector_pushdown (default true).
bool LoadVectorPushdown(ClientContext &context);
//! Spec 094 P2: mssql_spatial_pushdown (default true).
bool LoadSpatialPushdown(ClientContext &context);
//! mssql_pushdown_join_rows_threshold (spec 079 PR E1).
int64_t LoadPushdownJoinRowsThreshold(ClientContext &context);
//! mssql_pushdown_min_rows (spec 079 PR E2).
int64_t LoadPushdownMinRows(ClientContext &context);

// Load ATTACH credential-validation timeout (spec 047 / US2).
//! DuckDB's error_on_division_by_zero for this session (default true when unset
//! or unreadable). Read by every path that may push `%`: the scan's dry run and
//! its execution-time encode, the optimizer's client-filter probe, and the
//! remote-pushdown writer.
bool LoadErrorOnDivisionByZero(ClientContext &context);

// Returns mssql_attach_validation_timeout if > 0, else mssql_connection_timeout.
int LoadAttachValidationTimeout(ClientContext &context);

// Load statistics configuration from context settings
MSSQLStatisticsConfig LoadStatisticsConfig(ClientContext &context);

// Individual statistics setting loaders
bool LoadStatisticsEnabled(ClientContext &context);
int64_t LoadStatisticsLevel(ClientContext &context);
bool LoadStatisticsUseDBCC(ClientContext &context);
int64_t LoadStatisticsCacheTTL(ClientContext &context);

//===----------------------------------------------------------------------===//
// INSERT Configuration
//===----------------------------------------------------------------------===//

// Forward declaration (full definition in insert/mssql_insert_config.hpp)
struct MSSQLInsertConfig;

// Load INSERT configuration from context settings
MSSQLInsertConfig LoadInsertConfig(ClientContext &context);

//===----------------------------------------------------------------------===//
// DML (UPDATE/DELETE) Configuration
//===----------------------------------------------------------------------===//

// DML configuration is defined in dml/mssql_dml_config.hpp
// LoadDMLConfig() is declared there along with MSSQLDMLConfig struct

//===----------------------------------------------------------------------===//
// VARCHAR Encoding Configuration (Spec 026)
//===----------------------------------------------------------------------===//

// Default: convert VARCHAR(MAX) to NVARCHAR(MAX) for UTF-8 compatibility
constexpr bool DEFAULT_CONVERT_VARCHAR_MAX = true;

// Load VARCHAR(MAX) conversion setting
bool LoadConvertVarcharMax(ClientContext &context);

//===----------------------------------------------------------------------===//
// CTAS BCP Configuration (Spec 027)
//===----------------------------------------------------------------------===//

// Default: use BCP protocol for CTAS data transfer (2-10x faster than INSERT)
constexpr bool DEFAULT_CTAS_USE_BCP = true;

// Load CTAS BCP setting
bool LoadCTASUseBCP(ClientContext &context);

// Load whether mssql_exec() DDL auto-invalidates the catalog cache (issue #151)
bool LoadExecInvalidateCache(ClientContext &context);

//===----------------------------------------------------------------------===//
// External access (issue #452)
//===----------------------------------------------------------------------===//

// Refuse `what`, naming what it `reaches`, while DuckDB's enable_external_access
// is false: ATTACH opens a connection to SQL Server, the *_auth_test functions
// ask Azure AD or a KDC for a token. A catalog attached while access was
// allowed keeps working -- its scans, mssql_exec, pool refills -- as DuckDB
// keeps a database attached before access was disabled
// (EnableExternalAccessSetting::OnSet adds its path to allowed_paths).
void MSSQLRequireExternalAccess(ClientContext &context, const string &what, const string &reaches);

}  // namespace duckdb
