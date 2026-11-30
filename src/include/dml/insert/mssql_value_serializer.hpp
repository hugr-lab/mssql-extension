#pragma once

#include <string>
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/types/vector.hpp"

namespace duckdb {
namespace mssql {
namespace codec {
namespace spatial {
class SpatialValidator;
}
}  // namespace codec
}  // namespace mssql

//===----------------------------------------------------------------------===//
// MSSQLValueSerializer - Thin wrapper around the codec literal layer
//
// Public entry points (Serialize / SerializeFromVector / EstimateSerializedSize)
// dispatch every per-type case through mssql::codec::FormatSqlLiteral so the
// INSERT / UPDATE / DELETE paths share a single canonical SQL-literal renderer
// with the filter pushdown path (spec 045 — type codec consolidation).
//
// What remains here:
//   - Identifier / string escaping helpers (still T-SQL specific).
//   - SerializeDecimal: hugeint+scale → fixed-point string, kept as a public
//     helper because codec::decimal::FormatSqlLiteral delegates here for the
//     core rendering (single source of truth).
//===----------------------------------------------------------------------===//

class MSSQLValueSerializer {
public:
	//===----------------------------------------------------------------------===//
	// Main Entry Points
	//===----------------------------------------------------------------------===//

	// Serialize a DuckDB Value to T-SQL literal string
	// @param value The value to serialize
	// @param target_type Target column's logical type (used for casting decisions)
	// @return T-SQL literal string (e.g., "N'hello'", "123", "NULL")
	// @throws InvalidInputException for unsupported values (NaN, Inf)
	// @param column the target column, named in a refusal (issue #460: a date
	//        past 9999-12-31 said which value but not where it was going)
	static string Serialize(const Value &value, const LogicalType &target_type, const string &column = string());

	// Serialize a value from a Vector at given index
	// More efficient than extracting Value first for bulk operations
	// @param vector The vector containing values
	// @param index Row index in the vector
	// @param target_type Target column's logical type
	// @return T-SQL literal string
	static string SerializeFromVector(Vector &vector, idx_t index, const LogicalType &target_type,
									  const string &column = string());

	// Estimate serialized size for batch sizing decisions
	// @param value The value to estimate
	// @param type The value's logical type
	// @return Estimated byte size of serialized literal
	static idx_t EstimateSerializedSize(const Value &value, const LogicalType &type);

	// Spec 093 T6 (DQ-51): the literal of a value for a geometry / geography column -- the MS-SSCLRT bytes the
	// write kernel builds from the GEOMETRY's WKB (or a BLOB of WKB; with `native`, a BLOB of the server's stored
	// bytes, as they are), as `CAST(0x<bytes> AS geometry | geography)`: the server takes its own form so (G7) and
	// stores the same bytes the bulk wire would. NULL for a NULL. Until #515 moves row DML to RPC parameters, where
	// a UDT-typed parameter takes the bytes with no cast. A value the kernel refuses throws, naming `column`.
	static string SpatialLiteral(const Value &value, const string &mssql_type, uint32_t srid, bool native,
								 const string &column,
								 const shared_ptr<mssql::codec::spatial::SpatialValidator> &validator = nullptr);

	//===----------------------------------------------------------------------===//
	// Identifier Escaping
	//===----------------------------------------------------------------------===//

	// Escape string value for T-SQL (without N'' wrapper)
	// @param value Raw string value
	// @return Escaped string with ' → ''
	static string EscapeString(const string &value);

	// Decimal serializer kept as a public helper: codec::decimal::FormatSqlLiteral
	// delegates here for the hugeint+scale → fixed-point rendering (single
	// canonical source). All other per-type Serialize<X> helpers were deleted in
	// spec 045 Phase 6 close-out — INSERT literal rendering goes exclusively
	// through codec::FormatSqlLiteral now.
	static string SerializeDecimal(const hugeint_t &value, uint8_t width, uint8_t scale);
};

}  // namespace duckdb
