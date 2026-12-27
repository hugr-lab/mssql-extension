#include "backup/backup_page_index.hpp"
#include "backup/backup_record.hpp"

#include "backup/backup_container.hpp"
#include "backup/backup_page.hpp"
#include "backup/backup_pass_search.hpp"

#include "backup/backup_bytes.hpp"
#include "backup/backup_gam.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <set>
#include <string>

namespace duckdb {
namespace mssql {
namespace backup {

static constexpr uint64_t GROUP_BYTES = static_cast<uint64_t>(PAGE_SIZE) * PAGES_PER_EXTENT;
static constexpr uint8_t PAGE_HEADER_VERSION = 1;
static constexpr uint8_t PAGE_TYPE_PAD = 101;
// Spec 087 (TDE): the 96-byte header every page keeps in clear; m_flagBits (u16 @4) bit 0x0800 or 0x0400 marks a
// page TDE encrypted (every page but the boot page and the file header, 376 of 376 pages of tde_small;
// E4c); the checksum of the page as stored @60, of the page in clear @64 (E4c: a TDE database's
// compressed backup holds its pages in clear, flag clear, that checksum @60 and zero @64).
static constexpr size_t PAGE_CLEAR_HEADER = 96;
static constexpr size_t PAGE_FLAG_BITS_HIGH = 5;
// Two bits, one a DEK: a database's first DEK marks its pages 0x0800, ALTER DATABASE ENCRYPTION KEY REGENERATE's
// 0x0400, the next 0x0800 again (spec 101 part 2 step B-2, 2022 and 2025 measured).
static constexpr uint8_t PAGE_FLAG_ENCRYPTED_HIGH = 0x08 | 0x04;
static constexpr size_t PAGE_CHECKSUM_AT = 60;
static constexpr size_t PAGE_CLEAR_CHECKSUM_AT = 64;
static constexpr uint32_t GAM_PAGE = 2;
static constexpr uint32_t SGAM_PAGE = 3;
static constexpr uint32_t DCM_PAGE = 6;
static constexpr uint32_t BCM_PAGE = 7;
static constexpr uint8_t PAGE_FLAG_TORN_HIGH = 0x01;  // m_flagBits 0x0100: TORN_PAGE_DETECTION's
static constexpr size_t SECTOR_SIZE = 512;
static constexpr uint8_t PAGE_FLAG_CHECKSUM_HIGH = 0x02;  // m_flagBits 0x0200: PAGE_VERIFY CHECKSUM's
// The fields of a page header the map reads: version @0, m_type @1, m_pageId @32, m_fileId @36.
static constexpr size_t HEADER_READ = 40;
// Bits per directory entry: one count per 8 words (512 extents).
static constexpr size_t DIRECTORY_WORDS = 8;

static int PopCount(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
	return __builtin_popcountll(x);
#else
	int n = 0;
	while (x) {
		x &= x - 1;
		n++;
	}
	return n;
#endif
}

void ExtentBitmap::Add(uint32_t extent) {
	if (sealed_) {
		throw FormatError("backup page index: an extent added to a sealed bitmap");
	}
	const size_t word = extent / 64;
	if (word >= words_.size()) {
		words_.resize(word + 1, 0);
	}
	const uint64_t bit = static_cast<uint64_t>(1) << (extent % 64);
	if (!(words_[word] & bit)) {
		words_[word] |= bit;
		count_++;
	}
}

bool ExtentBitmap::Contains(uint32_t extent) const {
	const size_t word = extent / 64;
	return word < words_.size() && (words_[word] >> (extent % 64)) & 1;
}

void ExtentBitmap::Seal() {
	sealed_ = true;
	words_.shrink_to_fit();
	directory_.assign((words_.size() + DIRECTORY_WORDS - 1) / DIRECTORY_WORDS + 1, 0);
	uint64_t total = 0;
	for (size_t w = 0; w < words_.size(); w++) {
		if (w % DIRECTORY_WORDS == 0) {
			directory_[w / DIRECTORY_WORDS] = total;
		}
		total += PopCount(words_[w]);
	}
	directory_.back() = total;
}

uint64_t ExtentBitmap::Rank(uint32_t extent) const {
	const size_t word = extent / 64;
	if (word >= words_.size()) {
		return count_;
	}
	const size_t block = word / DIRECTORY_WORDS;
	uint64_t rank = directory_[block];
	for (size_t w = block * DIRECTORY_WORDS; w < word; w++) {
		rank += PopCount(words_[w]);
	}
	const uint32_t within = extent % 64;
	if (within) {
		rank += PopCount(words_[word] & ((static_cast<uint64_t>(1) << within) - 1));
	}
	return rank;
}

bool ExtentBitmap::Select(uint64_t rank, uint32_t &extent) const {
	if (!sealed_ || rank >= count_) {
		return false;
	}
	// The last directory block whose count is <= rank, then word by word, then bit by bit.
	size_t lo = 0;
	size_t hi = directory_.size() - 1;	// the last entry is the total
	while (hi - lo > 1) {
		const size_t mid = lo + (hi - lo) / 2;
		if (directory_[mid] <= rank) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	uint64_t seen = directory_[lo];
	for (size_t w = lo * DIRECTORY_WORDS; w < words_.size(); w++) {
		const uint64_t bits = words_[w];
		const uint64_t in_word = static_cast<uint64_t>(PopCount(bits));
		if (seen + in_word <= rank) {
			seen += in_word;
			continue;
		}
		uint64_t rest = bits;
		for (unsigned b = 0; b < 64; b++) {
			if ((rest >> b) & 1) {
				if (seen == rank) {
					extent = static_cast<uint32_t>(w * 64 + b);
					return true;
				}
				seen++;
			}
		}
	}
	return false;
}

void PassMap::ForEachExtent(const std::function<void(const ExtentId &)> &fn) const {
	if (ranked_) {
		for (size_t f = 0; f < files_.size(); f++) {
			for (uint64_t r = 0; r < bitmaps_[f].Count(); r++) {
				ExtentId e;
				e.file = files_[f];
				if (bitmaps_[f].Select(r, e.extent)) {
					fn(e);
				}
			}
		}
		return;
	}
	for (const auto &run : runs_) {
		for (uint32_t i = 0; i < run.count; i++) {
			ExtentId e = run.first;
			e.extent += i;
			fn(e);
		}
	}
}

bool PassMap::Find(const ExtentId &extent, uint64_t &group) const {
	if (ranked_) {
		auto at = std::lower_bound(files_.begin(), files_.end(), extent.file);
		if (at == files_.end() || *at != extent.file) {
			return false;
		}
		const size_t f = static_cast<size_t>(at - files_.begin());
		if (!bitmaps_[f].Contains(extent.extent)) {
			return false;
		}
		group = file_first_group_[f] + bitmaps_[f].Rank(extent.extent);
		return true;
	}
	// The last run starting at or before the extent.
	auto it = std::upper_bound(runs_.begin(), runs_.end(), extent,
							   [](const ExtentId &e, const ExtentRun &r) { return e < r.first; });
	if (it == runs_.begin()) {
		return false;
	}
	--it;
	if (it->first.file != extent.file || extent.extent - it->first.extent >= it->count) {
		return false;
	}
	group = it->first_group + (extent.extent - it->first.extent);
	return true;
}

size_t PassMap::MemoryBytes() const {
	size_t bytes = runs_.capacity() * sizeof(ExtentRun) + files_.capacity() * sizeof(uint16_t) +
				   file_first_group_.capacity() * sizeof(uint64_t);
	for (const auto &b : bitmaps_) {
		bytes += b.MemoryBytes();
	}
	return bytes + pages.capacity() * sizeof(CarriedPage);
}

static std::string WhereName(const std::string &name, uint64_t offset) {
	return "backup file \"" + name + "\" at offset " + std::to_string(offset);
}

static std::string Where(const RandomAccess &stream, uint64_t offset) {
	return WhereName(stream.Name(), offset);
}

// The ranked form's bitmaps may hold at most this many bytes, or 8 runs' worth per extent run,
// whichever is more: a bitmap sized by its highest extent must not outgrow the runs it replaces
// (a sparse pass, or a crafted one naming a new file with a huge extent in every group).
static constexpr size_t RANKED_FLOOR_BYTES = 1 << 20;
static constexpr size_t RANKED_RUN_FACTOR = 8;

//! Builds a pass's map group by group: ranked while the order and the budget allow, runs from
//! the first group that breaks either (the bitmaps so far converted, in group order).
class PassMapBuilder {
public:
	explicit PassMapBuilder(PassMap &map) : map_(map) {}

	void Empty() {
		empty_seen_ = true;
	}

	void Extent(const ExtentId &extent, uint64_t group) {
		if (ranked_) {
			const bool in_order = !have_previous_ || previous_ < extent;
			if (!in_order || empty_seen_ || !FitsBudget(extent)) {
				ToRuns();
			}
		}
		if (ranked_) {
			if (files_.empty() || files_.back() != extent.file) {
				files_.push_back(extent.file);
				bitmaps_.emplace_back();
				first_group_.push_back(group);
				bitmap_bytes_ += ExtentBitmap::BytesFor(0);
			}
			const size_t before = bitmaps_.back().Words();
			bitmaps_.back().Add(extent.extent);
			bitmap_bytes_ += (bitmaps_.back().Words() - before) * sizeof(uint64_t) * 9 / 8;
			if (!have_previous_ || previous_.file != extent.file || previous_.extent + 1 != extent.extent) {
				run_count_++;
			}
		} else {
			AppendRun(extent, group);
		}
		previous_ = extent;
		have_previous_ = true;
	}

	void Finish(const std::string &name, uint64_t offset) {
		if (ranked_) {
			map_.ranked_ = true;
			map_.files_ = std::move(files_);
			map_.file_first_group_ = std::move(first_group_);
			map_.bitmaps_ = std::move(bitmaps_);
			for (auto &b : map_.bitmaps_) {
				b.Seal();
			}
			return;
		}
		std::sort(runs_.begin(), runs_.end(), [](const ExtentRun &a, const ExtentRun &b) { return a.first < b.first; });
		for (size_t i = 1; i < runs_.size(); i++) {
			const auto &a = runs_[i - 1];
			const auto &b = runs_[i];
			if (a.first.file == b.first.file && a.first.extent + a.count > b.first.extent) {
				throw FormatError("backup file \"" + name + "\" at offset " + std::to_string(offset) +
								  ": a data pass that carries extent " + std::to_string(b.first.file) + ":" +
								  std::to_string(b.first.extent) + " twice");
			}
		}
		map_.runs_ = std::move(runs_);
	}

private:
	bool FitsBudget(const ExtentId &extent) const {
		size_t grow = ExtentBitmap::BytesFor(extent.extent);
		if (!files_.empty() && files_.back() == extent.file) {
			const size_t have = bitmaps_.back().Words() * sizeof(uint64_t) * 9 / 8;
			grow = grow > have ? grow - have : 0;
		}
		const size_t budget = std::max(RANKED_FLOOR_BYTES, RANKED_RUN_FACTOR * (run_count_ + 1) * sizeof(ExtentRun));
		return bitmap_bytes_ + grow <= budget;
	}

	//! The ranked groups so far become runs: each file's extents in order, from its first group.
	void ToRuns() {
		ranked_ = false;
		for (size_t f = 0; f < files_.size(); f++) {
			uint64_t group = first_group_[f];
			ExtentId e;
			e.file = files_[f];
			bitmaps_[f].ForEach([&](uint32_t x) {
				e.extent = x;
				AppendRun(e, group++);
			});
		}
		files_.clear();
		bitmaps_.clear();
		first_group_.clear();
	}

	void AppendRun(const ExtentId &extent, uint64_t group) {
		if (!runs_.empty() && runs_.back().first.file == extent.file &&
			runs_.back().first.extent + runs_.back().count == extent.extent &&
			runs_.back().first_group + runs_.back().count == group) {
			runs_.back().count++;
			return;
		}
		ExtentRun run;
		run.first = extent;
		run.count = 1;
		run.first_group = group;
		runs_.push_back(run);
	}

	PassMap &map_;
	bool ranked_ = true;
	bool empty_seen_ = false;
	bool have_previous_ = false;
	ExtentId previous_;
	std::vector<uint16_t> files_;
	std::vector<ExtentBitmap> bitmaps_;
	std::vector<uint64_t> first_group_;
	size_t bitmap_bytes_ = 0;
	size_t run_count_ = 0;
	std::vector<ExtentRun> runs_;
};

// The extent a group's units name, checked unit by unit: a page sits at its own position of its
// extent's group, every page of a group names one extent, a unit is a page (header version 1), a
// pad page, or a zero unit.
static void ScanGroup(const std::string &name, uint64_t group_at, const uint8_t *group_bytes, GroupHeader &out,
					  std::vector<CarriedPage> *pages) {
	out.found = false;
	for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
		const uint8_t *unit = group_bytes + static_cast<size_t>(k) * PAGE_SIZE;
		const uint64_t at = group_at + static_cast<uint64_t>(k) * PAGE_SIZE;
		if (unit[0] == 0) {
			// A zero unit (an unallocated page of a copied extent) is all zeros: 13449 of 13451 seen.
			// The other two (a busy backup's second pass, E6 F2) carry a page id and little else: a
			// page caught while it was formatted. That unit is the page's latest copy, an
			// unformatted page the record reader returns no row from; it names its extent like a page.
			bool zeros = true;
			for (size_t i = 1; i < PAGE_SIZE && zeros; i++) {
				zeros = unit[i] == 0;
			}
			if (zeros) {
				continue;
			}
		} else if (unit[0] != PAGE_HEADER_VERSION) {
			throw FormatError(WhereName(name, at) + ": a unit with header version " + std::to_string(unit[0]) +
							  ", neither a page (1) nor a zero unit (0)");
		}
		if (unit[0] == PAGE_HEADER_VERSION && unit[1] == PAGE_TYPE_PAD) {
			continue;
		}
		ByteReader r(unit, HEADER_READ, "a page header", at);
		const uint32_t page = r.U32(32);
		const uint16_t file = r.U16(36);
		if (page % PAGES_PER_EXTENT != k) {
			throw FormatError(WhereName(name, at) + ": page " + std::to_string(file) + ":" + std::to_string(page) +
							  " at position " + std::to_string(k) + " of its extent group");
		}
		ExtentId e;
		e.file = file;
		e.extent = page / PAGES_PER_EXTENT;
		if (out.found && !(e == out.extent)) {
			throw FormatError(WhereName(name, at) + ": an extent group holding pages of two extents");
		}
		out.extent = e;
		out.found = true;
		if (pages) {
			CarriedPage c;
			c.page = page;
			c.file = file;
			if (unit[0] == PAGE_HEADER_VERSION) {
				const PageHeader header = ReadPageHeader(unit);
				c.type = header.type;
				c.unit = header.AllocationUnit();
				c.lsn = header.lsn;
			} else {
				c.unformatted = true;
			}
			pages->push_back(c);
		}
	}
}

PassHeaderScan::PassHeaderScan(std::string name, uint64_t stream_size, uint64_t offset, uint64_t length,
							   uint32_t number)
	: name_(std::move(name)), offset_(offset) {
	if (length < 2 || offset > stream_size || length > stream_size - offset) {
		throw FormatError(WhereName(name_, offset) + ": a data stream that does not fit the file");
	}
	if ((length - 2) % PAGE_SIZE != 0) {
		throw FormatError(WhereName(name_, offset) + ": a data stream of " + std::to_string(length) +
						  " bytes, not a 2-byte lead-in and whole 8 KB units");
	}
	map_.number = number;
	map_.units_offset = offset + 2;
	const uint64_t units = (length - 2) / PAGE_SIZE;
	if (units % PAGES_PER_EXTENT != 0) {
		throw FormatError(WhereName(name_, offset) + ": a data pass of " + std::to_string(units) +
						  " units, not whole 8-unit extent groups");
	}
	map_.groups_ = units / PAGES_PER_EXTENT;
	builder_.reset(new PassMapBuilder(map_));
}

PassHeaderScan::~PassHeaderScan() {}

uint64_t PassHeaderScan::GroupOffset(uint64_t group) const {
	return map_.units_offset + group * GROUP_BYTES;
}

void PassHeaderScan::ScanGroups(const std::string &name, uint64_t at, const uint8_t *bytes, uint64_t groups,
								std::vector<GroupHeader> &out, std::vector<CarriedPage> *pages) {
	out.resize(static_cast<size_t>(groups));
	for (uint64_t g = 0; g < groups; g++) {
		ScanGroup(name, at + g * GROUP_BYTES, bytes + g * GROUP_BYTES, out[static_cast<size_t>(g)], pages);
	}
}

void PassHeaderScan::Add(uint64_t first_group, const std::vector<GroupHeader> &groups) {
	if (!builder_) {
		throw FormatError(WhereName(name_, offset_) + ": a pass scan fed after it finished");
	}
	if (first_group != next_group_) {
		throw FormatError(WhereName(name_, offset_) + ": groups fed out of order (" + std::to_string(first_group) +
						  " after " + std::to_string(next_group_) + ")");
	}
	if (groups.size() > map_.groups_ - next_group_) {
		throw FormatError(WhereName(name_, offset_) + ": " + std::to_string(groups.size()) +
						  " groups fed past the pass's " + std::to_string(map_.groups_));
	}
	for (size_t i = 0; i < groups.size(); i++) {
		if (!groups[i].found) {
			builder_->Empty();
			continue;
		}
		builder_->Extent(groups[i].extent, next_group_ + i);
		map_.extents_++;
	}
	next_group_ += groups.size();
}

void PassHeaderScan::Feed(uint64_t first_group, const uint8_t *bytes, uint64_t groups) {
	if (first_group != next_group_) {
		throw FormatError(WhereName(name_, offset_) + ": groups fed out of order (" + std::to_string(first_group) +
						  " after " + std::to_string(next_group_) + ")");
	}
	if (groups > map_.groups_ - next_group_) {
		throw FormatError(WhereName(name_, offset_) + ": " + std::to_string(groups) + " groups fed past the pass's " +
						  std::to_string(map_.groups_));
	}
	const size_t had = map_.pages.size();
	try {
		ScanGroups(name_, GroupOffset(first_group), bytes, groups, scratch_, keep_pages_ ? &map_.pages : nullptr);
		Add(first_group, scratch_);
	} catch (...) {
		map_.pages.resize(had);	 // the groups not taken leave no page behind
		throw;
	}
}

PassMap PassHeaderScan::Finish() {
	if (!builder_ || next_group_ != map_.groups_) {
		throw FormatError(WhereName(name_, offset_) + ": a pass scan finished at group " + std::to_string(next_group_) +
						  " of " + std::to_string(map_.groups_));
	}
	builder_->Finish(name_, offset_);
	builder_.reset();
	return std::move(map_);
}

PassMap BuildPassMap(const RandomAccess &stream, uint64_t offset, uint64_t length, uint32_t number, bool keep_pages) {
	PassHeaderScan scan(stream.Name(), stream.Size(), offset, length, number);
	if (keep_pages) {
		scan.KeepPages();
	}
	// Reads of up to 16 groups (1 MiB), not one per header: the reader under it may be a container
	// whose every read decodes, or a remote file. The DuckDB layer feeds the same scan from
	// parallel ranges (D3a).
	static constexpr uint64_t GROUPS_PER_READ = 16;
	std::vector<uint8_t> bytes;
	for (uint64_t g = 0; g < scan.GroupCount(); g += GROUPS_PER_READ) {
		const uint64_t n = std::min(GROUPS_PER_READ, scan.GroupCount() - g);
		bytes.resize(static_cast<size_t>(n * GROUP_BYTES));
		stream.ReadAt(scan.GroupOffset(g), bytes.data(), bytes.size());
		scan.Feed(g, bytes.data(), n);
	}
	return scan.Finish();
}

// Allocation-page layout (spec 085 § Rules, allocation): PFS pages at 1 and every 8,088 pages;
// GAM / SGAM / DCM / BCM at 2 / 3 / 6 / 7 of the first 511,232-page interval and at +0 / +1 / +6 / +7
// of every later one (E17), whose GAM covers
// 63,904 extents with a 7,988-byte bitmap at page offset 194 (bit set = free); the boot page at 9 of file 1.
static constexpr uint32_t PFS_INTERVAL = 8088;
static constexpr uint8_t PAGE_TYPE_FILE_HEADER = 15;
static constexpr uint8_t PAGE_TYPE_DCM = 16;  // a GAM interval's differential changed map, its page 6
// The boot page: page 9 of file 1 only (as AllocationMap's).
static constexpr uint16_t BOOT_FILE = 1;
static constexpr uint32_t BOOT_PAGE = 9;
// Groups checked beside the ones the rule needs, spread over each file; a checked group of zero
// units only (an allocated extent with no allocated page) names nothing, so the next one is read,
// at most this many times.
static constexpr uint32_t RANK_CHECKS_PER_FILE = 16;
static constexpr uint32_t RANK_CHECK_STEPS = 8;
//! Spec 097 task 10, item 4: from this many GAM intervals within a file's recorded Size (16 GB), its later GAMs are
//! read side by side ahead of the chain (StartGamWarmUp) ...
static constexpr uint64_t LOCATED_INTERVALS = 4;
//! ... in at most this many waves of probes, each placed by what the waves before it read ...
static constexpr uint32_t LOCATE_WAVES = 3;
//! ... and one fewer for a window of up to this many GAMs, where the chain's reads in turn are few.
static constexpr uint64_t FEW_INTERVALS = 9;
//! The most groups a GAM's warm-up reads: one in the first wave, three in each after it (GamProbes).
static constexpr uint64_t WARM_READS_PER_GAM = 1 + 3 * (LOCATE_WAVES - 1);
static constexpr uint64_t NO_GROUP = ~uint64_t(0);	// RankedPassBuilder: no group kept

//! A page written under PAGE_VERIFY TORN_PAGE_DETECTION as it was before: the low two bits of the last byte of each
//! sector but the first are the server's mark, the ones they replaced kept in m_tornBits (u32 @60, bits 2k and 2k + 1
//! sector k's, bits 0 and 1 the mark). Marked after encryption, so put back before a page is decrypted (2022 measured).
static void PutBackTornBits(uint8_t *page) {
	if (page[0] != PAGE_HEADER_VERSION || !(page[PAGE_FLAG_BITS_HIGH] & PAGE_FLAG_TORN_HIGH)) {
		return;
	}
	const uint32_t bits = static_cast<uint32_t>(page[60]) | static_cast<uint32_t>(page[61]) << 8 |
						  static_cast<uint32_t>(page[62]) << 16 | static_cast<uint32_t>(page[63]) << 24;
	for (size_t sector = 1; sector < PAGE_SIZE / SECTOR_SIZE; sector++) {
		uint8_t &last = page[sector * SECTOR_SIZE + SECTOR_SIZE - 1];
		last = static_cast<uint8_t>((last & 0xFC) | ((bits >> (2 * sector)) & 3));
	}
	page[PAGE_FLAG_BITS_HIGH] &= static_cast<uint8_t>(~PAGE_FLAG_TORN_HIGH);
	std::memset(page + PAGE_CHECKSUM_AT, 0, 4);
}

namespace {

//! One group read from the pass: its 8 units, and the extent its pages name (if any).
struct ReadGroup {
	std::vector<uint8_t> bytes;
	bool has_extent = false;
	bool is_pad = true;	 // every unit a pad
	ExtentId extent;
};

//! What the 8 units in `out.bytes` name (`at`: where they lie, for errors): false when they are not pages, pads and
//! zero units at their positions.
bool ParseGroup(uint64_t at, ReadGroup &out) {
	out.has_extent = false;
	out.is_pad = true;
	for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
		uint8_t *unit = out.bytes.data() + static_cast<size_t>(k) * PAGE_SIZE;
		if (unit[0] == PAGE_HEADER_VERSION && unit[1] == PAGE_TYPE_PAD) {
			continue;
		}
		PutBackTornBits(unit);	// a file header, GAM or DCM page of the group is read next
		out.is_pad = false;
		if (unit[0] == 0) {
			continue;  // a zero unit (BuildPassMap checks its bytes; this path checks the shape)
		}
		if (unit[0] != PAGE_HEADER_VERSION) {
			return false;
		}
		ByteReader r(unit, HEADER_READ, "a page header", at + k * PAGE_SIZE);
		const uint32_t page = r.U32(32);
		ExtentId e;
		e.file = r.U16(36);
		e.extent = page / PAGES_PER_EXTENT;
		if (page % PAGES_PER_EXTENT != k || (out.has_extent && !(e == out.extent))) {
			return false;
		}
		out.extent = e;
		out.has_extent = true;
	}
	return true;
}

//! Reads group `g` of a pass of `groups` groups: false when `g` is past the pass or its units are
//! not pages, pads and zero units at their positions.
bool ReadPassGroup(const RandomAccess &stream, uint64_t units_offset, uint64_t groups, uint64_t g, ReadGroup &out) {
	if (g >= groups) {
		return false;
	}
	out.bytes.resize(GROUP_BYTES);
	stream.ReadAt(units_offset + g * GROUP_BYTES, out.bytes.data(), GROUP_BYTES);
	return ParseGroup(units_offset + g * GROUP_BYTES, out);
}

//! Page `page_in_extent` of a read group when it is a page of type `type`, else null.
const uint8_t *GroupPage(const ReadGroup &g, uint32_t page_in_extent, uint8_t type) {
	const uint8_t *unit = g.bytes.data() + static_cast<size_t>(page_in_extent) * PAGE_SIZE;
	return unit[0] == PAGE_HEADER_VERSION && unit[1] == type ? unit : nullptr;
}

//! Adds interval `interval`'s extents of a file of `size` pages, in order: its allocation pages'
//! extents (the PFS pages in it, its own first extent, in file 1 the boot page's in interval 0)
//! and the extents its GAM marks allocated. Every extent added is below the next interval's first.
//! Returns how many extents the interval's GAM marks allocated.
size_t AddInterval(uint16_t file, uint32_t size, uint32_t interval, const uint8_t *gam_bits, const uint8_t *dcm_bits,
				   ExtentBitmap &bitmap) {
	const uint64_t first_page = static_cast<uint64_t>(interval) * GAM_INTERVAL_PAGES;
	const uint32_t first_extent = interval * GAM_INTERVAL_EXTENTS;
	// The interval's GAM-allocated extents, past the recorded Size too: the Size is a lower bound (a
	// header image older than the last autogrow, DbReader's PROVENANCE), and the GAM marks nothing
	// allocated past the end of the data (measured, 2017-2025). The data's end, for the PFS pages:
	// the Size or the last allocated extent's end, whichever is later.
	std::vector<uint32_t> allocated;
	for (uint32_t i = 0; i < GAM_INTERVAL_EXTENTS; i++) {
		if (!GamMarksFree(gam_bits, i)) {
			allocated.push_back(first_extent + i);
		}
	}
	uint64_t data_end = size;
	if (!allocated.empty()) {
		data_end = std::max<uint64_t>(data_end, (static_cast<uint64_t>(allocated.back()) + 1) * PAGES_PER_EXTENT);
	}
	const uint64_t end_page = std::min<uint64_t>(first_page + GAM_INTERVAL_PAGES, data_end);
	std::vector<uint32_t> extents;
	extents.push_back(static_cast<uint32_t>(first_page / PAGES_PER_EXTENT));  // pages 0..7: header, PFS, GAM, ...
	if (file == BOOT_FILE && interval == 0 && size > BOOT_PAGE) {
		// The boot page's extent (only file 1 has one; another file's extent 1 is copied when its
		// GAM says allocated, like any other).
		extents.push_back(BOOT_PAGE / PAGES_PER_EXTENT);
	}
	// PFS pages: page 1, then every multiple of 8088.
	for (uint64_t p = (first_page / PFS_INTERVAL + 1) * PFS_INTERVAL; p < end_page; p += PFS_INTERVAL) {
		extents.push_back(static_cast<uint32_t>(p / PAGES_PER_EXTENT));
	}
	extents.insert(extents.end(), allocated.begin(), allocated.end());
	std::sort(extents.begin(), extents.end());
	for (uint32_t e : extents) {
		// A differential carries those of them its DCM marks (DQ-41 revisited: measured on 15
		// differentials -- plain, compressed, striped, of three files, under load, after a shrink).
		const uint32_t i = e - first_extent;
		if (!dcm_bits || ((dcm_bits[i / 8] >> (i % 8)) & 1)) {
			bitmap.Add(e);
		}
	}
	return allocated.size();
}

}  // namespace

//! Whether `e` holds an allocation page: the file header and an interval's GAM / SGAM / DCM / BCM (its first
//! extent), a PFS page (page 1 and every 8,088th), file 1's boot page (E17).
bool HoldsAllocationPage(const ExtentId &e) {
	const uint64_t first = static_cast<uint64_t>(e.extent) * PAGES_PER_EXTENT;
	if (first % GAM_INTERVAL_PAGES == 0 || (e.file == BOOT_FILE && e.extent == BOOT_PAGE / PAGES_PER_EXTENT)) {
		return true;
	}
	for (uint64_t p = first; p < first + PAGES_PER_EXTENT; p++) {
		if (p == 1 || p % PFS_INTERVAL == 0) {
			return true;
		}
	}
	return false;
}

//! The rank path's body (a friend of PassMap): false when the rule does not hold. One file of the
//! pass at a time -- its group 0 (StartFile), its intervals' extents (MapIntervals, an interval a
//! step: NextInterval), then the groups its ranks name (CheckLastExtent, CheckRanks).
class RankedPassBuilder {
public:
	static bool Build(const RandomAccess &stream, PassMap &result, uint64_t &reads, bool differential,
					  uint64_t warm_window) {
		RankedPassBuilder builder(stream, result, reads, differential, warm_window);
		return builder.Run();
	}

private:
	//! A file being mapped: its id and recorded Size, and the current interval's GAM (and DCM) page.
	struct MappedFile {
		uint16_t file = 0;
		uint32_t size = 0;
		std::vector<uint8_t> gam;
		std::vector<uint8_t> dcm;
	};
	//! What follows an interval: the file's next one, the file's end, or a pass the rule does not hold for.
	enum class Step { NextInterval, EndOfFile, Refuse };

