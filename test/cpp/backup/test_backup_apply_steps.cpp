// Spec 089 task 8: the steps mssql_backup_apply takes over a history's versions -- from the registry's head, by
// step ('each', 'latest', an interval) up to until (a backup set or a time); each step's P, the versions it passes
// over, and how Q follows P (the first, a step, a P no longer in the history, another recovery fork).

#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "backup/backup_apply_steps.hpp"

using namespace duckdb::mssql::backup;

namespace {

int failures = 0;

void Check(bool ok, const std::string &what) {
	std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
	if (!ok) {
		failures++;
	}
}

constexpr int64_t MINUTE = 60LL * 1000 * 1000;

//! Versions v1..vN, 15 minutes apart, on fork "f" unless `forks` says otherwise.
std::vector<SourceVersion> Versions(int n, const std::vector<std::string> &forks = {}) {
	std::vector<SourceVersion> versions;
	for (int i = 1; i <= n; i++) {
		SourceVersion v;
		v.number = i;
		v.backup_set = "s" + std::to_string(i);
		v.kind = i == 1 ? "full" : "log";
		v.finish_micros = i * 15 * MINUTE;
		v.recovery_fork = forks.empty() ? "f" : forks[i - 1];
		v.history_break = i > 1 && v.recovery_fork != (forks.empty() ? "f" : forks[i - 2]);
		v.last_lsn = std::to_string(i * 1000);
		versions.push_back(v);
	}
	return versions;
}

//! The steps as "q<-p:transition[skipped...]".
std::string Show(const std::vector<SourceVersion> &versions, const std::vector<PlannedStep> &steps) {
	std::string out;
	for (const auto &s : steps) {
		out += (out.empty() ? "" : " ") + versions[s.q].backup_set + "<-" +
			   (s.p_backup_set.empty() ? "-" : s.p_backup_set) + ":" + StepTransitionName(s.transition);
		if (!s.skipped.empty()) {
			out += "[";
			for (size_t i = 0; i < s.skipped.size(); i++) {
				out += (i ? "," : "") + versions[s.skipped[i]].backup_set;
			}
			out += "]";
		}
	}
	return out;
}

//! The head at version `set` (sN: its finish and LastLSN as Versions gives them), or a set gone from the history with
//! the LastLSN `lsn`.
ApplyHead Head(const std::string &set, int64_t finish, const std::string &lsn = "") {
	ApplyHead h;
	h.applied = true;
	h.backup_set = set;
	h.finish_micros = finish;
	h.recovery_fork = "f";
	h.last_lsn = lsn.empty() ? std::to_string(std::stoi(set.substr(1)) * 1000) : lsn;
	return h;
}

void Expect(const std::string &what, const std::vector<SourceVersion> &versions, const ApplyHead &head,
			const StepOptions &options, const std::string &want) {
	const auto got = Show(versions, PlanSteps(versions, head, options));
	Check(got == want, what + ": " + got + (got == want ? "" : "  (want " + want + ")"));
}

}  // namespace

