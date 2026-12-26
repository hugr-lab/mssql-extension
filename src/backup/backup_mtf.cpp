#include "backup/backup_mtf.hpp"

#include "backup/backup_bytes.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr size_t DBLK_HEADER = 52;
static constexpr size_t STREAM_HEADER = 22;
// Real backups have tens of blocks (16-44 in every experiment); a crafted file of minimal blocks
// would otherwise grow the layout without bound.
static constexpr size_t MAX_BLOCKS = 1000000;

//! The blocks whose block-specific bytes a reader needs (their strings and fields); every other
//! block keeps only its 52-byte common header, so a crafted file cannot make the walk hold
//! 64 KB per block (spec 085 § Security).
static bool KeepsHeader(const std::string &type) {
	return type == "TAPE" || type == "SSET" || type == "VOLB";
}

void MemoryAccess::ReadAt(uint64_t offset, uint8_t *dest, size_t count) const {
	if (offset > size_ || count > size_ - offset) {
		throw FormatError("backup file \"" + name_ + "\": a read past its end");
	}
	std::memcpy(dest, data_ + offset, count);
}

const MtfStream *MtfBlock::Stream(const char *id) const {
	for (const auto &stream : streams) {
		if (stream.id == id) {
			return &stream;
		}
	}
	return nullptr;
}

const MtfBlock *MtfLayout::Find(const char *type) const {
	for (const auto &block : blocks) {
		if (block.type == type) {
			return &block;
		}
	}
	return nullptr;
}

std::vector<const MtfBlock *> MtfLayout::FindAll(const char *type) const {
	std::vector<const MtfBlock *> found;
	for (const auto &block : blocks) {
		if (block.type == type) {
			found.push_back(&block);
		}
	}
	return found;
}

static std::string Where(const RandomAccess &file, uint64_t offset) {
	return "backup file \"" + file.Name() + "\" at offset " + std::to_string(offset);
}

uint16_t MtfChecksum(const uint8_t *bytes, size_t count) {
	uint16_t sum = 0;
	for (size_t i = 0; i + 1 < count; i += 2) {
		sum ^= static_cast<uint16_t>(bytes[i] | (bytes[i + 1] << 8));
	}
	return sum;
}

static bool IsTypeChar(uint8_t c) {
	return c >= 0x30 && c <= 0x5A;
}

static std::string TypeOf(const uint8_t *bytes) {
	return std::string(reinterpret_cast<const char *>(bytes), 4);
}

static std::vector<uint8_t> ReadExact(const RandomAccess &file, uint64_t offset, size_t count, const char *what) {
	if (offset > file.Size() || count > file.Size() - offset) {
		throw FormatError(Where(file, offset) + ": " + what + " (" + std::to_string(count) +
						  " bytes) runs past the end of the " + std::to_string(file.Size()) + "-byte file");
	}
	std::vector<uint8_t> bytes(count);
	if (count > 0) {
		file.ReadAt(offset, bytes.data(), count);
	}
	return bytes;
}

static bool IsStreamHeader(const std::vector<uint8_t> &bytes) {
	return IsTypeChar(bytes[0]) && IsTypeChar(bytes[1]) && IsTypeChar(bytes[2]) && IsTypeChar(bytes[3]) &&
		   MtfChecksum(bytes.data(), 20) == static_cast<uint16_t>(bytes[20] | (bytes[21] << 8));
}

//! Spec 101 E14: SQL Server 2016's compressed backup of a TDE database gives its log stream the length of the buffer
//! it read the log into (131074) and stores the log alone (12288 bytes and the 2-byte lead-in). The length by the
//! range of its MSTL block (u64 @60 and @68, the VLF's number @92: ReadLogRange) into `length`, where a stream header
//! follows it; false where none does.
static bool LogStreamByRange(const RandomAccess &file, const MtfBlock &block, const MtfStream &stream,
							 uint64_t &length) {
	if (block.type != "MSTL" || stream.id != "MQTL" || block.header.size() < MSTL_HEADER_BYTES) {
		return false;
	}
	ByteReader r(block.header.data(), block.header.size(), "the MSTL block", block.offset);
	const uint64_t start = r.U64(60);
	const uint64_t end = r.U64(68);
	const uint64_t size = file.Size();
	// Shorter than what the stream claims: a stream already of its range's length is not taken again (its caller would
	// read the same header for ever), and nothing below wraps.
	if (r.U32(92) == 0 || end <= start || stream.length <= 2 || end - start >= stream.length - 2 ||
		end - start + 2 > size - stream.data_offset) {
		return false;
	}
	const uint64_t next = (stream.data_offset + 2 + end - start + 3) & ~static_cast<uint64_t>(3);
	if (next > size || size - next < STREAM_HEADER ||
		!IsStreamHeader(ReadExact(file, next, STREAM_HEADER, "a stream header"))) {
		return false;
	}
	length = 2 + end - start;
	return true;
}

