//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_apply_steps.cpp
//
// Spec 089 task 8: the versions mssql_backup_apply applies, in which steps. DuckDB-free.
//===----------------------------------------------------------------------===//

#include "backup/backup_apply_steps.hpp"

#include <stdexcept>

namespace duckdb {
namespace mssql {
namespace backup {

const char *StepTransitionName(StepTransition transition) {
	switch (transition) {
	case StepTransition::FIRST:
		return "first";
	case StepTransition::STEP:
		return "step";
	case StepTransition::LOST_BASE:
		return "lost_base";
	case StepTransition::HISTORY_BREAK:
		return "history_break";
	}
	return "step";
}

TableReading ReadingOf(const std::string &status) {
	if (status == "unknown") {
		return TableReading::IN_DOUBT;
	}
	return status.empty() || status == "recovered" || status == "consistent" ? TableReading::RECOVERED
																			 : TableReading::AS_COPIED;
}

bool LsnAfter(const std::string &a, const std::string &b) {
	if (a.size() != b.size()) {
		return a.size() > b.size();
	}
	return a > b;
}

std::vector<PlannedStep> PlanSteps(const std::vector<SourceVersion> &versions, const ApplyHead &head,
								   const StepOptions &options) {
	// The versions after the head: those after it in the history, or -- the head no longer among them (D7's lost P)
	// -- those past its LastLSN on its recovery fork (a finish time is a second's: a differential and the log backup
	// after it share one), and on another fork those finished after it (a restore's fork starts below the LSNs of the
	// fork it left: the two are not comparable).
	size_t start = 0;
	bool head_found = false;
	size_t head_index = 0;
	if (head.applied) {
		for (size_t i = 0; i < versions.size(); i++) {
			if (versions[i].backup_set == head.backup_set) {
				head_found = true;
				head_index = i;
			}
		}
		if (head_found) {
			start = head_index + 1;
		} else {
			start = versions.size();
			for (size_t i = 0; i < versions.size(); i++) {
				const bool after = versions[i].recovery_fork == head.recovery_fork
									   ? LsnAfter(versions[i].last_lsn, head.last_lsn)
									   : versions[i].finish_micros > head.finish_micros;
				if (after) {
					start = i;
					break;
				}
			}
		}
	}
	size_t end = versions.size();  // exclusive
	if (!options.until_backup_set.empty()) {
		bool found = false;
		for (size_t i = 0; i < versions.size(); i++) {
			if (versions[i].backup_set == options.until_backup_set) {
				found = true;
				end = i + 1;
			}
		}
		if (!found) {
			throw std::invalid_argument("until: the backup set " + options.until_backup_set +
										" is none of the source's versions");
		}
	}
	if (options.has_until_time) {
		size_t by_time = start;
		for (size_t i = start; i < end; i++) {
			if (versions[i].finish_micros <= options.until_micros) {
				by_time = i + 1;
			}
		}
		end = by_time;
	}
	std::vector<PlannedStep> steps;
	if (start >= end) {
		return steps;
	}
	std::vector<size_t> chosen;
	switch (options.cadence) {
	case StepCadence::EACH:
		for (size_t i = start; i < end; i++) {
			chosen.push_back(i);
		}
		break;
	case StepCadence::LATEST:
		chosen.push_back(end - 1);
		break;
	case StepCadence::INTERVAL: {
		bool have_last = head.applied;
		int64_t last = head.finish_micros;
		for (size_t i = start; i < end; i++) {
			if (!have_last || versions[i].finish_micros - last >= options.interval_micros) {
				chosen.push_back(i);
				have_last = true;
				last = versions[i].finish_micros;
			}
		}
		break;
	}
	}
	bool has_p = head_found;
	size_t p = head_index;
	std::string p_backup_set = head.applied ? head.backup_set : std::string();
	std::string p_fork = head.applied ? (head_found ? versions[head_index].recovery_fork : head.recovery_fork) : "";
	size_t next = start;
	for (const auto q : chosen) {
		PlannedStep step;
		step.q = q;
		step.has_p = has_p;
		step.p = p;
		step.p_backup_set = p_backup_set;
		for (size_t i = next; i < q; i++) {
			step.skipped.push_back(i);
		}
		if (p_backup_set.empty()) {
			step.transition = StepTransition::FIRST;
		} else if (!has_p) {
			step.transition = StepTransition::LOST_BASE;
		} else {
			bool broke = versions[q].recovery_fork != p_fork;
			for (size_t i = p + 1; i <= q && !broke; i++) {
				broke = versions[i].history_break;
			}
			step.transition = broke ? StepTransition::HISTORY_BREAK : StepTransition::STEP;
		}
		steps.push_back(std::move(step));
		next = q + 1;
		has_p = true;
		p = q;
		p_backup_set = versions[q].backup_set;
		p_fork = versions[q].recovery_fork;
	}
	return steps;
}

bool IsLakeConflict(const std::string &message) {
	// The second: once a table's layout changed, a flush drops the emptied table of rows inlined under the old one, and
	// reading it fails in the metadata database's words for a missing table, after this prefix. A read that fails for
	// another reason costs the retries and is thrown. DuckLake's two advices to reattach or migrate have no colon
	// there.
	return message.find("Transaction conflict") != std::string::npos ||
		   message.find("Failed to read inlined data from DuckLake: ") != std::string::npos;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
