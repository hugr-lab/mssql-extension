#include "backup/backup_in_memory_table.hpp"

#include <algorithm>
#include <cstring>
#include <exception>

#include "backup/backup_bytes.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr uint32_t POLL_RECORDS = 4096;
static constexpr uint32_t BLOCK_BYTES = 64U << 10;
// The engine's own tables, as the root has them (backup_checkpoint.cpp).
static constexpr uint32_t TABLES = 0;
static constexpr uint32_t TABLE_PIECES = 0xFFFFFFFD;
//! A row of an off-row table of no MAX type, one of a DATA file: u64 the handle, u32 the value's length, u32 0, the
//! value.
static constexpr size_t OFF_ROW_VALUE_AT = 16;

static std::string RecordName(const LogRecord &record) {
	return "backup: log record " + record.lsn.ToDecimal();
}

//===----------------------------------------------------------------------===//
// The tables: the checkpoint's root, and what the tail did to them
//===----------------------------------------------------------------------===//

//! Every record of the log it takes.
static void ForEachRecord(const InMemoryLog &log, const InMemoryPoll &poll,
						  const std::function<void(const LogRecord &)> &visit) {
	LogTailCursor cursor(*log.tail);
	LogRecord record;
	for (uint32_t n = 1; cursor.Next(record) && !(log.last <= record.lsn); n++) {
		if (n % POLL_RECORDS == 0) {
			poll();
		}
		if (log.from <= record.lsn) {
			visit(record);
		}
	}
}

//! What tables' descriptions hold.
static uint64_t TableBytes(const std::vector<CheckpointTable> &tables) {
	uint64_t bytes = 0;
	for (const auto &table : tables) {
		bytes += sizeof(table) + table.name.capacity() + table.schema.capacity();
		for (const auto &column : table.columns) {
			bytes += sizeof(column) + column.name.capacity() + column.type.capacity() + column.default_value.capacity();
		}
	}
	return bytes;
}

InMemoryTables::InMemoryTables(ContainerFiles files, const std::string &root, const InMemoryLog &log,
							   const InMemoryPoll &poll) {
	CheckpointRoot read = ReadCheckpointRoot(files, root);
	auto checkpoint = std::make_shared<Checkpoint>();
	checkpoint->files = std::move(files);
	checkpoint->guid = root;
	checkpoint->upper_ts = read.upper_ts;
	checkpoint->entries = std::move(read.files);
	bytes_ = sizeof(*checkpoint);
	for (const auto &entry : checkpoint->files) {
		const auto &file = entry.second;
		bytes_ += sizeof(file) + file.path.capacity() + file.pieces.capacity() * sizeof(ContainerPiece);
	}
	for (const auto &entry : checkpoint->entries) {
		bytes_ += sizeof(entry) + entry.guid.capacity() + entry.partner.capacity();
	}
	checkpoint_ = std::move(checkpoint);
	tables_ = std::make_shared<const std::vector<CheckpointTable>>(std::move(read.tables));
	const auto *of_checkpoint = tables_.get();
	ReadLog(log, poll);
	if (tables_.get() == of_checkpoint) {
		bytes_ += TableBytes(*tables_);	 // ReadLog counts those it changed
	}
}

InMemoryTables::InMemoryTables(const InMemoryTables &below, const InMemoryLog &log, const InMemoryPoll &poll)
	: checkpoint_(below.checkpoint_),
	  tables_(below.tables_),
	  applied_(below.applied_),
	  open_(below.open_),
	  logs_(below.logs_) {
	ReadLog(log, poll);
}

