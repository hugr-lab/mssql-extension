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
	//! `key`'s bytes forgotten (left where they are in their block).
	void Forget(uint64_t key);
	//! The block being filled let go (the buffer manager may evict it): no Put after it.
	void Seal();
	bool PageBytes(uint64_t key, std::vector<uint8_t> &out) const override {
		return Get(key, out);
	}
	bool HoldsPage(uint64_t key) const override {
		return Holds(key);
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

//! Spec 090 C2b: a byte stream in DuckDB's buffer-managed blocks, which the buffer manager evicts to temp_directory
//! under memory_limit (owner, 2026-12-19: a redo stage kept across statements is not held on the heap): appended from
//! one thread, sealed, then read from its start by any (Reader: a block pinned at a time).
class SpilledBytes {
public:
	explicit SpilledBytes(BufferManager &buffers);
	SpilledBytes(const SpilledBytes &) = delete;
	SpilledBytes &operator=(const SpilledBytes &) = delete;

	void Append(const uint8_t *bytes, size_t size);
	//! The block being filled let go: no Append after it.
	void Seal();
	uint64_t Size() const {
		return size_;
	}
	//! The blocks' bytes (the buffer manager's, evictable).
	uint64_t BlockBytes() const {
		return blocks_.size() * block_size_;
	}
	//! The heap it holds beside the blocks.
	uint64_t IndexBytes() const {
		return sizeof(*this) + blocks_.capacity() * (sizeof(shared_ptr<BlockHandle>) + sizeof(uint32_t));
	}

	//! The bytes from the start, in order.
	class Reader {
	public:
		explicit Reader(const SpilledBytes &bytes) : bytes_(bytes) {}
		//! Exactly `size` bytes into `out`; a FormatError past the end.
		void Read(uint8_t *out, size_t size);

	private:
		const SpilledBytes &bytes_;
		size_t block_ = 0;
		uint32_t at_ = 0;  // within the block
		BufferHandle pinned_;
	};

private:
	BufferManager &buffers_;
	std::vector<shared_ptr<BlockHandle>> blocks_;
	std::vector<uint32_t> used_;
	BufferHandle filling_;
	uint64_t block_size_ = 0;
	uint64_t size_ = 0;
};

//! Spec 090 D11 step 1.5b: a table's recovery's spill (PageSpill) in DuckDB's buffer-managed memory: the records
//! deferred by page in buckets -- each staged on the heap a little and appended to the buffer manager's blocks, read
//! back once and let go --, and the recovered pages handed at the end (`Pages`), which the table keeps while a
//! statement reads it. As many buckets as keep one bucket's records within a sixteenth of `budget` (the statement's
//! operator budget, spec 099 D9), for the `expected` bytes of records (4 at least).
class RecoverySpill : public PageSpill {
public:
	RecoverySpill(BufferManager &buffers, uint64_t budget, uint64_t expected);
	~RecoverySpill() override;
	size_t Buckets() const override {
		return buckets_.size();
	}
	void Keep(size_t bucket, const uint8_t *bytes, size_t size) override;
	void Read(size_t bucket, const std::function<void(const uint8_t *, size_t)> &chunk) override;
	void Emit(uint64_t key, const std::vector<uint8_t> &page) override;
	void Retract(uint64_t key) override;
	uint64_t HeapBytes() const override {
		return staged_bytes_;  // the buckets' staging as allocated
	}
	//! The recovered pages, sealed: what is left of the spill once the pass is over.
	std::shared_ptr<SpilledPages> Pages();
	//! What the buckets wrote to the buffer manager's blocks at most, for a measurement.
	uint64_t BucketBlockBytes() const {
		return bucket_block_bytes_;
	}

	struct Bucket;

private:
	void Flush(Bucket &b);

	BufferManager &buffers_;
	std::vector<std::unique_ptr<Bucket>> buckets_;
	std::shared_ptr<SpilledPages> pages_;
	uint64_t bucket_block_bytes_ = 0;
	//! A bucket's heap before its bytes go to a block: all the buckets' within a sixty-fourth of the budget.
	size_t staged_ = 0;
	uint64_t staged_bytes_ = 0;
};

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
