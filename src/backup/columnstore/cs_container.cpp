#include "backup/columnstore/cs_container.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_lob.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_xpress.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

namespace {

class BlobSink : public LobSink {
public:
	explicit BlobSink(size_t expected) {
		out.reserve(expected);
	}
	void Data(const uint8_t *data, size_t size) override {
		out.append(reinterpret_cast<const char *>(data), size);
	}
	std::string out;
};

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
		   static_cast<uint32_t>(p[3]) << 24;
}

}  // namespace

BlobPageFetch StorePageFetch(const PageStore &store) {
	return [&store](const PagePointer &at, Page &out, const std::string &name) {
		store.ReadLive(at.file, at.page, out, name.c_str());
	};
}

std::string ReadBlob(const PageStore &store, uint64_t lob_unit, const std::string &data_ptr, int64_t on_disk_size,
					 const std::string &what) {
	return ReadBlob(StorePageFetch(store), lob_unit, data_ptr, on_disk_size, what);
}

std::string ReadOffRowEntry(const PageStore &store, uint64_t lob_unit, const std::string &pointer, uint32_t length,
							const std::string &what) {
	return ReadOffRowEntry(StorePageFetch(store), lob_unit, pointer, length, what);
}

std::string ReadBlob(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &data_ptr, int64_t on_disk_size,
					 const std::string &what, const LobLeavesAhead *ahead) {
	if (on_disk_size < 0 || static_cast<uint64_t>(on_disk_size) > 0x7FFFFFFFull) {
		throw FormatError("backup: " + what + " claims " + std::to_string(on_disk_size) + " bytes");
	}
	const OffRowPointer pointer =
		ParseOffRowPointer(reinterpret_cast<const uint8_t *>(data_ptr.data()), data_ptr.size(), what);
	if (pointer.form != OffRowForm::RootPointer) {
		throw FormatError("backup: " + what + "'s data_ptr is not a 16-byte root pointer");
	}
	const std::string name = "a LOB fragment of " + what;
	// Reserved up to a page's worth of fragments at most: the claimed size is the walk's bound, not yet the tree's.
	BlobSink sink(static_cast<size_t>(std::min<int64_t>(on_disk_size, 1 << 20)));
	LobUnits units;
	units.lob = lob_unit;
	LobPageFetch pages = [&](const PagePointer &at, Page &out) { fetch(at, out, name); };
	if (ahead) {
		pages = LeavesReadAhead(pages, pointer, static_cast<uint64_t>(on_disk_size), units,
								static_cast<uint64_t>(on_disk_size), what, *ahead);
	}
	WalkLob(pages, pointer, units, LobWalk::Assemble, static_cast<uint64_t>(on_disk_size), what, sink);
	if (sink.out.size() != static_cast<size_t>(on_disk_size)) {
		throw FormatError("backup: " + what + " is " + std::to_string(sink.out.size()) + " bytes, its on_disk_size " +
						  std::to_string(on_disk_size));
	}
	return std::move(sink.out);
}

std::string UnwrapBlob(const uint8_t *data, size_t size, uint64_t max_bytes, const std::string &what) {
	if (size < 4 || U32(data) != 0) {
		throw FormatError("backup: " + what + " is not a blob container (its first word is not 0)");
	}
	std::string out;
	size_t at = 4;
	while (at < size) {
		if (size - at < 8) {
			throw FormatError("backup: " + what + "'s container ends inside a frame header");
		}
		const uint32_t uncompressed = U32(data + at);
		const uint32_t compressed = U32(data + at + 4);
		at += 8;
		if (uncompressed == 0 || uncompressed > CONTAINER_FRAME_MAX || compressed == 0 || compressed > size - at) {
			throw FormatError("backup: " + what + "'s container has a frame of " + std::to_string(uncompressed) +
							  " bytes from " + std::to_string(compressed) + ", with " + std::to_string(size - at) +
							  " left");
		}
		if (out.size() + uncompressed > max_bytes) {
			throw FormatError("backup: " + what + "'s container holds more than " + std::to_string(max_bytes) +
							  " bytes");
		}
		const size_t from = out.size();
		out.resize(from + uncompressed);
		uint8_t *dst = reinterpret_cast<uint8_t *>(&out[from]);
		if (compressed == uncompressed) {
			std::memcpy(dst, data + at, uncompressed);	// a frame stored as it is
		} else {
			XpressHuffmanDecode(data + at, compressed, dst, uncompressed);
		}
		at += compressed;
	}
	return out;
}

