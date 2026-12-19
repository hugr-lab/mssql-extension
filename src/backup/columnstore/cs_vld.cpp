#include "backup/columnstore/cs_vld.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_xpress.hpp"

#include <algorithm>
#include <cstring>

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

constexpr size_t BOOKMARKS_AT = 34;
constexpr size_t PAGE_HEADER = 12;
constexpr uint16_t VARIABLE = 0xFFFF;
constexpr uint16_t NULL_OFFSET = 0xFFFE;

//! Where the page size array's sizes begin, and P, from a head of `size` bytes; false when it does not reach them.
bool PageArray(const uint8_t *data, size_t size, uint64_t &sizes_at, uint64_t &pages) {
	if (size < BOOKMARKS_AT) {
		return false;
	}
	const uint64_t vld_header = BOOKMARKS_AT + 8 * (static_cast<uint64_t>(U32(data + 20)) + U32(data + 28));
	if (size < vld_header + 24) {
		return false;
	}
	pages = U32(data + vld_header + 20);
	sizes_at = vld_header + 24;
	return true;
}

}  // namespace

uint64_t VldReader::HeadBytes(const uint8_t *data, size_t size) {
	uint64_t sizes_at = 0, pages = 0;
	if (!PageArray(data, size, sizes_at, pages)) {
		return 0;
	}
	return sizes_at + 4 * pages;
}

VldReader::VldReader(const uint8_t *head, size_t head_size, uint64_t segment_size, uint64_t row_count,
					 VldPageSource &pages, const RecordForm &form, const std::string &what)
	: pages_(&pages), what_(what), form_(form), row_count_(row_count) {
	Parse(head, head_size, segment_size, what);
}

VldReader::VldReader(const uint8_t *data, size_t size, uint64_t row_count, const RecordForm &form,
					 const std::string &what)
	: what_(what), form_(form), row_count_(row_count) {
	own_pages_.reset(new SpanPages(data));
	pages_ = own_pages_.get();
	Parse(data, size, size, what);
}

