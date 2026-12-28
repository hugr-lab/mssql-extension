//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/backup_container.hpp
//
// Spec 085 task 4: the MSSQLBAK container SQL Server writes for a compressed (or encrypted)
// backup, laid out in the backup's blocks (BLOCKSIZE, ContainerBlockSize: 4 KB on a disk of 4 KB sectors, 64 KB
// for BACKUP TO URL). A header ("MSSQLBAK", version, flags) with the media label, a plain SFMB at the first
// block past them (the second at 4 KB; spec 101 E17 for less), then from the next a chain of blocks back to back -- a
// 28-byte header (kind, output size in 512-byte units, payload length) and its payload -- whose outputs, concatenated,
// are the MTF data set (SSET .. MSLS) of an uncompressed backup. After the chain a seek index names the blocks that
// start a few MTF positions (the end of each data pass, the trailer): spec 085 § Rules (MSSQLBAK), task 4.
//
// The chain index keeps a checkpoint every 64 blocks and at most one per 1 MiB of file (D4a); a
// stream walks the span after a checkpoint as far as it is read, keeping a mark every 256 KiB of
// the file it walked (a chain located from its tail starts with block 0 and the seek index's
// entries). Decompression is the caller's (XPRESS task 5, ZSTD task 6, QAT_DEFLATE spec 101 E9). DuckDB-free.
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_crypto.hpp"
#include "backup/backup_mtf.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {

enum class CompressionAlgorithm : uint8_t { None, MsXpress, Zstd, QatDeflate };

const char *CompressionAlgorithmName(CompressionAlgorithm algorithm);

struct ContainerHeader {
	uint32_t version = 0;
	uint32_t flags = 0;
	bool compressed = false;
	bool encrypted = false;
	CompressionAlgorithm algorithm = CompressionAlgorithm::None;
	//! An encrypted backup's encryptor thumbprint (20 bytes at 0x18, E4); zeros otherwise.
	std::array<uint8_t, 20> encryptor_thumbprint{};
	//! Spec 087: an encrypted backup's wrapped key (u32 length after the thumbprint, then the blob: the
	//! certificate's modulus size, 384 for RSA-3072, E4); empty otherwise.
	std::vector<uint8_t> wrapped_key;
	//! Spec 087 E4c: a TDE database's compressed backup (flag bits 0x8 | 0x20, SQL Server 2019 on; 0x8 | 0x10, 2016 and
	//! 2017: spec 101 E14): its blocks are encrypted under the
	//! database's DEK, which the header keeps wrapped at 0x214 (u32 20, the TDE certificate's thumbprint, u32 the
	//! wrapped length, the blob); the pages in its data set are in clear.
	bool tde = false;
	std::array<uint8_t, 20> tde_thumbprint{};
	std::vector<uint8_t> wrapped_dek;
};

//! Spec 087: a container's content keys -- the backup's own (BACKUP ... WITH ENCRYPTION) and, for a TDE
//! database's compressed backup (E4c), the DEK -- each null when the container has no such layer.
struct ContainerKeys {
	std::shared_ptr<const ContentKey> backup;
	std::shared_ptr<const ContentKey> dek;
};

//! True when `file` starts with the container's magic (and so is not plain MTF).
bool IsContainer(const RandomAccess &file);

//! The container's header. An unknown version or flag combination is refused naming the word.
ContainerHeader ReadContainerHeader(const RandomAccess &file);