void InMemoryTables::ReadLog(const InMemoryLog &log, const InMemoryPoll &poll) {
	auto summary = std::make_shared<LogSummary>();
	auto &changed = summary->changed;
	auto &range = summary->range;
	// The transactions this log has records of: an open one of the version below is that one's, copied to be added to.
	std::map<uint64_t, std::shared_ptr<Transaction>> own;
	std::shared_ptr<std::vector<CheckpointTable>> tables;
	// A transaction's records come before its commit; one the logs do not commit is not applied.
	ForEachRecord(log, poll, [&](const LogRecord &record) {
		if (record.op == log_op::COMMIT_XACT) {
			auto t = open_.find(record.transaction);
			if (t != open_.end()) {
				Apply(*t->second, tables);
				open_.erase(t);
				own.erase(record.transaction);
			}
			return;
		}
		if (record.op != log_op::HK) {
			return;
		}
		const std::string where = RecordName(record);
		const uint64_t ts = InMemoryCommitTs(record.bytes, record.length, where);
		if (ts <= UpperTs()) {
			return;
		}
		range.first = std::min(range.first, ts);
		range.second = std::max(range.second, ts);
		auto &mine = own[record.transaction];
		if (!mine) {
			const auto &before = open_[record.transaction];
			mine = before ? std::make_shared<Transaction>(*before) : std::make_shared<Transaction>();
			open_[record.transaction] = mine;
		}
		Transaction &t = *mine;
		t.ts = ts;
		ForEachInMemoryOp(record.bytes, record.length, where, [&](const InMemoryOp &op) {
			if (op.kind == InMemoryOp::Kind::Commit) {
				return;
			}
			changed.insert(op.xtp_id);
			if (op.kind == InMemoryOp::Kind::End && op.xtp_id == TABLES) {
				t.ended.insert(op.old_begin_ts);
			} else if (op.kind == InMemoryOp::Kind::Insert && op.xtp_id == TABLES) {
				const ByteReader r(op.data, op.size, "a memory-optimized table's description in the log");
				const uint32_t length = r.U32(10);
				Transaction::Description made;
				made.xtp_id = r.U32(0);
				made.whole = r.U32(14);
				made.text.assign(reinterpret_cast<const char *>(r.Bytes(18, length)), length);
				t.made.push_back(std::move(made));
			} else if (op.kind == InMemoryOp::Kind::Insert && op.xtp_id == TABLE_PIECES) {
				const ByteReader r(op.data, op.size, "a memory-optimized table's description in the log");
				const uint32_t length = r.U32(8);  // with no TS before it, unlike a root's piece
				t.pieces[r.U32(0)][r.U32(4)].assign(reinterpret_cast<const char *>(r.Bytes(12, length)), length);
			} else if (op.kind == InMemoryOp::Kind::Insert) {
				t.inserted.insert(op.xtp_id);
			}
		});
	});
	logs_.push_back(std::move(summary));
	if (tables) {
		bytes_ += TableBytes(*tables);
		tables_ = std::move(tables);
	}
	bytes_ += sizeof(*this) + applied_.size() * 64 + open_.size() * 64 + logs_.size() * sizeof(logs_[0]) +
			  sizeof(LogSummary) + logs_.back()->changed.size() * 48;
	for (const auto &entry : own) {
		const Transaction &t = *entry.second;
		bytes_ += sizeof(t) + (t.ended.size() + t.inserted.size()) * 48;
		for (const auto &made : t.made) {
			bytes_ += sizeof(made) + made.text.capacity();
		}
		for (const auto &pieces : t.pieces) {
			for (const auto &piece : pieces.second) {
				bytes_ += 128 + piece.second.capacity();
			}
		}
	}
}

