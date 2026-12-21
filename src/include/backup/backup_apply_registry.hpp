//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_registry.hpp
//
// Spec 089 task 8: the applier's registry in the lake, schema __mssql_backup -- `imports`, a row per source version
// seen (the one a step applied, role `snapshot`, and those it passed over, `skipped`), and `config`: the database the
// registry follows (its family GUID) and the `head` row, which every commit of the applier updates (D13: two
// appliers then conflict at COMMIT, even on a step that changes no table). The statements that write it, and what
// reads it. The per-table parts (`tables`, `columns`, `views`) come with the tasks that fill them (9-12). [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_apply_session.hpp"
#include "backup/backup_apply_steps.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

constexpr const char *REGISTRY_SCHEMA = "__mssql_backup";
//! The registry's layout, in `config` (key 'registry_version'): what a later build reads to add what it lacks.
constexpr int64_t REGISTRY_VERSION = 1;

//! `lake`.__mssql_backup.`table`, quoted.
std::string RegistryTable(const std::string &lake, const std::string &table);

//! The registry's tables, made in the step that first writes it (in its transaction: one snapshot).
std::vector<std::string> RegistryDdl(const std::string &lake);

//! The registry's tables and their columns as the applier made them (D13: an ALTER that changes them is a foreign
//! write).
struct RegistryColumns {
	std::string table;
	std::vector<std::pair<std::string, std::string>> columns;  // name, DuckDB type as DESCRIBE gives it
};
const std::vector<RegistryColumns> &RegistryLayout();

//! What the registry says, read in the step's transaction.
struct RegistryState {
	//! The lake holds the registry (its `config` table), and every table of it (a table dropped from it is refused).
	bool exists = false;
	bool complete = false;
	ApplyHead head;
	//! The lake snapshot through which the last step checked for foreign writes (its transaction's newest): the next
	//! check starts after it, so a write that committed while that step ran is not passed over.
	int64_t checked_through = -1;
	//! The database the registry follows: its family GUID and name, from the first step's version.
	std::string source_family;
	std::string source_database;
};

RegistryState ReadRegistry(ApplySession &session, const std::string &lake);

//! The lake's newest snapshot, as the session's transaction sees it.
int64_t LatestSnapshot(ApplySession &session, const std::string &lake);

//! Whether the lake holds snapshots the applier committed (a registry gone from such a lake is refused, not made
//! again: the lake's tables would be applied from the first version again).
bool HasApplierSnapshots(ApplySession &session, const std::string &lake);

//! The source's versions, as mssql_backup_snapshots lists them, in their order; `rows` gets each one's values of
//! the columns `imports` and a commit's extra_info take from it (SnapshotColumns()), read once for every step.
std::vector<SourceVersion> ReadVersions(ApplySession &session, const std::string &source,
										std::vector<std::vector<Value>> &rows);

//! The mssql_backup_snapshots columns `imports` keeps, in its order (its `backup_finish_date` is their
//! `snapshot_time`).
const std::vector<std::string> &SnapshotColumns();

//! INSERTs the versions `rows` (SnapshotColumns()' values) into `imports` with `role`, the step's P and how Q
//! follows it, the foreign snapshots it accepted and the snapshot it checked through; its columns named.
std::string InsertImportsSql(const std::string &lake, const std::vector<const std::vector<Value> *> &rows,
							 const std::string &role, const std::string &applied_from, const std::string &transition,
							 const std::vector<int64_t> &foreign_snapshots, int64_t checked_through);

//! The head row: INSERTed with the first commit, UPDATEd by every later one (D13).
std::string HeadSql(const std::string &lake, const std::string &backup_set, bool first);

//! The `config` rows the registry starts with: its layout version and the database it follows.
std::string ConfigStartSql(const std::string &lake, const SourceVersion &first);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
