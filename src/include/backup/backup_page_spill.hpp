//===----------------------------------------------------------------------===//
//                         mssql extension
//
// backup/backup_page_spill.hpp
//
// Spec 090 D11 step 1.5b [DuckDB]: recovered pages kept in DuckDB's buffer-managed memory -- blocks the buffer
// manager evicts to temp_directory under memory_limit -- rather than on the heap: what a recovered table's changed
// pages live in while a statement reads them (owner, 2026-12-06: spill, not a reservation refused by name).
//===----------------------------------------------------------------------===//

#pragma once

#include "backup/backup_page.hpp"
#include "backup/backup_recovery.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/storage/buffer/buffer_handle.hpp"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace duckdb {
class BufferManager;
namespace mssql {
namespace backup {

//! Byte strings by key (a page's file << 32 | page) in blocks of DuckDB's buffer manager, appended as they are put: one
//! put again takes a new place (its bytes before left where they are). Put from one thread, then Seal; read by many.
class SpilledPages : public PageSource {
public:
	explicit SpilledPages(BufferManager &buffers);
	SpilledPages(const SpilledPages &) = delete;
	SpilledPages &operator=(const SpilledPages &) = delete;

	//! `size` bytes at `bytes` kept for `key` (a block of their own when past one block).
	void Put(uint64_t key, const uint8_t *bytes, size_t size);
	//! The bytes kept for `key` into `out`; false, `out` untouched, when none are.
	bool Get(uint64_t key, std::vector<uint8_t> &out) const;
	//! Whether bytes are kept for `key`.
	bool Holds(uint64_t key) const {
		return index_.count(key) != 0;
	}
	//! `key`'s bytes forgotten (left where they are in their block until Compact).
	void Forget(uint64_t key);
	//! Whether the bytes forgotten outweigh those kept by more than two blocks: what Compact gives back.
	bool Wasteful() const {
		return block_bytes_ > 2 * live_bytes_ + 2 * block_size_;
	}
	//! The bytes kept rewritten into new blocks, in their order, the old blocks let go (review of step 1.5b: a page
	//! state parked again and again took a new place each time, the spill growing with the evictions).
	void Compact();
	//! The block being filled let go (the buffer manager may evict it): no Put after it.
	void Seal();
	bool PageBytes(uint64_t key, std::vector<uint8_t> &out) const override {
		return Get(key, out);
	}
	size_t Count() const {
		return index_.size();
	}
	//! The heap it holds beside the blocks (the index): the buffer manager accounts for the blocks.
	uint64_t IndexBytes() const;
	//! The blocks' bytes (the buffer manager's, evictable).
	uint64_t BlockBytes() const {
		return block_bytes_;
	}

private:
	struct Place {
		uint32_t block = 0;
		uint32_t offset = 0;
		uint32_t size = 0;
	};
	BufferManager &buffers_;
	std::unordered_map<uint64_t, Place> index_;
	std::vector<shared_ptr<BlockHandle>> blocks_;
	BufferHandle filling_;	// the last block, pinned while it is filled
	uint64_t used_ = 0;		// of the last block
	uint64_t block_bytes_ = 0;
	uint64_t live_bytes_ = 0;  // of the bytes indexed
	//! The buffer manager's block size, so an evicted block goes to its shared temporary files (one of another size
	//! goes to a file of its own: review of step 1.5b).
	uint64_t block_size_ = 0;
};

//! Spec 090 D11 step 1.5b: a table's recovery's spill (PageSpill) in DuckDB's buffer-managed memory: the page states
//! parked during the pass in one SpilledPages, let go with it; the recovered pages handed at its end in another
//! (`Pages`), which the table keeps while a statement reads it. The budget of page states on the heap: an eighth of
//! DuckDB's memory limit, 16 MiB at least.
class RecoverySpill : public PageSpill {
public:
	explicit RecoverySpill(BufferManager &buffers);
	void Park(uint64_t key, const std::vector<uint8_t> &state) override;
	bool Unpark(uint64_t key, std::vector<uint8_t> &state) override;
	void Emit(uint64_t key, const std::vector<uint8_t> &page) override;
	void Retract(uint64_t key) override;
	//! The recovered pages, sealed: what is left of the spill once the pass is over.
	std::shared_ptr<SpilledPages> Pages();
	//! What was parked, for a measurement.
	uint64_t ParkedBlockBytes() const {
		return parked_ ? parked_->BlockBytes() : 0;
	}

private:
	std::unique_ptr<SpilledPages> parked_;
	std::shared_ptr<SpilledPages> pages_;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