//! One block of the chain, as its header describes it (28 bytes; a pad's 24).
struct ChainBlock {
	uint8_t kind = 0;		 // 0x21 compressed, 0x23 stored; encrypted (spec 087): 0x31, 0x33; TDE (E4c): 0x61, 0x71,
							 // 0x63, 0x73; 0x20 a pad of no output (spec 101 part 2, E4)
	uint64_t physical = 0;	 // its header's file offset
	uint32_t payload = 0;	 // payload bytes after the header, on disk
	uint32_t plain = 0;		 // the payload's plaintext length (an encrypted block's ciphertext is longer)
	uint32_t output = 0;	 // decompressed bytes: unit × 512
	uint64_t logical = 0;	 // where its output starts in the data set
	uint32_t size = 0;		 // its bytes on disk, header and payload (a pad may be shorter than another's header)
	uint64_t Next() const {	 // where the block after it starts in the file
		return physical + size;
	}
	bool Stored() const {
		return (kind & 0x0F) == 0x03;
	}
	//! Spec 087: its payload is ciphertext -- of the backup's key (bit 0x10), of a TDE database's DEK (bit 0x40,
	//! E4c), or of both: the backup's layer outside. The IV of either is the header's [4:20].
	bool Encrypted() const {
		return (kind & 0x50) != 0;
	}
	bool BackupLayer() const {
		return (kind & 0x10) != 0;
	}
	bool DekLayer() const {
		return (kind & 0x40) != 0;
	}
};

//! The chain: a checkpoint every CHECKPOINT_STRIDE blocks and at most one per CHECKPOINT_BYTES
//! of the file, whichever comes later (D4a: about 40 MB for 10 TB instead of an entry per block,
//! and a crafted chain of tiny blocks cannot make it larger than one entry per MiB), the data
//! set's length, and where the chain ends.
struct BlockChain {
	static constexpr uint64_t CHECKPOINT_STRIDE = 64;
	static constexpr uint64_t CHECKPOINT_BYTES = 1 << 20;
	std::vector<ChainBlock> checkpoints;
	//! Every block's count after WalkChain; 0 for a chain located from its tail.
	uint64_t block_count = 0;
	uint64_t logical_size = 0;
	//! Where the chain's first block is: one block after the head's SFMB (ContainerFilemarks; two blocks in, three
	//! for an encrypted, stored container, more in blocks under 4 KB: spec 101 E17).
	uint64_t start = 0;
	uint64_t end = 0;
	//! Spec 101 E14: the parts of a chain a filemark's block interrupts (ContainerFilemarks::pieces), in order, the
	//! first from `start` and the last to `end`, each starting with a checkpoint; empty for a chain of one part.
	struct Part {
		uint64_t start = 0;
		uint64_t end = 0;
	};
	std::vector<Part> parts;
	//! Where the first part ends: every page of a data set is before it, as is its seek index's end.
	uint64_t FirstEnd() const {
		return parts.empty() ? end : parts.front().end;
	}
	//! Where the blocks from checkpoint `i` stop: at the next checkpoint, or its part's end.
	uint64_t StopAfter(size_t i) const;
};

//! The backup's block size, the container's layout unit (BLOCKSIZE: 4 KB on a disk of 4 KB sectors, 64 KB for
//! BACKUP TO URL, 512 bytes on a disk of 512-byte sectors): the soft filemark block size of its TAPE
//! (ReadContainerTape), × 512. Refused unless a power of 2 from 512 to 65536, as BACKUP takes it.
uint32_t ContainerBlockSize(const std::vector<uint8_t> &tape);