	//! Spec 097 task 10, item 4: the GAM warm-up of the file being mapped (StartGamWarmUp, WarmGams).
	struct GamWarmUp {
		uint64_t intervals = 0;	 // the file's intervals within its recorded Size; 0: none warmed
		uint64_t until = 0;		 // the intervals warmed: [1, until)
		std::vector<std::pair<uint64_t, uint64_t>> points;	// the file's groups read: (extent, group), by extent
		uint64_t end = 0;									// the lowest group read past the file, else the pass's end
		bool end_read = false;
	};

	RankedPassBuilder(const RandomAccess &stream, PassMap &result, uint64_t &reads, bool differential,
					  uint64_t warm_window)
		: stream_(stream), result_(result), reads_(reads), differential_(differential), warm_window_(warm_window) {}

	bool Run();
	bool Read(uint64_t group, ReadGroup &out);
	bool NextFileGroup();
	bool StartFile(MappedFile &f) const;
	bool MapIntervals(MappedFile &f, ExtentBitmap &bitmap);
	void StartGamWarmUp(const MappedFile &f);
	void WarmGams(const MappedFile &f, uint64_t chain_group = NO_GROUP);
	bool GamProbes(const std::vector<std::pair<uint64_t, uint64_t>> &points, uint64_t end, bool end_read, uint32_t size,
				   uint64_t wanted, bool first_wave, std::vector<uint64_t> &probes) const;
	Step NextInterval(MappedFile &f, uint64_t extents, size_t allocated, uint32_t &interval);
	bool IsNextInterval(uint16_t file, uint32_t next_extent, const uint8_t *gam, const uint8_t *dcm,
						uint32_t &interval) const;
	bool CheckLastExtent(uint16_t file, const ExtentBitmap &bitmap, uint64_t count);
	bool CheckRanks(uint16_t file, const ExtentBitmap &bitmap, uint64_t count) const;
	bool VerifyRank(uint16_t file, const ExtentBitmap &bitmap, uint64_t count, uint64_t rank, uint64_t &reads) const;