static MtfStream ReadStreamHeader(const RandomAccess &file, uint64_t offset, const MtfBlock &of) {
	const std::string &block = of.type;
	auto bytes = ReadExact(file, offset, STREAM_HEADER, "a stream header");
	ByteReader r(bytes.data(), bytes.size(), "an MTF stream header", offset);
	if (!IsStreamHeader(bytes)) {
		throw FormatError(Where(file, offset) + ": no valid stream header in the " + block +
						  " block (its checksum or its id does not match)");
	}
	MtfStream stream;
	stream.id = TypeOf(bytes.data());
	stream.fs_attributes = r.U16(4);
	stream.media_attributes = r.U16(6);
	stream.length = r.U64(8);
	stream.encryption = r.U16(16);
	stream.compression = r.U16(18);
	stream.header_offset = offset;
	stream.data_offset = offset + STREAM_HEADER;
	if (stream.length > file.Size() - stream.data_offset && !LogStreamByRange(file, of, stream, stream.length)) {
		throw FormatError(Where(file, offset) + ": the " + stream.id + " stream of the " + block + " block claims " +
						  std::to_string(stream.length) + " bytes, past the end of the file");
	}
	return stream;
}

//! The descriptor block at `offset`: its common header checked (and the block's own, for the blocks
//! that keep it), and that it may stand where it does in `layout` so far.
static MtfBlock ReadBlockHeader(const RandomAccess &file, uint64_t offset, bool data_set, const MtfLayout &layout) {
	auto common = ReadExact(file, offset, DBLK_HEADER, "a descriptor block header");
	ByteReader r(common.data(), common.size(), "an MTF descriptor block", offset);
	if (!IsTypeChar(common[0]) || !IsTypeChar(common[1]) || !IsTypeChar(common[2]) || !IsTypeChar(common[3]) ||
		MtfChecksum(common.data(), 50) != r.U16(50)) {
		throw FormatError(Where(file, offset) + ": no valid descriptor block where the previous one ended" +
						  (layout.blocks.empty() ? std::string(" (not an MTF backup file?)")
												 : " (after " + layout.blocks.back().type + ")"));
	}
	MtfBlock block;
	block.type = TypeOf(common.data());
	block.offset = offset;
	block.attributes = r.U32(4);
	block.first_event = r.U16(8);
	block.string_type = r.U8(48);
	const char *first = data_set ? "SSET" : "TAPE";
	if (layout.blocks.empty() && block.type != first) {
		throw FormatError(Where(file, offset) + ": the first descriptor block is " + block.type + ", not " + first);
	}
	if (data_set && (block.type == "TAPE" || block.type == "SFMB")) {
		throw FormatError(Where(file, offset) + ": a " + block.type + " block inside a compressed backup's data set");
	}
	if (block.first_event != 0 && block.first_event < DBLK_HEADER) {
		throw FormatError(Where(file, offset) + ": the " + block.type + " block's first stream (" +
						  std::to_string(block.first_event) + ") lies inside its own header");
	}
	size_t header_size = (block.first_event == 0 || !KeepsHeader(block.type)) ? DBLK_HEADER : block.first_event;
	if (block.type == "MSTL" && block.first_event >= MSTL_HEADER_BYTES) {
		// Its log range and its VLF's DEK, read with the header (spec 101 parts 4-5).
		header_size = std::min<size_t>(block.first_event, MSTL_KEPT_BYTES);
	}
	block.header =
		header_size == DBLK_HEADER ? std::move(common) : ReadExact(file, offset, header_size, "a descriptor block");
	return block;
}

//! The soft-filemark size a TAPE block gives, into `layout`.
static void ReadSoftFilemarkSize(const RandomAccess &file, const MtfBlock &block, MtfLayout &layout) {
	ByteReader tape(block.header.data(), block.header.size(), "the TAPE block", block.offset);
	layout.soft_filemark_bytes = static_cast<uint32_t>(tape.U16(64)) * 512;
	if (layout.soft_filemark_bytes == 0) {
		throw FormatError(Where(file, block.offset) + ": the TAPE block gives a soft-filemark size of 0");
	}
}

