#include "backup/backup_container.hpp"

#include "backup/backup_bytes.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr uint64_t CONTAINER_HEADER = 4096;
static constexpr size_t BLOCK_HEADER = 28;
static constexpr uint32_t MAX_BLOCK = 65536;
static constexpr uint8_t KIND_COMPRESSED = 0x21;
static constexpr uint8_t KIND_STORED = 0x23;
// Spec 087 (E4b): an encrypted container's blocks, the same two with bit 0x10: the payload is the
// ciphertext of `clen` plaintext bytes, its length on disk the header's u32 at 20, the IV at 4.
static constexpr uint8_t KIND_ENCRYPTED_COMPRESSED = 0x31;
static constexpr uint8_t KIND_ENCRYPTED_STORED = 0x33;
// E4c: a TDE database's compressed backup -- its payload the DEK's ciphertext (0x61), and under the backup's key
// too when the backup is encrypted (0x71). Stored ones (0x63, 0x73) were seen holding a media label that did not
// compress (spec 101 E17).
static constexpr uint8_t KIND_TDE_COMPRESSED = 0x61;
static constexpr uint8_t KIND_TDE_ENCRYPTED_COMPRESSED = 0x71;
static constexpr uint8_t KIND_TDE_STORED = 0x63;
static constexpr uint8_t KIND_TDE_ENCRYPTED_STORED = 0x73;
// Spec 101 part 2 (E4): a block of no output, its zeros taking the file to a boundary of the backup's blocks
// (BLOCKSIZE; measured at 512 to 65536) -- seen in a compressed backup of a database with a memory-optimized
// filegroup, before its container's tree (u16 2820 @2, the next block 24 + 2820 bytes on, at 4 KB). Its unit byte is
// 0. One that starts 24 bytes before the boundary is its head alone, count 0 (a 2019 differential, 2026-12-26):
// shorter than any other block's header.
static constexpr uint8_t KIND_PAD = 0x20;
static constexpr uint32_t PAD_BOUNDARY = 512;  // the block after a pad starts at one: the smallest BLOCKSIZE
static constexpr uint32_t PAD_HEAD = 24;	   // the bytes of a pad block besides its u16's count
// E4c: where such a header keeps the wrapped DEK, and its media label.
static constexpr size_t TDE_DEK_AT = 0x214;
static constexpr uint64_t TDE_TAPE_AT = 0x438;
static constexpr size_t ENCRYPTED_LENGTH_AT = 20;
static constexpr size_t IV_AT = 4;
// The seek index record: u32 length at +0, u32 entry count at +28, entries (u64 logical, u64
// physical) from +40. Seen with 3 entries; bounded so a crafted count cannot allocate.
static constexpr size_t SEEK_COUNT_AT = 28;
static constexpr size_t SEEK_ENTRIES_AT = 40;
static constexpr uint32_t MAX_SEEK_ENTRIES = 1024;		  // 3 to 5 seen
static constexpr uint32_t SEEK_RECORD_TAG = 44;			  // u32 @0 (its meaning unknown; constant)
static constexpr uint32_t SEEK_RECORD_KIND = 0x00010001;  // u32 @24 (constant)
// The container's tail (E13, 16 of 16 containers, 2025): a 16-byte record just before the tail's SFMB (u16 1, u16 1,
// u32 the seek index's entry count, u32 the distance back from the record to the seek index, less 8, u32 unknown);
// after that SFMB the ESET's block, and the last block of the file the last SFMB (ContainerFilemarks).
static constexpr uint64_t TAIL_RECORD_BYTES = 16;
// An SFMB (MTF's soft filemark, a DBLK with the common header's checksum): u32 the entries it has room for at +52,
// u32 those used at +56, u32 where they start at +60 (72), then u64 entries, the byte offsets of the filemarks
// before it, the latest first (measured on 133 containers of every kind, at 4 to 64 KB, 2022 / 2025, 2026-11-29); read
// by LocateMtfSets.
static constexpr size_t MTF_HEADER_CHECKSUM_AT = 50;
// Its common header's u32 attributes: bit 0x40000 of the filemark after a set's data (and of those between the pieces
// of one, spec 101 E14), not of the head's or a set's closing one -- every container of 2017 to 2025 looked at,
// 2026-12-24.
static constexpr size_t SFMB_ATTRIBUTES_AT = 4;
static constexpr uint8_t SFMB_AFTER_DATA = 0x04;  // in the third byte
// The blocks after the last seek entry (the trailer) that OpenChainFromTail walks to the chain's
// end: the trailer is a few blocks (2 to 6 seen); a crafted tail must not make it a full walk.
static constexpr uint32_t MAX_TRAILER_BLOCKS = 4096;

const char *CompressionAlgorithmName(CompressionAlgorithm algorithm) {
	switch (algorithm) {
	case CompressionAlgorithm::MsXpress:
		return "MS_XPRESS";
	case CompressionAlgorithm::Zstd:
		return "ZSTD";
	case CompressionAlgorithm::QatDeflate:
		return "QAT_DEFLATE";
	default:
		return "NONE";
	}
}

static std::string Where(const RandomAccess &file, uint64_t offset) {
	return "backup file \"" + file.Name() + "\" at offset " + std::to_string(offset);
}

static std::vector<uint8_t> Read(const RandomAccess &file, uint64_t offset, size_t count, const char *what) {
	if (offset > file.Size() || count > file.Size() - offset) {
		throw FormatError(Where(file, offset) + ": " + what + " (" + std::to_string(count) +
						  " bytes) runs past the end of the " + std::to_string(file.Size()) + "-byte file");
	}
	std::vector<uint8_t> bytes(count);
	if (count) {
		file.ReadAt(offset, bytes.data(), count);
	}
	return bytes;
}

bool IsContainer(const RandomAccess &file) {
	if (file.Size() < 8) {
		return false;
	}
	uint8_t magic[8];
	file.ReadAt(0, magic, 8);
	return std::memcmp(magic, "MSSQLBAK", 8) == 0;
}

