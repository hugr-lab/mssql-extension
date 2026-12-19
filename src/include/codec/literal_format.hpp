//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension — spec 045
//
// codec/literal_format.hpp
//
// Shared T-SQL literal formatter consumed by:
//   - src/table_scan/filter_encoder.cpp:ValueToSQLLiteral
//       -> codec::FormatSqlLiteral(value, type, LiteralContext::Filter)
//   - src/dml/insert/mssql_value_serializer.cpp:Serialize
//       -> codec::FormatSqlLiteral(value, type, LiteralContext::InsertValues)
//
// Body: switch (FamilyFromLogicalType(type)) with one arm per family,
// each calling codec::<family>::FormatSqlLiteral(v, type, ctx). The
// shared module owns NO per-type logic; it is a pure dispatcher.
//
// Phase-2 state (this commit): the 9 family arms are stubs that throw
// NotImplementedException; nothing calls FormatSqlLiteral yet. Each
// arm is replaced with a direct call into the family's
// FormatSqlLiteral as that family migrates (Phase 3 onwards).
//===----------------------------------------------------------------------===//

#pragma once

#include "codec/literal_context.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"

#include <cstddef>
#include <string>

namespace duckdb {
namespace mssql {
namespace codec {

// Format a DuckDB Value as a T-SQL literal in the given context.
// NULL is handled at this top level and renders as "NULL" for both
// contexts. Per-family modules see only non-null Values.
std::string FormatSqlLiteral(const Value &v, const LogicalType &type, LiteralContext ctx);

// Estimate the formatted-literal size in bytes (upper bound). Used by
// callers that pre-size their output buffers. Dispatches to per-family
// codec::<family>::EstimateLiteralSize.
size_t EstimateLiteralSize(const LogicalType &type);

// Rethrow a value's refusal with the column it was headed for -- "(column
// name)", or "(parameter @name)" for a name starting with '@' -- the form
// every write path's error takes (issue #460); an empty name adds nothing.
[[noreturn]] void ThrowNamingColumn(const InvalidInputException &ex, const std::string &name);

// Whether SQL Server can hold the value at all: not a DATE / TIMESTAMP* it has
// no day for, nor a TIME of 24:00:00 or past (issue #447,
// datetime::ServerHoldsTemporal); not a FLOAT / DOUBLE NaN or infinity (its
// float has neither, and FormatSqlLiteral refuses one). A pushed comparison
// with such a constant stays with DuckDB, and a join's filter with one is
// dropped (review of #766: the join's key failed the query). True for NULL and
// for any other type.
bool ServerHoldsValue(const Value &value);

}  // namespace codec
}  // namespace mssql
}  // namespace duckdb
