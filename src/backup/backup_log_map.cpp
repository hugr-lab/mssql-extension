#include "backup/backup_log_map.hpp"

#include "backup/backup_bytes.hpp"

#include <cstring>
#include <string>

namespace duckdb {
namespace mssql {
namespace backup {

namespace {

constexpr uint32_t SECTOR = 512;

}  // namespace

uint64_t LogMap::MemoryBytes() const {
	uint64_t bytes = sizeof(*this) + runs.MemoryBytes() + transactions.size() * (sizeof(LogTransaction) + 48) +
					 transactions.bucket_count() * sizeof(void *) + units.bucket_count() * sizeof(void *);
	for (const auto &u : units) {
		bytes += 64 + u.second.spans.capacity() * sizeof(LogBlockSpan);
	}
	return bytes;
}

bool IsSplitBegin(const LogRecord &r) {
	static const char SPLIT[] = {'S', 0, 'p', 0, 'l', 0, 'i', 0, 't', 0, 'P', 0, 'a', 0, 'g', 0, 'e', 0};
	if (r.op != log_op::BEGIN_XACT) {
		return false;
	}
	try {
		const auto els = RowLogElements(r, "a BEGIN_XACT of the log tail");
		return !els.empty() && els[0].length == sizeof(SPLIT) && std::memcmp(els[0].data, SPLIT, sizeof(SPLIT)) == 0;
	} catch (FormatError &) {
		return false;
	}
}

void LogMapBuilder::Add(const LogRecord &r) {
	map_.records++;
	if (!has_block_ || r.lsn.vlf != block_vlf_ || r.lsn.block != block_) {
		if (has_block_) {
			previous_vlf_ = block_vlf_;
			previous_ = block_;
		}
		block_vlf_ = r.lsn.vlf;
		block_ = r.lsn.block;
		has_block_ = true;
	}
	if (r.transaction != 0) {
		LogTransaction &t = map_.transactions[r.transaction];
		if (r.op == log_op::BEGIN_XACT) {
			t.begin = r.lsn;
			t.split = IsSplitBegin(r);
		} else if (r.op == log_op::COMMIT_XACT || r.op == log_op::ABORT_XACT) {
			t.end = r.lsn;
			t.committed = r.op == log_op::COMMIT_XACT;
		} else if (r.flags & LogRecord::COMPENSATION) {
			t.undo_next = r.previous;
		}
		t.last = r.lsn;
		t.records++;
	}
	if (!r.has_allocation_unit || !r.has_page) {
		return;	 // a record of no page: no unit's to read again (BEGIN, COMMIT, a checkpoint's)
	}
	LogMap::Unit &u = map_.units[r.allocation_unit];
	u.records++;
	if (!u.spans.empty()) {
		LogBlockSpan &s = u.spans.back();
		if (s.last_vlf == block_vlf_ && s.last_block == block_) {
			return;	 // its span holds this block already
		}
		if (s.last_vlf == previous_vlf_ && s.last_block == previous_) {
			s.last_vlf = block_vlf_;  // the block right after its span's last: the span grows
			s.last_block = block_;
			return;
		}
	}
	LogBlockSpan s;
	s.first_vlf = s.last_vlf = block_vlf_;
	s.first_block = s.last_block = block_;
	u.spans.push_back(s);
}

LogMap LogMapBuilder::Finish(const LogRuns &runs) {
	map_.runs = runs;
	return std::move(map_);
}

void ForEachUnitRecord(const RandomAccess &stream, const LogMap &map, size_t header_bytes, uint64_t unit,
					   const std::function<void(const LogRecord &)> &visit) {
	auto u = map.units.find(unit);
	if (u == map.units.end()) {
		return;
	}
	const auto &runs = map.runs.Runs();
	std::vector<uint8_t> block;
	for (const auto &span : u->second.spans) {
		uint32_t vlf = span.first_vlf, id = span.first_block;
		while (true) {
			const LogRun *run = map.runs.Find(vlf, id);
			if (!run || !ReadLogBlockAt(stream, map.runs, header_bytes, vlf, id, block)) {
				throw FormatError("backup file \"" + stream.Name() + "\": VLF " + std::to_string(vlf) + " block " +
								  std::to_string(id) + " of allocation unit " + std::to_string(unit) +
								  "'s records is in no run of the tail's first read");
			}
			ParseLogBlock(
				block.data(), block.size(), header_bytes,
				"backup file \"" + stream.Name() + "\", VLF " + std::to_string(vlf) + " block " + std::to_string(id),
				[&](const LogRecord &r) {
					if (r.has_allocation_unit && r.has_page && r.allocation_unit == unit) {
						visit(r);
					}
				});
			if (vlf == span.last_vlf && id == span.last_block) {
				break;
			}
			// The next block: in its run, after this one; else the next run's first.
			const uint64_t next = static_cast<uint64_t>(id) + block.size() / SECTOR;
			if ((next - run->first) * SECTOR < run->length) {
				id = static_cast<uint32_t>(next);
				continue;
			}
			const size_t at = static_cast<size_t>(run - runs.data()) + 1;
			if (at >= runs.size()) {
				throw FormatError("backup file \"" + stream.Name() + "\": allocation unit " + std::to_string(unit) +
								  "'s records run past the tail's last block");
			}
			vlf = runs[at].vlf;
			id = runs[at].first;
		}
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
