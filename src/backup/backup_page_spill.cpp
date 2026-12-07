#include "backup/backup_page_spill.hpp"

#include "backup/backup_bytes.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>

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

void SpilledPages::Compact() {
	std::vector<std::pair<uint64_t, Place>> entries(index_.begin(), index_.end());
	std::sort(entries.begin(), entries.end(),
			  [](const std::pair<uint64_t, Place> &a, const std::pair<uint64_t, Place> &b) {
				  return a.second.block != b.second.block ? a.second.block < b.second.block
														  : a.second.offset < b.second.offset;
			  });
	auto old_blocks = std::move(blocks_);
	blocks_.clear();
	filling_ = BufferHandle();
	used_ = 0;
	block_bytes_ = 0;
	live_bytes_ = 0;
	index_.clear();
	BufferHandle pinned;
	uint32_t at = UINT32_MAX;
	for (const auto &e : entries) {
		if (e.second.block != at) {
			at = e.second.block;
			pinned = buffers_.Pin(old_blocks[at]);	// one old block pinned at a time
		}
		Put(e.first, pinned.Ptr() + e.second.offset, e.second.size);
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

RecoverySpill::RecoverySpill(BufferManager &buffers)
	: parked_(new SpilledPages(buffers)), pages_(std::make_shared<SpilledPages>(buffers)) {
	budget = std::max<uint64_t>(16ull << 20, buffers.GetMaxMemory() / 8);
}

void RecoverySpill::Park(uint64_t key, const std::vector<uint8_t> &state) {
	if (parked_->Wasteful()) {
		parked_->Compact();	 // parked over and over: the space of the states taken back given back
	}
	parked_->Put(key, state.data(), state.size());
}

bool RecoverySpill::Unpark(uint64_t key, std::vector<uint8_t> &state) {
	if (!parked_->Get(key, state)) {
		return false;
	}
	parked_->Forget(key);
	return true;
}

void RecoverySpill::Emit(uint64_t key, const std::vector<uint8_t> &page) {
	pages_->Put(key, page.data(), page.size());
}

void RecoverySpill::Retract(uint64_t key) {
	pages_->Forget(key);
}

std::shared_ptr<SpilledPages> RecoverySpill::Pages() {
	parked_.reset();  // the pass is over: its parked states' blocks let go
	pages_->Seal();
	return pages_;
}

uint64_t SpilledPages::IndexBytes() const {
	return sizeof(*this) + index_.size() * (sizeof(Place) + sizeof(uint64_t) + 32) +
		   blocks_.capacity() * sizeof(shared_ptr<BlockHandle>);
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
