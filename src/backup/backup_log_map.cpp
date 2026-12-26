#include "backup/backup_log_map.hpp"

#include "backup/backup_bytes.hpp"

#include <algorithm>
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
	bytes += formats.size() * (sizeof(LogFormat) + 40) + formats.bucket_count() * sizeof(void *) +
			 allocation.capacity() * sizeof(Lsn);
	for (const auto &a : allocating) {
		bytes += 48 + a.second.capacity() * sizeof(uint64_t);
	}
	return bytes;
}

// Whether `r` is a BEGIN_XACT whose name (UTF-16) is `name` (ASCII).
static bool BeginsNamed(const LogRecord &r, const char *name) {
	if (r.op != log_op::BEGIN_XACT) {
		return false;
	}
	try {
		const auto els = RowLogElements(r, "a BEGIN_XACT of the log tail");
		const size_t n = std::strlen(name);
		if (els.empty() || els[0].length != 2 * n) {
			return false;
		}
		for (size_t i = 0; i < n; i++) {
			if (els[0].data[2 * i] != static_cast<uint8_t>(name[i]) || els[0].data[2 * i + 1] != 0) {
				return false;
			}
		}
		return true;
	} catch (FormatError &) {
		return false;
	}
}

bool IsSplitBegin(const LogRecord &r) {
	return BeginsNamed(r, "SplitPage");
}

bool IsRowMoveBegin(const LogRecord &r) {
	return IsSplitBegin(r) || BeginsNamed(r, "SwapPage") || BeginsNamed(r, "MoveRowsLeft");
}

