#include "backup/backup_in_memory_step.hpp"

#include <algorithm>
#include <set>

namespace duckdb {
namespace mssql {
namespace backup {

//! Whether `sorted` has a version of a timestamp in [first, last].
static bool AnyBetween(const std::vector<RowVersion> &sorted, uint64_t first, uint64_t last) {
	auto at = std::lower_bound(sorted.begin(), sorted.end(), RowVersion(first, 0));
	return at != sorted.end() && at->first <= last;
}

namespace {

//! Whether a value taken from `before`'s type into `now`'s may read as another: all but a longer variable-length one.
bool ReadsOtherwise(const CheckpointColumn &before, const CheckpointColumn &now) {
	const bool longer = now.type.compare(0, 5, "HkVar") == 0 && now.max_length > before.max_length;
	return before.type != now.type || before.precision != now.precision || before.scale != now.scale ||
		   before.collation != now.collation || (before.max_length != now.max_length && !longer);
}

//! Whether an ALTER between the states gave a column another type, though it may have the first again at the newer: a
//! row written before is read through every type its column had. Versions newest first (InMemoryTables::Versions).
bool AnyReadsOtherwise(const std::vector<const CheckpointTable *> &before,
					   const std::vector<const CheckpointTable *> &now) {
	auto known = [&before](const CheckpointTable &version) {
		for (const auto *b : before) {
			if (b->xtp_id == version.xtp_id) {
				return true;
			}
		}
		return false;
	};
	for (size_t v = 1; v < now.size() && !known(*now[v - 1]); v++) {
		for (const auto &older : now[v]->columns) {
			for (const auto &newer : now[v - 1]->columns) {
				if (older.column_id == newer.column_id && ReadsOtherwise(older, newer)) {
					return true;
				}
			}
		}
	}
	return false;
}

//! What two states' descriptions of the table say, no record read.
struct Difference {
	Difference(const InMemoryTables &now, int32_t now_id, const InMemoryTables &before, int32_t before_id)
		: one_root(now.RootGuid() == before.RootGuid()) {
		const auto newer = now.Versions(now_id);
		const auto older = before.Versions(before_id);
		for (const auto *version : newer) {
			ids.insert(version->xtp_id);
		}
		for (const auto *version : older) {
			// An ALTER that rewrote the rows ends no version of the table before it: that table is gone with its rows.
			rewritten = rewritten || ids.count(version->xtp_id) == 0;
		}
		reads_otherwise = AnyReadsOtherwise(older, newer);
	}