	const RandomAccess &stream_;
	PassMap &result_;
	uint64_t &reads_;
	const bool differential_;
	const uint64_t warm_window_;  // the GAMs a window of the warm-up: UINT64_MAX uncapped
	GamWarmUp warm_;
	ReadGroup g_;
	uint64_t file_group_ = 0;  // the group of the current file's extent 0
	uint16_t last_file_ = 0;
	// The group read past a file's last interval (is the next interval's GAM there?) is the next
	// file's group 0 or a pad when it is not: kept, so that group is read once.
	uint64_t peeked_ = NO_GROUP;
	ReadGroup ahead_;
};

bool RankedPassBuilder::Read(uint64_t group, ReadGroup &out) {
	if (!ReadPassGroup(stream_, result_.units_offset, result_.groups_, group, out)) {
		return false;
	}
	reads_++;
	return true;
}

//! The current file's group 0 into g_: the one kept from the file before, else read.
bool RankedPassBuilder::NextFileGroup() {
	if (peeked_ == file_group_) {
		g_ = std::move(ahead_);
	} else if (!Read(file_group_, g_)) {
		return false;
	}
	peeked_ = NO_GROUP;
	return true;
}

//! Group 0 of a file (g_): its extent 0, the file header (page 0) and the first GAM (page 2).
bool RankedPassBuilder::StartFile(MappedFile &f) const {
	const uint8_t *header = GroupPage(g_, 0, PAGE_TYPE_FILE_HEADER);
	const uint8_t *gam = GroupPage(g_, 2, PAGE_TYPE_GAM);
	const uint8_t *dcm = differential_ ? GroupPage(g_, 6, PAGE_TYPE_DCM) : nullptr;
	if (!g_.has_extent || g_.extent.extent != 0 || !header || !gam || (differential_ && !dcm) ||
		(!result_.files_.empty() && g_.extent.file <= last_file_)) {
		return false;
	}
	f.file = g_.extent.file;
	FileHeaderRecord record;
	try {
		record = ReadFileHeaderRecord(header, PAGE_SIZE);
	} catch (FormatError &) {
		return false;  // the rule does not hold: the pass is searched or mapped by its headers
	}
	if (record.file_id != f.file) {
		return false;
	}
	f.size = record.size;
	// Every PFS page's extent is copied by a full, so a file has at least size / 8088 extents: one
	// whose Size the rest of the pass cannot hold is refused before anything is allocated for it (a
	// differential copies those its DCM marks only).
	if (f.size == 0 || (!differential_ && f.size / PFS_INTERVAL + 1 > result_.groups_ - file_group_)) {
		return false;
	}
	f.gam.assign(gam, gam + PAGE_SIZE);
	if (dcm) {
		f.dcm.assign(dcm, dcm + PAGE_SIZE);
	}
	return true;
}

//! The file's extents, interval by interval, into `bitmap`.
bool RankedPassBuilder::MapIntervals(MappedFile &f, ExtentBitmap &bitmap) {
	for (uint32_t interval = 0;; interval++) {
		ByteReader bm(f.gam.data(), PAGE_SIZE, "a GAM page", 0);
		const uint8_t *dcm_bits = nullptr;
		if (differential_) {
			ByteReader dm(f.dcm.data(), PAGE_SIZE, "a DCM page", 0);
			dcm_bits = dm.Bytes(GAM_BITMAP_AT, GAM_BITMAP_BYTES);
		}
		const size_t allocated =
			AddInterval(f.file, f.size, interval, bm.Bytes(GAM_BITMAP_AT, GAM_BITMAP_BYTES), dcm_bits, bitmap);
		if (bitmap.Count() > result_.groups_ - file_group_) {
			return false;
		}
		const Step step = NextInterval(f, bitmap.Count(), allocated, interval);
		if (step != Step::NextInterval) {
			return step == Step::EndOfFile;
		}
	}
}

//! Spec 097 task 10, item 4: the extents in [from, to) of a file of `size` pages that hold an allocation page, which a
//! full copies whatever its GAM says (E12): an interval's first (its GAM, SGAM, DCM, BCM) and every PFS page's.
static uint64_t AllocationExtents(uint64_t from, uint64_t to, uint64_t size) {
	to = std::min<uint64_t>(to, (size + PAGES_PER_EXTENT - 1) / PAGES_PER_EXTENT);
	if (to <= from) {
		return 0;
	}
	// Multiples of m in [from, to), 0 included.
	auto multiples = [&](uint64_t m, uint64_t lowest) {
		const uint64_t a = std::max(from, lowest);
		return a >= to ? 0 : (to - 1) / m - (a == 0 ? 0 : (a - 1) / m) + (a == 0 ? 1 : 0);
	};
	const uint64_t pfs_extents = PFS_INTERVAL / PAGES_PER_EXTENT;  // a PFS page every 8088 pages: extent 1011 k
	const uint64_t both = GAM_INTERVAL_EXTENTS * pfs_extents;	   // coprime: the extents both count
	return multiples(GAM_INTERVAL_EXTENTS, 0) + multiples(pfs_extents, 1) - multiples(both, 1);
}

//! The groups the next wave reads for the GAM group of extent `wanted` of a file of `size` pages (its group 0 at
//! file_group_), from what the waves before it read: `points`, the file's groups read, as (extent, group) by extent,
//! and `end`, the lowest group read past the file (a later file's, a pad; `end_read`), else the pass's end. A group an
//! extent, and the extents that hold allocation pages always copied: between the nearest groups read below and above
//! it, the target lies in a range their extents bound. Its top is where a stretch packed from the group below puts it
//! (a dense file, or what lies after a hole), its bottom where a stretch packed up to the group above puts it (what
//! lies before a hole) or, with no group above, an empty one past it (a file grown ahead of its rows); between them,
//! where the share of the extents copied between the two groups puts it (free extents at random). A window's first
//! wave (`first_wave`) reads the top only; a later one the bottom too, where a group above or the file's end has been
//! read, and the point between, where a group above has. False when the target is read already, or the range is
//! empty (a pass out of order: the chain says it).
bool RankedPassBuilder::GamProbes(const std::vector<std::pair<uint64_t, uint64_t>> &points, uint64_t end, bool end_read,
								  uint32_t size, uint64_t wanted, bool first_wave,
								  std::vector<uint64_t> &probes) const {
	auto above = std::upper_bound(points.begin(), points.end(), std::make_pair(wanted, UINT64_MAX));
	uint64_t below_extent = 0;
	uint64_t below_group = file_group_;
	if (above != points.begin()) {
		below_extent = std::prev(above)->first;
		below_group = std::prev(above)->second;
		if (below_extent == wanted) {
			return false;
		}
	}
	uint64_t lo = below_group + 1 + AllocationExtents(below_extent + 1, wanted, size);
	uint64_t hi = below_group + (wanted - below_extent);
	const bool above_read = above != points.end();
	if (above_read) {
		const uint64_t gap = above->first - wanted;
		lo = std::max<uint64_t>(lo, above->second > gap ? above->second - gap : 0);
		const uint64_t between = AllocationExtents(wanted + 1, above->first, size);
		hi = std::min<uint64_t>(hi, above->second >= 1 + between ? above->second - 1 - between : 0);
	}
	const uint64_t past = AllocationExtents(wanted + 1, UINT64_MAX, size);
	hi = std::min<uint64_t>(hi, end >= 1 + past ? end - 1 - past : 0);
	hi = std::min<uint64_t>(hi, result_.groups_ - 1);
	if (lo > hi) {
		return false;
	}
	probes.push_back(hi);
	if (first_wave) {
		return true;  // a window's first wave: where a packed file holds it, one read a GAM (WARM_READS_PER_GAM)
	}
	if (lo != hi && (above_read || end_read)) {
		probes.push_back(lo);
	}
	if (above_read) {
		// Between the two, where the share of the extents copied between them puts it: free extents at random.
		const uint64_t at =
			below_group + (wanted - below_extent) * (above->second - below_group) / (above->first - below_extent);
		const uint64_t middle = std::max(lo, std::min(hi, at));
		if (middle != lo && middle != hi) {
			probes.push_back(middle);
		}
	}
	return true;
}

//! Spec 097 task 10, item 4: a full's file of LOCATED_INTERVALS or more within its recorded Size has its later
//! intervals' GAM groups read side by side ahead of the chain, where the chain found each where the extents of the
//! intervals before it put it -- a GET each, one after another: about a minute for a file of a terabyte at 100 ms.
//! A warm-up (WarmUnits' way): what it reads is kept by the file layer's cache, where the chain, unchanged, reads it
//! again; nothing is held here but where the groups read lie. In windows of at most `warm_window_` GAMs, what a share
//! of the memory limit holds of their reads (BuildRankedPassMap): the first before the chain, each next one when the
//! chain reaches it (NextInterval), from where the chain's rank puts its first GAM. Not for a differential (its DCM,
//! its intervals left out), nor where reads side by side do not pay (WarmUpsPay: a serial scope, DuckDB's threads 1,
//! reads nothing keeps), nor where a window would hold too few GAMs to save the chain a round.
void RankedPassBuilder::StartGamWarmUp(const MappedFile &f) {
	warm_ = GamWarmUp();
	const uint64_t intervals = (static_cast<uint64_t>(f.size) + GAM_INTERVAL_PAGES - 1) / GAM_INTERVAL_PAGES;
	if (differential_ || intervals < LOCATED_INTERVALS ||
		intervals > (static_cast<uint64_t>(1) << 32) / GAM_INTERVAL_PAGES ||
		warm_window_ < std::min<uint64_t>(intervals - 1, FEW_INTERVALS) || !WarmUpsPay()) {
		return;
	}
	warm_.intervals = intervals;
	warm_.until = 1;
	warm_.end = result_.groups_;
	WarmGams(f);
}

//! The next window's GAMs, in waves (RunSideBySide, a job a group): each wave reads, for every GAM of the window not
//! read yet, the groups GamProbes places by every group read before it, whichever GAM's they were -- a probe that
//! misses its own still narrows the others' (the owner's point, 2026-12-07). The first wave reads where a packed file
//! holds each GAM; the next ones the ends of each range, which a stretch packed on either side of a hole (a table
//! dropped, an index rebuilt) puts it at, and the point between where the stretch's share of copied extents does. At
//! most LOCATE_WAVES waves (one fewer for a window of up to FEW_INTERVALS GAMs). It raises nothing: the chain reads
//! every group again and meets what matters; an error that is no format error is handed to the DuckDB layer
//! (ReportWarmUpErrors) and ends the warm-up of the file. `chain_group`: the group the chain reads next, the window's
//! first GAM where its rank puts it, read by the first wave beside the others.
void RankedPassBuilder::WarmGams(const MappedFile &f, uint64_t chain_group) {
	const uint64_t from = warm_.until;
	const uint64_t to = from + std::min<uint64_t>(warm_window_, warm_.intervals - from);
	warm_.until = to;
	const uint32_t waves = to - from > FEW_INTERVALS ? LOCATE_WAVES : LOCATE_WAVES - 1;
	std::vector<uint64_t> wanted;
	for (uint64_t i = from; i < to; i++) {
		wanted.push_back(i * GAM_INTERVAL_EXTENTS);
	}
	for (uint32_t wave = 0; wave < waves && !wanted.empty(); wave++) {
		std::vector<uint64_t> probes;
		if (wave == 0 && chain_group != NO_GROUP) {
			probes.push_back(chain_group);
		}
		std::vector<uint64_t> left;
		for (uint64_t extent : wanted) {
			if (GamProbes(warm_.points, warm_.end, warm_.end_read, f.size, extent, wave == 0, probes)) {
				left.push_back(extent);
			}
		}
		wanted.swap(left);
		std::sort(probes.begin(), probes.end());
		probes.erase(std::unique(probes.begin(), probes.end()), probes.end());
		// What each probe read: 1 a group of the file (its extent in `extents`), 2 one past it, 3 neither, 0 not read.
		std::vector<uint8_t> kinds(probes.size(), 0);
		std::vector<uint64_t> extents(probes.size(), 0);
		std::vector<std::exception_ptr> errors(probes.size());
		std::atomic<bool> stop{false};
		std::vector<std::function<void()>> jobs;
		for (size_t p = 0; p < probes.size(); p++) {
			jobs.push_back([&, p]() {
				if (stop.load(std::memory_order_relaxed)) {
					return;
				}
				DirectReads direct;	 // for the file layer's cache, not a window of this thread's
				try {
					ReadGroup g;
					if (!ReadPassGroup(stream_, result_.units_offset, result_.groups_, probes[p], g)) {
						return;
					}
					kinds[p] = 3;
					if (g.has_extent && g.extent.file == f.file) {
						kinds[p] = 1;
						extents[p] = g.extent.extent;
					} else if (g.is_pad || (g.has_extent && g.extent.file > f.file)) {
						kinds[p] = 2;
					}
				} catch (FormatError &) {
					// The chain reads it and says it.
				} catch (...) {
					errors[p] = std::current_exception();
					stop = true;
				}
			});
		}
		RunSideBySide(jobs);
		std::vector<std::exception_ptr> raised;
		for (size_t p = 0; p < probes.size(); p++) {
			if (errors[p]) {
				raised.push_back(errors[p]);
			}
			if (kinds[p] != 0) {
				reads_++;
			}
			if (kinds[p] == 1) {
				warm_.points.emplace_back(extents[p], probes[p]);
			} else if (kinds[p] == 2 && probes[p] < warm_.end) {
				warm_.end = probes[p];
				warm_.end_read = true;
			}
		}
		std::sort(warm_.points.begin(), warm_.points.end());
		warm_.points.erase(std::unique(warm_.points.begin(), warm_.points.end()), warm_.points.end());
		if (!raised.empty()) {
			ReportWarmUpErrors(raised);
			warm_.intervals = 0;
			return;
		}
	}
}

//! After interval `interval` (`allocated` extents its GAM marks, `extents` added for the file so
//! far): reads the group the next interval's GAM would be and, when it is, takes its GAM (and DCM)
//! into `f`. `interval` moves on past the intervals a differential left out.
RankedPassBuilder::Step RankedPassBuilder::NextInterval(MappedFile &f, uint64_t extents, size_t allocated,
														uint32_t &interval) {
	const uint64_t next_base = static_cast<uint64_t>(interval + 1) * GAM_INTERVAL_PAGES;
	// Past the recorded Size, an interval whose GAM allocates nothing ends the file: data that
	// outgrew the Size fills an interval before the next (and a crafted pass cannot grow the
	// bitmap an interval a group).
	const bool past_size = static_cast<uint64_t>(interval) * GAM_INTERVAL_PAGES >= f.size;
	if (next_base >= (static_cast<uint64_t>(1) << 32) || (past_size && allocated == 0)) {
		return Step::EndOfFile;
	}
	// The next GAM's extent comes after every extent added so far: its rank is their count.
	const uint32_t next_extent = static_cast<uint32_t>(next_base / PAGES_PER_EXTENT);
	const uint64_t next_group = file_group_ + extents;
	const bool recorded = next_base < f.size;
	if (warm_.intervals != 0 && interval + 1 == warm_.until && warm_.until < warm_.intervals) {
		// The chain at the end of the intervals warmed: the next window, from where its next GAM's rank puts it.
		const std::pair<uint64_t, uint64_t> at(next_extent, next_group);
		warm_.points.insert(std::upper_bound(warm_.points.begin(), warm_.points.end(), at), at);
		WarmGams(f, next_group);
	}
	if (!Read(next_group, ahead_)) {
		return recorded ? Step::Refuse : Step::EndOfFile;  // the pass ends: no interval past the recorded Size
	}
	// A later interval's GAM is its first page, unit 0 of its first extent (E17); its DCM unit 6.
	const uint8_t *next_gam = GroupPage(ahead_, 0, PAGE_TYPE_GAM);
	const uint8_t *next_dcm = differential_ ? GroupPage(ahead_, 6, PAGE_TYPE_DCM) : nullptr;
	if (!IsNextInterval(f.file, next_extent, next_gam, next_dcm, interval)) {
		const bool next_file_or_end =
			ahead_.is_pad || (ahead_.has_extent && ahead_.extent.file > f.file && ahead_.extent.extent == 0);
		if (recorded && !(differential_ && next_file_or_end)) {
			return Step::Refuse;
		}
		// Past the recorded Size the data reaches the next interval only if its GAM comes
		// next (the Size a lower bound); otherwise the file ends here, and `ahead_` is the
		// next file's group 0 or a pad, kept for the loop.
		peeked_ = next_group;
		return Step::EndOfFile;
	}
	f.gam.assign(next_gam, next_gam + PAGE_SIZE);
	if (differential_) {
		f.dcm.assign(next_dcm, next_dcm + PAGE_SIZE);
	}
	return Step::NextInterval;
}

//! Whether ahead_ is the first group of the file's next interval: the one at `next_extent`, or for a
//! differential a later one (`interval` is then set to the one before it).
bool RankedPassBuilder::IsNextInterval(uint16_t file, uint32_t next_extent, const uint8_t *gam, const uint8_t *dcm,
									   uint32_t &interval) const {
	if (!ahead_.has_extent || ahead_.extent.file != file || !gam || (differential_ && !dcm)) {
		return false;
	}
	if (ahead_.extent.extent == next_extent) {
		return true;
	}
	if (differential_ && ahead_.extent.extent > next_extent && ahead_.extent.extent % GAM_INTERVAL_EXTENTS == 0) {
		// A differential leaves out an interval that changed in nothing (its GAM and DCM pages too):
		// the next group is a later interval's first. Anything else it carries there would come
		// before it, so the ranks hold.
		interval = ahead_.extent.extent / GAM_INTERVAL_EXTENTS - 1;
		return true;
	}
	return false;
}

//! A differential's last extent where its rank puts it: a surplus at the file's tail would land on the
//! pass's trailing pads, which the next file's group 0 does not check (review of the DCM map).
bool RankedPassBuilder::CheckLastExtent(uint16_t file, const ExtentBitmap &bitmap, uint64_t count) {
	if (!differential_ || count == 0) {
		return true;
	}
	uint32_t last = 0;
	if (!bitmap.Select(count - 1, last) || !Read(file_group_ + count - 1, g_)) {
		return false;
	}
	return !g_.is_pad && g_.has_extent && g_.extent.file == file && g_.extent.extent == last;
}

//! Check groups spread over the file: each names the extent its rank gives. The checks are read side by side
//! (RunSideBySide, spec 097 task 5: over a remote file each one a fetch, 16 of them in a row the most of a plain
//! backup's open -- 3.3 s of 4.4 at 100 ms each way) and decided in order, as one after another would: the first
//! that throws or fails decides.
bool RankedPassBuilder::CheckRanks(uint16_t file, const ExtentBitmap &bitmap, uint64_t count) const {
	std::vector<uint64_t> ranks;
	for (uint32_t c = 1; c <= RANK_CHECKS_PER_FILE && c < count; c++) {
		uint64_t rank = (count - 1) * c / RANK_CHECKS_PER_FILE;
		// The last checkpoints start early enough to have all their steps: a file's last
		// extent being one of zero units must not refuse the rule.
		if (count > RANK_CHECK_STEPS) {
			rank = std::min<uint64_t>(rank, count - RANK_CHECK_STEPS);
		}
		ranks.push_back(rank);
	}
	std::vector<char> verified(ranks.size(), 0);
	std::vector<uint64_t> reads(ranks.size(), 0);
	std::vector<std::exception_ptr> errors(ranks.size());
	std::vector<std::function<void()>> jobs;
	for (size_t i = 0; i < ranks.size(); i++) {
		jobs.push_back([&, i]() {
			try {
				verified[i] = VerifyRank(file, bitmap, count, ranks[i], reads[i]) ? 1 : 0;
			} catch (...) {
				errors[i] = std::current_exception();
			}
		});
	}
	RunSideBySide(jobs);
	for (size_t i = 0; i < ranks.size(); i++) {
		reads_ += reads[i];	 // every check was read, the ones after the deciding one too
	}
	for (size_t i = 0; i < ranks.size(); i++) {
		if (errors[i]) {
			std::rethrow_exception(errors[i]);
		}
		if (!verified[i]) {
			return false;
		}
	}
	return true;
}

//! One check, from `rank` on: the first group of its steps that holds an extent names the one its
//! rank gives. A check that read only zero-unit groups proved nothing: the rule is not trusted
//! (the pass is searched or mapped by its headers instead). `reads` counts its groups read.
bool RankedPassBuilder::VerifyRank(uint16_t file, const ExtentBitmap &bitmap, uint64_t count, uint64_t rank,
								   uint64_t &reads) const {
	ReadGroup g;
	bool verified = false;
	for (uint32_t step = 0; step < RANK_CHECK_STEPS && rank < count && !verified; step++, rank++) {
		uint32_t expected = 0;
		if (!bitmap.Select(rank, expected) ||
			!ReadPassGroup(stream_, result_.units_offset, result_.groups_, file_group_ + rank, g)) {
			return false;
		}
		reads++;
		if (g.is_pad || (g.has_extent && (g.extent.file != file || g.extent.extent != expected))) {
			return false;
		}
		verified = g.has_extent;
	}
	return verified;
}

bool RankedPassBuilder::Run() {
	while (file_group_ < result_.groups_) {
		if (!NextFileGroup()) {
			return false;
		}
		if (g_.is_pad) {
			break;	// the pass's trailing pads: every file is mapped
		}
		MappedFile f;
		ExtentBitmap bitmap;
		if (!StartFile(f)) {
			return false;
		}
		StartGamWarmUp(f);	// a file of many intervals: its GAMs read side by side, ahead of the chain (task 10)
		if (!MapIntervals(f, bitmap)) {
			return false;
		}
		bitmap.Seal();
		const uint64_t count = bitmap.Count();
		if (!CheckLastExtent(f.file, bitmap, count) || !CheckRanks(f.file, bitmap, count)) {
			return false;
		}
		result_.files_.push_back(f.file);
		result_.file_first_group_.push_back(file_group_);
		result_.bitmaps_.push_back(std::move(bitmap));
		result_.extents_ += count;
		last_file_ = f.file;
		file_group_ += count;
	}
	return !result_.files_.empty();
}

bool BuildRankedPassMap(const RandomAccess &stream, uint64_t offset, uint64_t length, PassMap &map,
						uint64_t *groups_read, bool differential, uint64_t warm_bytes, uint64_t block_bytes) {
	if (length < 2 || offset > stream.Size() || length > stream.Size() - offset || (length - 2) % GROUP_BYTES != 0) {
		return false;
	}
	PassMap result;
	result.number = 0;
	result.units_offset = offset + 2;
	result.groups_ = (length - 2) / GROUP_BYTES;
	uint64_t reads = 0;
	bool ok = false;
	try {
		const uint64_t gam_bytes = WARM_READS_PER_GAM * std::max<uint64_t>(block_bytes, GROUP_BYTES);
		ok = RankedPassBuilder::Build(stream, result, reads, differential,
									  warm_bytes == 0 ? UINT64_MAX : warm_bytes / gam_bytes);
	} catch (FormatError &) {
		// Something read did not parse: the rule does not hold here; the header scan decides.
		ok = false;
	}
	if (groups_read) {
		*groups_read = reads;
	}
	if (!ok) {
		return false;
	}
	result.ranked_ = true;
	map = std::move(result);
	return true;
}

namespace {

// The reads CheckDifferentialRanks may make, counted in windows of this size (a remote file's read is
// a block of about this size, a local one's a page cache's read-ahead): two, or at most half the pass's.
static constexpr uint64_t CHECK_WINDOW_BYTES = 2ull << 20;

//! Whether the group at `rank` of a ranked file names the extent of that rank. A group of zero units
//! only names nothing: the next ranks are read, at most RANK_CHECK_STEPS of them (as the sampled checks).
bool CheckRankAt(const RandomAccess &stream, uint64_t units_offset, uint64_t groups, const ExtentBitmap &bitmap,
				 uint64_t file_group, uint16_t file, uint64_t rank, uint64_t &reads) {
	ReadGroup g;
	for (uint32_t step = 0; step < RANK_CHECK_STEPS && rank < bitmap.Count(); step++, rank++) {
		uint32_t expected = 0;
		if (!bitmap.Select(rank, expected) || !ReadPassGroup(stream, units_offset, groups, file_group + rank, g)) {
			return false;
		}
		reads++;
		if (g.is_pad || (g.has_extent && (g.extent.file != file || g.extent.extent != expected))) {
			return false;
		}
		if (g.has_extent) {
			return true;
		}
	}
	return false;
}

//! Unit `unit` of group `group` of a pass whose units start at `units_offset`, when it is a page of
//! type `type`.
bool ReadAllocationUnit(const RandomAccess &stream, uint64_t units_offset, uint64_t groups, uint64_t group,
						uint32_t unit, uint8_t type, std::vector<uint8_t> &out) {
	if (group >= groups) {
		return false;
	}
	out.resize(PAGE_SIZE);
	stream.ReadAt(units_offset + group * GROUP_BYTES + static_cast<uint64_t>(unit) * PAGE_SIZE, out.data(), PAGE_SIZE);
	PutBackTornBits(out.data());
	return out[0] == PAGE_HEADER_VERSION && out[1] == type;
}

}  // namespace

namespace {

//! A pass the backup wrote after pass 1, mapped by its headers, and the stream that holds it.
struct LaterPass {
	const PassMap *map = nullptr;
	const RandomAccess *stream = nullptr;
};

//! Pass 1's copies of the allocation pages of the interval starting at `first_extent` of `file`: 1 with them,
//! 0 when pass 1 carries no such interval (it changed in nothing when pass 1 came to it), -1 when what pass 1
//! carries there is not them.
using FirstCopies =
	std::function<int(uint16_t file, uint32_t first_extent, std::vector<uint8_t> &gam, std::vector<uint8_t> &dcm)>;

//! The extents pass 1 may have caught changing (the load check, DQ-41 revisited): those the later passes copy
//! again that hold no allocation page, those whose GAM or DCM bit moved between pass 1's copy of their
//! interval's pages and the latest, and each one's PFS page's (and file 1's boot page's) extent. False when
//! what was read is not the pages it should be.
bool ChangedWhileBackedUp(const std::vector<LaterPass> &later, const FirstCopies &first_copies,
						  std::vector<ExtentId> &changed, uint64_t &reads, size_t *written_out = nullptr) {
	std::map<std::pair<uint16_t, uint32_t>, LaterPass> intervals;  // the latest copy wins
	for (const auto &pass : later) {
		pass.map->ForEachExtent([&](const ExtentId &e) {
			if (!HoldsAllocationPage(e)) {
				changed.push_back(e);
			} else if (e.extent % GAM_INTERVAL_EXTENTS == 0) {
				intervals[std::make_pair(e.file, e.extent)] = pass;
			}
		});
	}
	std::vector<uint8_t> old_gam, old_dcm, new_gam, new_dcm;
	for (const auto &entry : intervals) {
		const uint16_t file = entry.first.first;
		const uint32_t first_extent = entry.first.second;
		ExtentId e;
		e.file = file;
		e.extent = first_extent;
		uint64_t group = 0;
		const PassMap &latest = *entry.second.map;
		if (!latest.Find(e, group)) {
			return false;
		}
		const uint32_t gam_unit = GamUnitOf(first_extent);
		if (!ReadAllocationUnit(*entry.second.stream, latest.units_offset, latest.GroupCount(), group, gam_unit,
								PAGE_TYPE_GAM, new_gam) ||
			!ReadAllocationUnit(*entry.second.stream, latest.units_offset, latest.GroupCount(), group, 6, PAGE_TYPE_DCM,
								new_dcm)) {
			return false;
		}
		reads += 2;
		const int had = first_copies(file, first_extent, old_gam, old_dcm);
		if (had < 0) {
			return false;
		}
		if (had == 0) {
			// An interval pass 1 left out had changed in nothing when it came to it: no bit marked then.
			old_gam = new_gam;
			old_dcm.assign(PAGE_SIZE, 0);
		} else {
			reads += 2;
		}
		for (size_t b = 0; b < GAM_BITMAP_BYTES; b++) {
			const size_t at = GAM_BITMAP_AT + b;
			const uint8_t moved = static_cast<uint8_t>((old_gam[at] ^ new_gam[at]) | (old_dcm[at] ^ new_dcm[at]));
			for (uint32_t bit = 0; bit < 8; bit++) {
				if ((moved >> bit) & 1) {
					ExtentId x;
					x.file = file;
					x.extent = first_extent + static_cast<uint32_t>(b * 8 + bit);
					changed.push_back(x);
				}
			}
		}
	}
	// Each changed extent's PFS page's extent too, and file 1's boot page's: an allocation there changes them,
	// and their bits need not move between the two copies (pass 1's copy may postdate the change) while a later
	// pass does not copy them as data (review of the load check).
	const size_t written = changed.size();
	if (written_out) {
		*written_out = written;
	}
	for (size_t k = 0; k < written; k++) {
		const uint64_t page = static_cast<uint64_t>(changed[k].extent) * PAGES_PER_EXTENT;
		const uint64_t pfs = page < PFS_INTERVAL ? 1 : page / PFS_INTERVAL * PFS_INTERVAL;
		ExtentId x;
		x.file = changed[k].file;
		x.extent = static_cast<uint32_t>(pfs / PAGES_PER_EXTENT);
		changed.push_back(x);
		if (x.file == BOOT_FILE) {
			x.extent = BOOT_PAGE / PAGES_PER_EXTENT;
			changed.push_back(x);
		}
	}
	return true;
}

}  // namespace

bool CheckDifferentialRanks(const RandomAccess &stream, const PassMap &first, const std::vector<const PassMap *> &later,
							uint64_t *groups_read) {
	uint64_t reads = 0;
	bool ok = false;
	try {
		ok = [&]() -> bool {
			if (!first.ranked_) {
				return false;
			}
			auto file_index = [&](uint16_t file, size_t &i) -> bool {
				for (i = 0; i < first.files_.size(); i++) {
					if (first.files_[i] == file) {
						return true;
					}
				}
				return false;
			};
			std::vector<LaterPass> passes;
			for (const PassMap *pass : later) {
				LaterPass p;
				p.map = pass;
				p.stream = &stream;
				passes.push_back(p);
			}
			std::vector<ExtentId> changed;
			size_t written = 0;
			const bool read = ChangedWhileBackedUp(
				passes,
				[&](uint16_t file, uint32_t first_extent, std::vector<uint8_t> &gam, std::vector<uint8_t> &dcm) -> int {
					size_t i = 0;
					if (!file_index(file, i)) {
						return -1;	// pass 1 carries every file's extent 0: a shape the rule does not know
					}
					const ExtentBitmap &bitmap = first.bitmaps_[i];
					if (!bitmap.Contains(first_extent)) {
						return 0;
					}
					const uint64_t at = first.file_first_group_[i] + bitmap.Rank(first_extent);
					const uint32_t gam_unit = GamUnitOf(first_extent);
					return ReadAllocationUnit(stream, first.units_offset, first.groups_, at, gam_unit, PAGE_TYPE_GAM,
											  gam) &&
								   ReadAllocationUnit(stream, first.units_offset, first.groups_, at, 6, PAGE_TYPE_DCM,
													  dcm)
							   ? 1
							   : -1;
				},
				changed, reads, &written);
			// More changed than the pass has groups: reading it through is cheaper.
			if (!read || written > first.groups_) {
				return false;
			}
			// Each changed extent's rank when the map holds it, and the rank of the next extent it holds.
			std::vector<std::pair<size_t, uint64_t>> checks;
			for (const auto &e : changed) {
				size_t i = 0;
				if (!file_index(e.file, i)) {
					continue;  // a file pass 1 does not carry: nothing of it is ranked
				}
				const ExtentBitmap &bitmap = first.bitmaps_[i];
				uint64_t below = bitmap.Rank(e.extent);
				if (bitmap.Contains(e.extent)) {
					checks.emplace_back(i, below);
					below++;
				}
				if (below < bitmap.Count()) {
					checks.emplace_back(i, below);
				}
			}
			std::sort(checks.begin(), checks.end());
			checks.erase(std::unique(checks.begin(), checks.end()), checks.end());
			// The windows the checks read (a check that meets zero-unit groups steps on: counted as its first).
			std::set<uint64_t> windows;
			for (const auto &c : checks) {
				windows.insert((first.file_first_group_[c.first] + c.second) * GROUP_BYTES / CHECK_WINDOW_BYTES);
			}
			const uint64_t pass_windows = first.groups_ * GROUP_BYTES / CHECK_WINDOW_BYTES + 1;
			if (windows.size() > 2 && windows.size() * 2 > pass_windows) {
				return false;  // as much as reading the pass through: its headers decide
			}
			for (const auto &c : checks) {
				if (!CheckRankAt(stream, first.units_offset, first.groups_, first.bitmaps_[c.first],
								 first.file_first_group_[c.first], first.files_[c.first], c.second, reads)) {
					return false;
				}
			}
			return true;
		}();
	} catch (FormatError &) {
		ok = false;	 // something read did not parse: the header scan decides
	}
	if (groups_read) {
		*groups_read = reads;
	}
	return ok;
}

bool DcmSet::Contains(const ExtentId &extent) const {
	for (size_t i = 0; i < files_.size(); i++) {
		if (files_[i] == extent.file) {
			return bitmaps_[i].Contains(extent.extent);
		}
	}
	return false;
}

uint64_t DcmSet::Count() const {
	uint64_t count = 0;
	for (const auto &b : bitmaps_) {
		count += b.Count();
	}
	return count;
}

bool DcmSet::Follows(const ExtentId &a, const ExtentId &b) const {
	uint64_t below_a = 0, below_b = 0;
	for (size_t i = 0; i < files_.size(); i++) {
		below_a += files_[i] < a.file ? bitmaps_[i].Count() : files_[i] == a.file ? bitmaps_[i].Rank(a.extent) : 0;
		below_b += files_[i] < b.file ? bitmaps_[i].Count() : files_[i] == b.file ? bitmaps_[i].Rank(b.extent) : 0;
	}
	return below_b == below_a + 1;
}

bool DcmSet::Toggle(const std::map<uint16_t, std::set<uint32_t>> &extents) {
	for (const auto &file : extents) {
		const auto at = std::find(files_.begin(), files_.end(), file.first);
		if (at == files_.end()) {
			return false;
		}
		ExtentBitmap &old = bitmaps_[static_cast<size_t>(at - files_.begin())];
		ExtentBitmap changed;
		old.ForEach([&](uint32_t extent) {
			if (!file.second.count(extent)) {
				changed.Add(extent);
			}
		});
		for (uint32_t extent : file.second) {
			if (!old.Contains(extent)) {
				changed.Add(extent);
			}
		}
		changed.Seal();
		old = std::move(changed);
	}
	return true;
}

size_t DcmSet::MemoryBytes() const {
	size_t bytes = files_.capacity() * sizeof(uint16_t);
	for (const auto &b : bitmaps_) {
		bytes += b.MemoryBytes();
	}
	return bytes;
}

//! A differential's pass 1 that is searched (DQ-41 revisited): a striped one's, and a compressed one's whose blocks a
//! resync finds (spec 097: ranked, its groups were read through the container's stream, the chain walked to each, so
//! the open read the file through). Its families' passes are searched (each ascending, E13), the extents they carry
//! together the DCM's rule over its pages, wherever the searches find them. Checked:
//! the families' groups up to their trailing pads are as many as the set holds; groups sampled in each are
//! extents of the set. Where the database changed while the backup ran, the searches say what the set holds
//! (CorrectWhereChanged). False when anything disagrees: the passes are then
//! mapped by their headers.
class SearchedDcmBuilder {
public:
	static bool Build(PageIndex &index, const PageIndexOptions &options) {
		SearchedDcmBuilder builder(index, options);
		return builder.Run();
	}

private:
	//! What follows an interval of a file: the next one pass 1 carries, the file's end, or passes the
	//! rule does not hold for.
	enum class Step { NextInterval, EndOfFile, Refuse };