void InMemoryTables::Apply(const Transaction &t, std::shared_ptr<std::vector<CheckpointTable>> &own_tables) {
	// Its timestamp into the runs, grown on either side where it follows one.
	auto next = applied_.upper_bound(t.ts);
	auto run = next == applied_.begin() ? applied_.end() : std::prev(next);
	if (run == applied_.end() || run->second + 1 < t.ts) {
		run = applied_.emplace(t.ts, t.ts).first;
	} else {
		run->second = std::max(run->second, t.ts);
	}
	if (next != applied_.end() && next->first == run->second + 1) {
		run->second = next->second;
		applied_.erase(next);
	}
	if (t.made.empty() && t.ended.empty()) {
		return;
	}
	if (!own_tables) {
		own_tables = std::make_shared<std::vector<CheckpointTable>>(*tables_);
	}
	auto &tables = *own_tables;
	// The current versions it ended: an ALTER ends one and makes another of the same object, a DROP ends one alone.
	// The off-row tables a version came with end beside it, under the same TS; they are of no object.
	std::vector<size_t> ended;
	for (size_t i = 0; i < tables.size(); i++) {
		const auto &table = tables[i];
		if (table.fixed_schema == 0 && table.dropped == CHECKPOINT_NONE && table.next == XTP_NO_TABLE &&
			t.ended.count(table.created_ts)) {
			ended.push_back(i);
			tables[i].dropped = t.ts;
		}
	}
	for (const auto &made : t.made) {
		CheckpointTable table;
		table.xtp_id = made.xtp_id;
		table.created_ts = t.ts;
		std::string text = made.text;
		auto pieces = t.pieces.find(made.xtp_id);
		if (pieces != t.pieces.end()) {
			for (const auto &piece : pieces->second) {
				text += piece.second;
			}
		}
		if (text.size() != made.whole) {
			throw FormatError("backup: the log gives " + std::to_string(text.size()) + " bytes of the " +
							  std::to_string(made.whole) + "-byte description of memory-optimized table id " +
							  std::to_string(made.xtp_id));
		}
		ParseTableDescription(text, table);
		for (const size_t i : ended) {
			auto &old = tables[i];
			// One that rewrote the rows inserted them all under the new id: the old version's are gone. One that did
			// not leaves them, and none inserted is one that did not, or a table with no rows.
			if (table.fixed_schema == 0 && old.object_id == table.object_id && t.inserted.count(table.xtp_id) == 0) {
				old.dropped = CHECKPOINT_NONE;
				old.next = table.xtp_id;
				table.previous = old.xtp_id;
			}
		}
		tables.push_back(std::move(table));
	}
}

bool InMemoryTables::LogChanges(size_t log, const std::set<uint32_t> &xtp_ids) const {
	const auto &changed = logs_.at(log)->changed;
	return std::any_of(xtp_ids.begin(), xtp_ids.end(), [&](uint32_t id) { return changed.count(id) != 0; });
}

bool InMemoryTables::CommitsOpenOf(const InMemoryTables &older) const {
	for (const auto &t : older.open_) {
		if (Applies(t.second->ts)) {
			return true;
		}
	}
	return false;
}

bool InMemoryTables::Dropped(int32_t object_id) const {
	return Versions(object_id).empty() && std::any_of(tables_->begin(), tables_->end(), [&](const CheckpointTable &t) {
			   return t.fixed_schema == 0 && t.object_id == object_id;
		   });
}

//===----------------------------------------------------------------------===//
// Where the values stored off row lie
//===----------------------------------------------------------------------===//

//! A value's piece counted into `block`.
static void Count(InMemoryValueIndex::Block &block, uint64_t handle, uint64_t end, bool last) {
	if (handle > block.last || block.first > block.last) {
		block.last = handle;
		block.value_end = 0;
		block.closed = false;
	}
	block.first = std::min(block.first, handle);
	if (handle == block.last) {
		block.value_end = std::max(block.value_end, end);
		block.closed = block.closed || last;
	}
}

void InMemoryValueIndex::Add(std::vector<Block> blocks) {
	std::lock_guard<std::mutex> guard(lock_);
	blocks_.insert(blocks_.end(), blocks.begin(), blocks.end());
}

void InMemoryValueIndex::Seal() {
	std::sort(blocks_.begin(), blocks_.end(), [](const Block &a, const Block &b) { return a.first < b.first; });
	highest_.clear();
	highest_.reserve(blocks_.size());
	for (const auto &block : blocks_) {
		highest_.push_back(highest_.empty() ? block.last : std::max(highest_.back(), block.last));
	}
}

void InMemoryValueIndex::Find(uint64_t handle, std::vector<const Block *> &out) const {
	out.clear();
	size_t i = static_cast<size_t>(std::upper_bound(blocks_.begin(), blocks_.end(), handle,
													[](uint64_t h, const Block &b) { return h < b.first; }) -
								   blocks_.begin());
	for (; i > 0 && highest_[i - 1] >= handle; i--) {
		if (blocks_[i - 1].last >= handle) {
			out.push_back(&blocks_[i - 1]);
		}
	}
}