ContainerHeader ReadContainerHeader(const RandomAccess &file) {
	auto bytes = Read(file, 0, CONTAINER_HEADER, "the container header");
	ByteReader r(bytes.data(), bytes.size(), "the MSSQLBAK header");
	if (std::memcmp(bytes.data(), "MSSQLBAK", 8) != 0) {
		throw FormatError(Where(file, 0) + ": not an MSSQLBAK container");
	}
	ContainerHeader header;
	header.version = r.U32(8);
	if (header.version != 2) {
		r.Fail(8,
			   "container version " + std::to_string(header.version) + ", not 2: a version the reader does not know");
	}
	header.flags = r.U32(0x0C);
	// Seen: 3 MS_XPRESS, 0x83 ZSTD, 5 encrypted, 7 encrypted and MS_XPRESS (E4), 0x87 encrypted and ZSTD
	// (E4b); read as bits 0x2 compressed, 0x4 encrypted, 0x80 ZSTD. A TDE database's compressed backup adds
	// bits 0x8 and 0x20 (E4c): 0x2B MS_XPRESS, 0xAB ZSTD, 0x2F / 0xAF encrypted too. Bit 0x40 is QAT_DEFLATE (spec 101
	// E9): 0x43, 0x47 encrypted, 0x6B of a TDE database; 0x6F, both, is not seen and read as those. SQL Server 2016
	// and 2017 write a TDE database's with bit 0x10 in place of 0x20 (spec 101 E14): 0x1B, 0x1F encrypted too, and
	// MS_XPRESS only (neither has another algorithm). Any other word is refused naming it.
	const uint32_t f = header.flags;
	const uint32_t codec = f & 0xC0;
	const uint32_t layers = f & ~0xC0u;
	if (f != 0x5 && f != 0x1B && f != 0x1F &&
		(codec == 0xC0 || (layers != 0x3 && layers != 0x7 && layers != 0x2B && layers != 0x2F))) {
		char word[16];
		snprintf(word, sizeof(word), "0x%X", header.flags);
		r.Fail(0x0C, std::string("container flags ") + word + ": a combination the reader does not know");
	}
	header.compressed = (header.flags & 0x2) != 0;
	header.encrypted = (header.flags & 0x4) != 0;
	header.algorithm = !header.compressed			? CompressionAlgorithm::None
					   : (header.flags & 0x80) != 0 ? CompressionAlgorithm::Zstd
					   : (header.flags & 0x40) != 0 ? CompressionAlgorithm::QatDeflate
													: CompressionAlgorithm::MsXpress;
	if (header.encrypted) {
		// Spec 087 (E4): u32 the thumbprint's length (20) at 0x14, the thumbprint, u32 the wrapped key's
		// length (the certificate's modulus size), then the wrapped key.
		if (r.U32(0x14) != 20) {
			r.Fail(0x14, "an encryptor thumbprint of " + std::to_string(r.U32(0x14)) + " bytes, not 20");
		}
		const uint8_t *thumbprint = r.Bytes(0x18, 20);
		for (size_t i = 0; i < 20; i++) {
			header.encryptor_thumbprint[i] = thumbprint[i];
		}
		const uint32_t wrapped = r.U32(0x2C);
		if (wrapped < 128 || wrapped > 1024) {
			r.Fail(0x2C, "a wrapped key of " + std::to_string(wrapped) + " bytes (an RSA modulus is 128 to 1024)");
		}
		const uint8_t *blob = r.Bytes(0x30, wrapped);
		header.wrapped_key.assign(blob, blob + wrapped);
	}
	header.tde = (f & 0x8) != 0;
	if (header.tde) {
		if (r.U32(TDE_DEK_AT) != 20) {
			r.Fail(TDE_DEK_AT,
				   "a TDE certificate's thumbprint of " + std::to_string(r.U32(TDE_DEK_AT)) + " bytes, not 20");
		}
		const uint8_t *thumbprint = r.Bytes(TDE_DEK_AT + 4, 20);
		std::memcpy(header.tde_thumbprint.data(), thumbprint, 20);
		const uint32_t wrapped = r.U32(TDE_DEK_AT + 24);
		if (wrapped < 128 || wrapped > 1024) {
			r.Fail(TDE_DEK_AT + 24,
				   "a wrapped DEK of " + std::to_string(wrapped) + " bytes (an RSA modulus is 128 to 1024)");
		}
		const uint8_t *blob = r.Bytes(TDE_DEK_AT + 28, wrapped);
		header.wrapped_dek.assign(blob, blob + wrapped);
	}
	return header;
}

//! The chain block whose header's BLOCK_HEADER bytes are `bytes`, at `at` of `file`: false when no
//! chain block is there (the chain's end). `logical` is where its output starts.
static bool ParseBlockHeader(const RandomAccess &file, const uint8_t *bytes, uint64_t at, uint64_t logical,
							 ChainBlock &block) {
	ByteReader r(bytes, BLOCK_HEADER, "a container block header", at);
	const uint8_t kind = r.U8(0);
	if (kind == KIND_PAD) {
		const uint32_t count = r.U16(2);
		const uint32_t size = PAD_HEAD + count;
		if (r.U8(1) != 0 || size > file.Size() - at) {
			return false;
		}
		if (size < BLOCK_HEADER) {
			// So short a one is told from other bytes by where it ends and by its zeros.
			if ((at + size) % PAD_BOUNDARY != 0) {
				return false;
			}
			for (size_t i = 4; i < size; i++) {
				if (bytes[i] != 0) {
					return false;
				}
			}
		}
		block.kind = kind;
		block.physical = at;
		block.logical = logical;
		block.output = 0;
		block.plain = 0;
		block.payload = size > BLOCK_HEADER ? size - static_cast<uint32_t>(BLOCK_HEADER) : 0;
		block.size = size;
		return true;
	}
	if (kind != KIND_COMPRESSED && kind != KIND_STORED && kind != KIND_ENCRYPTED_COMPRESSED &&
		kind != KIND_ENCRYPTED_STORED && kind != KIND_TDE_COMPRESSED && kind != KIND_TDE_ENCRYPTED_COMPRESSED &&
		kind != KIND_TDE_STORED && kind != KIND_TDE_ENCRYPTED_STORED) {
		return false;
	}
	block.kind = kind;
	block.physical = at;
	block.output = static_cast<uint32_t>(r.U8(1)) * 512;
	const uint16_t length = r.U16(2);
	block.plain = length == 0 ? MAX_BLOCK : length;
	block.payload = block.plain;
	if (block.Encrypted()) {
		// E4b: the ciphertext's length on disk, the plaintext's rounded up to 16 (for 3DES too).
		block.payload = r.U32(ENCRYPTED_LENGTH_AT);
		if (block.payload != (block.plain + 15) / 16 * 16) {
			r.Fail(ENCRYPTED_LENGTH_AT, "an encrypted block of " + std::to_string(block.plain) +
											" plaintext bytes whose ciphertext is " + std::to_string(block.payload) +
											" bytes, not the plaintext rounded up to 16");
		}
	}
	block.logical = logical;
	if (block.output == 0 || block.output > MAX_BLOCK) {
		r.Fail(1, "a block whose output is " + std::to_string(block.output) + " bytes, not 1..65536");
	}
	block.size = static_cast<uint32_t>(BLOCK_HEADER) + block.payload;
	if (block.payload > file.Size() - at - BLOCK_HEADER) {
		r.Fail(2, "a block whose " + std::to_string(block.payload) + "-byte payload runs past the end of the file");
	}
	if (block.Stored() && block.plain != block.output) {
		r.Fail(2, "a stored block of " + std::to_string(block.plain) + " bytes that claims an output of " +
					  std::to_string(block.output));
	}
	return true;
}

//! The chain block whose header is at `at`, or false when no chain block is there (the chain's end).
//! `logical` is where its output starts.
static bool ReadBlockHeader(const RandomAccess &file, uint64_t at, uint64_t logical, ChainBlock &block) {
	if (at > file.Size() || file.Size() - at < BLOCK_HEADER) {
		return false;
	}
	uint8_t bytes[BLOCK_HEADER];
	file.ReadAt(at, bytes, BLOCK_HEADER);
	return ParseBlockHeader(file, bytes, at, logical, block);
}

//! A chain's headers walked forward, read CHAIN_WINDOW bytes at a time up to `limit` (PR 1's review,
//! task 16c: one 28-byte read a header was one range request each on a remote file, 16M for 1 TB of
//! 64 KB blocks; a window holds 64 of those headers, thousands of well-compressed ones).
class HeaderWindow {
public:
	static constexpr uint64_t CHAIN_WINDOW = 4 << 20;
	HeaderWindow(const RandomAccess &file, uint64_t limit) : file_(file), limit_(std::min(limit, file.Size())) {}
	//! As ReadBlockHeader, from the window.
	bool Read(uint64_t at, uint64_t logical, ChainBlock &block) {
		if (at > file_.Size() || file_.Size() - at < BLOCK_HEADER) {
			return false;
		}
		if (at < base_ || at - base_ > bytes_.size() || bytes_.size() - (at - base_) < BLOCK_HEADER) {
			const uint64_t until = std::max(limit_, at + BLOCK_HEADER);
			const uint64_t n = std::min<uint64_t>(CHAIN_WINDOW, until - at);
			bytes_.resize(static_cast<size_t>(std::max<uint64_t>(n, BLOCK_HEADER)));
			base_ = at;
			file_.ReadAt(at, bytes_.data(), bytes_.size());
		}
		return ParseBlockHeader(file_, bytes_.data() + (at - base_), at, logical, block);
	}

private:
	const RandomAccess &file_;
	const uint64_t limit_;
	uint64_t base_ = 0;
	std::vector<uint8_t> bytes_;
};

