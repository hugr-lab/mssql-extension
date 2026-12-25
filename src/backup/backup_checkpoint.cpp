#include "backup/backup_checkpoint.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <utility>

#include "backup/backup_bytes.hpp"

namespace duckdb {
namespace mssql {
namespace backup {

// Measured on 2022 and 2025 (spec 101 E4, E5).
static constexpr size_t HEADER_BLOCK = 4096;
static constexpr size_t HEADER_TAG_AT = 40;	 // "CKPT"
static constexpr size_t HEADER_KIND_AT = 48;
static constexpr uint16_t MAGIC_2022 = 0x0d;
static constexpr uint16_t MAGIC_2025 = 0x0e;
static constexpr size_t SEGMENT_HEADER = 32;
static constexpr size_t SEGMENT_BYTES_AT = 4;
static constexpr size_t SEGMENT_CHUNKS_AT = 24;
static constexpr size_t SEGMENT_SEALED_AT = 28;	 // 0 in clear, 1 or 2 under TDE
// The DEK a TDE database's file names in its header block, as an MSTL block does: u32 20, the certificate's thumbprint,
// u32 the wrapped key's bytes, the key (2022 and 2025 measured).
static constexpr size_t HEADER_DEK_AT = 0x66;
static constexpr size_t WRAPPED_MAX = 1024;
static constexpr uint32_t SEGMENT_MAX = 64U << 20;	// 256 KB measured: a bound on what a damaged header allocates
static constexpr size_t ROW_HEADER = 20;
static constexpr size_t PIECE_HEADER = 30;
static constexpr size_t DELTA_BYTES = 20;

// The engine's own tables in the root.
static constexpr uint32_t ROOT_TABLES = 0;
static constexpr uint32_t ROOT_TABLE_PIECES = 0xFFFFFFFD;
static constexpr uint32_t ROOT_FILES = 0xFFFFFFF4;

static bool IsMagic(uint16_t magic) {
	return magic == MAGIC_2022 || magic == MAGIC_2025;
}

std::string CheckpointReader::Where(uint64_t offset) const {
	const std::string in = file_.pieces.empty() ? "" : "backup file \"" + file_.pieces[0].stream->Name() + "\": ";
	return in + "checkpoint file " + file_.path + " at " + std::to_string(offset);
}

void ReadContainerFile(const ContainerFile &file, uint64_t offset, uint8_t *dest, size_t count) {
	// The piece `offset` lies in: they are in the file's order (AddContainerFiles).
	auto piece = std::upper_bound(file.pieces.begin(), file.pieces.end(), offset,
								  [](uint64_t at, const ContainerPiece &p) { return at < p.file_offset; });
	if (piece != file.pieces.begin()) {
		--piece;
	}
	for (; count > 0 && piece != file.pieces.end(); ++piece) {
		if (offset < piece->file_offset || offset - piece->file_offset >= piece->length) {
			break;
		}
		const uint64_t in_piece = offset - piece->file_offset;
		const size_t take = static_cast<size_t>(std::min<uint64_t>(count, piece->length - in_piece));
		piece->stream->ReadAt(piece->data_offset + in_piece, dest, take);
		offset += take;
		dest += take;
		count -= take;
	}
	if (count > 0) {
		throw FormatError("In-Memory OLTP checkpoint file " + file.path + ", byte " + std::to_string(offset) +
						  ": the backup carries no piece of it there");
	}
}

static bool IsCheckpointFile(const std::string &path) {
	static const std::string SUFFIX = ".hkckp";
	return path.size() >= SUFFIX.size() && path.compare(path.size() - SUFFIX.size(), SUFFIX.size(), SUFFIX) == 0;
}

void AddContainerFiles(const RandomAccess &stream, const std::vector<ContainerFile> &found, ContainerFiles &files) {
	for (const auto &file : found) {
		// "/$HKv2/{guid}.hkckp".
		const size_t open = file.path.rfind('{');
		const size_t close = file.path.find('}', open == std::string::npos ? 0 : open);
		const bool named = open != std::string::npos && close != std::string::npos;
		ContainerFile &same = files[named ? file.path.substr(open + 1, close - open - 1) : file.path];
		if (same.path.empty()) {
			same.path = file.path;
			same.size = file.size;
		} else if (same.size != file.size || same.path != file.path) {
			throw FormatError("In-Memory OLTP checkpoint file " + same.path + " is " + std::to_string(same.size) +
							  " bytes in one place of the backup and " + file.path + " " + std::to_string(file.size) +
							  " in another");
		}
		for (auto piece : file.pieces) {
			piece.stream = &stream;
			same.pieces.push_back(piece);
		}
		std::sort(same.pieces.begin(), same.pieces.end(),
				  [](const ContainerPiece &a, const ContainerPiece &b) { return a.file_offset < b.file_offset; });
	}
}

CheckpointReader::CheckpointReader(const ContainerFile &file, CheckpointKind kind)
	: file_(file), next_segment_(HEADER_BLOCK) {
	if (file.size < HEADER_BLOCK) {
		throw FormatError(Where(0) + ": " + std::to_string(file.size) + " bytes, shorter than its header block");
	}
	uint8_t head[HEADER_KIND_AT + 4];
	ReadContainerFile(file_, 0, head, sizeof(head));
	ByteReader r(head, sizeof(head), "a checkpoint file's header");
	if (!IsMagic(r.U16(0)) || std::memcmp(head + HEADER_TAG_AT, "CKPT", 4) != 0) {
		throw FormatError(Where(0) + ": not a checkpoint file's header (magic " + std::to_string(r.U16(0)) + ")");
	}
	// Under TDE the kind is the low byte alone; the others are the encryption's.
	if (head[HEADER_KIND_AT] != static_cast<uint8_t>(kind)) {
		throw FormatError(Where(0) + ": of kind " + std::to_string(head[HEADER_KIND_AT]) + ", not " +
						  std::to_string(static_cast<int>(kind)) + " as the root says");
	}
}

CheckpointSeal ReadCheckpointSeal(const ContainerFile &file) {
	CheckpointSeal seal;
	if (file.size < HEADER_BLOCK) {
		return seal;
	}
	std::vector<uint8_t> head(static_cast<size_t>(std::min<uint64_t>(file.size, HEADER_BLOCK + SEGMENT_HEADER)));
	ReadContainerFile(file, 0, head.data(), head.size());
	const ByteReader r(head.data(), head.size(), "a checkpoint file's header");
	seal.sealed = head.size() == HEADER_BLOCK + SEGMENT_HEADER && IsMagic(r.U16(HEADER_BLOCK)) &&
				  r.U32(HEADER_BLOCK + SEGMENT_SEALED_AT) != 0;
	const size_t key_at = HEADER_DEK_AT + 4 + seal.thumbprint.size() + 4;
	const uint32_t wrapped = r.U32(key_at - 4);
	if (r.U32(HEADER_DEK_AT) == seal.thumbprint.size() && wrapped > 0 && wrapped <= WRAPPED_MAX) {
		std::memcpy(seal.thumbprint.data(), r.Bytes(HEADER_DEK_AT + 4, seal.thumbprint.size()), seal.thumbprint.size());
		const uint8_t *key = r.Bytes(key_at, wrapped);
		seal.wrapped.assign(key, key + wrapped);
	}
	return seal;
}

void ReadCheckpointChunks(const ContainerFile &file, uint64_t segment, uint64_t offset, uint8_t *dest, size_t count) {
	if (!file.key) {
		ReadContainerFile(file, offset, dest, count);
		return;
	}
	const size_t cipher = file.key->BlockSize();
	const uint64_t run = segment + SEGMENT_HEADER;
	const size_t skip = static_cast<size_t>((offset - run) % cipher);
	const size_t before = offset - skip == run ? 0 : cipher;  // the run's first block has the zero IV
	std::vector<uint8_t> bytes(before + (skip + count + cipher - 1) / cipher * cipher);
	ReadContainerFile(file, offset - skip - before, bytes.data(), bytes.size());
	uint8_t iv[16] = {0};
	std::memcpy(iv, bytes.data(), before);
	DecryptCbc(*file.key, iv, bytes.data() + before, bytes.size() - before);
	std::memcpy(dest, bytes.data() + before + skip, count);
}

bool CheckpointReader::NextSegment() {
	if (next_segment_ >= file_.size) {
		return false;
	}
	const uint64_t left = file_.size - next_segment_;
	uint8_t head[SEGMENT_HEADER];
	if (left < SEGMENT_HEADER) {
		throw FormatError(Where(next_segment_) + ": cut inside a segment's header");
	}
	ReadContainerFile(file_, next_segment_, head, sizeof(head));
	ByteReader r(head, sizeof(head), "a checkpoint segment's header");
	const uint32_t bytes = r.U32(SEGMENT_BYTES_AT);
	if (!IsMagic(r.U16(0)) || bytes < SEGMENT_HEADER || bytes > left || bytes > SEGMENT_MAX) {
		throw FormatError(Where(next_segment_) + ": no valid segment (magic " + std::to_string(r.U16(0)) + ", " +
						  std::to_string(bytes) + " bytes of " + std::to_string(left) + " left)");
	}
	const bool sealed = r.U32(SEGMENT_SEALED_AT) != 0;
	if (sealed && !file_.key) {
		throw FormatError(Where(next_segment_) + ": encrypted under TDE, and its DEK was not selected");
	}
	if (!sealed && file_.key) {
		throw FormatError(Where(next_segment_) + ": a segment in clear in an encrypted file");
	}
	segment_.resize(bytes);
	ReadContainerFile(file_, next_segment_, segment_.data(), bytes);
	if (sealed) {
		if ((bytes - SEGMENT_HEADER) % file_.key->BlockSize() != 0) {
			throw FormatError(Where(next_segment_) + ": an encrypted segment of " + std::to_string(bytes) +
							  " bytes, not a whole number of cipher blocks");
		}
		const uint8_t iv[16] = {0};
		DecryptCbc(*file_.key, iv, segment_.data() + SEGMENT_HEADER, bytes - SEGMENT_HEADER);
	}
	segment_at_ = next_segment_;
	next_segment_ += bytes;
	chunk_at_ = SEGMENT_HEADER;
	chunks_left_ = r.U32(SEGMENT_CHUNKS_AT);
	chunk_size_ = 0;
	record_at_ = 0;
	return true;
}

bool CheckpointReader::NextChunkInSegment(const uint8_t *&data, size_t &size) {
	while (chunks_left_ > 0) {
		ByteReader r(segment_.data(), segment_.size(), "a checkpoint segment", segment_at_);
		const uint32_t total = r.U32(chunk_at_);
		const uint32_t length = r.U32(chunk_at_ + 4);
		if (total < CHECKPOINT_CHUNK_HEADER || length > total - CHECKPOINT_CHUNK_HEADER || !r.Has(chunk_at_, total)) {
			throw FormatError(Where(segment_at_ + chunk_at_) + ": a chunk of " + std::to_string(length) + " bytes in " +
							  std::to_string(total) + " does not fit its segment");
		}
		data = segment_.data() + chunk_at_ + CHECKPOINT_CHUNK_HEADER;
		size = length;
		chunk_offset_ = segment_at_ + chunk_at_;
		chunk_at_ += total;
		chunks_left_--;
		if (length > 0) {
			return true;
		}
	}
	return false;
}

bool CheckpointReader::NextChunk(const uint8_t *&data, size_t &size) {
	while (!NextChunkInSegment(data, size)) {
		if (!NextSegment()) {
			return false;
		}
	}
	return true;
}

bool CheckpointReader::HasRecord(bool in_segment) {
	if (record_at_ < chunk_size_) {
		return true;
	}
	record_at_ = 0;
	chunk_size_ = 0;
	return in_segment ? NextChunkInSegment(chunk_, chunk_size_) : NextChunk(chunk_, chunk_size_);
}

//! The row record at `at` of `chunk`, `at` moved past it.
static void RowAt(const ByteReader &chunk, size_t &at, CheckpointRow &row) {
	chunk.Require(at, ROW_HEADER);
	const uint32_t size = chunk.U32(at);
	row.xtp_id = chunk.U32(at + 4);
	row.seq = chunk.U32(at + 8);
	row.begin_ts = chunk.U64(at + 12);
	row.row = chunk.Bytes(at + ROW_HEADER, size);
	row.size = size;
	at += ROW_HEADER + size;
}

bool CheckpointReader::NextRow(CheckpointRow &row) {
	return HasRecord(false) && ReadRow(row);
}

bool CheckpointReader::NextRowInSegment(CheckpointRow &row) {
	return HasRecord(true) && ReadRow(row);
}

bool CheckpointReader::ReadRow(CheckpointRow &row) {
	RowAt(ByteReader(chunk_, chunk_size_, "a checkpoint file's row record"), record_at_, row);
	return true;
}

void ForEachCheckpointRow(const uint8_t *chunk, size_t size, const std::function<void(const CheckpointRow &)> &visit) {
	const ByteReader r(chunk, size, "a checkpoint file's row record");
	CheckpointRow row;
	for (size_t at = 0; at < size;) {
		RowAt(r, at, row);
		visit(row);
	}
}

void ForEachCheckpointPiece(const uint8_t *chunk, size_t size,
							const std::function<void(const CheckpointPiece &)> &visit) {
	const ByteReader r(chunk, size, "a checkpoint file's large value record");
	CheckpointPiece piece;
	for (size_t at = 0; at < size;) {
		r.Require(at, PIECE_HEADER);
		piece.xtp_id = r.U32(at);
		piece.begin_ts = r.U64(at + 4);
		piece.value_offset = r.U32(at + 12);
		piece.last = r.U16(at + 16) != 0;
		if (r.U16(at + 18) != 8) {
			r.Fail(at, "a large value's key of " + std::to_string(r.U16(at + 18)) + " bytes, not 8");
		}
		piece.size = r.U16(at + 20);
		piece.handle = r.U64(at + 22);
		piece.data = r.Bytes(at + PIECE_HEADER, piece.size);
		at += PIECE_HEADER + piece.size;
		visit(piece);
	}
}

bool CheckpointReader::NextDelta(CheckpointDelta &delta) {
	if (!HasRecord(false)) {
		return false;
	}
	ByteReader r(chunk_, chunk_size_, "a checkpoint file's delta record");
	delta.end_ts = r.U64(record_at_);
	delta.begin_ts = r.U64(record_at_ + 8);
	delta.seq = r.U32(record_at_ + 16);
	record_at_ += DELTA_BYTES;
	return true;
}

std::string CheckpointGuid(const uint8_t *bytes) {
	static constexpr int ORDER[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
	static constexpr char HEX[] = "0123456789ABCDEF";
	std::string text;
	for (int i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10) {
			text += '-';
		}
		text += HEX[bytes[ORDER[i]] >> 4];
		text += HEX[bytes[ORDER[i]] & 15];
	}
	return text;
}

const ContainerFile *FindCheckpointFile(const ContainerFiles &files, const std::string &guid) {
	const auto found = files.find(guid);
	return found == files.end() ? nullptr : &found->second;
}

//===----------------------------------------------------------------------===//
// The table descriptions: the engine's own XML, elements and quoted attributes only
//===----------------------------------------------------------------------===//

static void AppendUtf8(std::string &out, uint32_t c) {
	if (c < 0x80) {
		out += static_cast<char>(c);
	} else if (c < 0x800) {
		out += static_cast<char>(0xC0 | (c >> 6));
		out += static_cast<char>(0x80 | (c & 63));
	} else if (c < 0x10000) {
		out += static_cast<char>(0xE0 | (c >> 12));
		out += static_cast<char>(0x80 | ((c >> 6) & 63));
		out += static_cast<char>(0x80 | (c & 63));
	} else {
		out += static_cast<char>(0xF0 | (c >> 18));
		out += static_cast<char>(0x80 | ((c >> 12) & 63));
		out += static_cast<char>(0x80 | ((c >> 6) & 63));
		out += static_cast<char>(0x80 | (c & 63));
	}
}

static std::string Unescape(const std::string &text) {
	std::string out;
	for (size_t i = 0; i < text.size(); i++) {
		const size_t end = text[i] == '&' ? text.find(';', i) : std::string::npos;
		if (end == std::string::npos) {
			out += text[i];
			continue;
		}
		const auto name = text.substr(i + 1, end - i - 1);
		if (name == "amp") {
			out += '&';
		} else if (name == "lt") {
			out += '<';
		} else if (name == "gt") {
			out += '>';
		} else if (name == "quot") {
			out += '"';
		} else if (name == "apos") {
			out += '\'';
		} else {
			const bool hex = name.size() > 2 && name[1] == 'x';
			uint32_t c = 0;
			bool valid = name.size() > 1 && name[0] == '#';
			for (size_t k = hex ? 2 : 1; valid && k < name.size(); k++) {
				const char d = name[k];
				const int digit = d >= '0' && d <= '9'			? d - '0'
								  : hex && d >= 'a' && d <= 'f' ? d - 'a' + 10
								  : hex && d >= 'A' && d <= 'F' ? d - 'A' + 10
																: -1;
				c = digit < 0 ? 0x110000 : c * (hex ? 16 : 10) + static_cast<uint32_t>(digit);
				valid = c < 0x110000;
			}
			if (!valid) {
				throw FormatError("a checkpoint root's table description has the entity \"&" + name + ";\"");
			}
			AppendUtf8(out, c);
		}
		i = end;
	}
	return out;
}

struct XmlElement {
	std::string name;  // "/X" for an end tag
	std::vector<std::pair<std::string, std::string>> attributes;