void VldReader::Parse(const uint8_t *data, size_t head_size, uint64_t segment_size, const std::string &what) {
	auto refuse = [&](const std::string &why) { throw FormatError("backup: " + what + " (encoding 5): " + why); };
	if (head_size < BOOKMARKS_AT) {
		refuse("shorter than its header");
	}
	if (U32(data + 16) != VLD_LOB_TYPE) {
		refuse("lob type " + std::to_string(U32(data + 16)) + ", not 7");
	}
	const uint64_t bookmarks = U32(data + 20), entries = U32(data + 28);
	uint64_t sizes_at = 0, pages = 0;
	if (!PageArray(data, head_size, sizes_at, pages) || head_size < sizes_at + 4 * pages) {
		refuse("its head of " + std::to_string(head_size) + " bytes short of its page sizes");
	}
	const uint64_t vld_header = BOOKMARKS_AT + 8 * (bookmarks + entries);
	const uint64_t strings = U32(data + vld_header + 4);
	// The pages, back to back after the head, ending at the segment's end.
	uint64_t at = sizes_at + 4 * pages;
	if (at > segment_size) {
		refuse("its head of " + std::to_string(at) + " bytes past its size " + std::to_string(segment_size));
	}
	page_.resize(static_cast<size_t>(pages));
	uint64_t values = 0;
	for (size_t p = 0; p < page_.size(); p++) {
		const uint32_t size = U32(data + sizes_at + 4 * p);
		if (size < PAGE_HEADER || size > segment_size - at) {
			refuse("page " + std::to_string(p) + " of " + std::to_string(size) + " bytes past its end or its header");
		}
		// Its header only: a source reading pages where they lie reads no page whole to check it (spec 088 task 7).
		const uint8_t *header = pages_->Page(static_cast<uint32_t>(p), at, PAGE_HEADER);
		if (U32(header) != 9) {
			refuse("page " + std::to_string(p) + " of sub-lob type " + std::to_string(U32(header)) + ", not 9");
		}
		// A page's body is at most 64 KB uncompressed: a value is at least a byte there, so no page holds more
		// values than that (bounded here, before a page is decoded and its values' arrays allocated).
		const uint32_t count = U32(header + 8);
		if (count > VLD_PAGE_MAX) {
			refuse("page " + std::to_string(p) + " of " + std::to_string(count) + " values, past " +
				   std::to_string(VLD_PAGE_MAX));
		}
		// A compressed page's body is its header's size, at most VLD_PAGE_MAX; an uncompressed one's its bytes, at most
		// that too (one past it is refused when it is decoded: the pages before it read, D5).
		const uint32_t body_bound =
			(header[4] & 0x0F) == 0 ? std::min<uint32_t>(size - PAGE_HEADER, VLD_PAGE_MAX) : VLD_PAGE_MAX;
		page_[p] = {at, size, values, count, body_bound};
		values += page_[p].count;
		at += size;
	}
	if (at != segment_size) {
		refuse("its pages end at " + std::to_string(at) + ", its size " + std::to_string(segment_size));
	}
	if (values != strings) {
		refuse("its pages hold " + std::to_string(values) + " values, its header " + std::to_string(strings));
	}
	// The runs, each within the values.
	const uint8_t *rle = data + BOOKMARKS_AT + 8 * bookmarks;
	uint64_t rows = 0;
	for (uint64_t i = 0; i < entries; i++) {
		const uint32_t value = U32(rle + 8 * i), count = U32(rle + 8 * i + 4);
		if (count == 0) {
			continue;  // the array's end, or a run of none
		}
		const uint32_t kind = value >> 30, index = (value >> 15) & 0x7FFF, page = value & 0x7FFF;
		if (kind != 1 && kind != 2) {
			refuse("an RLE entry of kind " + std::to_string(kind));
		}
		if (page >= page_.size() || index >= page_[page].count) {
			refuse("an RLE entry addressing value " + std::to_string(index) + " of page " + std::to_string(page) +
				   ", of " + std::to_string(page_.size()) + " pages");
		}
		const uint64_t first = page_[page].first + index;
		if (kind == 2 && count > values - first) {
			refuse("a run of " + std::to_string(count) + " values from " + std::to_string(first) + " past its " +
				   std::to_string(values));
		}
		if (count > row_count_ - rows) {
			refuse("its runs hold more than its " + std::to_string(row_count_) + " rows");
		}
		runs_.push_back({count, first, kind == 1});
		rows += count;
	}
	if (rows != row_count_) {
		refuse("its runs hold " + std::to_string(rows) + " rows, its row_count " + std::to_string(row_count_));
	}
}

uint32_t VldReader::PageOf(uint64_t value) const {
	// The last page whose first value is at or before it: an empty page shares its first with the page after it,
	// so the last one so placed holds the value (a value the runs address is below the pages' total, checked).
	auto it =
		std::upper_bound(page_.begin(), page_.end(), value, [](uint64_t v, const PageInfo &p) { return v < p.first; });
	return static_cast<uint32_t>((it - page_.begin()) - 1);
}

uint64_t VldReader::DecodedBytesBound() const {
	// A slot keeps the largest body and the largest arrays it held, maybe of two pages.
	uint64_t body = 0, count = 0;
	for (const auto &p : page_) {
		body = std::max<uint64_t>(body, p.body_bound);
		count = std::max<uint64_t>(count, p.count);
	}
	return std::min<uint64_t>(page_.size(), CACHED_PAGES) * (body + 8 * count + (count + 7) / 8);
}

uint64_t VldReader::HeldBytesBound() const {
	return runs_.capacity() * sizeof(Run) + page_.capacity() * sizeof(PageInfo) + DecodedBytesBound();
}

