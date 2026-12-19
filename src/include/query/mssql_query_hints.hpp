//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// query/mssql_query_hints.hpp
//
// The query hints the extension puts on the statements it writes: `OPTION (MAXDOP n)` from mssql_maxdop
// (MSSQLCatalog::Maxdop -- the session's SET, else the catalog's `maxdop` ATTACH option, else SET GLOBAL -- and only
// on a server that takes it, MaxdopSupportOf).
// Self-contained: the scan, the remote-pushdown writer's statements and the staged DML include it.
//===----------------------------------------------------------------------===//

#pragma once

#include "connection/mssql_server_edition.hpp"

#include <cstdint>
#include <string>

namespace duckdb {
namespace mssql {

//! The highest MAXDOP SQL Server takes.
constexpr int64_t MAX_MAXDOP = 32767;

//! Whether a server takes `OPTION (MAXDOP n)`, decided by its EngineEdition (connection/mssql_server_edition.hpp:
//! never by its version).
enum class MaxdopSupport : uint8_t {
	TAKEN,		//!< the hint is documented for this server
	NOT_TAKEN,	//!< it is not: no hint, a WARNING
	UNKNOWN		//!< EngineEdition was not read
};

//! Query hints, MAXDOP: "Applies to: SQL Server ... and Azure SQL Database"; the page applies to Managed Instance
//! as well. Azure Synapse and Fabric (SYNAPSE_SERVERLESS_OR_FABRIC: Warehouse, SQL analytics endpoint) take a subset
//! of hints that has no MAXDOP (OPTION clause; Query hints, Fabric). SQL Edge and a SQL database in Fabric are not
//! named for it, and an edition SERVERPROPERTY's list does not have is not either.
inline MaxdopSupport MaxdopSupportOf(EngineEdition edition) {
	if (edition == EngineEdition::UNKNOWN) {
		return MaxdopSupport::UNKNOWN;
	}
	if (IsSqlServerEdition(edition) || edition == EngineEdition::SQL_DATABASE ||
		edition == EngineEdition::MANAGED_INSTANCE) {
		return MaxdopSupport::TAKEN;
	}
	return MaxdopSupport::NOT_TAKEN;
}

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