	const std::string *Find(const char *attribute) const {
		for (const auto &a : attributes) {
			if (a.first == attribute) {
				return &a.second;
			}
		}
		return nullptr;
	}
	std::string Text(const char *attribute) const {
		const auto *value = Find(attribute);
		if (!value) {
			throw FormatError("a checkpoint root's table description has a <" + name + "> with no " + attribute);
		}
		return *value;
	}
	//! Unsigned decimal, 0 when absent and not `required`.
	uint32_t Number(const char *attribute, bool required) const {
		const auto text = required || Find(attribute) ? Text(attribute) : "0";
		uint64_t value = 0;
		for (const char c : text) {
			value = c >= '0' && c <= '9' ? value * 10 + static_cast<uint64_t>(c - '0') : CHECKPOINT_NONE;
			if (value > 0xFFFFFFFFULL) {
				break;
			}
		}
		if (text.empty() || value > 0xFFFFFFFFULL) {
			throw FormatError("a checkpoint root's table description has " + std::string(attribute) +
							  " that is not a number");
		}
		return static_cast<uint32_t>(value);
	}
};

//! The next element's tag from `at`; false at the end.
static bool NextElement(const std::string &xml, size_t &at, XmlElement &element) {
	static constexpr const char *SPACE = " \t\r\n";
	auto broken = [&]() {
		return FormatError("a checkpoint root's table description is not the XML it should be, at character " +
						   std::to_string(at));
	};
	at = xml.find('<', at);
	if (at == std::string::npos) {
		return false;
	}
	at++;
	size_t end = xml.find_first_of(" \t\r\n>", at);
	if (end == std::string::npos) {
		throw broken();
	}
	element.name = xml.substr(at, end - at);
	element.attributes.clear();
	at = end;
	while (true) {
		at = xml.find_first_not_of(SPACE, at);
		if (at == std::string::npos) {
			throw broken();
		}
		if (xml[at] == '>') {
			at++;
			return true;
		}
		if (xml[at] == '/' || xml[at] == '?') {
			at++;
			continue;
		}
		const size_t equals = xml.find('=', at);
		if (equals == std::string::npos || equals + 1 >= xml.size() || xml[equals + 1] != '"') {
			throw broken();
		}
		const size_t close = xml.find('"', equals + 2);
		if (close == std::string::npos) {
			throw broken();
		}
		element.attributes.emplace_back(xml.substr(at, equals - at),
										Unescape(xml.substr(equals + 2, close - equals - 2)));
		at = close + 1;
	}
}

//! [a]]b] -> a]b.
static std::string Unquote(const std::string &name) {
	if (name.size() < 2 || name.front() != '[' || name.back() != ']') {
		return name;
	}
	std::string out;
	for (size_t i = 1; i + 1 < name.size(); i++) {
		out += name[i];
		if (name[i] == ']' && i + 2 < name.size() && name[i + 1] == ']') {
			i++;
		}
	}
	return out;
}

static void PutBytes(std::string &out, uint64_t value, size_t bytes) {
	for (size_t i = 0; i < bytes; i++) {
		out += static_cast<char>(value >> (8 * i));
	}
}

//! A default's element as the bytes of a row's slot (8 of a whole number, which a narrower slot takes the first of):
//! `<HkValue SignedIntData="-3" />`, `PalData.Pointer="6162"` in hex, or one of its elements of numbered attributes.
static std::string DefaultBytes(const XmlElement &e) {
	std::string out;
	const std::string &kind = e.attributes[0].first;
	const std::string &text = e.attributes[0].second;
	if (e.name != "HkValue") {
		for (const auto &a : e.attributes) {
			PutBytes(out, static_cast<uint64_t>(std::strtoll(a.second.c_str(), nullptr, 10)),
					 e.name == "Int128Data.val" ? 8 : 1);
		}
		if (out.size() == 16) {
			return out;
		}
	} else if (kind == "SignedIntData") {
		PutBytes(out, static_cast<uint64_t>(std::strtoll(text.c_str(), nullptr, 10)), 8);
		return out;
	} else if (kind == "UnsignedIntData") {
		PutBytes(out, std::strtoull(text.c_str(), nullptr, 10), 8);
		return out;
	} else if (kind == "FloatData") {
		const float value = std::strtof(text.c_str(), nullptr);
		uint32_t bits;
		std::memcpy(&bits, &value, sizeof(bits));
		PutBytes(out, bits, 4);
		return out;
	} else if (kind == "DoubleData") {
		const double value = std::strtod(text.c_str(), nullptr);
		uint64_t bits;
		std::memcpy(&bits, &value, sizeof(bits));
		PutBytes(out, bits, 8);
		return out;
	} else if (kind == "PalData.Pointer" && text.size() % 2 == 0 &&
			   text.find_first_not_of("0123456789ABCDEFabcdef") == std::string::npos) {
		for (size_t i = 0; i < text.size(); i += 2) {
			out += static_cast<char>(std::strtoul(text.substr(i, 2).c_str(), nullptr, 16));
		}
		return out;
	}
	throw FormatError("a checkpoint root's table description has a default <" + e.name + " " + kind + "=\"" + text +
					  "\">, not known");
}

static void ParseTable(const std::string &xml, CheckpointTable &table) {
	XmlElement e;
	size_t at = 0;
	bool in_table = false;
	bool in_column = false;
	while (NextElement(xml, at, e)) {
		if (e.name == "HkCTableMD") {
			in_table = true;
			table.name = Unquote(e.Text("Name"));
			table.schema = Unquote(e.Text("Schema"));
			table.object_id = static_cast<int32_t>(e.Number("ObjectId", true));
			table.durable = e.Text("IsNonDurableTable") != "true";
		} else if (e.name == "HkCColumnMD") {
			in_column = true;
			table.columns.emplace_back();
			auto &column = table.columns.back();
			column.name = Unquote(e.Text("Name"));
			column.column_id = static_cast<int32_t>(e.Number("ColumnId", true));
			column.off_row_table_id = e.Number("OffRowTableId", true);
			column.has_default = e.Text("HasConstDefault") == "true";
		} else if (e.name == "/HkCColumnMD") {
			in_column = false;
		} else if (e.name == "HkType" && in_column) {
			auto &column = table.columns.back();
			column.type = e.Text("type");
			column.nullable = e.Text("nullable") == "true";
			column.precision = e.Number("precision", false);
			column.scale = e.Number("scale", false);
			column.max_length = e.Number("maxLength", false);
			column.collation = e.Number("collation", false);
		} else if (in_column && table.columns.back().has_default && !e.attributes.empty() &&
				   (e.name == "HkValue" || e.name == "Int128Data.val" || e.name == "SixteenByteData.data")) {
			table.columns.back().default_value = DefaultBytes(e);
		}
	}
	if (!in_table) {
		throw FormatError("a checkpoint root's table description names no table");
	}
	for (const auto &column : table.columns) {
		if (column.type.empty()) {
			throw FormatError("a checkpoint root's table description gives column " + column.name + " of table " +
							  table.name + " no type");
		}
	}
}

//===----------------------------------------------------------------------===//
// The root
//===----------------------------------------------------------------------===//

namespace {
//! A table's description, its pieces as they come.
struct Description {
	uint32_t whole = 0;
	bool fixed = false;
	std::map<uint32_t, std::string> pieces;
};
}  // namespace

void ParseTableDescription(const std::string &text, CheckpointTable &table) {
	static const std::string FIXED = "FixedTableSchema:";
	if (text.compare(0, FIXED.size(), FIXED) == 0) {
		XmlElement number;
		number.attributes.emplace_back("schema", text.substr(FIXED.size()));
		table.fixed_schema = number.Number("schema", true);
	} else {
		ParseTable(text, table);
	}
}

bool BeforeInMemory(const BackupSetHeader &set, const ContainerFiles &files) {
	// A FILESTREAM container's files may be among them: only a checkpoint file's name says there is a root to miss.
	return set.software_major > 12 &&
		   std::none_of(files.begin(), files.end(), [](const std::pair<const std::string, ContainerFile> &f) {
			   return IsCheckpointFile(f.second.path);
		   });
}

CheckpointRoot ReadCheckpointRoot(const ContainerFiles &files, const std::string &guid) {
	if (guid.empty()) {
		return CheckpointRoot();
	}
	const auto *file = FindCheckpointFile(files, guid);
	if (!file) {
		// Measured on 12.0.6024: SQL Server 2014's boot page has zeros where the root is named.
		if (guid.find_first_not_of("0-") == std::string::npos) {
			throw FormatError(
				"the boot page names no In-Memory OLTP root, as SQL Server 2014's does not: such a database's "
				"memory-optimized rows are not read yet");
		}
		throw FormatError("the boot page names the In-Memory OLTP root " + guid + ", which the backup does not carry");
	}
	CheckpointRoot root;
	std::vector<Description> described;
	// Keyed by (xtp id, created TS): a piece may come before its table.
	std::map<std::pair<uint32_t, uint64_t>, std::map<uint32_t, std::string>> pieces;
	bool own = false;
	CheckpointReader reader(*file, CheckpointKind::ROOT);
	CheckpointRow row;
	while (reader.NextRow(row)) {
		ByteReader r(row.row, row.size, "a checkpoint root's row");
		if (row.xtp_id == ROOT_TABLES) {
			CheckpointTable table;
			table.dropped = r.U64(0);
			table.created_ts = r.U64(24);
			table.xtp_id = r.U32(32);
			table.next = r.U32(50);
			table.previous = r.U32(54);
			Description description;
			const uint32_t length = r.U32(42);
			description.whole = r.U32(46);
			const auto *text = reinterpret_cast<const char *>(r.Bytes(58, length));
			description.pieces[0].assign(text, length);
			root.tables.push_back(std::move(table));
			described.push_back(std::move(description));
		} else if (row.xtp_id == ROOT_TABLE_PIECES) {
			const uint32_t length = r.U32(16);
			const auto *text = reinterpret_cast<const char *>(r.Bytes(20, length));
			auto &slot = pieces[std::make_pair(r.U32(0), r.U64(8))];
			if (!slot.emplace(r.U32(4), std::string(text, length)).second) {
				throw FormatError("checkpoint root " + guid + " gives a piece of a table's description twice");
			}
		} else if (row.xtp_id == ROOT_FILES) {
			CheckpointFileEntry entry;
			entry.to = r.U64(8);
			const uint32_t kind = r.U32(16);
			entry.lower_ts = r.U64(20);
			entry.upper_ts = r.U64(28);
			entry.guid = CheckpointGuid(r.Bytes(36, 16));
			entry.partner = CheckpointGuid(r.Bytes(52, 16));
			if (kind < 1 || kind > 4) {
				if (entry.to == CHECKPOINT_NONE) {
					throw FormatError("checkpoint root " + guid + " names the current file " + entry.guid +
									  " of kind " + std::to_string(kind) + ", not known");
				}
				continue;
			}
			entry.kind = static_cast<CheckpointKind>(kind);
			if (entry.guid == guid) {
				own = true;
				root.upper_ts = entry.upper_ts;
			}
			root.files.push_back(std::move(entry));
		}
	}
	if (!own) {
		throw FormatError("checkpoint root " + guid + " has no entry of its own: what it covers is not known");
	}
	for (size_t i = 0; i < root.tables.size(); i++) {
		auto &table = root.tables[i];
		std::string text = described[i].pieces[0];
		auto more = pieces.find(std::make_pair(table.xtp_id, table.created_ts));
		if (more != pieces.end()) {
			for (const auto &piece : more->second) {
				text += piece.second;
			}
		}
		if (text.size() != described[i].whole) {
			throw FormatError("checkpoint root " + guid + " gives " + std::to_string(text.size()) + " bytes of the " +
							  std::to_string(described[i].whole) + "-byte description of table id " +
							  std::to_string(table.xtp_id));
		}
		ParseTableDescription(text, table);
	}
	return root;
}

std::vector<const CheckpointTable *> VersionsOf(const std::vector<CheckpointTable> &tables, int32_t object_id) {
	std::vector<const CheckpointTable *> versions;
	for (const auto &table : tables) {
		if (table.dropped == CHECKPOINT_NONE && table.fixed_schema == 0 && table.object_id == object_id &&
			table.next == XTP_NO_TABLE) {
			if (!versions.empty()) {
				throw FormatError("the checkpoint root gives table " + table.name + " two current versions");
			}
			versions.push_back(&table);
		}
	}
	while (!versions.empty() && versions.back()->previous != XTP_NO_TABLE) {
		const auto previous = versions.back()->previous;
		const CheckpointTable *found = nullptr;
		for (const auto &table : tables) {
			if (table.xtp_id == previous && table.dropped == CHECKPOINT_NONE) {
				found = &table;
			}
		}
		if (!found || versions.size() > tables.size()) {
			throw FormatError("the checkpoint root has no version " + std::to_string(previous) + " of table " +
							  versions.front()->name + ", which a later one continues");
		}
		versions.push_back(found);
	}
	return versions;
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