//! Where an SFMB block ends: the soft-filemark size past its start.
static uint64_t SoftFilemarkEnd(const RandomAccess &file, const MtfBlock &block, const MtfLayout &layout) {
	if (layout.soft_filemark_bytes == 0) {
		throw FormatError(Where(file, block.offset) + ": an SFMB before any TAPE block");
	}
	if (block.first_event > layout.soft_filemark_bytes) {
		throw FormatError(Where(file, block.offset) + ": an SFMB whose first stream (" +
						  std::to_string(block.first_event) + ") lies past its own " +
						  std::to_string(layout.soft_filemark_bytes) + " bytes");
	}
	return block.offset + layout.soft_filemark_bytes;
}

//! A block's streams, up to its SPAD, into `block`. Returns where the block ends.
static uint64_t ReadBlockStreams(const RandomAccess &file, MtfBlock &block) {
	const uint64_t size = file.Size();
	if (block.first_event == 0) {
		throw FormatError(Where(file, block.offset) + ": the " + block.type + " block has no streams");
	}
	uint64_t at = block.offset + block.first_event;
	while (true) {
		MtfStream stream;
		try {
			stream = ReadStreamHeader(file, at, block);
		} catch (FormatError &) {
			// A log stream whose claim ends inside the file, but where no stream does (spec 101 E14).
			uint64_t length = 0;
			if (block.streams.empty() || !LogStreamByRange(file, block, block.streams.back(), length)) {
				throw;
			}
			block.streams.back().length = length;
			at = (block.streams.back().data_offset + length + 3) & ~static_cast<uint64_t>(3);
			continue;
		}
		// Stream data is padded to 4 bytes; the next stream, or block, follows.
		uint64_t next = stream.data_offset + stream.length;
		next = (next + 3) & ~static_cast<uint64_t>(3);
		const bool spad = stream.id == "SPAD";
		block.streams.push_back(std::move(stream));
		at = next;
		if (spad) {
			return at;
		}
		if (at >= size) {
			throw FormatError(Where(file, block.offset) + ": the " + block.type +
							  " block's streams run to the end of the file with no SPAD");
		}
	}
}

// Spec 101 part 2 (E4): a memory-optimized filegroup's container is carried as a descriptor block of its own, PH6S,
// after a full's or a differential's data streams and before a log backup's tail (there its end record alone). It
// has no stream: the u32 at +60 gives where a file tree starts, records each beginning 01 64 and a u16 kind --
// 1 a file's piece and 2 a directory (a header of +56 bytes, 4096, then the piece, +52 bytes long; a file in a
// differential comes in pieces), 4 a gap of zeros (+56 bytes long), 8 the end, the next block +4 bytes from it.
// A backup of a TDE database WITH COMPRESSION or CHECKSUM carries the checkpoint files decrypted by the server and
// flags those it decrypted with 0x10 in the kind (0x11); one WITH neither carries them as they lie on disk, encrypted,
// with no flag. Measured on 2022 and 2025. What the tree holds -- the checkpoint files -- backup_checkpoint reads. A
// FILESTREAM filegroup's containers are carried the same way (E8), their files read by backup_filestream.
static constexpr size_t CONTAINER_TREE_AT = 60;
static constexpr size_t TREE_RECORD_BYTES = 64;	 // a record's fields read
static constexpr uint16_t TREE_FILE = 1;
static constexpr uint16_t TREE_DIRECTORY = 2;
static constexpr uint16_t TREE_GAP = 4;
static constexpr uint16_t TREE_END = 8;
static constexpr uint16_t TREE_DECRYPTED = 0x10;  // a flag beside TREE_FILE

static constexpr size_t TREE_PATH_AT = 60;
static constexpr uint32_t TREE_PATH_MAX_BYTES = 2048;
static constexpr uint64_t TREE_PIECE_UNIT = 4096;

std::string FileStreamName::Text() const {
	char text[24];
	snprintf(text, sizeof(text), "%08x-%08x-%04x", vlf, block, slot);
	return text;
}

//! Whether the file `path` is a FILESTREAM column's value: named by an LSN, 00000027-000001c8-003b.
static bool ReadFileStreamName(const std::string &path, FileStreamName &name) {
	static constexpr size_t LENGTH = 22;
	if (path.size() <= LENGTH || (path[path.size() - LENGTH - 1] != '\\' && path[path.size() - LENGTH - 1] != '/')) {
		return false;
	}
	uint64_t parts[3] = {0, 0, 0};
	size_t part = 0;
	for (size_t i = 0; i < LENGTH; i++) {
		const char c = path[path.size() - LENGTH + i];
		if (i == 8 || i == 17) {
			if (c != '-') {
				return false;
			}
			part++;
			continue;
		}
		const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
		if (digit < 0) {
			return false;
		}
		parts[part] = parts[part] << 4 | static_cast<uint64_t>(digit);
	}
	name.vlf = static_cast<uint32_t>(parts[0]);
	name.block = static_cast<uint32_t>(parts[1]);
	name.slot = static_cast<uint16_t>(parts[2]);
	return true;
}