	SearchedDcmBuilder(PageIndex &index, const PageIndexOptions &options)
		: index_(index), options_(options), set_(std::make_shared<DcmSet>()) {}

	bool Run();
	bool FindFirstPasses();
	const RandomAccess &StreamOf(size_t pass) const {
		return *index_.families_[index_.passes_[pass].family].stream;
	}
	bool Find(const ExtentId &e, size_t &which, uint64_t &group) const;
	//! The group at `position` (its index, or its block's offset) of pass `pass` into `out`.
	bool ReadGroupAt(size_t pass, uint64_t position, ReadGroup &out) const;
	bool ReadGroupOf(size_t pass, uint64_t position) {
		return ReadGroupAt(pass, position, g_);
	}
	const ContainerPassMedium &BlocksOf(size_t pass) const {
		return static_cast<const ContainerPassMedium &>(index_.passes_[pass].search->Medium());
	}
	bool CountCarriedBlocks(size_t pass, uint64_t &carried);
	bool SampledBlocksInSet(size_t pass) const;
	bool MapFile(uint16_t id);
	Step NextInterval(uint16_t id, uint32_t size, uint32_t &interval, std::vector<uint8_t> &gam,
					  std::vector<uint8_t> &dcm);
	bool CountCarried(size_t pass, uint64_t &carried);
	bool SamplesInSet(size_t pass, uint64_t carried);
	bool CorrectWhereChanged();
	bool SetAsFound(const std::vector<ExtentId> &extents);
	int ReadAllocationPages(uint16_t file, uint32_t first_extent, std::vector<uint8_t> &gam,
							std::vector<uint8_t> &dcm_page) const;

