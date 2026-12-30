#pragma once

#include <array>
#include <string>
#include <vector>
#include "catalog/mssql_index_kind.hpp"
#include "catalog/mssql_table_options.hpp"
#include "duckdb/common/types.hpp"
#include "tds/tds_types.hpp"

namespace duckdb {
namespace mssql {
namespace codec {
namespace spatial {
class SpatialValidator;
}
}  // namespace codec
}  // namespace mssql

class ClientContext;

namespace tds {
class TdsConnection;
}  // namespace tds

namespace mssql {

struct BCPCopyConfig;

//===----------------------------------------------------------------------===//
// BCPCopyTarget - Resolved destination for a COPY operation
//
// Contains all information about the target table including:
// - Catalog/schema/table identifiers
// - Temp table flags
// - Fully qualified name for DDL generation
//===----------------------------------------------------------------------===//

struct BCPCopyTarget {
	// Name of attached MSSQL catalog
	string catalog_name;

	// SQL Server schema (e.g., "dbo")
	string schema_name;

	// Target table name
	string table_name;

	// True if starts with `#` (session-scoped temp table)
	bool is_temp_table = false;

	// True if starts with `##` (global temp table)
	bool is_global_temp = false;

	// Default constructor
	BCPCopyTarget() = default;

	// Constructor with components
	BCPCopyTarget(string catalog, string schema, string table)
		: catalog_name(std::move(catalog)), schema_name(std::move(schema)), table_name(std::move(table)) {
		DetectTempTable();
	}

	//===----------------------------------------------------------------------===//
	// Accessors
	//===----------------------------------------------------------------------===//

	// Get fully qualified table name for SQL generation
	// Returns: [schema].[table] (catalog is handled by connection context)
	string GetFullyQualifiedName() const;

	// Get bracketed schema name
	string GetBracketedSchema() const;

	// Get bracketed table name
	string GetBracketedTable() const;

	// Check if this is any type of temp table
	bool IsTempTable() const {
		return is_temp_table || is_global_temp;
	}

	// Detect temp table from table name prefix
	// Call this after setting table_name if not using the constructor
	void DetectTempTable();
};

//===----------------------------------------------------------------------===//
// BCPColumnMetadata - Column definition for BulkLoadBCP COLMETADATA token
//
// Contains all information needed to encode column metadata and row data
// in TDS BulkLoadBCP wire format.
//===----------------------------------------------------------------------===//

struct BCPColumnMetadata {
	// Column name (will be UTF-16LE encoded in wire format)
	string name;

	// The column a refused value is reported under when it is not `name`: a
	// #stage's k0 / n0 stand for the target table's columns (issue #460).
	string reported_name;
	const string &ReportedName() const {
		return reported_name.empty() ? name : reported_name;
	}

	// Source DuckDB type
	LogicalType duckdb_type;

	// TDS type identifier (e.g., 0x26 for INTNTYPE)
	uint8_t tds_type_token = 0;

	// Maximum data length in bytes
	uint16_t max_length = 0;

	// Precision for DECIMAL/NUMERIC types (1-38)
	uint8_t precision = 0;

	// Scale for DECIMAL/NUMERIC/TIME types
	uint8_t scale = 0;

	// Whether column accepts NULL values
	bool nullable = true;

	// Collation bytes for character types (5 bytes)
	std::array<uint8_t, 5> collation = {0x09, 0x04, 0xD0, 0x00, 0x34};	// Latin1_General_CI_AS default

	// Collation NAME for the INSERT BULK column list, or empty. Not redundant
	// with the bytes above: the server reads the incoming bytes according to the
	// collation in the STATEMENT TEXT, not the one in COLMETADATA. Without it a
	// varchar column takes the database default, and UTF-8 bytes arrive decoded
	// as that code page — verified by watching 'Привет' land as 'ÐŸÑ€Ð¸Ð²ÐµÑ‚'.
	string collation_name;

	// The matched source column's type is incompatible with this target column,
	// and bind admitted the pair for the all-NULL case only — see
	// BCPCopyConfig::null_only_columns. The encoder verifies the mask per chunk
	// and routes the column through the missing-column NullOnly path; a value in
	// it is the type-mismatch error.
	//
	// This is NOT the test for "the source is a constant NULL": it is set for any
	// typed source whose pair bind could not check. The constant-NULL test is the
	// source type being SQLNULL, and BCPCopyInitGlobal says why the difference
	// matters.
	bool null_only_source = false;

	// The target column's SQL Server type name, as sys.columns reports it. Kept
	// for error messages, which have to name the type the user can see rather
	// than the DuckDB type we mapped it to.
	string server_type_name;