//! A file's piece, the tree record `r` at `at`, into `block` (a file's pieces come one after another).
static void KeepContainerPiece(const RandomAccess &file, const ByteReader &r, uint64_t at, MtfBlock &block) {
	ContainerPiece piece;
	piece.file_offset = r.U64(16);
	piece.data_offset = at + r.U32(56);
	piece.length = r.U32(52);
	const uint64_t size = r.U64(8);
	const bool empty = piece.length == 0;
	if (empty && size != 0) {
		return;
	}
	const uint32_t name_bytes = r.U32(44);
	if (name_bytes > TREE_PATH_MAX_BYTES || name_bytes % 2 != 0 || TREE_PATH_AT + name_bytes > r.U32(56)) {
		if (empty) {
			return;
		}
		throw FormatError(Where(file, at) + ": a PH6S file record's path of " + std::to_string(name_bytes) +
						  " bytes does not fit its header");
	}
	auto name = ReadExact(file, at + TREE_PATH_AT, name_bytes, "a PH6S file record's path");
	std::string path;
	// The path ends in a zero code unit, counted in its length.
	for (size_t i = 0; i < name.size() && (name[i] != 0 || name[i + 1] != 0); i += 2) {
		path += name[i + 1] == 0 && name[i] < 0x80 ? static_cast<char>(name[i]) : '?';
	}
	FileStreamPiece value;
	const bool file_stream = ReadFileStreamName(path, value.name);
	if (empty && !file_stream) {
		return;
	}
	// A FILESTREAM file's last piece is padded to 4 KB, the padding counted in its length (a checkpoint file's is not).
	if (file_stream && piece.file_offset <= size && piece.length > size - piece.file_offset &&
		piece.length % TREE_PIECE_UNIT == 0 && piece.length - (size - piece.file_offset) < TREE_PIECE_UNIT) {
		piece.length = size - piece.file_offset;
	}
	if (!file_stream && (piece.file_offset > size || piece.length > size - piece.file_offset)) {
		if (path.size() < 6 || path.compare(path.size() - 6, 6, ".hkckp") != 0) {
			return;	 // a file no reader asks for (a FILESTREAM container's own): no reason not to open the backup
		}
		throw FormatError(Where(file, at) + ": a PH6S file record's piece leaves its " + std::to_string(size) +
						  "-byte file");
	}
	if (file_stream) {
		// One that does not fit its file is kept as it says: FileStreams::Find refuses that value alone.
		value.length = static_cast<uint32_t>(piece.length);
		value.size = size;
		value.file_offset = piece.file_offset;
		value.data_offset = piece.data_offset;
		value.path_hash = 14695981039346656037ULL;
		for (const char c : path) {
			value.path_hash = (value.path_hash ^ static_cast<uint8_t>(c)) * 1099511628211ULL;
		}
		block.file_streams.push_back(value);
		return;
	}
	auto &files = block.container_files;
	if (files.empty() || files.back().path != path) {
		files.emplace_back();
		files.back().path = std::move(path);
		files.back().size = size;
	}
	files.back().pieces.push_back(piece);
}