//! Where a container's plain SFMBs are (MTF's soft filemarks, each a block long): the head's, the chain starting one
//! block after it, and the tail's, the tail record just before it. Read from the file: its last block is the last
//! SFMB, whose entries are the byte offsets of the two (measured on every kind -- compressed, encrypted, TDE -- at
//! 512 bytes to 64 KB; the head one block in, or two for an encrypted, stored container, whose media label is a block
//! long; within 3 KB in smaller blocks). `tail` is 0 when the file has no last SFMB naming them (cut short); then the
//! head is the first SFMB at a block boundary after the header. Spec 101 D2 (E1): a container of several sets (NOINIT)
//! holds each as a container body of its own -- its chain, seek index, tail record and tail SFMB, its ESET's block, an
//! SFMB -- and its last SFMB lists every filemark (LocateMtfSets): set `position`'s `head` is the filemark before it
//! (the previous set's closing SFMB, past the first), its `tail` the one after its data. `sets` is the file's count of
//! sets, 1 with no list; a position past them, or past the first with no list, is a FormatError naming the file.
struct ContainerFilemarks {
	uint32_t block_size = 0;
	uint64_t head = 0;
	uint64_t tail = 0;
	uint32_t sets = 1;
	//! Whether `sets` is the last block's list's (else the file had none: only its first set is known).
	bool listed = false;
	//! Spec 101 E14: the filemarks inside the set's data, between `head` and `tail` (MtfSetBounds::pieces).
	std::vector<uint64_t> pieces;
	//! Such a set of a file whose last block lists no filemarks (cut short): WalkChain finds its pieces.
	bool unlisted_pieces = false;
};
ContainerFilemarks LocateFilemarks(const RandomAccess &file, uint32_t block_size, uint32_t position = 1);
//! The sets of a container's file (LocateMtfSets, its head filemark where LocateFilemarks says): empty when its last
//! block lists none. Spec 101 E14: a TDE database's compressed backup of SQL Server 2016 or 2017 (flag bit 0x10) writes
//! the end of its file's first set in pieces, a block each, each after a filemark of the kind that ends a set's data
//! everywhere else (attribute bit 0x40000); the filemark after the last piece, the data's end, and the closing one are
//! without the bit. The first set is told by those kinds; the sets appended to it are written as any container's.
std::vector<MtfSetBounds> LocateContainerSets(const RandomAccess &file, uint32_t block_size);
//! LocateFilemarks from `sets`, the file's LocateContainerSets, located once for every set read of it (oluies's review
//! of #815, (4)).
ContainerFilemarks LocateFilemarks(const RandomAccess &file, uint32_t block_size, const std::vector<MtfSetBounds> &sets,
								   uint32_t position);

//! The chain of `file`, one block after its head SFMB (`marks`), walked header by header (the payloads are skipped,
//! not read). Ends at the first header of no kind known (0x21 / 0x23, their encrypted and TDE forms, 0x20 a pad of no
//! output). Every length is checked against the file and the 64 KB block limit.
BlockChain WalkChain(const RandomAccess &file, const ContainerFilemarks &marks);
//! The first block of `chain` that has an output: a pad before it has no layer of its own. False when none of its first
//! part has.
bool FirstBlockWithOutput(const RandomAccess &file, const BlockChain &chain, ChainBlock &block);

//! One entry of the seek index after the chain: a block that starts at `logical`, or, `inside` set, the block that
//! holds it (spec 087 E4c; spec 101 E14).
struct SeekEntry {
	uint64_t logical = 0;
	uint64_t physical = 0;
	bool inside = false;
};

//! The chain located from the file's tail, no block walked but the trailer's (E13, DQ-41): the seek
//! index found from the tail record, its entries and the first block as the checkpoints, the data
//! set's size from the trailer's blocks. False when the tail is not the layout every sample has
//! (the caller then walks the chain); a tail that has it but disagrees with its blocks throws.
//! An entry's data-set offset is bounded by its physical one but not otherwise checked here: a
//! read that walks up to an entry checks it lands there (ContainerStream), the MTF walk of the data
//! set reads a DBLK at each entry (the pass boundaries) and checks it, and a page read checks the
//! page's header names it (D4).
bool OpenChainFromTail(const RandomAccess &file, const ContainerFilemarks &marks, BlockChain &chain,
					   std::vector<SeekEntry> &seek);

//! The block holding logical offset `logical`, found from its checkpoint by walking headers.
ChainBlock FindBlock(const RandomAccess &file, const BlockChain &chain, uint64_t logical);

//! The seek index at `chain.end`, or empty when what follows the chain is not one (its layout was
//! inferred from two samples, MS_XPRESS and ZSTD, 2025). Every entry must name a block of the
//! chain whose output starts at its logical offset, else the index is refused.
std::vector<SeekEntry> ReadSeekIndex(const RandomAccess &file, const BlockChain &chain);