uint32_t ContainerBlockSize(const std::vector<uint8_t> &tape) {
	ByteReader r(tape.data(), tape.size(), "the media label (TAPE)");
	const uint32_t size = static_cast<uint32_t>(r.U16(64)) * 512;
	// What BACKUP takes (3253: a power of 2; 512 to 65536; measured at each end: a server refuses less than its
	// disk's sector, 3272, and takes 512 by itself on a disk of 512-byte ones).
	if (size < 512 || size > MAX_BLOCK || (size & (size - 1)) != 0) {
		r.Fail(64, "a block size of " + std::to_string(size) +
					   " bytes (the soft filemark block size), not a power of 2 from 512 to 65536");
	}
	// The label's own block outputs one of the backup's blocks (0x08 / 0x20 / 0x80 units at 4 / 16 / 64 KB; two of
	// them, 0x02, at 512 bytes): two fields of the file that must agree (review).
	if (tape.size() != MediaLabelBytes(size)) {
		r.Fail(64, "a block size of " + std::to_string(size) + " bytes, but the media label's block holds " +
					   std::to_string(tape.size()));
	}
	return size;
}

//! True when `h` (MTF_HEADER_CHECKSUM_AT + 2 bytes or more) is an SFMB DBLK's header: its type and its common header's
//! checksum (the XOR of the 25 words before it), as every MTF header is checked.
static bool IsSfmbHeader(const uint8_t *h) {
	if (std::memcmp(h, "SFMB", 4) != 0) {
		return false;
	}
	return MtfChecksum(h, MTF_HEADER_CHECKSUM_AT) ==
		   static_cast<uint16_t>(h[MTF_HEADER_CHECKSUM_AT] | (h[MTF_HEADER_CHECKSUM_AT + 1] << 8));
}

static bool IsSfmb(const RandomAccess &file, uint64_t at) {
	if (at > file.Size() || file.Size() - at < MTF_HEADER_CHECKSUM_AT + 2) {
		return false;
	}
	uint8_t h[MTF_HEADER_CHECKSUM_AT + 2];
	file.ReadAt(at, h, sizeof(h));
	return IsSfmbHeader(h);
}

//! Whether the SFMB at `at` is of the kind that stands after a set's data (spec 101 E14; LocateContainerSets).
static bool IsDataFilemark(const RandomAccess &file, uint64_t at) {
	uint8_t h[MTF_HEADER_CHECKSUM_AT + 2];
	if (at > file.Size() || file.Size() - at < sizeof(h)) {
		return false;
	}
	file.ReadAt(at, h, sizeof(h));
	return IsSfmbHeader(h) && (h[SFMB_ATTRIBUTES_AT + 2] & SFMB_AFTER_DATA) != 0;
}

//! Whether the header's flags say its first set's end is written in pieces (spec 101 E14): 0x1B and 0x1F.
static bool EndsInPieces(const RandomAccess &file) {
	uint8_t flags[4];
	if (file.Size() < 0x0C + sizeof(flags)) {
		return false;
	}
	file.ReadAt(0x0C, flags, sizeof(flags));
	return (flags[0] & 0x18) == 0x18;
}

//! Where a container's head SFMB may stand: at the first block past its header and media label -- one block in, or two
//! (an encrypted, stored container's label is a block long; a TDE database's at 1 KB). In 512-byte blocks these take up
//! to 2 KB, and to 3 KB under a TDE database's label of long media names (1 KB, stored, from 0x438): measured
//! (2026-12-27) at 1024, 1536 (a TDE database's), 2048 (encrypted, stored) and 2560; in 1 KB blocks at 1024, 2048 and
//! 3072.
static std::vector<uint64_t> HeadFilemarks(uint32_t block_size) {
	std::vector<uint64_t> heads;
	const uint64_t last = std::max<uint64_t>(2 * static_cast<uint64_t>(block_size), 3072);
	for (uint64_t at = block_size; at <= last; at += block_size) {
		heads.push_back(at);
	}
	return heads;
}

std::vector<MtfSetBounds> LocateContainerSets(const RandomAccess &file, uint32_t block_size) {
	// The last block is the last SFMB, whose entries are every filemark before it: the head's, then two a set (spec
	// 101 D2).
	const auto marks = LocateFilemarkList(file, block_size, HeadFilemarks(block_size));
	std::vector<MtfSetBounds> sets;
	if (marks.empty()) {
		return sets;
	}
	const uint64_t last = file.Size() - block_size;
	size_t from = 0;
	if (EndsInPieces(file)) {
		// The first set's: its filemarks of the data's kind, then two without it -- its data's end and its close. One
		// of the data's kind and one without it is a set written as any container's.
		size_t k = 1;
		while (k < marks.size() && IsDataFilemark(file, marks[k])) {
			k++;
		}
		if (k > 1 && k < marks.size() && !IsDataFilemark(file, k + 1 < marks.size() ? marks[k + 1] : last)) {
			MtfSetBounds set;
			set.before = marks[0];
			set.pieces.assign(marks.begin() + 1, marks.begin() + static_cast<std::ptrdiff_t>(k));
			set.tail = marks[k];
			set.close = k + 1 < marks.size() ? marks[k + 1] : last;
			sets.push_back(std::move(set));
			from = k + 1;
		}
	}
	if (!PairFilemarks(marks, from, last, sets)) {
		sets.clear();
	}
	return sets;
}

ContainerFilemarks LocateFilemarks(const RandomAccess &file, uint32_t block_size, uint32_t position) {
	if (position == 0) {
		throw FormatError("backup file \"" + file.Name() + "\": position 0: backup sets are numbered from 1");
	}
	return LocateFilemarks(file, block_size, LocateContainerSets(file, block_size), position);
}

ContainerFilemarks LocateFilemarks(const RandomAccess &file, uint32_t block_size, const std::vector<MtfSetBounds> &sets,
								   uint32_t position) {
	ContainerFilemarks marks;
	marks.block_size = block_size;
	if (position == 0) {
		throw FormatError("backup file \"" + file.Name() + "\": position 0: backup sets are numbered from 1");
	}
	if (!sets.empty()) {
		marks.sets = static_cast<uint32_t>(sets.size());
		if (position > sets.size()) {
			throw FormatError("backup file \"" + file.Name() + "\" holds " + std::to_string(sets.size()) +
							  " backup set" + (sets.size() == 1 ? "" : "s") + ": position " + std::to_string(position) +
							  " is not one of them");
		}
		const auto &set = sets[position - 1];
		if (IsSfmb(file, set.before) && IsSfmb(file, set.tail)) {
			marks.head = set.before;
			marks.tail = set.tail;
			marks.pieces = set.pieces;
			marks.listed = true;
			return marks;
		}
		if (position > 1) {
			throw FormatError(Where(file, set.before) + ": backup set " + std::to_string(position) +
							  "'s filemarks are not SFMBs where the file's last SFMB lists them");
		}
		marks.sets = 1;
	} else if (position > 1) {
		throw FormatError("backup file \"" + file.Name() +
						  "\": no filemark list in its last block (cut short, or still being written): only its first "
						  "backup set is read, not position " +
						  std::to_string(position));
	}
	// No last SFMB naming them (a file cut short): the head's SFMB is the first SFMB at a block boundary after the
	// header.
	for (const uint64_t at : HeadFilemarks(block_size)) {
		if (IsSfmb(file, at)) {
			marks.head = at;
			marks.unlisted_pieces = EndsInPieces(file);
			return marks;
		}
	}
	throw FormatError(Where(file, block_size) + ": a container with no SFMB where its head's stands (its block size " +
					  std::to_string(block_size) + ")");
}

