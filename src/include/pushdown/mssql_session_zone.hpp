//===----------------------------------------------------------------------===//
// A datetimeoffset's local time, as DuckDB has it.
//
// DuckDB reads a datetimeoffset as a TIMESTAMP WITH TIME ZONE: an instant. Its local time -- its date parts, its
// casts to DATE / TIMESTAMP -- is the session TimeZone's, through ICU, never the offset the server stored. So what is
// pushed over it is computed by DuckDB's own ICU in the query's context: a year's start is the instant ICU casts
// local midnight on 1 January to.
//
// ICU is required where such a column is used: binding a table with one loads it (RequireIcuForTimestampTz), as
// DuckDB loads it for a TIMESTAMP WITH TIME ZONE function -- so every expression DuckDB binds over the column is bound
// with ICU's functions and casts (a cast bound before ICU is loaded is UTC); a statement sent whole binds no table,
// and writing a range over the column loads it (SessionZoneYears). Without ICU the table is refused by name (the
// fallback that would read the column as TIMESTAMP is #809).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types/value.hpp"

#include <string>

namespace duckdb {

class ClientContext;

namespace mssql {

struct YearColumn;

//! Loads ICU for a table with a TIMESTAMP WITH TIME ZONE column (DuckDB's own autoload, as for an ICU function);
//! throws naming icu and the table where it cannot be loaded.
void RequireIcuForTimestampTz(ClientContext &context, const std::string &table_name);

//! A datetimeoffset's years in the session TimeZone: `column`'s first / last year (1, and 9999 or 10000 east of UTC)
//! and its resolver of a year's start. Loads ICU where it is not (a statement sent whole binds no table). False -- the
//! year stays DuckDB's -- where ICU cannot be loaded, under disable_timestamptz_casts (the bounds are ICU's casts),
//! under a Calendar other than gregorian (whose years are not these).
bool SessionZoneYears(ClientContext &context, YearColumn &column);

}  // namespace mssql
}  // namespace duckdb