	PageIndex &index_;
	const PageIndexOptions &options_;
	std::shared_ptr<DcmSet> set_;
	std::vector<size_t> firsts_;   // the families' pass 1, by index into the index's passes
	std::vector<ExtentId> freed_;  // extents pass 1's DCM marks and its GAM says are free, up to total_groups_ + 1
	uint64_t total_groups_ = 0;
	ReadGroup g_;
};

// Groups sampled in each family of a searched differential's pass 1.
static constexpr uint32_t STRIPED_SAMPLES = 64;
// Blocks sampled where a resync finds them: a probe is a cache block of a remote file, so one every so many bytes.
static constexpr uint64_t BLOCK_SAMPLE_BYTES = 32ull << 20;
static constexpr uint64_t BLOCK_SAMPLES_MIN = 4;
static constexpr uint64_t BLOCK_SAMPLES_MAX = 16;

//! Runs `job(i)` for each i below `count`, up to BLOCK_SAMPLES_MAX side by side; the first error any raised is raised
//! here.
static void EachSideBySide(size_t count, const std::function<void(size_t)> &job) {
	const size_t lanes = std::min<size_t>(count, BLOCK_SAMPLES_MAX);
	std::vector<std::exception_ptr> errors(lanes);
	std::atomic<bool> failed{false};
	std::vector<std::function<void()>> jobs;
	for (size_t i = 0; i < lanes; i++) {
		jobs.push_back([&, i]() {
			DirectReads direct;	 // for the file layer's cache, not a window of this thread's
			try {
				for (size_t k = i; k < count && !failed.load(); k += lanes) {
					job(k);
				}
			} catch (...) {
				errors[i] = std::current_exception();
				failed.store(true);
			}
		});
	}
	RunSideBySide(jobs);
	for (const auto &error : errors) {
		if (error) {
			std::rethrow_exception(error);
		}
	}
}

//! The families' searched pass 1 into firsts_.
bool SearchedDcmBuilder::FindFirstPasses() {
	for (size_t i = 0; i < index_.passes_.size(); i++) {
		const auto &pass = index_.passes_[i];
		if (pass.number == 0 && pass.search) {
			firsts_.push_back(i);
		}
	}
	return !firsts_.empty();
}

//! The family whose pass 1 carries `e`, and its group.
bool SearchedDcmBuilder::Find(const ExtentId &e, size_t &which, uint64_t &group) const {
	for (size_t i : firsts_) {
		if (index_.passes_[i].search->Find(e, group)) {
			which = i;
			return true;
		}
	}
	return false;
}

bool SearchedDcmBuilder::ReadGroupAt(size_t pass, uint64_t position, ReadGroup &out) const {
	const auto &p = index_.passes_[pass];
	if (!p.by_block) {
		return ReadPassGroup(StreamOf(pass), p.units_offset, p.groups, position, out);
	}
	BlocksOf(pass).DecodeGroup(position, out.bytes);
	return out.bytes.size() == GROUP_BYTES && ParseGroup(position, out);
}

//! Data file `id`'s extents into the set: its intervals' GAM and DCM pages, wherever the searches find them.
bool SearchedDcmBuilder::MapFile(uint16_t id) {
	ExtentId first;
	first.file = id;
	size_t which = 0;
	uint64_t group = 0;
	if (!Find(first, which, group) || !ReadGroupOf(which, group)) {
		return false;  // every data file's extent 0 is in pass 1: its header, GAM and DCM
	}
	const uint8_t *header = GroupPage(g_, 0, PAGE_TYPE_FILE_HEADER);
	const uint8_t *gam = GroupPage(g_, 2, PAGE_TYPE_GAM);
	const uint8_t *dcm = GroupPage(g_, 6, PAGE_TYPE_DCM);
	if (!header || !gam || !dcm) {
		return false;
	}
	const FileHeaderRecord record = ReadFileHeaderRecord(header, PAGE_SIZE);
	if (record.file_id != id || record.size == 0) {
		return false;
	}
	const uint32_t size = record.size;
	std::vector<uint8_t> gam_copy(gam, gam + PAGE_SIZE), dcm_copy(dcm, dcm + PAGE_SIZE);
	ExtentBitmap bitmap;
	for (uint32_t interval = 0;; interval++) {
		ByteReader bm(gam_copy.data(), PAGE_SIZE, "a GAM page", 0);
		ByteReader dm(dcm_copy.data(), PAGE_SIZE, "a DCM page", 0);
		const size_t allocated = AddInterval(id, size, interval, bm.Bytes(GAM_BITMAP_AT, GAM_BITMAP_BYTES),
											 dm.Bytes(GAM_BITMAP_AT, GAM_BITMAP_BYTES), bitmap);
		if (bitmap.Count() > total_groups_) {
			return false;
		}
		const bool past_size = static_cast<uint64_t>(interval) * GAM_INTERVAL_PAGES >= size;
		if (past_size && allocated == 0) {
			break;
		}
		const uint8_t *gam_bits = gam_copy.data() + GAM_BITMAP_AT;
		const uint8_t *dcm_bits = dcm_copy.data() + GAM_BITMAP_AT;
		for (uint32_t i = 0; i < GAM_INTERVAL_EXTENTS && freed_.size() <= total_groups_; i++) {
			if (((dcm_bits[i / 8] >> (i % 8)) & 1) && GamMarksFree(gam_bits, i)) {
				ExtentId e;
				e.file = id;
				e.extent = interval * GAM_INTERVAL_EXTENTS + i;
				freed_.push_back(e);
			}
		}
		const Step step = NextInterval(id, size, interval, gam_copy, dcm_copy);
		if (step == Step::Refuse) {
			return false;
		}
		if (step == Step::EndOfFile) {
			break;
		}
	}
	bitmap.Seal();
	set_->files_.push_back(id);
	set_->bitmaps_.push_back(std::move(bitmap));
	return true;
}

//! The next interval pass 1 carries after `interval`: one that changed in nothing is left out, its GAM
//! and DCM too. Found, its GAM and DCM pages are taken and `interval` set to the one before it.
SearchedDcmBuilder::Step SearchedDcmBuilder::NextInterval(uint16_t id, uint32_t size, uint32_t &interval,
														  std::vector<uint8_t> &gam, std::vector<uint8_t> &dcm) {
	bool past_tried = false;  // past the recorded Size only the next interval may carry data
	for (uint32_t next = interval + 1;; next++) {
		const uint64_t base = static_cast<uint64_t>(next) * GAM_INTERVAL_PAGES;
		if (base >= (static_cast<uint64_t>(1) << 32) || (base >= size && past_tried)) {
			return Step::EndOfFile;
		}
		past_tried = past_tried || base >= size;
		ExtentId e;
		e.file = id;
		e.extent = static_cast<uint32_t>(base / PAGES_PER_EXTENT);
		size_t which = 0;
		uint64_t group = 0;
		if (!Find(e, which, group)) {
			if (base >= size) {
				return Step::EndOfFile;	 // past the recorded Size: the file ends here
			}
			continue;
		}
		if (!ReadGroupOf(which, group)) {
			return Step::Refuse;
		}
		const uint8_t *next_gam = GroupPage(g_, 0, PAGE_TYPE_GAM);
		const uint8_t *next_dcm = GroupPage(g_, 6, PAGE_TYPE_DCM);
		if (!next_gam || !next_dcm) {
			return Step::Refuse;
		}
		gam.assign(next_gam, next_gam + PAGE_SIZE);
		dcm.assign(next_dcm, next_dcm + PAGE_SIZE);
		interval = next - 1;
		return Step::NextInterval;
	}
}

//! A family's groups before its trailing pads (pads only trail, E13) into `carried`.
bool SearchedDcmBuilder::CountCarried(size_t i, uint64_t &carried) {
	const auto &pass = index_.passes_[i];
	if (pass.by_block) {
		return CountCarriedBlocks(i, carried);
	}
	uint64_t lo = 0, hi = pass.groups;
	while (lo < hi) {
		const uint64_t mid = lo + (hi - lo) / 2;
		if (!ReadGroupOf(i, mid)) {
			return false;
		}
		if (g_.is_pad) {
			hi = mid;
		} else {
			lo = mid + 1;
		}
	}
	carried = lo;
	return true;
}

//! CountCarried where a resync finds the blocks, whose places say no index: each block of the pass is one group (E13)
//! and the pass's length says how many there are, so the blocks walked from the last group that names an extent to the
//! pass's end say how many are pads, and with them how many are carried: as exact as counting from the start, for one
//! read of the pass's end.
bool SearchedDcmBuilder::CountCarriedBlocks(size_t i, uint64_t &carried) {
	const auto &pass = index_.passes_[i];
	const auto &blocks = BlocksOf(i);
	const uint64_t begin = blocks.Begin(), end = blocks.End();
	std::vector<uint64_t> after;  // the blocks from the last named group on, then where the pass ends
	for (uint64_t span = blocks.WindowSpan();; span *= 2) {
		const uint64_t from = end - begin > span ? end - span : begin;
		PassSample first;
		uint64_t resumed = 0;
		if (blocks.Probe(from, end, first, resumed)) {
			std::vector<PassSample> walked;
			if (blocks.Walk(first.position, end, walked, first.position, &after) != end || walked.empty()) {
				return false;
			}
			for (const auto &sample : walked) {
				pass.search->Place(sample);
			}
			after.erase(after.begin(), std::find(after.begin(), after.end(), walked.back().position));
			break;
		}
		if (from == begin) {
			return false;  // no group names an extent: not a differential's pass 1
		}
	}
	// after: the last named group's block, those behind it, the pass's end. Pads only trail (E13).
	uint64_t pads = 0;
	for (size_t k = 1; k + 1 < after.size(); k++) {
		if (!ReadGroupOf(i, after[k])) {
			return false;
		}
		if (g_.is_pad) {
			pads++;
		} else if (pads > 0) {
			return false;
		}
	}
	if (pads >= pass.groups) {
		return false;
	}
	carried = pass.groups - pads;
	return true;
}

//! Blocks sampled over the pass, probed side by side: each names an extent of the set, the block behind it the set's
//! next one where the pass is the only family's, and they ascend (kept as the search's samples).
bool SearchedDcmBuilder::SampledBlocksInSet(size_t i) const {
	const auto &blocks = BlocksOf(i);
	const uint64_t begin = blocks.Begin(), span = blocks.End() - begin;
	const uint64_t count = std::min(BLOCK_SAMPLES_MAX, std::max(BLOCK_SAMPLES_MIN, span / BLOCK_SAMPLE_BYTES));
	std::vector<std::vector<PassSample>> found(count);
	EachSideBySide(count, [&](size_t c) {
		PassSample sample;
		uint64_t resumed = 0;
		if (blocks.Probe(begin + span / (count + 1) * (c + 1), blocks.End(), sample, resumed)) {
			found[c].push_back(sample);
			blocks.Walk(sample.next, sample.next + 1, found[c]);
		}
	});
	for (const auto &pair : found) {
		for (const auto &sample : pair) {
			if (!set_->Contains(sample.extent)) {
				return false;
			}
			index_.passes_[i].search->Place(sample);
		}
		if (pair.size() == 2 && firsts_.size() == 1 && !set_->Follows(pair[0].extent, pair[1].extent)) {
			return false;
		}
	}
	return true;
}

//! Groups sampled over the family's first `carried`: each that names an extent names one of the set,
//! ascending. (An extent swapped for another between two samples, the count kept, is what they do not
//! see -- a file at odds with its own DCM, as a swap in place is for the ranked map.)
bool SearchedDcmBuilder::SamplesInSet(size_t i, uint64_t carried) {
	bool have_previous = false;
	ExtentId previous;
	for (uint32_t c = 0; c < STRIPED_SAMPLES && carried > 0; c++) {
		const uint64_t at = (carried - 1) * c / (STRIPED_SAMPLES - 1);
		if (!ReadGroupOf(i, at) || g_.is_pad || (g_.has_extent && !set_->Contains(g_.extent)) ||
			(g_.has_extent && have_previous && !(previous < g_.extent) && !(previous == g_.extent))) {
			return false;
		}
		if (g_.has_extent) {
			previous = g_.extent;
			have_previous = true;
		}
	}
	return true;
}

//! The GAM and DCM pages of the interval starting at `first_extent`, as pass 1 copied them: 1 read, 0 an
//! interval pass 1 leaves out, -1 one it should hold and does not.
int SearchedDcmBuilder::ReadAllocationPages(uint16_t file, uint32_t first_extent, std::vector<uint8_t> &gam,
											std::vector<uint8_t> &dcm_page) const {
	ExtentId e;
	e.file = file;
	e.extent = first_extent;
	size_t at_family = 0;
	uint64_t at_group = 0;
	if (!Find(e, at_family, at_group)) {
		return first_extent == 0 ? -1 : 0;
	}
	const auto &pass = index_.passes_[at_family];
	const uint32_t gam_unit = GamUnitOf(first_extent);
	if (pass.by_block) {
		ReadGroup g;
		if (!ReadGroupAt(at_family, at_group, g)) {
			return -1;
		}
		const uint8_t *gam_page = GroupPage(g, gam_unit, PAGE_TYPE_GAM);
		const uint8_t *dcm = GroupPage(g, 6, PAGE_TYPE_DCM);
		if (!gam_page || !dcm) {
			return -1;
		}
		gam.assign(gam_page, gam_page + PAGE_SIZE);
		dcm_page.assign(dcm, dcm + PAGE_SIZE);
		return 1;
	}
	return ReadAllocationUnit(StreamOf(at_family), pass.units_offset, pass.groups, at_group, gam_unit, PAGE_TYPE_GAM,
							  gam) &&
				   ReadAllocationUnit(StreamOf(at_family), pass.units_offset, pass.groups, at_group, 6, PAGE_TYPE_DCM,
									  dcm_page)
			   ? 1
			   : -1;
}

//! The set put right where the database changed while the backup ran: pass 1 copies its GAM and DCM pages at one moment
//! and the extents they describe at others, so there they do not say what it carries (measured under load: a set of
//! 2570 extents where the pass carried 2559). The extents that may be so are known (ChangedWhileBackedUp); each is in
//! the set exactly when a family's search finds it. The count then checks the whole; where it finds more
//! groups than the set holds, an extent freed as the backup started may be one -- copied, and free in the GAM's copy
//! and in the later one, so no bit of it moved (measured: a table dropped at that moment) --: those marked and free are
//! asked for too (Run).
bool SearchedDcmBuilder::CorrectWhereChanged() {
	std::vector<LaterPass> later;
	for (const auto &pass : index_.passes_) {
		if (pass.number > 0 && !pass.search) {
			LaterPass p;
			p.map = &pass.map;
			p.stream = index_.families_[pass.family].stream;
			later.push_back(p);
		}
	}
	std::vector<ExtentId> changed;
	uint64_t reads = 0;
	const bool read = ChangedWhileBackedUp(
		later,
		[&](uint16_t file, uint32_t first_extent, std::vector<uint8_t> &gam, std::vector<uint8_t> &dcm_page) -> int {
			return ReadAllocationPages(file, first_extent, gam, dcm_page);
		},
		changed, reads);
	if (!read) {
		return false;
	}
	std::sort(changed.begin(), changed.end());
	changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
	return SetAsFound(changed);
}

//! Each of `extents` in the set exactly when a family's search finds it: false when that would read as much as reading
//! the passes through.
bool SearchedDcmBuilder::SetAsFound(const std::vector<ExtentId> &extents) {
	if (extents.size() > total_groups_) {
		return false;
	}
	for (size_t i : firsts_) {
		const auto &pass = index_.passes_[i];
		if (!pass.by_block) {
			// Groups found by their index: each search a read or more of its own.
			if (extents.size() * firsts_.size() > std::max<uint64_t>(64, total_groups_ / 4)) {
				return false;
			}
		} else if (options_.region_bytes > 0 && pass.search->RegionsUnread(extents) * 2 > pass.search->RegionCount()) {
			return false;  // counted in the cache blocks a remote file is read by
		}
	}
	std::vector<uint8_t> found(extents.size(), 0);
	EachSideBySide(extents.size(), [&](size_t k) {
		size_t which = 0;
		uint64_t group = 0;
		found[k] = Find(extents[k], which, group) ? 1 : 0;
	});
	std::map<uint16_t, std::set<uint32_t>> wrong;
	for (size_t k = 0; k < extents.size(); k++) {
		if ((found[k] != 0) != set_->Contains(extents[k])) {
			wrong[extents[k].file].insert(extents[k].extent);
		}
	}
	return wrong.empty() || set_->Toggle(wrong);
}

bool SearchedDcmBuilder::Run() {
	if (!FindFirstPasses() || options_.data_files.empty()) {
		return false;
	}
	for (size_t i : firsts_) {
		total_groups_ += index_.passes_[i].groups;
	}
	for (const uint16_t id : options_.data_files) {
		if (!MapFile(id)) {
			return false;
		}
	}
	if (!CorrectWhereChanged()) {
		return false;
	}
	// The families' groups before their trailing pads, together as many as the set.
	uint64_t carried = 0;
	std::vector<uint64_t> counts(firsts_.size(), 0);
	for (size_t k = 0; k < firsts_.size(); k++) {
		if (!CountCarried(firsts_[k], counts[k])) {
			return false;
		}
		carried += counts[k];
	}
	if (carried > set_->Count() && carried - set_->Count() <= freed_.size() && !SetAsFound(freed_)) {
		return false;
	}
	if (carried != set_->Count()) {
		return false;
	}
	for (size_t k = 0; k < firsts_.size(); k++) {
		const size_t i = firsts_[k];
		if (index_.passes_[i].by_block ? !SampledBlocksInSet(i) : !SamplesInSet(i, counts[k])) {
			return false;
		}
	}
	for (size_t i : firsts_) {
		if (!index_.passes_[i].search->SetCarried(set_)) {
			return false;  // a group read on the way names an extent the set lacks
		}
		index_.passes_[i].dcm = set_;
	}
	return true;
}

IndexedPass::IndexedPass() = default;
IndexedPass::IndexedPass(IndexedPass &&other) {
	*this = std::move(other);
}
IndexedPass &IndexedPass::operator=(IndexedPass &&other) {
	// Moved only while the index is built (the sort by pass number), before any reader.
	number = other.number;
	family = other.family;
	data_offset = other.data_offset;
	data_length = other.data_length;
	units_offset = other.units_offset;
	groups = other.groups;
	map = std::move(other.map);
	search = std::move(other.search);
	by_block = other.by_block;
	carries_all = other.carries_all;
	from_dcm = other.from_dcm;
	dcm = std::move(other.dcm);
	fell_back.store(other.fell_back.load());
	return *this;
}
IndexedPass::~IndexedPass() = default;

static uint64_t NextIndexId() {
	static std::atomic<uint64_t> next{1};
	return next.fetch_add(1);
}

PageIndex::PageIndex()
	: gams_(new CopiedGams()), recent_(new RecentGroups()), id_(NextIndexId()), fallback_lock_(new std::mutex()) {}
PageIndex::PageIndex(PageIndex &&) = default;
PageIndex &PageIndex::operator=(PageIndex &&) = default;
PageIndex::~PageIndex() = default;

bool PageIndex::FindIn(size_t i, const ExtentId &extent, uint64_t &position, bool &by_block) const {
	auto &pass = passes_[i];
	by_block = false;
	if (pass.Searched() && pass.dcm && pass.dcm->Refuted()) {
		FallBack(i);  // a sweep or the tail's read met it, which raise nothing here
	}
	if (pass.Searched()) {
		if (pass.dcm && !pass.dcm->Contains(extent)) {
			return false;  // a searched differential's: in none of its families
		}
		try {
			by_block = pass.by_block;
			return pass.search->Find(extent, position);
		} catch (OrderBroken &) {
			// The search gave the pass up (its order broke where it looked, or a container block was
			// not E13's): map it by its headers instead, once, and answer from the map (D4a).
			by_block = false;
			FallBack(i);
		}
	}
	return pass.map.Find(extent, position);
}

std::vector<const IndexedPass *> PageIndex::SweepablePasses() const {
	std::vector<const IndexedPass *> out;
	for (const PageIndex *index = this; index; index = index->base_) {
		for (const auto &pass : index->passes_) {
			// Not one whose set was refuted: its next search maps it by its headers.
			if (pass.Searched() && pass.by_block && !pass.search->Swept() && !pass.search->SweepGivenUp() &&
				!(pass.dcm && pass.dcm->Refuted())) {
				out.push_back(&pass);
			}
		}
	}
	return out;
}

//! Those of `wanted` that a searched differential's pass carries (its DCM set): the others are its full's, and no read
//! of the pass brings them.
static std::vector<ExtentId> CarriedOf(const IndexedPass &pass, const std::vector<ExtentId> &wanted) {
	std::vector<ExtentId> carried;
	for (const auto &extent : wanted) {
		if (pass.dcm->Contains(extent)) {
			carried.push_back(extent);
		}
	}
	return carried;
}

bool PageIndex::SweepWanted(const IndexedPass &pass, const std::vector<ExtentId> &wanted) {
	// Half (owner, 2026-12-04): the sweep reads the rest of the pass, so the bytes read stay within twice what was
	// wanted, and an open or an import that wants most of the pass reads it as parallel ranges, not probe by probe. A
	// pass of more groups than its samples can hold would be read whole and placed in part: not swept by itself.
	constexpr double SWEEP_SHARE = 0.5;
	if (pass.groups > pass.search->MaxSamples()) {
		return false;
	}
	if (pass.dcm) {
		// None of them carried: nothing of the pass is wanted, however much of it was read. None given asks by what
		// was read alone (SweepBuilt).
		const auto carried = CarriedOf(pass, wanted);
		return (wanted.empty() || !carried.empty()) && pass.search->CoveredShare(carried) >= SWEEP_SHARE;
	}
	// The share counted two ways. Where the pass carries every allocated extent, by the extents themselves, a group
	// each (`wanted`: allocated, each once): placed by interpolating between the samples by extent number, they miss
	// where the file holds unallocated extents the pass does not carry -- a table of 89% of a pass's groups estimated
	// in 48% of its cache blocks (spec 097 task 10, item 5). Not a differential's pass (what it carries is what its DCM
	// marks) nor a stripe's family (a share of the extents).
	if (pass.carries_all && pass.groups > 0 &&
		static_cast<double>(wanted.size()) >= SWEEP_SHARE * static_cast<double>(pass.groups)) {
		return true;
	}
	return pass.search->CoveredShare(wanted) >= SWEEP_SHARE;
}

uint64_t PageIndex::RegionsUnread(const std::vector<ExtentId> &wanted) const {
	uint64_t regions = 0;
	for (const IndexedPass *pass : SweepablePasses()) {
		regions += pass->search->RegionsUnread(pass->dcm ? CarriedOf(*pass, wanted) : wanted);
	}
	return regions;
}

static std::atomic<PassSweeper> pass_sweeper{nullptr};

void SetPassSweeper(PassSweeper sweeper) {
	pass_sweeper.store(sweeper);
}

bool SweepWhenWanted(const PageIndex &index, const std::vector<ExtentId> &wanted) {
	const PassSweeper sweeper = pass_sweeper.load();
	if (!sweeper) {
		return false;
	}
	if (index.HasParts()) {
		// Spec 101 E12, E13: the extents of a file another backup supplies are in none of the passes a sweep reads,
		// those of a file with a base of its own in few of them. None left: no pass is wanted (an empty list would ask
		// what was read alone).
		std::vector<ExtentId> own;
		for (const auto &extent : wanted) {
			if (!index.Supplied(extent.file)) {
				own.push_back(extent);
			}
		}
		return (!own.empty() || wanted.empty()) && sweeper(index, own);
	}
	return sweeper(index, wanted);
}

void PageIndex::FallBack(size_t i) const {
	auto &pass = passes_[i];
	// The map is published by `fell_back` after it is built; the search object stays, for readers
	// still in it. Under the index's lock (a fallback is the rare path), through the index's mapper:
	// the DuckDB layer's reads a family file as parallel ranges (task 16c: BuildPassMap read a
	// remote pass 1 MiB at a time on one thread).
	std::lock_guard<std::mutex> guard(*fallback_lock_);
	if (!pass.search || pass.fell_back.load(std::memory_order_acquire)) {
		return;
	}
	// A searched differential's set speaks for every family's pass 1: at odds with one, it is given up for all of them.
	std::vector<IndexedPass *> fallen;
	for (auto &other : passes_) {
		if (&other == &pass || (pass.dcm && other.dcm == pass.dcm && other.Searched())) {
			fallen.push_back(&other);
		}
	}
	std::vector<PassMap> maps;
	for (const IndexedPass *other : fallen) {
		const auto &stream = *families_[other->family].stream;
		maps.push_back(mapper_ ? mapper_(stream, other->data_offset, other->data_length, other->number)
							   : BuildPassMap(stream, other->data_offset, other->data_length, other->number));
		maps.back().number = other->number;
		maps.back().family = other->family;
	}
	if (pass.dcm) {
		pass.dcm->Refute();	 // before a map is published: who sees one, sees this (LocateOnce)
	}
	for (size_t k = 0; k < fallen.size(); k++) {
		fallen[k]->map = std::move(maps[k]);
		fallen[k]->fell_back.store(true, std::memory_order_release);
	}
}

bool PageIndex::Locate(uint16_t file, uint32_t page, PageLocation &location, bool expected) const {
	if (const PageIndex *part = PartOf(file)) {
		return part->Locate(file, page, location, expected);
	}
	if (base_) {
		// A differential's passes (its pass 1 ranked from its DCM, the others by their headers): what they lack is
		// the base's.
		return LocateOverlaid(file, page, location, expected) || BaseOf(file)->Locate(file, page, location, expected);
	}
	return LocateOwn(file, page, location, expected);
}

bool PageIndex::LocateOverlaid(uint16_t file, uint32_t page, PageLocation &location, bool expected) const {
	if (LocateOnce(file, page, location)) {
		return true;
	}
	if (!expected) {
		return false;
	}
	// A live page of an extent the DCM set says the differential carries, and its search does not find: the base's
	// copy would be an older one. The headers decide (every family's: the set does not say which should have it).
	ExtentId extent;
	extent.file = file;
	extent.extent = page / PAGES_PER_EXTENT;
	bool fell_back = false;
	for (size_t i = 0; i < passes_.size(); i++) {
		// Given up already, by another thread or by another family's search above, the map is still to be asked.
		if (passes_[i].dcm && passes_[i].dcm->Contains(extent)) {
			FallBack(i);  // and those that share its set
			fell_back = true;
		}
	}
	return fell_back && LocateOnce(file, page, location);
}

bool PageIndex::LocateOwn(uint16_t file, uint32_t page, PageLocation &location, bool expected) const {
	if (const Part *part = FindPart(file)) {
		return part->changed && part->index->Locate(file, page, location, expected);
	}
	if (LocateOnce(file, page, location)) {
		return true;
	}
	if (!expected) {
		return false;
	}
	// A page that must be there and is not: a searched pass's absence rests on an order it may not
	// have, so map every searched pass by its headers and ask again (E12: a full's pass 1 carries
	// every live page and every allocation page). But an extent the backup's own GAM marks free is
	// one its pass 1 did not copy: absent, with no pass read whole to say so.
	// A searched differential's DCM set, as many extents as its passes carry, says it of its own.
	ExtentId extent;
	extent.file = file;
	extent.extent = page / PAGES_PER_EXTENT;
	bool searched = false;
	for (const auto &p : passes_) {
		searched = searched || (p.Searched() && (!p.dcm || p.dcm->Contains(extent)));
	}
	if (!searched || FreeAsCopied(file, page)) {
		return false;
	}
	searched = false;
	for (size_t i = 0; i < passes_.size(); i++) {
		if (passes_[i].Searched()) {
			FallBack(i);
			searched = true;
		}
	}
	return searched && LocateOnce(file, page, location);
}

bool PageIndex::InLogExtents(uint16_t file, uint32_t page, const PageIndex *last) const {
	PageLocation at;
	for (const PageIndex *index = this; index && index->log_extents_; index = index->base_) {
		if (index->LocateOwn(file, page, at)) {
			return true;
		}
		if (index == last) {
			break;
		}
	}
	return false;
}

bool PageIndex::FreeAsCopied(uint16_t file, uint32_t page) const {
	ExtentId e;
	e.file = file;
	e.extent = page / PAGES_PER_EXTENT;
	if (HoldsAllocationPage(e)) {
		return false;
	}
	const uint32_t interval = page / GAM_INTERVAL_PAGES;
	const uint32_t within = (page % GAM_INTERVAL_PAGES) / PAGES_PER_EXTENT;
	const uint64_t key = (static_cast<uint64_t>(file) << 32) | interval;
	{
		std::lock_guard<std::mutex> guard(gams_->lock);
		auto kept = gams_->bits.find(key);
		if (kept != gams_->bits.end()) {
			return !kept->second.empty() && GamMarksFree(kept->second.data(), within);
		}
	}
	// Read outside the lock (a search of the file); two threads that miss it read it both.
	std::vector<uint8_t> bits;
	const uint32_t gam_page = GamPageOf(interval);
	try {
		PageLocation at;
		std::vector<uint8_t> gam;
		if (LocateOnce(file, gam_page, at) && ReadPage(file, gam_page, gam)) {
			bits = GamBitmapOf(gam, file, gam_page);
		}
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &) {
		// No GAM to go by: the passes are mapped by their headers. So too for a supplier's encrypted GAM whose DEK is
		// its version's (SetParts): the bits are kept for every version, so none of them gives its key for them.
		bits.clear();
	}
	std::lock_guard<std::mutex> guard(gams_->lock);
	const auto &kept = gams_->bits.emplace(key, std::move(bits)).first->second;
	return !kept.empty() && GamMarksFree(kept.data(), within);
}

bool PageIndex::LocateOnce(uint16_t file, uint32_t page, PageLocation &location) const {
	ExtentId extent;
	extent.file = file;
	extent.extent = page / PAGES_PER_EXTENT;
	// The extent this thread located last in this index, and where: a scan reads a page at a time,
	// eight to an extent, and each would search every family's pass again -- the other families' to
	// refuse an extent carried twice (task 16c: a search with I/O, under the pass's lock, a page). Its
	// place does not change (a located extent's group was read; a fallback maps the same groups).
	struct LastLocated {
		uint64_t index = 0;
		ExtentId extent;
		PageLocation location;
	};
	static thread_local LastLocated last;
	if (last.index == id_ && last.extent == extent && !BlockOfFallenPass(last.location)) {
		location = last.location;  // its offset the extent's first page's
		if (location.block == PageLocation::NO_BLOCK) {
			location.offset += static_cast<uint64_t>(page % PAGES_PER_EXTENT) * PAGE_SIZE;
		}
		return true;
	}
	const bool refuted = SetRefuted();
	for (size_t i = passes_.size(); i-- > 0;) {
		uint64_t group;
		bool by_block = false;
		if (FindIn(i, extent, group, by_block)) {
			// Within one pass an extent is in one family (E12): the same pass of another family
			// carrying it too is a crafted file, refused here rather than by an open-time pass
			// over every extent. Once an extent: the thread keeps the extent it located last (above).
			for (size_t j = i; j-- > 0 && passes_[j].number == passes_[i].number;) {
				uint64_t other;
				bool other_block = false;
				if (FindIn(j, extent, other, other_block)) {
					const bool split = passes_[j].family == passes_[i].family;
					throw FormatError(
						"backup: data pass " + std::to_string(passes_[i].number + 1) + " carries extent " +
						std::to_string(file) + ":" + std::to_string(extent.extent) +
						(split ? " in two data streams of media family "
							   : " in two media families (" + std::to_string(passes_[j].family + 1) + " and ") +
						std::to_string(passes_[i].family + 1) + (split ? "" : ")"));
				}
			}
			const auto &pass = passes_[i];
			location.family = pass.family;
			location.pass = pass.number;
			if (by_block) {
				location.block = group;
				location.offset = PageLocation::NO_BLOCK;
			} else {
				location.block = PageLocation::NO_BLOCK;
				location.offset = pass.units_offset + group * GROUP_BYTES;
			}
			last.index = id_;
			last.extent = extent;
			last.location = location;
			if (location.block == PageLocation::NO_BLOCK) {
				location.offset += static_cast<uint64_t>(page % PAGES_PER_EXTENT) * PAGE_SIZE;
			}
			return true;
		}
	}
	// A set given up while the passes were asked: the family answered from it before that is asked again, by its map.
	return !refuted && SetRefuted() && LocateOnce(file, page, location);
}

bool PageIndex::SetRefuted() const {
	for (const auto &pass : passes_) {
		if (pass.dcm && pass.dcm->Refuted()) {
			return true;
		}
	}
	return false;
}

bool PageIndex::BlockOfFallenPass(const PageLocation &location) const {
	if (location.block == PageLocation::NO_BLOCK) {
		return false;
	}
	for (const auto &pass : passes_) {
		if (pass.number == location.pass && pass.family == location.family) {
			return pass.fell_back.load(std::memory_order_acquire);
		}
	}
	return false;
}

std::shared_ptr<const std::vector<uint8_t>> PageIndex::RecentGroups::Find(uint32_t family, uint64_t block,
																		  uint16_t file, uint32_t first) const {
	std::lock_guard<std::mutex> guard(lock);
	for (const auto &g : groups) {
		if (g.block == block && g.family == family && g.file == file && g.first == first) {
			return g.units;
		}
	}
	return nullptr;
}

void PageIndex::RecentGroups::Keep(uint32_t family, uint64_t block, uint16_t file, uint32_t first,
								   std::shared_ptr<const std::vector<uint8_t>> units) {
	std::lock_guard<std::mutex> guard(lock);
	decoded++;
	for (const auto &g : groups) {
		if (g.block == block && g.family == family && g.file == file && g.first == first) {
			return;	 // another reader kept it meanwhile
		}
	}
	Group kept;
	kept.family = family;
	kept.block = block;
	kept.file = file;
	kept.first = first;
	kept.units = std::move(units);
	if (groups.size() < SLOTS) {
		groups.push_back(std::move(kept));
		return;
	}
	groups[next] = std::move(kept);
	next = (next + 1) % SLOTS;
}

uint64_t PageIndex::PageGroupsDecoded() const {
	std::lock_guard<std::mutex> guard(recent_->lock);
	return recent_->decoded + (base_ ? base_->PageGroupsDecoded() : 0);
}

bool PageIndex::ReadPage(uint16_t file, uint32_t page, std::vector<uint8_t> &out, bool expected,
						 const PageKeys *given) const {
	if (const PageIndex *part = PartOf(file)) {
		return part->ReadPage(file, page, out, expected, FindPart(file)->keys.get());
	}
	PageLocation at;
	if (base_ && !LocateOverlaid(file, page, at, expected)) {
		return BaseOf(file)->ReadPage(file, page, out, expected, KeysForBase(file, given));
	}
	if (!base_ && !Locate(file, page, at, expected)) {
		return false;
	}
	if (!ReadStored(at, file, page, out)) {
		return ReadPage(file, page, out, expected, given);
	}
	DecryptPage(out.data(), file, page, given);
	return true;
}

bool PageIndex::ReadStored(const PageLocation &at, uint16_t file, uint32_t page, std::vector<uint8_t> &out) const {
	out.resize(PAGE_SIZE);
	if (at.block == PageLocation::NO_BLOCK) {
		families_[at.family].stream->ReadAt(at.offset, out.data(), PAGE_SIZE);
		// Spec 097 (owner, 2026-12-01): under strict_layout a page out of a container's data set -- our decoder's or
		// decryption's output -- is checked; a plain family's bytes are the server's copy verbatim, read as the
		// default reads them.
		if (verify_checksums_ && families_[at.family].container) {
			VerifyChecksum(out.data(), file, page, at.family);
		}
		return true;
	}
	// A block a resync found (trust_layout): decode its group, take the page's unit.
	const uint32_t first = page - page % PAGES_PER_EXTENT;
	auto group = recent_->Find(at.family, at.block, file, first);
	if (!group) {
		auto units = std::make_shared<std::vector<uint8_t>>();
		size_t pass_index = 0;
		if (!DecodeLocatedGroup(at, file, first, *units, nullptr, pass_index)) {
			return false;  // the pass mapped by its headers: located again from the map
		}
		group = std::move(units);
		recent_->Keep(at.family, at.block, file, first, group);
	}
	std::memcpy(out.data(), group->data() + static_cast<size_t>(page % PAGES_PER_EXTENT) * PAGE_SIZE, PAGE_SIZE);
	return true;
}

void PageIndex::VerifyChecksum(const uint8_t *page, uint16_t file, uint32_t id, uint32_t family) const {
	// A zero unit, a pad (never read further, § Rules) and a page written with no checksum (PAGE_VERIFY NONE, or
	// TORN_PAGE_DETECTION's flag 0x0100) have nothing to check. A TDE page's checksum @60 is of the page as stored.
	if (page[0] != PAGE_HEADER_VERSION || page[1] == PAGE_TYPE_PAD ||
		!(page[PAGE_FLAG_BITS_HIGH] & PAGE_FLAG_CHECKSUM_HIGH)) {
		return;
	}
	uint32_t stored;
	std::memcpy(&stored, page + PAGE_CHECKSUM_AT, 4);
	const uint32_t computed = PageChecksum(page);
	if (computed != stored) {
		char numbers[64];
		snprintf(numbers, sizeof(numbers), "0x%08X, its bytes' 0x%08X", stored, computed);
		throw PageVerifyError("backup file \"" + families_[family].stream->Name() + "\": page " + std::to_string(file) +
								  ":" + std::to_string(id) + " does not verify against its checksum (stored " +
								  numbers +
								  "): a damaged backup, or bytes that are not the page (strict_layout checks every "
								  "page read through a compressed or encrypted container)",
							  file, id);
	}
}

namespace {

//! How a unit of a decoded group counts, by ScanGroup's rule (review of #702: one rule for the header scan and the
//! located groups): none (an all-zero unit, a pad), a page naming its place (version 1, or version 0 with bytes in it
//! -- a page caught while it was formatted names its extent like a page), or a unit a group does not hold.
enum class UnitKind { None, Page, Foreign };

UnitKind KindOf(const uint8_t *unit) {
	if (unit[0] == 0) {
		for (size_t i = 1; i < PAGE_SIZE; i++) {
			if (unit[i] != 0) {
				return UnitKind::Page;
			}
		}
		return UnitKind::None;
	}
	if (unit[0] != PAGE_HEADER_VERSION) {
		return UnitKind::Foreign;
	}
	return unit[1] == PAGE_TYPE_PAD ? UnitKind::None : UnitKind::Page;
}

//! Whether page unit `unit` names place `k` of extent `first` of `file`.
bool NamesPlace(const uint8_t *unit, uint16_t file, uint32_t first, uint32_t k) {
	const uint32_t id = static_cast<uint32_t>(unit[32]) | static_cast<uint32_t>(unit[33]) << 8 |
						static_cast<uint32_t>(unit[34]) << 16 | static_cast<uint32_t>(unit[35]) << 24;
	const uint16_t id_file = static_cast<uint16_t>(unit[36] | unit[37] << 8);
	return id == first + k && id_file == file;
}

//! Whether the decoded group `units` is extent `first` of `file`: every unit that is a page (KindOf) names it at its
//! place, and none is a unit a group does not hold. False when none is a page (nothing to tell it by).
bool GroupNames(const std::vector<uint8_t> &units, uint16_t file, uint32_t first) {
	bool named = false;
	for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
		const uint8_t *unit = units.data() + static_cast<size_t>(k) * PAGE_SIZE;
		const UnitKind kind = KindOf(unit);
		if (kind == UnitKind::Foreign || (kind == UnitKind::Page && !NamesPlace(unit, file, first, k))) {
			return false;
		}
		named = named || kind == UnitKind::Page;
	}
	return named;
}

//! Whether the decoded group `units` contradicts its being extent `first` of `file`: a page of it (KindOf) names
//! another place, or a unit is one a group does not hold. A group of no page (zero units, pads) contradicts nothing.
bool GroupContradicts(const std::vector<uint8_t> &units, uint16_t file, uint32_t first) {
	for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
		const uint8_t *unit = units.data() + static_cast<size_t>(k) * PAGE_SIZE;
		const UnitKind kind = KindOf(unit);
		if (kind == UnitKind::Foreign || (kind == UnitKind::Page && !NamesPlace(unit, file, first, k))) {
			return true;
		}
	}
	return false;
}

}  // namespace

