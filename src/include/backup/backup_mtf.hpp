//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_mtf.hpp
//
// Spec 085 task 3: the Microsoft Tape Format walk of one family file (or of a compressed
// container's logical stream, task 4). A descriptor block (DBLK) is a 52-byte common header with
// an XOR checksum, its block-specific bytes, then streams (22-byte headers, checksummed) up to an
// SPAD; the next DBLK starts where the SPAD's data ends; an SFMB is TAPE's soft-filemark size
// long. Walked strictly by those lengths, with no resync: a DBLK that does not validate where the
// previous one ended is a FormatError (spec 085 § Rules, MTF). DuckDB-free (D15).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

//! Spec 097 task 5: a range of a stream read in order, start to end (a log tail), telling the layer below where its
//! reads are about to be, so that layer reads ahead of them where that pays (RandomAccess::ReadInOrder).
class InOrderReads {
public:
	virtual ~InOrderReads() {}
	//! [offset, offset + count) of the stream is read next; offsets never go back.
	virtual void Before(uint64_t offset, uint64_t count) = 0;
};

//! Positional reads of one file (or logical stream). DuckDB-free, so the parsers and their fuzz
//! harnesses read memory; the extension adapts ByteSource to it.
class RandomAccess {
public:
	virtual ~RandomAccess() {}
	virtual uint64_t Size() const = 0;
	//! Exactly `count` bytes at `offset` into `dest`; the caller has checked the bounds.
	virtual void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const = 0;
	//! The file's name, for errors.
	virtual const std::string &Name() const = 0;
	//! Spec 097 task 5: [from, to) of this stream is to be read in order, start to end. What the reader tells where it
	//! reads, so the reads ahead of it are fetched while it parses; null (this default: memory, a test's access) where
	//! nothing reads ahead. Lives no longer than the reads it serves.
	virtual std::unique_ptr<InOrderReads> ReadInOrder(uint64_t from, uint64_t to) const {
		(void)from;
		(void)to;
		return nullptr;
	}
	//! Spec 101 part 4: ReadInOrder for one of `readers` streams read side by side in turn (a striped set's families,
	//! its log dealt in units between them): what it reads ahead bounded to a `readers`-th of one stream's, but never
	//! less than what one read needs, so the set holds about what one file would (more where many readers share a small
	//! bound). This default ignores `readers`.
	virtual std::unique_ptr<InOrderReads> ReadInOrderAmong(uint64_t from, uint64_t to, uint32_t readers) const {
		(void)readers;
		return ReadInOrder(from, to);
	}
	//! Spec 101 part 5: what a log block of `size` bytes read from this stream needs once its sector parity is put
	//! back, before its records are read -- a TDE database's encrypted block decrypted (TdeLog). Nothing by default.
	virtual void UnsealLogBlock(uint8_t *block, size_t size, size_t header_bytes) const {
		(void)block;
		(void)size;
		(void)header_bytes;
	}
};

//! RandomAccess over bytes in memory (tests, fuzz harnesses, a decompressed header region).
class MemoryAccess : public RandomAccess {
public:
	MemoryAccess(std::string name, const uint8_t *data, size_t size)
		: name_(std::move(name)), data_(data), size_(size) {}
	uint64_t Size() const override {
		return size_;
	}
	void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override;
	const std::string &Name() const override {
		return name_;
	}

private:
	std::string name_;
	const uint8_t *data_;
	size_t size_;
};

struct MtfStream {
	std::string id;
	uint16_t fs_attributes = 0;
	uint16_t media_attributes = 0;
	uint16_t encryption = 0;
	uint16_t compression = 0;
	uint64_t header_offset = 0;
	uint64_t data_offset = 0;
	uint64_t length = 0;
};

//! Spec 101 part 4 (E2): an MSTL block's bytes the log range it names lies in (the VLF's at @92 .. @111). The walk
//! keeps its block-specific part whole, to its first stream (596 bytes measured), where a TDE database's VLF names its
//! DEK too (part 5, E3: from @132); one longer than MSTL_KEPT_BYTES keeps this much only.
constexpr size_t MSTL_HEADER_BYTES = 112;
constexpr size_t MSTL_KEPT_BYTES = 4096;

struct ContentKey;	// backup_crypto.hpp

//! Spec 101 part 2 (E4, E5): a file of a memory-optimized filegroup's container, as the PH6S block's tree carries it:
//! its pieces, each where it lies in the file and in the stream. A file with no bytes is not kept.
struct ContainerPiece {
	uint64_t file_offset = 0;
	uint64_t data_offset = 0;
	uint64_t length = 0;
	//! What it is read from: a striped set's files lie in any of its families (AddContainerFiles).
	const RandomAccess *stream = nullptr;
};
struct ContainerFile {
	std::string path;  // "/$HKv2/{guid}.hkckp"; a code unit past ASCII is '?'
	uint64_t size = 0;
	std::vector<ContainerPiece> pieces;
	//! The DEK its segments are encrypted under (a TDE database's backup carrying them as on disk); null in clear.
	std::shared_ptr<const ContentKey> key;
};

