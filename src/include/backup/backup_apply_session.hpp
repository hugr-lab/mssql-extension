//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_session.hpp
//
// Spec 089 D13 (task 8): the applier's side connection -- a Connection of the caller's database instance, in which
// mssql_backup_apply runs each step in a transaction of its own, so one CALL commits many lake snapshots and reads
// what the source says at each step. DuckLake does the same for its metadata (DuckLakeTransaction::GetConnection).
// [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_apply_target.hpp"

#include "duckdb/common/types/value.hpp"
#include "duckdb/main/connection.hpp"

#include <set>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
class ClientContext;
class ErrorData;

namespace mssql {
namespace backup {

//! The applier's author in the lake's snapshot log (ducklake_snapshots().author): its own commits are told from
//! other writers' by it (D13's foreign writes).
constexpr const char *APPLY_AUTHOR = "mssql_backup_apply";

//! A statement's rows, read whole: the applier's own reads are small (the source's versions, the registry).
struct ApplyRows {
	std::vector<std::vector<Value>> rows;

	size_t size() const {
		return rows.size();
	}
	const std::vector<Value> &operator[](size_t i) const {
		return rows[i];
	}
	std::vector<std::vector<Value>>::const_iterator begin() const {
		return rows.begin();
	}
	std::vector<std::vector<Value>>::const_iterator end() const {
		return rows.end();
	}
};

class ApplySession {
public:
	//! An internal Connection of `caller`'s database whose base context is the caller's (Connection::CreateInternal),
	//! so the caller's interrupt and max_execution_time reach a statement running on it. It inherits no session state,
	//! so the extension settings the caller's session set are copied into it (as DuckLake copies them into its own).
	explicit ApplySession(ClientContext &caller);

	//! Runs one statement and returns its rows. An error is thrown as DuckDB raised it (its type kept, so a conflict
	//! is told by IsConflict); an interrupted caller starts no statement.
	ApplyRows Query(const std::string &sql);

	//! As Query, in a transaction of its own that ends with it: a read of the lake's metadata kept open would hold a
	//! SQLite one locked against the commit DuckLake makes on a connection of its own.
	ApplyRows QueryApart(const std::string &sql);
	//! The schemas, quoted with their database, that may hold the `ducklake_*` tables of `lake`: of the database
	//! DuckLake attached for its metadata, which no listing shows (unless METADATA_CATALOG named it: then the lake's
	//! path tells it).
	std::vector<std::string> LakeMetadataSchemas(const LakeTarget &lake);

	//! The tables an import into `lake` can meet, and the views when asked for, by schema and name, as the open
	//! transaction sees them: those of the schemas right under its parent, or of the lake's root schemas. By the
	//! schemas' own parents: a listing (duckdb_tables) gives a nested schema's last name, `crm.dbo.t` as `dbo.t`, and
	//! what tells them apart, duckdb_schemas(), lists every attached catalog. `schema`: that schema's alone.
	std::set<std::pair<std::string, std::string>> LakeNames(const LakeTarget &lake, bool views,
															const std::string &schema = std::string());
	//! The parents of the imports in the lake `catalog`, as the open transaction sees them: every schema at its root
	//! that has a registry's schema under it, and empty for an import at the root.
	std::vector<std::string> ImportParents(const std::string &catalog, const std::string &registry_schema);

	void Begin();
	void Commit();
	//! Rolls back an open transaction; nothing when none is open (a failed COMMIT ended it).
	void Rollback();
	//! A warning in the caller's log.
	void Warn(const std::string &message);
	bool InTransaction();

	//! A DuckLake transaction conflict ("Transaction conflict - ..."), or rows inlined in the lake's metadata that a
	//! flush beside the step has just taken from under it: the step is retried (D13).
	static bool IsConflict(const ErrorData &error);

private:
	ClientContext &caller_;
	ApplyRows Run(Connection &connection, const std::string &sql);

	Connection connection_;
	Connection apart_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
