#pragma once

#include <algorithm>
#include <cstddef>
#include "duckdb/common/types.hpp"

namespace duckdb {
namespace mssql {
namespace codec {
namespace spatial {
class SpatialValidator;
}
}  // namespace codec
}  // namespace mssql

//===----------------------------------------------------------------------===//
// Default Values for INSERT Settings
//===----------------------------------------------------------------------===//

// Default batch size (rows per INSERT statement)
// SQL Server limits VALUES clause to 1000 rows per INSERT statement
constexpr idx_t MSSQL_DEFAULT_INSERT_BATCH_SIZE = 1000;

// Default maximum rows per INSERT statement (hard cap)
// SQL Server limit: max 1000 row value expressions per INSERT
constexpr idx_t MSSQL_DEFAULT_INSERT_MAX_ROWS_PER_STATEMENT = 1000;

// Default maximum SQL statement size in bytes (8MB)
constexpr idx_t MSSQL_DEFAULT_INSERT_MAX_SQL_BYTES = 8388608;

// Default: use OUTPUT INSERTED for RETURNING clause
constexpr bool MSSQL_DEFAULT_INSERT_USE_RETURNING_OUTPUT = true;

// Minimum allowed max_sql_bytes (1KB)
constexpr idx_t MSSQL_MIN_INSERT_SQL_BYTES = 1024;

//! SQL Server auto-parameterises a multi-row VALUES INSERT -- one cached plan
//! per (table, column list, row count), compiled once -- only up to this many
//! constants in the statement (spec 062 § 0.5: 300 rows × 3 columns is one
//! Prepared plan at 4 ms a statement; 340 rows is an Adhoc plan per statement
//! at 23 ms, and 1000 rows at 74 ms). Rows per statement are capped so no
//! statement crosses it.
constexpr idx_t MSSQL_AUTO_PARAM_MAX_CONSTANTS = 1000;

//! Spec 062 W1: an INSERT without RETURNING and without an explicit identity
//! column loads through INSERT BULK once it has more rows than this.
constexpr bool MSSQL_DEFAULT_INSERT_USE_BCP = true;
//! Rows an INSERT may have and still go as statements. Below it BCP's fixed
//! cost -- INSERT BULK, the stream, DONE: two round trips more than one
//! statement -- is not worth paying; provisional, set by the spec's W8
//! crossover measurement.
constexpr idx_t MSSQL_DEFAULT_INSERT_BCP_THRESHOLD = 1000;

//===----------------------------------------------------------------------===//
// MSSQLInsertConfig - Configuration for INSERT operations
//
// Loaded from DuckDB settings at runtime via GetInsertConfig().
// Controls batching behavior, size limits, and RETURNING mode.
//===----------------------------------------------------------------------===//

struct MSSQLInsertConfig {
	// Maximum rows per INSERT statement (user-specified batch size)
	idx_t batch_size = MSSQL_DEFAULT_INSERT_BATCH_SIZE;

	// Hard cap on rows per INSERT statement
	idx_t max_rows_per_statement = MSSQL_DEFAULT_INSERT_MAX_ROWS_PER_STATEMENT;

	// Maximum SQL statement size in bytes
	idx_t max_sql_bytes = MSSQL_DEFAULT_INSERT_MAX_SQL_BYTES;

	//! Spec 062 W1: the bulk path and its row threshold.
	bool use_bcp = MSSQL_DEFAULT_INSERT_USE_BCP;
	idx_t bcp_threshold = MSSQL_DEFAULT_INSERT_BCP_THRESHOLD;

	//! Issue #451: an autocommit INSERT joins the DuckDB statement's own
	//! transaction (ConnectionProvider::JoinStatementTransaction) -- one pinned
	//! connection, committed or rolled back with DuckDB -- when
	//! mssql_insert_use_bcp is false. With it true
	//! (the default) an INSERT commits on its own at Finalize, so the bulk path
	//! keeps its parallel writers. Decided at planning, with use_bcp, so the
	//! optimizer's materialisation and the sink agree.
	bool join_statement_transaction = false;