//===----------------------------------------------------------------------===//
// A table's scan
//===----------------------------------------------------------------------===//

//! The value a row of an off-row table of no MAX type holds.
static ByteReader OffRowRow(const uint8_t *row, size_t size, uint64_t &handle) {
	const ByteReader r(row, size, "a value stored off its memory-optimized row");
	handle = r.U64(0);
	return r.Sub(OFF_ROW_VALUE_AT, r.U32(8), "a value stored off its memory-optimized row");
}

InMemoryScan::InMemoryScan(std::shared_ptr<const InMemoryTables> tables, int32_t object_id,
						   std::vector<InMemoryColumn> columns, std::vector<InMemoryLog> logs, InMemoryPoll poll,
						   std::function<void(uint64_t)> hold, const InMemoryReading &reading)
	: tables_(std::move(tables)),
	  columns_(std::move(columns)),
	  logs_(std::move(logs)),
	  poll_(std::move(poll)),
	  hold_(std::move(hold)),
	  older_(reading.older),
	  named_(reading.named) {
	const auto versions = tables_->Versions(object_id);
	if (versions.empty() || !versions.front()->durable) {
		return;	 // dropped in the tail, or SCHEMA_ONLY: RESTORE gives it no rows
	}
	std::set<uint32_t> ids;
	for (size_t v = 0; v < versions.size(); v++) {
		const auto *version = versions[v];
		const auto layout = layouts_.emplace(version->xtp_id, InMemoryRowLayout(versions, v, columns_)).first;
		ids.insert(version->xtp_id);
		for (size_t c = 0; c < columns_.size(); c++) {
			if (layout->second.OffRowTable(c) != 0) {
				value_tables_.insert(layout->second.OffRowTable(c));
			}
		}
	}
	ids.insert(value_tables_.begin(), value_tables_.end());
	runs_.resize(logs_.size());
	const bool every_log = older_ && tables_->CommitsOpenOf(*older_);
	for (size_t log = 0; log < logs_.size(); log++) {
		if (!tables_->LogChanges(log, ids)) {
			continue;
		}
		if (!every_log && logs_[log].last <= reading.after) {
			unread_.push_back(log);
			continue;
		}
		changing_.push_back(log);
		if (named_) {
			unread_.push_back(log);
			continue;
		}
		std::vector<InMemoryValueIndex::Block> blocks;
		ReadLog(log, blocks, &ended_);
		values_.Add(std::move(blocks));
		hold_(HeldBytes());
	}
	std::sort(ended_.begin(), ended_.end());

	auto carried = [this](const std::string &guid) {
		const auto *file = FindCheckpointFile(tables_->Files(), guid);
		if (!file) {
			throw FormatError("the In-Memory OLTP checkpoint names file " + guid + ", which the backup does not carry");
		}
		return file;
	};
	for (const auto &entry : tables_->RootFiles()) {
		if (entry.to == CHECKPOINT_NONE && entry.kind == CheckpointKind::DATA) {
			DataFile file;
			file.file = carried(entry.guid);
			file.delta = carried(entry.partner);
			file.entry = &entry;
			data_.push_back(file);
		}
	}
}

