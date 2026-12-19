// test/cpp/test_query_hints.cpp
//
// Unit tests for query/mssql_query_hints.hpp: where `OPTION (MAXDOP n)` goes in a statement, and which servers take
// it by SERVERPROPERTY('EngineEdition') -- the hint is documented for SQL Server, Azure SQL Database, Managed Instance
// and a SQL database in Fabric only; a wrong answer sends a hint Fabric's Warehouse / Synapse do not take, or drops one
// a SQL Server was asked for.
//
// Header-only, no server. Also connection/mssql_server_edition.hpp, the editions and versions it decides by.

#include <iostream>
#include <string>

#include "query/mssql_query_hints.hpp"

using namespace duckdb::mssql;

static int g_failures = 0;

#define CHECK(cond, what)                                                                              \
	do {                                                                                               \
		if (!(cond)) {                                                                                 \
			std::cerr << "  FAIL: " << what << " (" << #cond << ") at line " << __LINE__ << std::endl; \
			g_failures++;                                                                              \
		}                                                                                              \
	} while (0)

int main() {
	// The hint's place.
	CHECK(WithMaxdop("SELECT 1", 0) == "SELECT 1", "0 sends no hint");
	CHECK(WithMaxdop("SELECT 1", 4) == "SELECT 1 OPTION (MAXDOP 4)", "a hint at the end");
	CHECK(WithMaxdop("MERGE t USING s ON 1 = 1 WHEN MATCHED THEN DELETE;", 2) ==
			  "MERGE t USING s ON 1 = 1 WHEN MATCHED THEN DELETE OPTION (MAXDOP 2);",
		  "a MERGE's hint before its ;");

	// connection/mssql_server_edition.hpp: the numbers SERVERPROPERTY documents.
	CHECK(EngineEditionOf(-1) == EngineEdition::UNKNOWN, "an unread EngineEdition");
	CHECK(EngineEditionOf(5) == EngineEdition::SQL_DATABASE && EngineEditionOf(6) == EngineEdition::SYNAPSE &&
			  EngineEditionOf(8) == EngineEdition::MANAGED_INSTANCE &&
			  EngineEditionOf(11) == EngineEdition::SYNAPSE_SERVERLESS_OR_FABRIC &&
			  EngineEditionOf(12) == EngineEdition::FABRIC_SQL_DATABASE,
		  "the Azure editions' numbers");
	for (int edition : {1, 2, 3, 4}) {
		CHECK(IsSqlServerEdition(EngineEditionOf(edition)), "EngineEdition " << edition << " is SQL Server");
	}
	for (int edition : {-1, 0, 5, 6, 8, 9, 11, 12}) {
		CHECK(!IsSqlServerEdition(EngineEditionOf(edition)), "EngineEdition " << edition << " is not SQL Server");
	}
	CHECK(SQL_SERVER_2019 == 15 && SQL_SERVER_2022 == 16 && SQL_SERVER_2025 == 17, "SQL Server's major versions");

	// SQL Server's editions, Azure SQL Database, Managed Instance, a SQL database in Fabric: the Query hints page
	// applies to them, with no subset of hints documented.
	for (int edition : {1, 2, 3, 4, 5, 8, 12}) {
		CHECK(MaxdopSupportOf(EngineEditionOf(edition)) == MaxdopSupport::TAKEN,
			  "EngineEdition " << edition << " takes MAXDOP");
	}
	// Synapse (6), Fabric's Warehouse / Synapse serverless (11): a subset of hints without it. SQL Edge (9), and
	// editions not in SERVERPROPERTY's list (7, 10, a later one): not documented.
	for (int edition : {0, 6, 7, 9, 10, 11, 13}) {
		CHECK(MaxdopSupportOf(EngineEditionOf(edition)) == MaxdopSupport::NOT_TAKEN,
			  "EngineEdition " << edition << " takes no MAXDOP");
	}
	CHECK(MaxdopSupportOf(EngineEdition::UNKNOWN) == MaxdopSupport::NOT_TAKEN, "an unread EngineEdition takes none");

	CHECK(EngineEditionName(EngineEdition::SYNAPSE_SERVERLESS_OR_FABRIC) ==
			  "Azure Synapse serverless SQL pool or Microsoft Fabric (EngineEdition 11)",
		  "the name of 11");
	CHECK(EngineEditionName(EngineEditionOf(10)) == "a server (EngineEdition 10)", "an edition not in the list");
	CHECK(EngineEditionName(EngineEdition::UNKNOWN) == "a server whose EngineEdition is unknown", "unread");

	if (g_failures) {
		std::cerr << g_failures << " failure(s)" << std::endl;
		return 1;
	}
	std::cout << "test_query_hints: all passed" << std::endl;
	return 0;
}
