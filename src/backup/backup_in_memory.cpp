#include "backup/backup_in_memory.hpp"

#include "backup/backup_bytes.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

//===----------------------------------------------------------------------===//
// LOP_HK (spec 101 E5, measured on 2022)
//===----------------------------------------------------------------------===//

static constexpr size_t HK_OPS_LENGTH_AT = 40;	// u32, counted from HK_COMMIT_TS_AT
static constexpr size_t HK_COMMIT_TS_AT = 44;
static constexpr size_t HK_OPS_AT = 62;
static constexpr uint8_t OP_BEGIN = 0x01;
static constexpr uint8_t OP_COMMIT = 0x02;
static constexpr uint8_t OP_INSERT = 0x03;
static constexpr uint8_t OP_DELETE = 0x04;
static constexpr uint8_t OP_UPDATE = 0x05;
static constexpr uint8_t OP_SEGMENT = 0x11;	 // the engine's own: no change of a table
static constexpr uint8_t OP_LARGE = 0x16;
static constexpr size_t BEGIN_BYTES = 16;
static constexpr uint16_t HANDLE_BYTES = 8;

uint64_t InMemoryCommitTs(const uint8_t *record, size_t size, const std::string &where) {
	if (size < HK_OPS_AT) {
		throw FormatError(where + ": a LOP_HK record of " + std::to_string(size) + " bytes, shorter than its header");
	}
	return ByteReader(record, size, "a LOP_HK record").U64(HK_COMMIT_TS_AT);
}

void ForEachInMemoryOp(const uint8_t *record, size_t size, const std::string &where,
					   const std::function<void(const InMemoryOp &)> &visit) {
	const uint64_t commit_ts = InMemoryCommitTs(record, size, where);
	const uint64_t end = HK_COMMIT_TS_AT + ByteReader(record, size, "a LOP_HK record").U32(HK_OPS_LENGTH_AT);
	if (end < HK_OPS_AT || end > size) {
		throw FormatError(where + ": a LOP_HK record of " + std::to_string(size) + " bytes whose operations end at " +
						  std::to_string(end));
	}
	// Bounded by the operations' end: what follows it in the record is not theirs.
	ByteReader r(record, static_cast<size_t>(end), "a LOP_HK record");
	size_t at = HK_OPS_AT;
	auto ended = [&](InMemoryOp &op) {
		op.kind = InMemoryOp::Kind::End;
		op.xtp_id = r.U32(at);
		op.old_begin_ts = r.U64(at + 4);
		op.old_seq = r.U32(at + 12);
		at += 18;
		return static_cast<size_t>(r.U16(at - 2));	// the old row's key, after what else the operation says
	};
	while (at < end) {
		const uint8_t code = r.U8(at);
		at++;
		InMemoryOp op;
		op.commit_ts = commit_ts;
		switch (code) {
		case OP_BEGIN:
			r.Require(at, BEGIN_BYTES);
			at += BEGIN_BYTES;
			continue;
		case OP_SEGMENT:
			return;
		case OP_COMMIT:
			visit(op);
			continue;
		case OP_INSERT:
			op.kind = InMemoryOp::Kind::Insert;
			op.xtp_id = r.U32(at);
			op.seq = r.U32(at + 4);
			op.size = r.U16(at + 8);
			op.data = r.Bytes(at + 10, op.size);
			at += 10 + op.size;
			break;
		case OP_DELETE: {
			const size_t key = ended(op);
			r.Require(at, key);
			at += key;
			break;
		}
		case OP_UPDATE: {
			const size_t key = ended(op);
			visit(op);
			op.kind = InMemoryOp::Kind::Insert;
			op.seq = r.U32(at);
			op.size = r.U16(at + 4);
			r.Require(at + 6, key);
			op.data = r.Bytes(at + 6 + key, op.size);
			at += 6 + key + op.size;
			break;
		}
		case OP_LARGE: {
			op.kind = InMemoryOp::Kind::Large;
			op.xtp_id = r.U32(at);
			op.value_offset = r.U32(at + 4);
			op.last = r.U16(at + 8) != 0;
			const uint16_t key = r.U16(at + 10);
			const uint16_t head = r.U16(at + 12);
			op.size = r.U16(at + 14);
			if (key != HANDLE_BYTES) {
				throw FormatError(where + ": a LOP_HK value's key of " + std::to_string(key) + " bytes, not 8");
			}
			op.handle = r.U64(at + 16);
			const size_t data_at = at + 24 + head;
			op.data = r.Bytes(data_at, op.size);
			at = data_at + op.size;
			break;
		}
		default:
			throw FormatError(where + ": a LOP_HK operation of code " + std::to_string(code) + " at byte " +
							  std::to_string(at - 1) + ", not known");
		}
		visit(op);
	}
}