//! Decompresses one block's payload into exactly `output` bytes, or throws.
using BlockDecoder =
	std::function<void(const uint8_t *payload, size_t payload_size, uint8_t *output, size_t output_size)>;

//! The container's media label: the TAPE block (with its RAID stream: the media set, its family
//! count and this file's number) that a compressed backup keeps in its header, as a chain block at
//! 0x1E0 (E13 follow-up, 16 of 16 containers), decoded. Throws when it is not there.
//! An encrypted container's (spec 087) is decrypted with `keys` first; a TDE database's compressed backup
//! (`header.tde`, E4c) keeps its label at 0x438.
std::vector<uint8_t> ReadContainerTape(const RandomAccess &file, const BlockDecoder &decoder,
									   const ContainerKeys &keys = ContainerKeys(), bool tde = false);
//! That the file has a backup set `position`, asked with no key: its block size from the clear header of the media
//! label's block (1 KB of it is of 512-byte or 1 KB blocks: the one the last block fits), its sets from the filemarks.
//! LocateFilemarks' FormatError when it has not, or lists none past the first.
void CheckPositionInClear(const RandomAccess &file, bool tde, uint32_t position);
//! The output of the first block of the chain `marks` place (one block after their head), decrypted with `keys` and
//! decoded: where the set's data set starts, its SSET first. What a refresh asks of a container's set read before
//! (oluies's review of #815, (4)), its chain not located.
std::vector<uint8_t> ReadChainHead(const RandomAccess &file, const ContainerFilemarks &marks,
								   const BlockDecoder &decoder, const ContainerKeys &keys = ContainerKeys());

//! The data set as a RandomAccess over the container: a read finds its blocks through the chain
//! and decodes them (stored blocks are copied; compressed ones go to `decoder`, which may be
//! empty until tasks 5 / 6, then refused by name). Keeps the last decoded blocks per instance: it
//! serves the header walks (SSET .. MSCI, the trailer), and the page reads of the catalog and the
//! scan (PageIndex reads a container's pages through it; one stream a family), from several threads
//! (the scan's tasks, PR 2e). Each thread keeps the last block it read (§ Scan; weakly, the recent
//! blocks owning it), so a run of reads within one block -- a block holds 8 pages -- takes no lock.
//! A block is located from the marks of its span (Span), under that span's lock only to look a mark
//! up or to walk the span further; the walk from the mark (or from the thread's last block located)
//! to the block reads the file through the thread's window with no lock, and so do the payload's
//! read and decoding, so readers decode in parallel. Two readers missing one block at once both
//! decode it (the second's copy is not kept). The open pass decodes blocks on its own threads (D10),
//! each with its own buffer (task 7).
class ContainerStream : public RandomAccess {
public:
	//! `keys` (spec 087): an encrypted container's content keys, its blocks decrypted before they are decoded.
	ContainerStream(const RandomAccess &file, BlockChain chain, BlockDecoder decoder,
					ContainerKeys keys = ContainerKeys());

