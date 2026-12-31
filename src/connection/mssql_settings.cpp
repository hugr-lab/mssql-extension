#include "connection/mssql_settings.hpp"
#include <cstdlib>
#include "azure/azure_identity_hosts.hpp"
#include "catalog/mssql_column_info.hpp"
#include "catalog/mssql_metadata_pool.hpp"
#include "copy/bcp_config.hpp"
#include "dml/ctas/mssql_ctas_config.hpp"
#include "dml/insert/mssql_insert_config.hpp"
#include "dml/mssql_dml_config.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "query/mssql_query_hints.hpp"

namespace duckdb {

//===----------------------------------------------------------------------===//
// Setting Validators
//===----------------------------------------------------------------------===//
// Each lets a NULL through: MSSQLSettingValue reads it as the default, as after `RESET x`.

static void ValidatePositive(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		return;
	}
	auto val = parameter.GetValue<int64_t>();
	if (val < 1) {
		throw InvalidInputException("Value must be >= 1, got: %lld", val);
	}
}

// mssql_maxdop: 0 (no hint) to the server's highest MAXDOP.
static void ValidateMaxdop(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		return;
	}
	auto val = parameter.GetValue<int64_t>();
	if (val < 0 || val > mssql::MAX_MAXDOP) {
		throw InvalidInputException("mssql_maxdop must be 0 (no hint) to %lld, got: %lld", (long long)mssql::MAX_MAXDOP,
									(long long)val);
	}
}

// For a setting of what the connections share: SET SESSION is refused. Two sessions' values would take turns over the
// one cache, a TTL of -1 emptying it for the others at every lookup.
static void AddGlobalOnlyOption(DBConfig &config, const Identifier &name, string description, LogicalType type,
								Value default_value, set_option_callback_t function) {
	ExtensionOption option(std::move(description), std::move(type), function, std::move(default_value),
						   SetScope::GLOBAL, false, false);
	option.supports_session = false;
	config.AddExtensionOption(name, std::move(option));
}

static void ValidateIdentityHosts(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		return;
	}
	mssql::azure::IdentityHosts hosts;
	string error;
	if (!mssql::azure::IdentityHosts::Parse(StringValue::Get(parameter), hosts, error)) {
		throw InvalidInputException("mssql_azure_identity_hosts: %s", error);
	}
}

static void ValidateCatalogCacheTTL(ClientContext &context, SetScope scope, Value &parameter) {
	if (!parameter.IsNull() && parameter.GetValue<int64_t>() < -1) {
		throw InvalidInputException(
			"mssql_catalog_cache_ttl takes seconds, 0 (no expiry) or -1 (read by every statement), got: %lld",
			parameter.GetValue<int64_t>());
	}
}

// Checked, and applied at once: lowered, the limit drops what passes it.
static void ApplyCatalogCacheLimit(ClientContext &context, SetScope scope, Value &parameter) {
	const string limit = parameter.IsNull() ? string() : StringValue::Get(parameter);
	if (!parameter.IsNull() && limit.empty()) {
		throw InvalidInputException("mssql_catalog_cache_limit is empty; RESET it for no limit");
	}
	mssql::MetadataPool::Get(*context.db)->SetLimit(limit);
}

static void ValidateNonNegative(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		return;
	}
	auto val = parameter.GetValue<int64_t>();
	if (val < 0) {
		throw InvalidInputException("Value must be >= 0, got: %lld", val);
	}
}

// Spec 093 D8: refused at SET, so a typo does not fail every later ATTACH of the instance
// (DuckLake's metadata catalog included).
static void ValidateDatetime2As(ClientContext &context, SetScope scope, Value &parameter) {
	if (!parameter.IsNull()) {
		ParseDatetime2Read(parameter.ToString(), "mssql_datetime2_7_as");
	}
}

static void ValidateBackupChangeHash(ClientContext &context, SetScope scope, Value &parameter) {
	if (!parameter.IsNull() && !StringUtil::CIEquals(parameter.ToString(), "fast") &&
		!StringUtil::CIEquals(parameter.ToString(), "sha256")) {
		throw InvalidInputException("mssql_backup_change_hash: '%s' is neither 'fast' nor 'sha256'",
									parameter.ToString());
	}
}

static void ValidateBackupFuzzy(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		return;
	}
	const auto v = StringUtil::Lower(parameter.ToString());
	if (v != "warn" && v != "error" && v != "ignore") {
		throw InvalidInputException("mssql_backup_fuzzy: '%s' is not 'warn', 'error' or 'ignore'",
									parameter.ToString());
	}
}

static void ValidateDmlPlatform(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		return;
	}
	const auto v = StringUtil::Lower(parameter.ToString());
	if (!v.empty() && v != "sqlserver" && v != "fabric" && v != "synapse") {
		throw InvalidInputException("mssql_test_dml_platform must be '', 'sqlserver', 'fabric' or 'synapse', got '%s'",
									parameter.ToString());
	}
}

// A collation name goes into generated DDL as a bare identifier — COLLATE takes
// no quoting in T-SQL — so it is checked here rather than concatenated blind.
// SQL Server's own collation names are letters, digits and underscores only.
static void ValidateCollationName(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		return;
	}
	const auto name = parameter.ToString();
	for (const char c : name) {
		const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
		if (!ok) {
			throw InvalidInputException("Invalid collation name '%s': expected letters, digits and underscores", name);
		}
	}
}

//===----------------------------------------------------------------------===//
// Registration
//===----------------------------------------------------------------------===//

void RegisterMSSQLSettings(ExtensionLoader &loader) {
	RegisterMSSQLSettings(DBConfig::GetConfig(loader.GetDatabaseInstance()));
}

