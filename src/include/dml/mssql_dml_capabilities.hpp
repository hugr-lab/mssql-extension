#pragma once

// Spec 080 D0: which DML forms the server behind a catalog can take.
//
// Self-contained (std only), like catalog/mssql_rowid_key_choice.hpp, so the
// table below is unit-tested with no server and no linking
// (test/cpp/test_dml_capabilities.cpp, `make test-dml-capabilities`).
//
// The platform comes from the host test (IsFabricEndpoint / IsSynapseEndpoint),
// not from EngineEdition: Fabric Warehouse is commonly reported with
// EngineEdition 11, the value Synapse serverless reports too. Two editions do
// decide where the host test places nothing: 6, Synapse dedicated only -- a
// dedicated pool reached under `*.database.windows.net` (a former SQL DW) or a
// private-link alias, its keys NOT ENFORCED -- and 11 under an alias, Fabric's
// Warehouse or Synapse serverless, not told apart: Fabric's forms (a serverless
// pool refuses DML on its own; owner, review of #818). Otherwise EngineEdition
// and ProductMajorVersion decide whether the server has IS NOT DISTINCT FROM.

#include "connection/mssql_server_edition.hpp"

#include <cstdint>

namespace duckdb {
namespace mssql {

enum class DmlPlatform : uint8_t {
	SqlServer,	//!< SQL Server 2019+, Azure SQL Database, Managed Instance
	Fabric,		//!< Fabric Warehouse, or EngineEdition 11 under an alias
	Synapse		//!< Synapse dedicated or serverless (not told apart)
};

struct DmlCapabilities {
	DmlPlatform platform = DmlPlatform::SqlServer;
	//! `UPDATE / DELETE … OUTPUT … INTO <table>` (RETURNING, spec 080 PR 2b: INTO
	//! a session #out; works beside an enabled trigger, where a bare OUTPUT does
	//! not).
	bool output_into_table = false;
	//! `UPDATE … FROM … JOIN`, `DELETE … FROM … JOIN`. Fabric documents neither.
	bool update_from_join = false;
	//! T-SQL MERGE.
	bool merge = false;
	//! `INSERT BULK` into a session `#stage`.
	bool stage_bulk = false;
	//! `a IS NOT DISTINCT FROM b`; otherwise rung 3 compares through
	//! `EXISTS (SELECT t.c… INTERSECT SELECT s.c…)`, which is correct everywhere.
	bool null_safe_operator = false;
	//! Whether keyless (rung 3) UPDATE / DELETE may run.
	bool keyless_dml = false;
	//! Spec 094 P0: the server has the _UTF8 collations (SQL Server 2019+, Azure SQL Database and Managed Instance,
	//! Fabric), so a string converts to its UTF-8 bytes there: a join's range on a string is sent as them.
	bool utf8_collations = false;
	//! The server has graph tables (SQL Server 2017+, Azure SQL Database and Managed Instance, a SQL database in
	//! Fabric) and sys.columns their graph_type: a node's / an edge's internal graph columns, which no query may read
	//! (13908), are left out of its columns (MSSQLMetadataCache::SetGraphColumnsSource, asked at each load).
	bool graph_tables = false;

	//! Synapse keeps today's path: no stage, no pushdown, and (since its keys are
	//! NOT ENFORCED) no keyed UPDATE / DELETE either.
	bool IsSynapse() const {
		return platform == DmlPlatform::Synapse;
	}

	//! engine_edition / product_major_version: SERVERPROPERTY values, or -1 when
	//! unreadable. An unknown value takes the INTERSECT form: correct everywhere,
	//! only slower on 2022+.
	static DmlCapabilities Resolve(DmlPlatform platform, int32_t engine_edition, int32_t product_major_version) {
		const auto edition = EngineEditionOf(engine_edition);
		// Azure SQL Database and Managed Instance have what SQL Server 2022 has, whatever version they report
		// (mssql_server_edition.hpp: their numbers are not SQL Server's).
		const bool azure_sql = edition == EngineEdition::SQL_DATABASE || edition == EngineEdition::MANAGED_INSTANCE;
		// Under a host the host test does not place (an alias): a Synapse dedicated pool (6) is Synapse, and a server
		// reporting 11 -- Fabric's Warehouse / SQL analytics endpoint or Synapse serverless, not told apart -- takes
		// Fabric's forms (a Warehouse has no UPDATE / DELETE ... FROM ... JOIN, no OUTPUT); a serverless pool refuses
		// DML on its own (owner, review of #818).
		if (platform == DmlPlatform::SqlServer && edition == EngineEdition::SYNAPSE) {
			platform = DmlPlatform::Synapse;
		} else if (platform == DmlPlatform::SqlServer && edition == EngineEdition::SYNAPSE_SERVERLESS_OR_FABRIC) {
			platform = DmlPlatform::Fabric;
		}
		DmlCapabilities caps;
		caps.platform = platform;
		switch (platform) {
		case DmlPlatform::SqlServer:
			caps.output_into_table = true;
			caps.update_from_join = true;
			caps.merge = true;
			caps.stage_bulk = true;
			caps.keyless_dml = true;
			caps.null_safe_operator = product_major_version >= SQL_SERVER_2022 || azure_sql;
			caps.utf8_collations = product_major_version >= SQL_SERVER_2019 || azure_sql;
			// A SQL database in Fabric runs Azure SQL Database's engine, with its sys.columns (its version is not
			// SQL Server's).
			caps.graph_tables =
				product_major_version >= SQL_SERVER_2017 || azure_sql || edition == EngineEdition::FABRIC_SQL_DATABASE;
			break;
		case DmlPlatform::Fabric:
			// Per Microsoft Learn (2026-10): MERGE is GA; the BCP API (INSERT
			// BULK) is in preview -- and the extension's COPY / CTAS use it
			// there already (test/sql/fabric/fabric_types.test); INTERSECT is
			// supported. So the stage and a table with no key are on, through
			// the subquery form (no UPDATE / DELETE ... FROM ... JOIN). The
			// rows fabric-probe/ settles on a live warehouse (p18, p19: bulk
			// load into a session #temp) confirm them; until then the DML
			// tests run against SQL Server emulating Fabric
			// (mssql_test_dml_platform). OUTPUT ... INTO stays off.
			caps.merge = true;
			caps.stage_bulk = true;
			caps.keyless_dml = true;
			caps.utf8_collations = true;  // a Fabric Warehouse's default collation is Latin1_General_100_BIN2_UTF8
			// A Warehouse has no graph tables; a SQL database in Fabric is Azure SQL Database's engine.
			caps.graph_tables = edition == EngineEdition::FABRIC_SQL_DATABASE;
			break;
		case DmlPlatform::Synapse:
			break;
		}
		return caps;
	}
};

}  // namespace mssql
}  // namespace duckdb