uint64_t BlockChain::StopAfter(size_t i) const {
	const uint64_t next = i + 1 < checkpoints.size() ? checkpoints[i + 1].physical : end;
	if (parts.empty()) {
		return next;
	}
	const uint64_t at = checkpoints[i].physical;
	auto part = std::upper_bound(parts.begin(), parts.end(), at, [](uint64_t p, const Part &x) { return p < x.start; });
	return part == parts.begin() ? next : std::min(next, (part - 1)->end);
}

//! The piece of a data set's end one block after the filemark at `mark`, its blocks walked header by header (a block or
//! three) up to `stop` onto `chain`.
static void WalkPiece(const RandomAccess &file, uint64_t mark, uint32_t block_size, uint64_t stop, BlockChain &chain) {
	const uint64_t start = mark + block_size;
	if (chain.end > mark || !IsSfmb(file, mark)) {
		throw FormatError(Where(file, mark) + ": no filemark between two pieces of a data set");
	}
	if (chain.parts.empty()) {
		chain.parts.push_back({chain.start, chain.end});
	}
	HeaderWindow headers(file, stop);
	ChainBlock block;
	uint64_t at = start;
	while (at < stop && headers.Read(at, chain.logical_size, block)) {
		if (at == start) {
			chain.checkpoints.push_back(block);
		}
		// Counted only after WalkChain, which counted the first part's: a chain located from its tail keeps 0.
		chain.block_count += chain.block_count > 0 ? 1 : 0;
		chain.logical_size += block.output;
		at = block.Next();
	}
	if (at == start || at > stop) {
		throw FormatError(Where(file, start) + ": a piece of a data set's end that is not blocks up to its filemark");
	}
	chain.parts.push_back({start, at});
	chain.end = at;
}

//! Spec 101 E14: the parts of `chain` after its first -- the pieces of its data's end, each one block after the
//! filemark before it. A file cut short, its last block listing no filemarks, has them found one after another: the
//! filemark a chain's end is followed by, its seek index and tail record between (a block or two on), while it is of
//! the data's kind.
static void WalkPieces(const RandomAccess &file, const ContainerFilemarks &marks, BlockChain &chain) {
	const uint32_t bs = marks.block_size;
	for (size_t i = 0; i < marks.pieces.size(); i++) {
		const uint64_t stop = i + 1 < marks.pieces.size() ? marks.pieces[i + 1] : marks.tail;
		WalkPiece(file, marks.pieces[i], bs, stop, chain);
	}
	if (!marks.unlisted_pieces) {
		return;
	}
	for (bool found = true; found;) {
		found = false;
		uint64_t mark = (chain.end + bs - 1) / bs * bs;
		for (int k = 0; k < 3 && !found; k++, mark += bs) {
			if (IsSfmb(file, mark)) {
				if (!IsDataFilemark(file, mark) || file.Size() - mark <= bs) {
					return;
				}
				WalkPiece(file, mark, bs, file.Size(), chain);
				found = true;
			}
		}
	}
}

bool FirstBlockWithOutput(const RandomAccess &file, const BlockChain &chain, ChainBlock &block) {
	const auto &points = chain.checkpoints;
	if (!points.empty() && points.front().physical == chain.start && points.front().output > 0) {
		block = points.front();
		return true;
	}
	HeaderWindow headers(file, chain.FirstEnd());
	for (uint64_t at = chain.start; at < chain.FirstEnd() && headers.Read(at, 0, block); at = block.Next()) {
		if (block.output > 0) {
			return true;
		}
	}
	return false;
}

BlockChain WalkChain(const RandomAccess &file, const ContainerFilemarks &marks) {
	BlockChain chain;
	const uint32_t block_size = marks.block_size;
	const uint64_t start = marks.head + block_size;
	chain.start = start;
	uint64_t at = start;
	uint64_t logical = 0;
	ChainBlock block;
	uint64_t since = 0;
	HeaderWindow headers(file, file.Size());
	while (headers.Read(at, logical, block)) {
		if (chain.checkpoints.empty() ||
			(since >= BlockChain::CHECKPOINT_STRIDE &&
			 block.physical - chain.checkpoints.back().physical >= BlockChain::CHECKPOINT_BYTES)) {
			chain.checkpoints.push_back(block);
			since = 0;
		}
		since++;
		chain.block_count++;
		logical += block.output;
		at = block.Next();
	}
	if (chain.block_count == 0) {
		throw FormatError(Where(file, start) + ": a container with no block where its chain starts (its block size " +
						  std::to_string(block_size) + ")");
	}
	chain.logical_size = logical;
	chain.end = at;
	WalkPieces(file, marks, chain);
	return chain;
}