//! Where a PH6S block ends: its tree walked to the end record, its files' places into `block`.
static uint64_t ReadContainerTree(const RandomAccess &file, MtfBlock &block) {
	auto head = ReadExact(file, block.offset, CONTAINER_TREE_AT + 4, "the PH6S block's header");
	ByteReader h(head.data(), head.size(), "the PH6S block", block.offset);
	const uint32_t tree_at = h.U32(CONTAINER_TREE_AT);
	if (tree_at < CONTAINER_TREE_AT + 4) {
		throw FormatError(Where(file, block.offset) + ": the PH6S block's tree starts at " + std::to_string(tree_at) +
						  ", inside its own header");
	}
	const uint64_t size = file.Size();
	uint64_t at = block.offset + tree_at;
	while (true) {
		auto bytes = ReadExact(file, at, TREE_RECORD_BYTES, "a record of the PH6S block's tree");
		ByteReader r(bytes.data(), bytes.size(), "a record of the PH6S block's tree", at);
		if (bytes[0] != 0x01 || bytes[1] != 0x64) {
			throw FormatError(Where(file, at) +
							  ": no record of the PH6S block's tree (01 64) where the one before ended");
		}
		const uint16_t raw_kind = r.U16(2);
		const uint16_t kind = raw_kind == (TREE_FILE | TREE_DECRYPTED) ? TREE_FILE : raw_kind;
		uint64_t next;
		if (kind == TREE_FILE || kind == TREE_DIRECTORY) {
			const uint32_t header = r.U32(56);
			if (header < TREE_RECORD_BYTES) {
				throw FormatError(Where(file, at) + ": a PH6S tree record's header of " + std::to_string(header) +
								  " bytes, shorter than its fields");
			}
			next = at + header + r.U32(52);
			if (kind == TREE_FILE && next <= size) {
				KeepContainerPiece(file, r, at, block);
			}
		} else if (kind == TREE_GAP) {
			next = at + r.U32(56);
		} else if (kind == TREE_END) {
			next = at + r.U32(4);
			if (next < at + TREE_RECORD_BYTES || next > size) {
				throw FormatError(Where(file, at) + ": the PH6S block's end record gives its block's end at " +
								  std::to_string(next) + ", not past itself within the " + std::to_string(size) +
								  "-byte file");
			}
			return next;
		} else {
			throw FormatError(Where(file, at) + ": a PH6S tree record of kind " + std::to_string(kind) +
							  ", not a file (1), a directory (2), a gap (4) or the end (8)");
		}
		if (next <= at || next > size) {
			throw FormatError(Where(file, at) + ": a PH6S tree record of kind " + std::to_string(kind) + " ends at " +
							  std::to_string(next) + ", not past itself within the " + std::to_string(size) +
							  "-byte file");
		}
		at = next;
	}
}

//! The blocks of `file` from `from` to `to` exactly, appended to `layout` (spec 101: a set's after the TAPE and head
//! SFMB walked first).
static void WalkRange(const RandomAccess &file, bool data_set, bool tape_only, uint64_t from, uint64_t to,
					  MtfLayout &layout) {
	const uint64_t size = to;
	uint64_t offset = from;
	while (offset < size) {
		MtfBlock block = ReadBlockHeader(file, offset, data_set, layout);
		if (block.type == "TAPE") {
			ReadSoftFilemarkSize(file, block, layout);
		}
		block.end = block.type == "SFMB"   ? SoftFilemarkEnd(file, block, layout)
					: block.type == "PH6S" ? ReadContainerTree(file, block)
										   : ReadBlockStreams(file, block);
		if (block.end <= offset) {
			throw FormatError(Where(file, offset) + ": the " + block.type + " block does not advance");
		}
		if (block.end > size) {
			throw FormatError(
				Where(file, offset) + ": the " + block.type + " block ends at " + std::to_string(block.end) +
				", past the end of the " +
				(size == file.Size() ? std::to_string(size) + "-byte file" : "backup set, at " + std::to_string(size)));
		}
		offset = block.end;
		layout.blocks.push_back(std::move(block));
		if (tape_only) {
			break;
		}
		if (layout.blocks.size() > MAX_BLOCKS) {
			throw FormatError(Where(file, offset) + ": more than " + std::to_string(MAX_BLOCKS) +
							  " descriptor blocks: not a backup SQL Server wrote");
		}
	}
}

static MtfLayout Walk(const RandomAccess &file, bool data_set, bool tape_only = false) {
	MtfLayout layout;
	layout.has_tape = !data_set;
	WalkRange(file, data_set, tape_only, 0, file.Size(), layout);
	if (layout.blocks.empty()) {
		throw FormatError("backup file \"" + file.Name() + "\" is empty");
	}
	return layout;
}

MtfLayout WalkMtf(const RandomAccess &file) {
	return Walk(file, false);
}

uint32_t DataSetNumber(const MtfBlock &sset) {
	static constexpr size_t DATA_SET_NUMBER_AT = 62;
	if (sset.header.size() < DATA_SET_NUMBER_AT + 2) {
		throw FormatError("an SSET block at offset " + std::to_string(sset.offset) +
						  " too short for its data set number");
	}
	ByteReader r(sset.header.data(), sset.header.size(), "the SSET block", sset.offset);
	return r.U16(DATA_SET_NUMBER_AT);
}

// An SFMB's filemark list (spec 101 D2, E1; 085's E13 for containers): the entries it has room for at +52, those in
// use at +56, where they start at +60 (72 as measured), then u64 file offsets, the latest first. Full, it keeps the
// latest only (E1: 503 entries at 4 KB, 260 sets' 520 filemarks), and the oldest it keeps is an SFMB listing those
// before it.
static constexpr size_t SFMB_ROOM_AT = 52;
static constexpr size_t SFMB_USED_AT = 56;
static constexpr size_t SFMB_ENTRIES_AT = 60;
static constexpr uint64_t SFMB_ENTRIES_MEASURED = 72;  // where the list starts, every SFMB of E1

