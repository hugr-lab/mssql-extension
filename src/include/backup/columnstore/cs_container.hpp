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

#include <functional>
#include <string>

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

//! A (max) / json value a dictionary or encoding 5 stores off row (spec 088 task 4, E5§3.5): the LOB tree at
//! `pointer` (data_ptr's 16-byte form) in `lob_unit`, `length` bytes once its content -- the blob container -- is
//! unwrapped (a content already `length` bytes long is the value as it is, E5's reading). A FormatError naming
//! `what` for a tree past the container's bound or a value of another length. `ahead` as ReadBlob's.
std::string ReadOffRowEntry(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &pointer, uint32_t length,
							const std::string &what, const LobLeavesAhead *ahead = nullptr);
std::string ReadOffRowEntry(const PageStore &store, uint64_t lob_unit, const std::string &pointer, uint32_t length,
							const std::string &what);

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