	uint64_t Size() const override {
		return chain_.logical_size;
	}
	void ReadAt(uint64_t offset, uint8_t *dest, size_t count) const override;
	const std::string &Name() const override {
		return name_;
	}
	//! The block whose output holds data-set offset `logical`.
	ChainBlock BlockOf(uint64_t logical) const {
		return Locate(logical);
	}
	//! Spec 097 task 5: a file offset at or before the block whose output holds data-set offset `logical`, reading
	//! nothing: the walk's frontier where its span is not walked past `logical`, else the mark before it (at most
	//! MARK_BYTES of the file and a block before the block). It can be less than for a smaller `logical` asked
	//! earlier, while the frontier was there (the walk moved on less than a mark since): ReadInOrder keeps the larger.
	uint64_t FileAtOrBefore(uint64_t logical) const;
	//! Spec 097 task 5: [from, to) of the data set read in order -- a log tail -- its blocks' bytes read ahead by the
	//! file (its ReadInOrder), told where the chain's reads start as they move on (FileAtOrBefore); null where the file
	//! reads nothing ahead.
	std::unique_ptr<InOrderReads> ReadInOrder(uint64_t from, uint64_t to) const override;
	//! Spec 101 part 4: as ReadInOrder, the file asked for a `readers`-th of its read ahead (a striped log's family).
	std::unique_ptr<InOrderReads> ReadInOrderAmong(uint64_t from, uint64_t to, uint32_t readers) const override;
	//! The chain as the stream was made (its checkpoints bound the spans; nothing adds to them).
	BlockChain Chain() const {
		return chain_;
	}
	//! Spec 097 D3: the blocks from the one whose output starts at data-set offset `from` to the checkpoint whose
	//! output starts at `to` (a seek index entry's block: a pass ends there, E13) placed by arithmetic -- block k at
	//! the first's offset + k × its size -- where the sums prove them one size: a container with no compression
	//! (every block stored, its payload no shorter than its output), the first block a full 64 KB, the span a
	//! whole number of its size whose outputs reach `to` exactly. Then n stored blocks of at most that size and
	//! output fill n of its sizes and outputs only when each is it. The sums prove it of stored blocks only: a block
	//! of another kind in the span (one a container with no compression is not written with) is not excluded by
	//! them, and a placed read inside one whose bytes parse as a header of the run's kind and lengths is served --
	//! within D1's default trust in the layout, as a seek entry that lies is; strict_layout walks (the review of
	//! #725). Each is still checked where it is read (its header the first's kind and lengths); one that is not stops
	//! the arithmetic, and the chain is walked (Locate). False when the sums do not hold; `from` is located by the
	//! walk (a pass's first block: the data set's head).
	bool PlaceByStride(uint64_t from, uint64_t to) const;
	//! Spec 097 task 4 part 2 (the scan's read-ahead): the blocks the arithmetic places (PlaceByStride) for data-set
	//! bytes [logical, logical + count) read through the file, not decrypted or decoded, so ReadAt reads them from
	//! the file layer's cache; false, the rest not read, at the first block no run places (the walk's to find).
	bool PrefetchPlaced(uint64_t logical, uint64_t count) const;
	//! The blocks read where the arithmetic put them (for the tests and the counters).
	uint64_t PlacedReads() const {
		return placed_reads_.load();
	}
	//! The marks kept, every span's (for the tests: what the reads walked, D4a's bound).
	uint64_t MarkCount() const;
	//! The file bytes walked so far, every span's (for the tests: a read walks only up to its block).
	uint64_t WalkedBytes() const;

private:
	struct DecodedBlock {
		ChainBlock block;
		std::vector<uint8_t> output;
	};
	using Shared = std::shared_ptr<const DecodedBlock>;
	//! A block's start: its header's file offset and its output's data-set offset.
	struct Mark {
		uint64_t physical = 0;
		uint64_t logical = 0;
	};
	//! The span from checkpoint i to the next (or the chain's end), walked as far as it was read:
	//! the walk's frontier (the first block not walked) and a mark at the checkpoint and at the
	//! first block past every MARK_BYTES of the file walked since the last one. 16 bytes per 256 KiB
	//! of the file walked, 64 KB a GB, whatever the blocks' sizes (D4a's tier: resident while open).
	struct Span {
		std::mutex lock;
		std::vector<Mark> marks;
		Mark frontier;
		bool complete = false;
		//! frontier.logical, published for the reads that walk on from the thread's last block with
		//! no lock (only ever grows; written under the lock).
		std::atomic<uint64_t> walked{0};
	};
	static constexpr uint64_t MARK_BYTES = 256 << 10;
	//! How far past the thread's last block (in output) a read walks on from it with no lock: the next
	//! block or so (a block outputs at most 64 KiB).
	static constexpr uint64_t NEAR_OUTPUT = 64 << 10;
	//! `block` read and decoded; touches no member but the file and the decoder (no lock).
	Shared Decode(const ChainBlock &block) const;
	//! `block` decoded from its bytes (its header's, then its payload's).
	Shared DecodeBytes(const ChainBlock &block, const uint8_t *bytes) const;
	//! Spec 097 D3: blocks of one size, PlaceByStride's: `first` and the `count` blocks from it (it included).
	struct StrideRun {
		ChainBlock first;
		uint64_t count = 0;
		mutable std::atomic<bool> broken{false};
	};
	using RunList = std::vector<std::shared_ptr<const StrideRun>>;
	//! The block of a run that holds data-set offset `logical`, where a run not broken holds it.
	bool Placed(uint64_t logical, ChainBlock &block, const StrideRun *&run) const;
	//! `block` (Placed's) read and decoded, its header checked to be the run's; null, the run broken, when it is not.
	Shared DecodePlaced(const ChainBlock &block, const StrideRun &run) const;
	//! `decoded` into the oldest slot, unless a reader kept the same block meanwhile; the lock is held.
	void KeepLocked(Shared decoded) const;
	//! The recent block holding data-set offset `logical`, or null; the lock is held.
	Shared RecentLocked(uint64_t logical) const;
	//! The block of `logical`: the span walked to it when it is past the frontier, then walked to from
	//! the nearest mark, or the thread's last block located, at or before it.
	ChainBlock Locate(uint64_t logical) const;
	//! Span i walked on from its frontier past the block holding `logical`, or to its end; marks kept
	//! as it goes. The span's lock is held.
	void WalkOnLocked(size_t i, Span &span, uint64_t logical) const;
	//! The block header at `at` (output starting at `logical`) from the thread's window; throws when no
	//! chain block is there or `at` is not before `stop`.
	ChainBlock HeaderAt(uint64_t at, uint64_t logical, uint64_t stop) const;
	//! Where span i ends in the file.
	uint64_t SpanStop(size_t i) const;
	//! `count` bytes of the file at `at`, from the thread's window of it (read anew when it does not
	//! hold them); valid until the thread's next Window.
	const uint8_t *Window(uint64_t at, size_t count) const;

