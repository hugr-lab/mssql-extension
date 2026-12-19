#include "backup/backup_page_spill.hpp"

#include "backup/backup_bytes.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "mssql_reserved_bytes.hpp"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <functional>

namespace duckdb {
namespace mssql {
namespace backup {

SpilledPages::SpilledPages(BufferManager &buffers) : buffers_(buffers), block_size_(buffers.GetBlockSize()) {}

void SpilledPages::Put(uint64_t key, const uint8_t *bytes, size_t size) {
	Forget(key);
	if (!filling_.IsValid() || used_ + size > block_size_) {
		// A new block, pinned while filled; the one before let go (evictable, kept: can_destroy false).
		filling_ = BufferHandle();
		const uint64_t block = std::max<uint64_t>(block_size_, size);
		filling_ = buffers_.Allocate(MemoryTag::EXTENSION, block, false);
		blocks_.push_back(filling_.GetBlockHandle());
		block_bytes_ += block;
		used_ = 0;
	}
	std::memcpy(filling_.GetDataMutable() + used_, bytes, size);
	Place place;
	place.block = static_cast<uint32_t>(blocks_.size() - 1);
	place.offset = static_cast<uint32_t>(used_);
	place.size = static_cast<uint32_t>(size);
	index_[key] = place;
	used_ += size;
	live_bytes_ += size;
}

void SpilledPages::Forget(uint64_t key) {
	auto it = index_.find(key);
	if (it != index_.end()) {
		live_bytes_ -= std::min<uint64_t>(live_bytes_, it->second.size);
		index_.erase(it);
	}
}

void SpilledPages::Seal() {
	filling_ = BufferHandle();
}

bool SpilledPages::Get(uint64_t key, std::vector<uint8_t> &out) const {
	auto it = index_.find(key);
	if (it == index_.end()) {
		return false;
	}
	const Place &place = it->second;
	shared_ptr<BlockHandle> handle = blocks_[place.block];	// a copy: Pin takes it by reference
	BufferHandle pinned = buffers_.Pin(handle);
	out.assign(pinned.Ptr() + place.offset, pinned.Ptr() + place.offset + place.size);
	return true;
}

//! A bucket: what is staged on the heap, then the buffer manager's blocks it filled, each with the bytes it holds.
struct RecoverySpill::Bucket {
	std::vector<uint8_t> staged;
	std::vector<shared_ptr<BlockHandle>> blocks;
	std::vector<uint32_t> used;
};

RecoverySpill::RecoverySpill(BufferManager &buffers, uint64_t budget, uint64_t expected)
	: buffers_(buffers), pages_(std::make_shared<SpilledPages>(buffers)) {
	const uint64_t per_bucket = std::max<uint64_t>(16ull << 20, budget / 16);
	const size_t count =
		static_cast<size_t>(std::min<uint64_t>(4096, std::max<uint64_t>(4, expected / per_bucket + 1)));
	for (size_t i = 0; i < count; i++) {
		buckets_.emplace_back(new Bucket());
	}
	// Review: 4,096 buckets of 32 KB staged each held 128 MB on the heap, past the budget at a small memory limit.
	staged_ = static_cast<size_t>(std::min<uint64_t>(32ull << 10, std::max<uint64_t>(4ull << 10, budget / 64 / count)));
}

RecoverySpill::~RecoverySpill() = default;

void RecoverySpill::Flush(Bucket &b) {
	if (b.staged.empty()) {
		return;
	}
	const idx_t block = buffers_.GetBlockSize();
	size_t at = 0;
	while (at < b.staged.size()) {
		// The last block filled on, else a new one (pinned for the copy only: evictable, kept -- can_destroy false).
		BufferHandle handle;
		if (!b.blocks.empty() && b.used.back() < block) {
			handle = buffers_.Pin(b.blocks.back());
		} else {
			handle = buffers_.Allocate(MemoryTag::EXTENSION, block, false);
			b.blocks.push_back(handle.GetBlockHandle());
			b.used.push_back(0);
			bucket_block_bytes_ += block;
		}
		const size_t take = std::min<size_t>(block - b.used.back(), b.staged.size() - at);
		std::memcpy(handle.GetDataMutable() + b.used.back(), b.staged.data() + at, take);
		b.used.back() += static_cast<uint32_t>(take);
		at += take;
	}
	b.staged.clear();
}

void RecoverySpill::Keep(size_t bucket, const uint8_t *bytes, size_t size) {
	Bucket &b = *buckets_[bucket];
	const size_t had = b.staged.capacity();
	b.staged.insert(b.staged.end(), bytes, bytes + size);
	staged_bytes_ += b.staged.capacity() - had;
	if (b.staged.size() >= staged_) {
		Flush(b);
	}
}

void RecoverySpill::Read(size_t bucket, const std::function<void(const uint8_t *, size_t)> &chunk) {
	std::unique_ptr<Bucket> b(new Bucket());
	b.swap(buckets_[bucket]);												   // read once: its blocks let go as it is
	staged_bytes_ -= std::min<uint64_t>(staged_bytes_, b->staged.capacity());  // freed at the end of the read
	for (size_t i = 0; i < b->blocks.size(); i++) {
		BufferHandle pinned = buffers_.Pin(b->blocks[i]);  // one block pinned at a time
		chunk(pinned.Ptr(), b->used[i]);
		pinned = BufferHandle();
		b->blocks[i].reset();
	}
	if (!b->staged.empty()) {
		chunk(b->staged.data(), b->staged.size());
	}
}

void RecoverySpill::Emit(uint64_t key, const std::vector<uint8_t> &page) {
	pages_->Put(key, page.data(), page.size());
}

void RecoverySpill::Retract(uint64_t key) {
	pages_->Forget(key);
}

std::shared_ptr<SpilledPages> RecoverySpill::Pages() {
	buckets_.clear();
	pages_->Seal();
	return pages_;
}

SpilledBytes::SpilledBytes(BufferManager &buffers) : buffers_(buffers), block_size_(buffers.GetBlockSize()) {}

void SpilledBytes::Append(const uint8_t *bytes, size_t size) {
	while (size) {
		if (!filling_.IsValid() || used_.back() == block_size_) {
			// A new block of the buffer manager's size, pinned while filled; the one before let go (evictable, kept:
			// can_destroy false).
			filling_ = BufferHandle();
			filling_ = buffers_.Allocate(MemoryTag::EXTENSION, block_size_, false);
			blocks_.push_back(filling_.GetBlockHandle());
			used_.push_back(0);
		}
		const size_t take = std::min<size_t>(size, block_size_ - used_.back());
		std::memcpy(filling_.GetDataMutable() + used_.back(), bytes, take);
		used_.back() += static_cast<uint32_t>(take);
		bytes += take;
		size -= take;
		size_ += take;
	}
}

void SpilledBytes::Seal() {
	filling_ = BufferHandle();
}

void SpilledBytes::Reader::Read(uint8_t *out, size_t size) {
	while (size) {
		if (block_ >= bytes_.blocks_.size()) {
			throw FormatError("backup: a spilled stream read past its end");
		}
		if (at_ == bytes_.used_[block_]) {
			pinned_ = BufferHandle();
			block_++;
			at_ = 0;
			continue;
		}
		if (!pinned_.IsValid()) {
			shared_ptr<BlockHandle> handle = bytes_.blocks_[block_];  // a copy: Pin takes it by reference
			pinned_ = bytes_.buffers_.Pin(handle);
		}
		const size_t take = std::min<size_t>(size, bytes_.used_[block_] - at_);
		std::memcpy(out, pinned_.Ptr() + at_, take);
		at_ += static_cast<uint32_t>(take);
		out += take;
		size -= take;
	}
}

uint64_t SpilledPages::IndexBytes() const {
	return sizeof(*this) + index_.size() * (sizeof(Place) + sizeof(uint64_t) + 32) +
		   blocks_.capacity() * sizeof(shared_ptr<BlockHandle>);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