const InMemoryValueIndex &InMemoryScan::Values() const {
	std::lock_guard<std::mutex> guard(values_lock_);
	if (values_read_) {
		return values_;
	}
	bool large = false;
	bool rows = false;
	for (const auto &table : tables_->Tables()) {
		if (value_tables_.count(table.xtp_id)) {
			large = large || table.fixed_schema == XTP_LARGE_SCHEMA;
			rows = rows || table.fixed_schema != XTP_LARGE_SCHEMA;
		}
	}
	std::vector<std::function<void()>> jobs;
	std::vector<std::exception_ptr> errors(unread_.size() + tables_->RootFiles().size());
	auto add = [&jobs, &errors](std::function<void()> read) {
		const size_t i = jobs.size();
		jobs.push_back([i, read, &errors]() {
			try {
				read();
			} catch (...) {
				errors[i] = std::current_exception();
			}
		});
	};
	for (const size_t log : unread_) {
		add([this, log]() {
			std::vector<InMemoryValueIndex::Block> blocks;
			ReadLog(log, blocks, nullptr);
			values_.Add(std::move(blocks));
		});
	}
	for (const auto &entry : tables_->RootFiles()) {
		if (entry.to == CHECKPOINT_NONE &&
			((entry.kind == CheckpointKind::DATA && rows) || (entry.kind == CheckpointKind::LARGE_DATA && large))) {
			add([this, &entry]() { IndexFile(entry); });
		}
	}
	const size_t read = values_.Blocks();
	RunSideBySide(jobs);
	for (const auto &error : errors) {
		if (error) {
			values_.Cut(read);	// the next reader reads the others again
			std::rethrow_exception(error);
		}
	}
	try {
		hold_(HeldBytes());	 // Seal's own bytes among them
	} catch (...) {
		values_.Cut(read);
		throw;
	}
	values_.Seal();
	values_read_ = true;
	return values_;
}

uint64_t InMemoryScan::HeldBytes() const {
	uint64_t bytes = ended_.capacity() * sizeof(RowVersion) + values_.MemoryBytes();
	for (const auto &runs : runs_) {
		bytes += sizeof(runs) + runs.MemoryBytes();
	}
	return bytes;
}

void InMemoryScan::ReadLog(size_t log, std::vector<InMemoryValueIndex::Block> &blocks,
						   std::vector<RowVersion> *ended) const {
	LogTailCursor cursor(*logs_[log].tail);
	LogRecord record;
	for (uint32_t n = 1; cursor.Next(record) && !(logs_[log].last <= record.lsn); n++) {
		if (n % POLL_RECORDS == 0) {
			poll_();
		}
		if (record.op != log_op::HK || !(logs_[log].from <= record.lsn)) {
			continue;
		}
		const std::string where = RecordName(record);
		const uint64_t ts = InMemoryCommitTs(record.bytes, record.length, where);
		if (!tables_->Applies(ts)) {
			continue;
		}
		const bool ends = ended && !(older_ && older_->Holds(ts));
		InMemoryValueIndex::Block block;
		block.lsn = record.lsn;
		block.log = log;
		block.size = record.length;
		ForEachInMemoryOp(record.bytes, record.length, where, [&](const InMemoryOp &op) {
			if (op.kind == InMemoryOp::Kind::End && layouts_.count(op.xtp_id)) {
				if (ends) {
					ended->emplace_back(op.old_begin_ts, op.old_seq);
				}
			} else if (op.kind == InMemoryOp::Kind::Large && value_tables_.count(op.xtp_id)) {
				Count(block, op.handle, op.value_offset + op.size, op.last);
			} else if (op.kind == InMemoryOp::Kind::Insert && value_tables_.count(op.xtp_id)) {
				uint64_t handle = 0;
				const auto value = OffRowRow(op.data, op.size, handle);
				Count(block, handle, value.Size(), true);
			}
		});
		if (block.first <= block.last) {
			blocks.push_back(block);
		}
	}
	runs_[log] = cursor.Runs();
}

