// Fuzz harness: a memory-optimized table's bytes in a backup (spec 101 part 2 step B), DuckDB-free. The first byte
// picks what the rest is: a LOP_HK record of the log (ForEachInMemoryOp), a DATA file's chunk of rows, a LARGE DATA
// file's of pieces, a table's description (ParseTableDescription) and a row read through it as its own columns, or a
// value converted between two types (InMemoryConversion), or a checkpoint file in clear or under a DEK
// (CheckpointFile). Checked beyond "no crash": what an operation, a row or a piece points at lies inside the input,
// and a value is the same twice. A refusal is a FormatError. The input sits in a buffer of its own size, so ASan sees
// a read past it. Seeds (fuzz/corpus/backup_in_memory): the in_memory_alter fixture's; file_*, made of its rows and
// pieces.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "backup/backup_bytes.hpp"
#include "backup/backup_checkpoint.hpp"
#include "backup/backup_crypto.hpp"
#include "backup/backup_in_memory.hpp"

using namespace duckdb::mssql::backup;

namespace {

constexpr int32_t COLLATION = 872468488;

void Require(bool ok) {
	if (!ok) {
		__builtin_trap();
	}
}

void Inside(const std::vector<uint8_t> &input, const uint8_t *data, size_t size) {
	if (data && size > 0) {
		Require(data >= input.data() && size <= input.size() &&
				static_cast<size_t>(data - input.data()) <= input.size() - size);
	}
}

//! What a table's columns are read as when nothing altered them.
bool TypeOf(const CheckpointColumn &column, InMemoryType &out) {
	return InMemoryType::OfCheckpoint(column, out);
}

struct CatalogType {
	uint8_t xtype;
	uint8_t precision;
	uint8_t scale;
	int16_t length;
};

const CatalogType CATALOG[] = {{104, 1, 0, 1},	{48, 3, 0, 1},	  {52, 5, 0, 2},   {56, 10, 0, 4},	{127, 19, 0, 8},
							   {106, 9, 2, 5},	{106, 38, 9, 17}, {60, 19, 4, 8},  {122, 10, 4, 4}, {62, 53, 0, 8},
							   {59, 24, 0, 4},	{40, 10, 0, 3},	  {61, 23, 3, 8},  {42, 27, 7, 8},	{42, 19, 0, 6},
							   {58, 16, 0, 4},	{41, 16, 7, 5},	  {36, 0, 0, 16},  {167, 0, 0, 5},	{167, 0, 0, -1},
							   {231, 0, 0, 10}, {231, 0, 0, -1},  {175, 0, 0, 20}, {239, 0, 0, 40}, {165, 0, 0, 7},
							   {165, 0, 0, -1}, {173, 0, 0, 16}};
const char *const CHECKPOINT[] = {
	"HkBit",	  "HkTinyInt",		"HkSmallInt", "HkInt",	  "HkBigInt",	"HkSmallMoney", "HkMoney",
	"HkNumeric",  "HkLargeNumeric", "HkFloat",	  "HkDouble", "HkDate",		"HkTime",		"HkSmallDateTime",
	"HkDateTime", "HkDateTime2",	"HkGuid",	  "HkChar",	  "HkVarChar",	"HkMaxVarChar", "HkWChar",
	"HkVarWChar", "HkMaxVarWChar",	"HkBin",	  "HkVarBin", "HkMaxVarBin"};

void Convert(const uint8_t *data, size_t size) {
	if (size < 3) {
		return;
	}
	CheckpointColumn column;
	column.type = CHECKPOINT[data[0] % (sizeof(CHECKPOINT) / sizeof(*CHECKPOINT))];
	column.precision = column.type == "HkLargeNumeric" ? 38 : 18;
	column.scale = data[2] % 8;
	column.max_length = 40;
	column.collation = COLLATION;
	const auto &t = CATALOG[data[1] % (sizeof(CATALOG) / sizeof(*CATALOG))];
	InMemoryType from, to;
	Require(InMemoryType::OfCheckpoint(column, from));
	Require(InMemoryType::OfCatalog(t.xtype, t.precision, t.scale, t.length, COLLATION, to));
	const std::vector<uint8_t> value(data + 3, data + size);
	const InMemoryConversion conversion(from, to);
	std::string scratch[2];
	const uint8_t *out[2] = {nullptr, nullptr};
	uint32_t length[2] = {0, 0};
	const bool first = conversion.Convert(value.data(), value.size(), scratch[0], out[0], length[0]);
	Require(first == conversion.Convert(value.data(), value.size(), scratch[1], out[1], length[1]));
	if (first) {
		Require(std::string(reinterpret_cast<const char *>(out[0]), length[0]) ==
				std::string(reinterpret_cast<const char *>(out[1]), length[1]));
		Require(!to.Fixed() || length[0] == to.width);
	}
}

//! u16 the description's length, the description, a row.
void Row(const std::vector<uint8_t> &input) {
	const ByteReader r(input.data(), input.size(), "the input");
	const uint16_t length = r.U16(0);
	CheckpointTable table;
	ParseTableDescription(std::string(reinterpret_cast<const char *>(r.Bytes(2, length)), length), table);
	std::vector<InMemoryColumn> columns;
	for (const auto &column : table.columns) {
		InMemoryColumn c;
		c.column_id = column.column_id;
		c.name = column.name;
		if (!TypeOf(column, c.type)) {
			return;
		}
		columns.push_back(c);
	}
	const InMemoryRowLayout layout({&table}, 0, columns);
	const std::vector<uint8_t> row(input.begin() + 2 + length, input.end());
	std::string scratch;
	for (size_t i = 0; i < columns.size(); i++) {
		try {
			layout.Value(row.data(), row.size(), i, scratch);
		} catch (FormatError &) {
		}
	}
}

static volatile size_t g_sink = 0;

//! Its first and last byte read.
void Touch(const uint8_t *data, size_t size) {
	if (size > 0) {
		g_sink = g_sink + data[0] + data[size - 1];
	}
}

bool NextChunk(CheckpointReader &reader, const uint8_t *&data, size_t &size) {
	try {
		return reader.NextChunk(data, size);
	} catch (FormatError &) {
		return false;
	}
}

//! A checkpoint file: a byte of its kind (bits 0 - 1) and whether it is under the DEK (bit 2), the first 512 bytes of
//! its 4096-byte header block, its segments. The DEK is AES-256, its bytes 0 - 31.
void CheckpointFile(const std::vector<uint8_t> &input) {
	constexpr size_t HEAD = 512;
	if (input.size() < 1 + HEAD) {
		return;
	}
	std::vector<uint8_t> bytes(input.begin() + 1, input.begin() + 1 + HEAD);
	bytes.resize(4096);
	bytes.insert(bytes.end(), input.begin() + 1 + HEAD, input.end());
	const MemoryAccess stream("the input", bytes.data(), bytes.size());
	ContainerFile file;
	file.path = "the file";
	file.size = bytes.size();
	ContainerPiece piece;
	piece.length = bytes.size();
	piece.stream = &stream;
	file.pieces.push_back(piece);
	ReadCheckpointSeal(file);
	if (input[0] & 4) {
		auto key = std::make_shared<ContentKey>();
		key->key = SecretBytes(32);
		for (uint8_t i = 0; i < 32; i++) {
			key->key.data()[i] = i;
		}
		file.key = std::move(key);
	}
	const auto kind = static_cast<CheckpointKind>(1 + (input[0] & 3));
	// Each chunk read alone is the chunk its segment gives: never refused, which is outside what is caught.
	{
		CheckpointReader reader(file, kind);
		const uint8_t *data = nullptr;
		size_t size = 0;
		while (NextChunk(reader, data, size)) {
			std::vector<uint8_t> alone(CHECKPOINT_CHUNK_HEADER + size);
			try {
				ReadCheckpointChunks(file, reader.SegmentOffset(), reader.ChunkOffset(), alone.data(), alone.size());
			} catch (FormatError &) {
				Require(false);
			}
			Require(std::memcmp(alone.data() + CHECKPOINT_CHUNK_HEADER, data, size) == 0);
			if (kind == CheckpointKind::LARGE_DATA) {
				try {
					ForEachCheckpointPiece(data, size,
										   [&](const CheckpointPiece &piece) { Touch(piece.data, piece.size); });
				} catch (FormatError &) {
				}
			}
		}
	}
	CheckpointReader reader(file, kind);
	if (kind == CheckpointKind::DELTA) {
		CheckpointDelta delta;
		while (reader.NextDelta(delta)) {
			g_sink = g_sink + delta.seq;
		}
	} else if (kind != CheckpointKind::LARGE_DATA) {
		CheckpointRow row;
		while (reader.NextRow(row)) {
			Touch(row.row, row.size);
		}
	}
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 1) {
		return 0;
	}
	const std::vector<uint8_t> input(data + 1, data + size);
	try {
		switch (data[0] % 6) {
		case 0:
			ForEachInMemoryOp(input.data(), input.size(), "the record",
							  [&](const InMemoryOp &op) { Inside(input, op.data, op.size); });
			break;
		case 1:
			ForEachCheckpointRow(input.data(), input.size(),
								 [&](const CheckpointRow &row) { Inside(input, row.row, row.size); });
			break;
		case 2:
			ForEachCheckpointPiece(input.data(), input.size(),
								   [&](const CheckpointPiece &piece) { Inside(input, piece.data, piece.size); });
			break;
		case 3:
			Row(input);
			break;
		case 5:
			CheckpointFile(input);
			break;
		default:
			Convert(input.data(), input.size());
			break;
		}
	} catch (FormatError &) {
	}
	return 0;
}