namespace {

class StoredBlob : public BlobBytes {
public:
	StoredBlob(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &data_ptr, int64_t on_disk_size,
			   const std::string &what, const LobLeavesAhead *ahead)
		: what_(what), lob_unit_(lob_unit) {
		if (on_disk_size < 0 || static_cast<uint64_t>(on_disk_size) > 0x7FFFFFFFull) {
			throw FormatError("backup: " + what + " claims " + std::to_string(on_disk_size) + " bytes");
		}
		size_ = static_cast<uint64_t>(on_disk_size);
		const OffRowPointer pointer =
			ParseOffRowPointer(reinterpret_cast<const uint8_t *>(data_ptr.data()), data_ptr.size(), what);
		if (pointer.form != OffRowForm::RootPointer) {
			throw FormatError("backup: " + what + "'s data_ptr is not a 16-byte root pointer");
		}
		Use(fetch);
		if (ahead && ahead->read && ahead->window_pages > 0) {
			read_ = ahead->read;
			window_ = ahead->window_pages;
		}
		LobUnits units;
		units.lob = lob_unit;
		bool small = false;
		leaves_ = MapLobLeaves(pages_, pointer, units, size_, what, read_, &small);
		if (small) {
			leaves_.clear();
			whole_ = ReadBlob(fetch, lob_unit, data_ptr, on_disk_size, what);
			return;
		}
		const uint64_t total = leaves_.empty() ? 0 : leaves_.back().offset + leaves_.back().length;
		if (total != size_) {
			throw FormatError("backup: " + what + " is " + std::to_string(total) + " bytes, its on_disk_size " +
							  std::to_string(size_));
		}
	}

	uint64_t Size() const override {
		return size_;
	}

	void Read(uint64_t offset, size_t size, uint8_t *out) override {
		if (offset > size_ || size > size_ - offset) {
			throw FormatError("backup: " + what_ + ": a read of " + std::to_string(size) + " bytes at " +
							  std::to_string(offset) + ", past its " + std::to_string(size_));
		}
		if (size == 0) {
			return;
		}
		if (leaves_.empty()) {
			std::memcpy(out, whole_.data() + offset, size);
			return;
		}
		size_t i = Find(offset);
		while (size > 0) {
			const LobLeaf &leaf = leaves_[i];
			const uint8_t *bytes = Leaf(i);
			const uint64_t from = offset - leaf.offset;
			const size_t take = static_cast<size_t>(std::min<uint64_t>(size, leaf.length - from));
			std::memcpy(out, bytes + from, take);
			out += take;
			offset += take;
			size -= take;
			i++;
		}
	}

	uint64_t HeldBytes() const override {
		return leaves_.capacity() * sizeof(LobLeaf) + PAGE_SIZE + whole_.capacity();
	}

	void Use(const BlobPageFetch &fetch) override {
		const std::string name = "a LOB fragment of " + what_;
		pages_ = [fetch, name](const PagePointer &at, Page &out) { fetch(at, out, name); };
	}

	void Prefetch() override {
		if (read_ && read_to_ == 0 && !leaves_.empty()) {
			ReadAhead(0);
		}
	}

private:
	//! Leaves [i, i + window) read ahead (LeavesReadAhead's way), at most to the last.
	void ReadAhead(size_t i) {
		read_to_ = std::min(leaves_.size(), i + window_);
		if (read_to_ - i >= 2) {
			std::vector<PagePointer> pages;
			pages.reserve(read_to_ - i);
			for (size_t j = i; j < read_to_; j++) {
				pages.push_back(leaves_[j].page);
			}
			read_(pages);
		}
	}

	//! The leaf holding byte `offset` (the reads mostly go on from the last one's).
	size_t Find(uint64_t offset) const {
		if (held_ < leaves_.size()) {
			for (size_t i = held_; i < leaves_.size() && i <= held_ + 1; i++) {
				if (offset >= leaves_[i].offset && offset - leaves_[i].offset < leaves_[i].length) {
					return i;
				}
			}
		}
		auto it = std::upper_bound(leaves_.begin(), leaves_.end(), offset,
								   [](uint64_t o, const LobLeaf &leaf) { return o < leaf.offset; });
		return static_cast<size_t>(it - leaves_.begin()) - 1;  // leaves tile [0, size_): one holds it
	}