void RegisterMSSQLSettings(DBConfig &config) {
	// mssql_connection_limit - Maximum connections per attached database context
	config.AddExtensionOption("mssql_connection_limit", "Maximum connections per attached mssql database",
							  LogicalType::BIGINT, Value::BIGINT(tds::DEFAULT_CONNECTION_LIMIT), ValidatePositive,
							  SetScope::GLOBAL);

	// mssql_connection_cache - Enable connection pooling and reuse
	config.AddExtensionOption("mssql_connection_cache", "Enable connection pooling and reuse", LogicalType::BOOLEAN,
							  Value::BOOLEAN(tds::DEFAULT_CONNECTION_CACHE), nullptr, SetScope::GLOBAL);

	// mssql_reset_connection - reset a pooled connection's SESSION before reuse
	// (issue #189). See DEFAULT_RESET_CONNECTION for what `false` takes on: this
	// is "I own this session's state", not "keep my temp tables".
	config.AddExtensionOption("mssql_reset_connection",
							  "Reset session state (temp tables, SET options, open transactions) when a connection "
							  "returns to the pool; false hands that state to the user",
							  LogicalType::BOOLEAN, Value::BOOLEAN(tds::DEFAULT_RESET_CONNECTION), nullptr,
							  SetScope::GLOBAL);

	// mssql_connection_timeout - TCP connection timeout in seconds
	// 0 means the compiled-in default (30 s), not "no timeout" -- see
	// TdsConnection::Connect (spec 073 review).
	config.AddExtensionOption("mssql_connection_timeout",
							  "TCP connection and login timeout in seconds (0 = the default, 30)", LogicalType::BIGINT,
							  Value::BIGINT(tds::DEFAULT_CONNECTION_TIMEOUT), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_login7_max_packet - TEST-ONLY (issue #138). Lowers the LOGIN7 / SSPI
	// integrated-auth fragmentation boundary so the multi-packet send path can be
	// exercised without an AD-sized Kerberos PAC. 0 = production default (4096);
	// effective values are clamped to [256, 32767] when the connection is built.
	config.AddExtensionOption("mssql_login7_max_packet",
							  "TEST-ONLY: max LOGIN7 TDS packet size in bytes for integrated auth (0 = default 4096)",
							  LogicalType::BIGINT, Value::BIGINT(0), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_tds_packet_size - TDS frame size requested in LOGIN7 (spec 055).
	// The server replies with min(requested, its own maximum) in the PACKETSIZE
	// ENVCHANGE and never raises it on its own, so this value is the ceiling for
	// every subsequent packet in BOTH directions: it bounds how many recv() calls
	// a result set costs and how many send() calls a BCP batch costs.
	// Protocol range is [512, 32767]; values outside it are clamped when the
	// connection is built.
	//
	// Default raised from the 4096 the extension had always requested. Measured
	// against SQL Server 2022 (500k rows x 15 mixed columns, medians of 3, see
	// test/bench/bench_results_live_server.md): client CPU per value 106.4 -> 76.8
	// on read and 52.7 -> 38.7 on write, read wall 2.47s -> 1.40s. That server
	// caps the grant at 16384, so requesting 32767 measured identically and we
	// have no evidence either way about servers that would grant more.
	// The cost is server-side memory: SQL Server allocates network buffers per
	// session, so this is 16 KB per pooled connection rather than 4 KB.
	config.AddExtensionOption("mssql_tds_packet_size",
							  "TDS frame size in bytes requested at login, clamped to [512, 32767] (default: 16384)",
							  LogicalType::BIGINT, Value::BIGINT(static_cast<int64_t>(tds::TDS_PREFERRED_PACKET_SIZE)),
							  ValidateNonNegative, SetScope::GLOBAL);

	// mssql_utf8_support - advertise UTF8SUPPORT in LOGIN7 (issue #225).
	// With it, a column whose collation is a UTF-8 one arrives as UTF-8 (0xA7)
	// instead of being transcoded to UTF-16 (0xE7) for us: half the wire bytes for
	// ASCII-heavy data, and the client copies the bytes straight into the vector
	// instead of running the UTF-16 batch decode. Measured on 1M rows of ~41-char
	// values: 85.8 MB -> 43.9 MB on the wire, 0.44 s -> 0.25 s wall.
	// Requesting it is safe everywhere — a server that does not support the feature
	// simply omits the acknowledgement and nothing changes — so this exists to turn
	// the request OFF, not on.
	config.AddExtensionOption("mssql_utf8_support",
							  "Advertise the UTF8SUPPORT feature in LOGIN7 so UTF-8 collation columns arrive as "
							  "UTF-8 instead of UTF-16 (default: true)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_vector_support - ask for VECTORSUPPORT (0x0E, version 2) in LOGIN7 (spec 093 D4). Granted (SQL
	// Server 2025 grants version 1, measured V1), a float32 vector(n) streams its bytes (VECTORTYPE 0xF5);
	// a float16 one, and every vector on a session without the feature, arrive as their JSON text, which
	// the catalog parses -- inexact for float32 (8 significant digits, about 1.5 % of values one ulp off,
	// V2). Read once per catalog at ATTACH, so the logins of one catalog's pool ask alike and its describe
	// and its stream agree (V3). Requesting it is safe on any server: one without the feature omits the
	// acknowledgement. This exists to turn the request OFF, as mssql_utf8_support does.
	config.AddExtensionOption("mssql_vector_support",
							  "Ask for the VECTORSUPPORT feature in LOGIN7 so a float32 vector(n) column streams its "
							  "bytes instead of its JSON text (read at ATTACH; default: true)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_warn_non_utf8_collation - the off switch for the issue #224 warning.
	// Narrowed by spec 092 D9 to the two cases in which code-page bytes still reach
	// a DuckDB VARCHAR verbatim: a catalog with client_transcode false, and a
	// collation newer than the tables. On by default because the behaviour is
	// documented rather than enforced, and a documented behaviour nobody is told
	// about is not much better than an undocumented one. Under client_transcode
	// false the trigger is the majority configuration --
	// SQL_Latin1_General_CP1_CI_AS is the installation default -- so a raw
	// mssql_scan() logs one line per varchar column per query, including for pure
	// ASCII, and anyone who has decided their data is fine needs a way to stop
	// hearing it.
	config.AddExtensionOption("mssql_warn_non_utf8_collation",
							  "Log a warning when a CHAR/VARCHAR/TEXT column's code-page bytes are returned verbatim "
							  "into a DuckDB VARCHAR: client_transcode off, or a collation newer than this build's "
							  "tables (default: true)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_test_fail_metadata_after_rows - TEST ONLY (issue #317).
	//
	// Makes a metadata query throw after N rows have been parsed, which is the
	// only way to reach the partial-load path deliberately: the failures that
	// reach it in the wild — a query timeout, a reset connection, a killed
	// session — all arrive mid-query and cannot be induced from SQL. Without it
	// the invariant "a metadata load that fails leaves the cache exactly as it
	// was" is untestable, and it has now been broken twice (issue #178 in
	// Refresh(), issue #317 in LoadAllSchemasMetadata).
	//
	// 0 = off, and off is free: ExecuteMetadataQuery passes the row callback
	// through untouched, so there is no per-row test to pay for.
	config.AddExtensionOption("mssql_test_fail_metadata_after_rows",
							  "TEST ONLY: make a metadata query fail after this many rows (0 = off)",
							  LogicalType::BIGINT, Value::BIGINT(0), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_test_dml_platform - TEST ONLY (spec 080 D0). Read at ATTACH: the
	// catalog then answers GetDmlCapabilities for this platform whatever its
	// host, so Fabric's DML forms (the subquery form, no VALUES join, no
	// RETURNING) run against a SQL Server while no warehouse is at hand.
	config.AddExtensionOption("mssql_test_dml_platform",
							  "TEST ONLY: the platform whose DML forms an ATTACH uses ('' = by host, 'sqlserver', "
							  "'fabric', 'synapse'); read at ATTACH",
							  LogicalType::VARCHAR, Value(""), ValidateDmlPlatform, SetScope::GLOBAL);

	// mssql_test_skip_server_properties - TEST ONLY (review of #818). Read at
	// ATTACH: the ATTACH query's EngineEdition / ProductMajorVersion are dropped,
	// as when it had no connection, so the read on the first connection the pool
	// opens after it (MSSQLServerProperties) runs against a SQL Server, which
	// answers at ATTACH otherwise.
	config.AddExtensionOption("mssql_test_skip_server_properties",
							  "TEST ONLY: drop the EngineEdition / ProductMajorVersion an ATTACH reads, so the first "
							  "connection after it reads them; read at ATTACH",
							  LogicalType::BOOLEAN, Value::BOOLEAN(false), nullptr, SetScope::GLOBAL);

	// mssql_test_force_intersect_join_form - TEST ONLY (spec 080 D3).
	//
	// A keyless (rung 3) UPDATE / DELETE matches its nullable columns with
	// IS NOT DISTINCT FROM where the server has it (2022+, Azure SQL), and
	// through EXISTS (... INTERSECT ...) everywhere else -- the default, and the
	// only form correct on every server. The integration lane runs a server that
	// takes the operator, so without this the INTERSECT form would never run in
	// CI.
	config.AddExtensionOption("mssql_test_force_intersect_join_form",
							  "TEST ONLY: match a keyless UPDATE / DELETE through EXISTS (... INTERSECT ...) even "
							  "where the server has IS NOT DISTINCT FROM",
							  LogicalType::BOOLEAN, Value::BOOLEAN(false), nullptr, SetScope::GLOBAL);

	// mssql_test_fail_parse_after_tokens - TEST ONLY (issues #323, #344).
	//
	// Puts the TDS token parser of a DML response (INSERT batch, INSERT ...
	// RETURNING, UPDATE, DELETE) into Error once it has returned this many
	// tokens, the way a desync does. A desync cannot be induced from SQL any
	// more (spec 072 taught the parser the procedure tokens), so without this
	// the four response loops' handling of one -- drain without buffering,
	// report it, never hang -- is untestable. 0 = off, and off costs one
	// comparison per token in those four loops only; the result stream is
	// untouched.
	config.AddExtensionOption("mssql_test_fail_parse_after_tokens",
							  "TEST ONLY: put a DML response parser into Error after this many tokens (0 = off)",
							  LogicalType::BIGINT, Value::BIGINT(0), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_browser_timeout_seconds - SQL Server Browser UDP query timeout (spec 045)
	// Used when resolving named instances (host\instance) via MC-SQLR.
	// Short by design — Browser is on the critical path of every named-instance attach.
	config.AddExtensionOption(
		"mssql_browser_timeout_seconds",
		"SQL Server Browser UDP query timeout in seconds for named-instance resolution (default: 3)",
		LogicalType::BIGINT, Value::BIGINT(3), ValidatePositive, SetScope::GLOBAL);

	// mssql_named_instance_resolution - Enable host\instance resolution via SQL Browser (spec 045)
	// Escape hatch for environments that strip outbound UDP 1434.
	config.AddExtensionOption("mssql_named_instance_resolution",
							  "Enable SQL Server Browser (UDP 1434) resolution of host\\instance connection strings",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_idle_timeout - Idle connection timeout in seconds
	config.AddExtensionOption("mssql_idle_timeout", "Idle connection timeout in seconds (0 = no timeout)",
							  LogicalType::BIGINT, Value::BIGINT(tds::DEFAULT_IDLE_TIMEOUT), ValidateNonNegative,
							  SetScope::GLOBAL);

	// mssql_min_connections - Minimum connections to maintain per context
	config.AddExtensionOption("mssql_min_connections", "Minimum connections to maintain per context",
							  LogicalType::BIGINT, Value::BIGINT(tds::DEFAULT_MIN_CONNECTIONS), ValidateNonNegative,
							  SetScope::GLOBAL);

	// mssql_acquire_timeout - Connection acquire timeout in seconds
	config.AddExtensionOption("mssql_acquire_timeout", "Connection acquire timeout in seconds (0 = fail immediately)",
							  LogicalType::BIGINT, Value::BIGINT(tds::DEFAULT_ACQUIRE_TIMEOUT), ValidateNonNegative,
							  SetScope::GLOBAL);

	// mssql_attach_validation_timeout - Spec 047 (US2): timeout for the
	// eager TCP + LOGIN7 round-trip that ATTACH runs to surface bad
	// credentials / unreachable host / wrong DB up front. 0 means use
	// mssql_connection_timeout. Distinct from connection_timeout so
	// operators can give ATTACH a shorter ceiling than steady-state
	// queries (ATTACH is on the user's interactive path; query pool
	// fills can tolerate a longer wait).
	config.AddExtensionOption("mssql_attach_validation_timeout",
							  "Timeout in seconds for the ATTACH-time credential round trip "
							  "(0 = inherit mssql_connection_timeout). Spec 047 / US2.",
							  LogicalType::BIGINT, Value::BIGINT(0), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_azure_identity_hosts - Spec 096 § D1: where a managed identity's request, whose header is worth a token,
	// may go over plain HTTP when the platform names the endpoint in the environment (IDENTITY_ENDPOINT). GLOBAL
	// only: it is a decision about the process, not a session's. The VM's metadata service does not ask it.
	AddGlobalOnlyOption(config, "mssql_azure_identity_hosts",
						"Hosts a managed identity's endpoint named by the environment may have, over plain HTTP: "
						"localhost, IPv4 addresses and subnets, separated by commas "
						"(default: 'localhost, 169.254.0.0/16')",
						LogicalType::VARCHAR, Value(mssql::azure::DEFAULT_IDENTITY_HOSTS), ValidateIdentityHosts);

	// mssql_windows_roots_only - Spec 103: a self-signed certificate that is only in Windows' store of intermediate
	// certificates (CA) is no root, as for Windows itself; until then OpenSSL took it for one. False brings that back
	// for a server that depends on it. GLOBAL only: a session does not decide whom the process trusts. Registered on
	// every platform, so a script is portable; read at ATTACH.
	AddGlobalOnlyOption(
		config, "mssql_windows_roots_only",
		"On Windows, take root certificates from the Trusted Root store only, not a self-signed one from "
		"the store of intermediate certificates (read at ATTACH; default: true)",
		LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr);

	// mssql_query_timeout - Query execution timeout in seconds (0 = no timeout)
	config.AddExtensionOption("mssql_query_timeout", "Query execution timeout in seconds (0 = no timeout, default: 30)",
							  LogicalType::BIGINT, Value::BIGINT(tds::DEFAULT_QUERY_TIMEOUT), ValidateNonNegative,
							  SetScope::GLOBAL);

	// mssql_metadata_timeout - Metadata query timeout in seconds (0 = no timeout)
	// Large catalogs (100K+ tables) may need several minutes for bulk metadata discovery
	config.AddExtensionOption(
		"mssql_metadata_timeout",
		"Metadata query timeout in seconds (default: 300, 0 = no timeout). Increase for very large catalogs",
		LogicalType::BIGINT, Value::BIGINT(tds::DEFAULT_METADATA_TIMEOUT), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_catalog_cache_ttl - Metadata cache TTL in seconds (0 = manual refresh only)
	AddGlobalOnlyOption(config, "mssql_catalog_cache_ttl",
						"Seconds after which cached metadata is read again (default: 0 = kept until refreshed or "
						"invalidated; -1 = read by every statement, or once in a transaction)",
						LogicalType::BIGINT,
						Value::BIGINT(0),  // Default: disabled, manual refresh only
						ValidateCatalogCacheTTL);

	// mssql_catalog_cache_limit - what the metadata of all attached catalogs may keep (spec 102 D6b)
	AddGlobalOnlyOption(
		config, "mssql_catalog_cache_limit",
		"Memory the metadata of all attached SQL Server catalogs may keep together, a percentage of "
		"memory_limit ('10%') or a size ('256MB'); past it the least recently used goes (default: unset, "
		"only the expired goes and what does not fit memory_limit is refused)",
		LogicalType::VARCHAR, Value(LogicalType::VARCHAR), ApplyCatalogCacheLimit);

	// mssql_exec_invalidate_cache - Auto-invalidate the catalog cache after DDL run via mssql_exec()
	// (issue #151). DEFAULT FALSE: like the Postgres extension's postgres_execute, mssql_exec() does
	// not touch the cache by default — invalidate manually with mssql_invalidate_cache() /
	// mssql_refresh_cache() after schema-changing DDL. Set true to auto-invalidate.
	config.AddExtensionOption(
		"mssql_exec_invalidate_cache",
		"Invalidate the catalog cache after DDL executed via mssql_exec() (CREATE/DROP/ALTER/TRUNCATE/RENAME/EXEC)",
		LogicalType::BOOLEAN, Value::BOOLEAN(false), nullptr, SetScope::GLOBAL);

	//===----------------------------------------------------------------------===//
	// Statistics Settings
	//===----------------------------------------------------------------------===//

	// mssql_scan_parameterize_filters (spec 076): the constants of a pushed
	// filter travel as sp_executesql parameters declared from the column, so
	// one server plan serves every value instead of one ad-hoc plan per
	// distinct text. Off is the escape hatch for parameter sniffing -- a plan
	// compiled for one value and reused for a worse one -- and what a reviewer
	// flips to compare plans.
	config.AddExtensionOption("mssql_scan_parameterize_filters",
							  "Send pushed filter constants as sp_executesql parameters (one plan per shape)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_join_filter_pushdown (spec 094 P0): the filters a join pushes into a catalog scan once its build side
	// is known -- IN lists, min / max, a prefix range's bounds -- sent to the server as a superset of the rows the
	// join matches (FilterEncoder::EncodeJoinFilters). Off sends only a join's plain comparison where the server
	// decides it as DuckDB does (issue #758), as before.
	config.AddExtensionOption("mssql_join_filter_pushdown",
							  "Send the filters a join pushes into a catalog scan (IN lists, ranges) to SQL Server",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_vector_pushdown (spec 094 P1): a vector distance (array_distance, array_cosine_distance, the inner
	// products) of a float32 vector(n) column goes to SQL Server 2025 as VECTOR_DISTANCE -- a condition as a
	// superset DuckDB applies again (D0), with the guard of rows the server does not compute as DuckDB (X1c).
	// Read per statement, when the scan's filters are pushed, and per rewrite by the remote-pushdown writer (P1b: a
	// result column or an ORDER BY key of a statement pushed whole). Off: DuckDB computes every distance itself.
	config.AddExtensionOption("mssql_vector_pushdown",
							  "Push vector distances (array_distance, array_cosine_distance, inner products) of a "
							  "float32 vector(n) column to SQL Server as VECTOR_DISTANCE",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_spatial_pushdown (spec 094 P2): a spatial predicate of a geometry / geography column and a constant
	// (core `&&` / ST_Intersects_Extent, the spatial extension's ST_Intersects, ST_Within, ST_Contains, ST_Covers,
	// ST_CoveredBy, ST_Touches, ST_Overlaps, ST_Crosses, ST_Equals, ST_DWithin) goes to the server as a superset
	// DuckDB applies again (D0): the row's envelope against the constant's extent (D3, DQ-3 (a)). Read per
	// statement, when the scan's filters are pushed. Off: DuckDB reads every row and decides alone.
	config.AddExtensionOption("mssql_spatial_pushdown",
							  "Push spatial predicates of a geometry / geography column and a constant to SQL "
							  "Server, as the row's envelope against the constant's extent (DuckDB re-checks)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_pushdown_join_rows_threshold (spec 079 PR E1): a pushed join whose
	// gain is not certain -- no aggregate / DISTINCT / LIMIT over it, a link
	// that equates no unique key (many-to-many, CROSS) -- could send MORE rows
	// than the two scans. It is pushed while every table it joins has fewer
	// rows than this (the catalog's cached count, no round trip); else it is
	// handed back to the scan path. Not checked inside a transaction or on a
	// pool of one connection. 0 disables the check.
	config.AddExtensionOption("mssql_pushdown_join_rows_threshold",
							  "Rows (cached count) from which a remote-pushdown join of uncertain gain stays with the "
							  "catalog scan (0 = always push)",
							  LogicalType::BIGINT, Value::BIGINT(1000000), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_pushdown_min_rows (spec 079 PR E2): a statement whose tables hold
	// fewer rows than this together (the cached counts, no round trip) stays
	// with the scan path, where a small read costs less than the server's
	// execution (measured on a local server: an aggregate or QUALIFY over 5k-50k
	// rows). 0 = no floor, the default: joins and TOP N gain from a few thousand
	// rows, and a network moves the line down. Not checked inside a
	// transaction or on a pool of one connection, nor when a view (no count of
	// its own) is read.
	config.AddExtensionOption("mssql_pushdown_min_rows",
							  "Rows (cached counts, summed over the tables a statement reads) below which remote "
							  "pushdown leaves it to the catalog scans (0 = no floor)",
							  LogicalType::BIGINT, Value::BIGINT(0), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_enable_statistics - Enable statistics collection for optimizer
	config.AddExtensionOption("mssql_enable_statistics",
							  "Enable statistics collection from SQL Server for query optimizer", LogicalType::BOOLEAN,
							  Value::BOOLEAN(DEFAULT_STATISTICS_ENABLED), nullptr, SetScope::GLOBAL);

	// mssql_statistics_level - Statistics detail level (0=rowcount, 1=+histogram, 2=+NDV)
	config.AddExtensionOption("mssql_statistics_level",
							  "Statistics detail level: 0=row count, 1=+histogram min/max, 2=+NDV", LogicalType::BIGINT,
							  Value::BIGINT(DEFAULT_STATISTICS_LEVEL), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_statistics_use_dbcc - Allow DBCC SHOW_STATISTICS for column stats
	config.AddExtensionOption(
		"mssql_statistics_use_dbcc", "Allow DBCC SHOW_STATISTICS for column statistics (requires permissions)",
		LogicalType::BOOLEAN, Value::BOOLEAN(DEFAULT_STATISTICS_USE_DBCC), nullptr, SetScope::GLOBAL);

	// mssql_statistics_cache_ttl_seconds - Statistics cache TTL
	config.AddExtensionOption("mssql_statistics_cache_ttl_seconds", "Statistics cache TTL in seconds",
							  LogicalType::BIGINT, Value::BIGINT(DEFAULT_STATISTICS_CACHE_TTL), ValidateNonNegative,
							  SetScope::GLOBAL);

	//===----------------------------------------------------------------------===//
	// INSERT Settings
	//===----------------------------------------------------------------------===//

	// mssql_insert_batch_size - Maximum rows per INSERT statement
	// SQL Server limits VALUES clause to 1000 rows per INSERT
	config.AddExtensionOption("mssql_insert_batch_size", "Maximum rows per INSERT statement (SQL Server limit: 1000)",
							  LogicalType::BIGINT, Value::BIGINT(MSSQL_DEFAULT_INSERT_BATCH_SIZE), ValidatePositive,
							  SetScope::GLOBAL);

	// mssql_insert_max_rows_per_statement - Hard cap on rows per INSERT statement
	config.AddExtensionOption("mssql_insert_max_rows_per_statement",
							  "Hard cap on rows per INSERT statement (SQL Server limit: 1000)", LogicalType::BIGINT,
							  Value::BIGINT(MSSQL_DEFAULT_INSERT_MAX_ROWS_PER_STATEMENT), ValidatePositive,
							  SetScope::GLOBAL);

	// mssql_insert_max_sql_bytes - Maximum SQL statement size in bytes
	config.AddExtensionOption("mssql_insert_max_sql_bytes", "Maximum SQL statement size in bytes", LogicalType::BIGINT,
							  Value::BIGINT(MSSQL_DEFAULT_INSERT_MAX_SQL_BYTES), ValidatePositive, SetScope::GLOBAL);

	// mssql_insert_use_bcp - INSERT loads through INSERT BULK (spec 062 W1);
	// the escape hatch mssql_ctas_use_bcp is for CTAS. RETURNING and an
	// explicit identity column stay on the statement path whatever this says.
	config.AddExtensionOption("mssql_insert_use_bcp",
							  "Load INSERT rows through the BCP protocol above mssql_insert_bcp_threshold rows "
							  "(RETURNING and an explicit identity column always use statements)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(MSSQL_DEFAULT_INSERT_USE_BCP), nullptr,
							  SetScope::GLOBAL);

	// mssql_insert_bcp_threshold - rows an INSERT may have and still go as
	// statements. Decided at run time by buffering, not by a plan estimate.
	config.AddExtensionOption(
		"mssql_insert_bcp_threshold", "Rows up to which an INSERT is sent as statements rather than a bulk load",
		LogicalType::BIGINT, Value::BIGINT(MSSQL_DEFAULT_INSERT_BCP_THRESHOLD), ValidatePositive, SetScope::GLOBAL);

	//===----------------------------------------------------------------------===//
	// DML (UPDATE/DELETE) Settings
	//===----------------------------------------------------------------------===//

	// mssql_dml_batch_size - Maximum rows per UPDATE/DELETE batch
	// Conservative default (500) to stay well under SQL Server's ~2100 parameter limit
	config.AddExtensionOption(
		"mssql_dml_batch_size", "Maximum rows per UPDATE/DELETE batch (default: 500, affects parameter count)",
		LogicalType::BIGINT, Value::BIGINT(MSSQL_DEFAULT_DML_BATCH_SIZE), ValidatePositive, SetScope::GLOBAL);

	// mssql_dml_stage_threshold - spec 080 D3. Rows up to which an UPDATE /
	// DELETE on a keyed table goes as VALUES-join statements (rows counted as
	// they arrive); past it the rows go into a session #stage by INSERT BULK and
	// one UPDATE / DELETE ... JOIN #stage writes them. A keyless table always
	// stages. 0 stages every statement.
	config.AddExtensionOption("mssql_dml_stage_threshold",
							  "Rows up to which an UPDATE/DELETE on a keyed table is sent as VALUES-join statements; "
							  "past it the rows go through a #stage table (0 = always stage, default: 1000)",
							  LogicalType::BIGINT, Value::BIGINT(MSSQL_DEFAULT_DML_STAGE_THRESHOLD),
							  ValidateNonNegative, SetScope::GLOBAL);

	// Spec 080 D5: whether the remote-pushdown rewriter sends an UPDATE / DELETE
	// it can render to the server as one statement (mssql_dml). Read per
	// rewrite, as mssql_remote_pushdown is: the switch for the
	// DML half alone. Off, every UPDATE / DELETE takes the shipped path.
	config.AddExtensionOption("mssql_dml_pushdown",
							  "Send an UPDATE / DELETE the remote-pushdown rewriter can render to SQL Server as one "
							  "statement (default: true)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_dml_max_parameters - Maximum parameters per DML statement
	// SQL Server limit is approximately 2100, we use 2000 for safety margin
	config.AddExtensionOption(
		"mssql_dml_max_parameters", "Maximum parameters per UPDATE/DELETE statement (SQL Server limit ~2100)",
		LogicalType::BIGINT, Value::BIGINT(MSSQL_DEFAULT_DML_MAX_PARAMETERS), ValidatePositive, SetScope::GLOBAL);

	//===----------------------------------------------------------------------===//
	// CTAS (CREATE TABLE AS SELECT) Settings
	//===----------------------------------------------------------------------===//

	// mssql_ctas_drop_on_failure - Drop table if CTAS insert phase fails
	config.AddExtensionOption("mssql_ctas_drop_on_failure",
							  "Drop table if CTAS insert phase fails (default: false, table remains for debugging)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(false), nullptr, SetScope::GLOBAL);

	// mssql_ctas_text_type - Text column type for CTAS: NVARCHAR or VARCHAR
	// Governs BOTH table-creating data paths — CTAS and COPY — so the two cannot
	// disagree about what an unannotated DuckDB VARCHAR becomes (spec 060 D7).
	// The name is historical: it predates COPY honouring it.
	config.AddExtensionOption("mssql_ctas_text_type",
							  "Type given to an unannotated VARCHAR column by CTAS and COPY: NVARCHAR (Unicode, "
							  "default) or VARCHAR (single-byte, needs a UTF-8 collation)",
							  LogicalType::VARCHAR, Value("NVARCHAR"), nullptr, SetScope::GLOBAL);

	// mssql_default_string_length - length given to an unannotated VARCHAR column
	// created by CTAS or COPY (spec 060 D9). 0 means MAX, which is what a plain
	// VARCHAR has always meant, so nothing changes for anyone who sets nothing.
	//
	// It exists because nvarchar(max) is a poor default for a loaded table: it
	// measured 4.1x slower to load than a sized target. A value states "no string
	// in this data is longer than n" — SQL Server rejects anything longer, and
	// the extension's own guard catches it before the batch is sent. Above the
	// inline limit (4000 for NVARCHAR, 8000 for VARCHAR) the column stays MAX.
	//
	// Per-column control is a cast — MSSQL_NVARCHAR(n) / MSSQL_VARCHAR(n) — and
	// beats this for anything but a uniform schema.
	config.AddExtensionOption("mssql_default_string_length",
							  "Length for an unannotated VARCHAR column created by CTAS/COPY (0 = MAX, the default)",
							  LogicalType::BIGINT, Value::BIGINT(0), nullptr, SetScope::GLOBAL);

	// mssql_utf8_collation - collation for VARCHAR targets (issue #225).
	// Only consulted when mssql_ctas_text_type is VARCHAR and the server granted
	// UTF8SUPPORT at login. The default is BIN2 — binary comparison, no
	// linguistic rules, so case- and accent-SENSITIVE — because that is what
	// Fabric Warehouse defaults to, and a binary collation has no locale to be
	// wrong about (spec 064 D0). Users who want linguistic matching set a CI_AS
	// UTF-8 collation here or per column via MSSQL_VARCHAR(n, 'collation'); the
	// collation is stored in the schema and governs every later comparison
	// against the column. Empty means "add no COLLATE clause", which lets the
	// column inherit the database default — right when that default is already
	// UTF-8, and the way back to the pre-#225 behaviour otherwise. The name is
	// not validated here: SQL Server rejects an unknown collation by name, which
	// is a clearer error than anything this could say.
	config.AddExtensionOption(
		"mssql_utf8_collation",
		"Collation given to VARCHAR columns created by CTAS when the server supports UTF-8 "
		"(default: Latin1_General_100_BIN2_UTF8, matching Fabric; empty inherits the database default)",
		LogicalType::VARCHAR, Value(mssql::MSSQL_DEFAULT_UTF8_COLLATION), ValidateCollationName, SetScope::GLOBAL);

	// mssql_catalog_native_types - report MSSQL_VARCHAR(n) / MSSQL_NVARCHAR(n) for
	// the string columns of attached tables instead of a bare VARCHAR (spec 060).
	// On by default, because it is what lets a target inherit its source's
	// declared lengths with no cast written by anyone: COPY (SELECT * FROM
	// d.dbo.Src) TO 'd.dbo.Dst' reproduces Src's column types. The cost is that
	// DESCRIBE and duckdb_columns() print the annotated name, so tooling that
	// matches on the literal string "VARCHAR" sees something new — that is what
	// this setting turns off. The values are ordinary DuckDB strings either way,
	// and n constrains nothing on the DuckDB side.
	//
	// Read when a table entry is built, so a change applies to entries loaded
	// afterwards; call mssql_invalidate_cache() to apply it to cached ones.
	config.AddExtensionOption("mssql_catalog_native_types",
							  "Report MSSQL_VARCHAR(n)/MSSQL_NVARCHAR(n) for attached string columns instead of "
							  "VARCHAR (default: true)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_default_table_kind - shape of a table CTAS/COPY creates (spec 060 D9).
	// HEAP is SQL Server's own default and what the extension has always made.
	// COLUMNSTORE creates a clustered columnstore index right after the table,
	// which is where the large storage win lives for analytic loads; it is a
	// separate DDL statement because a columnstore index cannot be declared
	// inside CREATE TABLE. Per-statement control is the COPY table_kind option
	// or CREATE TABLE ... WITH (table_kind = '...').
	config.AddExtensionOption("mssql_default_table_kind",
							  "Shape of a table created by CTAS/COPY: HEAP (default) or COLUMNSTORE",
							  LogicalType::VARCHAR, Value("HEAP"), nullptr, SetScope::GLOBAL);

	// mssql_ctas_use_bcp - Use BCP protocol for CTAS data transfer
	// BCP is 2-10x faster than batched INSERT statements
	config.AddExtensionOption("mssql_ctas_use_bcp",
							  "Use BCP protocol for CTAS data transfer (default: true, 2-10x faster than INSERT)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(DEFAULT_CTAS_USE_BCP), nullptr, SetScope::GLOBAL);

	//===----------------------------------------------------------------------===//
	// COPY/BCP Settings
	//===----------------------------------------------------------------------===//

	// mssql_copy_flush_rows - Rows before flushing to SQL Server
	// Controls memory usage on both DuckDB and SQL Server sides
	// 0 = no intermediate flushes (WARNING: high memory usage for large datasets)
	config.AddExtensionOption(
		"mssql_copy_flush_rows",
		"Rows per bulk-load batch sent to SQL Server (default: 102400 — SQL Server's threshold for writing "
		"compressed columnstore rowgroups directly; 0 = one batch at the end, high memory)",
		LogicalType::BIGINT, Value::BIGINT(MSSQL_DEFAULT_COPY_FLUSH_ROWS), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_copy_parallel_writers — concurrent bulk-load connections per COPY
	// (spec 057 step 7). 0 derives it from DuckDB's thread count, capped.
	config.AddExtensionOption(
		"mssql_copy_parallel_writers",
		"Concurrent bulk-load connections a single COPY/CTAS may open (default: 0 = derive from DuckDB's "
		"thread count, capped at 8). 1 disables parallel loading. Ignored inside an explicit transaction, "
		"where the connection is pinned",
		LogicalType::BIGINT, Value::BIGINT(MSSQL_DEFAULT_COPY_PARALLEL_WRITERS), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_copy_tablock — 'auto' | 'true' | 'false' (spec 057 step 1).
	//
	// Tri-state, and it has to be: the previous BOOLEAN could not express "the
	// user did not choose". Both auto-TABLOCK sites read `tablock_explicit`,
	// which was set from `TryGetCurrentSetting(...)` succeeding — and that
	// succeeds unconditionally for an option with a registered default, so the
	// flag was ALWAYS true and both auto branches were dead code from spec 030
	// (issue #45) until now. INSERT BULK went out with no TABLOCK on every
	// create-then-load, contradicting the documented behaviour.
	//
	// 'auto' decides from the target's shape, which is what the measurements
	// support and "newness" never did:
	//   heap                  -> ON  (4 concurrent loaders: 1.70 s vs 11.97 s;
	//                                 BU locks are mutually compatible)
	//   anything clustered    -> OFF (TABLOCK serialises the loaders — rowstore
	//                                 2.11 s/M with vs 1.20 s/M without;
	//                                 columnstore 8.92 s vs 5.23 s on 2M rows,
	//                                 the server pinned to ONE core with the hint
	//                                 and spread over three without it, and the
	//                                 compression identical either way)
	// Magnitudes are from an emulated server and are upper bounds; the
	// directions have mechanisms and hold.
	//
	// The columnstore half read ON until spec 057 step 7, on the guess that it
	// behaves like a heap. Nothing could test that while only one session ever
	// loaded; making the loads concurrent showed the opposite.
	//
	// `SET mssql_copy_tablock = true` still works — DuckDB casts the boolean to
	// this option's VARCHAR.
	config.AddExtensionOption("mssql_copy_tablock",
							  "TABLOCK hint for COPY/BCP: 'auto' (by target shape — heap on, anything "
							  "clustered off), 'true', or 'false'",
							  LogicalType::VARCHAR, Value("auto"), nullptr, SetScope::GLOBAL);

	//===----------------------------------------------------------------------===//
	// VARCHAR Encoding Settings (Spec 026)
	//===----------------------------------------------------------------------===//

	//===----------------------------------------------------------------------===//
	// ORDER BY Pushdown Settings (Spec 039)
	//===----------------------------------------------------------------------===//

	// mssql_order_pushdown - Enable ORDER BY pushdown to SQL Server
	// When enabled, ORDER BY clauses on simple column references and supported functions
	// are pushed to SQL Server. Disabled by default for backward compatibility.
	config.AddExtensionOption("mssql_order_pushdown", "Enable ORDER BY pushdown to SQL Server (default: false)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(false), nullptr, SetScope::GLOBAL);

	// mssql_remote_pushdown - Spec 079: offer whole statements to DuckDB's
	// remote-pushdown rewriter, which then runs what this catalog can render as
	// one T-SQL statement on the server. On by default since PR E2. Read per
	// statement since D6's revision (owner, 2026-12-17): a SET in the session
	// first, then the catalog's `remote_pushdown` ATTACH option, then SET GLOBAL
	// (MSSQLCatalog::RemotePushdownOn) -- so every catalog answers
	// Supports(IS_REMOTE / EXECUTE_QUERY_NODE), and the dry run declines. A plain
	// SET is the session's (SetScope::SESSION).
	config.AddExtensionOption("mssql_remote_pushdown",
							  "Push whole statements to SQL Server through DuckDB's remote-pushdown rewriter; per "
							  "statement: this session's SET, else the remote_pushdown ATTACH option, else SET GLOBAL "
							  "(default: true)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::SESSION);

	// mssql_maxdop (owner, 2026-12-17; spec 094 X7): `OPTION (MAXDOP n)` on the
	// statements the extension writes -- a catalog scan, a statement pushed
	// whole, a staged UPDATE / DELETE / MERGE; never a user's own SQL
	// (mssql_scan, mssql_exec) or a metadata query. 0: no hint. Per statement:
	// a SET in the session, then the catalog's `maxdop` ATTACH option, then SET
	// GLOBAL (MSSQLCatalog::Maxdop).
	config.AddExtensionOption("mssql_maxdop",
							  "OPTION (MAXDOP n) on the statements the extension writes (0: no hint); per statement: "
							  "this session's SET, else the maxdop ATTACH option, else SET GLOBAL (default: 0)",
							  LogicalType::BIGINT, Value::BIGINT(0), ValidateMaxdop, SetScope::SESSION);

	// mssql_backup_cache - Spec 085 D9 (task 22): a backup file function keeps what it opened -- the
	// headers, the page index, the allocation map, the bootstrap tables -- in the DuckDB instance's
	// ObjectCache, keyed by every file's path, size and version tag, so the next call on the same
	// files reads none of it again. Off: every call opens the backup anew.
	config.AddExtensionOption("mssql_backup_cache",
							  "Keep an opened backup (headers, page index, allocation, catalog base tables) for the "
							  "next call on the same unchanged files, in the DuckDB instance's object cache "
							  "(default: true)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true));

	// mssql_backup_cache_ttl - Spec 090 C6: how long a history of backups attached (ATTACH ... (TYPE mssql_backup,
	// history true)) is read before a transaction's first touch of it looks at its files again: new and changed ones
	// read, gone ones out. An ATTACH's cache_ttl wins.
	config.AddExtensionOption(
		"mssql_backup_cache_ttl",
		"Seconds after which a transaction's first use of an attached backup history looks for new, "
		"changed and removed backup files (default: 300; 0 = only mssql_backup_refresh does; an "
		"ATTACH's cache_ttl option wins)",
		LogicalType::BIGINT, Value::BIGINT(300), ValidateNonNegative, SetScope::GLOBAL);

	// mssql_backup_sweep - Spec 097 task 6 (*Many tables*): a backup's searched data passes (a compressed container's,
	// under the default layout) read whole as parallel ranges when it is opened, every block placed: for an importer
	// reading every table. A call's backup only where the opened-file cache keeps it. Without it a remote pass is swept
	// once its readers want half of its cache blocks. An ATTACH's sweep option wins, and the setting at the ATTACH
	// holds for the attached backup.
	config.AddExtensionOption("mssql_backup_sweep",
							  "Read a backup's searched data passes whole as parallel ranges when a call opens it (one "
							  "the opened-file cache keeps), every block placed: for reading every table (default: "
							  "false; an ATTACH's sweep option wins)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(false));

	// mssql_spatial_validate - Spec 093 T6 (DQ-51): the V (valid) bit of a geometry / geography value written to
	// SQL Server is the write kernel's simple checks, as GDAL's driver sets it without GEOS; on, the spatial
	// extension's ST_IsValid decides it too (refused while spatial is not loaded). The COPY / ATTACH option
	// spatial_validate wins.
	config.AddExtensionOption("mssql_spatial_validate",
							  "Check each geometry / geography value written with the spatial extension's ST_IsValid "
							  "(GEOS) for its valid flag; needs LOAD spatial (default false: simple checks)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(false));
	// mssql_backup_strict_layout - Spec 097 D2: a compressed or encrypted backup's container passes found by DQ-41's
	// walk (from the chain's start or a seek index entry) instead of resync (D1, the default). Resync reads only the
	// blocks a table's pages are in; a compressed block without encryption can carry row bytes verbatim, so a
	// writer to the source database could plant headers a probe takes for real ones: an importer that does not
	// trust the source's row data sets this. The call's strict_layout := wins, then an ATTACH's. Its default is true
	// under MSSQL_TEST_BACKUP_STRICT_LAYOUT=1, the test matrix's knob: CI runs the backup tests under both layouts.
	const char *strict_env = std::getenv("MSSQL_TEST_BACKUP_STRICT_LAYOUT");
	const bool strict_default = strict_env && std::string(strict_env) == "1";
	config.AddExtensionOption("mssql_backup_strict_layout",
							  "Find a compressed or encrypted backup's blocks by walking its chain (reads every byte "
							  "before a table's) instead of resync (default false: only the blocks a scan needs; "
							  "true for a backup whose row data is not trusted)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(strict_default));

	// mssql_backup_fuzzy - Spec 085 D11 (task 27): what a backup function does with a table the backup's
	// log tail says is not consistent (a transaction open at its end changed it, or one finished after
	// its pages were copied): 'warn' (read it, one WARNING per table in duckdb_logs), 'error' (refuse it
	// by name: what an importer passes) or 'ignore'. The call's fuzzy := wins, then an ATTACH's.
	config.AddExtensionOption("mssql_backup_fuzzy",
							  "What a backup function that reads a table's rows (the scan, the change listing, "
							  "mssql_backup_catalog) does with one its log tail says is not consistent: 'warn' "
							  "(default: read it, log a WARNING), 'error' (refuse it) or 'ignore'",
							  LogicalType::VARCHAR, Value("warn"), ValidateBackupFuzzy);

	// mssql_backup_change_hash - Spec 085 PR 4c-3: how mssql_backup_table_changes tells two versions of
	// a row apart where it keeps their digests, not their bytes (a row moved between pages, a value
	// stored off row): 'fast', XXH64 with the length (owner, 2026-11-18: the source's writers are
	// trusted), or 'sha256', which bytes chosen to collide cannot fool (backup_hash.hpp).
	config.AddExtensionOption("mssql_backup_change_hash",
							  "How mssql_backup_table_changes compares rows it keeps by digest: 'fast' (XXH64, "
							  "default) or 'sha256' (collision resistant)",
							  LogicalType::VARCHAR, Value("fast"), ValidateBackupChangeHash);

	// mssql_client_transcode - Spec 092 D4: read code-page text as bytes and
	// transcode it on the client, with the tables spec 091 generated from the server.
	// Read once per catalog, at ATTACH: one catalog must not mix the two forms. Two
	// ATTACHes of one DSN (the client_transcode option) measure both in one session.
	config.AddExtensionOption("mssql_client_transcode",
							  "Read code-page CHAR / VARCHAR as bytes and transcode them to UTF-8 on the client; "
							  "read at ATTACH (default: true)",
							  LogicalType::BOOLEAN, Value::BOOLEAN(true), nullptr, SetScope::GLOBAL);

	// mssql_datetime2_7_as - Spec 093 D8 (DQ-44): the type a datetime2(7) column is read
	// as. 'timestamp_ns' keeps every 100 ns tick and reads a value outside 1677-2262 as
	// NULL; 'timestamp' reads 0001-9999 with the 100 ns digit truncated, compared and
	// keyed as time(7) is. Read once per catalog at ATTACH, like mssql_client_transcode
	// (the connection's datetime2_7_as wins: ATTACH option, secret, connection string, URI).
	config.AddExtensionOption("mssql_datetime2_7_as",
							  "Type a datetime2(7) column is read as: 'timestamp_ns' (default; 1677-2262, else NULL) "
							  "or 'timestamp' (0001-9999, the 100 ns digit truncated); read at ATTACH",
							  LogicalType::VARCHAR, Value("timestamp_ns"), ValidateDatetime2As, SetScope::GLOBAL);

	// mssql_convert_varchar_max - Convert VARCHAR(MAX) to NVARCHAR(MAX) in table scans
	// When true: VARCHAR(MAX) with non-UTF8 collation is wrapped in CAST(... AS NVARCHAR(MAX))
	// When false: VARCHAR(MAX) is NOT converted (preserves 4096-byte TDS buffer capacity)
	// Note: This only applies to catalog table scans, not mssql_scan() raw queries, and
	// only to a column the client does not transcode (spec 092 D9): a single-byte page's
	// is read as itself either way. On a double-byte page false drops the cast, and the
	// client transcodes it by the wire's page.
	config.AddExtensionOption(
		"mssql_convert_varchar_max",
		"Convert VARCHAR(MAX) to NVARCHAR(MAX) in table scans for UTF-8 compatibility (default: true)",
		LogicalType::BOOLEAN, Value::BOOLEAN(DEFAULT_CONVERT_VARCHAR_MAX), nullptr, SetScope::GLOBAL);
}

//===----------------------------------------------------------------------===//
// Reading a setting
//===----------------------------------------------------------------------===//

// What a lookup found, in the setting's type; the registered default for nothing or a NULL. DuckDB stores
// `SET x = NULL` as NULL, and a value given when the database is opened is stored unvalidated (cast to the
// setting's type when the extension was already loaded, as given otherwise).
static Value SettingOrDefault(const DBConfig &config, const char *name, bool found, const Value &value) {
	ExtensionOption option;
	if (!config.TryGetExtensionOption(name, option)) {
		throw InternalException("MSSQL setting '%s' is not registered", name);
	}
	if (!found || value.IsNull()) {
		return option.default_value;
	}
	if (value.type() == option.type) {
		return value;
	}
	auto cast = value.DefaultTryCastAs(option.type);
	if (!cast) {
		throw InvalidInputException("MSSQL setting '%s' expects %s, got '%s'", name, option.type.ToString(),
									value.ToString());
	}
	return *cast;
}

Value MSSQLSettingValue(ClientContext &context, const char *name) {
	Value value;
	const bool found = static_cast<bool>(context.TryGetCurrentSetting(name, value));
	return SettingOrDefault(DBConfig::GetConfig(context), name, found, value);
}

bool MSSQLSettingBool(ClientContext &context, const char *name) {
	return BooleanValue::Get(MSSQLSettingValue(context, name));
}

bool MSSQLSessionSetting(ClientContext &context, const char *name, Value &out) {
	Value value;
	auto lookup = context.TryGetCurrentSetting(name, value);
	if (!lookup || lookup.GetScope() != SettingScope::LOCAL || value.IsNull()) {
		return false;
	}
	out = SettingOrDefault(DBConfig::GetConfig(context), name, true, value);
	return true;
}

Value MSSQLGlobalSetting(ClientContext &context, const char *name) {
	auto &config = DBConfig::GetConfig(context);
	Value value;
	const bool found = static_cast<bool>(config.TryGetCurrentSetting(name, value));
	return SettingOrDefault(config, name, found, value);
}

int64_t MSSQLSettingInt(ClientContext &context, const char *name) {
	return BigIntValue::Get(MSSQLSettingValue(context, name));
}

string MSSQLSettingString(ClientContext &context, const char *name) {
	return StringValue::Get(MSSQLSettingValue(context, name));
}

bool MSSQLSettingBool(const DBConfig &config, const char *name) {
	Value value;
	const bool found = static_cast<bool>(config.TryGetCurrentSetting(name, value));
	return BooleanValue::Get(SettingOrDefault(config, name, found, value));
}

string MSSQLSettingString(const DBConfig &config, const char *name) {
	Value value;
	const bool found = static_cast<bool>(config.TryGetCurrentSetting(name, value));
	return StringValue::Get(SettingOrDefault(config, name, found, value));
}

//===----------------------------------------------------------------------===//
// Loading Configuration
//===----------------------------------------------------------------------===//

bool LoadErrorOnDivisionByZero(ClientContext &context) {
	Value value;
	if (context.TryGetCurrentSetting("error_on_division_by_zero", value) && !value.IsNull()) {
		return value.GetValue<bool>();
	}
	return true;
}

MSSQLPoolConfig LoadPoolConfig(ClientContext &context) {
	MSSQLPoolConfig config;
	config.connection_limit = static_cast<size_t>(MSSQLSettingInt(context, "mssql_connection_limit"));

	config.connection_cache = MSSQLSettingBool(context, "mssql_connection_cache");

	config.connection_timeout = static_cast<int>(MSSQLSettingInt(context, "mssql_connection_timeout"));

	config.idle_timeout = static_cast<int>(MSSQLSettingInt(context, "mssql_idle_timeout"));

	config.min_connections = static_cast<size_t>(MSSQLSettingInt(context, "mssql_min_connections"));

	config.acquire_timeout = static_cast<int>(MSSQLSettingInt(context, "mssql_acquire_timeout"));

	config.query_timeout = static_cast<int>(MSSQLSettingInt(context, "mssql_query_timeout"));

	config.metadata_timeout = static_cast<int>(MSSQLSettingInt(context, "mssql_metadata_timeout"));

	config.login7_max_packet = MSSQLSettingInt(context, "mssql_login7_max_packet");

	config.tds_packet_size = MSSQLSettingInt(context, "mssql_tds_packet_size");

	config.utf8_support = MSSQLSettingBool(context, "mssql_utf8_support");

	config.vector_support = MSSQLSettingBool(context, "mssql_vector_support");

	config.windows_roots_only = MSSQLSettingBool(context, "mssql_windows_roots_only");

	return config;
}

int64_t LoadCatalogCacheTTL(ClientContext &context) {
	return MSSQLSettingInt(context, "mssql_catalog_cache_ttl");
}

string LoadCatalogCacheLimit(ClientContext &context) {
	const Value limit = MSSQLSettingValue(context, "mssql_catalog_cache_limit");
	return limit.IsNull() ? string() : StringValue::Get(limit);
}

int LoadQueryTimeout(ClientContext &context) {
	return static_cast<int>(MSSQLSettingInt(context, "mssql_query_timeout"));
}

int64_t LoadTestFailMetadataAfterRows(ClientContext &context) {
	return MSSQLSettingInt(context, "mssql_test_fail_metadata_after_rows");
}

int64_t LoadPushdownJoinRowsThreshold(ClientContext &context) {
	return MSSQLSettingInt(context, "mssql_pushdown_join_rows_threshold");
}

int64_t LoadPushdownMinRows(ClientContext &context) {
	return MSSQLSettingInt(context, "mssql_pushdown_min_rows");
}

bool LoadScanParameterizeFilters(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_scan_parameterize_filters");
}

bool LoadJoinFilterPushdown(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_join_filter_pushdown");
}

bool LoadVectorPushdown(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_vector_pushdown");
}

bool LoadSpatialPushdown(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_spatial_pushdown");
}

bool LoadDmlPushdown(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_dml_pushdown");
}

bool LoadTestForceIntersectJoinForm(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_test_force_intersect_join_form");
}

int64_t LoadTestFailParseAfterTokens(ClientContext &context) {
	return MSSQLSettingInt(context, "mssql_test_fail_parse_after_tokens");
}

int LoadMetadataTimeout(ClientContext &context) {
	return static_cast<int>(MSSQLSettingInt(context, "mssql_metadata_timeout"));
}

// Spec 047 (US2): timeout for the eager ATTACH-time credential round trip.
// 0 ⇒ fall back to mssql_connection_timeout (the steady-state ceiling).
int LoadAttachValidationTimeout(ClientContext &context) {
	const auto seconds = static_cast<int>(MSSQLSettingInt(context, "mssql_attach_validation_timeout"));
	if (seconds > 0) {
		return seconds;
	}
	return static_cast<int>(MSSQLSettingInt(context, "mssql_connection_timeout"));
}

//===----------------------------------------------------------------------===//
// Statistics Configuration Loading
//===----------------------------------------------------------------------===//

bool LoadStatisticsEnabled(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_enable_statistics");
}

int64_t LoadStatisticsLevel(ClientContext &context) {
	return MSSQLSettingInt(context, "mssql_statistics_level");
}

bool LoadStatisticsUseDBCC(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_statistics_use_dbcc");
}

int64_t LoadStatisticsCacheTTL(ClientContext &context) {
	return MSSQLSettingInt(context, "mssql_statistics_cache_ttl_seconds");
}

MSSQLStatisticsConfig LoadStatisticsConfig(ClientContext &context) {
	MSSQLStatisticsConfig config;
	config.enabled = LoadStatisticsEnabled(context);
	config.level = LoadStatisticsLevel(context);
	config.use_dbcc = LoadStatisticsUseDBCC(context);
	config.cache_ttl_seconds = LoadStatisticsCacheTTL(context);
	return config;
}

//===----------------------------------------------------------------------===//
// INSERT Configuration Loading
//===----------------------------------------------------------------------===//

MSSQLInsertConfig LoadInsertConfig(ClientContext &context) {
	MSSQLInsertConfig config;
	config.batch_size = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_insert_batch_size"));

	config.max_rows_per_statement = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_insert_max_rows_per_statement"));

	config.max_sql_bytes = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_insert_max_sql_bytes"));

	config.use_bcp = MSSQLSettingBool(context, "mssql_insert_use_bcp");

	config.bcp_threshold = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_insert_bcp_threshold"));

	// Validate loaded config
	config.Validate();

	return config;
}

//===----------------------------------------------------------------------===//
// CTAS Configuration Loading
//===----------------------------------------------------------------------===//

namespace mssql {

CTASTextType CTASConfig::ParseTextType(const string &text_type_str) {
	auto upper = StringUtil::Upper(text_type_str);
	if (upper == "NVARCHAR") {
		return CTASTextType::NVARCHAR;
	} else if (upper == "VARCHAR") {
		return CTASTextType::VARCHAR;
	}
	throw InvalidInputException("Invalid mssql_ctas_text_type: '%s'. Must be 'NVARCHAR' or 'VARCHAR'", text_type_str);
}

CTASConfig CTASConfig::Load(ClientContext &context) {
	return LoadCTASConfig(context);
}

CTASConfig LoadCTASConfig(ClientContext &context) {
	CTASConfig config;
	// Load drop_on_failure setting
	config.drop_on_failure = MSSQLSettingBool(context, "mssql_ctas_drop_on_failure");

	// Load text_type setting
	config.text_type = CTASConfig::ParseTextType(MSSQLSettingString(context, "mssql_ctas_text_type"));

	// Load the UTF-8 collation for VARCHAR targets (issue #225)
	config.utf8_collation = MSSQLSettingString(context, "mssql_utf8_collation");

	// Spec 060 D9: shape of the table CTAS creates
	config.table_options = MSSQLTableOptions::FromSettings(context);

	// Spec 060 D9: default length for an unannotated VARCHAR column
	const int64_t raw_length = MSSQLSettingInt(context, "mssql_default_string_length");
	config.default_string_length = raw_length <= 0 ? 0 : static_cast<int32_t>(std::min<int64_t>(raw_length, INT32_MAX));

	// Inherit INSERT settings for batch insert phase (when use_bcp = false)
	config.batch_size = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_insert_batch_size"));

	config.max_rows_per_statement = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_insert_max_rows_per_statement"));

	config.max_sql_bytes = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_insert_max_sql_bytes"));

	//===----------------------------------------------------------------------===//
	// BCP Mode Settings (Spec 027)
	//===----------------------------------------------------------------------===//

	// Load use_bcp setting (default: true)
	config.use_bcp = MSSQLSettingBool(context, "mssql_ctas_use_bcp");

	// Inherit BCP settings from COPY configuration
	config.bcp_flush_rows = static_cast<idx_t>(MSSQLSettingInt(context, "mssql_copy_flush_rows"));

	// Tri-state — see BCPCopyConfig's peer in bcp_config.cpp.
	config.bcp_tablock_choice = MSSQLParseTablockChoice(MSSQLSettingString(context, "mssql_copy_tablock"));

	return config;
}

}  // namespace mssql

//===----------------------------------------------------------------------===//
// VARCHAR Encoding Configuration Loading (Spec 026)
//===----------------------------------------------------------------------===//

bool LoadConvertVarcharMax(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_convert_varchar_max");
}

//===----------------------------------------------------------------------===//
// CTAS BCP Configuration Loading (Spec 027)
//===----------------------------------------------------------------------===//

bool LoadCTASUseBCP(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_ctas_use_bcp");
}

bool LoadExecInvalidateCache(ClientContext &context) {
	return MSSQLSettingBool(context, "mssql_exec_invalidate_cache");
}

void MSSQLRequireExternalAccess(ClientContext &context, const string &what, const string &reaches) {
	if (Settings::Get<EnableExternalAccessSetting>(context)) {
		return;
	}
	throw PermissionException(
		"MSSQL: %s is refused: it %s, and external access is disabled "
		"(enable_external_access = false). An MSSQL database attached before external access "
		"was disabled stays usable.",
		what, reaches);
}

}  // namespace duckdb