uint64_t VldReader::LargestStoredPage() const {
	uint64_t largest = 0;
	for (const auto &p : page_) {
		largest = std::max<uint64_t>(largest, p.size);
	}
	return largest;
}

const VldReader::Decoded &VldReader::Load(uint32_t page) {
	for (auto &c : cache_) {
		if (c.page == page) {
			return c;
		}
	}
	Decoded &d = cache_[next_slot_];
	next_slot_ = (next_slot_ + 1) % CACHED_PAGES;
	d.page = UINT32_MAX;  // until it is whole
	const PageInfo &info = page_[page];
	const std::string name = what_ + " page " + std::to_string(page);
	auto refuse = [&](const std::string &why) { throw FormatError("backup: " + name + " (encoding 5): " + why); };
	const uint8_t *stored = pages_->Page(page, info.offset, info.size);
	if ((stored[4] & ~0x1Fu) != 0) {
		refuse("a compression byte " + std::to_string(stored[4]) + " of bits other than its method's and 0x10");
	}
	const uint8_t compression = stored[4] & 0x0F;
	d.canonical = (stored[4] & 0x10) != 0;
	// Measured on a decimal(19) only; a decimal of 10 digits on stores 8 bytes of magnitude or more, so an int64 fits
	// its record form, a narrower one's would be cut.
	if (d.canonical && (form_.kind != RecordKind::Decimal || form_.width < 9)) {
		refuse("canonical values for a column not a decimal of 10 digits or more (only a decimal(19)'s measured)");
	}
	canonical_pages += d.canonical ? 1 : 0;
	const uint16_t common = U16(stored + 6);
	const uint32_t count = info.count;
	if (compression == 0) {
		if (info.size - PAGE_HEADER > VLD_PAGE_MAX) {
			refuse(std::to_string(info.size - PAGE_HEADER) + " bytes, past a page's " + std::to_string(VLD_PAGE_MAX));
		}
		d.body.assign(stored + PAGE_HEADER, stored + info.size);
	} else if (compression == 1) {
		if (info.size < PAGE_HEADER + 2) {
			refuse("shorter than its compressed header");
		}
		const uint32_t size = static_cast<uint32_t>(U16(stored + PAGE_HEADER)) + 1;
		d.body.reserve(size);  // exactly: a slot keeps at most its largest page's
		d.body.resize(size);
		XpressHuffmanDecode(stored + PAGE_HEADER + 2, info.size - PAGE_HEADER - 2, d.body.data(), size);
		compressed_pages++;
	} else {
		refuse("compression " + std::to_string(compression) + ", not 0 or 1");
	}
	const uint64_t body = d.body.size();
	if (common != VARIABLE ? static_cast<uint64_t>(count) * common > body : 2 * static_cast<uint64_t>(count) > body) {
		refuse(std::to_string(count) + " values" +
			   (common != VARIABLE ? " of " + std::to_string(common) + " bytes" : std::string(" and offsets")) +
			   " past its " + std::to_string(body) + " bytes");
	}
	d.start.assign(count, 0);
	d.end.assign(count, 0);
	d.null.assign(count, false);
	if (common != VARIABLE) {
		for (uint32_t k = 0; k < count; k++) {
			d.start[k] = k * common;
			d.end[k] = (k + 1) * common;
		}
		fixed_pages++;
	} else {
		const uint32_t strings_end = static_cast<uint32_t>(body - 2 * count);
		// Offsets in reverse order: value k's is the array's (count - 1 - k)th. A value ends where the next non-NULL
		// one starts; non-NULL offsets ascend within the strings.
		uint32_t next = strings_end;
		for (uint32_t k = count; k-- > 0;) {
			const uint16_t offset = U16(d.body.data() + strings_end + 2 * (count - 1 - k));
			if (offset == NULL_OFFSET) {
				d.null[k] = true;
				continue;
			}
			if (offset > next) {
				refuse("value " + std::to_string(k) + "'s offset " + std::to_string(offset) + " past the next's " +
					   std::to_string(next));
			}
			d.start[k] = offset;
			d.end[k] = next;
			next = offset;
		}
		variable_pages++;
	}
	d.page = page;
	return d;
}

