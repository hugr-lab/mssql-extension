#include "backup/columnstore/cs_segment.hpp"

#include "backup/backup_bytes.hpp"

#include <algorithm>

namespace duckdb {
namespace mssql {
namespace backup {
namespace columnstore {

namespace {

uint16_t U16(const uint8_t *p) {
	return static_cast<uint16_t>(p[0] | p[1] << 8);
}

uint32_t U32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
		   static_cast<uint32_t>(p[3]) << 24;
}

uint64_t U64(const uint8_t *p) {
	return static_cast<uint64_t>(U32(p)) | static_cast<uint64_t>(U32(p + 4)) << 32;
}

//! Values [index, index + count) of a bit-pack array of width W, plus `min_id` (int64 wrap). A word at a time:
//! the run's first and last words in part, the ones between whole, their PER shifts constant.
template <uint32_t W>
void UnpackWidth(const uint8_t *words, uint64_t index, size_t count, int64_t min_id, int64_t *out) {
	constexpr uint32_t PER = 64 / W;
	constexpr uint64_t MASK = W == 64 ? ~uint64_t(0) : (uint64_t(1) << (W % 64)) - 1;
	const uint64_t base = static_cast<uint64_t>(min_id);
	uint64_t word = index / PER;
	uint32_t slot = static_cast<uint32_t>(index % PER);
	size_t done = 0;
	if (slot != 0) {
		const uint64_t w = U64(words + 8 * word++);
		for (; slot < PER && done < count; slot++, done++) {
			out[done] = static_cast<int64_t>(base + ((w >> (slot * W % 64)) & MASK));
		}
	}
	while (count - done >= PER) {
		const uint64_t w = U64(words + 8 * word++);
		for (uint32_t s = 0; s < PER; s++) {
			out[done + s] = static_cast<int64_t>(base + ((w >> (s * W % 64)) & MASK));
		}
		done += PER;
	}
	if (done < count) {
		const uint64_t w = U64(words + 8 * word);
		for (uint32_t s = 0; done < count; s++, done++) {
			out[done] = static_cast<int64_t>(base + ((w >> (s * W % 64)) & MASK));
		}
	}
}

}  // namespace

bool KnownBitWidth(uint32_t width) {
	switch (width) {
	case 1:
	case 2:
	case 3:
	case 4:
	case 5:
	case 6:
	case 7:
	case 8:
	case 9:
	case 10:
	case 12:
	case 16:
	case 21:
	case 32:
	case 64:
		return true;
	default:
		return false;
	}
}

SegmentReader::SegmentReader(const uint8_t *data, size_t size, bool wide, uint64_t row_count, const std::string &what)
	: row_count_(row_count) {
	auto refuse = [&](const std::string &why) { throw FormatError("backup: " + what + " (a segment): " + why); };
	if (size < SEGMENT_HEADER_SIZE) {
		refuse("shorter than its header");
	}
	if (U32(data + 16) != SEGMENT_LOB_TYPE) {
		refuse("lob type " + std::to_string(U32(data + 16)) + ", not 3");
	}
	const uint64_t bookmarks = U32(data + 20), units = U32(data + 28), words = U32(data + 36);
	width_ = U16(data + 34);
	min_id_ = static_cast<int64_t>(U64(data + 40));
	if (SEGMENT_HEADER_SIZE + 8 * (bookmarks + units + words) != size) {
		refuse("48 + 8(B + R + U) = " + std::to_string(SEGMENT_HEADER_SIZE + 8 * (bookmarks + units + words)) +
			   " bytes, its size " + std::to_string(size));
	}
	if (wide && units % 2 != 0) {
		refuse("a wide RLE array of " + std::to_string(units) + " units");
	}
	if (width_ != 0 && !KnownBitWidth(width_)) {
		refuse("bit-pack width " + std::to_string(width_) + ", not one of the 15");
	}
	const uint64_t per = width_ == 0 ? 0 : 64 / width_;
	const uint64_t capacity = words * per;	// the bit-pack array's values
	const uint8_t *rle = data + SEGMENT_HEADER_SIZE + 8 * bookmarks;
	words_ = rle + 8 * units;
	const size_t entries = static_cast<size_t>(wide ? units / 2 : units);
	runs_.reserve(entries);
	uint64_t rows = 0, packed_next = 0;
	for (size_t i = 0; i < entries; i++) {
		SegmentRun r;
		uint64_t at;
		uint32_t flag = 0;
		if (wide) {
			const uint8_t *e = rle + 16 * i;
			const uint64_t value = U64(e);
			r.rows = U32(e + 8);
			flag = U32(e + 12);
			r.packed = flag == 1;
			at = ~value;
			r.value = static_cast<int64_t>(value);
		} else {
			const uint8_t *e = rle + 8 * i;
			const uint32_t value = U32(e);
			r.rows = U32(e + 4);
			r.packed = (value & 0x80000000u) != 0;
			at = static_cast<uint32_t>(~value);
			r.value = value;
		}
		if (r.rows == 0) {
			continue;  // carries nothing: the array's end, or a run of none
		}
		if (flag > 1) {
			refuse("a wide RLE entry flagged " + std::to_string(flag) + ", not 0 or 1");
		}
		if (r.rows > row_count - rows) {
			refuse("its runs hold more than its " + std::to_string(row_count) + " rows");
		}
		if (r.packed) {
			if (width_ == 0) {
				refuse("a bit-packed run under bit-pack width 0");
			}
			if (at != packed_next || r.rows > capacity - at) {
				refuse("a bit-packed run of " + std::to_string(r.rows) + " values at index " + std::to_string(at) +
					   ", the array's next " + std::to_string(packed_next) + " of " + std::to_string(capacity));
			}
			r.packed_at = at;
			packed_next = at + r.rows;
		}
		rows += r.rows;
		runs_.push_back(r);
	}
	if (rows != row_count) {
		refuse("its runs hold " + std::to_string(rows) + " rows, its row_count " + std::to_string(row_count));
	}
	switch (width_) {
	case 1:
		unpack_ = UnpackWidth<1>;
		break;
	case 2:
		unpack_ = UnpackWidth<2>;
		break;
	case 3:
		unpack_ = UnpackWidth<3>;
		break;
	case 4:
		unpack_ = UnpackWidth<4>;
		break;
	case 5:
		unpack_ = UnpackWidth<5>;
		break;
	case 6:
		unpack_ = UnpackWidth<6>;
		break;
	case 7:
		unpack_ = UnpackWidth<7>;
		break;
	case 8:
		unpack_ = UnpackWidth<8>;
		break;
	case 9:
		unpack_ = UnpackWidth<9>;
		break;
	case 10:
		unpack_ = UnpackWidth<10>;
		break;
	case 12:
		unpack_ = UnpackWidth<12>;
		break;
	case 16:
		unpack_ = UnpackWidth<16>;
		break;
	case 21:
		unpack_ = UnpackWidth<21>;
		break;
	case 32:
		unpack_ = UnpackWidth<32>;
		break;
	case 64:
		unpack_ = UnpackWidth<64>;
		break;
	default:
		break;	// 0: no bit-packed run
	}
}

void SegmentReader::Next(int64_t *out, size_t n) {
	size_t done = 0;
	while (done < n) {
		const SegmentRun &r = runs_[run_];
		const size_t take = static_cast<size_t>(std::min<uint64_t>(r.rows - in_run_, n - done));
		if (r.packed) {
			unpack_(words_, r.packed_at + in_run_, take, min_id_, out + done);
		} else {
			std::fill(out + done, out + done + take, r.value);
		}
		done += take;
		in_run_ += take;
		if (in_run_ == r.rows) {
			run_++;
			in_run_ = 0;
		}
	}
	position_ += n;
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
