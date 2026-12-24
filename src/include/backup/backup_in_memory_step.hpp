//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_in_memory_step.hpp
//
// Spec 101 part 2 step B-3: the row changes of a memory-optimized table between two states of its database -- the row
// versions, (BeginTs, seq), one state has live and the other has not, each read where its state holds it. A row's
// version is never written again: an UPDATE makes another, so a version both states have is one row, unchanged. What is
// held is versions, never rows: those the step ended, and, where the newer state's checkpoint merged an older file
// away, the newer state's live ones of that file's timestamps. DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_in_memory_table.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! One state of the table.
struct InMemoryState {
	std::shared_ptr<const InMemoryTables> tables;
	int32_t object_id = 0;
	std::vector<InMemoryColumn> columns;
	std::vector<InMemoryLog> logs;
	//! As InMemoryScan's `hold`.
	std::function<void(uint64_t)> hold;
};

//! Whether the rows may differ between the states, by their descriptions and what each log's records name: no record or
//! file is read. False is certain. `every` as InMemoryStep's.
bool InMemoryRowsMayDiffer(const InMemoryState &now, const InMemoryState &before, bool every);

//! The rows of one unit of one state's scan that changed.
struct InMemoryJob {
	bool old_side = false;	// deleted (the older state's), else inserted
	size_t unit = 0;
};

class InMemoryStep {
public:
	//! `before` null: the table is new or read whole, every row of `now` inserted. `every`: a column's type changed
	//! (one changed and changed back is found here, by the checkpoint's versions of the table), which rewrites no row
	//! of a memory-optimized table: every row of both states is given, for the caller to compare as each state reads
	//! it.
	InMemoryStep(InMemoryState now, const InMemoryState *before, bool every, InMemoryPoll poll);

	const std::vector<InMemoryJob> &Jobs() const {
		return jobs_;
	}
	//! Every row of both states is given: a row version both have is on both sides.
	bool Every() const {
		return every_;
	}
	const InMemoryScan &Scan(bool old_side) const {
		return old_side ? *old_ : *new_;
	}
	//! Job `job`'s rows, in one order whenever it is opened. `grow` is told the bytes of the versions it holds beside
	//! the reader's own (InMemoryUnitReader::HeldBytes) as they grow; an empty one ends at once.
	std::unique_ptr<InMemoryUnitReader> Open(size_t job, const std::function<void(uint64_t)> &grow) const;
	//! What it holds beside its scans: the versions wanted.
	uint64_t HeldBytes() const {
		return wanted_.capacity() * sizeof(RowVersion);
	}
	//! At most how many rows the jobs give, by the bytes they are read from.
	uint64_t RowsAtMost() const;

private:
	//! Whether the older state's version, of timestamps the newer one's checkpoint holds, is live there: by the
	//! versions its file's DELTA ends there, or by those live there.
	struct Versions {
		bool live = false;
		std::vector<RowVersion> sorted;
	};
	std::shared_ptr<Versions> VersionsFor(const InMemoryJob &job, const std::function<void(uint64_t)> &grow,
										  bool &none) const;

	std::shared_ptr<const InMemoryTables> now_, before_;
	InMemoryPoll poll_;
	bool every_ = false;
	bool one_root_ = false;	 // the step told by the newer state's logs alone: `wanted_` its older rows
	bool rewritten_ = false;
	std::unique_ptr<InMemoryScan> new_, old_;
	std::vector<RowVersion> wanted_;  // sorted
	std::vector<InMemoryJob> jobs_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