//===----------------------------------------------------------------------===//
// Rows
//===----------------------------------------------------------------------===//

static const CheckpointColumn *FindColumn(const CheckpointTable &table, int32_t column_id) {
	for (const auto &column : table.columns) {
		if (column.column_id == column_id) {
			return &column;
		}
	}
	return nullptr;
}

InMemoryRowLayout::InMemoryRowLayout(const std::vector<const CheckpointTable *> &versions, size_t version,
									 const std::vector<InMemoryColumn> &columns)
	: table_(versions[version]->schema + "." + versions[version]->name) {
	const CheckpointTable &own = *versions[version];
	auto type_of = [this](const CheckpointColumn &column) {
		InMemoryType type;
		if (!InMemoryType::OfCheckpoint(column, type)) {
			throw FormatError("memory-optimized table " + table_ + ": column " + column.name + " is of the type " +
							  column.type + "(" + std::to_string(column.precision) + ", " +
							  std::to_string(column.scale) + "), not known");
		}
		return type;
	};
	// Every column of the version, then those read.
	struct Slot {
		uint32_t width = 0;
		uint32_t at = 0;
		int32_t null_bit = -1;
		InMemoryType type;
	};
	std::vector<Slot> slots(own.columns.size());
	int32_t null_bits = 0;
	uint32_t variable = 0;
	for (size_t i = 0; i < slots.size(); i++) {
		const auto &column = own.columns[i];
		slots[i].type = type_of(column);
		slots[i].width = column.off_row_table_id != 0 ? 8 : slots[i].type.width;
		slots[i].null_bit = column.nullable ? null_bits++ : -1;
		if (slots[i].width == 0) {
			slots[i].at = variable++;
		}
	}
	// Widest first, in column order within a width: every one is then aligned.
	uint32_t at = 0;
	for (const uint32_t width : {16, 8, 4, 2, 1}) {
		for (auto &slot : slots) {
			if (slot.width == width) {
				slot.at = at;
				at += width;
			}
		}
	}
	null_bits_at_ = at;
	at += static_cast<uint32_t>(null_bits + 7) / 8;
	if (variable > 0) {
		at += at % 2;
		ends_at_ = at;
		at += 2 * (variable + 1);
	}
	fixed_size_ = at;

	for (const auto &column : columns) {
		Field f;
		f.name = column.name;
		// The version that first has the column, from this one on: the rows' own, or the one that added it.
		size_t first = version;
		const CheckpointColumn *found = FindColumn(own, column.column_id);
		while (!found && first > 0) {
			found = FindColumn(*versions[--first], column.column_id);
		}
		if (!found) {
			fields_.push_back(std::move(f));
			continue;
		}
		InMemoryType type = type_of(*found);
		auto step = [&](const InMemoryType &to) {
			f.steps.emplace_back(type, to);
			if (!f.steps.back().Known() && (unconverted_.empty() || unconverted_.back() != column.name)) {
				unconverted_.push_back(column.name);
			}
			type = to;
		};
		for (size_t later = first; later > 0; later--) {
			const auto *next = FindColumn(*versions[later - 1], column.column_id);
			// The first step takes the value out of its slot, whatever the types.
			if (next && !(type.Record() == type_of(*next).Record())) {
				step(type_of(*next).Record());
			}
		}
		if (f.steps.empty() || !(type == column.type)) {
			step(column.type);
		}
		if (first == version) {
			const auto &slot = slots[static_cast<size_t>(found - own.columns.data())];
			f.place = slot.width == 0 ? Place::Variable : found->off_row_table_id != 0 ? Place::OffRow : Place::Fixed;
			f.at = slot.at;
			f.width = slot.width;
			f.null_bit = slot.null_bit;
			f.off_row_table_id = found->off_row_table_id;
		} else if (found->has_default) {
			const std::string &value = found->default_value;
			const auto slot = type_of(*found);
			const size_t size = slot.Fixed() ? slot.width : value.size();
			std::string scratch;
			const uint8_t *data = nullptr;
			uint32_t length = 0;
			if (size <= value.size() &&
				Convert(f.steps, reinterpret_cast<const uint8_t *>(value.data()), size, scratch, data, length)) {
				f.constant_null = false;
				f.constant.assign(reinterpret_cast<const char *>(data), length);
			} else {
				unconverted_.push_back(column.name + "'s default");
			}
		}
		fields_.push_back(std::move(f));
	}
}

