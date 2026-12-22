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
//! The off-row table whose values lie in LARGE DATA files (a MAX type's); another's are rows of DATA files.
static constexpr uint32_t LARGE_SCHEMA = 3;
//! A row of such another: u64 the handle, u32 the value's length, u32 0, the value.
static constexpr size_t OFF_ROW_VALUE_AT = 16;

static std::string RecordName(const LogRecord &record) {
	return "backup: log record " + record.lsn.ToDecimal();
}

//===----------------------------------------------------------------------===//
// The tables: the checkpoint's root, and what the tail did to them
//===----------------------------------------------------------------------===//

//! What one transaction of the tail did that matters to the tables.
struct InMemoryTables::Transaction {
	uint64_t ts = 0;
	struct Description {
		uint32_t xtp_id = 0;
		size_t whole = 0;
		std::string text;
	};
	std::vector<Description> made;
	std::map<uint32_t, std::map<uint32_t, std::string>> pieces;	 // of the descriptions, by table id
	std::set<uint64_t> ended;									 // the created TS of the tables' rows it ended
	std::set<uint32_t> changed;
	std::set<uint32_t> inserted;
};

//! Every record of the log before LastLSN.
static void ForEachRecord(const InMemoryLog &log, const InMemoryPoll &poll,
						  const std::function<void(const LogRecord &)> &visit) {
	LogTailCursor cursor(*log.tail);
	LogRecord record;
	for (uint32_t n = 1; cursor.Next(record) && !(log.last <= record.lsn); n++) {
		if (n % POLL_RECORDS == 0) {
			poll();
		}
		visit(record);
	}
}