	const uint8_t *Leaf(size_t i) {
		if (i == held_) {
			return held_bytes_;
		}
		if (read_ && i >= read_to_) {
			ReadAhead(i);  // the next window, as the reads reach it
		}
		held_ = leaves_.size();	 // none, until the read below is checked
		held_bytes_ = ReadLobLeaf(pages_, lob_unit_, leaves_[i], what_, page_);
		held_ = i;
		return held_bytes_;
	}

	std::string what_;
	uint64_t lob_unit_;
	uint64_t size_ = 0;
	LobPageFetch pages_;
	LobLeavesRead read_;
	size_t window_ = 0;
	size_t read_to_ = 0;
	std::vector<LobLeaf> leaves_;
	std::string whole_;	 // a SMALL_ROOT's bytes
	Page page_;
	size_t held_ = static_cast<size_t>(-1);
	const uint8_t *held_bytes_ = nullptr;
};

class UnwrappedBlob : public BlobBytes {
public:
	UnwrappedBlob(std::unique_ptr<BlobBytes> stored, uint64_t max_bytes, const std::string &what)
		: stored_(std::move(stored)), what_(what) {
		const uint64_t n = stored_->Size();
		uint8_t word[8];
		if (n < 4) {
			throw FormatError("backup: " + what + " is not a blob container (its first word is not 0)");
		}
		stored_->Read(0, 4, word);
		if (U32(word) != 0) {
			throw FormatError("backup: " + what + " is not a blob container (its first word is not 0)");
		}
		// Every frame's header checked and its size summed -- the content's size --, none kept: the index is built as
		// the reads reach the frames (IndexTo; the review of #750: frames of a byte each claiming 64 KB would make an
		// index of 24 bytes a 9 stored before any frame is decoded).
		uint64_t at = 4;
		while (at < n) {
			const Frame f = HeaderAt(at, n, word);
			if (size_ + f.uncompressed > max_bytes) {
				throw FormatError("backup: " + what + "'s container holds more than " + std::to_string(max_bytes) +
								  " bytes");
			}
			size_ += f.uncompressed;
			at = f.stored_at + f.compressed;
		}
		next_at_ = 4;
	}

	uint64_t Size() const override {
		return size_;
	}

	void Read(uint64_t offset, size_t size, uint8_t *out) override {
		if (offset > size_ || size > size_ - offset) {
			throw FormatError("backup: " + what_ + ": a read of " + std::to_string(size) + " bytes at " +
							  std::to_string(offset) + ", past its " + std::to_string(size_));
		}
		if (size == 0) {
			return;
		}
		IndexTo(offset + size - 1);
		auto it = std::upper_bound(frames_.begin(), frames_.end(), offset,
								   [](uint64_t o, const Frame &f) { return o < f.unwrapped_at; });
		size_t k = static_cast<size_t>(it - frames_.begin()) - 1;
		while (size > 0) {
			const Frame &f = frames_[k];
			const uint8_t *bytes = Decoded(k);
			const uint64_t from = offset - f.unwrapped_at;
			const size_t take = static_cast<size_t>(std::min<uint64_t>(size, f.uncompressed - from));
			std::memcpy(out, bytes + from, take);
			out += take;
			offset += take;
			size -= take;
			k++;
		}
	}

	uint64_t HeldBytes() const override {
		// Its two kept frames, each of its content's bytes at most, and a frame's compressed bytes (at most its
		// stored).
		const uint64_t frame = std::min<uint64_t>(CONTAINER_FRAME_MAX, size_);
		return stored_->HeldBytes() + frames_.capacity() * sizeof(Frame) + 2 * frame +
			   std::max<uint64_t>(compressed_.capacity(), std::min<uint64_t>(frame, stored_->Size()));
	}

	void Use(const BlobPageFetch &fetch) override {
		stored_->Use(fetch);
	}

	void Prefetch() override {
		stored_->Prefetch();
	}

private:
	struct Frame {
		uint64_t stored_at;		// its compressed bytes', past its header
		uint64_t unwrapped_at;	// its first byte's in the content
		uint32_t compressed;
		uint32_t uncompressed;
	};

	//! The frame whose header is at `at` of the `n` stored bytes, checked as UnwrapBlob checks it (unwrapped_at unset).
	Frame HeaderAt(uint64_t at, uint64_t n, uint8_t *word) {
		if (n - at < 8) {
			throw FormatError("backup: " + what_ + "'s container ends inside a frame header");
		}
		stored_->Read(at, 8, word);
		const uint32_t uncompressed = U32(word);
		const uint32_t compressed = U32(word + 4);
		at += 8;
		if (uncompressed == 0 || uncompressed > CONTAINER_FRAME_MAX || compressed == 0 || compressed > n - at) {
			throw FormatError("backup: " + what_ + "'s container has a frame of " + std::to_string(uncompressed) +
							  " bytes from " + std::to_string(compressed) + ", with " + std::to_string(n - at) +
							  " left");
		}
		return Frame{at, 0, compressed, uncompressed};
	}

