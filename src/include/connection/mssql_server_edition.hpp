//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// connection/mssql_server_edition.hpp
//
// What the extension knows of the server by number, in one place: SERVERPROPERTY('EngineEdition') -- which platform
// it is -- and SERVERPROPERTY('ProductMajorVersion') of SQL Server's releases -- which features it has.
//
// The platform is told by EngineEdition, never by the version: Microsoft documents the version numbers of SQL
// Server, Azure SQL Database and Microsoft Fabric as internal build numbers that "aren't comparable with each other"
// (SERVERPROPERTY, ProductVersion), and MS-TDS says nothing of what LOGINACK's ProgName / ProgVersion carry. So a
// release below is a SQL Server's version (or that of a backup a SQL Server wrote); what an Azure platform has is
// decided by its edition.
//
// Self-contained (std only): the catalog, the DML capabilities, the query hints and the DuckDB-free backup reader
// include it.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace mssql {

//! SERVERPROPERTY('EngineEdition'), as Microsoft Learn's SERVERPROPERTY lists it. A value the list does not have (7,
//! 10, a later one) is kept as it is: compare with the named ones, never assume the list is complete.
enum class EngineEdition : int32_t {
	UNKNOWN = -1,  //!< not read (no connection at ATTACH, the property refused)
	PERSONAL = 1,  //!< Personal or Desktop Engine
	STANDARD = 2,
	ENTERPRISE = 3,	 //!< Enterprise, Enterprise Developer, Evaluation
	EXPRESS = 4,
	SQL_DATABASE = 5,	   //!< Azure SQL Database
	SYNAPSE = 6,		   //!< Azure Synapse Analytics (a dedicated pool; also PDW / APS)
	MANAGED_INSTANCE = 8,  //!< Azure SQL Managed Instance
	SQL_EDGE = 9,		   //!< Azure SQL Edge
	//! "Azure Synapse serverless SQL pool, or Microsoft Fabric" (Warehouse, SQL analytics endpoint): one value for
	//! both, so it does not decide which -- the host test does; under a host it does not place (an alias) it takes
	//! Fabric's DML forms, a serverless pool refusing DML on its own (DmlCapabilities::Resolve).
	SYNAPSE_SERVERLESS_OR_FABRIC = 11,
	FABRIC_SQL_DATABASE = 12,  //!< a SQL database in Microsoft Fabric
};

//! The edition a read integer names; a negative one (unread, NULL) is UNKNOWN.
inline EngineEdition EngineEditionOf(int32_t value) {
	return value < 0 ? EngineEdition::UNKNOWN : static_cast<EngineEdition>(value);
}

//! SQL Server itself, any of its editions: the only servers whose ProductMajorVersion is a SQL Server release.
inline bool IsSqlServerEdition(EngineEdition edition) {
	return edition == EngineEdition::PERSONAL || edition == EngineEdition::STANDARD ||
		   edition == EngineEdition::ENTERPRISE || edition == EngineEdition::EXPRESS;
}

//! The platform, for a message: "Azure SQL Edge (EngineEdition 9)".
inline std::string EngineEditionName(EngineEdition edition) {
	const char *name;
	switch (edition) {
	case EngineEdition::UNKNOWN:
		return "a server whose EngineEdition is unknown";
	case EngineEdition::PERSONAL:
	case EngineEdition::STANDARD:
	case EngineEdition::ENTERPRISE:
	case EngineEdition::EXPRESS:
		name = "SQL Server";
		break;
	case EngineEdition::SQL_DATABASE:
		name = "Azure SQL Database";
		break;
	case EngineEdition::SYNAPSE:
		name = "Azure Synapse Analytics";
		break;
	case EngineEdition::MANAGED_INSTANCE:
		name = "Azure SQL Managed Instance";
		break;
	case EngineEdition::SQL_EDGE:
		name = "Azure SQL Edge";
		break;
	case EngineEdition::SYNAPSE_SERVERLESS_OR_FABRIC:
		name = "Azure Synapse serverless SQL pool or Microsoft Fabric";
		break;
	case EngineEdition::FABRIC_SQL_DATABASE:
		name = "a SQL database in Microsoft Fabric";
		break;
	default:
		name = "a server";
		break;
	}
	return std::string(name) + " (EngineEdition " + std::to_string(static_cast<int32_t>(edition)) + ")";
}

//! SERVERPROPERTY('ProductMajorVersion') of SQL Server's releases (and the major version a backup's header carries).
//! Meaningful for a SQL Server edition only (IsSqlServerEdition): see the file's head.
enum SqlServerMajorVersion : int32_t {
	SQL_SERVER_2012 = 11,
	SQL_SERVER_2014 = 12,
	SQL_SERVER_2016 = 13,
	SQL_SERVER_2017 = 14,
	SQL_SERVER_2019 = 15,
	SQL_SERVER_2022 = 16,
	SQL_SERVER_2025 = 17,
};

}  // namespace mssql
}  // namespace duckdb