//! The filemarks the SFMB at `at` lists, ascending, into `marks`; `full` whether its list fills the block (its room is
//! the block's whole capacity, `(block_bytes - entries_at) / 8`, as measured: 503 at 4 KB, and every entry is used).
//! False when the block is no SFMB, or its counts do not fit it.
static bool ReadFilemarkList(const RandomAccess &file, uint64_t at, uint32_t block_bytes, std::vector<uint64_t> &marks,
							 bool &full) {
	// The header, the counts and a short list (2 to 6 entries at +72, as measured) in one read; a longer list after.
	std::vector<uint8_t> h(std::min<size_t>(block_bytes, 256));
	file.ReadAt(at, h.data(), h.size());
	ByteReader c(h.data(), h.size(), "an SFMB", at);
	if (std::memcmp(h.data(), "SFMB", 4) != 0 || MtfChecksum(h.data(), 50) != c.U16(50)) {
		return false;
	}
	const uint64_t room = c.U32(SFMB_ROOM_AT);
	const uint64_t used = c.U32(SFMB_USED_AT);
	const uint64_t entries_at = c.U32(SFMB_ENTRIES_AT);
	// The list within the block, whatever the counts say.
	if (used == 0 || used > room || entries_at < SFMB_ENTRIES_AT + 4 || entries_at > block_bytes ||
		used > (block_bytes - entries_at) / 8) {
		return false;
	}
	std::vector<uint8_t> bytes(static_cast<size_t>(used) * 8);
	if (entries_at + bytes.size() <= h.size()) {
		std::memcpy(bytes.data(), h.data() + entries_at, bytes.size());
	} else {
		file.ReadAt(at + entries_at, bytes.data(), bytes.size());
	}
	ByteReader e(bytes.data(), bytes.size(), "an SFMB's entries", at + entries_at);
	marks.assign(static_cast<size_t>(used), 0);
	for (size_t i = 0; i < marks.size(); i++) {
		marks[marks.size() - 1 - i] = e.U64(8 * i);	 // the latest first: ascending once reversed
	}
	// The review of #815: a crafted SFMB claiming a room of 1 would count as full and make every block a hop; its
	// re-review: so would one whose list starts at the block's last entry. Full as measured, the list at +72.
	full = entries_at == SFMB_ENTRIES_MEASURED && used == room && room == (block_bytes - entries_at) / 8;
	return true;
}

//! Whether `marks` are ascending, at block boundaries below `end`.
static bool AreFilemarks(const std::vector<uint64_t> &marks, uint32_t block_bytes, uint64_t end) {
	for (size_t i = 0; i < marks.size(); i++) {
		if (marks[i] % block_bytes != 0 || marks[i] >= end || (i > 0 && marks[i] <= marks[i - 1])) {
			return false;
		}
	}
	return true;
}

std::vector<uint64_t> LocateFilemarkList(const RandomAccess &file, uint32_t block_bytes,
										 const std::vector<uint64_t> &heads) {
	const uint64_t size = file.Size();
	if (block_bytes < SFMB_ENTRIES_AT + 4 || size % block_bytes != 0 || size < 4 * static_cast<uint64_t>(block_bytes)) {
		return {};
	}
	const uint64_t last = size - block_bytes;
	std::vector<uint64_t> marks;
	bool full = false;
	if (!ReadFilemarkList(file, last, block_bytes, marks, full) || !AreFilemarks(marks, block_bytes, last)) {
		return {};
	}
	// A full list that does not reach the head: the oldest SFMB it keeps lists the ones before it, back to the head (a
	// block read per ~250 sets). Each hop goes back by a full list's worth: its marks are checked as they are read, or
	// a crafted SFMB that lists itself would be read forever. A list ending short of the head and not full is no list.
	// The lists are joined once, oldest first.
	std::vector<std::vector<uint64_t>> lists;
	lists.push_back(std::move(marks));
	while (std::find(heads.begin(), heads.end(), lists.back().front()) == heads.end()) {
		std::vector<uint64_t> earlier;
		const uint64_t oldest = lists.back().front();
		if (!full || !ReadFilemarkList(file, oldest, block_bytes, earlier, full) ||
			!AreFilemarks(earlier, block_bytes, oldest)) {
			return {};
		}
		lists.push_back(std::move(earlier));
	}
	marks.clear();
	for (auto list = lists.rbegin(); list != lists.rend(); ++list) {
		marks.insert(marks.end(), list->begin(), list->end());
	}
	return marks;
}

