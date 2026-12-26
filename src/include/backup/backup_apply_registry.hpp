//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_registry.hpp
//
// Spec 089 task 8: the applier's registry in the lake, schema __mssql_backup -- `imports`, a row per source version
// seen (the one a step applied, role `snapshot`, and those it passed over, `skipped`), and `config`: the database the
// registry follows (its family GUID), its scope (the `tables` / `schemas` patterns) and the `head` row, which every
// commit of the applier updates (D13: two appliers then conflict at COMMIT, even on a step that changes no table);
// since PR 2b `tables`, a row per source table the lake holds, and `columns`, its columns' SQL Server
// descriptions (D5, D6). The statements that write it, and what reads it. `views` comes with PR 2c. [DuckDB]
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_apply_session.hpp"
#include "backup/backup_apply_steps.hpp"
#include "backup/backup_apply_tables.hpp"

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

constexpr const char *REGISTRY_SCHEMA = "__mssql_backup";
//! The registry's layout, in `config` (key 'registry_version'): what a later build reads to add what it lacks.
constexpr int64_t REGISTRY_VERSION = 7;

//! `lake`.__mssql_backup.`table`, quoted.
std::string RegistryTable(const LakeTarget &lake, const std::string &table);

//! The registry's tables, made in the step that first writes it (in its transaction: one snapshot).
std::vector<std::string> RegistryDdl(const LakeTarget &lake);

//! The registry's tables and their columns as the applier made them (D13: an ALTER that changes them is a foreign
//! write).
struct RegistryColumns {
	std::string table;
	std::vector<std::pair<std::string, std::string>> columns;  // name, DuckDB type as DESCRIBE gives it
};
const std::vector<RegistryColumns> &RegistryLayout();

//! A table's mode as a call gives it (`modes`, `retain`).
struct ModeRequest {
	std::string mode;
	//! retain's column at the source, and its age (an INTERVAL's text); empty: those the table has.
	std::string column;
	std::string older_than;

	//! As `config` records it: the mode, retain's as `retain older than <age> by <column>`.
	std::string Text() const;
	//! The same mode and rule, the column in whatever case.
	bool IsSame(const ModeRequest &other) const;
	static ModeRequest FromText(const std::string &text);
};

//! A key of `modes` / `retain` / `keep_history` is a table's name (`schema.table`, lower case) or, with one of `*?[`, a
//! GLOB over such names, as `tables` takes; a table whose own name holds one of those is still found by it.
bool IsNamePattern(const std::string &key);
bool MatchesName(const std::string &key, const std::string &name);

//! The entry of `rules` for the table `name` (lower case): its own; else, of the patterns it matches, the one with the
//! most characters that are no wildcard, of two alike the one that keeps more. end(): none.
std::map<std::string, ModeRequest>::const_iterator RuleFor(const std::map<std::string, ModeRequest> &rules,
														   const std::string &name);

//! Whether keep_history's `keys` name the table `name` (lower case).
bool IsListed(const std::set<std::string> &keys, const std::string &name);

//! mirror < retain < accumulate, by what a mode keeps.
int Strength(const std::string &mode);

//! The `config` key of the mode a key of the modes' map is given.
constexpr const char *MODE_KEY = "mode:";

//! The statements that record `rules` in `config` where the registry's (`recorded`) are others.
std::vector<std::string> ModeRulesSql(const LakeTarget &lake, const std::map<std::string, ModeRequest> &recorded,
									  const std::map<std::string, ModeRequest> &rules);

//! The `config` key of a name or pattern in keep_history.
constexpr const char *HISTORY_KEY = "keep_history:";

//! Its value for a table's name no list holds: the table lagged when a call took its history off (`true`: listed).
constexpr const char *HISTORY_LEFT_ON = "left_on";