void VldReader::ReadValue(uint64_t value, size_t row, uint32_t *sizes, bool *nulls, std::vector<uint64_t> &at) {
	const uint32_t p = PageOf(value);
	const Decoded &d = Load(p);
	const uint32_t slot = static_cast<uint32_t>(value - page_[p].first);
	nulls[row] = d.null[slot];
	const uint32_t length = d.end[slot] - d.start[slot];
	at[row] = arena_.size();
	if (d.canonical && !d.null[slot]) {
		// A canonical page's value: twice the unscaled integer, 8 bytes two's complement (measured on 2022:
		// -0.0001 as -2, 0.0003 as 6 in a decimal(19, 4); a column whose doubled values do not fit 64 bits
		// keeps its row bytes). An odd one is no value so stored.
		if (length != 8) {
			throw FormatError("backup: " + what_ + " page " + std::to_string(p) +
							  " (encoding 5): a canonical value of " + std::to_string(length) + " bytes");
		}
		uint64_t c = 0;
		for (int i = 7; i >= 0; i--) {
			c = c << 8 | d.body[d.start[slot] + i];
		}
		if ((c & 1) != 0) {
			throw FormatError("backup: " + what_ + " page " + std::to_string(p) +
							  " (encoding 5): an odd canonical value");
		}
		arena_.resize(arena_.size() + form_.width);
		form_.Pack(static_cast<int64_t>(c) / 2, arena_.data() + at[row]);
		sizes[row] = form_.width;
		return;
	}
	sizes[row] = length;
	arena_.insert(arena_.end(), d.body.begin() + d.start[slot], d.body.begin() + d.end[slot]);
}

void VldReader::Next(size_t n, const uint8_t **data, uint32_t *sizes, bool *nulls) {
	// The chunk's values copied into its arena, their pointers set once it is whole (it may grow). A value the chunk
	// read already shares its place (review of #705: 2048 repeat runs of one row each, of one 64 KB value, made an
	// 82 KB segment a 134 MB chunk): the arena holds each value of the chunk once, no more than its pages hold.
	arena_.clear();
	read_.clear();
	read_.reserve(n);
	std::vector<uint64_t> at(n);
	auto read_value = [&](uint64_t value, size_t row) {
		auto seen = read_.find(value);
		if (seen != read_.end()) {
			nulls[row] = nulls[seen->second];
			sizes[row] = sizes[seen->second];
			at[row] = at[seen->second];
			return;
		}
		ReadValue(value, row, sizes, nulls, at);
		read_.emplace(value, row);
	};
	for (size_t done = 0; done < n;) {
		const Run &r = runs_[run_];
		const size_t take = static_cast<size_t>(std::min<uint64_t>(r.rows - in_run_, n - done));
		if (r.repeat) {
			// One value for every row of the run: read (and its page decoded) once, its place shared.
			const size_t first = done;
			read_value(r.first, first);
			for (size_t k = 1; k < take; k++) {
				nulls[first + k] = nulls[first];
				sizes[first + k] = sizes[first];
				at[first + k] = at[first];
			}
			done += take;
			in_run_ += take;
			if (in_run_ == r.rows) {
				run_++;
				in_run_ = 0;
			}
			continue;
		}
		for (size_t k = 0; k < take; k++) {
			read_value(r.first + in_run_ + k, done + k);
		}
		done += take;
		in_run_ += take;
		if (in_run_ == r.rows) {
			run_++;
			in_run_ = 0;
		}
	}
	for (size_t k = 0; k < n; k++) {
		data[k] = arena_.data() + at[k];
	}
	position_ += n;
}

}  // namespace columnstore
}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
