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

#include "duckdb/common/types/value.hpp"
#include "duckdb/main/connection.hpp"

#include <string>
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
	Connection connection_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