bool PairFilemarks(const std::vector<uint64_t> &marks, size_t from, uint64_t last, std::vector<MtfSetBounds> &sets) {
	if (from > marks.size() || (marks.size() - from) % 2 != 0) {
		return false;
	}
	for (size_t k = from; k + 1 < marks.size(); k += 2) {
		MtfSetBounds set;
		set.before = marks[k];
		set.tail = marks[k + 1];
		set.close = k + 2 < marks.size() ? marks[k + 2] : last;
		sets.push_back(std::move(set));
	}
	return true;
}

std::vector<MtfSetBounds> LocateMtfSets(const RandomAccess &file, uint32_t block_bytes,
										const std::vector<uint64_t> &heads) {
	std::vector<MtfSetBounds> sets;
	const auto marks = LocateFilemarkList(file, block_bytes, heads);
	if (!marks.empty()) {
		PairFilemarks(marks, 0, file.Size() - block_bytes, sets);
	}
	return sets;
}

//! That the first SSET of `layout` is set `position` by its data set number.
static void CheckSetNumber(const RandomAccess &file, const MtfLayout &layout, uint32_t position) {
	for (const auto &block : layout.blocks) {
		if (block.type == "SSET") {
			const uint32_t number = DataSetNumber(block);
			if (number != position) {
				throw FormatError(Where(file, block.offset) + ": backup set " + std::to_string(position) +
								  " is found here, but its SSET says it is set " + std::to_string(number));
			}
			return;
		}
	}
	throw FormatError("backup file \"" + file.Name() + "\": backup set " + std::to_string(position) + " has no SSET");
}

static FormatError PastTheSets(const RandomAccess &file, uint32_t position, size_t sets) {
	return FormatError("backup file \"" + file.Name() + "\" holds " + std::to_string(sets) + " backup set" +
					   (sets == 1 ? "" : "s") + ": position " + std::to_string(position) + " is not one of them");
}

MtfFileSets LocateMtfFileSets(const RandomAccess &file) {
	MtfFileSets sets;
	sets.tape = Walk(file, false, true);  // the TAPE block: the soft filemark's size
	sets.bounds = LocateMtfSets(file, sets.tape.soft_filemark_bytes, {sets.tape.blocks.front().end});
	if (!sets.bounds.empty()) {
		sets.count = static_cast<uint32_t>(sets.bounds.size());
		return sets;
	}
	// No filemark list (a file cut short, or one a set is still being appended to): walked from its start as far as
	// its blocks read, each set taken by its SSET -- the TAPE and the head SFMB, then the blocks from the set's SSET to
	// the next set's. A set is whole once the walk reached its closing SFMB (two SFMBs a set after the head's); one cut
	// short is named, never read (the review of #815: a log backup being appended to a NOINIT .trn).
	MtfLayout &whole = sets.walked;
	whole.has_tape = true;
	try {
		WalkRange(file, false, false, 0, file.Size(), whole);
	} catch (FormatError &e) {
		sets.cut = e.what();
	}
	size_t marks = 0;  // the SFMBs after the head's
	bool head = false;
	for (size_t i = 0; i < whole.blocks.size(); i++) {
		if (whole.blocks[i].type == "SSET") {
			sets.ssets.push_back(i);
		} else if (whole.blocks[i].type == "SFMB") {
			marks += head ? 1 : 0;
			head = true;
		}
	}
	if (sets.ssets.size() <= 1 && (sets.cut.empty() || sets.ssets.empty() || marks / 2 < 1)) {
		// One set (or none): read as before, the file walked whole or refused with its walk's error. A walk cut after
		// the one set's closing SFMB is not that: a second set is being appended, its SSET not whole yet -- the first
		// set is read, as the sets of a file of several are (the re-review of #815).
		if (!sets.cut.empty()) {
			throw FormatError(sets.cut);
		}
		sets.walked_whole = true;
		sets.count = 1;
		return sets;
	}
	// Several (or one, then a cut): a set is whole once its closing SFMB is reached, whether the walk then stopped at a
	// block that did not read or at the end of a file cut at a block boundary.
	const size_t complete = std::min(sets.ssets.size(), marks / 2);
	sets.count = static_cast<uint32_t>(complete);
	sets.all = sets.cut.empty() && complete == sets.ssets.size();
	return sets;
}

static void CheckPosition(const RandomAccess &file, const MtfFileSets &sets, uint32_t position) {
	if (position == 0) {
		throw FormatError("backup file \"" + file.Name() + "\": position 0: backup sets are numbered from 1");
	}
	if (position <= sets.count) {
		return;
	}
	if (sets.all) {
		throw PastTheSets(file, position, sets.count);
	}
	throw FormatError(
		"backup file \"" + file.Name() + "\" holds " + std::to_string(sets.count) + " whole backup set" +
		(sets.count == 1 ? "" : "s") + ", then is cut short (or a set is still being written): " + "position " +
		std::to_string(position) + " is not one of them" + (sets.cut.empty() ? std::string() : " (" + sets.cut + ")"));
}