bool PageIndex::DecodeLocatedGroup(const PageLocation &at, uint16_t file, uint32_t first, std::vector<uint8_t> &units,
								   uint64_t *next, size_t &pass_index) const {
	const IndexedPass *pass = nullptr;
	for (size_t i = 0; i < passes_.size(); i++) {
		if (passes_[i].number == at.pass && passes_[i].family == at.family) {
			pass = &passes_[i];
			pass_index = i;
		}
	}
	if (!pass || !pass->search || !pass->by_block) {
		throw FormatError("backup: extent of page " + std::to_string(file) + ":" + std::to_string(first) +
						  " located in a block of a pass that is not searched by block");
	}
	// A block a resync placed by its first bytes (the prefix decoder; review of #702): its whole decode can refuse it,
	// or its pages name another place. Either gives the pass up to its headers, as a probe meeting it did when probes
	// decoded the block whole: the caller locates again, from the map.
	bool usable = true;
	try {
		static_cast<const ContainerPassMedium &>(pass->search->Medium()).DecodeGroup(at.block, units, next);
		usable =
			units.size() == static_cast<size_t>(PAGES_PER_EXTENT) * PAGE_SIZE && !GroupContradicts(units, file, first);
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &) {
		usable = false;
	}
	if (!usable) {
		FallBack(pass_index);
	}
	return usable;
}

bool PageIndex::ReadNextBlock(uint16_t file, uint32_t first, ExtentCopy &out) const {
	// The block after the last one this copy read, tried before a search (spec 097 D8): a scan reads a table's
	// extents in order, and a pass carries them in order, block after block where nothing lies between. Only where
	// that block is the extent's latest copy for sure: the index's one family, and no later pass carrying the extent.
	// Its group must name the extent; a block of another (a gap: other objects' extents between) or none answers
	// false, and the search finds it (the block decoded once more then).
	if (out.index != id_ || out.next_block == ExtentCopy::NO_NEXT || out.file != file || first <= out.first) {
		return false;
	}
	ExtentId extent;
	extent.file = file;
	extent.extent = first / PAGES_PER_EXTENT;
	if (!NextBlockMayHold(out.pass, extent)) {
		return false;
	}
	const IndexedPass &pass = passes_[out.pass];
	const auto &medium = static_cast<const ContainerPassMedium &>(pass.search->Medium());
	if (out.next_block >= medium.End()) {
		return false;
	}
	uint64_t next = ExtentCopy::NO_NEXT;
	try {
		// A block of another extent (a gap) is told by its first page's header, its 64 KB not decoded.
		if (!medium.DecodeGroupNaming(out.next_block, extent, out.units, &next)) {
			return false;
		}
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &) {
		return false;  // no 64 KB block there (a pass's boundary): the search decides
	}
	if (!GroupNames(out.units, file, first)) {
		return false;
	}
	// Kept as a probe's sample is (review of #702): a block a planted chain leads to, or an extent the pass carries
	// twice, does not fit the samples' order -- the pass is then mapped by its headers, and the search decides.
	PassSample sample;
	sample.position = out.next_block;
	sample.next = next;
	sample.extent = extent;
	try {
		pass.search->Place(sample);
	} catch (OrderBroken &) {
		FallBack(out.pass);
		return false;
	}
	out.file = file;
	out.first = first;
	out.next_block = next;
	out.by_next_block = true;
	return true;
}

bool PageIndex::NextBlockMayHold(size_t p, const ExtentId &extent) const {
	if (families_.size() != 1 || p >= passes_.size()) {
		return false;
	}
	const IndexedPass &pass = passes_[p];
	for (size_t j = p + 1; j < passes_.size(); j++) {
		if (passes_[j].number <= pass.number) {
			continue;
		}
		// A later pass holds the newer copy where it carries the extent. One mapped by its headers (a full's later
		// passes) answers at once; a searched one would search: the search decides then.
		if (passes_[j].Searched()) {
			return false;
		}
		uint64_t position = 0;
		bool by_block = false;
		if (FindIn(j, extent, position, by_block)) {
			return false;
		}
	}
	return pass.Searched() && pass.by_block;
}

bool PageIndex::PrefetchNextBlock(uint16_t file, uint32_t first, PrefetchCursor &cursor) const {
	if (cursor.index != id_ || cursor.next_block == ExtentCopy::NO_NEXT || cursor.file != file ||
		first <= cursor.first) {
		return false;
	}
	ExtentId extent;
	extent.file = file;
	extent.extent = first / PAGES_PER_EXTENT;
	if (!NextBlockMayHold(cursor.pass, extent)) {
		return false;
	}
	const auto &medium = static_cast<const ContainerPassMedium &>(passes_[cursor.pass].search->Medium());
	if (cursor.next_block >= medium.End()) {
		return false;
	}
	uint64_t next = ExtentCopy::NO_NEXT;
	try {
		if (!medium.PrefetchBlock(cursor.next_block, &extent, next)) {
			return false;  // a gap's block, told by its first bytes: the search finds the extent
		}
	} catch (FileChangedError &) {
		throw;
	} catch (FormatError &) {
		return false;  // no 64 KB block there (a pass's boundary): the search decides
	}
	// Not kept as a sample: its units are not read here. ReadExtent keeps it when its decode names the extent.
	cursor.first = first;
	cursor.next_block = next;
	cursor.extents_read++;
	return true;
}

