// test/cpp/test_dml_capabilities.cpp
//
// Unit tests for DmlCapabilities::Resolve (spec 080 D0): which DML forms each
// platform takes, and when rung 3 may use IS NOT DISTINCT FROM.
//
// Header-only, no server, no linking. A wrong answer here is silent on the
// server side -- a form a platform lacks fails the statement, a missing
// operator fails it on an old server -- so the table is pinned case by case.
//
// Run:
//   make test-dml-capabilities

#include <iostream>

#include "dml/mssql_dml_capabilities.hpp"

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
	// SQL Server 2022: every form, the operator.
	auto s22 = DmlCapabilities::Resolve(DmlPlatform::SqlServer, 3, 16);
	CHECK(s22.output_into_table && s22.update_from_join && s22.merge && s22.stage_bulk && s22.keyless_dml,
		  "SQL Server takes every form");
	CHECK(s22.null_safe_operator, "SQL Server 2022 has IS NOT DISTINCT FROM");
	CHECK(!s22.IsSynapse(), "SQL Server is not Synapse");

	// SQL Server 2019: no operator.
	auto s19 = DmlCapabilities::Resolve(DmlPlatform::SqlServer, 3, 15);
	CHECK(!s19.null_safe_operator, "SQL Server 2019 takes the INTERSECT form");
	CHECK(s19.update_from_join && s19.stage_bulk, "SQL Server 2019 still takes the join and the stage");

	// Azure SQL Database (5) / Managed Instance (8) report version 12.
	CHECK(DmlCapabilities::Resolve(DmlPlatform::SqlServer, 5, 12).null_safe_operator, "Azure SQL DB has the operator");
	CHECK(DmlCapabilities::Resolve(DmlPlatform::SqlServer, 8, 12).null_safe_operator, "Managed Instance has it");

	// Unread properties: the INTERSECT form, correct everywhere.
	auto unknown = DmlCapabilities::Resolve(DmlPlatform::SqlServer, -1, -1);
	CHECK(!unknown.null_safe_operator, "unread properties take the INTERSECT form");
	CHECK(unknown.update_from_join && unknown.keyless_dml, "unread properties keep the SQL Server forms");

	// Fabric: MERGE only, until fabric-probe/ settles the rest. EngineEdition 11
	// is what Synapse serverless reports too; it must not change the answer.
	auto fabric = DmlCapabilities::Resolve(DmlPlatform::Fabric, 11, 12);
	CHECK(fabric.merge, "Fabric has MERGE (GA)");
	CHECK(!fabric.update_from_join, "Fabric documents no UPDATE/DELETE FROM … JOIN");
	CHECK(!fabric.output_into_table && !fabric.null_safe_operator, "Fabric: no OUTPUT ... INTO, no operator");
	CHECK(fabric.stage_bulk, "Fabric has the BCP API (preview)");
	CHECK(fabric.keyless_dml, "Fabric keys a keyless table through the subquery form");
	CHECK(!fabric.IsSynapse(), "Fabric is not Synapse");
	CHECK(!DmlCapabilities::Resolve(DmlPlatform::Fabric, 5, 16).null_safe_operator,
		  "Fabric never takes the operator from the edition or the version");

	// Synapse: nothing.
	auto syn = DmlCapabilities::Resolve(DmlPlatform::Synapse, 6, 10);
	CHECK(syn.IsSynapse(), "Synapse is Synapse");
	CHECK(!syn.output_into_table && !syn.update_from_join && !syn.merge && !syn.stage_bulk && !syn.null_safe_operator &&
			  !syn.keyless_dml,
		  "Synapse takes none of the new forms");

	// A dedicated pool under a non-Synapse host name (a former SQL DW at
	// *.database.windows.net, a private-link alias): EngineEdition 6 decides.
	auto dw = DmlCapabilities::Resolve(DmlPlatform::SqlServer, 6, 10);
	CHECK(dw.IsSynapse(), "EngineEdition 6 is Synapse dedicated whatever the host");
	CHECK(!dw.keyless_dml && !dw.stage_bulk, "…and takes none of the new forms");
	CHECK(!DmlCapabilities::Resolve(DmlPlatform::Fabric, 6, 12).IsSynapse(), "the host test's Fabric stands");

	// EngineEdition 11 -- Fabric's Warehouse or Synapse serverless -- under a host the host test does not place:
	// Fabric's forms, a serverless pool refusing DML on its own (owner, review of #818); the host test's Synapse
	// stands over it.
	auto alias11 = DmlCapabilities::Resolve(DmlPlatform::SqlServer, 11, 12);
	CHECK(alias11.platform == DmlPlatform::Fabric, "EngineEdition 11 under an alias takes Fabric's forms");
	CHECK(alias11.merge && alias11.stage_bulk && alias11.keyless_dml, "…MERGE, the stage, keyless DML");
	CHECK(!alias11.update_from_join && !alias11.output_into_table, "…and no FROM ... JOIN, no OUTPUT ... INTO");
	CHECK(DmlCapabilities::Resolve(DmlPlatform::Synapse, 11, 12).IsSynapse(), "the host test's Synapse with 11 stands");
	auto fabric_db = DmlCapabilities::Resolve(DmlPlatform::SqlServer, 12, 12);
	CHECK(fabric_db.platform == DmlPlatform::SqlServer && fabric_db.update_from_join && fabric_db.output_into_table,
		  "a SQL database in Fabric (12) keeps SQL Server's forms");

	// Spec 094 P0: the _UTF8 collations a join's string range is sent through.
	CHECK(s19.utf8_collations && s22.utf8_collations, "SQL Server 2019 and later have the _UTF8 collations");
	CHECK(!DmlCapabilities::Resolve(DmlPlatform::SqlServer, 3, 14).utf8_collations, "SQL Server 2017 has none");
	CHECK(DmlCapabilities::Resolve(DmlPlatform::SqlServer, 5, 12).utf8_collations &&
			  DmlCapabilities::Resolve(DmlPlatform::SqlServer, 8, 12).utf8_collations,
		  "Azure SQL DB and Managed Instance have them");
	CHECK(fabric.utf8_collations, "Fabric has them (its default collation is one)");
	CHECK(!unknown.utf8_collations, "unread properties send no string range");
	CHECK(!syn.utf8_collations && !dw.utf8_collations, "Synapse sends no string range");

	// Graph tables' internal columns (review of #848): left out where sys.columns has graph_type, never asked of a
	// server that has none (the column does not exist before 2017: 207) or whose version is not known.
	CHECK(DmlCapabilities::Resolve(DmlPlatform::SqlServer, 3, 14).graph_tables && s22.graph_tables,
		  "SQL Server 2017 and later have graph tables");
	CHECK(!DmlCapabilities::Resolve(DmlPlatform::SqlServer, 3, 13).graph_tables, "SQL Server 2016 has none");
	CHECK(DmlCapabilities::Resolve(DmlPlatform::SqlServer, 5, 12).graph_tables &&
			  DmlCapabilities::Resolve(DmlPlatform::SqlServer, 8, 12).graph_tables,
		  "Azure SQL DB and Managed Instance have them");
	CHECK(fabric_db.graph_tables, "a SQL database in Fabric has them");
	CHECK(!fabric.graph_tables && !alias11.graph_tables, "Fabric's Warehouse has none");
	CHECK(!syn.graph_tables && !dw.graph_tables, "Synapse has none");
	CHECK(!unknown.graph_tables, "unread properties ask for no graph_type");

	if (g_failures) {
		std::cerr << g_failures << " failure(s)" << std::endl;
		return 1;
	}
	std::cout << "DmlCapabilities: all cases passed" << std::endl;
	return 0;
}
