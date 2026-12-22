//===----------------------------------------------------------------------===//
//                         DuckDB MSSQL Extension
//
// backup/columnstore/cs_container.hpp
//
// Spec 088 task 1: a columnstore blob -- a segment's or a dictionary's bytes -- as the backup holds it (E5§3):
//  - where it is: data_ptr (binary(16)) is a u64 blob id, then the RID of an ordinary LOB root (type 5
//    LARGE_ROOT): u32 page, u16 file, u16 slot -- the 16-byte root pointer form 085's LOB reader walks (E21) --,
//    on pages of the columnstore rowset's LOB_DATA unit; the tree's bytes are exactly on_disk_size (E5: 279 of 279);
//  - the blob container: a version with bit 31 set (every segment and dictionary of a COLUMNSTORE_ARCHIVE index,
//    and the (max) and json columns' of an ordinary one) wraps the content: u32 0, then frames (u32 uncompressed,
//    1..65,536; u32 compressed; that many bytes of MS-XCA LZ77+Huffman, 085's XpressHuffmanDecode) to the end. A
//    frame whose compressed size equals its uncompressed one is taken raw (assumed, not observed: E5).
// Bounds (spec 088 § Security): every frame's sizes within the bytes left, a frame decoding to exactly its
// uncompressed size; anything else a FormatError naming the blob. DuckDB-free (085 D15).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include "backup/backup_lob.hpp"
#include "backup/backup_page.hpp"
#include "backup/columnstore/cs_segment.hpp"
#include "backup/columnstore/cs_vld.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace duckdb {
namespace mssql {
namespace backup {
class PageStore;

namespace columnstore {

//! The largest frame's uncompressed size.
static constexpr uint32_t CONTAINER_FRAME_MAX = 65536;

//! Hands page `at` over into `out`, a page not live refused naming `name` (PageStore::ReadLive's contract): the
//! scan's reads each extent once a chunk (spec 097 D8, spec 088 task 7b); a store's own reads it a page at a time.
typedef std::function<void(const PagePointer &at, Page &out, const std::string &name)> BlobPageFetch;
//! PageStore::ReadLive's.
BlobPageFetch StorePageFetch(const PageStore &store);

//! The stored bytes of the blob `data_ptr` names, its tree on pages of `lob_unit`: exactly `on_disk_size` of them,
//! else a FormatError naming `what` (a tree of another length, a pointer of another form, 085's walk's errors).
//! `ahead`, when given (spec 097 task 10, 1), reads its leaves ahead of the walk (LeavesReadAhead).
std::string ReadBlob(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &data_ptr, int64_t on_disk_size,
					 const std::string &what, const LobLeavesAhead *ahead = nullptr);
std::string ReadBlob(const PageStore &store, uint64_t lob_unit, const std::string &data_ptr, int64_t on_disk_size,
					 const std::string &what);

//! The content of a wrapped blob (`size` bytes at `data`): its frames decoded and joined, at most `max_bytes` of them
//! (the caller's bound: a frame of MS-XCA can expand far past its stored bytes). A FormatError naming `what` for a
//! first word other than 0, a frame cut short or of an uncompressed size outside 1..65,536, a total past
//! `max_bytes`, or a frame whose bytes do not decode to exactly its size.
std::string UnwrapBlob(const uint8_t *data, size_t size, uint64_t max_bytes, const std::string &what);

//! A (max) / json value a dictionary, encoding 5 or a delta store's row stores off row (spec 088 task 4, E5§3.5): the
//! LOB tree at `pointer` (data_ptr's 16-byte form) in `lob_unit`, `length` bytes once its content -- the blob container
//! -- is unwrapped (a content already `length` bytes long is the value as it is, E5's reading). A FormatError naming
//! `what` for a tree past the container's bound or a value of another length. `ahead` as ReadBlob's.
std::string ReadOffRowEntry(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &pointer, uint32_t length,
							const std::string &what, const LobLeavesAhead *ahead = nullptr);
std::string ReadOffRowEntry(const PageStore &store, uint64_t lob_unit, const std::string &pointer, uint32_t length,
							const std::string &what);

//! Spec 088 task 7 (C of #705's review: a rowgroup's reader held its segments whole between the scan's calls): a
//! blob's bytes read where they are wanted -- a segment's head, then its words or VLD pages a window at a time.
class BlobBytes {
public:
	virtual ~BlobBytes() = default;
	//! Its bytes (a wrapped blob's: its content, unwrapped).
	virtual uint64_t Size() const = 0;
	//! Bytes [offset, offset + size) into `out`; a FormatError naming the blob past Size(), or for what reading them
	//! meets (a leaf the walk would refuse, a frame that does not decode).
	virtual void Read(uint64_t offset, size_t size, uint8_t *out) = 0;
	//! What it holds itself (D17): its map, its page, its frames.
	virtual uint64_t HeldBytes() const = 0;
	//! Its pages read through `fetch` from here on (opened on one thread, read on another).
	virtual void Use(const BlobPageFetch &fetch) = 0;
	//! Its first window of leaves read ahead now (with `ahead`; a wrapped blob's were read as its frames were indexed).
	virtual void Prefetch() = 0;
};

//! The stored bytes of the blob `data_ptr` names (ReadBlob's), read on demand: its tree mapped once (MapLobLeaves: the
//! walk's checks of every node of links, a level's children read ahead through `ahead`), a leaf read and checked when
//! its bytes are wanted (ReadLobLeaf), its page kept for the next read; with `ahead`, the leaves read ahead a window
//! at a time as the reads reach them (as LeavesReadAhead). A tree not exactly `on_disk_size` bytes is a FormatError
//! naming `what`, as ReadBlob's; a root holding its bytes itself (a SMALL_ROOT, a page at most) is read whole.
std::unique_ptr<BlobBytes> OpenStoredBlob(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &data_ptr,
										  int64_t on_disk_size, const std::string &what,
										  const LobLeavesAhead *ahead = nullptr);

//! The content of the wrapped blob `stored` holds (UnwrapBlob's, read on demand): its frames indexed at the open from
//! their headers -- each where the one before it ends, its compressed bytes not read --, a frame decoded when its bytes
//! are wanted, the last two kept. UnwrapBlob's checks: a FormatError naming `what` for a first word other than 0, a
//! frame cut short or of a size outside 1..65,536, a total past `max_bytes`, or a frame that does not decode to its
//! size (met when it is read).
std::unique_ptr<BlobBytes> OpenUnwrapped(std::unique_ptr<BlobBytes> stored, uint64_t max_bytes,
										 const std::string &what);

//! A segment's head (encodings 1-4: SegmentReader::HeadBytes; 5: VldReader::HeadBytes) read from `blob` as far as its
//! header says it reaches, grown as its bytes are read -- never ahead of them: a wrapped blob's size is its frames'
//! claim before any is decoded (the review of #750) --, and not past the blob (the reader's parse says what is wrong).
std::vector<uint8_t> ReadSegmentHead(BlobBytes &blob, bool vld);

//! A segment's bit-pack words (encodings 1-4) through its blob, from `at` (the head's end): Window() bytes read at a
//! time, so each extent of a blob is read once however many columns read theirs in turn.
class BlobWords : public WordSource {
public:
	static uint64_t Window();
	BlobWords(BlobBytes &blob, uint64_t at) : blob_(blob), at_(at) {}
	const uint8_t *Words(uint64_t first, uint64_t count) override;

private:
	BlobBytes &blob_;
	uint64_t at_;
	uint64_t start_ = 0;
	std::vector<uint8_t> buffer_;
};

//! An encoding-5 segment's pages through its blob, each read when the reader wants it, its buffer grown as the page's
//! bytes are read (a page's size is the head's claim).
class BlobPages : public VldPageSource {
public:
	explicit BlobPages(BlobBytes &blob) : blob_(blob) {}
	const uint8_t *Page(uint32_t p, uint64_t offset, uint32_t size) override;

private:
	BlobBytes &blob_;
	std::vector<uint8_t> buffer_;
};

//! For the tests: the bytes of a segment's words read at a time (0: BlobWords' 128 KiB), so a test's small segments
//! are read across their leaves' and frames' edges a window after another; while it is set no segment is held whole
//! (SmallSegmentBytes 0).
void SetSegmentWindowForTests(uint64_t bytes);

//! A segment of this many bytes (unwrapped) or fewer is read whole and held, not streamed: 64 KiB, 0 under the tests'
//! window.
uint64_t SmallSegmentBytes();

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