//! Spec 101 (E8): the name of a FILESTREAM column's value's file, the LSN that made it.
struct FileStreamName {
	uint32_t vlf = 0;
	uint32_t block = 0;
	uint16_t slot = 0;
	bool operator==(const FileStreamName &o) const {
		return vlf == o.vlf && block == o.block && slot == o.slot;
	}
	bool operator<(const FileStreamName &o) const {
		return vlf != o.vlf ? vlf < o.vlf : block != o.block ? block < o.block : slot < o.slot;
	}
	//! 00000027-000001c8-003b, as its file is called.
	std::string Text() const;
};
//! A piece of one, as a PH6S block's tree carries it (one of no bytes for an empty file): a database holds millions, so
//! its path is kept as a hash alone, to tell one file carried twice from two files of one LSN (FileStreams).
struct FileStreamPiece {
	FileStreamName name;
	uint32_t length = 0;
	uint64_t size = 0;	// the whole file's
	uint64_t file_offset = 0;
	uint64_t data_offset = 0;
	uint64_t path_hash = 0;	 // FNV-1a of the path the tree gives
	//! What it is read from (FileStreams::Add).
	const RandomAccess *stream = nullptr;
};

struct MtfBlock {
	std::string type;
	uint64_t offset = 0;
	uint32_t attributes = 0;
	uint16_t first_event = 0;
	uint8_t string_type = 0;
	//! For TAPE, SSET and VOLB the block's bytes [offset, offset + first_event): the common header
	//! and the block-specific part, where their strings live (tape addresses are block-relative).
	//! An MSTL keeps them too, up to MSTL_KEPT_BYTES (spec 101 parts 4-5: the log range it describes, ReadLogRange, and
	//! its VLF's DEK, ReadLogDek), read with its common header. Every other block keeps its 52-byte common header only.
	std::vector<uint8_t> header;
	std::vector<MtfStream> streams;
	//! A PH6S block's files that have bytes (spec 101 part 2); empty for every other block.
	std::vector<ContainerFile> container_files;
	//! And its FILESTREAM columns' values' files (E8), apart.
	std::vector<FileStreamPiece> file_streams;
	//! Where the next block starts.
	uint64_t end = 0;

	//! The first stream named `id`, or null.
	const MtfStream *Stream(const char *id) const;
};

struct MtfLayout {
	std::vector<MtfBlock> blocks;
	//! True when the walk read a whole family file (TAPE first); false for a compressed container's
	//! logical stream, the MTF data set, which starts at SSET (spec 085 § Rules, MSSQLBAK).
	bool has_tape = true;
	//! TAPE's soft_filemark_block_size × 512: an SFMB's length.
	uint32_t soft_filemark_bytes = 0;

	//! The first block of `type`, or null.
	const MtfBlock *Find(const char *type) const;
	//! Every block of `type`.
	std::vector<const MtfBlock *> FindAll(const char *type) const;
};

//! The bytes a media label (the TAPE block) takes in a backup of `block_size` blocks: a block, and two at 512 bytes --
//! never less than 1 KB (measured 2026-12-27 on 2022: plain and in a container, every form; spec 101). What the media
//! add to the first set's BackupSize, whichever way the file is laid out.
constexpr uint32_t MediaLabelBytes(uint32_t block_size) {
	return block_size < 1024 ? 1024 : block_size;
}

//! The blocks of `file`, from offset 0 to its end exactly. Every header's checksum is checked;
//! the first block must be TAPE; any length that leaves the file, a block that does not advance,
//! or a header that does not validate is a FormatError naming the file and the offset.
MtfLayout WalkMtf(const RandomAccess &file);

//! The blocks of a compressed container's logical stream: the MTF data set, SSET first and no
//! TAPE or SFMB in it (an SFMB in it is refused). The same strict rules otherwise.
//! `block_size` is the container's (ContainerBlockSize), its layout's soft filemark.
MtfLayout WalkMtfDataSet(const RandomAccess &stream, uint32_t block_size);
//! The TAPE block alone at the start of `tape`, its streams to its SPAD: a compressed container
//! keeps it in its header, outside its data set (E13 follow-up, task 9).
MtfLayout WalkMtfTape(const RandomAccess &tape);