	//! The frames indexed through the one holding content byte `last` (the open checked every header).
	void IndexTo(uint64_t last) {
		uint8_t word[8];
		while (indexed_ <= last) {
			Frame f = HeaderAt(next_at_, stored_->Size(), word);
			f.unwrapped_at = indexed_;
			frames_.push_back(f);
			indexed_ += f.uncompressed;
			next_at_ = f.stored_at + f.compressed;
		}
	}

	//! Frame k decoded, one of the last two kept.
	const uint8_t *Decoded(size_t k) {
		for (auto &kept : kept_) {
			if (kept.frame == k) {
				return kept.bytes.data();
			}
		}
		Kept &slot = kept_[next_];
		next_ ^= 1;
		slot.frame = static_cast<size_t>(-1);  // none, until decoded (frames_ grows: its size names a frame later)
		const Frame &f = frames_[k];
		slot.bytes.reserve(f.uncompressed);	 // exactly: a frame at most, not twice the last one's
		slot.bytes.resize(f.uncompressed);
		if (f.compressed == f.uncompressed) {
			stored_->Read(f.stored_at, f.compressed, slot.bytes.data());  // a frame stored as it is
		} else {
			compressed_.reserve(f.compressed);
			compressed_.resize(f.compressed);
			stored_->Read(f.stored_at, f.compressed, compressed_.data());
			XpressHuffmanDecode(compressed_.data(), f.compressed, slot.bytes.data(), f.uncompressed);
		}
		slot.frame = k;
		return slot.bytes.data();
	}

	struct Kept {
		size_t frame = static_cast<size_t>(-1);
		std::vector<uint8_t> bytes;
	};

	std::unique_ptr<BlobBytes> stored_;
	std::string what_;
	uint64_t size_ = 0;
	std::vector<Frame> frames_;	 // indexed so far: the content's [0, indexed_)
	uint64_t indexed_ = 0;
	uint64_t next_at_ = 4;	// the next frame's header
	Kept kept_[2];
	size_t next_ = 0;
	std::vector<uint8_t> compressed_;
};

}  // namespace

namespace {

std::atomic<uint64_t> window_for_tests{0};

//! `out` grown to `need` bytes of `blob` from its current size, in pieces as large as what is read already (64 KB at
//! least): never more than twice what was read is held when a read fails.
void GrowRead(BlobBytes &blob, uint64_t need, std::vector<uint8_t> &out, uint64_t at) {
	while (out.size() < need) {
		const size_t from = out.size();
		const size_t piece =
			static_cast<size_t>(std::min<uint64_t>(need - from, std::max<uint64_t>(uint64_t(64) << 10, from)));
		out.reserve(from + piece);	// exactly: a resize past the capacity would double it
		out.resize(from + piece);
		blob.Read(at + from, piece, out.data() + from);
	}
}

}  // namespace

std::vector<uint8_t> ReadSegmentHead(BlobBytes &blob, bool vld) {
	const uint64_t n = blob.Size();
	std::vector<uint8_t> head;
	GrowRead(blob, std::min<uint64_t>(n, 64), head, 0);
	auto read_to = [&](uint64_t need) {
		if (need > n) {
			return false;  // past the blob: the parse refuses it
		}
		GrowRead(blob, need, head, 0);
		return true;
	};
	if (!vld) {
		read_to(SegmentReader::HeadBytes(head.data(), head.size()));
		return head;
	}
	// Encoding 5: its bookmarks (B, +20) and RLE entries (R, +28) say where its VLD header is (34 + 8(B + R)), which
	// says how many page sizes follow it.
	if (head.size() < 32) {
		return head;
	}
	if (!read_to(34 + 8 * (static_cast<uint64_t>(U32(head.data() + 20)) + U32(head.data() + 28)) + 24)) {
		return head;
	}
	read_to(VldReader::HeadBytes(head.data(), head.size()));
	return head;
}

uint64_t BlobWords::Window() {
	const uint64_t test = window_for_tests.load(std::memory_order_relaxed);
	return test ? test : uint64_t(128) << 10;
}