//! What the registry says, read in the step's transaction.
struct RegistryState {
	//! The lake holds the registry (its `config` table), and every table of it (a table dropped from it is refused).
	bool exists = false;
	bool complete = false;
	//! Its layout (REGISTRY_VERSION); an older one, of a build before spec 089's modes, is refused.
	int64_t version = 0;
	ApplyHead head;
	//! The lake snapshot through which the last step checked for foreign writes (its transaction's newest): the next
	//! check starts after it, so a write that committed while that step ran is not passed over.
	int64_t checked_through = -1;
	//! The database the registry follows: its family GUID and name, from the first step's version.
	std::string source_family;
	std::string source_database;
	//! The head row's commit counter: every commit of the applier adds one (D13), a load of a table (D11) too. A step
	//! planned at one count is planned again when another applier's commit moved it.
	int64_t commits = 0;
	//! The head row is there (a first table's load makes it naming no version, D11).
	bool head_row = false;
	//! The scope the first step fixed (`config`), and whether one is there.
	TableScope scope;
	bool scope_set = false;
	//! The json columns' lake type the first step fixed (`config` key json_type: variant / varchar), empty when none.
	std::string json_type;
	//! The mode of each table name a call gave one, the name in lower case (`config`, MODE_KEY).
	std::map<std::string, ModeRequest> rules;
	//! The table names the last call that gave keep_history listed, in lower case (`config`, HISTORY_KEY).
	std::set<std::string> histories;
	//! Of them, the names of tables that lagged when a call took them off (HISTORY_LEFT_ON).
	std::set<std::string> histories_left_on;
};

//! The statements that make keep_history's names in `config` `names`, `left_on` of them left on, where the registry's
//! are others.
std::vector<std::string> HistoryNamesSql(const LakeTarget &lake, const RegistryState &registry,
										 const std::set<std::string> &names, const std::set<std::string> &left_on);

RegistryState ReadRegistry(ApplySession &session, const LakeTarget &lake);

//! The lake's newest snapshot, as the session's transaction sees it.
int64_t LatestSnapshot(ApplySession &session, const LakeTarget &lake);

//! Whether the lake holds snapshots the applier committed (a registry gone from such a lake is refused, not made
//! again: the lake's tables would be applied from the first version again).
bool HasApplierSnapshots(ApplySession &session, const LakeTarget &lake);

//! The source's versions, as mssql_backup_snapshots lists them, in their order; `rows` gets each one's values of
//! the columns `imports` and a commit's extra_info take from it (SnapshotColumns()), read once for every step.
std::vector<SourceVersion> ReadVersions(ApplySession &session, const std::string &source,
										std::vector<std::vector<Value>> &rows);

//! The mssql_backup_snapshots columns `imports` keeps, in its order (its `backup_finish_date` is their
//! `snapshot_time`).
const std::vector<std::string> &SnapshotColumns();

//! What a step read as the backup copied it (`unrecoverable := 'as_read'`, D2): the tables whose rows at Q are the
//! copy's, and why; and those that were so at P and that Q put right.
struct StepReadings {
	std::vector<std::pair<std::string, std::string>> as_read;
	std::vector<std::string> healed;
};

//! INSERTs the versions `rows` (SnapshotColumns()' values) into `imports` with `role`, the step's P and how Q
//! follows it, the foreign snapshots it accepted and the snapshot it checked through, and what it read as copied; its
//! columns named.
std::string InsertImportsSql(const LakeTarget &lake, const std::vector<const std::vector<Value> *> &rows,
							 const std::string &role, const std::string &applied_from, const std::string &transition,
							 const std::vector<int64_t> &foreign_snapshots, int64_t checked_through,
							 const StepReadings &readings);

//! The head row: INSERTed with the first commit, UPDATEd by every later one (D13). `backup_set` empty: its count only
//! (a table's load before its step commits, D11), the version it names kept -- a first one names none.
std::string HeadSql(const LakeTarget &lake, const std::string &backup_set, bool first);

//! The `config` rows the registry starts with: its layout version, the database it follows and the scope.
std::string ConfigStartSql(const LakeTarget &lake, const SourceVersion &first, const TableScope &scope,
						   const std::string &json_type);

//! Q's `imports` row with role `loading` goes when its step commits (D11).
std::string DropLoadingSql(const LakeTarget &lake, const std::string &backup_set);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