MtfLayout WalkMtfSet(const RandomAccess &file, const MtfFileSets &sets, uint32_t position) {
	CheckPosition(file, sets, position);
	if (sets.bounds.empty()) {
		if (sets.walked_whole) {
			// The file's one set must be set 1 by its SSET too, as on every other path (oluies's review of #819, (1));
			// a file with no SSET at all is left to ReadBackupSet, which names it.
			if (!sets.ssets.empty()) {
				CheckSetNumber(file, sets.walked, position);
			}
			return sets.walked;
		}
		// Copied, not moved as a lone walk could: `sets` is located once and serves every position of the file
		// (ReadBackupHistory opens each of a file's positions from the one it located; oluies's review of #819, (6)).
		const MtfLayout &whole = sets.walked;
		MtfLayout set;
		set.has_tape = whole.has_tape;
		set.soft_filemark_bytes = whole.soft_filemark_bytes;
		for (size_t i = 0; i < sets.ssets.front(); i++) {
			set.blocks.push_back(whole.blocks[i]);	// TAPE and the head SFMB
		}
		const size_t end = position < sets.ssets.size() ? sets.ssets[position] : whole.blocks.size();
		for (size_t i = sets.ssets[position - 1]; i < end; i++) {
			set.blocks.push_back(whole.blocks[i]);
		}
		CheckSetNumber(file, set, position);
		return set;
	}
	MtfLayout layout = sets.tape;
	const auto &b = sets.bounds[position - 1];
	const uint64_t end = b.close + layout.soft_filemark_bytes;
	if (position == 1) {
		WalkRange(file, false, false, layout.blocks.front().end, end, layout);
	} else {
		const uint64_t head = layout.blocks.front().end;
		WalkRange(file, false, false, head, head + layout.soft_filemark_bytes, layout);	 // the head SFMB
		WalkRange(file, false, false, b.before + layout.soft_filemark_bytes, end, layout);
	}
	CheckSetNumber(file, layout, position);
	return layout;
}

MtfLayout WalkMtfSet(const RandomAccess &file, uint32_t position, uint32_t *sets, bool *all_sets) {
	if (position == 0) {
		throw FormatError("backup file \"" + file.Name() + "\": position 0: backup sets are numbered from 1");
	}
	const auto located = LocateMtfFileSets(file);
	if (sets) {
		*sets = located.count;
	}
	if (all_sets) {
		*all_sets = located.all;
	}
	return WalkMtfSet(file, located, position);
}

std::vector<uint8_t> SsetHeaderOf(const RandomAccess &file, const MtfFileSets &sets, uint32_t position) {
	CheckPosition(file, sets, position);
	if (sets.bounds.empty()) {
		const auto &blocks = sets.walked.blocks;
		if (!sets.walked_whole) {
			return blocks[sets.ssets[position - 1]].header;
		}
		for (const auto &block : blocks) {
			if (block.type == "SSET") {
				return block.header;
			}
		}
		throw FormatError("backup file \"" + file.Name() + "\": backup set 1 has no SSET");
	}
	const uint64_t at = sets.bounds[position - 1].before + sets.tape.soft_filemark_bytes;
	MtfBlock block = ReadBlockHeader(file, at, false, sets.tape);
	if (block.type != "SSET") {
		throw FormatError(Where(file, at) + ": backup set " + std::to_string(position) + " starts with " + block.type +
						  ", not SSET");
	}
	return std::move(block.header);
}

MtfLayout WalkMtfTape(const RandomAccess &tape) {
	return Walk(tape, false, true);
}

MtfLayout WalkMtfDataSet(const RandomAccess &stream, uint32_t block_size) {
	auto layout = Walk(stream, true);
	// No TAPE of its own: the soft filemark is its container's block size (ContainerBlockSize).
	layout.soft_filemark_bytes = block_size;
	return layout;
}

std::vector<uint8_t> ReadStreamData(const RandomAccess &file, const MtfStream &stream, size_t max_bytes) {
	if (stream.length > max_bytes) {
		throw FormatError(Where(file, stream.header_offset) + ": the " + stream.id + " stream is " +
						  std::to_string(stream.length) + " bytes, more than the " + std::to_string(max_bytes) +
						  " a header stream may hold");
	}
	return ReadExact(file, stream.data_offset, static_cast<size_t>(stream.length), "a stream's data");
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