ChainBlock FindBlock(const RandomAccess &file, const BlockChain &chain, uint64_t logical) {
	if (logical >= chain.logical_size) {
		throw FormatError("backup file \"" + file.Name() + "\": data-set offset " + std::to_string(logical) +
						  " is past its " + std::to_string(chain.logical_size) + " bytes");
	}
	if (chain.checkpoints.empty()) {
		throw FormatError("backup file \"" + file.Name() + "\": a block chain with no checkpoint");
	}
	// The last checkpoint at or before `logical` (checkpoints ascend by logical offset; the first is
	// the chain's first block, at logical 0).
	size_t lo = 0;
	size_t hi = chain.checkpoints.size();
	while (hi - lo > 1) {
		size_t mid = lo + (hi - lo) / 2;
		if (chain.checkpoints[mid].logical <= logical) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	ChainBlock block = chain.checkpoints[lo];
	// The walk ends at the next checkpoint (or the chain's end): within a checkpoint's span.
	const uint64_t stop = chain.StopAfter(lo);
	HeaderWindow headers(file, stop);
	while (block.physical < stop) {
		if (logical < block.logical + block.output) {
			return block;
		}
		ChainBlock next;
		const uint64_t at = block.Next();
		if (!headers.Read(at, block.logical + block.output, next)) {
			break;
		}
		block = next;
	}
	throw FormatError(Where(file, block.physical) + ": no block of the chain holds data-set offset " +
					  std::to_string(logical) + " (the file changed since it was opened?)");
}

//! The seek index's entries at `at` (where the chain ends), or empty when no seek index record is
//! there. Entries must ascend in their logical offsets, not descend in their physical ones, and name a
//! block header between the chain's start and `at`; whether each starts its logical offset is the
//! caller's to check. Spec 087 E4c: a TDE database's compressed backup also names offsets inside blocks of its
//! trailer, each with the physical offset of the block that holds it -- at 4 KB three in one block (0x345254,
//! 0x346254, 0x347254 in the block at 0x344000), at 64 KB one in each of three blocks, 596 bytes in (2022 / 2025,
//! 2026-11-29). Every block outputs a multiple of 512 bytes from data-set offset 0, so an offset that is not one
//! is inside a block (OffsetInsideBlock).
static std::vector<SeekEntry> ParseSeekIndex(const RandomAccess &file, uint64_t at, uint64_t chain_start) {
	std::vector<SeekEntry> entries;
	if (at > file.Size() || file.Size() - at < SEEK_ENTRIES_AT) {
		return entries;
	}
	auto head = Read(file, at, SEEK_ENTRIES_AT, "the seek index");
	ByteReader r(head.data(), head.size(), "the seek index", at);
	if (r.U32(0) != SEEK_RECORD_TAG || r.U32(24) != SEEK_RECORD_KIND) {
		// Not the record seen after every chain: no index, not a corrupt one.
		return entries;
	}
	const uint32_t count = r.U32(SEEK_COUNT_AT);
	if (count == 0 || count > MAX_SEEK_ENTRIES ||
		static_cast<uint64_t>(count) * 16 > file.Size() - at - SEEK_ENTRIES_AT) {
		return entries;
	}
	auto body = Read(file, at + SEEK_ENTRIES_AT, static_cast<size_t>(count) * 16, "the seek index entries");
	ByteReader e(body.data(), body.size(), "the seek index entries", at + SEEK_ENTRIES_AT);
	for (uint32_t i = 0; i < count; i++) {
		SeekEntry entry;
		entry.logical = e.U64(16 * i);
		entry.physical = e.U64(16 * i + 8);
		if ((i > 0 && (entry.logical <= entries.back().logical || entry.physical < entries.back().physical)) ||
			entry.physical < chain_start || entry.physical >= at) {
			e.Fail(16 * i, "a seek index entry out of order or outside the chain");
		}
		entries.push_back(entry);
	}
	return entries;
}

//! True when a data-set offset cannot be a block's start: every block outputs a multiple of 512 bytes (its unit
//! count) from offset 0, so one that is not a multiple of 512 lies inside a block (E4c's seek entries).
static bool OffsetInsideBlock(uint64_t logical) {
	return logical % 512 != 0;
}

//! Spec 101 E14: whether entry `i` names the block the entry before it does. SQL Server 2016 names an offset that is a
//! multiple of 512 inside a block so (0x332000 and 0x336000, both the block at 0x86CC0, of 20480 bytes).
static bool SameBlockAsBefore(const std::vector<SeekEntry> &entries, size_t i) {
	return i > 0 && entries[i].physical == entries[i - 1].physical;
}

std::vector<SeekEntry> ReadSeekIndex(const RandomAccess &file, const BlockChain &chain) {
	auto entries = ParseSeekIndex(file, chain.FirstEnd(), chain.start);
	for (size_t i = 0; i < entries.size(); i++) {
		auto &entry = entries[i];
		if (entry.logical >= chain.logical_size) {
			throw FormatError(Where(file, chain.FirstEnd()) + ": a seek index entry past the data set");
		}
		// It must name a chain block whose output starts at its logical offset -- or, for an offset inside a block
		// (E4c), the block that holds it.
		auto block = FindBlock(file, chain, entry.logical);
		entry.inside = block.logical != entry.logical;
		if (block.physical != entry.physical ||
			(entry.inside && !OffsetInsideBlock(entry.logical) && !SameBlockAsBefore(entries, i))) {
			throw FormatError(Where(file, chain.FirstEnd()) + ": a seek index entry (logical " +
							  std::to_string(entry.logical) + ", physical " + std::to_string(entry.physical) +
							  ") that names no block of the chain");
		}
	}
	return entries;
}

// The container's own TAPE block (E13 follow-up, 16 of 16 containers, 2025; every block size, 2026-11-29): a chain
// block at 0x1E0 of its header, one of the backup's blocks of output (4 KB at 4 KB), whose bytes are the TAPE DBLK an
// uncompressed family starts with.
static constexpr uint64_t HEADER_TAPE_AT = 0x1E0;

//! `block`'s payload (`payload`, its bytes on disk) decrypted with `keys` when it is encrypted -- the backup's
//! layer, then the DEK's (E4c), each with the header's IV --: its first `block.plain` bytes, in `scratch`; else
//! `payload` itself.
static const uint8_t *Plaintext(const RandomAccess &file, const ChainBlock &block, const uint8_t *header,
								const uint8_t *payload, const ContainerKeys &keys, std::vector<uint8_t> &scratch) {
	if (!block.Encrypted()) {
		return payload;
	}
	if ((block.BackupLayer() && !keys.backup) || (block.DekLayer() && !keys.dek)) {
		throw FormatError(Where(file, block.physical) + ": an encrypted block, and no key to decrypt it");
	}
	scratch.assign(payload, payload + block.payload);
	if (block.BackupLayer()) {
		DecryptCbc(*keys.backup, header + IV_AT, scratch.data(), scratch.size());
	}
	if (block.DekLayer()) {
		DecryptCbc(*keys.dek, header + IV_AT, scratch.data(), scratch.size());
	}
	return scratch.data();
}

//! The output of the block whose header `block` is (at most a block and an encryption's padding of payload), read,
//! decrypted with `keys` and decoded; `what` names it in an error.
static std::vector<uint8_t> DecodeBlock(const RandomAccess &file, const ChainBlock &block, const BlockDecoder &decoder,
										const ContainerKeys &keys, const char *what) {
	if (block.output == 0) {
		return {};	// a pad block (E4)
	}
	auto bytes = Read(file, block.physical, block.size, what);
	std::vector<uint8_t> scratch;
	const uint8_t *payload = Plaintext(file, block, bytes.data(), bytes.data() + BLOCK_HEADER, keys, scratch);
	std::vector<uint8_t> out(block.output);
	if (block.Stored()) {
		std::memcpy(out.data(), payload, block.output);
	} else if (!decoder) {
		throw FormatError(Where(file, block.physical) + ": " + what + " is compressed, and no decoder for it");
	} else {
		decoder(payload, block.plain, out.data(), block.output);
	}
	return out;
}

std::vector<uint8_t> ReadContainerTape(const RandomAccess &file, const BlockDecoder &decoder, const ContainerKeys &keys,
									   bool tde) {
	const uint64_t label_at = tde ? TDE_TAPE_AT : HEADER_TAPE_AT;
	ChainBlock block;
	// An encrypted, stored container's label is stored too: a block of payload (its output, rounded up to 16), which
	// runs past the header's block into the next, its head SFMB two blocks in (E4b; every block size, 2026-11-29);
	// every other's fits the header. Its bytes the file holds (ReadBlockHeader), at most a block's.
	if (!ReadBlockHeader(file, label_at, 0, block) || block.payload > MAX_BLOCK + 16) {
		throw FormatError(Where(file, label_at) +
						  ": no block holding the media label where every compressed backup keeps it");
	}
	const auto out = DecodeBlock(file, block, decoder, keys, "the media label block");
	if (out.size() < 4 || std::memcmp(out.data(), "TAPE", 4) != 0) {
		throw FormatError(Where(file, label_at) + ": the media label block does not hold a TAPE block");
	}
	return out;
}

void CheckPositionInClear(const RandomAccess &file, bool tde, uint32_t position) {
	const uint64_t label_at = tde ? TDE_TAPE_AT : HEADER_TAPE_AT;
	ChainBlock block;
	// The label's block outputs one of the backup's blocks (ContainerBlockSize checks the two agree).
	if (!ReadBlockHeader(file, label_at, 0, block) || block.output < 512 || block.output > MAX_BLOCK ||
		(block.output & (block.output - 1)) != 0) {
		throw FormatError(Where(file, label_at) +
						  ": no block holding the media label where every compressed backup keeps it");
	}
	uint32_t block_size = block.output;
	std::vector<MtfSetBounds> sets = LocateContainerSets(file, block_size);
	if (sets.empty() && block_size == MediaLabelBytes(512)) {
		// 1 KB of label is a backup in 1 KB blocks, or in 512-byte ones, which its own fields, encrypted, would say:
		// the last block tells -- and in a file cut short 512 finds the head of either.
		block_size = 512;
		sets = LocateContainerSets(file, block_size);
	}
	LocateFilemarks(file, block_size, sets, position);
}

std::vector<uint8_t> ReadChainHead(const RandomAccess &file, const ContainerFilemarks &marks,
								   const BlockDecoder &decoder, const ContainerKeys &keys) {
	const uint64_t start = marks.head + marks.block_size;
	ChainBlock block;
	if (!ReadBlockHeader(file, start, 0, block) || block.payload > MAX_BLOCK + 16) {
		throw FormatError(Where(file, start) + ": no chain block one block after the set's filemark");
	}
	return DecodeBlock(file, block, decoder, keys, "the chain's first block");
}

bool OpenChainFromTail(const RandomAccess &file, const ContainerFilemarks &marks, BlockChain &chain,
					   std::vector<SeekEntry> &seek) {
	const uint64_t start = marks.head + marks.block_size;
	// A data set whose end is in pieces (spec 101 E14): each part has a tail as a whole chain's, the first part's
	// located here.
	const uint64_t tail = marks.pieces.empty() ? marks.tail : marks.pieces.front();
	if (tail == 0 || tail < start + TAIL_RECORD_BYTES) {
		return false;
	}
	const uint64_t record_at = tail - TAIL_RECORD_BYTES;
	auto record = Read(file, record_at, 16, "the container's tail record");
	ByteReader r(record.data(), record.size(), "the container's tail record", record_at);
	if (r.U16(0) != 1 || r.U16(2) != 1) {
		return false;
	}
	const uint64_t back = static_cast<uint64_t>(r.U32(8)) + 8;
	if (back > record_at - start) {
		return false;
	}
	const uint64_t end = record_at - back;
	auto entries = ParseSeekIndex(file, end, start);
	if (entries.empty() || entries.size() != r.U32(4)) {
		return false;
	}
	// The checkpoints: the first block (logical 0) and each entry's block, whose headers must be
	// blocks; the data set's size from walking the trailer, the blocks after the last entry.
	BlockChain located;
	located.start = start;
	ChainBlock block;
	if (!ReadBlockHeader(file, start, 0, block)) {
		return false;
	}
	located.checkpoints.push_back(block);
	// A block takes at least a header and a byte of payload and outputs at most 64 KB (a pad block none), so the data
	// set's offset at a physical offset is bounded: a crafted entry cannot claim more, or wrap.
	auto max_logical = [start](uint64_t physical) { return (physical - start) / (BLOCK_HEADER + 1) * MAX_BLOCK; };
	for (size_t i = 0; i < entries.size(); i++) {
		auto &entry = entries[i];
		if ((OffsetInsideBlock(entry.logical) && located.checkpoints.size() > 1) || SameBlockAsBefore(entries, i)) {
			entry.inside = true;
			// An offset inside a block (E4c): that block is the last checkpoint's, or one the headers after it reach
			// (the trailer's: a few blocks), whose data-set offset the walk gives; its checkpoint the block's start.
			uint32_t n = 0;
			while (block.physical != entry.physical) {
				const uint64_t next = block.Next();
				if (next > entry.physical || ++n > MAX_TRAILER_BLOCKS ||
					!ReadBlockHeader(file, next, block.logical + block.output, block)) {
					throw FormatError(Where(file, entry.physical) + ": a seek index entry at data-set offset " +
									  std::to_string(entry.logical) + " whose block the chain does not reach");
				}
			}
			if (entry.logical <= block.logical || entry.logical >= block.logical + block.output) {
				throw FormatError(Where(file, entry.physical) + ": a seek index entry at data-set offset " +
								  std::to_string(entry.logical) + ", outside the block it names");
			}
			if (located.checkpoints.back().physical != block.physical) {
				located.checkpoints.push_back(block);
			}
			continue;
		}
		if (entry.logical == 0) {
			throw FormatError(Where(file, entry.physical) +
							  ": a seek index entry at data-set offset 0, where the chain's first block is");
		}
		if (entry.logical > max_logical(entry.physical)) {
			throw FormatError(Where(file, entry.physical) + ": a seek index entry at data-set offset " +
							  std::to_string(entry.logical) + ", more than the blocks before it can hold");
		}
		if (!ReadBlockHeader(file, entry.physical, entry.logical, block)) {
			throw FormatError(Where(file, entry.physical) + ": a seek index entry that names no block");
		}
		located.checkpoints.push_back(block);
	}
	uint64_t at = block.Next();
	uint64_t logical = block.logical + block.output;
	for (uint32_t n = 0; at < end; n++) {
		if (n == MAX_TRAILER_BLOCKS) {
			// Not the layout of the samples (2 to 6 blocks): walk the chain instead.
			return false;
		}
		if (!ReadBlockHeader(file, at, logical, block)) {
			throw FormatError(Where(file, at) + ": the chain's trailer does not end where its tail says");
		}
		logical += block.output;
		at = block.Next();
	}
	if (at != end) {
		throw FormatError(Where(file, at) + ": the chain's last block runs past where its tail says it ends");
	}
	if (logical > max_logical(end)) {
		throw FormatError(Where(file, end) + ": a data set larger than its chain's blocks can hold");
	}
	located.logical_size = logical;
	located.end = end;
	WalkPieces(file, marks, located);
	chain = std::move(located);
	seek = std::move(entries);
	return true;
}

static uint64_t NextStreamId() {
	static std::atomic<uint64_t> next{1};
	return next.fetch_add(1);
}

ContainerStream::ContainerStream(const RandomAccess &file, BlockChain chain, BlockDecoder decoder, ContainerKeys keys)
	: file_(file),
	  chain_(std::move(chain)),
	  decoder_(std::move(decoder)),
	  keys_(std::move(keys)),
	  name_(file.Name() + " (data set)"),
	  id_(NextStreamId()) {
	spans_.reserve(chain_.checkpoints.size());
	for (const auto &checkpoint : chain_.checkpoints) {
		std::unique_ptr<Span> span(new Span());
		Mark start;
		start.physical = checkpoint.physical;
		start.logical = checkpoint.logical;
		span->marks.push_back(start);
		span->frontier = start;
		span->walked.store(start.logical, std::memory_order_relaxed);
		spans_.push_back(std::move(span));
	}
}

//! The bytes of `file` a thread read last, by the stream's id (§ Scan: a thread keeps what it read):
//! READ_WINDOW bytes read at once, so the headers a walk reads and the payloads of the blocks that
//! follow one another are read in a few reads, not one a header and one a block. Two of them a thread, of two streams:
//! a recovery reads a log backup's records and another file's pages by turns, and each threw the other's window out
//! (spec 090 C3: a 20 MB log read as 175 MB). At most twice READ_WINDOW a thread (a block is at most 64 KiB): its bytes
//! the stream's until the thread reads another's, its capacity the thread's for its life (spec 085 § Resources).
static constexpr size_t READ_WINDOW = 256 << 10;

const uint8_t *ContainerStream::Window(uint64_t at, size_t count) const {
	struct ThreadWindow {
		uint64_t stream = 0;
		uint64_t base = 0;
		std::vector<uint8_t> bytes;
	};
	struct ThreadWindows {
		ThreadWindow windows[2];
		size_t last = 0;  // the one used last
	};
	static thread_local ThreadWindows mine;
	if (mine.windows[mine.last].stream != id_) {
		mine.last = 1 - mine.last;	// this stream's, or the one used longest ago
	}
	ThreadWindow &window = mine.windows[mine.last];
	if (window.stream == id_ && at >= window.base && count <= window.bytes.size() &&
		at - window.base <= window.bytes.size() - count) {
		return window.bytes.data() + (at - window.base);
	}
	if (at > file_.Size() || count > file_.Size() - at) {
		throw FormatError(Where(file_, at) + ": " + std::to_string(count) + " bytes that run past the end of the " +
						  std::to_string(file_.Size()) + "-byte file");
	}
	const size_t n = static_cast<size_t>(std::max<uint64_t>(count, std::min<uint64_t>(READ_WINDOW, file_.Size() - at)));
	window.stream = 0;	// not this stream's while the read may throw
	window.bytes.resize(n);
	file_.ReadAt(at, window.bytes.data(), n);
	window.stream = id_;
	window.base = at;
	return window.bytes.data();
}

ContainerStream::Shared ContainerStream::RecentLocked(uint64_t logical) const {
	for (const auto &d : recent_) {
		if (d && logical >= d->block.logical && logical < d->block.logical + d->block.output) {
			return d;
		}
	}
	return nullptr;
}

ContainerStream::Shared ContainerStream::Decode(const ChainBlock &block) const {
	return DecodeBytes(block, Window(block.physical, block.size));
}

ContainerStream::Shared ContainerStream::DecodeBytes(const ChainBlock &block, const uint8_t *bytes) const {
	auto d = std::make_shared<DecodedBlock>();
	if (block.output == 0) {
		d->block = block;  // a pad block (E4): nothing to decode
		return d;
	}
	// An encrypted block's plaintext in a buffer of the thread's own (the window's bytes are kept for the
	// next read and must stay the file's).
	static thread_local std::vector<uint8_t> scratch;
	const uint8_t *payload = Plaintext(file_, block, bytes, bytes + BLOCK_HEADER, keys_, scratch);
	d->output.resize(block.output);
	if (block.Stored()) {
		std::memcpy(d->output.data(), payload, block.output);
	} else {
		if (!decoder_) {
			throw FormatError(Where(file_, block.physical) +
							  ": a compressed block, and no decoder for this container's algorithm");
		}
		decoder_(payload, block.plain, d->output.data(), block.output);
	}
	d->block = block;
	return d;
}

void ContainerStream::KeepLocked(Shared decoded) const {
	for (const auto &d : recent_) {
		if (d && d->block.physical == decoded->block.physical) {
			return;
		}
	}
	recent_[next_slot_] = std::move(decoded);
	next_slot_ = (next_slot_ + 1) % recent_.size();
}

uint64_t ContainerStream::FileAtOrBefore(uint64_t logical) const {
	auto it = std::upper_bound(chain_.checkpoints.begin(), chain_.checkpoints.end(), logical,
							   [](uint64_t l, const ChainBlock &b) { return l < b.logical; });
	if (it == chain_.checkpoints.begin()) {
		return chain_.start;
	}
	Span &span = *spans_[static_cast<size_t>(it - chain_.checkpoints.begin()) - 1];
	std::lock_guard<std::mutex> guard(span.lock);
	if (logical >= span.frontier.logical) {
		return span.frontier.physical;
	}
	auto mark = std::upper_bound(span.marks.begin(), span.marks.end(), logical,
								 [](uint64_t l, const Mark &m) { return l < m.logical; });
	return (mark - 1)->physical;  // marks[0] is the checkpoint, at or before `logical`
}

namespace {

//! Spec 097 task 5: a container's data set read in order, its file read ahead. A read's file bytes start where the
//! chain's reads of it do (FileAtOrBefore), and are at most its output, a share more for the blocks' headers (an
//! encrypted block's padding among them), and `slack`: the distance from a mark, and a block either side.
class ChainReadsInOrder : public InOrderReads {
public:
	ChainReadsInOrder(const ContainerStream &stream, std::unique_ptr<InOrderReads> file, uint64_t slack)
		: stream_(stream), file_(std::move(file)), slack_(slack) {}
	void Before(uint64_t offset, uint64_t count) override {
		// The larger of this and the last: a read that walked less than a mark past the frontier leaves the next one
		// behind the frontier, at the mark before it. Still at or before the read's block, which is past the last's.
		at_ = std::max(at_, stream_.FileAtOrBefore(offset));
		file_->Before(at_, count + count / 16 + slack_);
	}

private:
	const ContainerStream &stream_;
	std::unique_ptr<InOrderReads> file_;
	const uint64_t slack_;
	uint64_t at_ = 0;
};

}  // namespace

std::unique_ptr<InOrderReads> ContainerStream::ReadInOrder(uint64_t from, uint64_t to) const {
	return ReadInOrderAmong(from, to, 1);
}

std::unique_ptr<InOrderReads> ContainerStream::ReadInOrderAmong(uint64_t from, uint64_t to, uint32_t readers) const {
	if (from >= to || from >= chain_.logical_size) {
		return nullptr;
	}
	const uint64_t slack = MARK_BYTES + 2 * (BLOCK_HEADER + (64 << 10) + 64);
	const uint64_t start = FileAtOrBefore(from);
	// Its blocks lie in the file in their order, up to the chain's end; no farther than its bytes could reach (a tail
	// is the chain's end, but nothing past what it could hold is read ahead for it).
	const uint64_t length = to - from;
	const uint64_t stop = std::min(chain_.end, start + length + length / 16 + slack);
	auto file = file_.ReadInOrderAmong(start, stop, readers);
	if (!file) {
		return nullptr;
	}
	return std::unique_ptr<InOrderReads>(new ChainReadsInOrder(*this, std::move(file), slack));
}

uint64_t ContainerStream::SpanStop(size_t i) const {
	return chain_.StopAfter(i);
}

ChainBlock ContainerStream::HeaderAt(uint64_t at, uint64_t logical, uint64_t stop) const {
	ChainBlock block;
	if (at >= stop || !ParseBlockHeader(file_, Window(at, BLOCK_HEADER), at, logical, block)) {
		throw FormatError(Where(file_, at) + ": no block of the chain where its span (to offset " +
						  std::to_string(stop) + ") goes on");
	}
	return block;
}

void ContainerStream::WalkOnLocked(size_t i, Span &span, uint64_t logical) const {
	// On from the frontier, a header at a time from the thread's window, until the block holding
	// `logical` is walked or the span ends. The walk must land on the next checkpoint at its data-set
	// offset, so a span walked to its end confirms the checkpoint after it (a seek index entry's
	// logical offset is otherwise trusted). The frontier moves a block at a time: a walk that throws
	// leaves the span as walked so far, and the next read throws at the same header.
	const uint64_t stop = SpanStop(i);
	const bool last = i + 1 == chain_.checkpoints.size();
	while (!span.complete && span.frontier.logical <= logical) {
		const Mark at = span.frontier;
		const ChainBlock block = HeaderAt(at.physical, at.logical, stop);
		if (at.physical - span.marks.back().physical >= MARK_BYTES) {
			span.marks.push_back(at);
		}
		Mark next;
		next.physical = block.Next();
		next.logical = at.logical + block.output;
		if (next.physical > stop ||
			(next.physical == stop && !last && next.logical != chain_.checkpoints[i + 1].logical)) {
			throw FormatError(Where(file_, next.physical) +
							  ": the chain's blocks do not reach the checkpoint at offset " + std::to_string(stop) +
							  " where it says");
		}
		span.frontier = next;
		span.complete = next.physical == stop;
		span.walked.store(next.logical, std::memory_order_release);
	}
}

ChainBlock ContainerStream::Locate(uint64_t logical) const {
	if (logical >= chain_.logical_size) {
		throw FormatError("backup file \"" + file_.Name() + "\": data-set offset " + std::to_string(logical) +
						  " is past its " + std::to_string(chain_.logical_size) + " bytes");
	}
	auto it = std::upper_bound(chain_.checkpoints.begin(), chain_.checkpoints.end(), logical,
							   [](uint64_t l, const ChainBlock &b) { return l < b.logical; });
	if (it == chain_.checkpoints.begin()) {
		throw FormatError("backup file \"" + file_.Name() + "\": a block chain with no checkpoint at or before " +
						  std::to_string(logical));
	}
	const size_t i = static_cast<size_t>(it - chain_.checkpoints.begin()) - 1;
	Span &span = *spans_[i];
	const uint64_t stop = SpanStop(i);
	// The thread's last block located, when it lies in this span at or before `logical`: a scan reads
	// its blocks one after another, so the walk on from it to the next block or so is a header or two,
	// and needs no lock while `logical` is behind the frontier (every block before it was walked and
	// confirmed). Farther on (the thread's next unit, past the units the others claimed) the nearest
	// mark is looked up instead: a walk from the last block would read every byte between through
	// the window (measured: 1 s more of the kernel's time on a 16-task scan of an 8 GB heap).
	struct LastLocated {
		uint64_t stream = 0;
		ChainBlock block;
	};
	static thread_local LastLocated last;
	const bool last_here = last.stream == id_ && last.block.physical >= chain_.checkpoints[i].physical &&
						   last.block.physical < stop && last.block.logical <= logical;
	if (last_here && logical < last.block.logical + last.block.output) {
		return last.block;
	}
	Mark from;
	if (last_here && logical - last.block.logical < static_cast<uint64_t>(last.block.output) + NEAR_OUTPUT &&
		logical < span.walked.load(std::memory_order_acquire)) {
		from.physical = last.block.Next();
		from.logical = last.block.logical + last.block.output;
	} else {
		{
			std::lock_guard<std::mutex> guard(span.lock);
			if (logical >= span.frontier.logical) {
				WalkOnLocked(i, span, logical);
				if (logical >= span.frontier.logical) {
					throw FormatError(Where(file_, span.frontier.physical) +
									  ": no block of the chain holds data-set offset " + std::to_string(logical) +
									  " (the file changed since it was opened?)");
				}
			}
			auto mark = std::upper_bound(span.marks.begin(), span.marks.end(), logical,
										 [](uint64_t l, const Mark &m) { return l < m.logical; });
			from = *(mark - 1);	 // marks[0] is the checkpoint, at or before `logical`
		}
		if (last_here && last.block.physical >= from.physical) {
			from.physical = last.block.Next();
			from.logical = last.block.logical + last.block.output;
		}
	}
	for (;;) {
		const ChainBlock block = HeaderAt(from.physical, from.logical, stop);
		if (logical < from.logical + block.output) {
			last.stream = id_;
			last.block = block;
			return block;
		}
		from.physical = block.Next();
		from.logical += block.output;
	}
}

bool ContainerStream::PlaceByStride(uint64_t from, uint64_t to) const {
	if (decoder_ || to <= from) {
		// A compressed container's blocks may be shorter than their output: their sums prove nothing.
		return false;
	}
	const ChainBlock *end = nullptr;
	for (const auto &checkpoint : chain_.checkpoints) {
		if (checkpoint.logical == to) {
			end = &checkpoint;
		}
	}
	if (!end) {
		return false;
	}
	ChainBlock first;
	try {
		first = Locate(from);
	} catch (FormatError &) {
		return false;  // the reads that need it say why
	}
	if (first.logical != from || !first.Stored() || first.output != MAX_BLOCK || first.physical >= end->physical) {
		return false;
	}
	const uint64_t size = first.size;
	if ((end->physical - first.physical) % size != 0) {
		return false;
	}
	const uint64_t count = (end->physical - first.physical) / size;
	if ((to - from) / first.output != count || (to - from) % first.output != 0) {
		return false;
	}
	std::lock_guard<std::mutex> guard(runs_lock_);
	const RunList *current = runs_.load(std::memory_order_acquire);
	std::unique_ptr<RunList> next(current ? new RunList(*current) : new RunList());
	for (const auto &run : *next) {
		if (run->first.physical == first.physical) {
			return true;  // placed already
		}
	}
	auto run = std::make_shared<StrideRun>();
	run->first = first;
	run->count = count;
	next->push_back(std::move(run));
	// Owned before it is published: a push_back that throws must not leave runs_ naming a freed list.
	const RunList *published = next.get();
	run_lists_.push_back(std::move(next));
	runs_.store(published, std::memory_order_release);
	return true;
}

bool ContainerStream::Placed(uint64_t logical, ChainBlock &block, const StrideRun *&run) const {
	const RunList *runs = runs_.load(std::memory_order_acquire);
	if (!runs) {
		return false;
	}
	for (const auto &r : *runs) {
		const ChainBlock &first = r->first;
		if (logical < first.logical || (logical - first.logical) / first.output >= r->count ||
			r->broken.load(std::memory_order_relaxed)) {
			continue;
		}
		const uint64_t k = (logical - first.logical) / first.output;
		block = first;
		block.physical = first.physical + k * first.size;
		block.logical = first.logical + k * first.output;
		run = r.get();
		return true;
	}
	return false;
}

bool ContainerStream::PrefetchPlaced(uint64_t logical, uint64_t count) const {
	std::vector<uint8_t> bytes;
	const uint64_t end = logical + count;
	while (logical < end) {
		ChainBlock block;
		const StrideRun *run = nullptr;
		if (!Placed(logical, block, run)) {
			return false;
		}
		// DecodePlaced's read, the same bytes: its header checked there, where the block is decoded.
		const uint64_t n = block.size;
		if (block.physical > file_.Size() || n > file_.Size() - block.physical) {
			return false;
		}
		bytes.resize(static_cast<size_t>(n));
		file_.ReadAt(block.physical, bytes.data(), bytes.size());
		logical = block.logical + block.output;
	}
	return true;
}

ContainerStream::Shared ContainerStream::DecodePlaced(const ChainBlock &block, const StrideRun &run) const {
	// Its own bytes, not the thread's window: a block placed by arithmetic is read where it is wanted, as a plain
	// backup's group is (a window is 256 KB: four blocks fetched for one over a remote file).
	static thread_local std::vector<uint8_t> bytes;
	const uint64_t n = block.size;
	ChainBlock read;
	bool same = false;
	if (block.physical <= file_.Size() && n <= file_.Size() - block.physical) {
		bytes.resize(static_cast<size_t>(n));
		file_.ReadAt(block.physical, bytes.data(), bytes.size());
		try {
			same = ParseBlockHeader(file_, bytes.data(), block.physical, block.logical, read) &&
				   read.kind == block.kind && read.payload == block.payload && read.output == block.output;
		} catch (FormatError &) {
			same = false;
		}
	}
	if (!same) {
		// Not the run's block where the arithmetic put it: the run is given up, the chain walked from here on.
		run.broken.store(true, std::memory_order_relaxed);
		return nullptr;
	}
	placed_reads_.fetch_add(1, std::memory_order_relaxed);
	return DecodeBytes(read, bytes.data());
}

uint64_t ContainerStream::MarkCount() const {
	uint64_t n = 0;
	for (const auto &span : spans_) {
		std::lock_guard<std::mutex> guard(span->lock);
		n += span->marks.size();
	}
	return n;
}

uint64_t ContainerStream::WalkedBytes() const {
	uint64_t n = 0;
	for (const auto &span : spans_) {
		std::lock_guard<std::mutex> guard(span->lock);
		n += span->frontier.physical - span->marks.front().physical;
	}
	return n;
}

void ContainerStream::ReadAt(uint64_t offset, uint8_t *dest, size_t count) const {
	if (offset > chain_.logical_size || count > chain_.logical_size - offset) {
		throw FormatError("backup file \"" + file_.Name() + "\": a read past the end of its data set");
	}
	// The thread's last block (§ Scan: each thread keeps its last block, at most 64 KB), by this
	// stream's id: a read in the block the thread read last -- the next page of a run, a page of the
	// group its search just probed -- takes no lock. Held weakly: the recent blocks own it, so it goes
	// with the stream (or when evicted), never kept by a worker thread past its backup (review).
	struct LastBlock {
		uint64_t stream = 0;
		std::weak_ptr<const DecodedBlock> block;
	};
	static thread_local LastBlock last;
	while (count > 0) {
		Shared d;
		if (last.stream == id_) {
			d = last.block.lock();
			if (d && (offset < d->block.logical || offset >= d->block.logical + d->block.output)) {
				d.reset();
			}
		}
		if (!d) {
			{
				std::lock_guard<std::mutex> guard(lock_);
				d = RecentLocked(offset);
			}
			if (!d) {
				// Placed by arithmetic (D3), else located (its span's lock held only to look a mark up or walk on),
				// read and decoded with no lock.
				ChainBlock placed;
				const StrideRun *run = nullptr;
				if (Placed(offset, placed, run)) {
					d = DecodePlaced(placed, *run);
				}
				if (!d) {
					d = Decode(Locate(offset));
				}
				std::lock_guard<std::mutex> guard(lock_);
				KeepLocked(d);
			}
			last.stream = id_;
			last.block = d;
		}
		const size_t within = static_cast<size_t>(offset - d->block.logical);
		const size_t n = std::min(count, static_cast<size_t>(d->block.output) - within);
		std::memcpy(dest, d->output.data() + within, n);
		dest += n;
		offset += n;
		count -= n;
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