	// The bulk wire cannot carry this column's type. True for the CLR UDTs
	// (geometry, geography, hierarchyid) and sql_variant: their wire form is
	// the server's own, not anything FromServerColumn can declare, and the
	// VARCHAR fallback it would otherwise pick declares them as nvarchar and
	// sends the bytes as text.
	//
	// Before issue #353 these columns never reached here at all — the metadata
	// query's INNER JOIN to sys.types dropped every CLR UDT, so a source column
	// feeding one was silently ignored and the value lost. They are visible now,
	// which is what makes the refusal possible: a column of this kind that NO
	// source feeds is left out of the INSERT BULK list exactly as before, and
	// one that a source DOES feed stops the load with a message instead of
	// discarding the data.
	bool bulk_unsupported = false;

	//! A vector(n) target (spec 093 T3, D4): its dimensions and element type (0 float32, 1 float16). Sent
	//! as varbinary(8 + n x element size) -- the value's header and elements, measured V6 to be taken
	//! on every session -- under a declared vector(n) / vector(n, float16) in INSERT BULK.
	uint16_t vector_dims = 0;
	uint8_t vector_element_type = 0;
	bool IsVector() const {
		return vector_dims > 0;
	}

	//! A geometry / geography target (spec 093 T6, DQ-51): the value's MS-SSCLRT bytes, built on the client by the
	//! write kernel (codec::spatial::PlanColumn / ScatterBlock), sent as varbinary(max) under a declared geometry /
	//! geography in INSERT BULK. `srid` is every value's (D6 § Write: from the source's CRS; geography 4326);
	//! `spatial_native`: the source is a BLOB of stored bytes (geometry_as 'native'), sent as they are.
	enum class SpatialKind : uint8_t { None, Geometry, Geography };
	SpatialKind spatial = SpatialKind::None;
	uint32_t srid = 0;
	bool spatial_native = false;
	//! spatial_validate (DQ-51): the spatial extension's ST_IsValid, ANDed into each value's V; null when off.
	shared_ptr<codec::spatial::SpatialValidator> validator;
	bool IsSpatial() const {
		return spatial != SpatialKind::None;
	}

	// Default constructor
	BCPColumnMetadata() = default;

	// Constructor with basic fields
	BCPColumnMetadata(string col_name, LogicalType type, bool is_nullable = true)
		: name(std::move(col_name)), duckdb_type(std::move(type)), nullable(is_nullable) {}

	//! The metadata of an EXISTING column, from the seven fields sys.columns
	//! gives for it (spec 062 W3): the exact TDS type token and length the
	//! server expects in COLMETADATA, the spec 060 UTF-8 retarget, and the
	//! DuckDB type the encoder is told to produce. One function for the two
	//! sources of those fields -- the resolver's own query for COPY, the catalog
	//! cache for INSERT (no round trip) -- and for the `#temp` a spec 066 fill
	//! declares to match its target. `max_length` is sys.columns.max_length:
	//! bytes, -1 for MAX.
	static BCPColumnMetadata FromServerColumn(const string &name, const string &type_name, int16_t max_length,
											  uint8_t precision, uint8_t scale, bool nullable,
											  const string &collation_name);

	//===----------------------------------------------------------------------===//
	// Wire Format Helpers
	//===----------------------------------------------------------------------===//

	// Get COLMETADATA flags (USHORT)
	// Bit 0: fNullable (0x0001)
	// Bits 2-3: usUpdateable (0x0008 for updatable)
	uint16_t GetFlags() const {
		uint16_t flags = 0x0008;  // usUpdateable = read/write
		if (nullable) {
			flags |= 0x0001;  // fNullable
		}
		return flags;
	}

	// Check if this is a variable-length type using USHORTLEN
	bool IsVariableLengthUSHORT() const;

	// Check if this is a PLP (Partially Length-prefixed) type (MAX types)
	// Returns true if max_length == 0xFFFF, indicating nvarchar(max) or varbinary(max)
	bool IsPLPType() const {
		return max_length == 0xFFFF;
	}

	// Check if this is a fixed-length type
	bool IsFixedLength() const;

	// A sql_variant column (spec 093 T2): SSVARIANT, a u32 length (LONGLEN) and the envelope, 0 for NULL.
	bool IsSqlVariant() const {
		return tds_type_token == tds::TDS_TYPE_SQL_VARIANT;
	}

	// Get the wire size for the length prefix (0 for fixed, 1 for BYTELEN, 2 for USHORTLEN)
	uint8_t GetLengthPrefixSize() const;