//! Spec 101 D2 (E1): where a backup set of a file lies. Each set adds two filemarks, one after its data and one after
//! its ESET, in plain media and containers alike: set k (from 1) starts one block after filemark 2k-2 (the head SFMB,
//! for the first), its data ends at filemark 2k-1, and filemark 2k closes it (the file's last block, for the last).
struct MtfSetBounds {
	uint64_t before = 0;  // the filemark before the set: the head SFMB, or the previous set's closing one
	uint64_t tail = 0;	  // the filemark after its data
	uint64_t close = 0;	  // the filemark after its ESET: the set ends where this block ends
	//! Spec 101 E14: the filemarks inside its data, before `tail`: a container whose data's end is written in pieces,
	//! each after a filemark of its own (LocateContainerSets). Empty in every other file.
	std::vector<uint64_t> pieces;
};
//! Every set of `file`, from the filemark list of its last block: an SFMB names every filemark before it (u32 its
//! entries in use at +56, u32 where they start at +60, u64 offsets, the latest first). `block_bytes` is a filemark's
//! length (a plain file's TAPE soft filemark, a container's block size); `heads` the offsets the form allows its first
//! filemark at. Empty when the last block is no SFMB listing an even number of filemarks, ascending, at block
//! boundaries below it, the first in `heads` (a file cut short, or still being written). Reads the last block only.
std::vector<MtfSetBounds> LocateMtfSets(const RandomAccess &file, uint32_t block_bytes,
										const std::vector<uint64_t> &heads);
//! The filemarks LocateMtfSets pairs, ascending, less the last block's own; empty where it finds none.
std::vector<uint64_t> LocateFilemarkList(const RandomAccess &file, uint32_t block_bytes,
										 const std::vector<uint64_t> &heads);
//! The sets of `marks` (LocateFilemarkList's) from the one whose `before` is marks[from], two filemarks a set, added to
//! `sets`; false, nothing added, when they do not pair. `last` is the file's last block.
bool PairFilemarks(const std::vector<uint64_t> &marks, size_t from, uint64_t last, std::vector<MtfSetBounds> &sets);
//! Spec 101 D2: where the sets of a plain family file lie, located once for every set read of it (oluies's review of
//! #815, (4): each position located them again). From the last block's filemark list (LocateMtfSets), else from a walk
//! of the file from its start as far as its blocks read, each set taken by its SSET: a set whose closing SFMB the walk
//! did not reach (a file cut short, or a set still being written) is not one of its sets -- except a file's only set
//! walked to the file's end, read as before (no set can follow a set not closed). A file whose one set does not read
//! whole is a FormatError, its walk's.
struct MtfFileSets {
	//! The TAPE block alone: the soft filemark's size.
	MtfLayout tape;
	//! The sets the list places; empty when the file has no list.
	std::vector<MtfSetBounds> bounds;
	//! No list: the file's blocks as far as they read, the indices of its SSETs among them, and the walk's error where
	//! it stopped (empty when it reached the file's end).
	MtfLayout walked;
	std::vector<size_t> ssets;
	std::string cut;
	//! No list, and the walk is the file's one set, read as a file of one set always was.
	bool walked_whole = false;
	//! The file's count of (whole) sets.
	uint32_t count = 0;
	//! False when a set may follow them: the walk stopped at a block that did not read, or past a set not closed.
	bool all = true;
};
MtfFileSets LocateMtfFileSets(const RandomAccess &file);
//! Spec 101 D2: the blocks of set `position` (from 1) of a family file whose sets are `sets`: TAPE, the head SFMB, then
//! the set's own, from its SSET to the end of its closing SFMB -- the layout a file of that set alone has, whatever
//! sets stand before or after it; only the set is walked. A position past the sets, or an SSET whose data set number
//! (u16 at +62) is not the position, is a FormatError naming the file.
MtfLayout WalkMtfSet(const RandomAccess &file, const MtfFileSets &sets, uint32_t position);
//! The same, the file's sets located first: `sets`, when given, is the file's count of (whole) sets; `all_sets` false
//! when a set may follow them (MtfFileSets).
MtfLayout WalkMtfSet(const RandomAccess &file, uint32_t position, uint32_t *sets = nullptr, bool *all_sets = nullptr);
//! The header bytes of set `position`'s SSET block (its first stream's offset of them, as a walk keeps them), read
//! where `sets` places it -- one block after the filemark before it -- or taken from the walk; a FormatError when no
//! descriptor block is there or it is no SSET. What a refresh asks of a set read before (oluies's review of #815, (4)).
std::vector<uint8_t> SsetHeaderOf(const RandomAccess &file, const MtfFileSets &sets, uint32_t position);
//! Spec 101: the data set number of the SSET block `sset` (u16 at +62: RESTORE HEADERONLY's Position).
uint32_t DataSetNumber(const MtfBlock &sset);
//! MTF's header checksum: the XOR of the 16-bit little-endian words of the first `count` bytes (a descriptor block's
//! 50, a stream header's 20), compared with the u16 stored right after them. One function, so that a reader of an
//! SSET's identity (ReadSsetIdentity) and the walk cannot disagree on it (oluies's review of #819, (5)).
uint16_t MtfChecksum(const uint8_t *bytes, size_t count);

//! A stream's data, at most `max_bytes` of it (a FormatError when it is longer: a header stream
//! the format keeps small, read whole).
std::vector<uint8_t> ReadStreamData(const RandomAccess &file, const MtfStream &stream, size_t max_bytes);

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