void LogMapBuilder::Add(const LogRecord &r) {
	if (!last_.IsZero() && last_ <= r.lsn) {
		return;
	}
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
			t.moves_rows = IsRowMoveBegin(r);
		} else if (r.op == log_op::COMMIT_XACT || r.op == log_op::ABORT_XACT) {
			t.end = r.lsn;
			t.committed = r.op == log_op::COMMIT_XACT;
		} else if (r.flags & LogRecord::COMPENSATION) {
			t.undo_next = r.previous;
		}
		t.last = r.lsn;
		t.records++;
		t.forgets += r.op == log_op::FORGET_XACT && r.context == log_context::ABORTED_CLEANED;
	}
	if (IsRowCountRecord(r)) {
		// Spec 090 (row counts): pass 1 reads it among the allocation records, for it names no
		// page and no unit.
		map_.allocation.push_back(r.lsn);
	}
	if (!r.has_allocation_unit || !r.has_page) {
		return;	 // a record of no page: no unit's to read again (BEGIN, COMMIT, a checkpoint's)
	}
	if (r.op == log_op::FORMAT_PAGE) {
		LogFormat &f = map_.formats[static_cast<uint64_t>(r.file) << 32 | r.page];
		f.unit = r.allocation_unit;
		f.lsn = r.lsn;
		f.rowless = r.context == 0x03 || r.context == 0x04 || r.context == 0x0a;
	}
	if (IsAllocationRecord(r) || IsBootPageRecord(r)) {
		map_.allocation.push_back(r.lsn);
		if (r.transaction != 0 && !IsBootPageRecord(r)) {
			auto &units = map_.allocating[r.transaction];
			if (std::find(units.begin(), units.end(), r.allocation_unit) == units.end()) {
				units.push_back(r.allocation_unit);
			}
		}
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

namespace {

bool Before(const Lsn &a, const Lsn &b) {
	return !(b <= a);
}

bool Same(const Lsn &a, const Lsn &b) {
	return a.vlf == b.vlf && a.block == b.block && a.slot == b.slot;
}

}  // namespace

bool IsAllocationRecord(const LogRecord &r) {
	return (r.op == log_op::MODIFY_ROW && (r.context == 0x0b || r.context == 0x0a)) ||
		   ((r.op == log_op::SET_BITS || r.op == log_op::FORMAT_PAGE || r.op == 0x05) && r.context == 0x0a);
}

bool IsBootPageRecord(const LogRecord &r) {
	return r.op == log_op::MODIFY_ROW && r.has_page && r.file == 1 && r.page == 9;
}

bool IsRowCountRecord(const LogRecord &r) {
	return r.op == 0x8c;
}

//! One source of a MapRecordCursor: the records of its blocks it keeps, a block at a time.
struct MapRecordCursor::Source {
	Source(const RandomAccess &stream_p, const LogMap &map_p, size_t header_p)
		: stream(stream_p), map(map_p), header(header_p) {}
	virtual ~Source() = default;
	//! The next block's records this source gives into `records` (pointing into `block`); false after its last.
	virtual bool Load() = 0;
	//! Its next record into `current`; false after its last.
	bool Advance() {
		while (next >= records.size()) {
			records.clear();
			next = 0;
			if (!Load()) {
				has = false;
				return false;
			}
		}
		current = records[next++];
		has = true;
		return true;
	}
	//! Block `id` of VLF `vlf` read and parsed, its records `keep` takes given to `records`.
	void Read(uint32_t vlf, uint32_t id, const std::function<bool(const LogRecord &)> &keep) {
		if (!ReadLogBlockAt(stream, map.runs, header, vlf, id, block)) {
			throw FormatError("backup file \"" + stream.Name() + "\": VLF " + std::to_string(vlf) + " block " +
							  std::to_string(id) + " is in no run of the tail's first read");
		}
		ParseLogBlock(
			block.data(), block.size(), header,
			"backup file \"" + stream.Name() + "\", VLF " + std::to_string(vlf) + " block " + std::to_string(id),
			[&](const LogRecord &r) {
				if (keep(r)) {
					records.push_back(r);
				}
			});
	}

	const RandomAccess &stream;
	const LogMap &map;
	size_t header;
	std::vector<uint8_t> block;
	std::vector<LogRecord> records;
	size_t next = 0;
	LogRecord current;
	bool has = false;
};

namespace {

// (vlf, block) in log order: a VLF's sequence number grows along the log, a block id along its VLF.
bool BlockBefore(uint32_t vlf_a, uint32_t id_a, uint32_t vlf_b, uint32_t id_b) {
	return vlf_a < vlf_b || (vlf_a == vlf_b && id_a < id_b);
}

//! Some units' records along their spans, merged: a block several of them have records in is read once (review of
//! step 1.5a: a source per unit read a table's shared blocks once per unit).
struct UnitSource : public MapRecordCursor::Source {
	UnitSource(const RandomAccess &stream_p, const LogMap &map_p, size_t header_p, std::vector<uint64_t> units_p)
		: Source(stream_p, map_p, header_p), units(std::move(units_p)) {
		for (uint64_t u : units) {
			auto found = map.units.find(u);
			if (found != map.units.end()) {
				spans.insert(spans.end(), found->second.spans.begin(), found->second.spans.end());
			}
		}
		std::sort(spans.begin(), spans.end(), [](const LogBlockSpan &a, const LogBlockSpan &b) {
			return BlockBefore(a.first_vlf, a.first_block, b.first_vlf, b.first_block);
		});
		// Overlapping spans joined: each block between a joined span's ends is read once.
		std::vector<LogBlockSpan> joined;
		for (const auto &s : spans) {
			if (!joined.empty() &&
				!BlockBefore(joined.back().last_vlf, joined.back().last_block, s.first_vlf, s.first_block)) {
				auto &j = joined.back();
				if (BlockBefore(j.last_vlf, j.last_block, s.last_vlf, s.last_block)) {
					j.last_vlf = s.last_vlf;
					j.last_block = s.last_block;
				}
			} else {
				joined.push_back(s);
			}
		}
		spans = std::move(joined);
	}
	bool Load() override {
		if (span >= spans.size()) {
			return false;
		}
		const LogBlockSpan &s = spans[span];
		if (!started) {
			vlf = s.first_vlf;
			id = s.first_block;
			started = true;
		}
		const LogRun *run = map.runs.Find(vlf, id);
		Read(vlf, id, [&](const LogRecord &r) {
			return r.has_allocation_unit && r.has_page &&
				   std::binary_search(units.begin(), units.end(), r.allocation_unit);
		});
		if (vlf == s.last_vlf && id == s.last_block) {
			span++;
			started = false;
			return true;
		}
		// The next block: in its run, after this one; else the next run's first.
		const uint64_t following = static_cast<uint64_t>(id) + block.size() / 512;
		if ((following - run->first) * 512 < run->length) {
			id = static_cast<uint32_t>(following);
			return true;
		}
		const auto &runs = map.runs.Runs();
		const size_t at = static_cast<size_t>(run - runs.data()) + 1;
		if (at >= runs.size()) {
			throw FormatError("backup file \"" + stream.Name() +
							  "\": a unit's records run past the tail's last block (VLF " + std::to_string(vlf) +
							  " block " + std::to_string(id) + ")");
		}
		vlf = runs[at].vlf;
		id = runs[at].first;
		return true;
	}

	std::vector<uint64_t> units;  // sorted
	std::vector<LogBlockSpan> spans;
	size_t span = 0;
	bool started = false;
	uint32_t vlf = 0, id = 0;
};

//! The records at a list of LSNs (in log order), a block read once for its records of the list.
struct LsnSource : public MapRecordCursor::Source {
	LsnSource(const RandomAccess &stream_p, const LogMap &map_p, size_t header_p, const std::vector<Lsn> &lsns_p)
		: Source(stream_p, map_p, header_p), lsns(lsns_p) {}
	bool Load() override {
		if (at >= lsns.size()) {
			return false;
		}
		const uint32_t vlf = lsns[at].vlf, id = lsns[at].block;
		size_t end = at;
		while (end < lsns.size() && lsns[end].vlf == vlf && lsns[end].block == id) {
			end++;
		}
		const size_t from = at;
		Read(vlf, id, [&](const LogRecord &r) {
			for (size_t k = from; k < end; k++) {
				if (lsns[k].slot == r.lsn.slot) {
					return true;
				}
			}
			return false;
		});
		at = end;
		return true;
	}

	const std::vector<Lsn> &lsns;
	size_t at = 0;
};

}  // namespace

namespace {

// The heap's order: the source whose record has the greater LSN is "less", so the least LSN is on top.
struct LaterRecord {
	bool operator()(const MapRecordCursor::Source *a, const MapRecordCursor::Source *b) const {
		return Before(b->current.lsn, a->current.lsn);
	}
};

}  // namespace

MapRecordCursor::MapRecordCursor(const RandomAccess &stream, const LogMap &map, size_t header_bytes,
								 std::vector<uint64_t> units, bool allocation) {
	std::sort(units.begin(), units.end());
	units.erase(std::unique(units.begin(), units.end()), units.end());
	if (!units.empty()) {
		sources_.emplace_back(new UnitSource(stream, map, header_bytes, std::move(units)));
	}
	if (allocation) {
		sources_.emplace_back(new LsnSource(stream, map, header_bytes, map.allocation));
	}
	for (auto &s : sources_) {
		if (s->Advance()) {
			heap_.push_back(s.get());
		}
	}
	std::make_heap(heap_.begin(), heap_.end(), LaterRecord());
}

MapRecordCursor::~MapRecordCursor() = default;

uint64_t MapRecordCursor::MemoryBytes() const {
	return MemoryBound(sources_.size() > 1);
}

uint64_t MapRecordCursor::MemoryBound(bool allocation) {
	// A source holds a block (60 KiB at most) and its records: one at least every 24 bytes of it.
	return (allocation ? 2 : 1) * (61440 + (61440 / 24) * sizeof(LogRecord) + sizeof(Source));
}

bool MapRecordCursor::Next(LogRecord &out) {
	if (last_) {
		if (last_->Advance()) {
			heap_.push_back(last_);
			std::push_heap(heap_.begin(), heap_.end(), LaterRecord());
		}
		last_ = nullptr;
	}
	if (heap_.empty()) {
		return false;
	}
	std::pop_heap(heap_.begin(), heap_.end(), LaterRecord());
	Source *first = heap_.back();
	heap_.pop_back();
	// A record two sources hold (an IAM page's record of a unit asked for): given once.
	while (!heap_.empty() && Same(heap_.front()->current.lsn, first->current.lsn)) {
		std::pop_heap(heap_.begin(), heap_.end(), LaterRecord());
		Source *same = heap_.back();
		heap_.pop_back();
		if (same->Advance()) {
			heap_.push_back(same);
			std::push_heap(heap_.begin(), heap_.end(), LaterRecord());
		}
	}
	out = first->current;
	last_ = first;
	return true;
}

ChainRecordCursor::ChainRecordCursor(std::vector<ChainFile> files, std::vector<uint64_t> units, bool allocation)
	: files_(std::move(files)), units_(std::move(units)), allocation_(allocation) {}

ChainRecordCursor::~ChainRecordCursor() = default;

bool ChainRecordCursor::Next(LogRecord &out) {
	while (at_ < files_.size()) {
		const ChainFile &f = files_[at_];
		if (!cursor_) {
			cursor_.reset(new MapRecordCursor(*f.stream, *f.map, f.header_bytes, units_, allocation_));
		}
		if (cursor_->Next(out)) {
			if (!f.from.IsZero() && Before(out.lsn, f.from)) {
				continue;  // the file before it gave it (a log backup's start overlaps its base's tail)
			}
			if (f.until.IsZero() || Before(out.lsn, f.until)) {
				return true;
			}
			// At or past its LastLSN: the next file's, as every record after it in LSN order.
		}
		cursor_.reset();
		at_++;
	}
	return false;
}

LogMap MergeChainMaps(const std::vector<const LogMap *> &maps, const std::vector<Lsn> &from) {
	LogMap merged;
	for (size_t i = 0; i < maps.size(); i++) {
		const LogMap *m = maps[i];
		const Lsn start = i < from.size() ? from[i] : Lsn();
		for (const auto &t : m->transactions) {
			LogTransaction &into = merged.transactions[t.first];
			const LogTransaction &from = t.second;
			if (into.begin.IsZero() && !from.begin.IsZero()) {
				into.begin = from.begin;
				into.split = from.split;
				into.moves_rows = from.moves_rows;
			}
			if (!from.end.IsZero()) {
				into.end = from.end;
				into.committed = from.committed;
			}
			if (!from.undo_next.IsZero()) {
				// The later file's last compensation record: ARIES's undo-next falls as a rollback goes on.
				into.undo_next = from.undo_next;
			}
			if (into.last.IsZero() || Before(into.last, from.last)) {
				into.last = from.last;
			}
			into.forgets += from.forgets;
			into.records += from.records;  // a count only: the overlap with the base's tail is counted twice
		}
		for (const auto &f : m->formats) {
			if (!start.IsZero() && Before(f.second.lsn, start)) {
				continue;
			}
			auto it = merged.formats.find(f.first);
			if (it == merged.formats.end() || Before(it->second.lsn, f.second.lsn)) {
				merged.formats[f.first] = f.second;
			}
		}
		for (const auto &u : m->units) {
			merged.units[u.first].records += u.second.records;
		}
		for (const auto &a : m->allocating) {
			auto &units = merged.allocating[a.first];
			for (uint64_t u : a.second) {
				if (std::find(units.begin(), units.end(), u) == units.end()) {
					units.push_back(u);
				}
			}
		}
		merged.records += m->records;
	}
	return merged;
}

void ForEachUnitRecord(const RandomAccess &stream, const LogMap &map, size_t header_bytes, uint64_t unit,
					   const std::function<void(const LogRecord &)> &visit) {
	MapRecordCursor cursor(stream, map, header_bytes, std::vector<uint64_t>{unit}, false);
	LogRecord r;
	while (cursor.Next(r)) {
		visit(r);
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