void InMemoryScan::IndexFile(const CheckpointFileEntry &entry) const {
	const auto *file = FindCheckpointFile(tables_->Files(), entry.guid);
	if (!file) {
		throw FormatError("the In-Memory OLTP checkpoint names file " + entry.guid +
						  ", which the backup does not carry");
	}
	std::vector<InMemoryValueIndex::Block> blocks;
	InMemoryValueIndex::Block block;
	uint64_t segment = 0;
	CheckpointReader reader(*file, entry.kind);
	const uint8_t *chunk = nullptr;
	size_t size = 0;
	auto close = [&]() {
		if (block.file && block.first <= block.last) {
			blocks.push_back(block);
		}
		block = InMemoryValueIndex::Block();
	};
	while (reader.NextChunk(chunk, size)) {
		if (reader.SegmentOffset() != segment) {
			poll_();
		}
		const uint64_t end = reader.ChunkOffset() + CHECKPOINT_CHUNK_HEADER + size;
		if (reader.SegmentOffset() != segment || !block.file || end - block.offset > BLOCK_BYTES) {
			close();
			segment = block.segment = reader.SegmentOffset();
			block.file = file;
			block.offset = reader.ChunkOffset();
			block.pieces = entry.kind == CheckpointKind::LARGE_DATA;
		}
		block.size = static_cast<uint32_t>(end - block.offset);
		if (block.pieces) {
			ForEachCheckpointPiece(chunk, size, [&](const CheckpointPiece &piece) {
				if (value_tables_.count(piece.xtp_id) && InCheckpoint(piece.begin_ts)) {
					Count(block, piece.handle, piece.value_offset + piece.size, piece.last);
				}
			});
		} else {
			ForEachCheckpointRow(chunk, size, [&](const CheckpointRow &row) {
				if (value_tables_.count(row.xtp_id) && InCheckpoint(row.begin_ts)) {
					uint64_t handle = 0;
					const auto value = OffRowRow(row.row, row.size, handle);
					Count(block, handle, value.Size(), true);
				}
			});
		}
	}
	close();
	values_.Add(std::move(blocks));
}

bool InMemoryScan::Ended(const RowVersion &version) const {
	return std::binary_search(ended_.begin(), ended_.end(), version);
}

std::vector<std::string> InMemoryScan::Unconverted() const {
	std::set<std::string> all;
	for (const auto &layout : layouts_) {
		all.insert(layout.second.Unconverted().begin(), layout.second.Unconverted().end());
	}
	return std::vector<std::string>(all.begin(), all.end());
}

//===----------------------------------------------------------------------===//
// Values stored off row
//===----------------------------------------------------------------------===//

const InMemoryValueReader::Held &InMemoryValueReader::Load(const InMemoryValueIndex::Block &block) {
	Held *slot = &held_[0];
	for (auto &held : held_) {
		if (held.block == &block) {
			held.used = ++clock_;
			return held;
		}
		if (held.used < slot->used) {
			slot = &held;
		}
	}
	slot->block = nullptr;
	slot->used = 0;
	slot->pieces.clear();
	auto keep = [&](uint32_t xtp_id, uint64_t handle, uint64_t offset, bool last, const uint8_t *data, size_t size) {
		if (scan_.value_tables_.count(xtp_id)) {
			slot->pieces.push_back({xtp_id, handle, offset, last, data, size});
		}
	};
	auto keep_row = [&](uint32_t xtp_id, const uint8_t *row, size_t size) {
		if (scan_.value_tables_.count(xtp_id)) {
			uint64_t handle = 0;
			const auto value = OffRowRow(row, size, handle);
			keep(xtp_id, handle, 0, true, value.Data(), value.Size());
		}
	};
	if (!block.file) {
		LogRecord record;
		const auto &log = scan_.logs_[block.log];
		if (!ReadLogRecordAt(*log.stream, scan_.runs_[block.log], log.block_header, block.lsn, slot->bytes, record)) {
			throw FormatError("backup: log record " + block.lsn.ToDecimal() + " is not found again");
		}
		ForEachInMemoryOp(record.bytes, record.length, RecordName(record), [&](const InMemoryOp &op) {
			if (op.kind == InMemoryOp::Kind::Large) {
				keep(op.xtp_id, op.handle, op.value_offset, op.last, op.data, op.size);
			} else if (op.kind == InMemoryOp::Kind::Insert) {
				keep_row(op.xtp_id, op.data, op.size);
			}
		});
	} else {
		slot->bytes.resize(block.size);
		ReadCheckpointChunks(*block.file, block.segment, block.offset, slot->bytes.data(), block.size);
		const ByteReader r(slot->bytes.data(), slot->bytes.size(), "a checkpoint file's chunks", block.offset);
		for (size_t at = 0; at < r.Size();) {
			const uint32_t total = r.U32(at);
			const uint32_t length = r.U32(at + 4);
			if (total < CHECKPOINT_CHUNK_HEADER) {
				r.Fail(at, "a chunk of " + std::to_string(total) + " bytes");
			}
			const uint8_t *chunk = r.Bytes(at + CHECKPOINT_CHUNK_HEADER, length);
			if (block.pieces) {
				ForEachCheckpointPiece(chunk, length, [&](const CheckpointPiece &p) {
					if (scan_.InCheckpoint(p.begin_ts)) {
						keep(p.xtp_id, p.handle, p.value_offset, p.last, p.data, p.size);
					}
				});
			} else {
				ForEachCheckpointRow(chunk, length, [&](const CheckpointRow &row) {
					if (scan_.InCheckpoint(row.begin_ts)) {
						keep_row(row.xtp_id, row.row, row.size);
					}
				});
			}
			at += total;
		}
	}
	std::stable_sort(slot->pieces.begin(), slot->pieces.end(),
					 [](const Piece &a, const Piece &b) { return a.handle < b.handle; });
	slot->block = &block;
	slot->used = ++clock_;
	return *slot;
}