void PageIndex::PrefetchExtent(uint16_t file, uint32_t page, PrefetchCursor &cursor) const {
	if (const PageIndex *part = PartOf(file)) {
		part->PrefetchExtent(file, page, cursor);
		return;
	}
	const uint32_t first = page - page % PAGES_PER_EXTENT;
	if (PrefetchNextBlock(file, first, cursor)) {
		return;
	}
	PageLocation at;
	if (base_ && !LocateOnce(file, first, at)) {
		BaseOf(file)->PrefetchExtent(file, first, cursor);	// the base's copy, as ReadExtent reads it
		return;
	}
	cursor.index = id_;
	cursor.file = file;
	cursor.first = first;
	cursor.next_block = ExtentCopy::NO_NEXT;
	if (!base_ && !Locate(file, first, at, false)) {
		return;
	}
	if (at.block == PageLocation::NO_BLOCK) {
		const uint64_t bytes = static_cast<uint64_t>(PAGES_PER_EXTENT) * PAGE_SIZE;
		const ContainerFamily *container = families_[at.family].container;
		if (!container) {
			// A family file's 64 KB, as ReadExtent reads them.
			std::vector<uint8_t> group(static_cast<size_t>(bytes));
			families_[at.family].stream->ReadAt(at.offset, group.data(), group.size());
			cursor.extents_read++;
		} else if (container->stream && container->stream->PrefetchPlaced(at.offset, bytes)) {
			// A container's data set: the blocks the arithmetic places (D3), not those its walk finds (it decodes).
			cursor.extents_read++;
		}
		return;
	}
	for (size_t i = 0; i < passes_.size(); i++) {
		const IndexedPass &pass = passes_[i];
		if (pass.number != at.pass || pass.family != at.family || !pass.Searched() || !pass.by_block) {
			continue;
		}
		uint64_t next = ExtentCopy::NO_NEXT;
		static_cast<const ContainerPassMedium &>(pass.search->Medium()).PrefetchBlock(at.block, nullptr, next);
		cursor.pass = i;
		cursor.next_block = next;
		cursor.extents_read++;
		return;
	}
}

bool PageIndex::ReadExtent(uint16_t file, uint32_t page, ExtentCopy &out, bool expected, const PageKeys *given) const {
	if (const PageIndex *part = PartOf(file)) {
		return part->ReadExtent(file, page, out, expected, FindPart(file)->keys.get());
	}
	const uint32_t first = page - page % PAGES_PER_EXTENT;
	out.copied = false;	 // until its units are whole: a throw below leaves no extent taken for read
	out.by_next_block = false;
	if (ReadNextBlock(file, first, out)) {
		DecryptUnits(out, false, 0, given);	 // a block a resync found: never under strict_layout
		out.copied = true;
		return true;
	}
	PageLocation at;
	if (base_ && !LocateOverlaid(file, first, at, expected)) {
		// The base's copy, the differential carrying none: `out` as it is, so the base takes the next extent of the
		// chain it read the last from (review of #702: cleared here first, a scan of a differential took none).
		return BaseOf(file)->ReadExtent(file, first, out, expected, KeysForBase(file, given));
	}
	out.file = file;
	out.first = first;
	out.index = id_;
	out.next_block = ExtentCopy::NO_NEXT;
	if (!base_ && !Locate(file, first, at, expected)) {
		return false;
	}
	out.units.resize(static_cast<size_t>(PAGES_PER_EXTENT) * PAGE_SIZE);
	if (at.block == PageLocation::NO_BLOCK) {
		// One read of the group's eight units (a family file's 64 KB, a container's data set through its chain).
		families_[at.family].stream->ReadAt(at.offset, out.units.data(), out.units.size());
	} else {
		// A block a resync found: its group decoded once for every page of the extent (D8; ReadPage decodes it for
		// the page it reads, unless it is among the last it decoded).
		size_t pass_index = 0;
		uint64_t next = ExtentCopy::NO_NEXT;
		if (!DecodeLocatedGroup(at, file, first, out.units, &next, pass_index)) {
			out.next_block = ExtentCopy::NO_NEXT;
			return ReadExtent(file, page, out, expected,
							  given);  // the pass mapped by its headers: located again from the map
		}
		out.pass = pass_index;
		out.next_block = next;
	}
	// Under strict_layout a container's units are checked as ReadPage checks a page read through it (the walked
	// branch: a resync's block is never read under strict_layout); a plain family's are the server's bytes verbatim.
	DecryptUnits(out, at.block == PageLocation::NO_BLOCK && verify_checksums_ && families_[at.family].container,
				 at.family, given);
	out.copied = true;
	return true;
}

void PageIndex::DecryptUnits(ExtentCopy &out, bool verify, uint32_t family, const PageKeys *given) const {
	// Each unit decrypted as ReadPage decrypts its page; one that fails is said for that page alone, when it is read
	// (a page that is not live never is, as ReadPage never decrypted one): a PageVerifyError as an unreadable page,
	// any other (a page encrypted and no DEK found) as the FormatError it is.
	for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
		out.failed[k].clear();
		out.unreadable[k] = false;
		try {
			uint8_t *unit = out.units.data() + static_cast<size_t>(k) * PAGE_SIZE;
			if (verify) {
				VerifyChecksum(unit, out.file, out.first + k, family);
			}
			DecryptPage(unit, out.file, out.first + k, given);
		} catch (PageVerifyError &e) {
			out.failed[k] = e.what();
			out.unreadable[k] = true;
		} catch (FormatError &e) {
			out.failed[k] = e.what();
		}
	}
}

//! A TDE page decrypted in place: its bytes past the header, then the header.
static void DecryptWhole(const ContentKey &key, uint8_t *page) {
	uint8_t iv[16] = {};
	std::memcpy(iv, page + 32, 4);		// m_pageId's page number
	std::memcpy(iv + 4, page + 36, 2);	// and its file id
	DecryptCbc(key, iv, page + PAGE_CLEAR_HEADER, PAGE_SIZE - PAGE_CLEAR_HEADER);
	// Then the header as the server writes a page it decrypted (E4c): so a page reads the same from either
	// form of backup.
	page[PAGE_FLAG_BITS_HIGH] &= static_cast<uint8_t>(~PAGE_FLAG_ENCRYPTED_HIGH);
	std::memcpy(page + PAGE_CHECKSUM_AT, page + PAGE_CLEAR_CHECKSUM_AT, 4);
	std::memset(page + PAGE_CLEAR_CHECKSUM_AT, 0, 4);
}

static bool HasChecksum(const uint8_t *page) {
	return (page[PAGE_FLAG_BITS_HIGH] & PAGE_FLAG_CHECKSUM_HIGH) != 0;
}

static bool ChecksumHolds(const uint8_t *page) {
	const uint32_t stored = static_cast<uint32_t>(page[60]) | static_cast<uint32_t>(page[61]) << 8 |
							static_cast<uint32_t>(page[62]) << 16 | static_cast<uint32_t>(page[63]) << 24;
	return PageChecksum(page) == stored;
}

static bool SameKey(const ContentKey *x, const ContentKey *y) {
	return x == y || (x && y && x->algorithm == y->algorithm && x->key.size() == y->key.size() &&
					  std::memcmp(x->key.data(), y->key.data(), x->key.size()) == 0);
}

//! The first record's status and size, 94 bytes, of a file's GAM, SGAM, DCM and BCM pages: the same in all four on
//! 2017, 2019, 2022 and 2025 (measured). The page's end is not looked at: TORN_PAGE_DETECTION changes it.
static constexpr uint8_t ALLOCATION_RECORD[] = {0x00, 0x00, 0x5E, 0x00};

//! Whether `key` opens `page`, one of those as stored.
static bool OpensAllocationPage(const ContentKey &key, std::vector<uint8_t> page) {
	PutBackTornBits(page.data());
	DecryptWhole(key, page.data());
	return (HasChecksum(page.data()) && ChecksumHolds(page.data())) ||
		   std::memcmp(&page[PAGE_CLEAR_HEADER], ALLOCATION_RECORD, sizeof(ALLOCATION_RECORD)) == 0;
}

void PageIndex::SetParts(std::map<uint16_t, Part> parts, std::shared_ptr<const ContentKey> key) {
	parts_ = std::move(parts);
	std::vector<std::shared_ptr<const ContentKey>> known;
	for (const PageIndex *index = this; index; index = index->base_) {
		known.push_back(index->page_key_);
		known.push_back(index->earlier_key_);
	}
	for (auto *all : {&parts_, &file_bases_}) {
		for (auto &part : *all) {
			part.second.own = part.second.keys;
			part.second.keys = WithKey(*part.second.index, part.first, part.second.own.get(), key, known);
		}
	}
	part_key_ = std::move(key);
}

std::shared_ptr<const PageKeys> PageIndex::WithKey(const PageIndex &index, uint16_t file, const PageKeys *own,
												   const std::shared_ptr<const ContentKey> &key,
												   const std::vector<std::shared_ptr<const ContentKey>> &known) {
	auto filled = std::make_shared<PageKeys>();
	if (own && own->base) {
		const PageIndex *below = index.BaseOf(file);
		filled->base = WithKey(below ? *below : index, file, own->base.get(), key, known);
	}
	// Its own: the one its file list names, or its log. It is the newest, where there are two.
	const std::shared_ptr<const ContentKey> first = index.page_key_ ? index.page_key_ : own ? own->key : nullptr;
	filled->key = first ? first : key;
	filled->missing = own && !first ? own->missing : std::string();
	if (index.page_key_ && (index.key_flag_ || index.earlier_key_)) {
		return filled;	// with the primary file: it knows its DEKs' flags itself, and the earlier DEK by its boot page
	}
	std::vector<std::shared_ptr<const ContentKey>> all;	 // each once, the likeliest first
	auto add = [&all](const std::shared_ptr<const ContentKey> &k) {
		if (k && std::none_of(all.begin(), all.end(), [&](const std::shared_ptr<const ContentKey> &have) {
				return SameKey(have.get(), k.get());
			})) {
			all.push_back(k);
		}
	};
	add(first);
	if (own) {
		std::for_each(own->known.begin(), own->known.end(), add);
	}
	add(key);
	std::for_each(known.begin(), known.end(), add);
	if (all.empty()) {
		return filled;
	}
	uint8_t closed = 0;	 // the flags of allocation pages none opens
	for (const uint32_t id : {GAM_PAGE, SGAM_PAGE, DCM_PAGE, BCM_PAGE}) {
		PageLocation at;
		std::vector<uint8_t> page;
		bool there = false;
		try {
			// Twice: the first may find its pass must be mapped by its headers.
			for (int i = 0; i < 2 && !there; i++) {
				there = index.LocateOwn(file, id, at, id == GAM_PAGE) && index.ReadStored(at, file, id, page);
			}
		} catch (PageVerifyError &) {
			there = false;	// damaged (strict_layout): said when it is read for itself
		}
		const uint8_t flag = there ? page[PAGE_FLAG_BITS_HIGH] & PAGE_FLAG_ENCRYPTED_HIGH : 0;
		if (!there || page[0] != PAGE_HEADER_VERSION || (flag != 0x08 && flag != 0x04) || flag == filled->flag) {
			continue;
		}
		const auto k = std::find_if(all.begin(), all.end(), [&](const std::shared_ptr<const ContentKey> &candidate) {
			return OpensAllocationPage(*candidate, page);
		});
		if (k == all.end()) {
			closed |= flag;
		} else if (!filled->flag) {
			filled->key = *k;
			filled->flag = flag;
		} else {
			filled->other = *k;
		}
	}
	if (filled->flag) {
		if (!filled->other && !closed && first && !SameKey(first.get(), filled->key.get())) {
			// Inferred, no page having shown it: the file's pages are under two DEKs at most, its own the newer. Were
			// there a third, its pages would be read under this one: refused by their checksum, but with none
			// (PAGE_VERIFY NONE, TORN_PAGE_DETECTION) as wrong bytes, and nothing here would tell.
			filled->other = first;
		}
	} else if (first && (closed == 0x08 || closed == 0x04)) {
		// As FindKeyFlag: the server had not come to them yet, their flag is the earlier DEK's.
		filled->flag = PAGE_FLAG_ENCRYPTED_HIGH ^ closed;
	} else {
		filled->closed = closed != 0;
	}
	filled->known = std::move(all);
	return filled;
}

//! Whether each of `keys` is one of `among`.
static bool AllAmong(const std::vector<std::shared_ptr<const ContentKey>> &keys,
					 const std::vector<std::shared_ptr<const ContentKey>> &among) {
	return std::all_of(keys.begin(), keys.end(), [&](const std::shared_ptr<const ContentKey> &k) {
		return std::any_of(among.begin(), among.end(), [&](const std::shared_ptr<const ContentKey> &other) {
			return SameKey(k.get(), other.get());
		});
	});
}

bool PageIndex::SameKeys(const PageKeys *own, const PageKeys *was, const PageKeys &given) const {
	static const PageKeys NONE;
	const PageKeys &now = own ? *own : NONE, &then = was ? *was : NONE;
	const bool unchanged =
		SameKey(now.key.get(), then.key.get()) && AllAmong(now.known, then.known) && AllAmong(then.known, now.known);
	// A secret made or dropped of the one DEK its pages are read under all the same.
	const bool made = !then.key && now.key && SameKey(now.key.get(), given.key.get()) &&
					  AllAmong(now.known, {given.key}) && !given.closed;
	const bool dropped =
		then.key && !now.key && SameKey(then.key.get(), part_key_.get()) && AllAmong(then.known, {part_key_});
	if (!unchanged && !made && !dropped) {
		return false;
	}
	return !given.base || SameKeys(own ? own->base.get() : nullptr, was ? was->base.get() : nullptr, *given.base);
}

void PageIndex::FindKeyFlag() {
	if (!page_key_) {
		return;
	}
	uint8_t earlier = 0;
	for (const uint32_t id : {GAM_PAGE, SGAM_PAGE, DCM_PAGE, BCM_PAGE}) {
		PageLocation at;
		const bool expected = id == GAM_PAGE;
		if (!(base_ ? LocateOnce(1, id, at) : Locate(1, id, at, expected)) || at.block != PageLocation::NO_BLOCK) {
			continue;
		}
		std::vector<uint8_t> page(PAGE_SIZE);
		families_[at.family].stream->ReadAt(at.offset, page.data(), PAGE_SIZE);
		const uint8_t flag = page[PAGE_FLAG_BITS_HIGH] & PAGE_FLAG_ENCRYPTED_HIGH;
		if (page[0] != PAGE_HEADER_VERSION || (flag != 0x08 && flag != 0x04)) {
			continue;
		}
		if (OpensAllocationPage(*page_key_, page)) {
			key_flag_ = flag;
			return;
		}
		earlier |= flag;
	}
	// Not one of them under the DEK: the server had not come to them yet, their flag is the earlier DEK's.
	if (earlier == 0x08 || earlier == 0x04) {
		key_flag_ = PAGE_FLAG_ENCRYPTED_HIGH ^ earlier;
	}
}

void PageIndex::TakeEarlierPageKeyOf(const PageIndex &base) {
	if (!page_key_ || !base.page_key_) {
		return;
	}
	const SecretBytes &own = page_key_->key, &other = base.page_key_->key;
	const bool same = own.size() == other.size() && std::memcmp(own.data(), other.data(), own.size()) == 0;
	// Under the base's DEK, the one before it is the base's to name; under another, two changes may lie between.
	SetEarlierPageKey(same ? base.earlier_key_ : base.page_key_, same && base.earlier_named_);
	if (same && !key_flag_) {
		// A DEK's pages keep their flag, a change gives the new one's the other (2019 and 2025, measured).
		key_flag_ = base.key_flag_;
	}
}

void PageIndex::DecryptPage(uint8_t *page, uint16_t file, uint32_t id, const PageKeys *given) const {
	PutBackTornBits(page);
	// The 96-byte header stays in clear: version 1, its flag saying the rest is encrypted; a zero unit
	// (version 0) is no page.
	if (page[0] != PAGE_HEADER_VERSION || !(page[PAGE_FLAG_BITS_HIGH] & PAGE_FLAG_ENCRYPTED_HIGH)) {
		return;
	}
	const bool told = given && (given->flag || given->closed);	// another backup's file (SetParts)
	const ContentKey *key = page_key_ && !told ? page_key_.get() : given ? given->key.get() : nullptr;
	const uint8_t key_flag = told ? given->flag : key_flag_;
	const ContentKey *earlier_key = told ? given->other.get() : earlier_key_.get();
	const bool earlier_named = told || earlier_named_;
	const uint8_t flag = page[PAGE_FLAG_BITS_HIGH] & PAGE_FLAG_ENCRYPTED_HIGH;
	const bool earlier = key_flag && flag != key_flag;
	auto where = [&]() { return "backup: page (" + std::to_string(file) + ":" + std::to_string(id) + ")"; };
	if (told && (given->closed || (earlier && !earlier_key))) {
		if (HasChecksum(page)) {
			uint8_t opened[PAGE_SIZE];
			for (const auto &k : given->known) {
				std::memcpy(opened, page, PAGE_SIZE);
				DecryptWhole(*k, opened);
				if (ChecksumHolds(opened)) {
					std::memcpy(page, opened, PAGE_SIZE);
					return;
				}
			}
		}
		if (given->missing.empty() && given->closed) {
			throw FormatError("page (" + std::to_string(file) + ":" + std::to_string(id) +
							  ") is encrypted (TDE) under a DEK its own backup does not name, not the one of the "
							  "version it is read in");
		}
	}
	if (given && !given->missing.empty() && (!key || (told && (given->closed || (earlier && !earlier_key))))) {
		throw FormatError("page (" + std::to_string(file) + ":" + std::to_string(id) +
						  ") is encrypted (TDE) under a DEK of its own backup's, not the one of the version it is "
						  "read in, and no secret opens it: " +
						  given->missing);
	}
	if (!key) {
		// Review of 087: never ciphertext read as a page -- a TDE backup whose DEK the reader did not find (its
		// SFIN and boot page in a layout it does not know, another version's) is refused by name.
		const uint32_t id = static_cast<uint32_t>(page[32]) | static_cast<uint32_t>(page[33]) << 8 |
							static_cast<uint32_t>(page[34]) << 16 | static_cast<uint32_t>(page[35]) << 24;
		const uint32_t file = static_cast<uint32_t>(page[36]) | static_cast<uint32_t>(page[37]) << 8;
		throw FormatError("page (" + std::to_string(file) + ":" + std::to_string(id) +
						  ") is encrypted (TDE, by its header's flags) and the reader found no DEK for the "
						  "backup: neither its data files' SFIN nor its boot page names one in a form it knows");
	}
	if (earlier && (!earlier_key || flag == PAGE_FLAG_ENCRYPTED_HIGH)) {
		throw PageVerifyError(where() +
								  " is encrypted (TDE) under an earlier DEK than the backup's (taken while the server "
								  "re-encrypted the database after its DEK was regenerated), which the reader "
								  "did not find",
							  file, id);
	}
	if (earlier_key && !HasChecksum(page) && (earlier ? !earlier_named : !key_flag)) {
		throw PageVerifyError(where() +
								  " is encrypted (TDE) under one of two DEKs (taken while the server re-encrypted the "
								  "database after its DEK was regenerated), and it has no checksum to tell which",
							  file, id);
	}
	uint8_t stored[PAGE_SIZE];
	const bool either = !key_flag && earlier_key && HasChecksum(page);
	if (either) {
		std::memcpy(stored, page, PAGE_SIZE);
	}
	DecryptWhole(earlier ? *earlier_key : *key, page);
	if (either && !ChecksumHolds(page)) {
		// Its flag does not say which of the two (a backup carrying no allocation page that would): its checksum does.
		DecryptWhole(*earlier_key, stored);
		if (ChecksumHolds(stored)) {
			std::memcpy(page, stored, PAGE_SIZE);
			return;
		}
	}
	// CBC under no padding takes any key: a page under another DEK decrypts to bytes all the same. Its checksum
	// tells (review of #670, D7: a wrong key is never garbage pages). A page with no checksum (PAGE_VERIFY NONE
	// or TORN_PAGE_DETECTION) is taken as decrypted: nothing in it to check.
	if (HasChecksum(page)) {
		if (!ChecksumHolds(page)) {
			// Named as it was asked for: the header's own id is in the bytes that just failed (review of #670),
			// added when it says otherwise.
			const uint32_t claimed = static_cast<uint32_t>(page[32]) | static_cast<uint32_t>(page[33]) << 8 |
									 static_cast<uint32_t>(page[34]) << 16 | static_cast<uint32_t>(page[35]) << 24;
			const uint16_t claimed_file = static_cast<uint16_t>(page[36] | page[37] << 8);
			const std::string claim =
				claimed == id && claimed_file == file
					? std::string()
					: ", its header claiming (" + std::to_string(claimed_file) + ":" + std::to_string(claimed) + ")";
			throw PageVerifyError("backup: page (" + std::to_string(file) + ":" + std::to_string(id) +
									  ") is encrypted (TDE) and does not decrypt under the backup's DEK: its "
									  "checksum is not the decrypted page's (a page under another DEK, or damaged)" +
									  claim,
								  file, id);
		}
	}
}