	//===----------------------------------------------------------------------===//
	// Derived Values
	//===----------------------------------------------------------------------===//

	// Get effective rows per statement (minimum of batch_size and max_rows_per_statement)
	idx_t EffectiveRowsPerStatement() const {
		return std::min(batch_size, max_rows_per_statement);
	}

	//! Rows per statement for a table with `inserted_columns` columns in the
	//! list: the configured cap, then the auto-parameterisation cap (spec 062
	//! W1b) -- 333 rows for 3 columns, 33 for 30, never below 1.
	idx_t RowsPerStatement(idx_t inserted_columns) const {
		const idx_t by_constants = MSSQL_AUTO_PARAM_MAX_CONSTANTS / std::max<idx_t>(inserted_columns, 1);
		return std::max<idx_t>(std::min(EffectiveRowsPerStatement(), by_constants), 1);
	}

	//===----------------------------------------------------------------------===//
	// Validation
	//===----------------------------------------------------------------------===//

	// Validate configuration values
	// @throws InvalidInputException if values are out of range
	void Validate() const;
};

//===----------------------------------------------------------------------===//
// MSSQLInsertColumn - Column metadata for INSERT operations
//
// Contains information needed to serialize values and generate SQL.
// Extended from MSSQLColumnInfo with INSERT-specific flags.
//===----------------------------------------------------------------------===//

struct MSSQLInsertColumn {
	// Column name (for SQL generation)
	string name;

	// DuckDB logical type (for value serialization)
	LogicalType duckdb_type;

	// SQL Server type name (for reference/debugging)
	string mssql_type;

	// Max length in bytes, -1 for the MAX forms. Carried from MSSQLColumnInfo
	// because the OUTPUT list is built by MSSQLColumnInfo::BuildReadExpression,
	// which needs it to size the NVARCHAR cast of a text column the client does
	// not transcode.
	int16_t max_length;

	// Column flags
	bool is_identity;  // IDENTITY column (auto-generated)
	bool is_nullable;  // Allows NULL values
	bool has_default;  // Has DEFAULT constraint

	// Collation name (for text types, may be empty)
	string collation;

	// Precision/scale for DECIMAL types
	uint8_t precision;
	uint8_t scale;

	// Spec 093 T6: a geometry / geography column's SRID for every value (from the source's CRS; geography 4326),
	// and whether its values are the server's stored bytes (geometry_as 'native'), sent as they are.
	uint32_t srid = 0;
	bool spatial_native = false;
	//! spatial_validate (DQ-51): ST_IsValid ANDed into the value's V; null when off.
	shared_ptr<mssql::codec::spatial::SpatialValidator> validator;

	// Default constructor
	MSSQLInsertColumn()
		: max_length(0), is_identity(false), is_nullable(true), has_default(false), precision(0), scale(0) {}

	// Full constructor
	// max_length has NO default on purpose: 0 is not a safe length. For a
	// char/varchar column the client does not transcode BuildReadExpression asks
	// NVarcharLength for the OUTPUT cast, and 0 renders `CAST([c] AS
	// NVARCHAR(0))`, which SQL Server rejects with what reads like a syntax or
	// collation error. sys.columns spells MAX as -1; a caller that has no
	// length for a non-string column can pass 0, deliberately.
	MSSQLInsertColumn(const string &name, LogicalType duckdb_type, const string &mssql_type, bool is_identity,
					  bool is_nullable, bool has_default, const string &collation, uint8_t precision, uint8_t scale,
					  int16_t max_length)
		: name(name),
		  duckdb_type(std::move(duckdb_type)),
		  mssql_type(mssql_type),
		  max_length(max_length),
		  is_identity(is_identity),
		  is_nullable(is_nullable),
		  has_default(has_default),
		  collation(collation),
		  precision(precision),
		  scale(scale) {}
};

}  // namespace duckdb