void InMemoryValueReader::PiecesOf(const InMemoryValueIndex::Block &block, uint32_t xtp_id, uint64_t handle,
								   const std::function<void(const Piece &)> &visit) {
	const auto &pieces = Load(block).pieces;
	auto p = std::lower_bound(pieces.begin(), pieces.end(), handle,
							  [](const Piece &piece, uint64_t h) { return piece.handle < h; });
	for (; p != pieces.end() && p->handle == handle; ++p) {
		if (p->xtp_id == xtp_id) {
			visit(*p);
		}
	}
}

void InMemoryValueReader::Missing(uint32_t xtp_id, uint64_t handle) const {
	throw FormatError("backup: value " + std::to_string(handle) + " of In-Memory OLTP's off-row table " +
					  std::to_string(xtp_id) + " is not whole in the backup");
}

uint64_t InMemoryValueReader::Length(uint32_t xtp_id, uint64_t handle) {
	scan_.Values().Find(handle, found_);
	for (const auto *block : found_) {
		if (block->last == handle && block->closed) {
			return block->value_end;
		}
	}
	uint64_t length = 0;
	bool closed = false;
	for (const auto *block : found_) {
		if (block->last == handle) {
			continue;  // its last piece is not there
		}
		PiecesOf(*block, xtp_id, handle, [&](const Piece &piece) {
			if (piece.last) {
				length = piece.offset + piece.size;
				closed = true;
			}
		});
		if (closed) {
			return length;
		}
	}
	Missing(xtp_id, handle);
}

void InMemoryValueReader::Read(uint32_t xtp_id, uint64_t handle, std::string &out) {
	const uint64_t length = Length(xtp_id, handle);
	out.resize(static_cast<size_t>(length));
	uint64_t read = 0;
	for (const auto *block : found_) {
		PiecesOf(*block, xtp_id, handle, [&](const Piece &piece) {
			if (piece.offset > length || piece.size > length - piece.offset) {
				Missing(xtp_id, handle);
			}
			if (piece.size > 0) {
				std::memcpy(&out[static_cast<size_t>(piece.offset)], piece.data, piece.size);
			}
			read += piece.size;
		});
	}
	if (read != length) {
		Missing(xtp_id, handle);
	}
}

//===----------------------------------------------------------------------===//
// Rows
//===----------------------------------------------------------------------===//

std::vector<RowVersion> ReadCheckpointEnded(const ContainerFile &file) {
	std::vector<RowVersion> ended;
	CheckpointReader deltas(file, CheckpointKind::DELTA);
	CheckpointDelta delta;
	while (deltas.NextDelta(delta)) {
		ended.emplace_back(delta.begin_ts, delta.seq);
	}
	std::sort(ended.begin(), ended.end());
	return ended;
}

InMemoryUnitReader::InMemoryUnitReader(const InMemoryScan &scan, size_t unit)
	: InMemoryUnitReader(scan, unit, InMemoryKeep(), false) {}