uint32_t PageChecksum(const uint8_t *page) {
	uint32_t checksum = 0;
	for (uint32_t sector = 0; sector < PAGE_SIZE / 512; sector++) {
		const uint8_t *p = page + static_cast<size_t>(sector) * 512;
		uint32_t overall = 0;
		for (size_t word = 0; word < 128; word++) {
			if (sector == 0 && word == PAGE_CHECKSUM_AT / 4) {
				continue;  // the checksum's own word
			}
			const uint8_t *w = p + word * 4;
			overall ^= static_cast<uint32_t>(w[0]) | static_cast<uint32_t>(w[1]) << 8 |
					   static_cast<uint32_t>(w[2]) << 16 | static_cast<uint32_t>(w[3]) << 24;
		}
		const uint32_t r = 15 - sector;	 // 15 .. 0
		checksum ^= r ? (overall << r) | (overall >> (32 - r)) : overall;
	}
	return checksum;
}

size_t PageIndex::MemoryBytes() const {
	// Under the fallback lock: a fallback replaces a pass's map.
	std::lock_guard<std::mutex> guard(*fallback_lock_);
	size_t bytes = passes_.capacity() * sizeof(IndexedPass);
	const DcmSet *counted = nullptr;
	for (const auto &p : passes_) {
		bytes += p.map.MemoryBytes();
		if (p.search) {
			bytes += p.search->MemoryBytes();
		}
		if (p.dcm && p.dcm.get() != counted) {
			bytes += p.dcm->MemoryBytes();	// shared by the families' passes: once
			counted = p.dcm.get();
		}
	}
	std::lock_guard<std::mutex> groups(recent_->lock);
	for (const auto &g : recent_->groups) {
		bytes += g.units->size();
	}
	std::lock_guard<std::mutex> gams(gams_->lock);
	bytes += gams_->bits.size() * (GAM_BITMAP_BYTES + 64);
	return bytes;
}

//! The search over a full backup's pass 1 of family `family` (DQ-41): a plain file's groups
//! bisected; a container's groups through its chain walked from known blocks, galloping; under
//! trust_layout, a container's blocks found by resync, bisected.
static std::unique_ptr<PassSearch> SearchFor(const FamilyStream &family, const MtfStream &data,
											 const PassHeaderScan &scan, bool trust_layout, bool &by_block) {
	by_block = false;
	const uint64_t units_offset = scan.GroupOffset(0);
	if (!family.container) {
		return std::unique_ptr<PassSearch>(new PassSearch(
			std::unique_ptr<PassMedium>(new FilePassMedium(*family.stream, units_offset, scan.GroupCount()))));
	}
	const auto &c = *family.container;
	if (!trust_layout || !c.file || !c.stream || !c.seek) {
		return std::unique_ptr<PassSearch>(new PassSearch(
			std::unique_ptr<PassMedium>(new FilePassMedium(*family.stream, units_offset, scan.GroupCount())),
			PassSearch::Strategy::Gallop));
	}
	// The pass's blocks: from the block whose output starts its units to the seek index entry at its
	// end (E13: every pass ends where an entry names a block).
	const uint64_t end_logical = data.data_offset + data.length;
	uint64_t end_physical = 0;
	for (const auto &entry : *c.seek) {
		if (entry.logical == end_logical && !entry.inside) {
			end_physical = entry.physical;
		}
	}
	const auto first = c.stream->BlockOf(units_offset);
	if (end_physical == 0 || first.logical != units_offset) {
		// Not E13's layout: walk the chain instead.
		return std::unique_ptr<PassSearch>(new PassSearch(
			std::unique_ptr<PassMedium>(new FilePassMedium(*family.stream, units_offset, scan.GroupCount())),
			PassSearch::Strategy::Gallop));
	}
	std::unique_ptr<PassMedium> medium;
	try {
		medium.reset(new ContainerPassMedium(*c.file, first.physical, end_physical, c.chain_end, c.decoder, c.keys,
											 c.prefix_decoder));
	} catch (FormatError &) {
		// A seek entry that does not bound the pass's blocks: not E13's layout, walk the chain.
		return std::unique_ptr<PassSearch>(new PassSearch(
			std::unique_ptr<PassMedium>(new FilePassMedium(*family.stream, units_offset, scan.GroupCount())),
			PassSearch::Strategy::Gallop));
	}
	by_block = true;
	std::unique_ptr<PassSearch> search(new PassSearch(std::move(medium)));
	// Spec 097: the search primed with the pass's head -- an open's catalog pages, in the low extents, then need no
	// probe (measured on R2: an open of 9 probes in a row, each a 2 MiB cache block, 4.5 s against the walk's 1.7 s;
	// running them in parallel did not help, each a block of its own). The head runs to the end of the 2 MiB block
	// the pass's start lies in (a remote file's cache block: the headers' read has fetched it; measured: a fixed
	// 4 MiB head cost two GETs more than the walk's open, which reads only that block and the tail). A head out of
	// order primes nothing (Prime): the search's own reads meet the break and give up there.
	constexpr uint64_t CACHE_BLOCK = 2ULL << 20;
	constexpr uint64_t HEAD_GROUPS = 64;
	// At most 1024 groups (the database's first 64 MiB), each decoded here: in a pass that compresses well the 2 MiB
	// hold thousands (review of PR 1, measured on SQL Server's own backups of a database of 20000 one-row tables and of
	// one of 150000 pages of blanks: 2042-4659 groups, 17-73 ms of the open; 5-24 ms under the cap, the open no slower:
	// a catalog page past it is found by a probe inside the cache block already fetched).
	constexpr uint64_t HEAD_GROUPS_MAX = 1024;
	const auto &container = static_cast<const ContainerPassMedium &>(search->Medium());
	const uint64_t begin = container.Begin();
	uint64_t head_end = (begin / CACHE_BLOCK + 1) * CACHE_BLOCK;
	// At least 64 groups: a container stored without compression (64 KiB a block, an encrypted one) holds ~30 in
	// the first 2 MiB, and its catalog lies past them (measured: 14 GETs of bisection against the walk's 3).
	head_end = std::max(head_end, begin + HEAD_GROUPS * container.FirstBlockBytes());
	// The window reads its last block whole, up to a block past its limit: kept inside the cache block.
	const uint64_t span = head_end - begin > ContainerPassMedium::MAX_BLOCK_BYTES
							  ? head_end - begin - ContainerPassMedium::MAX_BLOCK_BYTES
							  : head_end - begin;
	try {
		search->Prime(span, HEAD_GROUPS_MAX);
	} catch (OrderBroken &) {
	}
	return search;
}

//! The data streams of an MSDA block (MQDA, with bytes), none when it has none; an encrypted one is refused by name.
//! One pass is one stream, but in two kinds of differential it is a run of several, no extent in two: of a database
//! whose data file was added since its base (measured on 2022, spec 101 E16), each stream shorter than the one before
//! it, the extents dealt over them nearly in order, one met here and there after its place; and one whose files have
//! different bases (E13), a file's extents in more than one of them.
static std::vector<const MtfStream *> DataStreamsOf(const RandomAccess &stream, const MtfBlock &block) {
	std::vector<const MtfStream *> data;
	for (const auto &s : block.streams) {
		if (s.id == "MQDA" && s.length > 0) {
			if (s.encryption != 0) {
				throw FormatError(Where(stream, s.header_offset) + ": an encrypted data stream (spec 087)");
			}
			data.push_back(&s);
		}
	}
	return data;
}

//! A pass mapped by its page headers: the caller's mapper when it gave one.
static PassMap MapByHeaders(const PageIndexOptions &options, const RandomAccess &stream, uint64_t offset,
							uint64_t length, uint32_t number) {
	return options.mapper ? options.mapper(stream, offset, length, number)
						  : BuildPassMap(stream, offset, length, number);
}

//! Spec 097 D3: a container's pass whose blocks the arithmetic places (ContainerStream::PlaceByStride: the stored
//! blocks, 0x23 or 0x33, of a container with no compression -- SQL Server writes one only as an encrypted backup
//! without compression, 0x33), its groups then read where they are with no search, as a plain family's: from the
//! pass's units to the seek index entry at its end (E13). Not under strict_layout, whose reads walk the chain.
static bool PlacedByStride(const FamilyStream &family_stream, const PassHeaderScan &bounds,
						   const PageIndexOptions &options) {
	const ContainerFamily *c = family_stream.container;
	if (!c || !c->stream || !options.trust_layout || bounds.GroupCount() == 0) {
		return false;
	}
	const uint64_t units = bounds.GroupOffset(0);
	return c->stream->PlaceByStride(units, units + bounds.GroupCount() * GROUP_BYTES);
}

//! How `pass` finds its extents: ranked from its allocation pages, searched, or mapped by its headers.
//! Returns whether it was ranked or is searched (false: mapped by its headers).
static bool MapOrSearchPass(const FamilyStream &family_stream, const MtfStream &data, const PassHeaderScan &bounds,
							bool single_family, const PageIndexOptions &options, IndexedPass &pass) {
	const RandomAccess &stream = *family_stream.stream;
	const uint32_t number = pass.number;
	const bool first_of_full = number == 0 && options.full_backup;
	bool mapped = false;
	if (options.by_headers) {
		pass.map = MapByHeaders(options, stream, data.data_offset, data.length, number);
		return false;
	}
	if (first_of_full && single_family && !options.encrypted_pages &&
		(!family_stream.container || PlacedByStride(family_stream, bounds, options))) {
		// One plain family, or a container whose blocks the arithmetic places (D3): its pass 1 from its allocation
		// pages (E12); a rank that fails is searched instead.
		mapped = BuildRankedPassMap(stream, data.data_offset, data.length, pass.map, nullptr, false, options.warm_bytes,
									options.region_bytes);
	}
	if (number == 0 && !options.full_backup && single_family && !options.encrypted_pages) {
		if (family_stream.container && !PlacedByStride(family_stream, bounds, options)) {
			// A compressed differential whose blocks a resync finds: searched, its extents its DCM set
			// (SearchedDcmBuilder, once its passes are added). Its groups read by rank would be read through the
			// container's stream, the chain walked to each: the file read through (spec 097).
			pass.search = SearchFor(family_stream, data, bounds, options.trust_layout, pass.by_block);
			if (pass.by_block) {
				return true;
			}
			pass.search.reset();
		}
		// A differential's pass 1, one family: from its own allocation and DCM pages, ranked as a full's
		// (DQ-41 revisited: a large differential is not read through to map it; its "absent" as sure as the
		// full's ranks, checked the same way); a rank that fails maps it by its headers. A compressed one's under
		// strict_layout are read through its container's stream (the chain walked from known blocks, only the
		// groups read decoded), so it is not decoded whole to be mapped.
		mapped = BuildRankedPassMap(stream, data.data_offset, data.length, pass.map, nullptr, true);
	}
	if (!mapped && first_of_full) {
		pass.search = SearchFor(family_stream, data, bounds, options.trust_layout, pass.by_block);
		pass.carries_all = single_family;  // E12: a full's pass 1, every allocated extent; one family's alone
		mapped = true;
	}
	if (number == 0 && !options.full_backup && !single_family && !options.encrypted_pages) {
		// A striped differential's pass 1: searched, its extents the families' DCM set (SearchedDcmBuilder,
		// once every family is added); mapped by its headers when the set does not hold.
		pass.search = SearchFor(family_stream, data, bounds, options.trust_layout, pass.by_block);
		mapped = true;
	}
	if (!mapped) {
		pass.map = MapByHeaders(options, stream, data.data_offset, data.length, number);
	}
	return mapped;
}

//! The pass whose data stream is `data`, the family's pass `number`.
static IndexedPass IndexPass(const FamilyStream &family_stream, uint32_t family, bool single_family,
							 const PageIndexOptions &options, const MtfStream &data, uint32_t number) {
	const RandomAccess &stream = *family_stream.stream;
	IndexedPass pass;
	pass.number = number;
	pass.family = family;
	pass.data_offset = data.data_offset;
	pass.data_length = data.length;
	PassHeaderScan bounds(stream.Name(), stream.Size(), data.data_offset, data.length, number);
	pass.units_offset = bounds.GroupOffset(0);
	pass.groups = bounds.GroupCount();
	const bool mapped = MapOrSearchPass(family_stream, data, bounds, single_family, options, pass);
	if (pass.search && options.search_samples) {
		pass.search->SetMaxSamples(options.search_samples);
	}
	if (pass.search && options.region_bytes) {
		pass.search->SetRegionBytes(options.region_bytes);
	}
	pass.from_dcm = number == 0 && !options.full_backup && mapped && pass.map.Ranked();
	pass.map.number = number;
	pass.map.family = family;
	return pass;
}

//! A differential's pass 1 ranked from its DCM, checked where the database changed while the backup ran
//! (a backup under load: its later passes copy again the extents written meanwhile, measured dozens on
//! `load`; a quiet one only its allocation pages' extents): there its DCM / GAM copies may disagree with
//! what pass 1 carries in ways the sampled ranks do not see (a changed extent and a freed one between two
//! checks). When the checks fail, or would read as much as the pass, it is mapped by its headers.
static void RecheckDifferentialRanks(const RandomAccess &stream, uint32_t family, const PageIndexOptions &options,
									 std::vector<IndexedPass> &passes) {
	for (auto &first : passes) {
		if (first.family != family || !first.from_dcm) {
			continue;
		}
		std::vector<const PassMap *> later;
		for (const auto &pass : passes) {
			if (pass.family == family && pass.number > first.number) {
				later.push_back(&pass.map);
			}
		}
		if (!CheckDifferentialRanks(stream, first.map, later)) {
			first.map = MapByHeaders(options, stream, first.data_offset, first.data_length, first.number);
			first.map.number = first.number;
			first.map.family = family;
			first.from_dcm = false;
		}
	}
}

//! One family's passes, appended to `passes` with their family and pass numbers.
static void AddFamilyPasses(const FamilyStream &family_stream, uint32_t family, bool single_family,
							const PageIndexOptions &options, std::vector<IndexedPass> &passes) {
	const RandomAccess &stream = *family_stream.stream;
	const MtfLayout &layout = *family_stream.layout;
	uint32_t number = 0;
	for (const auto &block : layout.blocks) {
		if (block.type != "MSDA") {
			continue;
		}
		// Numbered by the MSDA block's position, not by the data streams met: a family whose pass
		// has no data must not shift its later passes onto another family's earlier ones.
		const uint32_t this_number = number++;
		for (const auto *data : DataStreamsOf(stream, block)) {
			passes.push_back(IndexPass(family_stream, family, single_family, options, *data, this_number));
		}
	}
	RecheckDifferentialRanks(stream, family, options, passes);
}

//! Whether some family writes a pass in several data streams (DataStreamsOf).
static bool HasSplitPass(const std::vector<FamilyStream> &families) {
	for (const auto &family : families) {
		for (const auto &block : family.layout->blocks) {
			if (block.type == "MSDA" && DataStreamsOf(*family.stream, block).size() > 1) {
				return true;
			}
		}
	}
	return false;
}

PageIndex BuildPageIndex(const std::vector<FamilyStream> &families, const PageIndexOptions &wanted) {
	PageIndexOptions options = wanted;
	// A pass in several streams has neither the order a search goes by nor the ranks a DCM gives: read by its headers,
	// and the others with it (a striped differential's DCM set is of all its families' pass 1).
	options.by_headers = wanted.by_headers || HasSplitPass(families);
	PageIndex index;
	index.log_extents_ = wanted.by_headers;
	index.families_ = families;
	index.mapper_ = options.mapper;
	index.page_key_ = options.page_key;
	index.verify_checksums_ = options.verify_checksums;
	for (uint32_t f = 0; f < families.size(); f++) {
		AddFamilyPasses(families[f], f, families.size() == 1, options, index.passes_);
	}
	// By pass number, so Locate meets the later pass first going backwards.
	std::stable_sort(index.passes_.begin(), index.passes_.end(),
					 [](const IndexedPass &a, const IndexedPass &b) { return a.number < b.number; });
	bool searched_first = false;
	for (const auto &pass : index.passes_) {
		searched_first = searched_first || (pass.number == 0 && pass.search);
	}
	if (!options.full_backup && searched_first) {
		bool built = false;
		try {
			built = SearchedDcmBuilder::Build(index, options);
		} catch (FormatError &) {
			built = false;	// something read did not parse (an order broken included): the headers decide
		}
		if (!built) {
			for (auto &pass : index.passes_) {
				if (pass.number == 0 && pass.search) {
					const auto &stream = *families[pass.family].stream;
					pass.map = options.mapper ? options.mapper(stream, pass.data_offset, pass.data_length, 0)
											  : BuildPassMap(stream, pass.data_offset, pass.data_length, 0);
					pass.map.number = 0;
					pass.map.family = pass.family;
					pass.search.reset();
					pass.dcm.reset();
				}
			}
		}
	}
	return index;
}

PageIndex BuildPageIndex(const RandomAccess &stream, const MtfLayout &layout, bool full_backup) {
	FamilyStream one;
	one.stream = &stream;
	one.layout = &layout;
	PageIndexOptions options;
	options.full_backup = full_backup;
	return BuildPageIndex(std::vector<FamilyStream>{one}, options);
}

void ForEachMappedPage(const PageIndex &index, const std::function<void(uint16_t file, uint32_t page)> &fn) {
	for (size_t p = 0; p < index.PassCount(); p++) {
		index.Pass(p).map.ForEachExtent([&fn](const ExtentId &e) {
			for (uint32_t k = 0; k < PAGES_PER_EXTENT; k++) {
				fn(e.file, e.extent * PAGES_PER_EXTENT + k);
			}
		});
	}
}

}  // namespace backup
}  // namespace mssql
}  // namespace duckdb