const uint8_t *BlobWords::Words(uint64_t first, uint64_t count) {
	const uint64_t from = at_ + 8 * first, bytes = 8 * count;
	if (from < start_ || from + bytes > start_ + buffer_.size()) {
		const uint64_t rest = blob_.Size() > from ? blob_.Size() - from : 0;
		buffer_.resize(static_cast<size_t>(std::max<uint64_t>(bytes, std::min<uint64_t>(Window(), rest))));
		blob_.Read(from, buffer_.size(), buffer_.data());
		start_ = from;
	}
	return buffer_.data() + (from - start_);
}

const uint8_t *BlobPages::Page(uint32_t p, uint64_t offset, uint32_t size) {
	(void)p;
	buffer_.clear();
	GrowRead(blob_, size, buffer_, offset);
	return buffer_.data();
}

void SetSegmentWindowForTests(uint64_t bytes) {
	window_for_tests.store(bytes, std::memory_order_relaxed);
}

uint64_t SmallSegmentBytes() {
	return window_for_tests.load(std::memory_order_relaxed) ? 0 : uint64_t(64) << 10;
}

std::unique_ptr<BlobBytes> OpenStoredBlob(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &data_ptr,
										  int64_t on_disk_size, const std::string &what, const LobLeavesAhead *ahead) {
	return std::unique_ptr<BlobBytes>(new StoredBlob(fetch, lob_unit, data_ptr, on_disk_size, what, ahead));
}

std::unique_ptr<BlobBytes> OpenUnwrapped(std::unique_ptr<BlobBytes> stored, uint64_t max_bytes,
										 const std::string &what) {
	return std::unique_ptr<BlobBytes>(new UnwrappedBlob(std::move(stored), max_bytes, what));
}

std::string ReadOffRowEntry(const BlobPageFetch &fetch, uint64_t lob_unit, const std::string &pointer, uint32_t length,
							const std::string &what, const LobLeavesAhead *ahead) {
	// A LOB value's most (2^31 - 1, the rowstore's MAX_OFF_ROW_BYTES): a longer claim is no value's.
	if (length > 0x7FFFFFFFu) {
		throw FormatError("backup: " + what + " claims " + std::to_string(length) + " bytes, past a LOB's 2^31 - 1");
	}
	const OffRowPointer root =
		ParseOffRowPointer(reinterpret_cast<const uint8_t *>(pointer.data()), pointer.size(), what);
	if (root.form != OffRowForm::RootPointer) {
		throw FormatError("backup: " + what + "'s pointer is not a 16-byte root pointer");
	}
	// The container's most: its first word, a frame header a 64 KB frame, the value stored as it is.
	const uint64_t bound = 4 + 8 * (static_cast<uint64_t>(length) / CONTAINER_FRAME_MAX + 1) + length;
	const std::string name = "a LOB fragment of " + what;
	BlobSink sink(static_cast<size_t>(std::min<uint64_t>(bound, 1 << 20)));
	LobUnits units;
	units.lob = lob_unit;
	LobPageFetch pages = [&](const PagePointer &at, Page &out) { fetch(at, out, name); };
	if (ahead) {
		pages = LeavesReadAhead(pages, root, length, units, bound, what, *ahead);
	}
	WalkLob(pages, root, units, LobWalk::Assemble, bound, what, sink);
	// The content is the blob container (E5§3.5): a first word 0 and frames that unwrap to exactly `length`. Only
	// content that is not one, already `length` bytes, is the value as it is (E5's reading) -- tried second, so a
	// container whose frames happen to total `length` bytes is never taken for the value.
	const uint8_t *content = reinterpret_cast<const uint8_t *>(sink.out.data());
	const bool raw_length = sink.out.size() == length;
	if (sink.out.size() >= 4 && content[0] == 0 && content[1] == 0 && content[2] == 0 && content[3] == 0) {
		std::string value;
		std::string error;
		try {
			value = UnwrapBlob(content, sink.out.size(), length, what);
		} catch (FormatError &e) {
			error = e.what();
		}
		if (error.empty() && value.size() == length) {
			return value;
		}
		if (!raw_length) {
			throw FormatError(error.empty() ? "backup: " + what + " is " + std::to_string(value.size()) +
												  " bytes, its pointer says " + std::to_string(length)
											: error);
		}
	} else if (!raw_length) {
		throw FormatError("backup: " + what + " is " + std::to_string(sink.out.size()) +
						  " bytes and no blob container, its pointer says " + std::to_string(length));
	}
	return std::move(sink.out);
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