	const RandomAccess &file_;
	const BlockChain chain_;
	BlockDecoder decoder_;
	ContainerKeys keys_;
	std::string name_;
	//! This stream among every one made, so a thread's last block (ReadAt) is never another
	//! stream's, even one at a reused address.
	const uint64_t id_;
	//! One a checkpoint; the vector itself never changes after construction (no lock to index it).
	std::vector<std::unique_ptr<Span>> spans_;
	mutable std::mutex lock_;
	//! The last RECENT_BLOCKS blocks decoded (up to 4 MiB). A search reads windows of 16 groups, its
	//! galloping probes overlap, and the pages it found are then read from the same blocks: with
	//! 16 slots every block of a scan was decoded about 5 times (measured, 25k blocks decoded 125k
	//! times on a 200k-page heap); with 64, once. 128 measured no better.
	//! Held as shared pointers: a reader copies out of a block it took after the lock is released,
	//! while another may evict it from its slot.
	static constexpr size_t RECENT_BLOCKS = 64;
	mutable std::vector<Shared> recent_ = std::vector<Shared>(RECENT_BLOCKS);
	mutable size_t next_slot_ = 0;
	//! Spec 097 D3's runs, published whole: a reader loads the list with no lock; PlaceByStride makes a new one
	//! under `runs_lock_`, keeping every list made until the stream goes (a reader may still hold an older one).
	mutable std::atomic<const RunList *> runs_{nullptr};
	mutable std::mutex runs_lock_;
	mutable std::vector<std::unique_ptr<RunList>> run_lists_;
	mutable std::atomic<uint64_t> placed_reads_{0};
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