int main() {
	std::cout << "The applier's steps (spec 089 task 8)" << std::endl;
	const auto v = Versions(5);
	StepOptions each;

	Expect("an empty lake, each version", v, ApplyHead(), each,
		   "s1<--:first s2<-s1:step s3<-s2:step s4<-s3:step s5<-s4:step");
	Expect("from the head, the versions after it", v, Head("s3", 45 * MINUTE), each, "s4<-s3:step s5<-s4:step");
	Expect("the head the newest: nothing", v, Head("s5", 75 * MINUTE), each, "");

	StepOptions latest;
	latest.cadence = StepCadence::LATEST;
	Expect("latest from an empty lake: the newest, the rest passed over", v, ApplyHead(), latest,
		   "s5<--:first[s1,s2,s3,s4]");
	Expect("latest from the head", v, Head("s2", 30 * MINUTE), latest, "s5<-s2:step[s3,s4]");

	StepOptions hourly;
	hourly.cadence = StepCadence::INTERVAL;
	hourly.interval_micros = 30 * MINUTE;
	Expect("every 30 minutes from the head", v, Head("s1", 15 * MINUTE), hourly, "s3<-s1:step[s2] s5<-s3:step[s4]");
	Expect("every 30 minutes from an empty lake: the first, then", v, ApplyHead(), hourly,
		   "s1<--:first s3<-s1:step[s2] s5<-s3:step[s4]");

	StepOptions until_set;
	until_set.until_backup_set = "s3";
	Expect("until a backup set", v, ApplyHead(), until_set, "s1<--:first s2<-s1:step s3<-s2:step");
	Expect("until a backup set at or before the head: nothing", v, Head("s3", 45 * MINUTE), until_set, "");
	StepOptions until_latest = until_set;
	until_latest.cadence = StepCadence::LATEST;
	Expect("latest up to a backup set", v, Head("s1", 15 * MINUTE), until_latest, "s3<-s1:step[s2]");

	StepOptions until_time;
	until_time.has_until_time = true;
	until_time.until_micros = 40 * MINUTE;	// s2 finished at 30, s3 at 45
	Expect("until a time: the versions finished by then", v, ApplyHead(), until_time, "s1<--:first s2<-s1:step");

	StepOptions unknown;
	unknown.until_backup_set = "nope";
	bool refused = false;
	try {
		PlanSteps(v, ApplyHead(), unknown);
	} catch (std::invalid_argument &e) {
		refused = std::string(e.what()).find("nope") != std::string::npos;
	}
	Check(refused, "until a backup set the history does not hold is refused naming it");

	// The head no longer among the versions (its files gone): the versions past its LastLSN, the first by key -- not
	// by its finish, which a version after it can share (a second's).
	Expect("a lost P", v, Head("gone", 75 * MINUTE, "3500"), each, "s4<-gone:lost_base s5<-s4:step");
	Expect("a lost P, nothing past it", v, Head("gone", 15 * MINUTE, "9000"), each, "");
	Check(LsnAfter("10000", "9999") && !LsnAfter("9999", "10000") && LsnAfter("12", "11") && !LsnAfter("11", "11"),
		  "LSNs compared as numbers");
	// A lost P whose history went on in another fork (a point-in-time restore): its LSNs start below P's, so the
	// versions on it are those finished after P.
	auto restored = Versions(5, {"f", "f", "g", "g", "g"});
	restored[2].last_lsn = "500";
	restored[3].last_lsn = "600";
	restored[4].last_lsn = "700";
	Expect("a lost P, the history on another fork after it", restored, Head("gone", 40 * MINUTE, "2500"), each,
		   "s3<-gone:lost_base s4<-s3:step s5<-s4:step");

	// Another recovery fork between P and Q: compared by key (D7), whether the step lands on the break or past it.
	const auto forked = Versions(5, {"f", "f", "g", "g", "g"});
	Expect("a history break", forked, Head("s2", 30 * MINUTE), each, "s3<-s2:history_break s4<-s3:step s5<-s4:step");
	Expect("a history break passed over", forked, Head("s1", 15 * MINUTE), latest, "s5<-s1:history_break[s2,s3,s4]");

	// What a table's status under recovery says of its rows: an unknown one is no recovered one (spec 089 D2).
	for (const char *status : {"", "recovered", "consistent"}) {
		Check(ReadingOf(status) == TableReading::RECOVERED, std::string("'") + status + "' reads as RESTORE gives it");
	}
	for (const char *status : {"unrecoverable", "not_recovered", "dirty", "stale", "stale+dirty", "a status to come"}) {
		Check(ReadingOf(status) == TableReading::AS_COPIED, std::string("'") + status + "' reads as copied");
	}
	Check(ReadingOf("unknown") == TableReading::IN_DOUBT, "'unknown' reads in doubt");

	// DuckLake's errors a step is tried again after, as it words them, and those it is not.
	Check(
		IsLakeConflict("Failed to commit DuckLake transaction: Transaction conflict - attempting to delete from table"),
		"a transaction conflict is retried");
	Check(IsLakeConflict(
			  "Failed to read inlined data from DuckLake: Table with name ducklake_inlined_data_10_23 does not "
			  "exist!"),
		  "inlined rows dropped under a step are retried");
	Check(!IsLakeConflict("Failed to read inlined data from DuckLake. The catalog was migrated by another connection"),
		  "a catalog to reattach is not retried");
	Check(!IsLakeConflict("Table with name t does not exist!"), "a missing table is not retried");

	if (failures) {
		std::cout << failures << " check(s) FAILED" << std::endl;
		return 1;
	}
	std::cout << "All checks passed" << std::endl;
	return 0;
}