	std::set<uint32_t> ids;	 // the newer state's versions
	bool one_root;
	bool rewritten = false;
	bool reads_otherwise = false;
};

//! Whether a scan of the table has a unit; `past`: a checkpoint file with rows of later timestamps, or a log.
bool AnyUnit(const InMemoryTables &tables, int32_t object_id, uint64_t past) {
	const auto versions = tables.Versions(object_id);
	if (versions.empty() || !versions.front()->durable) {
		return false;
	}
	std::set<uint32_t> ids;
	for (const auto *version : versions) {
		ids.insert(version->xtp_id);
	}
	for (size_t log = 0; log < tables.Logs(); log++) {
		if (tables.LogChanges(log, ids)) {
			return true;
		}
	}
	for (const auto &entry : tables.RootFiles()) {
		if (entry.to == CHECKPOINT_NONE && entry.kind == CheckpointKind::DATA && entry.upper_ts > past) {
			return true;
		}
	}
	return false;
}

}  // namespace

bool InMemoryRowsMayDiffer(const InMemoryState &now, const InMemoryState &before, bool every) {
	const Difference difference(*now.tables, now.object_id, *before.tables, before.object_id);
	every = every || difference.reads_otherwise;
	if (every || difference.rewritten || !difference.one_root) {
		return AnyUnit(*before.tables, before.object_id, 0) ||
			   AnyUnit(*now.tables, now.object_id, every ? 0 : before.tables->UpperTs());
	}
	// One checkpoint: what changed is in the logs past the older state's.
	const auto versions = now.tables->Versions(now.object_id);
	if (versions.empty() || !versions.front()->durable) {
		return false;
	}
	const bool every_log = now.tables->CommitsOpenOf(*before.tables);
	for (size_t log = 0; log < now.logs.size(); log++) {
		if ((every_log || !(now.logs[log].last <= before.logs.back().last)) &&
			now.tables->LogChanges(log, difference.ids)) {
			return true;
		}
	}
	return false;
}

InMemoryStep::InMemoryStep(InMemoryState now, const InMemoryState *before, bool every, InMemoryPoll poll)
	: now_(now.tables), poll_(poll), every_(every) {
	auto scan = [&poll](const InMemoryState &state, const InMemoryReading &reading) {
		return std::unique_ptr<InMemoryScan>(
			new InMemoryScan(state.tables, state.object_id, state.columns, state.logs, poll, state.hold, reading));
	};
	auto add = [this](bool old_side, size_t unit) {
		InMemoryJob job;
		job.old_side = old_side;
		job.unit = unit;
		jobs_.push_back(job);
	};
	if (!before) {
		new_ = scan(now, InMemoryReading());
		for (size_t u = 0; u < new_->Units(); u++) {
			add(false, u);
		}
		return;
	}
	before_ = before->tables;
	const Difference difference(*now_, now.object_id, *before_, before->object_id);
	rewritten_ = difference.rewritten;
	every_ = every_ || difference.reads_otherwise;
	one_root_ = !every_ && !rewritten_ && difference.one_root;
	InMemoryReading reading;
	if (one_root_) {
		reading.older = before_.get();
		reading.after = before->logs.back().last;
	}
	new_ = scan(now, reading);
	const size_t new_files = new_->data_.size();
	if (one_root_) {
		// The checkpoint's files are both states': what changed is in the logs past the older one's.
		for (const auto &version : new_->ended_) {
			if (before_->Holds(version.first)) {
				wanted_.push_back(version);
			}
		}
		reading = InMemoryReading();
		reading.named = true;
	}
	old_ = scan(*before, reading);
	const uint64_t upper = before_->UpperTs();
	for (size_t u = 0; u < new_->Units(); u++) {
		const bool file = u < new_files;
		if (every_ || !file || (!one_root_ && new_->data_[u].entry->upper_ts > upper)) {
			add(false, u);
		}
	}
	for (size_t u = 0; u < old_->Units(); u++) {
		if (one_root_) {
			if (u < old_->data_.size()) {
				const auto &entry = *old_->data_[u].entry;
				if (!AnyBetween(wanted_, entry.lower_ts + 1, entry.upper_ts)) {
					continue;
				}
			} else {
				const auto &range = before_->LogRange(old_->changing_[u - old_->data_.size()]);
				if (!AnyBetween(wanted_, std::max(range.first, upper + 1), range.second)) {
					continue;
				}
			}
		}
		add(true, u);
	}
}

std::shared_ptr<InMemoryStep::Versions> InMemoryStep::VersionsFor(const InMemoryJob &job,
																  const std::function<void(uint64_t)> &grow,
																  bool &none) const {
	auto versions = std::make_shared<Versions>();
	none = false;
	uint64_t first, last;
	if (job.unit < old_->data_.size()) {
		const auto &file = old_->data_[job.unit];
		for (const auto &other : new_->data_) {
			if (other.entry->guid != file.entry->guid) {
				continue;
			}
			// The newer state has the file: its DELTA there says which of its rows ended since.
			versions->sorted = ReadCheckpointEnded(*other.delta);
			grow(versions->sorted.capacity() * sizeof(RowVersion));
			if (!rewritten_ && !AnyBetween(new_->ended_, file.entry->lower_ts + 1, file.entry->upper_ts)) {
				const auto before = ReadCheckpointEnded(*file.delta);
				none = std::includes(before.begin(), before.end(), versions->sorted.begin(), versions->sorted.end());
			}
			return versions;
		}
		first = file.entry->lower_ts + 1;
		last = file.entry->upper_ts;
	} else {
		const auto &range = before_->LogRange(old_->changing_[job.unit - old_->data_.size()]);
		first = range.first;
		last = range.second;
	}
	// The versions live in the newer checkpoint's files of these timestamps; a later one is its logs' to give.
	versions->live = true;
	std::vector<InMemoryRow> rows;
	for (size_t u = 0; u < new_->data_.size(); u++) {
		const auto &entry = *new_->data_[u].entry;
		if (entry.upper_ts < first || entry.lower_ts >= last) {
			continue;
		}
		InMemoryUnitReader reader(
			*new_, u, [first, last](uint32_t, const RowVersion &v) { return first <= v.first && v.first <= last; },
			false);
		while (reader.Next(4096, rows)) {
			for (const auto &row : rows) {
				versions->sorted.push_back(row.version);
			}
			grow(versions->sorted.capacity() * sizeof(RowVersion) + reader.HeldBytes());
		}
	}
	std::sort(versions->sorted.begin(), versions->sorted.end());
	grow(versions->sorted.capacity() * sizeof(RowVersion));
	return versions;
}

std::unique_ptr<InMemoryUnitReader> InMemoryStep::Open(size_t job, const std::function<void(uint64_t)> &grow) const {
	const InMemoryJob &j = jobs_.at(job);
	const InMemoryScan &scan = Scan(j.old_side);
	auto open = [&](InMemoryKeep keep, bool every) {
		return std::unique_ptr<InMemoryUnitReader>(new InMemoryUnitReader(scan, j.unit, std::move(keep), every));
	};
	if (!before_ || every_) {
		return open(InMemoryKeep(), false);
	}
	if (!j.old_side) {
		const auto *before = before_.get();
		return open([before](uint32_t, const RowVersion &v) { return !before->Holds(v.first); }, false);
	}
	if (one_root_) {
		const auto *wanted = &wanted_;
		return open(
			[wanted](uint32_t, const RowVersion &v) { return std::binary_search(wanted->begin(), wanted->end(), v); },
			true);
	}
	bool none = false;
	const auto versions = VersionsFor(j, grow, none);
	if (none) {
		return nullptr;
	}
	const InMemoryScan *now = new_.get();
	const auto *tables = now_.get();
	return open(
		[versions, now, tables](uint32_t xtp_id, const RowVersion &v) {
			if (now->layouts_.count(xtp_id) == 0) {
				return true;
			}
			if (now->Ended(v)) {
				return true;
			}
			if (v.first > tables->UpperTs()) {
				return !tables->Applies(v.first);
			}
			return std::binary_search(versions->sorted.begin(), versions->sorted.end(), v) != versions->live;
		},
		false);
}

uint64_t InMemoryStep::RowsAtMost() const {
	uint64_t bytes = 0;
	for (const auto &job : jobs_) {
		const InMemoryScan &scan = Scan(job.old_side);
		if (job.unit < scan.data_.size()) {
			for (const auto &piece : scan.data_[job.unit].file->pieces) {
				bytes += piece.length;
			}
		} else {
			bytes += scan.logs_[scan.changing_[job.unit - scan.data_.size()]].tail->Bytes();
		}
	}
	return bytes / 32;	// a row's record is 24 bytes before its columns, its key among them
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
