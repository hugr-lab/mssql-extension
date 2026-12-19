//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// query/mssql_query_hints.hpp
//
// The query hints the extension puts on the statements it writes: `OPTION (MAXDOP n)` from mssql_maxdop
// (MSSQLCatalog::Maxdop -- the session's SET, else the catalog's `maxdop` ATTACH option, else SET GLOBAL).
// Self-contained: the scan, the remote-pushdown writer's statements and the staged DML include it.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace mssql {

//! The highest MAXDOP SQL Server takes.
constexpr int64_t MAX_MAXDOP = 32767;

//! `statement` with `OPTION (MAXDOP n)` at its end -- before a trailing `;` (a MERGE's) -- or as it is for 0 (no
//! hint: the server's own choice). One statement, with no OPTION clause of its own: the extension's statements have
//! none.
inline std::string WithMaxdop(const std::string &statement, int64_t maxdop) {
	if (maxdop <= 0) {
		return statement;
	}
	const std::string hint = " OPTION (MAXDOP " + std::to_string(maxdop) + ")";
	if (!statement.empty() && statement.back() == ';') {
		return statement.substr(0, statement.size() - 1) + hint + ";";
	}
	return statement + hint;
}

}  // namespace mssql
}  // namespace duckdb