InMemoryUnitReader::InMemoryUnitReader(const InMemoryScan &scan, size_t unit, InMemoryKeep keep, bool every)
	: scan_(scan), keep_(std::move(keep)), every_(every) {
	if (unit >= scan.data_.size()) {
		log_ = &scan.logs_[scan.changing_[unit - scan.data_.size()]];
		cursor_.reset(new LogTailCursor(*log_->tail));
		return;
	}
	if (!every_) {
		ended_ = ReadCheckpointEnded(*scan.data_[unit].delta);
	}
	entry_ = scan.data_[unit].entry;
	file_.reset(new CheckpointReader(*scan.data_[unit].file, CheckpointKind::DATA));
}

InMemoryUnitReader::~InMemoryUnitReader() = default;

uint64_t InMemoryUnitReader::HeldBytes() const {
	return ended_.capacity() * sizeof(RowVersion) + record_rows_.capacity() * sizeof(InMemoryRow) +
		   (cursor_ ? LOG_CURSOR_BYTES : file_->HeldBytes());
}

bool InMemoryUnitReader::Next(size_t most, std::vector<InMemoryRow> &rows) {
	rows.clear();
	return file_ ? NextOfFile(most, rows) : NextOfLog(most, rows);
}

bool InMemoryUnitReader::NextOfFile(size_t most, std::vector<InMemoryRow> &rows) {
	while (true) {
		if (!in_segment_) {
			scan_.poll_();
			if (!file_->NextSegment()) {
				return false;
			}
			in_segment_ = true;
		}
		CheckpointRow row;
		while (rows.size() < most) {
			if (!file_->NextRowInSegment(row)) {
				in_segment_ = false;
				break;
			}
			const auto layout = scan_.layouts_.find(row.xtp_id);
			const RowVersion version(row.begin_ts, row.seq);
			if (layout == scan_.layouts_.end() || !scan_.InCheckpoint(row.begin_ts) ||
				(!every_ && (std::binary_search(ended_.begin(), ended_.end(), version) || scan_.Ended(version)))) {
				continue;
			}
			if (keep_) {
				// What an InMemoryStep leaves a file unread by.
				if (row.begin_ts <= entry_->lower_ts || row.begin_ts > entry_->upper_ts) {
					throw FormatError("In-Memory OLTP checkpoint file " + entry_->guid + " holds a row of timestamp " +
									  std::to_string(row.begin_ts) + ", outside the ones its root gives it (" +
									  std::to_string(entry_->lower_ts) + ", " + std::to_string(entry_->upper_ts) + "]");
				}
				if (!keep_(row.xtp_id, version)) {
					continue;
				}
			}
			rows.emplace_back(layout->second, version, row.row, row.size);
		}
		if (!rows.empty()) {
			return true;
		}
	}
}

bool InMemoryUnitReader::NextOfLog(size_t most, std::vector<InMemoryRow> &rows) {
	while (next_ >= record_rows_.size()) {
		LogRecord record;
		if (!cursor_->Next(record) || log_->last <= record.lsn) {
			return false;
		}
		if (++records_ % POLL_RECORDS == 0) {
			scan_.poll_();
		}
		record_rows_.clear();
		next_ = 0;
		if (record.op != log_op::HK || !(log_->from <= record.lsn)) {
			continue;
		}
		const std::string where = RecordName(record);
		const uint64_t ts = InMemoryCommitTs(record.bytes, record.length, where);
		if (!scan_.tables_->Applies(ts)) {
			continue;
		}
		ForEachInMemoryOp(record.bytes, record.length, where, [&](const InMemoryOp &op) {
			const auto layout =
				op.kind == InMemoryOp::Kind::Insert ? scan_.layouts_.find(op.xtp_id) : scan_.layouts_.end();
			const RowVersion version(op.commit_ts, op.seq);
			if (layout != scan_.layouts_.end() && (every_ || !scan_.Ended(version)) &&
				(!keep_ || keep_(op.xtp_id, version))) {
				record_rows_.emplace_back(layout->second, version, op.data, op.size);
			}
		});
	}
	const size_t take = std::min(most, record_rows_.size() - next_);
	rows.assign(record_rows_.begin() + static_cast<std::ptrdiff_t>(next_),
				record_rows_.begin() + static_cast<std::ptrdiff_t>(next_ + take));
	next_ += take;
	return true;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