	// Get SQL Server type declaration for INSERT BULK statement
	// Returns the exact type matching the target column (e.g., "nvarchar(50)", "int")
	string GetSQLServerTypeDeclaration() const;
};

//===----------------------------------------------------------------------===//
// The target's shape as the bulk-load writer rule needs it
//
// `kind` is the base structure (sys.indexes row index_id 0 or 1). That alone
// does not decide whether concurrent transactional loaders are safe: SQL
// Server's rule is "if the table has NO indexes and TABLOCK is specified, the
// table can be loaded concurrently by multiple clients". A heap carrying a
// nonclustered index (a PRIMARY KEY NONCLUSTERED, any CREATE INDEX) takes an
// exclusive table lock under TABLOCK instead of the mutually compatible BU
// locks a bare heap takes -- and every query that reports `kind` filters
// index_id <= 1, so the two are indistinguishable from it.
//===----------------------------------------------------------------------===//

struct TableLoadShape {
	//! The base structure: heap, clustered rowstore, clustered columnstore.
	MSSQLIndexKind kind = MSSQLIndexKind::HEAP;
	//! Any sys.indexes row with index_id > 1 on the target.
	bool has_nonclustered = false;
};

//===----------------------------------------------------------------------===//
// TargetResolver - Resolves and validates COPY target destinations
//
// Handles both URL-based (mssql://...) and catalog-based (catalog.schema.table)
// target specifications. Validates target existence, type (table vs view),
// and schema compatibility.
//===----------------------------------------------------------------------===//

struct TargetResolver {
	//===----------------------------------------------------------------------===//
	// Target Resolution
	//===----------------------------------------------------------------------===//

	// Resolve target from URL format: mssql://<alias>/<schema>/<table>
	// or mssql://<alias>/#temp_table
	// @param context DuckDB client context for catalog lookup
	// @param url The target URL
	// @return Resolved BCPCopyTarget
	// @throws InvalidInputException for malformed URLs or unknown catalogs
	static BCPCopyTarget ResolveURL(ClientContext &context, const string &url);

	// Resolve target from catalog syntax: catalog.schema.table
	// @param context DuckDB client context for catalog lookup
	// @param catalog Catalog name (attached database alias)
	// @param schema Schema name (e.g., "dbo") - may be empty for temp tables
	// @param table Table name
	// @param allow_empty_schema If true, empty schema allowed for temp tables (catalog..#temp)
	// @return Resolved BCPCopyTarget
	// @throws InvalidInputException for unknown catalogs or invalid empty schema usage
	static BCPCopyTarget ResolveCatalog(ClientContext &context, const string &catalog, const string &schema,
										const string &table, bool allow_empty_schema = false);

	//===----------------------------------------------------------------------===//
	// Target Validation
	//===----------------------------------------------------------------------===//

	// Validate target and optionally create/recreate table
	// - Checks if target is a table (not a view)
	// - Handles CREATE_TABLE and OVERWRITE options
	// - Validates schema compatibility if table exists
	// - Sets config.is_new_table if table was created or recreated (Issue #45)
	// @param context DuckDB client context
	// @param conn TDS connection for SQL execution
	// @param target The target to validate
	// @param config COPY configuration options (is_new_table may be modified)
	// @param source_types DuckDB types from the source query
	// @param source_names Column names from the source query
	// @param existing_columns receives the target's columns when it existed and was validated (empty when
	//        it was created or replaced): the one read the load's COLMETADATA is built from, so the table is
	//        read once and a column another session adds in between cannot move a name (review of #574)
	// @throws InvalidInputException for validation failures
	static void ValidateTarget(ClientContext &context, tds::TdsConnection &conn, BCPCopyTarget &target,
							   BCPCopyConfig &config, const vector<LogicalType> &source_types,
							   const vector<string> &source_names,
							   vector<BCPColumnMetadata> *existing_columns = nullptr);

	//===----------------------------------------------------------------------===//
	// Table Management
	//===----------------------------------------------------------------------===//

	// The CREATE TABLE statement for a source schema. Throws for a column it cannot
	// declare, so it is written before anything is dropped.
	// @param target The target table
	// @param source_types DuckDB types to map to SQL Server
	// @param source_names Column names
	// @param varchar_collation Collation for varchar columns with no collation of
	//        their own; empty emits no COLLATE clause. Resolved by ValidateTarget.
	static string CreateTableSql(const BCPCopyTarget &target, const vector<LogicalType> &source_types,
								 const vector<string> &source_names, const string &varchar_collation,
								 const MSSQLTableOptions &table_options, bool single_byte_text);

	// Create the table by a statement of CreateTableSql, then the index its options ask for
	static void CreateTable(tds::TdsConnection &conn, const BCPCopyTarget &target, const string &create_sql,
							const MSSQLTableOptions &table_options);

	// Drop a table if it exists
	// @param conn TDS connection for SQL execution
	// @param target The target table to drop
	static void DropTable(tds::TdsConnection &conn, const BCPCopyTarget &target);

