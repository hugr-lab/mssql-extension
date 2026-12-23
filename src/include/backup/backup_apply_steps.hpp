//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_steps.hpp
//
// Spec 089 task 8: which versions of a backup history mssql_backup_apply applies, in which steps -- from the version
// the lake's registry last applied (its head), by `step` ('each', 'latest' or an interval) up to `until`; each step's
// P and Q, the versions it passes over, and how Q follows P (D7: a P no longer in the history, another recovery
// fork). DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! A version of the source history, as mssql_backup_snapshots lists it.
struct SourceVersion {
	//! mssql_backup_snapshots' snapshot_id: a refresh renumbers it, so the registry keeps backup sets, never numbers.
	int64_t number = 0;
	std::string backup_set;	 // backup_set_guid, its text
	std::string kind;		 // full / differential / log
	//! snapshot_time (the version's last backup's finish), microseconds since the epoch; 0 when not recorded.
	int64_t finish_micros = 0;
	std::string recovery_fork;	// recovery_fork_id, its text
	bool history_break = false;
	//! last_lsn, its decimal digits: a lost P's successors are the versions past it (LsnAfter).
	std::string last_lsn;
	//! family_guid, its text: the database the version is of (a registry follows one).
	std::string family;
	std::string database_name;
};

//! How a table reads at a version under recovery.
enum class TableReading {
	//! As RESTORE gives it: what the lake takes.
	RECOVERED,
	//! Recovery does not cover it: its pages are the backup's copies, changes of open transactions among them, others
	//! missing.
	AS_COPIED,
	//! Recovered, but which rows an aborted transaction left (accelerated database recovery) is not known.
	IN_DOUBT
};

//! `status` is mssql_backup_tables' fuzzy_status or mssql_backup_changed_tables' status, read under recovery; empty:
//! none given. A status from before recovery in the listing ('dirty', 'stale') is a table recovery left as copied.
TableReading ReadingOf(const std::string &status);

//! Whether LSN `a` comes after `b`, both in RESTORE HEADERONLY's decimal form (no leading zeros; empty is none).
bool LsnAfter(const std::string &a, const std::string &b);

//! The registry's head: the last version the lake applied.
struct ApplyHead {
	bool applied = false;
	std::string backup_set;
	int64_t finish_micros = 0;
	std::string recovery_fork;
	std::string last_lsn;
};

enum class StepCadence { EACH, LATEST, INTERVAL };

struct StepOptions {
	StepCadence cadence = StepCadence::EACH;
	//! INTERVAL: a version is applied when it finished at least this long after the last applied one.
	int64_t interval_micros = 0;
	//! `until`: the last version to apply -- a backup set, or a time (the last version finished by then).
	std::string until_backup_set;
	bool has_until_time = false;
	int64_t until_micros = 0;
};

//! How a step's Q follows its P.
enum class StepTransition {
	//! The lake's first version: P is none, every table loaded (D11).
	FIRST,
	//! Q follows P on one chain and recovery fork.
	STEP,
	//! P is no longer among the history's versions (its files gone, D7's lost P): Q -- a version past P's LastLSN on
	//! its fork, or finished after it on another -- is compared by key.
	LOST_BASE,
	//! Q is on another recovery fork than P (a restore, history_break): compared by key (D7).
	HISTORY_BREAK
};

const char *StepTransitionName(StepTransition transition);

struct PlannedStep {
	size_t q = 0;  // index into the versions
	//! P's index, when P is one of the versions (not for FIRST and LOST_BASE).
	bool has_p = false;
	size_t p = 0;
	//! P's backup set (the head's for the first step, the previous step's Q after), empty for FIRST.
	std::string p_backup_set;
	StepTransition transition = StepTransition::STEP;
	//! The versions between P and Q this step passes over (role `skipped` in the registry), in order.
	std::vector<size_t> skipped;
};

//! The steps from `head` over `versions` (in their order), by `options`. Throws std::invalid_argument for an `until`
//! backup set the history does not hold.
std::vector<PlannedStep> PlanSteps(const std::vector<SourceVersion> &versions, const ApplyHead &head,
								   const StepOptions &options);

//! Whether an error's text says that another connection's commit got in a step's way, so that the step is tried again
//! (D13): DuckLake's transaction conflict, or a table of inlined rows gone between the step's snapshot and its read.
bool IsLakeConflict(const std::string &message);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