InMemoryTables::InMemoryTables(ContainerFiles files, const std::string &root, const InMemoryLog &log,
							   const InMemoryPoll &poll)
	: files_(std::move(files)), root_(ReadCheckpointRoot(files_, root)) {
	// A transaction's records come before its commit; one the log does not commit is not applied.
	std::map<uint64_t, Transaction> open;
	ForEachRecord(log, poll, [&](const LogRecord &record) {
		if (record.op == log_op::COMMIT_XACT) {
			auto t = open.find(record.transaction);
			if (t != open.end()) {
				Apply(t->second);
				open.erase(t);
			}
			return;
		}
		if (record.op != log_op::HK) {
			return;
		}
		const std::string where = RecordName(record);
		const uint64_t ts = InMemoryCommitTs(record.bytes, record.length, where);
		if (ts <= root_.upper_ts) {
			return;
		}
		Transaction &t = open[record.transaction];
		t.ts = ts;
		ForEachInMemoryOp(record.bytes, record.length, where, [&](const InMemoryOp &op) {
			if (op.kind == InMemoryOp::Kind::Commit) {
				return;
			}
			t.changed.insert(op.xtp_id);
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
	for (const auto &t : open) {
		uncommitted_.insert(t.second.ts);
	}
}

void InMemoryTables::Apply(const Transaction &t) {
	changed_.insert(t.changed.begin(), t.changed.end());
	if (t.made.empty() && t.ended.empty()) {
		return;
	}
	// The current versions it ended: an ALTER ends one and makes another of the same object, a DROP ends one alone.
	// The off-row tables a version came with end beside it, under the same TS; they are of no object.
	std::vector<size_t> ended;
	for (size_t i = 0; i < root_.tables.size(); i++) {
		const auto &table = root_.tables[i];
		if (table.fixed_schema == 0 && table.dropped == CHECKPOINT_NONE && table.next == XTP_NO_TABLE &&
			t.ended.count(table.created_ts)) {
			ended.push_back(i);
			root_.tables[i].dropped = t.ts;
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
			auto &old = root_.tables[i];
			// One that rewrote the rows inserted them all under the new id: the old version's are gone. One that did
			// not leaves them, and none inserted is one that did not, or a table with no rows.
			if (table.fixed_schema == 0 && old.object_id == table.object_id && t.inserted.count(table.xtp_id) == 0) {
				old.dropped = CHECKPOINT_NONE;
				old.next = table.xtp_id;
				table.previous = old.xtp_id;
			}
		}
		root_.tables.push_back(std::move(table));
	}
}

bool InMemoryTables::TailChanges(const std::set<uint32_t> &xtp_ids) const {
	return std::any_of(xtp_ids.begin(), xtp_ids.end(), [this](uint32_t id) { return changed_.count(id) != 0; });
}

bool InMemoryTables::Dropped(int32_t object_id) const {
	return Versions(object_id).empty() &&
		   std::any_of(root_.tables.begin(), root_.tables.end(),
					   [&](const CheckpointTable &t) { return t.fixed_schema == 0 && t.object_id == object_id; });
}

uint64_t InMemoryTables::MemoryBytes() const {
	uint64_t bytes = sizeof(*this) + (uncommitted_.size() + changed_.size()) * 48;
	for (const auto &entry : files_) {
		const auto &file = entry.second;
		bytes += sizeof(file) + file.path.capacity() + file.pieces.capacity() * sizeof(ContainerPiece);
	}
	for (const auto &entry : root_.files) {
		bytes += sizeof(entry) + entry.guid.capacity() + entry.partner.capacity();
	}
	for (const auto &table : root_.tables) {
		bytes += sizeof(table) + table.name.capacity() + table.schema.capacity();
		for (const auto &column : table.columns) {
			bytes += sizeof(column) + column.name.capacity() + column.type.capacity() + column.default_value.capacity();
		}
	}
	return bytes;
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
						   std::vector<InMemoryColumn> columns, const InMemoryLog &log, InMemoryPoll poll,
						   const std::function<void(uint64_t)> &hold)
	: tables_(std::move(tables)), columns_(std::move(columns)), log_(log), poll_(std::move(poll)) {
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
	bool large = false;
	bool rows = false;
	for (const auto &table : tables_->Root().tables) {
		if (value_tables_.count(table.xtp_id)) {
			large = large || table.fixed_schema == LARGE_SCHEMA;
			rows = rows || table.fixed_schema != LARGE_SCHEMA;
		}
	}
	ids.insert(value_tables_.begin(), value_tables_.end());
	if (tables_->TailChanges(ids)) {
		std::vector<InMemoryValueIndex::Block> blocks;
		ReadTail(blocks);
		values_.Add(std::move(blocks));
		tail_ = true;
		hold(ended_.capacity() * sizeof(RowVersion) + runs_.MemoryBytes() + values_.MemoryBytes());
	}

	auto carried = [this](const std::string &guid) {
		const auto *file = FindCheckpointFile(tables_->Files(), guid);
		if (!file) {
			throw FormatError("the In-Memory OLTP checkpoint names file " + guid + ", which the backup does not carry");
		}
		return file;
	};
	std::vector<const CheckpointFileEntry *> indexed;
	for (const auto &entry : tables_->Root().files) {
		if (entry.to != CHECKPOINT_NONE) {
			continue;
		}
		if (entry.kind == CheckpointKind::DATA) {
			DataFile file;
			file.file = carried(entry.guid);
			file.delta = carried(entry.partner);
			data_.push_back(file);
		}
		if ((entry.kind == CheckpointKind::DATA && rows) || (entry.kind == CheckpointKind::LARGE_DATA && large)) {
			indexed.push_back(&entry);
		}
	}
	std::vector<std::exception_ptr> errors(indexed.size());
	std::vector<std::function<void()>> jobs;
	for (size_t i = 0; i < indexed.size(); i++) {
		jobs.push_back([this, i, &indexed, &errors]() {
			try {
				IndexFile(*indexed[i]);
			} catch (...) {
				errors[i] = std::current_exception();
			}
		});
	}
	RunSideBySide(jobs);
	for (const auto &error : errors) {
		if (error) {
			std::rethrow_exception(error);
		}
	}
	values_.Seal();
	hold(ended_.capacity() * sizeof(RowVersion) + runs_.MemoryBytes() + values_.MemoryBytes());
}

void InMemoryScan::ReadTail(std::vector<InMemoryValueIndex::Block> &blocks) {
	LogTailCursor cursor(*log_.tail);
	LogRecord record;
	for (uint32_t n = 1; cursor.Next(record) && !(log_.last <= record.lsn); n++) {
		if (n % POLL_RECORDS == 0) {
			poll_();
		}
		if (record.op != log_op::HK) {
			continue;
		}
		const std::string where = RecordName(record);
		if (!tables_->Applies(InMemoryCommitTs(record.bytes, record.length, where))) {
			continue;
		}
		InMemoryValueIndex::Block block;
		block.lsn = record.lsn;
		block.size = record.length;
		ForEachInMemoryOp(record.bytes, record.length, where, [&](const InMemoryOp &op) {
			if (op.kind == InMemoryOp::Kind::End && layouts_.count(op.xtp_id)) {
				ended_.emplace_back(op.old_begin_ts, op.old_seq);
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
	std::sort(ended_.begin(), ended_.end());
	runs_ = cursor.Runs();
}

void InMemoryScan::IndexFile(const CheckpointFileEntry &entry) {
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
		if (!ReadLogRecordAt(*scan_.log_.stream, scan_.runs_, scan_.log_.block_header, block.lsn, slot->bytes,
							 record)) {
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
	scan_.values_.Find(handle, found_);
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

InMemoryUnitReader::InMemoryUnitReader(const InMemoryScan &scan, size_t unit) : scan_(scan) {
	if (unit >= scan.data_.size()) {
		cursor_.reset(new LogTailCursor(*scan.log_.tail));
		return;
	}
	CheckpointReader deltas(*scan.data_[unit].delta, CheckpointKind::DELTA);
	CheckpointDelta delta;
	while (deltas.NextDelta(delta)) {
		ended_.emplace_back(delta.begin_ts, delta.seq);
	}
	std::sort(ended_.begin(), ended_.end());
	file_.reset(new CheckpointReader(*scan.data_[unit].file, CheckpointKind::DATA));
}

InMemoryUnitReader::~InMemoryUnitReader() = default;

uint64_t InMemoryUnitReader::HeldBytes() const {
	return ended_.capacity() * sizeof(RowVersion) + record_rows_.capacity() * sizeof(InMemoryRow) +
		   (cursor_ ? LOG_CURSOR_BYTES : file_->HeldBytes());
}

bool InMemoryUnitReader::Next(size_t most, std::vector<InMemoryRow> &rows) {
	rows.clear();
	return file_ ? NextOfFile(most, rows) : NextOfTail(most, rows);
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
				std::binary_search(ended_.begin(), ended_.end(), version) || scan_.Ended(version)) {
				continue;
			}
			rows.emplace_back(layout->second, version, row.row, row.size);
		}
		if (!rows.empty()) {
			return true;
		}
	}
}

bool InMemoryUnitReader::NextOfTail(size_t most, std::vector<InMemoryRow> &rows) {
	while (next_ >= record_rows_.size()) {
		LogRecord record;
		if (!cursor_->Next(record) || scan_.log_.last <= record.lsn) {
			return false;
		}
		if (++records_ % POLL_RECORDS == 0) {
			scan_.poll_();
		}
		record_rows_.clear();
		next_ = 0;
		if (record.op != log_op::HK) {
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
			if (layout != scan_.layouts_.end() && !scan_.Ended(version)) {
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