	// Validate that existing table schema is compatible with source.
	// An incompatible matched pair is not a bind error: it is recorded in
	// config.null_only_columns and admitted for the all-NULL case — the encoder
	// raises the type-mismatch error the moment the column carries a value.
	// @param conn TDS connection for SQL execution
	// @param target The target table
	// @param config receives null_only_columns
	// @param source_types DuckDB types from the source query
	// @param source_names Column names from the source query
	// @return the target's columns as GetExistingTableColumnMetadata reads them (the one read)
	// @throws InvalidInputException when no source column matches the target
	static vector<BCPColumnMetadata> ValidateExistingTableSchema(tds::TdsConnection &conn, const BCPCopyTarget &target,
																 BCPCopyConfig &config,
																 const vector<LogicalType> &source_types,
																 const vector<string> &source_names);

	//! The target's physical shape as the server has it NOW -- heap, clustered
	//! rowstore, clustered columnstore -- from one sys.indexes lookup on `conn`
	//! (spec 062 W2). The INSERT sink reads it when its stream opens rather
	//! than trusting the catalog's cached index_kind: the writer rule turns a
	//! stale HEAP into parallel transactional writers on what is now a
	//! clustered index, which deadlocks client-side. Carries has_nonclustered
	//! alongside the base structure, because TABLOCK only makes concurrent
	//! loaders safe on a heap with no indexes at all. Throws on a query
	//! failure; a table without a row (a view) reports HEAP, as the catalog
	//! query does.
	static TableLoadShape QueryTableShape(tds::TdsConnection &conn, const BCPCopyTarget &target);

	// Get column metadata for an existing table
	// Used when copying to existing table - BCP COLMETADATA must match target schema
	// @param conn TDS connection for SQL execution
	// @param target The target table
	// @return Vector of BCPColumnMetadata matching the target table's schema
	static vector<BCPColumnMetadata> GetExistingTableColumnMetadata(tds::TdsConnection &conn,
																	const BCPCopyTarget &target);

	//===----------------------------------------------------------------------===//
	// Column Mapping
	//===----------------------------------------------------------------------===//

	// Build column mapping from source columns to target columns by name
	// Returns a mapping where mapping[target_idx] = source_idx, or -1 if source doesn't have this column
	// @param source_names Column names from the source query
	// @param target_columns Target table column metadata
	// @return Vector of size target_columns.size() with source indices (-1 for missing)
	static vector<int32_t> BuildColumnMapping(const vector<string> &source_names,
											  const vector<BCPColumnMetadata> &target_columns);

	//===----------------------------------------------------------------------===//
	// Column Metadata Generation
	//===----------------------------------------------------------------------===//

	// Generate BCPColumnMetadata from DuckDB source types
	// Maps DuckDB types to appropriate TDS type tokens and parameters
	// @param source_types DuckDB logical types
	// @param source_names Column names
	// @return Vector of BCPColumnMetadata for COLMETADATA token generation
	// @param varchar_collation collation for a column whose type states varchar
	//        but names none itself; empty leaves the column on the UTF-16 wire
	// @param varchar_collation collation for a column whose type states varchar
	//        but names none itself; empty leaves such a column on the UTF-16 wire
	// @param database_collation the database's default collation: a VARIANT column's string values
	//        are written under it (spec 093 T2); empty, or a name the build's table lacks, gives
	//        Latin1_General_100_BIN2_UTF8's bytes (codec::variant::StringCollationBytes)
	static vector<BCPColumnMetadata> GenerateColumnMetadata(const vector<LogicalType> &source_types,
															const vector<string> &source_names,
															const string &varchar_collation = "",
															bool single_byte_text = false,
															const string &database_collation = "");

	//===----------------------------------------------------------------------===//
	// Type Mapping
	//===----------------------------------------------------------------------===//

	// Get SQL Server type declaration for CREATE TABLE
	// @param duckdb_type DuckDB logical type
	// @param varchar_collation Collation for an MSSQL_VARCHAR(n) column that names
	//        none of its own; empty emits no COLLATE clause
	// @return SQL Server type string (e.g., "int", "nvarchar(max)")
	// @param single_byte_text emit varchar rather than nvarchar for an
	//        unannotated VARCHAR — mssql_ctas_text_type='VARCHAR', or a Fabric
	//        warehouse, which has no nvarchar type at all
	static string GetSQLServerTypeDeclaration(const LogicalType &duckdb_type, const string &varchar_collation = "",
											  bool single_byte_text = false);

	// Map DuckDB type to TDS type token
	// @param duckdb_type DuckDB logical type
	// @return TDS type token (e.g., 0x26 for INTNTYPE)
	static uint8_t GetTDSTypeToken(const LogicalType &duckdb_type);

	// Get max_length for TDS type
	// @param duckdb_type DuckDB logical type
	// @return max_length value for COLMETADATA
	static uint16_t GetTDSMaxLength(const LogicalType &duckdb_type);
};

}  // namespace mssql
}  // namespace duckdb