bool InMemoryRowLayout::Convert(const std::vector<InMemoryConversion> &steps, const uint8_t *value, size_t size,
								std::string &scratch, const uint8_t *&data, uint32_t &out_size) {
	if (!steps[0].Convert(value, size, scratch, data, out_size)) {
		return false;
	}
	for (size_t i = 1; i < steps.size(); i++) {
		std::string made;
		const uint8_t *from = data;
		if (!steps[i].Convert(from, out_size, made, data, out_size)) {
			return false;
		}
		if (data != from) {
			scratch.swap(made);
			data = reinterpret_cast<const uint8_t *>(scratch.data());
		}
	}
	return true;
}

InMemoryValue InMemoryRowLayout::Value(const uint8_t *row, size_t size, size_t column, std::string &scratch) const {
	const Field &f = fields_[column];
	InMemoryValue v;
	if (f.place == Place::Constant) {
		if (!f.constant_null) {
			v.state = InMemoryValue::State::Value;
			v.data = reinterpret_cast<const uint8_t *>(f.constant.data());
			v.size = static_cast<uint32_t>(f.constant.size());
		}
		return v;
	}
	auto unfit = [&](const std::string &why) {
		return FormatError("memory-optimized table " + table_ + ": column " + f.name + " of a row of " +
						   std::to_string(size) + " bytes " + why);
	};
	if (size < fixed_size_) {
		throw unfit("does not fit it: its fixed part is " + std::to_string(fixed_size_));
	}
	// The slot of a NULL holds whatever it held: never read.
	if (f.null_bit >= 0 && (row[null_bits_at_ + f.null_bit / 8] >> (f.null_bit % 8) & 1) != 0) {
		return v;
	}
	const ByteReader r(row, size, "a memory-optimized row");
	const uint8_t *data = row + f.at;
	size_t bytes = f.width;
	if (f.place == Place::OffRow) {
		v.state = InMemoryValue::State::OffRow;
		v.off_row_table_id = f.off_row_table_id;
		v.handle = r.U64(f.at);
		return v;
	}
	if (f.place == Place::Variable) {
		const uint16_t from = r.U16(ends_at_ + 2 * f.at);
		const uint16_t to = r.U16(ends_at_ + 2 * (f.at + 1));
		if (from < fixed_size_ || to < from || to > size) {
			throw unfit("lies at " + std::to_string(from) + " to " + std::to_string(to) + ", outside its values");
		}
		data = row + from;
		bytes = to - from;
	}
	v.state = Convert(f.steps, data, bytes, scratch, v.data, v.size) ? InMemoryValue::State::Value
																	 : InMemoryValue::State::Unread;
	return v;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
